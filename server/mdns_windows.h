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
// Publishes a DNS-SD service through the Windows mDNS responder
// (DnsServiceRegister), the Windows counterpart of avahi_publisher.
//
// Registration completes asynchronously. The destructor withdraws the
// service: it deregisters (bounded wait), or cancels a pending registration.
// A registration that still succeeds after withdrawal is deregistered as
// soon as it completes. Callbacks only receive operation ids that resolve
// to reference-counted internal state, never pointers to this object.
class mdns_publisher
{
public:
	struct state;

	// name: instance label, type: e.g. "_wivrn._tcp" (".local" is appended).
	// Throws std::system_error if the request cannot be submitted.
	mdns_publisher(const std::string & name, const std::string & type, uint16_t port, const std::map<std::string, std::string> & txt);
	mdns_publisher(const mdns_publisher &) = delete;
	mdns_publisher & operator=(const mdns_publisher &) = delete;
	~mdns_publisher();

private:
	std::shared_ptr<state> st;
};
} // namespace wivrn
