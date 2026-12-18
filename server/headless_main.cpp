/*
 * WiVRn VR streaming
 * Copyright (C) 2026  OpenAI
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 */

#include "driver/configuration.h"
#include "driver/wivrn_connection.h"
#include "ipc_server_cb.h"
#include "protocol_version.h"
#include "utils/overloaded.h"
#include "util/u_file.h"
#include "util/u_trace_marker.h"
#include "xrt/xrt_config_build.h"
#include "version.h"
#include "wivrn_config.h"
#include "wivrn_ipc.h"
#include "wivrn_packets.h"
#include "wivrn_sockets.h"

#include "server/ipc_server_interface.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cinttypes>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <map>
#include <mutex>
#include <optional>
#include <random>
#include <stop_token>
#include <string_view>
#include <thread>

#if defined(_WIN32)
#include "mdns_windows.h"
#define WIVRN_HEADLESS_MDNS 1
#include <windows.h>
using control_pollfd = WSAPOLLFD;

int
poll_control_fds(control_pollfd * fds, size_t count, int timeout_ms)
{
	return WSAPoll(fds, static_cast<ULONG>(count), timeout_ms);
}
#else
#if defined(__APPLE__)
#include "mdns_apple.h"
#define WIVRN_HEADLESS_MDNS 1
#endif
#include <cerrno>
#include <csignal>
#include <poll.h>
using control_pollfd = pollfd;

int
poll_control_fds(control_pollfd * fds, size_t count, int timeout_ms)
{
	return poll(fds, count, timeout_ms);
}
#endif

extern "C"
{
	int listen_socket = -1;
	extern native_socket_t headset_listen_socket;
}

std::optional<wivrn::typed_socket<wivrn::UnixDatagram, to_monado::packets, from_monado::packets>> wivrn_ipc_socket_monado;

namespace
{
std::optional<wivrn::typed_socket<wivrn::UnixDatagram, from_monado::packets, to_monado::packets>> wivrn_ipc_socket_headless;
std::unique_ptr<wivrn::TCPListener> headset_listener;

void
set_environment_variable(const char * name, const char * value, bool overwrite)
{
#if defined(_WIN32)
	if (!overwrite && std::getenv(name) != nullptr)
		return;

	_putenv_s(name, value);
#else
	setenv(name, value, overwrite);
#endif
}

#ifdef _WIN32
std::atomic_bool console_stop;
std::atomic_bool shutdown_complete;

BOOL WINAPI console_handler(DWORD event)
{
	if (event != CTRL_C_EVENT && event != CTRL_BREAK_EVENT && event != CTRL_CLOSE_EVENT)
		return FALSE;

	console_stop = true;
	// Windows terminates the process when the close handler returns.
	if (event == CTRL_CLOSE_EVENT)
		while (!shutdown_complete)
			Sleep(10);
	return TRUE;
}

struct console_control
{
	console_control()
	{
		SetConsoleCtrlHandler(console_handler, TRUE);
	}

	~console_control()
	{
		SetConsoleCtrlHandler(console_handler, FALSE);
		shutdown_complete = true;
	}
};

void monitor_stop(std::stop_token done, std::stop_source shutdown)
{
	// Detached hosts may have no stdin (or NUL). Only watch redirected
	// input, without a blocking getline that could prevent thread teardown.
	HANDLE input = GetStdHandle(STD_INPUT_HANDLE);
	DWORD type = GetFileType(input);
	std::string line;
	while (!done.stop_requested())
	{
		if (console_stop)
			break;

		DWORD available = 0;
		if (type == FILE_TYPE_PIPE && !PeekNamedPipe(input, nullptr, 0, nullptr, &available, nullptr))
			break; // EOF
		if (type == FILE_TYPE_DISK || available)
		{
			char c;
			DWORD read;
			if (!ReadFile(input, &c, 1, &read, nullptr) || !read)
				break;
			if (c == '\n')
			{
				if (line == "stop")
					break;
				line.clear();
			}
			else if (c != '\r' && line.size() < 5)
				line += c;
			continue;
		}
		Sleep(50);
	}
	if (!done.stop_requested())
		shutdown.request_stop();
}
#else
volatile sig_atomic_t posix_stop_requested = 0;

void posix_signal_handler(int)
{
	posix_stop_requested = 1;
}

void install_posix_signal_handlers()
{
	struct sigaction sa{};
	sa.sa_handler = posix_signal_handler;
	sigemptyset(&sa.sa_mask);
	sa.sa_flags = SA_RESETHAND;
	sigaction(SIGTERM, &sa, nullptr);
	sigaction(SIGINT, &sa, nullptr);
}
#endif

bool env_flag(const char * name)
{
	const char * value = std::getenv(name);
	std::string_view v = value ? value : "";
	return !v.empty() && v != "0" && v != "false" && v != "FALSE" && v != "no";
}

#if defined(_WIN32) && WIVRN_USE_WASAPI
constexpr bool default_enable_audio = true;
#else
constexpr bool default_enable_audio = false;
#endif

// Like the Avahi publication of the full server: advertise _wivrn._tcp
// while waiting for a headset, withdraw it while a headset is connected.
class service_publisher
{
public:
	void enable()
	{
		std::lock_guard lock(mutex);
		enabled = true;
	}

