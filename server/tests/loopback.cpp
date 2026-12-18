// SPDX-License-Identifier: GPL-3.0-or-later
// Local encrypted TCP peer for Windows service integration tests. No XR
// runtime, device, or decoder. The test runner controls its lifetime.
#include "protocol_version.h"
#include "secrets.h"
#include "wivrn_sockets.h"

#include <chrono>
#include <cstdlib>
#include <iostream>
#include <thread>

using namespace wivrn;
using namespace std::chrono_literals;
using test_socket = typed_socket<TCP, to_headset::packets, from_headset::packets>;

static XrTime now()
{
	return std::chrono::duration_cast<std::chrono::nanoseconds>(
	               std::chrono::steady_clock::now().time_since_epoch())
	        .count();
}

template <typename T>
static T receive(test_socket & peer)
{
	for (;;)
	{
		if (auto packet = peer.receive_pending())
			return std::get<T>(std::move(*packet));
		if (auto packet = peer.receive())
			return std::get<T>(std::move(*packet));
		std::this_thread::sleep_for(1ms);
	}
}

static void pair_headset(test_socket & peer, const std::string & pin)
{
	auto key = crypto::key::generate_x448_keypair();
	peer.send(from_headset::crypto_handshake{protocol_version, key.public_key(), "loopback"});
	auto hello = receive<to_headset::crypto_handshake>(peer);
	if (hello.state != to_headset::crypto_handshake::crypto_state::pin_needed)
		throw std::runtime_error("Expected fresh pairing");

	crypto::smp smp;
	peer.send(from_headset::pin_check_1{smp.step1(pin)});
	peer.send(from_headset::pin_check_3{smp.step3(receive<to_headset::pin_check_2>(peer).message)});
	if (!smp.step5(receive<to_headset::pin_check_4>(peer).message))
		throw std::runtime_error("PIN mismatch");

	auto server = crypto::key::from_public_key(hello.public_key);
	secrets s{key, server, pin};
	peer.set_aes_key_and_ivs(s.control_key, s.control_iv_to_headset, s.control_iv_from_headset);
	peer.send(from_headset::crypto_handshake{});
	receive<to_headset::handshake>(peer);
	peer.send(from_headset::handshake{});
	receive<to_headset::handshake>(peer);

	from_headset::headset_info_packet info{};
	info.render_eye_width = info.render_eye_height = 768;
	info.stream_eye_width = info.stream_eye_height = 512;
	info.available_refresh_rates = {72};
	info.settings.preferred_refresh_rate = 72;
	info.settings.bitrate_bps = 10000000;
	info.passthrough = true;
	info.supported_codecs = {{video_codec::h265, false}};
	info.system_name = "loopback";
	// Exercise the host audio backend; samples are counted, not played.
	info.speaker = from_headset::headset_info_packet::audio_description{.num_channels = 2, .sample_rate = 48000};
	peer.send(std::move(info));
}

static void send_pose(test_socket & peer)
{
	from_headset::tracking pose{};
	pose.timestamp = pose.production_timestamp = now();
	pose.view_flags = XR_VIEW_STATE_ORIENTATION_VALID_BIT | XR_VIEW_STATE_POSITION_VALID_BIT |
	                  XR_VIEW_STATE_ORIENTATION_TRACKED_BIT | XR_VIEW_STATE_POSITION_TRACKED_BIT;
	for (int i = 0; i < 2; ++i)
	{
		pose.views[i].pose = {{0, 0, 0, 1}, {i ? 0.032f : -0.032f, 0, 0}};
		pose.views[i].fov = {-0.8f, 0.8f, 0.8f, -0.8f};
	}
	pose.device_poses.push_back({
	        .pose = {{0, 0, 0, 1}, {0, 1.6f, 0}},
	        .device = device_id::HEAD,
	        .flags = from_headset::orientation_valid | from_headset::position_valid |
	                 from_headset::orientation_tracked | from_headset::position_tracked,
	});
	peer.send(std::move(pose));
}

int main() try
{
	const char * pin = std::getenv("WIVRN_PAIRING_PIN");
	if (!pin)
		throw std::runtime_error("Missing test PIN");
	sockaddr_in address{};
	address.sin_family = AF_INET;
	address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	address.sin_port = htons(9757);
	test_socket peer(address);
	pair_headset(peer, pin);
	XrTime next_pose = 0;
	unsigned queries = 0;
	size_t audio_packets = 0;
	size_t audio_bytes = 0;
	for (;;)
	{
		if (now() >= next_pose)
		{
			send_pose(peer);
			next_pose = now() + 10000000;
		}

		auto packet = peer.receive_pending();
		if (!packet)
			packet = peer.receive();
		if (!packet)
		{
			std::this_thread::sleep_for(1ms);
			continue;
		}

		if (auto query = std::get_if<to_headset::timesync_query>(&*packet))
		{
			peer.send(from_headset::timesync_response{query->query, now()});
			// The host clock estimator needs 100 samples for valid poses.
			if (++queries == 105)
				std::cout << "clock samples ready" << std::endl;
		}
		if (auto video = std::get_if<to_headset::video_stream_data_shard>(&*packet);
		    video && video->timing_info && !video->payload.empty())
		{
			// Simulate delivery to the decoder to acknowledge IDRs.
			peer.send(from_headset::feedback{
			        .frame_index = video->frame_idx,
			        .stream_index = video->stream_item_idx,
			        .sent_to_decoder = now(),
			});
			std::cout << "stream " << int(video->stream_item_idx) << " frame " << video->frame_idx << std::endl;
		}
		if (auto audio = std::get_if<to_headset::audio_stream_description>(&*packet); audio && audio->speaker)
			std::cout << "audio speaker " << int(audio->speaker->num_channels) << " ch "
			          << audio->speaker->sample_rate << " Hz" << std::endl;
		if (auto audio = std::get_if<audio_data>(&*packet))
		{
			audio_bytes += audio->payload.size();
			if (++audio_packets % 200 == 1)
				std::cout << "audio packets " << audio_packets << " bytes " << audio_bytes << std::endl;
		}
	}
}
catch (const std::exception & e)
{
	std::cerr << "Loopback ended: " << e.what() << "\n";
	return 1;
}
