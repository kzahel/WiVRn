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

#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <string>

namespace wivrn
{
// Publishes a DNS-SD service through macOS mDNSResponder (DNSServiceRegister),
// the macOS counterpart of avahi_publisher and mdns_windows.
//
// Registration is driven asynchronously on an internal event thread polling
// DNSServiceRefSockFD. The destructor stops and joins the event thread before
// calling DNSServiceRefDeallocate so the service is withdrawn immediately and
// no callback can outlive this object.
class mdns_publisher
{
public:
	struct state;

	// name: instance label, type: e.g. "_wivrn._tcp".
	// Throws std::runtime_error or std::system_error if registration fails.
	mdns_publisher(const std::string & name, const std::string & type, uint16_t port, const std::map<std::string, std::string> & txt);
	mdns_publisher(const mdns_publisher &) = delete;
	mdns_publisher & operator=(const mdns_publisher &) = delete;
	~mdns_publisher();

private:
	std::unique_ptr<state> st;
};
} // namespace wivrn
