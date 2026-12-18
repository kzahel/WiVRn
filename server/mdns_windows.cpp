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
#include <map>
#include <memory>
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
		registered,
		failed,
		cancelled,
		deregistering,
		deregistered,
	};

	std::mutex mutex;
	std::condition_variable cv;
	phase current = phase::registering;
	// Set when the publisher starts withdrawing the service. A registration
	// that completes afterwards is deregistered immediately.
	bool withdrawn = false;
	uintptr_t register_operation = 0;

	std::string log_name;
	std::wstring service_name;
	PDNS_SERVICE_INSTANCE instance = nullptr;
	// The system may use a request until its callback runs, so requests
	// live as long as this state.
	DNS_SERVICE_REGISTER_REQUEST register_request{};
	DNS_SERVICE_REGISTER_REQUEST deregister_request{};
	DNS_SERVICE_CANCEL cancel{};

	~state()
	{
		if (instance)
			DnsServiceFreeInstance(instance);
	}
};
} // namespace wivrn

namespace
{
using state_ptr = std::shared_ptr<wivrn::mdns_publisher::state>;
using phase = wivrn::mdns_publisher::state::phase;

// Callbacks receive an operation id, never a pointer. The registry keeps
// the state (and the requests the system may still use) alive while an
// operation can complete. Whoever takes an id handles that operation, so a
// late or cancelled callback finds nothing and never frees anything twice.
class operation_registry
{
public:
	uintptr_t add(state_ptr st)
	{
		std::lock_guard lock(mutex);
		uintptr_t id = next_id++;
		operations.emplace(id, std::move(st));
		return id;
	}

	state_ptr take(uintptr_t id)
	{
		std::lock_guard lock(mutex);
		auto it = operations.find(id);
		if (it == operations.end())
			return nullptr;
		state_ptr st = std::move(it->second);
		operations.erase(it);
		return st;
	}

private:
	std::mutex mutex;
	uintptr_t next_id = 1;
	std::map<uintptr_t, state_ptr> operations;
};

operation_registry & pending_operations()
{
	// Never destroyed: system callbacks may still run during process exit.
	static auto * registry = new operation_registry;
	return *registry;
}

void WINAPI on_deregistered(DWORD status, PVOID context, PDNS_SERVICE_INSTANCE result)
{
	if (result)
		DnsServiceFreeInstance(result);
	state_ptr st = pending_operations().take(uintptr_t(context));
	if (!st)
		return;
	{
		std::lock_guard lock(st->mutex);
		st->current = phase::deregistered;
	}
	st->cv.notify_all();
	if (status == ERROR_SUCCESS)
		std::cerr << "mDNS: unpublished " + st->log_name + "\n" << std::flush;
	else
		std::cerr << "mDNS: deregistration of " + st->log_name + " failed: " + std::system_category().message(int(status)) + "\n" << std::flush;
}

// Starts deregistration once, from whichever thread sees the registered
// service first.
void deregister(const state_ptr & st)
{
	uintptr_t id = pending_operations().add(st);
	{
		std::lock_guard lock(st->mutex);
		if (st->current != phase::registered)
		{
			pending_operations().take(id);
			return;
		}
		st->current = phase::deregistering;
		st->deregister_request = st->register_request;
		st->deregister_request.pRegisterCompletionCallback = &on_deregistered;
		st->deregister_request.pQueryContext = reinterpret_cast<PVOID>(id);
	}

	DWORD status = DnsServiceDeRegister(&st->deregister_request, nullptr);
	if (status == DNS_REQUEST_PENDING || !pending_operations().take(id))
		return;
	{
		std::lock_guard lock(st->mutex);
		st->current = phase::deregistered;
	}
	st->cv.notify_all();
	std::cerr << "mDNS: deregistration of " + st->log_name + " failed: " + std::system_category().message(int(status)) + "\n" << std::flush;
}

void CALLBACK deregister_work(PTP_CALLBACK_INSTANCE, PVOID context)
{
	if (state_ptr st = pending_operations().take(uintptr_t(context)))
		deregister(st);
}

void WINAPI on_registered(DWORD status, PVOID context, PDNS_SERVICE_INSTANCE result)
{
	if (result)
		DnsServiceFreeInstance(result);
	state_ptr st = pending_operations().take(uintptr_t(context));
	if (!st)
		return; // cancelled, the publisher already gave up on this request

	std::string message;
	bool withdraw = false;
	{
		std::lock_guard lock(st->mutex);
		if (st->current != phase::registering)
			return;
		st->current = status == ERROR_SUCCESS ? phase::registered : phase::failed;
		withdraw = status == ERROR_SUCCESS && st->withdrawn;
		if (!st->withdrawn)
			message = status == ERROR_SUCCESS
			                  ? "mDNS: published " + st->log_name + "\n"
			                  : "mDNS: registration of " + st->log_name + " failed: " + std::system_category().message(int(status)) + " (direct and USB connections still work)\n";
	}
	st->cv.notify_all();
	if (!message.empty())
		std::cerr << message << std::flush;

	if (withdraw)
	{
		// Withdrawn while registering: do not stay advertised. Deregister
		// from the thread pool rather than inside the system callback.
		uintptr_t id = pending_operations().add(st);
		if (!TrySubmitThreadpoolCallback(&deregister_work, reinterpret_cast<PVOID>(id), nullptr) && pending_operations().take(id))
			deregister(st);
	}
}
} // namespace

