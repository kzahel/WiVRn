/*
 * WiVRn VR streaming
 * Copyright (C) 2022  Guillaume Meunier <guillaume.meunier@centraliens.net>
 * Copyright (C) 2022  Patrick Nicolas <patricknicolas@laposte.net>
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

#pragma once

#include "wivrn_ipc.h"
#include "wivrn_packets.h"
#include "wivrn_sockets.h"

#include <atomic>
#include <optional>
#include <shared_mutex>
#if defined(_WIN32)
using wivrn_pollfd = WSAPOLLFD;

inline int
wivrn_poll(wivrn_pollfd * fds, size_t count, int timeout)
{
	return WSAPoll(fds, static_cast<ULONG>(count), timeout);
}
#else
#include <poll.h>
using wivrn_pollfd = pollfd;

inline int
wivrn_poll(wivrn_pollfd * fds, size_t count, int timeout)
{
	return ::poll(fds, count, timeout);
}
#endif
#include <stdexcept>
#include <stop_token>
#include <system_error>

namespace wivrn
{
class incorrect_pin : public std::runtime_error
{
public:
	incorrect_pin();
};

class wivrn_connection
{
public:
	enum class encryption_state
	{
		disabled,
		enabled,
		pairing,
	};

private:
	typed_socket<TCP, from_headset::packets, to_headset::packets> control;
	typed_socket<UDP, from_headset::packets, to_headset::packets> stream;
	// Senders run on the compositor, encoder, sender, worker and application
	// threads; sockets are only replaced by the network thread (reset/init).
	// Senders hold sockets_mutex shared and only touch the sockets while
	// active; the network thread clears active, then takes the mutex
	// exclusively to wait for in-flight sends before replacing a socket.
	std::shared_mutex sockets_mutex;
	std::atomic<bool> active = false;
	std::atomic<bool> stream_available = false;
	std::string pin;
	encryption_state state;

	from_headset::headset_info_packet info_packet;

	void init(std::stop_token stop_token, std::function<void()> tick = []() {});

public:
	wivrn_connection(std::stop_token stop_token, encryption_state state, std::string pin, TCP && tcp);
	wivrn_connection(const wivrn_connection &) = delete;
	wivrn_connection & operator=(const wivrn_connection &) = delete;

	bool has_stream() const
	{
		return stream_available;
	}

	// Later reset() calls then only accept known headsets, so reconnects
	// cannot be used to guess the PIN. Call before the session starts.
	void disable_pairing()
	{
		if (state == encryption_state::pairing)
			state = encryption_state::enabled;
	}

	bool is_active()
	{
		return active;
	}
	// Replaces the sockets with a new headset connection. Packets sent by
	// other threads while it runs are dropped.
	void reset(std::stop_token stop, TCP && tcp, std::function<void()> tick = {});
	// Stops sending (packets are dropped until the next reset) and shuts the
	// sockets down so that blocked sends and receives return immediately.
	// Safe to call from any thread.
	void shutdown();

	template <typename T>
	void send_control(T && packet)
	{
		if (not active)
			return;
		std::shared_lock lock(sockets_mutex);
		try
		{
			if (active)
				control.send(std::forward<T>(packet));
		}
		catch (...)
		{
			active = false;
			throw;
		}
	}

	template <typename T>
	void send_stream(T && packet)
	{
		if (not active)
			return;
		std::shared_lock lock(sockets_mutex);
		try
		{
			if (active)
			{
				if (stream)
					stream.send(std::forward<T>(packet));
				else
					control.send(std::forward<T>(packet));
			}
		}
		catch (...)
		{
			active = false;
			throw;
		}
	}

	std::optional<from_headset::packets> poll_control(int timeout);

	const from_headset::headset_info_packet & info()
	{
		return info_packet;
	}

	template <typename T>
	int poll(T && visitor, int timeout)
	{
		wivrn_pollfd fds[3] = {};
		fds[0].events = POLLIN;
		fds[0].fd = stream.get_fd();
		fds[1].events = POLLIN;
		fds[1].fd = control.get_fd();
		fds[2].fd = wivrn_ipc_socket_monado->get_fd();
		fds[2].events = POLLIN;

		while (auto packet = stream.receive_pending())
			std::visit(std::forward<T>(visitor), std::move(*packet));
		while (auto packet = control.receive_pending())
			std::visit(std::forward<T>(visitor), std::move(*packet));

		const size_t first = stream ? 0 : 1;
		int r = wivrn_poll(fds + first, std::size(fds) - first, timeout);
		if (r < 0)
		{
#ifdef _WIN32
			throw std::system_error(WSAGetLastError(), std::system_category());
#else
			throw std::system_error(errno, std::system_category());
#endif
		}

		if (fds[0].revents & (POLLHUP | POLLERR))
			throw std::runtime_error("Error on stream socket");

		if (fds[1].revents & (POLLHUP | POLLERR))
			throw std::runtime_error("Error on control socket");

		if (fds[2].revents & (POLLHUP | POLLERR))
			throw std::runtime_error("Error on IPC socket");

		if (fds[0].revents & POLLIN)
		{
			auto packet = stream.receive();
			if (packet)
				std::visit(std::forward<T>(visitor), std::move(*packet));
		}

		if (fds[1].revents & POLLIN)
		{
			auto packet = control.receive();
			if (packet)
				std::visit(std::forward<T>(visitor), std::move(*packet));
		}

		if (fds[2].revents & POLLIN)
		{
			auto packet = receive_from_main();
			if (packet)
				std::visit(std::forward<T>(visitor), std::move(*packet));
		}
		return r;
	}
};
} // namespace wivrn
