/*
 * WiVRn VR streaming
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

#include "inproc_instance.h"

#include "driver/configuration.h"
#include "driver/wivrn_connection.h"
#include "driver/wivrn_session.h"
#include "utils/method.h"
#include "utils/overloaded.h"
#include "utils/wivrn_trace.h"
#include "version.h"
#include "wivrn_ipc.h"
#include "wivrn_packets.h"
#include "wivrn_sockets.h"

#include "b_system.h"
#include "os/os_time.h"
#include "util/u_logging.h"
#include "xrt/xrt_compositor.h"
#include "xrt/xrt_instance.h"
#include "xrt/xrt_system.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>

// Shared with the server sources; the executables define it in their main.
std::optional<wivrn::typed_socket<wivrn::UnixDatagram, to_monado::packets, from_monado::packets>> wivrn_ipc_socket_monado;

// Defined in accept_connection.cpp, used by wivrn_session::reconnect.
extern "C" native_socket_t headset_listen_socket;

namespace wivrn::inproc
{
namespace
{
std::string app_name = "OpenXR application";

const char * get_env(const char * name)
{
	const char * value = std::getenv(name);
	return (value and *value) ? value : nullptr;
}

bool env_flag(const char * name)
{
	const char * value = get_env(name);
	if (not value)
		return false;
	std::string_view v{value};
	return v != "0" and v != "false" and v != "FALSE" and v != "no";
}

void set_env_default(const char * name, const char * value)
{
	if (std::getenv(name))
		return;
#ifdef _WIN32
	_putenv_s(name, value);
#else
	setenv(name, value, 0);
#endif
}

std::string generate_pairing_pin()
{
	std::random_device rd;
	std::mt19937 gen(rd());
	std::uniform_int_distribution<> distrib(0, 999999);

	char buffer[7];
	snprintf(buffer, sizeof(buffer), "%06d", distrib(gen));
	return buffer;
}

bool is_valid_pin(std::string_view pin)
{
	return pin.size() == 6 and std::ranges::all_of(pin, [](char c) { return c >= '0' and c <= '9'; });
}

void log_control_packet(const from_monado::packets & packet)
{
	std::visit(
	        utils::overloaded{
	                [](const from_headset::headset_info_packet & info) {
		                U_LOG_I("Headset info: system='%s' passthrough=%d hand_tracking=%d refresh_rates=%zu",
		                        info.system_name.c_str(),
		                        int(info.passthrough),
		                        int(info.hand_tracking),
		                        info.available_refresh_rates.size());
	                },
	                [](const from_headset::settings_changed & settings) {
		                U_LOG_I("Headset settings: fps=%.0f bitrate=%u", settings.preferred_refresh_rate, settings.bitrate_bps);
	                },
	                [](const from_headset::start_app & request) {
		                U_LOG_I("Headset requested app launch '%s' (ignored by the in-process runtime)", request.app_id.c_str());
	                },
	                [](const from_headset::stream_tab_changed &) {},
	                [](const from_monado::headset_connected &) {
		                U_LOG_I("Headset connection accepted");
	                },
	                [](const from_monado::headset_disconnected &) {
		                U_LOG_I("Headset disconnected, waiting for reconnection");
	                },
	                [](const from_monado::server_error & err) {
		                U_LOG_E("%s: %s", err.where.c_str(), err.message.c_str());
	                },
	        },
	        packet);
}

class instance;
std::atomic<instance *> live_instance{nullptr};

// comp_multi's system compositor is destroyed by st_oxr before the system
// devices (our wivrn_session). Stop the session first, while all of its state
// is alive: cancel its sockets, join the network and worker threads, stop
// frame production and drain the encoder and sender threads, so none of them
// touches a freed system compositor or session member.
std::atomic<wivrn_session *> hooked_session{nullptr};
void (*original_syscomp_destroy)(xrt_system_compositor *) = nullptr;

void syscomp_destroy_hook(xrt_system_compositor * xsc)
{
	if (auto * session = hooked_session.exchange(nullptr))
		session->stop();
	original_syscomp_destroy(xsc);
}

class instance : public xrt_instance
{
	std::optional<typed_socket<UnixDatagram, from_monado::packets, to_monado::packets>> control_socket;
	std::jthread drain_thread;

	TCPListener listener;
	int port = default_port;
	wivrn_connection::encryption_state enc_state = wivrn_connection::encryption_state::pairing;
	std::string pin;

	std::mutex mutex;
	std::condition_variable cv;
	bool headset_ready = false;   // ::connection holds a completed handshake
	bool listener_failed = false; // terminal: no headset can connect anymore
	std::jthread accept_thread;

	xrt_result_t is_system_available(bool * out_available);
	xrt_result_t create_system(xrt_system ** out_xsys,
	                           xrt_system_devices ** out_xsysd,
	                           xrt_space_overseer ** out_xspovrs,
	                           xrt_system_compositor ** out_xsysc);
	xrt_result_t get_prober(xrt_prober ** out_xp);

	void drain_control(std::stop_token stop);
	void accept_headset(std::stop_token stop);
	void start_accepting();
	void fail_listener(const char * reason);

public:
	using base_t = xrt_instance;
	instance();
	~instance();
};

instance::instance() :
        xrt_instance{
                .is_system_available = method_pointer<&instance::is_system_available>,
                .create_system = method_pointer<&instance::create_system>,
                .get_prober = method_pointer<&instance::get_prober>,
                .destroy = [](xrt_instance * ptr) { delete static_cast<instance *>(ptr); },
                .startup_timestamp = os_monotonic_get_ns(),
        }
{
	auto [main_socket, monado_socket] = make_local_datagram_pair();
	control_socket.emplace(std::move(main_socket));
	wivrn_ipc_socket_monado.emplace(std::move(monado_socket));
	drain_thread = std::jthread([this](std::stop_token stop) { drain_control(stop); });

	if (env_flag("WIVRN_NO_ENCRYPT"))
	{
		enc_state = wivrn_connection::encryption_state::disabled;
		U_LOG_W("WiVRn encryption and pairing disabled (WIVRN_NO_ENCRYPT)");
	}
	else if (const char * fixed_pin = get_env("WIVRN_PAIRING_PIN"))
	{
		if (not is_valid_pin(fixed_pin))
			throw std::runtime_error("WIVRN_PAIRING_PIN must be exactly 6 digits");
		enc_state = wivrn_connection::encryption_state::pairing;
		pin = fixed_pin;
	}
	else if (env_flag("WIVRN_PAIRING") or known_keys().empty())
	{
		enc_state = wivrn_connection::encryption_state::pairing;
		pin = generate_pairing_pin();
	}
	else
	{
		enc_state = wivrn_connection::encryption_state::enabled;
	}

	port = configuration().port;
	listener = TCPListener(port);
	headset_listen_socket = listener.get_fd();

	U_LOG_I("WiVRn %s in-process runtime listening on TCP port %d (config: %s)",
	        display_version(),
	        port,
	        configuration::get_config_file().string().c_str());
	if (enc_state == wivrn_connection::encryption_state::pairing)
		U_LOG_W("WiVRn headset pairing enabled, PIN: %s", pin.c_str());
	else if (enc_state == wivrn_connection::encryption_state::enabled)
		U_LOG_I("WiVRn pairing disabled, only known headsets may connect (set WIVRN_PAIRING=1 to pair a new one)");

	start_accepting();
}

instance::~instance()
{
	accept_thread = {};
	headset_listen_socket = invalid_socket_handle;
	listener = TCPListener();
	{
		std::lock_guard lock(mutex);
		::connection.reset();
		headset_ready = false;
	}
	drain_thread = {};
	wivrn_ipc_socket_monado.reset();
	control_socket.reset();
	live_instance = nullptr;
	wivrn::trace::shutdown();
}

void instance::drain_control(std::stop_token stop)
{
	wivrn_pollfd fd{
	        .fd = control_socket->get_fd(),
	        .events = POLLIN,
	        .revents = 0,
	};

	while (not stop.stop_requested())
	{
		if (wivrn_poll(&fd, 1, 100) < 0)
		{
			U_LOG_E("Control socket poll failed");
			return;
		}

		if (fd.revents & POLLIN)
		{
			try
			{
				if (auto packet = control_socket->receive())
					log_control_packet(*packet);
			}
			catch (const std::exception & e)
			{
				U_LOG_W("Control socket receive failed: %s", e.what());
			}
		}
	}
}

void instance::start_accepting()
{
	{
		std::lock_guard lock(mutex);
		if (listener_failed)
			return;
	}
	accept_thread = std::jthread([this](std::stop_token stop) { accept_headset(stop); });
}

// Publishes the terminal listener state and wakes xrGetSystem waiters, which
// would otherwise sleep until WIVRN_CONNECT_TIMEOUT_S (or forever).
void instance::fail_listener(const char * reason)
{
	U_LOG_E("WiVRn headset listener on TCP port %d failed (%s): no headset can connect to this instance", port, reason);
	{
		std::lock_guard lock(mutex);
		listener_failed = true;
	}
	cv.notify_all();
}

// Accepts the first headset and completes the WiVRn handshake. Later
// reconnections are handled by wivrn_session::reconnect on the same listener.
void instance::accept_headset(std::stop_token stop)
{
	wivrn_pollfd fd{
	        .fd = listener.get_fd(),
	        .events = POLLIN,
	        .revents = 0,
	};

	while (not stop.stop_requested())
	{
		if (wivrn_poll(&fd, 1, 100) < 0)
		{
#ifdef _WIN32
			const int error = WSAGetLastError();
#else
			const int error = errno;
#endif
			fail_listener(std::system_category().message(error).c_str());
			return;
		}
		if (fd.revents & (POLLERR | POLLHUP | POLLNVAL))
		{
			fail_listener("socket error");
			return;
		}
		if (not(fd.revents & POLLIN))
			continue;

		try
		{
			auto [tcp, addr] = listener.accept();
			char address[INET6_ADDRSTRLEN] = {};
			inet_ntop(AF_INET6, &addr.sin6_addr, address, sizeof(address));
			U_LOG_I("Headset connecting from %s", address);
			wivrn_ipc_socket_monado->send(from_monado::headset_connected{});

			auto cnx = std::make_unique<wivrn_connection>(stop, enc_state, pin, std::move(tcp));
			U_LOG_I("Headset handshake completed: %s", cnx->info().system_name.c_str());
			{
				std::lock_guard lock(mutex);
				::connection = std::move(cnx);
				headset_ready = true;
			}
			cv.notify_all();
			return;
		}
		catch (const incorrect_pin &)
		{
			U_LOG_W("Incorrect pairing PIN, waiting for another attempt");
		}
		catch (const std::exception & e)
		{
			if (not stop.stop_requested())
				U_LOG_W("Headset connection failed: %s", e.what());
		}
	}
}

xrt_result_t instance::is_system_available(bool * out_available)
{
	long timeout_s = -1;
	if (const char * value = get_env("WIVRN_CONNECT_TIMEOUT_S"))
		timeout_s = std::strtol(value, nullptr, 10);

	std::unique_lock lock(mutex);
	if (not headset_ready and not listener_failed and timeout_s != 0)
	{
		if (timeout_s < 0)
			U_LOG_W("Waiting for a WiVRn headset on TCP port %d (WIVRN_CONNECT_TIMEOUT_S=-1)", port);
		else
			U_LOG_W("Waiting up to %lds for a WiVRn headset on TCP port %d", timeout_s, port);
		if (enc_state == wivrn_connection::encryption_state::pairing)
			U_LOG_W("WiVRn headset pairing PIN: %s", pin.c_str());

		auto ready = [this] { return headset_ready or listener_failed; };
		if (timeout_s < 0)
			cv.wait(lock, ready);
		else
			cv.wait_for(lock, std::chrono::seconds(timeout_s), ready);
	}

	*out_available = headset_ready;
	if (not headset_ready and listener_failed)
		U_LOG_E("WiVRn headset listener failed, xrGetSystem will report XR_ERROR_FORM_FACTOR_UNAVAILABLE");
	else if (not headset_ready)
		U_LOG_W("No WiVRn headset connected yet, xrGetSystem will report XR_ERROR_FORM_FACTOR_UNAVAILABLE");
	return XRT_SUCCESS;
}

xrt_result_t instance::create_system(xrt_system ** out_xsys,
                                     xrt_system_devices ** out_xsysd,
                                     xrt_space_overseer ** out_xspovrs,
                                     xrt_system_compositor ** out_xsysc)
{
	assert(out_xsysd != nullptr and *out_xsysd == nullptr);
	if (out_xsysc == nullptr)
	{
		U_LOG_E("WiVRn requires a system compositor");
		return XRT_ERROR_COMPOSITOR_NOT_SUPPORTED;
	}

	std::unique_ptr<wivrn_connection> cnx;
	{
		std::lock_guard lock(mutex);
		cnx = std::move(::connection);
		headset_ready = false;
	}
	if (not cnx)
	{
		U_LOG_E("No headset connection available to create the WiVRn system");
		return XRT_ERROR_DEVICE_CREATION_FAILED;
	}

	auto * u_sys = b_system_create();
	auto res = wivrn_session::create_session(std::move(cnx), *u_sys, out_xsysd, out_xspovrs, out_xsysc);
	if (res != XRT_SUCCESS)
	{
		u_sys->base.destroy(&u_sys->base);
		// Let the application retry xrGetSystem with a fresh connection.
		start_accepting();
		return res;
	}

	*out_xsys = &u_sys->base;
	auto * session = static_cast<wivrn_session *>(*out_xsysd);
	b_system_set_system_compositor(u_sys, *out_xsysc);

	original_syscomp_destroy = (*out_xsysc)->destroy;
	hooked_session = session;
	(*out_xsysc)->destroy = syscomp_destroy_hook;

	// No IPC server: the application is the only client.
	session->start(nullptr);
	return XRT_SUCCESS;
}

xrt_result_t instance::get_prober(xrt_prober ** out_xp)
{
	*out_xp = nullptr;
	return XRT_ERROR_PROBER_NOT_SUPPORTED;
}

} // namespace

const std::string & application_name()
{
	return app_name;
}

} // namespace wivrn::inproc

xrt_result_t xrt_instance_create(struct xrt_instance_info * ii, struct xrt_instance ** out_xinst)
{
	using namespace wivrn::inproc;

	if (live_instance.load())
	{
		U_LOG_E("Only one WiVRn OpenXR instance may exist per process");
		return XRT_ERROR_MULTI_SESSION_NOT_IMPLEMENTED;
	}

	if (ii and ii->app_info.application_name[0])
		app_name = ii->app_info.application_name;

	if (const char * config = get_env("WIVRN_CONFIG"))
		wivrn::configuration::set_config_file(config);

	// Same defaults the WiVRn server applies before starting Monado; kept
	// overridable since we run inside the application's process.
	set_env_default("XRT_COMPOSITOR_SCALE_PERCENTAGE", "100");
	set_env_default("XRT_COMPOSITOR_COMPUTE", "1");

	wivrn::trace::init();

	try
	{
		auto * inst = new instance();
		live_instance = inst;
		*out_xinst = inst;
		return XRT_SUCCESS;
	}
	catch (const std::exception & e)
	{
		U_LOG_E("Failed to start the WiVRn in-process runtime: %s", e.what());
		wivrn_ipc_socket_monado.reset();
		headset_listen_socket = invalid_socket_handle;
		return XRT_ERROR_DEVICE_CREATION_FAILED;
	}
}
