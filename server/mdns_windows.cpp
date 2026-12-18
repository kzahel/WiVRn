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

#include "mdns_windows.h"

#include <windows.h>

#include <windns.h>

#include <chrono>
#include <condition_variable>
#include <iostream>
#include <iterator>
#include <mutex>
#include <system_error>
#include <vector>

using namespace std::chrono_literals;

namespace
{
// Probing and announcing normally finish within about two seconds.
constexpr auto register_timeout = 4s;
constexpr auto cancel_timeout = 1s;
constexpr auto deregister_timeout = 2s;

std::wstring widen(const std::string & s)
{
	if (s.empty())
		return {};
	int size = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), int(s.size()), nullptr, 0);
	if (size <= 0)
		throw std::system_error(int(GetLastError()), std::system_category(), "Invalid UTF-8 in mDNS record");
	std::wstring result(size, L'\0');
	MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), int(s.size()), result.data(), size);
	return result;
}

// The host target must be this computer's own mDNS name so that the system
// responder answers the A/AAAA queries that follow the SRV record.
std::wstring local_host_name()
{
	wchar_t buffer[256];
	DWORD size = DWORD(std::size(buffer));
	if (!GetComputerNameExW(ComputerNameDnsHostname, buffer, &size) || size == 0)
		throw std::system_error(int(GetLastError()), std::system_category(), "Cannot get the DNS host name");
	return std::wstring(buffer, size) + L".local";
}

std::wstring instance_label(std::wstring name)
{
	// An unescaped dot would split the DNS-SD instance label.
	for (auto & c: name)
		if (c == L'.')
			c = L'-';
	if (name.empty())
		name = L"WiVRn";
	return name;
}
} // namespace

namespace wivrn
{
struct mdns_publisher::state
{
	enum class phase
	{
		registering,
		cancelling,
		registered,
		failed,
		deregistering,
		deregistered,
	};

	std::mutex mutex;
	std::condition_variable cv;
	phase current = phase::registering;

	std::string log_name;
	std::wstring service_name;
	PDNS_SERVICE_INSTANCE instance = nullptr;
	// The system may keep references to a request until its callback runs,
	// so each request lives as long as this state.
	DNS_SERVICE_REGISTER_REQUEST register_request{};
	DNS_SERVICE_REGISTER_REQUEST deregister_request{};
	DNS_SERVICE_CANCEL cancel{};

	~state()
	{
		if (instance)
			DnsServiceFreeInstance(instance);
	}