namespace wivrn
{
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
	request.pRegisterCompletionCallback = &on_registered;
	request.hCredentials = nullptr;
	request.unicastEnabled = FALSE;

	st->register_operation = pending_operations().add(st);
	request.pQueryContext = reinterpret_cast<PVOID>(st->register_operation);
	DWORD status = DnsServiceRegister(&request, &st->cancel);
	if (status != DNS_REQUEST_PENDING)
	{
		pending_operations().take(st->register_operation);
		throw std::system_error(int(status), std::system_category(), "DnsServiceRegister");
	}
}

mdns_publisher::~mdns_publisher()
{
	std::unique_lock lock(st->mutex);
	st->withdrawn = true;
	if (!st->cv.wait_for(lock, register_timeout, [this] { return st->current != phase::registering; }))
	{
		lock.unlock();
		DWORD status = DnsServiceRegisterCancel(&st->cancel);
		lock.lock();
		if (status != ERROR_SUCCESS)
		{
			// The registration may still complete. Its callback sees the
			// withdrawal and deregisters; the registry keeps the state.
			std::cerr << "mDNS: cannot cancel the pending registration of " << st->log_name << ": "
			          << std::system_category().message(int(status)) << ", withdrawing it on completion\n";
			st->cv.wait_for(lock, cancel_timeout + deregister_timeout, [this] {
				return st->current == phase::failed || st->current == phase::deregistered;
			});
			return;
		}

		st->cv.wait_for(lock, cancel_timeout, [this] { return st->current != phase::registering; });
		if (st->current == phase::registering)
		{
			lock.unlock();
			bool claimed = pending_operations().take(st->register_operation) != nullptr;
			lock.lock();
			if (claimed)
			{
				st->current = phase::cancelled;
				std::cerr << "mDNS: cancelled pending registration of " << st->log_name << "\n";
				return;
			}
			// The callback took the operation meanwhile, wait for its result.
			st->cv.wait_for(lock, cancel_timeout, [this] { return st->current != phase::registering; });
		}
	}

	if (st->current == phase::registered)
	{
		lock.unlock();
		deregister(st);
		lock.lock();
	}
	if (st->current == phase::deregistering &&
	    !st->cv.wait_for(lock, deregister_timeout, [this] { return st->current != phase::deregistering; }))
		std::cerr << "mDNS: deregistration of " << st->log_name << " timed out\n";
}
} // namespace wivrn