	// Withdraws the service and ignores later publish() calls.
	void disable()
	{
		std::lock_guard lock(mutex);
		enabled = false;
#ifdef WIVRN_HEADLESS_MDNS
		publisher.reset();
#endif
	}

	void publish()
	{
		std::lock_guard lock(mutex);
#ifdef WIVRN_HEADLESS_MDNS
		if (!enabled || publisher)
			return;

		// Discovery is optional: no failure here may escape into main or
		// the control thread.
		try
		{
			wivrn::configuration config;
			if (config.publication == wivrn::service_publication::none)
			{
				std::cerr << "mDNS: service publication disabled by configuration\n";
				enabled = false;
				return;
			}

			// Same TXT records as the Avahi publication in main.cpp.
			char protocol_string[17];
			snprintf(protocol_string, sizeof(protocol_string), "%016" PRIx64, wivrn::protocol_version);
			std::map<std::string, std::string> txt = {
			        {"protocol", protocol_string},
			        {"version", wivrn::display_version()},
			        {"cookie", wivrn::server_cookie()},
			};
			publisher.emplace(config.hostname, "_wivrn._tcp", uint16_t(config.port), txt);
		}
		catch (const std::exception & e)
		{
			std::cerr << "mDNS: cannot publish _wivrn._tcp (" << e.what()
			          << "), direct and USB connections still work\n";
		}
		catch (...)
		{
			std::cerr << "mDNS: cannot publish _wivrn._tcp, direct and USB connections still work\n";
		}
#endif
	}