	static void WINAPI on_complete(DWORD status, PVOID context, PDNS_SERVICE_INSTANCE result);
};

void WINAPI mdns_publisher::state::on_complete(DWORD status, PVOID context, PDNS_SERVICE_INSTANCE result)
{
	if (result)
		DnsServiceFreeInstance(result);

	// Each submitted request owns one strong reference. It keeps the state
	// valid even when the publisher has been destroyed meanwhile.
	std::unique_ptr<std::shared_ptr<state>> ref(static_cast<std::shared_ptr<state> *>(context));
	if (!ref || !*ref)
		return;
	state & self = **ref;

	std::string message;
	{
		std::lock_guard lock(self.mutex);
		switch (self.current)
		{
			case phase::registering:
				self.current = status == ERROR_SUCCESS ? phase::registered : phase::failed;
				message = status == ERROR_SUCCESS
				                  ? "mDNS: published " + self.log_name + "\n"
				                  : "mDNS: registration of " + self.log_name + " failed: " + std::system_category().message(int(status)) + " (direct and USB connections still work)\n";
				break;
			case phase::cancelling:
				// The registration may have completed before the cancellation.
				self.current = status == ERROR_SUCCESS ? phase::registered : phase::failed;
				break;
			case phase::deregistering:
				self.current = phase::deregistered;
				if (status != ERROR_SUCCESS)
					message = "mDNS: deregistration of " + self.log_name + " reported: " + std::system_category().message(int(status)) + "\n";
				break;
			default:
				break;
		}
	}
	self.cv.notify_all();
	if (!message.empty())
		std::cerr << message << std::flush;
}

mdns_publisher::mdns_publisher(const std::string & name, const std::string & type, uint16_t port, const std::map<std::string, std::string> & txt) :
        st(std::make_shared<state>())
{
	st->service_name = instance_label(widen(name)) + L"." + widen(type) + L".local";
	std::wstring host = local_host_name();
	st->log_name = name + "." + type + ".local port " + std::to_string(port);

	std::vector<std::wstring> keys;
	std::vector<std::wstring> values;
	for (const auto & [key, value]: txt)
	{
		keys.push_back(widen(key));
		values.push_back(widen(value));
	}
	std::vector<PCWSTR> key_ptrs;
	std::vector<PCWSTR> value_ptrs;
	for (size_t i = 0; i < keys.size(); ++i)
	{
		key_ptrs.push_back(keys[i].c_str());
		value_ptrs.push_back(values[i].c_str());
	}

	// Without explicit addresses the responder uses the host's own records.
	st->instance = DnsServiceConstructInstance(
	        st->service_name.c_str(),
	        host.c_str(),
	        nullptr,
	        nullptr,
	        port,
	        0,
	        0,
	        DWORD(keys.size()),
	        key_ptrs.empty() ? nullptr : key_ptrs.data(),
	        value_ptrs.empty() ? nullptr : value_ptrs.data());
	if (!st->instance)
		throw std::system_error(int(GetLastError()), std::system_category(), "DnsServiceConstructInstance");

	auto & request = st->register_request;
	request.Version = DNS_QUERY_REQUEST_VERSION1;
	request.InterfaceIndex = 0; // all interfaces
	request.pServiceInstance = st->instance;
	request.pRegisterCompletionCallback = &state::on_complete;
	request.hCredentials = nullptr;
	request.unicastEnabled = FALSE;

	auto * ref = new std::shared_ptr<state>(st);
	request.pQueryContext = ref;
	DWORD status = DnsServiceRegister(&request, &st->cancel);
	if (status != DNS_REQUEST_PENDING)
	{
		delete ref;
		throw std::system_error(int(status), std::system_category(), "DnsServiceRegister");
	}
}

mdns_publisher::~mdns_publisher()
{
	using phase = state::phase;
	std::unique_lock lock(st->mutex);
	if (!st->cv.wait_for(lock, register_timeout, [this] { return st->current != phase::registering; }))
	{
		st->current = phase::cancelling;
		lock.unlock();
		DWORD status = DnsServiceRegisterCancel(&st->cancel);
		lock.lock();
		if (status == ERROR_SUCCESS)
			st->cv.wait_for(lock, cancel_timeout, [this] { return st->current != phase::cancelling; });
		if (st->current == phase::cancelling)
		{
			// A late callback still holds its own reference to the state.
			std::cerr << "mDNS: cancelled pending registration of " << st->log_name << "\n";
			return;
		}
	}

	if (st->current != phase::registered)
		return;

	st->current = phase::deregistering;
	st->deregister_request = st->register_request;
	auto * ref = new std::shared_ptr<state>(st);
	st->deregister_request.pQueryContext = ref;
	lock.unlock();
	DWORD status = DnsServiceDeRegister(&st->deregister_request, nullptr);
	lock.lock();
	if (status != DNS_REQUEST_PENDING)
	{
		delete ref;
		std::cerr << "mDNS: DnsServiceDeRegister failed: " << std::system_category().message(int(status)) << "\n";
		return;
	}
	if (st->cv.wait_for(lock, deregister_timeout, [this] { return st->current == phase::deregistered; }))
		std::cerr << "mDNS: unpublished " << st->log_name << "\n";
	else
		std::cerr << "mDNS: deregistration of " << st->log_name << " timed out\n";
}
} // namespace wivrn
