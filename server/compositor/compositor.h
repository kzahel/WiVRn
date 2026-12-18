/*
 * WiVRn VR streaming
 * Copyright (C) 2026  Patrick Nicolas <patricknicolas@laposte.net>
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

// Copyright 2019-2024, Collabora, Ltd.
// Copyright 2025-2026, NVIDIA CORPORATION.

#pragma once

#include "util/comp_base.h"
#include "util/u_logging.h"

#include "encoder/encoder_settings.h"
#include "foveation.h"
#include "layer_squasher.h"
#include "pacer.h"
#include "swapchain_pin.h"
#include "utils/wivrn_vk_bundle.h"

#include "main/comp_compositor.h"

#include <array>
#include <atomic>
#include <memory>
#include <mutex>
#include <thread>

namespace wivrn
{

class wivrn_session;
class video_encoder;

class compositor : public comp_base
{
public:
	struct image
	{
		std::atomic<bool> busy = false;
		std::atomic<unsigned> encoders_pending = 0;
		image_allocation image;
		vk::raii::ImageView view_y;
		vk::raii::ImageView view_cbcr;
		// Both passes update descriptors and mapped buffers for each submission.
		layer_squasher squasher;
		wivrn::foveation foveation;
		vk::raii::CommandPool cmd_pool = nullptr;
		vk::raii::CommandBuffer cmd = nullptr;
		vk::raii::QueryPool query_pool = nullptr;
		uint64_t sem_value = 0;
		bool has_pending_timestamps = false;
		to_headset::video_stream_data_shard::view_info_t view_info{};
		uint64_t frame_index;
		swapchain_pin_set pinned_images;
	};

private:
	struct timings
	{
		std::array<float, 50> values{};
		int index = 0;
		u_var_timing var{
		        .values = {
		                .data = values.data(),
		                .index_ptr = &index,
		                .length = int(values.size()),
		        },
		        .range = 1000,
		        .dynamic_rescale = true,
		        .unit = "µs",
		};

		void add(float us);
	};

	const u_logging_level log_level;
	timings squasher_times;
	timings foveation_times;
	wivrn_session & session;
	vk_bundle vk;

	std::array<encoder_settings, 3> settings;

	std::array<image, 2> images;
	swapchain_pin_set pending_pins;
	vk::raii::Semaphore sem;
	uint64_t next_signal = 0;
	size_t next_image = 0;

	std::atomic<float> requested_refresh_rate;
	std::atomic<float> frame_rate;
	wivrn::pacer pacer;

	std::array<std::unique_ptr<video_encoder>, 3> encoders;

#ifdef __cpp_lib_atomic_lock_free_type_aliases
	using status_type = std::atomic_signed_lock_free;
#else
	using status_type = std::atomic_int8_t;
#endif
	std::array<status_type, 3> encode_requests{-1, -1, -1};
	std::array<std::jthread, 3> encoder_threads;
	unsigned encoder_thread_count() const;

	// Serialises layer_commit's frame dispatch against pause() and stop().
	std::mutex submit_mutex;
	bool paused = false;  // protected by submit_mutex
	bool stopped = false; // protected by submit_mutex
	void wait_encoders_idle();

	struct
	{
		comp_frame waited{.id = -1};
		comp_frame rendering{.id = -1};
	} frame;

	xrt_result_t begin_session(const xrt_begin_session_info * info)
	{
		return XRT_SUCCESS;
	};
	xrt_result_t end_session()
	{
		return XRT_SUCCESS;
	};

	xrt_result_t predict_frame(int64_t * out_frame_id,
	                           int64_t * out_wake_time_ns,
	                           int64_t * out_predicted_gpu_time_ns,
	                           int64_t * out_predicted_display_time_ns,
	                           int64_t * out_predicted_display_period_ns);

	xrt_result_t mark_frame(int64_t frame_id,
	                        xrt_compositor_frame_point point,
	                        int64_t when_ns);

	xrt_result_t begin_frame(int64_t frame_id)
	{
		return XRT_SUCCESS;
	}
	xrt_result_t discard_frame(int64_t frame_id);

	xrt_result_t layer_begin(const xrt_layer_frame_data * data);
	xrt_result_t layer_projection(xrt_device * xdev,
	                              xrt_swapchain * xsc[XRT_MAX_VIEWS],
	                              const xrt_layer_data * data);
	xrt_result_t layer_projection_depth(xrt_device * xdev,
	                                    xrt_swapchain * xsc[XRT_MAX_VIEWS],
	                                    xrt_swapchain * d_xsc[XRT_MAX_VIEWS],
	                                    const xrt_layer_data * data);
	xrt_result_t layer_quad(xrt_device * xdev, xrt_swapchain * xsc, const xrt_layer_data * data);
	xrt_result_t layer_cube(xrt_device * xdev, xrt_swapchain * xsc, const xrt_layer_data * data);
	xrt_result_t layer_cylinder(xrt_device * xdev, xrt_swapchain * xsc, const xrt_layer_data * data);
	xrt_result_t layer_equirect1(xrt_device * xdev, xrt_swapchain * xsc, const xrt_layer_data * data);
	xrt_result_t layer_equirect2(xrt_device * xdev, xrt_swapchain * xsc, const xrt_layer_data * data);
	xrt_result_t pin_last_accumulated_layer();

	xrt_result_t layer_commit(xrt_graphics_sync_handle_t sync_handle);

	xrt_result_t get_display_refresh_rate(float * out_display_refresh_rate_hz);

public:
	xrt_result_t request_display_refresh_rate(float display_refresh_rate_hz);

	static xrt_result_t get_view_config(xrt_compositor_native *,
	                                    xrt_view_type view_type,
	                                    xrt_view_config * out_view_config);

private:
	void destroy()
	{
		// do nothing, actually owned by wivrn_session object
	}

	int acquire_image();
	vk::Result wait_for_slot_semaphore(uint64_t value, uint64_t timeout_ns);
	bool wait_for_image(image &);
	void wait_and_unpin(image &, std::stop_token);

	void encoder_work(std::stop_token, unsigned worker);

	void send_video_stream_description();

public:
	using base_t = xrt_compositor;
	compositor(wivrn_session &);
	~compositor();

	xrt_system_compositor_info sys_info() const;

	int64_t get_frame_duration() const
	{
		return pacer.get_frame_duration();
	}

	float get_requested_refresh_rate() const
	{
		return requested_refresh_rate;
	}

	float get_framerate() const
	{
		return frame_rate;
	}
	void set_framerate(float hz);

	void set_bitrate(uint32_t);
	void update_foveation(const from_headset::foveation &);

	// Stops submitting frames to the encoders and waits until every frame
	// already submitted is encoded and handed to the network. Used before the
	// connection sockets are replaced, so no stale frame reaches a new
	// headset connection. Frames committed while paused are dropped.
	void pause();
	// Resets the encoders for a new connection and resumes frame submission.
	void resume();
	// Pauses, then joins the encoder threads. Must run while the session
	// (clock offset, connection) is still alive; idempotent.
	void stop();

	void on_feedback(const from_headset::feedback &, const clock_offset &);
};

} // namespace wivrn