	void unpublish()
	{
		std::lock_guard lock(mutex);
#ifdef WIVRN_HEADLESS_MDNS
		publisher.reset();
#endif
	}

private:
	std::mutex mutex;
	bool enabled = false;
#ifdef WIVRN_HEADLESS_MDNS
	std::optional<wivrn::mdns_publisher> publisher;
#endif
};

service_publisher mdns;

// Withdraws the service on every exit path of main, before static teardown.
struct service_publisher_scope
{
	explicit service_publisher_scope(bool enable)
	{
		if (enable)
			mdns.enable();
	}
	~service_publisher_scope()
	{
		mdns.disable();
	}
};

void
print_usage(const char * argv0)
{
	std::cerr << "Usage: " << argv0 << " [--config FILE] [--no-encrypt] [--enable-audio|--no-audio] [--no-mdns] [--pin NNNNNN] [--help]\n";
}

struct options
{
	std::optional<std::filesystem::path> config_file;
	bool no_encrypt = env_flag("WIVRN_NO_ENCRYPT");
	bool enable_audio = default_enable_audio;
	bool publish = true;
	std::string pin;
};

bool
parse_args(int argc, char * argv[], options & opts)
{
	auto & [config_file, no_encrypt, enable_audio, publish, pin] = opts;
	for (int i = 1; i < argc; ++i)
	{
		std::string_view arg = argv[i];
		if (arg == "--help" || arg == "-h")
		{
			print_usage(argv[0]);
			return false;
		}

		if (arg == "--pin" && i + 1 < argc)
		{
			pin = argv[++i];
			if (pin.empty())
				throw std::invalid_argument("Missing PIN");
			continue;
		}

		if (arg == "--no-encrypt")
		{
			no_encrypt = true;
			continue;
		}

		if (arg == "--enable-audio")
		{
			enable_audio = true;
			continue;
		}

		if (arg == "--no-audio")
		{
			enable_audio = false;
			continue;
		}

		if (arg == "--no-mdns")
		{
			publish = false;
			continue;
		}

		if ((arg == "--config" || arg == "-f") && i + 1 < argc)
		{
			config_file = argv[++i];
			continue;
		}

		std::cerr << "Unknown argument: " << arg << "\n";
		print_usage(argv[0]);
		throw std::invalid_argument("Invalid command line");
	}

	return true;
}

std::string
generate_pairing_pin()
{
	std::random_device rd;
	std::mt19937 gen(rd());
	std::uniform_int_distribution<> distrib(0, 999999);

	char buffer[7];
	snprintf(buffer, sizeof(buffer), "%06d", distrib(gen));
	return buffer;
}

wivrn::wivrn_connection::encryption_state
choose_encryption_state(bool no_encrypt, bool fixed_pin)
{
	if (no_encrypt)
		return wivrn::wivrn_connection::encryption_state::disabled;
	if (fixed_pin || env_flag("WIVRN_PAIRING") || wivrn::known_keys().empty())
		return wivrn::wivrn_connection::encryption_state::pairing;
	return wivrn::wivrn_connection::encryption_state::enabled;
}

void
log_control_packet(const from_monado::packets & packet)
{
	std::visit(
	        utils::overloaded{
	                [](const wivrn::from_headset::headset_info_packet & info) {
		                std::cerr << "Headset connected: system='" << info.system_name << "' refresh-rates=" << info.available_refresh_rates.size() << "\n";
	                },
	                [](const wivrn::from_headset::settings_changed & settings) {
		                std::cerr << "Settings changed: fps=" << settings.preferred_refresh_rate << " bitrate=" << settings.bitrate_bps << "\n";
	                },
	                [](const wivrn::from_headset::start_app & request) {
		                std::cerr << "Headset requested app launch: " << request.app_id << " (ignored by headless host)\n";
	                },
	                [](const wivrn::from_headset::stream_tab_changed &) {
		                std::cerr << "Client stream tab changed\n";
	                },
	                [](const from_monado::headset_connected &) {
		                std::cerr << "Monado-side session reported headset connected\n";
		                mdns.unpublish();
	                },
	                [](const from_monado::headset_disconnected &) {
		                std::cerr << "Monado-side session reported headset disconnected\n";
		                mdns.publish();
	                },
	                [](const from_monado::server_error & err) {
		                std::cerr << "Server error from session: " << err.where << ": " << err.message << "\n";
	                },
	        },
	        packet);
}

void
drain_control_packets(std::stop_token stop)
{
	control_pollfd fd{
	        .fd = static_cast<decltype(control_pollfd{}.fd)>(wivrn_ipc_socket_headless->get_fd()),
	        .events = POLLIN,
	        .revents = 0,
	};

	while (!stop.stop_requested())
	{
		fd.revents = 0;
		if (poll_control_fds(&fd, 1, 100) < 0)
		{
#if !defined(_WIN32)
			if (errno == EINTR)
				continue;
#endif
			perror("poll");
			return;
		}

		if (fd.revents & POLLIN)
		{
			auto packet = wivrn_ipc_socket_headless->receive();
			if (packet)
				log_control_packet(*packet);
		}
	}
}

void
configure_server_environment()
{
	set_environment_variable("XRT_COMPOSITOR_SCALE_PERCENTAGE", "100", true);
	set_environment_variable("XRT_COMPOSITOR_COMPUTE", "1", true);
	set_environment_variable("AMD_DEBUG", "lowlatencyenc", false);
	set_environment_variable("INTEL_DEBUG", "noccs", false);
}

#if !defined(_WIN32)
// Monado binds its IPC socket at <runtime dir>/XRT_IPC_MSG_SOCK_FILENAME but
// only creates the runtime dir itself (and only for some fallbacks), never the
// "wivrn/" subdirectory. Resolve the path the same way Monado does and create
// the parent so a fresh XDG_RUNTIME_DIR does not fail with ENOENT on bind().
bool
ensure_ipc_socket_directory()
{
	char sock_file[PATH_MAX];
	int size = u_file_get_path_in_runtime_dir(XRT_IPC_MSG_SOCK_FILENAME, sock_file, sizeof(sock_file));
	if (size <= 0 || size >= static_cast<int>(sizeof(sock_file)))
	{
		std::cerr << "Could not resolve Monado IPC socket path\n";
		return false;
	}

	auto dir = std::filesystem::path(sock_file, sock_file + size).parent_path();
	std::error_code ec;
	std::filesystem::create_directories(dir, ec);
	if (ec)
	{
		std::cerr << "Could not create IPC socket directory " << dir << ": " << ec.message() << "\n";
		return false;
	}
	return true;
}
#endif

// Incorrect PINs delay the next attempt by 1, 2, 4 ... 60 s. After the
// limit, pairing stays closed until restart so a PIN cannot be brute-forced.
constexpr int max_pin_failures = 10;
constexpr std::chrono::milliseconds max_pin_delay = std::chrono::seconds(60);

void
sleep_unless_stopped(std::stop_token stop_token, std::chrono::milliseconds duration)
{
	auto deadline = std::chrono::steady_clock::now() + duration;
	while (!stop_token.stop_requested() && std::chrono::steady_clock::now() < deadline)
	{
#if !defined(_WIN32)
		if (posix_stop_requested)
			return;
#endif
		std::this_thread::sleep_for(std::chrono::milliseconds(100));
	}
}

int
wait_for_initial_connection(std::stop_token stop_token, wivrn::wivrn_connection::encryption_state state, const std::string & pin)
{
	wivrn::configuration config;
	headset_listener = std::make_unique<wivrn::TCPListener>(config.port);
	headset_listen_socket = headset_listener->get_fd();
	mdns.publish();

	int pin_failures = 0;
	while (!stop_token.stop_requested())
	{
#if !defined(_WIN32)
		if (posix_stop_requested)
			break;
#endif
		try
		{
			std::cerr << "Waiting for initial headset connection on TCP port " << config.port << "\n";
			control_pollfd fd{
			        .fd = static_cast<decltype(control_pollfd{}.fd)>(headset_listen_socket),
			        .events = POLLIN,
			        .revents = 0,
			};
			while (!stop_token.stop_requested())
			{
#if !defined(_WIN32)
				if (posix_stop_requested)
					return EXIT_FAILURE;
#endif
				fd.revents = 0;
				int ready = poll_control_fds(&fd, 1, 100);
				if (ready == 0)
					continue;
				if (ready < 0)
				{
#if !defined(_WIN32)
					if (errno == EINTR)
						continue;
#endif
					std::cerr << "Headset listener poll failed\n";
					return EXIT_FAILURE;
				}
				break;
			}
			if (stop_token.stop_requested())
				break;
#if !defined(_WIN32)
			if (posix_stop_requested)
				break;
#endif
			if (!(fd.revents & POLLIN))
			{
				std::cerr << "Headset listener poll failed\n";
				return EXIT_FAILURE;
			}
			auto tcp = headset_listener->accept().first;
			connection = std::make_unique<wivrn::wivrn_connection>(stop_token, state, pin, std::move(tcp));
			connection->disable_pairing();
			std::cerr << "Initial headset handshake completed\n";
			return EXIT_SUCCESS;
		}
		catch (const wivrn::incorrect_pin &)
		{
			++pin_failures;
			if (pin_failures >= max_pin_failures)
			{
				state = wivrn::wivrn_connection::encryption_state::enabled;
				std::cerr << "Incorrect pairing PIN " << pin_failures
				          << " times, pairing disabled until restart (known headsets may still connect)\n";
				continue;
			}
			auto delay = std::min<std::chrono::milliseconds>(std::chrono::seconds(1 << std::min(pin_failures - 1, 6)), max_pin_delay);
			std::cerr << "Incorrect pairing PIN (" << pin_failures << "/" << max_pin_failures
			          << "), next attempt allowed in " << delay.count() / 1000 << " s\n";
			sleep_unless_stopped(stop_token, delay);
		}
		catch (const std::exception & e)
		{
			std::cerr << "Initial headset connection failed: " << e.what() << "\n";
		}
	}

	return EXIT_FAILURE;
}
} // namespace

