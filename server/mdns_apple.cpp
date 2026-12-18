/*
 * WiVRn VR streaming
 * Copyright (C) 2026  Kyle Graehl
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
 */

#include "mdns_apple.h"

#include <arpa/inet.h>
#include <dns_sd.h>
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <iostream>
#include <stdexcept>
#include <stop_token>
#include <string_view>
#include <system_error>
#include <thread>

namespace
{
struct txt_record_guard
{
	TXTRecordRef record{};

	txt_record_guard()
	{
		TXTRecordCreate(&record, 0, nullptr);
	}
	txt_record_guard(const txt_record_guard &) = delete;
	txt_record_guard & operator=(const txt_record_guard &) = delete;
	~txt_record_guard()
	{
		TXTRecordDeallocate(&record);
	}
};

std::string normalize_instance_name(std::string name)
{
	constexpr std::string_view local_suffix = ".local";
	if (name.size() > local_suffix.size())
	{
		std::string tail = name.substr(name.size() - local_suffix.size());
		std::transform(tail.begin(), tail.end(), tail.begin(), [](unsigned char c) {
			return static_cast<char>(std::tolower(c));
		});
		if (tail == local_suffix)
			name.resize(name.size() - local_suffix.size());
	}
	if (name.empty())
		name = "WiVRn";
	return name;
}

void set_cloexec_nonblock(int fd)
{
	int flags = fcntl(fd, F_GETFD);
	if (flags >= 0)
		fcntl(fd, F_SETFD, flags | FD_CLOEXEC);
	int status = fcntl(fd, F_GETFL);
	if (status >= 0)
		fcntl(fd, F_SETFL, status | O_NONBLOCK);
}
} // namespace

namespace wivrn
{
struct mdns_publisher::state
{
	DNSServiceRef sd_ref = nullptr;
	int wake_pipe[2] = {-1, -1};
	uint16_t port = 0;
	std::string log_name;
	bool registered = false;
	std::jthread event_thread;

	~state()
	{
		if (event_thread.joinable())
		{
			event_thread.request_stop();
			if (wake_pipe[1] >= 0)
			{
				const char byte = 1;
				[[maybe_unused]] ssize_t ignored = write(wake_pipe[1], &byte, 1);
			}
			event_thread.join();
		}
		if (sd_ref)
		{
			DNSServiceRefDeallocate(sd_ref);
			sd_ref = nullptr;
			if (registered)
				std::cerr << "mDNS: unpublished " << log_name << "\n" << std::flush;
		}
		for (int & fd: wake_pipe)
		{
			if (fd >= 0)
			{
				close(fd);
				fd = -1;
			}
		}
	}
};

namespace
{
void DNSSD_API on_registered(
        DNSServiceRef,
        DNSServiceFlags flags,
        DNSServiceErrorType error,
        const char * name,
        const char * regtype,
        const char * domain,
        void * context)
{
	auto * st = static_cast<mdns_publisher::state *>(context);
	if (error != kDNSServiceErr_NoError)
	{
		std::cerr << "mDNS: registration of " << st->log_name << " failed (error " << error
		          << ") (direct and USB connections still work)\n"
		          << std::flush;
		return;
	}

	if (name && regtype && domain)
	{
		std::string regtype_str(regtype);
		if (!regtype_str.empty() && regtype_str.back() == '.')
			regtype_str.pop_back();
		std::string domain_str(domain);
		if (!domain_str.empty() && domain_str.back() == '.')
			domain_str.pop_back();
		st->log_name = std::string(name) + "." + regtype_str + "." + domain_str + " port " + std::to_string(st->port);
	}

	if (flags & kDNSServiceFlagsAdd)
	{
		st->registered = true;
		std::cerr << "mDNS: published " << st->log_name << "\n" << std::flush;
	}
	else
	{
		st->registered = false;
		std::cerr << "mDNS: registration withdrawn for " << st->log_name << "\n" << std::flush;
	}
}
} // namespace

mdns_publisher::mdns_publisher(const std::string & name, const std::string & type, uint16_t port, const std::map<std::string, std::string> & txt) :
        st(std::make_unique<state>())
{
	std::string instance = normalize_instance_name(name);
	st->port = port;
	st->log_name = instance + "." + type + ".local port " + std::to_string(port);

	if (pipe(st->wake_pipe) != 0)
		throw std::system_error(errno, std::generic_category(), "pipe");
	set_cloexec_nonblock(st->wake_pipe[0]);
	set_cloexec_nonblock(st->wake_pipe[1]);

	txt_record_guard txt_rec;
	for (const auto & [key, value]: txt)
	{
		if (key.empty() || value.size() > 255)
			throw std::invalid_argument("Invalid mDNS TXT entry: " + key);
		DNSServiceErrorType err = TXTRecordSetValue(
		        &txt_rec.record,
		        key.c_str(),
		        static_cast<uint8_t>(value.size()),
		        value.data());
		if (err != kDNSServiceErr_NoError)
			throw std::runtime_error("TXTRecordSetValue failed (error " + std::to_string(err) + ")");
	}

	DNSServiceErrorType err = DNSServiceRegister(
	        &st->sd_ref,
	        0,
	        kDNSServiceInterfaceIndexAny,
	        instance.c_str(),
	        type.c_str(),
	        "local.",
	        nullptr,
	        htons(port),
	        TXTRecordGetLength(&txt_rec.record),
	        TXTRecordGetBytesPtr(&txt_rec.record),
	        &on_registered,
	        st.get());
	if (err != kDNSServiceErr_NoError)
		throw std::runtime_error("DNSServiceRegister failed (error " + std::to_string(err) + ")");

	int sd_fd = DNSServiceRefSockFD(st->sd_ref);
	if (sd_fd < 0)
		throw std::runtime_error("DNSServiceRefSockFD returned invalid descriptor");

	state * raw_state = st.get();
	st->event_thread = std::jthread([raw_state, sd_fd](std::stop_token stop) {
		pollfd fds[2]{
		        {.fd = sd_fd, .events = POLLIN, .revents = 0},
		        {.fd = raw_state->wake_pipe[0], .events = POLLIN, .revents = 0},
		};
		while (!stop.stop_requested())
		{
			fds[0].revents = 0;
			fds[1].revents = 0;
			int ready = poll(fds, 2, 250);
			if (ready < 0)
			{
				if (errno == EINTR)
					continue;
				break;
			}
			if (fds[1].revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL))
				break;
			if (fds[0].revents & (POLLIN | POLLHUP | POLLERR))
			{
				DNSServiceErrorType res = DNSServiceProcessResult(raw_state->sd_ref);
				if (res != kDNSServiceErr_NoError)
				{
					std::cerr << "mDNS: event loop stopped for " << raw_state->log_name
					          << " (error " << res << ")\n"
					          << std::flush;
					break;
				}
			}
		}
	});
}

mdns_publisher::~mdns_publisher() = default;
} // namespace wivrn