int
main(int argc, char * argv[]) try
{
	options opts;
	if (const char * value = std::getenv("WIVRN_PAIRING_PIN"))
		opts.pin = value;
	if (!parse_args(argc, argv, opts))
		return EXIT_SUCCESS;
	auto & [config_file, no_encrypt, enable_audio, publish, pin] = opts;

	if (!pin.empty() && (pin.size() != 6 || pin.find_first_not_of("0123456789") != std::string::npos))
		throw std::invalid_argument("Pairing PIN must be exactly six digits");
	if (config_file)
		wivrn::configuration::set_config_file(*config_file);

	std::cerr << "WiVRn " << wivrn::display_version() << " headless host starting\n";
	std::cerr << "Headless audio " << (enable_audio ? "enabled" : "disabled") << "\n";
#ifdef WIVRN_HEADLESS_MDNS
	std::cerr << "mDNS service publication " << (publish ? "enabled" : "disabled") << "\n";
#endif

	try
	{
		auto [headless_socket, monado_socket] = wivrn::make_local_datagram_pair();
		wivrn_ipc_socket_headless.emplace(std::move(headless_socket));
		wivrn_ipc_socket_monado.emplace(std::move(monado_socket));
	}
	catch (const std::exception & e)
	{
		std::cerr << "Failed to create headless control socket pair: " << e.what() << "\n";
		return EXIT_FAILURE;
	}

	std::stop_source stop_source;
#ifdef _WIN32
	console_control console;
	std::jthread monitor(monitor_stop, stop_source);
#else
	install_posix_signal_handlers();
#endif
	service_publisher_scope publication(publish);
	std::jthread control_thread(drain_control_packets);

	u_trace_marker_init();

	auto state = choose_encryption_state(no_encrypt, !pin.empty());
	if (state == wivrn::wivrn_connection::encryption_state::pairing)
	{
		if (pin.empty())
			pin = generate_pairing_pin();
		std::cerr << "Headset pairing enabled. PIN: " << pin << "\n";
	}
	else if (state == wivrn::wivrn_connection::encryption_state::disabled)
	{
		std::cerr << "Encryption disabled for headless host\n";
	}
	else
	{
		std::cerr << "Pairing disabled, only known headsets may connect\n";
	}

	// The Monado system needs the negotiated display and codec properties.
	// Publish its pipe only after a successful headset handshake.
	if (wait_for_initial_connection(stop_source.get_token(), state, pin) != EXIT_SUCCESS)
	{
#if !defined(_WIN32)
		if (posix_stop_requested)
			return EXIT_SUCCESS;
#endif
		return stop_source.stop_requested() ? EXIT_SUCCESS : EXIT_FAILURE;
	}
	mdns.unpublish();
#if !defined(_WIN32)
	if (posix_stop_requested)
		return EXIT_SUCCESS;
#endif

	configure_server_environment();
	set_environment_variable("WIVRN_HEADLESS_ENABLE_AUDIO", enable_audio ? "1" : "0", true);

#if !defined(_WIN32)
	if (!ensure_ipc_socket_directory())
		return EXIT_FAILURE;
#endif

	wivrn::ipc_server_cb server_cb;
#ifdef _WIN32
	server_cb.shutdown = stop_source.get_token();
#endif
	ipc_server_main_info server_info{
	        .udgci =
	                {
	                        .window_title = "WiVRn Headless",
	                        .open = U_DEBUG_GUI_OPEN_NEVER,
	                },
	        .exit_on_disconnect = false,
	        .no_stdin = true,
	};

	return ipc_server_main_common(&server_info, &server_cb, &server_cb);
}
catch (const std::exception & e)
{
	std::cerr << "Headless host failed: " << e.what() << "\n";
	return EXIT_FAILURE;
}
