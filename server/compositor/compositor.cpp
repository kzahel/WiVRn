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

#include "compositor.h"

// Monado includes
#include "driver/xrt_cast.h"
#include "main/comp_frame.h"
#include "util/comp_render_helpers.h"
#include "util/comp_vulkan.h"
#include "util/u_debug.h"
#include "util/u_handles.h"
#include "util/u_time.h"
#include "vk/vk_helpers.h"

#include "driver/wivrn_session.h"
#include "encoder/video_encoder.h"
#include "wivrn_config.h"
#include "inplace_vector.hpp"
#include "utils/method.h"
#include "utils/wivrn_trace.h"
#if WIVRN_USE_VIDEOTOOLBOX
#include "utils/apple_vulkan_metal_bridge.h"
#endif

#include "xrt/xrt_config_build.h" // IWYU pragma: keep

#include <chrono>

#ifdef XRT_FEATURE_RENDERDOC
#include "renderdoc_app.h"

static auto renderdoc()
{
	auto x = []() {
		RENDERDOC_API_1_5_0 * rdoc_api = nullptr;
		const char * env = std::getenv("ENABLE_VULKAN_RENDERDOC_CAPTURE");
		if (not env or env != std::string_view("1"))
			return rdoc_api;
		void * mod = dlopen("librenderdoc.so", RTLD_NOW | RTLD_NOLOAD);
		if (mod)
		{
			pRENDERDOC_GetAPI RENDERDOC_GetAPI = (pRENDERDOC_GetAPI)dlsym(mod, "RENDERDOC_GetAPI");
			XRT_MAYBE_UNUSED int ret = RENDERDOC_GetAPI(eRENDERDOC_API_Version_1_5_0, (void **)&rdoc_api);
			assert(ret == 1);
		}
		return rdoc_api;
	};
	static auto res = x();
	return res;
}
#endif

DEBUG_GET_ONCE_LOG_OPTION(log, "XRT_COMPOSITOR_LOG", U_LOGGING_INFO)

namespace details
{
template <auto Method, typename Result, typename... Args>
struct method_trait<Method, Result (wivrn::compositor::*)(Args...)>
{
	static Result magic(xrt_compositor * arg, Args... args)
	{
		return std::invoke(
		        Method,
		        static_cast<wivrn::compositor *>(reinterpret_cast<struct comp_base *>(arg)),
		        args...);
	}
};

} // namespace details

namespace
{
const comp_swapchain_image & get_layer_image(const comp_layer & layer, uint32_t swapchain_index, uint32_t image_index)
{
	return reinterpret_cast<struct comp_swapchain *>(comp_layer_get_swapchain(&layer, swapchain_index))->images[image_index];
}

std::array<vk::Format, 3> image_formats(int bit_depth)
{
	switch (bit_depth)
	{
		case 8:
			return {
			        vk::Format::eR8Unorm,
			        vk::Format::eR8G8Unorm,
			        vk::Format::eG8B8R82Plane420Unorm,
			};
		case 10:
			return {
			        vk::Format::eR16Unorm,
			        vk::Format::eR16G16Unorm,
			        vk::Format::eG10X6B10X6R10X62Plane420Unorm3Pack16,
			};
	}
	throw std::runtime_error(std::format("Unsupported bit depth {}", bit_depth));
}

std::array<wivrn::compositor::image, 2> make_images(
        wivrn::vk_bundle & vk, std::span<wivrn::encoder_settings> encoders, vk::Extent3D render_size)
{
#if WIVRN_USE_VIDEOTOOLBOX
	if (encoders[0].encoder_name == wivrn::encoder_videotoolbox)
	{
		auto make_rgba_image = [&] {
			image_allocation image{
			        vk.device,
			        {
			                .imageType = vk::ImageType::e2D,
			                .format = wivrn::apple_vulkan_metal_bridge::source_format,
			                .extent = {encoders[0].width, encoders[0].height, 1},
			                .mipLevels = 1,
			                .arrayLayers = 3, // left, right, packed alpha
			                .samples = vk::SampleCountFlagBits::e1,
			                .usage = vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eTransferSrc |
			                         vk::ImageUsageFlagBits::eSampled,
			        },
			        VmaAllocationCreateInfo{.usage = VMA_MEMORY_USAGE_AUTO},
			        "VideoToolbox compositor RGBA image",
			};
			auto view = vk.device.createImageView({
			        .image = vk::Image(image),
			        .viewType = vk::ImageViewType::e2DArray,
			        .format = wivrn::apple_vulkan_metal_bridge::source_format,
			        .subresourceRange = {.aspectMask = vk::ImageAspectFlagBits::eColor, .levelCount = 1, .layerCount = 3},
			});
			return wivrn::compositor::image{
			        .image{std::move(image)},
			        .view_y{std::move(view)},
			        .view_cbcr = nullptr,
			        .squasher{vk, render_size},
			        .foveation{vk, {encoders[0].width, encoders[0].height, 1}, true},
			};
		};
		return {make_rgba_image(), make_rgba_image()};
	}
#endif

	auto formats = image_formats(encoders[0].bit_depth);

	vk::StructureChain image_info{
	        vk::ImageCreateInfo{
	                .flags = vk::ImageCreateFlagBits::eExtendedUsage | vk::ImageCreateFlagBits::eMutableFormat,
	                .imageType = vk::ImageType::e2D,
	                .format = formats.back(),
	                .extent = {
	                        .width = encoders[0].width,
	                        .height = encoders[0].height,
	                        .depth = 1,
	                },
	                .mipLevels = 1,
	                .arrayLayers = 3, // left, right then alpha
	                .samples = vk::SampleCountFlagBits::e1,
	                .usage = vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eTransferSrc,
	        },
	        vk::ImageFormatListCreateInfo{
	                .viewFormatCount = formats.size(),
	                .pViewFormats = formats.data(),
	        },
	};
#if WIVRN_USE_VULKAN_ENCODE
	if (
	        std::get<vk::PhysicalDeviceVideoMaintenance1FeaturesKHR>(vk.feat).videoMaintenance1 and
	        std::ranges::contains(
	                encoders,
	                wivrn::encoder_vulkan,
	                &wivrn::encoder_settings::encoder_name))
	{
		image_info.get().flags |= vk::ImageCreateFlagBits::eVideoProfileIndependentKHR;
		image_info.get().usage |= vk::ImageUsageFlagBits::eVideoEncodeSrcKHR;
	}
#endif

	auto make_image = [&](int i) {
		vk::ImageViewUsageCreateInfo usage{
		        .usage = vk::ImageUsageFlagBits::eStorage,
		};
		image_allocation image{
		        vk.device,
		        image_info.get(),
		        VmaAllocationCreateInfo{.usage = VMA_MEMORY_USAGE_AUTO},
		        std::format("compositor YCbCr image {}", i),
		};
		vk::Image vk_image = image;
		return wivrn::compositor::image{
		        .image{std::move(image)},
		        .view_y{
		                vk.device,
		                {
		                        .pNext = &usage,
		                        .image = vk_image,
		                        .viewType = vk::ImageViewType::e2DArray,
		                        .format = formats[0],
		                        .subresourceRange = {
		                                .aspectMask = vk::ImageAspectFlagBits::ePlane0,
		                                .levelCount = 1,
		                                .layerCount = image_info.get().arrayLayers,
		                        },
		                },
		        },
		        .view_cbcr{
		                vk.device,
		                {
		                        .pNext = &usage,
		                        .image = vk_image,
		                        .viewType = vk::ImageViewType::e2DArray,
		                        .format = formats[1],
		                        .subresourceRange = {
		                                .aspectMask = vk::ImageAspectFlagBits::ePlane1,
		                                .levelCount = 1,
		                                .layerCount = image_info.get().arrayLayers,
		                        },
		                },
		        },
		        .squasher{vk, render_size},
		        .foveation{vk, image_info.get().extent, false},
		};
	};

	return {make_image(0), make_image(1)};
}

vk::raii::Semaphore make_semaphore(wivrn::vk_bundle & vk)
{
	vk::raii::Semaphore res{
	        vk.device,
	        vk::StructureChain{
	                vk::SemaphoreCreateInfo{},
	                vk::SemaphoreTypeCreateInfo{
	                        .semaphoreType = vk::SemaphoreType::eTimeline,
	                },
	        }
	                .get(),
	};
	vk.name(res, "compositor semaphore");
	return res;
}

vk::Extent3D render_extent(const wivrn::from_headset::headset_info_packet & info)
{
	return {
	        .width = info.render_eye_width,
	        .height = info.render_eye_height,
	        .depth = 1,
	};
}

} // namespace

namespace wivrn
{

void compositor::timings::add(float us)
{
	int index = this->index;
	this->index = (this->index + 1) % values.size();
	values[index] = us;
}

xrt_result_t compositor::predict_frame(int64_t * out_frame_id,
                                       int64_t * out_wake_time_ns,
                                       int64_t * out_predicted_gpu_time_ns,
                                       int64_t * out_predicted_display_time_ns,
                                       int64_t * out_predicted_display_period_ns)
{
	int64_t frame_id = -1;
	int64_t wake_up_time_ns = 0;
	int64_t present_slop_ns = 0;
	int64_t desired_present_time_ns = 0;
	int64_t predicted_display_time_ns = 0;
	pacer.predict(
	        frame_id,
	        wake_up_time_ns,
	        desired_present_time_ns,
	        present_slop_ns,
	        predicted_display_time_ns);

	frame.waited.id = frame_id;
	frame.waited.desired_present_time_ns = desired_present_time_ns;
	frame.waited.present_slop_ns = present_slop_ns;
	frame.waited.predicted_display_time_ns = predicted_display_time_ns;

	*out_frame_id = frame_id;
	*out_wake_time_ns = wake_up_time_ns;
	*out_predicted_gpu_time_ns = desired_present_time_ns; // Not quite right but close enough.
	*out_predicted_display_time_ns = predicted_display_time_ns;
	*out_predicted_display_period_ns = pacer.get_frame_duration();
	return XRT_SUCCESS;
}

xrt_result_t compositor::mark_frame(int64_t frame_id,
                                    xrt_compositor_frame_point point,
                                    int64_t when_ns)
{
	switch (point)
	{
		case XRT_COMPOSITOR_FRAME_POINT_WOKE:
			trace::instant_feedback("wake_up", when_ns, frame_id);
			return XRT_SUCCESS;
		default:
			assert(false);
	}
	return XRT_ERROR_VULKAN;
}

xrt_result_t compositor::discard_frame(int64_t frame_id)
{
	// Prediction consumed this ID, but the decoder cannot depend on it.
	if (session.connected())
	{
		for (auto & encoder: encoders)
			encoder->mark_dropped(frame_id);
	}
	if (frame.waited.id == frame_id)
		comp_frame_clear_locked(&frame.waited);
	return XRT_SUCCESS;
}

xrt_result_t compositor::layer_begin(const xrt_layer_frame_data * data)
{
	pending_pins.unpin();
	return comp_layer_accum_begin(&layer_accum, data);
}

xrt_result_t compositor::pin_last_accumulated_layer()
{
	assert(layer_accum.layer_count > 0);
	const uint32_t idx = layer_accum.layer_count - 1;
	if (not pending_pins.pin_layer(layer_accum.layers[idx]))
	{
		U_LOG_W("Rejecting layer #%u with invalid swapchain or out-of-range image index", idx);
		layer_accum.layer_count = idx;
		return XRT_ERROR_INVALID_ARGUMENT;
	}
	return XRT_SUCCESS;
}

xrt_result_t compositor::layer_projection(xrt_device * xdev,
                                          xrt_swapchain * xsc[XRT_MAX_VIEWS],
                                          const xrt_layer_data * data)
{
	if (layer_accum.layer_count >= XRT_MAX_LAYERS)
		return XRT_ERROR_INVALID_ARGUMENT;
	xrt_result_t xret = comp_layer_accum_projection(&layer_accum, xsc, data);
	if (xret != XRT_SUCCESS)
		return xret;
	return pin_last_accumulated_layer();
}

xrt_result_t compositor::layer_projection_depth(xrt_device * xdev,
                                                xrt_swapchain * xsc[XRT_MAX_VIEWS],
                                                xrt_swapchain * d_xsc[XRT_MAX_VIEWS],
                                                const xrt_layer_data * data)
{
	if (layer_accum.layer_count >= XRT_MAX_LAYERS)
		return XRT_ERROR_INVALID_ARGUMENT;
	xrt_result_t xret = comp_layer_accum_projection_depth(&layer_accum, xsc, d_xsc, data);
	if (xret != XRT_SUCCESS)
		return xret;
	return pin_last_accumulated_layer();
}

xrt_result_t compositor::layer_quad(xrt_device * xdev, xrt_swapchain * xsc, const xrt_layer_data * data)
{
	if (layer_accum.layer_count >= XRT_MAX_LAYERS)
		return XRT_ERROR_INVALID_ARGUMENT;
	xrt_result_t xret = comp_layer_accum_quad(&layer_accum, xsc, data);
	if (xret != XRT_SUCCESS)
		return xret;
	return pin_last_accumulated_layer();
}

xrt_result_t compositor::layer_cube(xrt_device * xdev, xrt_swapchain * xsc, const xrt_layer_data * data)
{
	if (layer_accum.layer_count >= XRT_MAX_LAYERS)
		return XRT_ERROR_INVALID_ARGUMENT;
	xrt_result_t xret = comp_layer_accum_cube(&layer_accum, xsc, data);
	if (xret != XRT_SUCCESS)
		return xret;
	return pin_last_accumulated_layer();
}

xrt_result_t compositor::layer_cylinder(xrt_device * xdev, xrt_swapchain * xsc, const xrt_layer_data * data)
{
	if (layer_accum.layer_count >= XRT_MAX_LAYERS)
		return XRT_ERROR_INVALID_ARGUMENT;
	xrt_result_t xret = comp_layer_accum_cylinder(&layer_accum, xsc, data);
	if (xret != XRT_SUCCESS)
		return xret;
	return pin_last_accumulated_layer();
}

xrt_result_t compositor::layer_equirect1(xrt_device * xdev, xrt_swapchain * xsc, const xrt_layer_data * data)
{
	if (layer_accum.layer_count >= XRT_MAX_LAYERS)
		return XRT_ERROR_INVALID_ARGUMENT;
	xrt_result_t xret = comp_layer_accum_equirect1(&layer_accum, xsc, data);
	if (xret != XRT_SUCCESS)
		return xret;
	return pin_last_accumulated_layer();
}

xrt_result_t compositor::layer_equirect2(xrt_device * xdev, xrt_swapchain * xsc, const xrt_layer_data * data)
{
	if (layer_accum.layer_count >= XRT_MAX_LAYERS)
		return XRT_ERROR_INVALID_ARGUMENT;
	xrt_result_t xret = comp_layer_accum_equirect2(&layer_accum, xsc, data);
	if (xret != XRT_SUCCESS)
		return xret;
	return pin_last_accumulated_layer();
}

xrt_result_t compositor::layer_commit(xrt_graphics_sync_handle_t sync_handle)
{
	u_graphics_sync_unref(&sync_handle);

	// Take ownership of the swapchain references and image-use pins acquired
	// during layer_begin/layer_* (while multi_system_compositor held its lock)
	// so every drop or unwind path releases them cleanly.
	swapchain_pin_set frame_pins = std::move(pending_pins);

	// Move waited frame to rendering frame, clear waited.
	comp_frame_move_and_clear_locked(&frame.rendering, &frame.waited);

	U_LOG_IFL_D(log_level, "frame %ld commit %d layers", frame.rendering.id, layer_accum.layer_count);

	// Held until the frame is handed to the encoder threads: pause() and
	// stop() wait for a frame being dispatched, never observe it half-done.
	std::unique_lock submit_lock(submit_mutex);
	auto drop = [&] {
		discard_frame(frame.rendering.id);
		comp_frame_clear_locked(&frame.rendering);
		return XRT_SUCCESS;
	};
	if (not swapchain_pin_set::validate_layers(layer_accum))
	{
		U_LOG_W("Dropping frame %ld with invalid swapchain image index", frame.rendering.id);
		return drop();
	}
	if (paused or std::ranges::any_of(encode_requests, [](const auto & request) { return request.load() >= 0; })
	    or not session.connected() or not session.get_offset())
		return drop();

	int i = acquire_image();
	if (i < 0)
		return drop();

	auto & slot = images[i];
	bool owns_new_pins = false;
	bool submitted = false;
	bool dispatched = false;
	beman::inplace_vector::inplace_vector<video_encoder *, 3> presented_encoders;
	struct commit_unwind
	{
		compositor * self;
		image & slot;
		bool & owns_new_pins;
		bool & submitted;
		bool & dispatched;
		beman::inplace_vector::inplace_vector<video_encoder *, 3> & presented;
		~commit_unwind()
		{
			if (dispatched)
				return;
			if (submitted)
			{
				try
				{
					if (self->wait_for_slot_semaphore(slot.sem_value, U_TIME_1S_IN_NS) != vk::Result::eSuccess)
					{
						std::lock_guard lock{self->vk.queue.mutex};
						self->vk.device.waitIdle();
					}
				}
				catch (...)
				{
				}
			}
			if (owns_new_pins)
				slot.pinned_images.unpin();
			for (auto * enc: presented)
			{
				try
				{
					enc->encode(self->session, slot.view_info, slot.frame_index);
				}
				catch (...)
				{
				}
			}
			slot.busy = false;
		}
	} unwind{this, slot, owns_new_pins, submitted, dispatched, presented_encoders};

	if (not wait_for_image(slot))
		return drop();

	slot.pinned_images = std::move(frame_pins);
	owns_new_pins = true;

	auto & cmd = slot.cmd;
	auto & query_pool = slot.query_pool;
	auto & squasher = slot.squasher;

#ifdef XRT_FEATURE_RENDERDOC
	if (auto r = renderdoc())
		r->StartFrameCapture(NULL, NULL);
#endif

	auto & view_info = slot.view_info;
	slot.frame_index = frame.rendering.id;
	view_info = {
	        .display_time = session.get_offset().to_headset(frame.rendering.predicted_display_time_ns),
	        .alpha = layer_accum.data.env_blend_mode == XRT_BLEND_MODE_ALPHA_BLEND,
	};

	trace::instant_feedback("begin", frame.rendering.id, os_monotonic_get_ns());

	slot.cmd_pool.reset();
	cmd.begin({.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit});

	cmd.resetQueryPool(*query_pool, 0, 3);
	cmd.writeTimestamp(vk::PipelineStageFlagBits::eTopOfPipe, *query_pool, 0);

	bool flip_y = false;
	std::array<vk::ImageView, 2> src;
	std::array<xrt_rect, 2> src_rect;
	std::array<xrt_fov, 2> src_fov;

	beman::inplace_vector::inplace_vector<vk::ImageMemoryBarrier2, 3> image_barriers;

	// Check if we can pass a layer directly to foveation
	if (layer_accum.layer_count == 1 and
	    (layer_accum.layers[0].data.type == XRT_LAYER_PROJECTION or
	     layer_accum.layers[0].data.type == XRT_LAYER_PROJECTION_DEPTH))
	{
		const auto & layer = layer_accum.layers[0];
		for (int view = 0; view < 2; ++view)
		{
			const auto & data = (layer.data.type == XRT_LAYER_PROJECTION ? layer.data.proj.v : layer.data.depth.v)[view];
			src[view] = get_image_view(
			        &get_layer_image(layer, view, data.sub.image_index),
			        layer.data.flags,
			        data.sub.array_index);
			src_rect[view] = data.sub.rect;
			src_fov[view] = data.fov;
			flip_y = layer.data.flip_y;
			view_info.pose[view] = xrt_cast(data.pose);
			view_info.fov[view] = xrt_cast(data.fov);
		}
	}
	else
	{
		// no fast-path, squash layers
		std::array<xrt_pose, 2> poses;
		const auto extent = images[0].image.info().extent;
		std::tie(poses, src_fov, src_rect) = squasher.do_layers(
		        vk.device,
		        cmd,
		        session.get_hmd(),
		        pacer.get_frame_duration(),
		        frame.rendering,
		        layer_accum,
		        xrt_rect{.extent{.w = int(extent.width), .h = int(extent.height)}});

		src = squasher.get_views();

		for (int view = 0; view < 2; ++view)
		{
			view_info.pose[view] = xrt_cast(poses[view]);
			view_info.fov[view] = xrt_cast(src_fov[view]);
		}

		image_barriers.push_back(
		        vk::ImageMemoryBarrier2{
		                .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
		                .srcAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
		                .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
		                .dstAccessMask = vk::AccessFlagBits2::eShaderSampledRead,
		                .oldLayout = vk::ImageLayout::eGeneral,
		                .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
		                .image = squasher.get_image(),
		                .subresourceRange = {
		                        .aspectMask = vk::ImageAspectFlagBits::eColor,
		                        .levelCount = 1,
		                        .layerCount = 2,
		                },
		        });
	}

	image_barriers.push_back(
	        vk::ImageMemoryBarrier2{
	                .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
	                .dstAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
	                .oldLayout = vk::ImageLayout::eUndefined,
	                .newLayout = vk::ImageLayout::eGeneral,
	                .image = slot.image,
	                .subresourceRange = {
	                        .aspectMask = vk::ImageAspectFlagBits::eColor,
	                        .levelCount = 1,
	                        .layerCount = slot.image.info().arrayLayers,
	                },
	        });

	cmd.pipelineBarrier2({
	        .imageMemoryBarrierCount = uint32_t(image_barriers.size()),
	        .pImageMemoryBarriers = image_barriers.data(),
	});
	image_barriers.clear();

	cmd.writeTimestamp(vk::PipelineStageFlagBits::eBottomOfPipe, *query_pool, 1);

	view_info.foveation = slot.foveation.foveate(
	        vk.device,
	        cmd,
	        slot.view_y,
	        slot.view_cbcr,
	        flip_y,
	        src,
	        src_rect,
	        src_fov,
	        view_info.alpha);

	for (auto & encoder: encoders)
	{
		if (encoder->stream_idx == 2 and not view_info.alpha)
			continue;
		else if (encoder->need_transfer or encoder->target_queue == vk.queue.family_index)
		{
			image_barriers.push_back(
			        vk::ImageMemoryBarrier2{
			                .srcStageMask = vk::PipelineStageFlagBits2KHR::eComputeShader,
			                .srcAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
			                .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
			                .dstAccessMask = vk::AccessFlagBits2::eMemoryRead,
			                // For a queue-family ownership transfer in EXCLUSIVE
			                // sharing mode, the release barrier's old/new layout
			                // must match the encoder-side acquire. newLayout is
			                // the encoder's target_layout; per the VkImageMemoryBarrier2
			                // spec the layout transition is executed exactly once
			                // between the queues, so this single QFOT barrier covers
			                // both the queue-family transfer and the layout
			                // transition the encoder needs.
			                .oldLayout = vk::ImageLayout::eGeneral,
			                .newLayout = encoder->target_layout,
			                .srcQueueFamilyIndex = vk.queue.family_index,
			                .dstQueueFamilyIndex = encoder->target_queue,
			                .image = slot.image,
			                .subresourceRange = {.aspectMask = vk::ImageAspectFlagBits::eColor,
			                                     .baseMipLevel = 0,
			                                     .levelCount = 1,
			                                     .baseArrayLayer = encoder->stream_idx,
			                                     .layerCount = 1},
			        });
		}
	}

	cmd.pipelineBarrier2({
	        .imageMemoryBarrierCount = uint32_t(image_barriers.size()),
	        .pImageMemoryBarriers = image_barriers.data(),
	});
	cmd.writeTimestamp(vk::PipelineStageFlagBits::eBottomOfPipe, *query_pool, 2);

	cmd.end();

	const vk::SemaphoreSubmitInfo sem_info{
	        .semaphore = *sem,
	        .value = ++next_signal,
	        .stageMask = vk::PipelineStageFlagBits2::eAllCommands,
	};

	{
		vk::CommandBufferSubmitInfo cmd_info{
		        .commandBuffer = cmd,
		};
		std::unique_lock lock{vk.queue.mutex};
		vk.queue.queue.submit2(vk::SubmitInfo2{
		        .commandBufferInfoCount = 1,
		        .pCommandBufferInfos = &cmd_info,
		        .signalSemaphoreInfoCount = 1,
		        .pSignalSemaphoreInfos = &sem_info,
		});
	}

	slot.sem_value = sem_info.value;
	submitted = true;
	slot.has_pending_timestamps = true;

	pacer.mark_timing_point(COMP_TARGET_TIMING_POINT_SUBMIT_END, frame.rendering.id, os_monotonic_get_ns());
	auto info = pacer.present_to_info(frame.rendering.desired_present_time_ns);

	for (auto & encoder: encoders)
	{
		if (encoder->stream_idx == 2 and not view_info.alpha)
			continue;
		encoder->present_image(
		        slot.image,
		        sem_info,
		        info.frame_id);
		presented_encoders.push_back(encoder.get());
	}

	const unsigned threads = encoder_thread_count();
	const unsigned active = threads == 3 && !view_info.alpha ? 2 : threads;
	slot.encoders_pending = active;
	for (unsigned worker = 0; worker < active; ++worker)
	{
		[[maybe_unused]] const auto previous = encode_requests[worker].exchange(i);
		assert(previous == -1);
		encode_requests[worker].notify_one();
	}
	dispatched = true;
	submit_lock.unlock();

#ifdef XRT_FEATURE_RENDERDOC
	if (auto r = renderdoc())
		r->EndFrameCapture(NULL, NULL);
#endif

	comp_frame_clear_locked(&frame.rendering);

	// Wait for the previous submission (never the one just submitted) before
	// destroying retired client swapchains so no in-flight GPU read can race.
	const uint64_t previous_sem = sem_info.value - 1;
	if (previous_sem == 0 or wait_for_slot_semaphore(previous_sem, U_TIME_1S_IN_NS) == vk::Result::eSuccess)
	{
		comp_swapchain_shared_garbage_collect(&cscs);
	}

	return XRT_SUCCESS;
}

xrt_result_t compositor::get_display_refresh_rate(float * hz)
{
	auto settings = session.get_settings();
	// there should not be rounding errors, hz must be one of the available refresh rates
	*hz = frame_rate * settings->fps_divider;
	assert(std::ranges::contains(session.get_info().available_refresh_rates, *hz));
	return XRT_SUCCESS;
}

xrt_result_t compositor::request_display_refresh_rate(float hz)
{
	requested_refresh_rate = hz;
	U_LOG_I("request refresh rate: %fHz", hz);
	if (hz > 0)
	{
		try
		{
			session.send_control(to_headset::refresh_rate_change{.hz = hz});
		}
		catch (std::exception & e)
		{
			U_LOG_W("refresh rate change failed: %s", e.what());
		}
	}
	return XRT_SUCCESS;
}

xrt_result_t compositor::get_view_config(
        xrt_compositor_native * self,
        xrt_view_type view_type,
        xrt_view_config * out_view_config)
{
	const auto & session = reinterpret_cast<compositor *>(self)->session;
	const auto extent = render_extent(session.get_info());
	switch (view_type)
	{
		case XRT_VIEW_TYPE_MONO:
			return XRT_ERROR_UNSUPPORTED_VIEW_TYPE;
		case XRT_VIEW_TYPE_STEREO:
			*out_view_config = {
			        .view_type = XRT_VIEW_TYPE_STEREO,
			        .view_count = 2,
			        .views = {}};
			for (auto & view: std::span(out_view_config->views, out_view_config->view_count))
			{
				view = {
				        .recommended = {
				                .width_pixels = extent.width,
				                .height_pixels = extent.height,
				                .sample_count = 1,
				        },
				        .max = {
				                .width_pixels = extent.width * 2u,
				                .height_pixels = extent.height * 2u,
				                .sample_count = 1,
				        },
				};
			}
			return XRT_SUCCESS;
		case XRT_VIEW_TYPE_QUAD:
		case XRT_VIEW_TYPE_INVALID:
		case XRT_VIEW_TYPE_MAX:
			return XRT_ERROR_UNSUPPORTED_VIEW_TYPE;
	}
	return XRT_ERROR_UNSUPPORTED_VIEW_TYPE;
}

vk::Result compositor::wait_for_slot_semaphore(uint64_t value, uint64_t timeout_ns)
{
	const vk::SemaphoreWaitInfo wait{
	        .semaphoreCount = 1,
	        .pSemaphores = &*sem,
	        .pValues = &value,
	};
	return vk.device.waitSemaphores(wait, timeout_ns);
}

bool compositor::wait_for_image(image & slot)
{
	if (not slot.sem_value)
	{
		slot.pinned_images.unpin();
		return true;
	}

	if (wait_for_slot_semaphore(slot.sem_value, U_TIME_1S_IN_NS) != vk::Result::eSuccess)
	{
		U_LOG_IFL_W(log_level, "compositor timeout");
		return false;
	}

	slot.pinned_images.unpin();

	if (slot.has_pending_timestamps)
	{
		auto [res, ts] = slot.query_pool.getResults<uint64_t>(
		        0, 3, 3 * sizeof(uint64_t), sizeof(uint64_t), vk::QueryResultFlagBits::e64);
		if (res == vk::Result::eSuccess)
		{
			static const auto period = vk.physical_device.getProperties().limits.timestampPeriod;
			squasher_times.add((ts[1] - ts[0]) * period / 1e3);
			foveation_times.add((ts[2] - ts[1]) * period / 1e3);
		}
		slot.has_pending_timestamps = false;
	}
	return true;
}

int compositor::acquire_image()
{
	for (size_t n = 0; n < images.size(); ++n)
	{
		const auto i = next_image;
		next_image = (next_image + 1) % images.size();
		if (not images[i].busy.exchange(true))
			return i;
	}
	return -1;
}

unsigned compositor::encoder_thread_count() const
{
	return settings[0].encoder_name == encoder_videotoolbox ? 3 : 1;
}

void compositor::wait_and_unpin(image & slot, std::stop_token tok)
{
	if (not slot.pinned_images.has_pins())
		return;

	const uint64_t sem_value = slot.sem_value;
	if (sem_value == 0)
	{
		slot.pinned_images.unpin();
		return;
	}

	try
	{
		// Keep polling in stop-aware slices until the semaphore signals, stop is
		// requested, or a terminal Vulkan error occurs; never abandon an active
		// pin while the GPU may still finish later.
		constexpr uint64_t slice_ns = 100 * U_TIME_1MS_IN_NS;
		constexpr int warn_after_slices = 50; // 5s
		int slices = 0;
		bool warned = false;
		while (true)
		{
			const vk::Result res = wait_for_slot_semaphore(sem_value, slice_ns);
			if (res == vk::Result::eSuccess)
			{
				slot.pinned_images.unpin();
				return;
			}
			if (res != vk::Result::eTimeout)
			{
				U_LOG_W("swapchain unpin wait failed with Vulkan result %s for frame %llu",
				        vk::to_string(res).c_str(), (unsigned long long)slot.frame_index);
				return;
			}
			if (tok.stop_requested())
				return;
			if (++slices >= warn_after_slices && not warned)
			{
				warned = true;
				U_LOG_IFL_W(log_level, "Still waiting to unpin swapchain images for frame %llu",
				            (unsigned long long)slot.frame_index);
			}
		}
	}
	catch (const std::exception & e)
	{
		U_LOG_W("swapchain unpin wait error: %s", e.what());
	}
}

void compositor::encoder_work(std::stop_token tok, unsigned worker)
{
	auto & request = encode_requests[worker];
	while (!tok.stop_requested())
	{
		request.wait(-1);
		const auto req = request.exchange(-1);
		if (req == -2)
			return;

		assert(req >= 0 && req < images.size());
		auto & image = images[req];
		wivrn::trace::scope trace_iter(wivrn::trace::cpu_track::compositor, worker, image.frame_index, "encoder_work iter");

		// Unpin client swapchain images as soon as slot.cmd completes on GPU,
		// before video encoding finishes and independent of future layer_commit calls.
		if (worker == 0)
			wait_and_unpin(image, tok);

		auto encode = [&](video_encoder & encoder) {
			if (encoder.stream_idx < 2 || image.view_info.alpha)
				encoder.encode(session, image.view_info, image.frame_index);
		};
		try
		{
			if (encoder_thread_count() == 3)
				encode(*encoders[worker]);
			else
				for (auto & encoder: encoders)
					encode(*encoder);
		}
		catch (const std::exception & e)
		{
			U_LOG_W("encode error: %s", e.what());
		}
		if (--image.encoders_pending == 0)
			image.busy = false;
	}
}

void compositor::send_video_stream_description()

{
	to_headset::video_stream_description desc{
	        .width = uint16_t(images[0].image.info().extent.width),
	        .height = uint16_t(images[0].image.info().extent.height),
	        .frame_rate = settings[0].fps,
	};
	get_display_refresh_rate(&desc.refresh_rate);
	static_assert(std::tuple_size_v<decltype(settings)> == std::tuple_size_v<decltype(desc.codec)>);
	std::ranges::transform(settings, desc.codec.begin(), &encoder_settings::codec);
	session.send_control(std::move(desc));
}

compositor::compositor(wivrn_session & session) :
        comp_base{
                .base = {
                        .base = {
                                .info{},
                                .begin_session = method_pointer<&compositor::begin_session>,
                                .end_session = method_pointer<&compositor::end_session>,
                                .predict_frame = method_pointer<&compositor::predict_frame>,
                                .mark_frame = method_pointer<&compositor::mark_frame>,
                                .begin_frame = method_pointer<&compositor::begin_frame>,
                                .discard_frame = method_pointer<&compositor::discard_frame>,
                                .layer_commit = method_pointer<&compositor::layer_commit>,
                                .get_display_refresh_rate = method_pointer<&compositor::get_display_refresh_rate>,
                                .request_display_refresh_rate = method_pointer<&compositor::request_display_refresh_rate>,
                                .destroy = method_pointer<&compositor::destroy>,
                        },
                },
        },
        log_level(debug_get_log_option_log()),
        session(session),
        settings(get_encoder_settings(vk, session)),
        images{make_images(vk, settings, render_extent(session.get_info()))},
        sem{make_semaphore(vk)},
        frame_rate(settings[0].fps),
        pacer(U_TIME_1S_IN_NS / frame_rate)
{
	for (auto & slot: images)
	{
		slot.cmd_pool = vk.device.createCommandPool({
		        .flags = vk::CommandPoolCreateFlagBits::eTransient,
		        .queueFamilyIndex = vk.queue.family_index,
		});
		slot.cmd = std::move(vk.device.allocateCommandBuffers({.commandPool = *slot.cmd_pool, .commandBufferCount = 1})[0]);
		slot.query_pool = vk.device.createQueryPool({
		        .queryType = vk::QueryType::eTimestamp,
		        .queryCount = 3,
		});
	}

	struct comp_base * c_base = this;
	// Ensure we can safely cast pointers
	assert(intptr_t(&base) == intptr_t(this));
#ifdef _WIN32
	// Monado's Windows sync paths (vkImportSemaphoreWin32HandleKHR for
	// layer_commit_with_semaphore, vkImportFenceWin32HandleKHR for
	// layer_commit) select handle types from vk_bundle::external, which
	// vk_init_from_given fills from physical-device capabilities only. The
	// FD extension flags are meaningless here.
	const bool external_fence_fd = false;
	const bool external_semaphore_fd = false;
	const bool external_fence_win32 = vk.has_device_ext(VK_KHR_EXTERNAL_FENCE_WIN32_EXTENSION_NAME);
	const bool external_semaphore_win32 = vk.has_device_ext(VK_KHR_EXTERNAL_SEMAPHORE_WIN32_EXTENSION_NAME);
#else
	const bool external_fence_fd = vk.has_device_ext(VK_KHR_EXTERNAL_FENCE_FD_EXTENSION_NAME);
	const bool external_semaphore_fd = vk.has_device_ext(VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME);
#endif
	auto res = vk_init_from_given(
	        &c_base->vk,
	        (PFN_vkGetInstanceProcAddr)vk.instance.getProcAddr("vkGetInstanceProcAddr"),
	        *vk.instance,
	        *vk.physical_device,
	        *vk.device,
	        vk.queue.family_index,
	        0,
	        external_fence_fd,
	        external_semaphore_fd,
	        std::get<vk::PhysicalDeviceVulkan12Features>(vk.feat).timelineSemaphore,
	        true, // in Vulkan 1.2
#ifdef __APPLE__
	        vk.has_device_ext(VK_EXT_METAL_OBJECTS_EXTENSION_NAME),
#endif
	        vk.has_instance_ext(VK_EXT_DEBUG_UTILS_EXTENSION_NAME),
	        log_level);
	vk::detail::resultCheck(vk::Result(res), "vk_init_from_given");

#ifdef _WIN32
	// Physical-device support is not enough: the Win32 import/export entry
	// points are only valid when the device extension was enabled. Never
	// advertise a handle type whose functions were not loaded.
	if (not external_semaphore_win32 or not c_base->vk.vkImportSemaphoreWin32HandleKHR or not c_base->vk.vkGetSemaphoreWin32HandleKHR)
	{
		c_base->vk.external.binary_semaphore_win32_handle = false;
		c_base->vk.external.binary_semaphore_d3d12_fence = false;
		c_base->vk.external.timeline_semaphore_win32_handle = false;
		c_base->vk.external.timeline_semaphore_d3d12_fence = false;
	}
	if (not external_fence_win32 or not c_base->vk.vkImportFenceWin32HandleKHR or not c_base->vk.vkGetFenceWin32HandleKHR)
		c_base->vk.external.fence_win32_handle = false;
	U_LOG_IFL_I(log_level,
	            "Win32 sync: fence=%d binary_semaphore=%d timeline_semaphore=%d (timeline feature %d)",
	            c_base->vk.external.fence_win32_handle,
	            c_base->vk.external.binary_semaphore_win32_handle,
	            c_base->vk.external.timeline_semaphore_win32_handle,
	            c_base->vk.features.timeline_semaphore);
#endif

	c_base->vk.version = vk_bundle::api_version;
	// vk_init_from_given can't enable calibrated timestamps; do it here.
#ifdef VK_EXT_calibrated_timestamps
	c_base->vk.has_EXT_calibrated_timestamps = vk.has_device_ext(VK_EXT_CALIBRATED_TIMESTAMPS_EXTENSION_NAME);
#endif

	// Share monado's vk_bundle so gpu_timestamp_pool reuses its calibration cache.
	wivrn::trace::set_calibration_source(&c_base->vk);

	// vk_init_from_given assumes a graphics queue was provided
	c_base->vk.graphics_queue = nullptr;

	// Monado submits to the main queue from IPC client threads under
	// main_queue->mutex: our own submissions must take the same lock.
	vk::detail::resultCheck(vk::Result(vk_init_mutex(&c_base->vk)), "vk_init_mutex");
	if (c_base->vk.main_queue)
		vk.queue.mutex.share(c_base->vk.main_queue->mutex);

	{
		comp_vulkan_formats formats{};
		comp_vulkan_formats_check(&c_base->vk, &formats);
		comp_vulkan_formats_copy_to_info(&formats, &base.base.info);
		comp_vulkan_formats_log(log_level, &formats);
	}

	comp_base_init(this);
	// Acquire strong swapchain references and per-image use pins during
	// layer_begin/layer_* while multi_system_compositor holds list_and_timing_lock.
	base.base.layer_begin = method_pointer<&compositor::layer_begin>;
	base.base.layer_projection = method_pointer<&compositor::layer_projection>;
	base.base.layer_projection_depth = method_pointer<&compositor::layer_projection_depth>;
	base.base.layer_quad = method_pointer<&compositor::layer_quad>;
	base.base.layer_cube = method_pointer<&compositor::layer_cube>;
	base.base.layer_cylinder = method_pointer<&compositor::layer_cylinder>;
	base.base.layer_equirect1 = method_pointer<&compositor::layer_equirect1>;
	base.base.layer_equirect2 = method_pointer<&compositor::layer_equirect2>;

	// Tie the lifetimes of swapchains to Vulkan.
	xrt_result_t xret = comp_swapchain_shared_init(&cscs, &c_base->vk);
	if (xret != XRT_SUCCESS)
		throw std::runtime_error("comp_swapchain_shared_init failed");

	print_encoders(settings);
	for (size_t i = 0; i < settings.size(); ++i)
		encoders[i] = video_encoder::create(vk, settings[i], i);
	send_video_stream_description();

	u_var_add_root(this, "Compositor", false);
	u_var_add_f32_timing(this, &squasher_times.var, "layers processing");
	u_var_add_f32_timing(this, &foveation_times.var, "foveation");

	// Start the thread after everything is initialized
	for (unsigned i = 0; i < encoder_thread_count(); ++i)
		encoder_threads[i] = std::jthread{[this, i](std::stop_token t) { encoder_work(t, i); }};
}

void compositor::wait_encoders_idle()
{
	// A dispatched frame keeps its image busy until every encoder thread is
	// done with it, including handing the bitstream to the sender.
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
	for (auto & image: images)
	{
		while (image.busy)
		{
			if (std::chrono::steady_clock::now() > deadline)
			{
				U_LOG_W("Timeout waiting for the encoders to finish the current frame");
				break;
			}
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
	}
	for (auto & encoder: encoders)
	{
		if (encoder)
			encoder->wait_idle();
	}
}

void compositor::pause()
{
	{
		std::lock_guard lock(submit_mutex);
		paused = true;
	}
	wait_encoders_idle();
}

void compositor::stop()
{
	{
		std::lock_guard lock(submit_mutex);
		paused = true;
		if (stopped)
			return;
		stopped = true;
	}
	wait_encoders_idle();
	for (unsigned i = 0; i < encoder_thread_count(); ++i)
	{
		encoder_threads[i].request_stop();
		encode_requests[i] = -2;
		encode_requests[i].notify_one();
	}
	for (unsigned i = 0; i < encoder_thread_count(); ++i)
	{
		if (encoder_threads[i].joinable())
			encoder_threads[i].join();
	}
	// Anything queued by the last encode is drained too.
	for (auto & encoder: encoders)
	{
		if (encoder)
			encoder->wait_idle();
	}
}

compositor::~compositor()
{
	u_var_remove_root(this);
	stop();
	vk.device.waitIdle();
	pending_pins.unpin();
	for (auto & slot: images)
		slot.pinned_images.unpin();
	struct comp_base * c_base = this;
	comp_swapchain_shared_garbage_collect(&cscs);
	comp_swapchain_shared_destroy(&cscs, &c_base->vk);
	comp_base_fini(this);
}

xrt_system_compositor_info compositor::sys_info() const
{
	const auto & info = session.get_info();
	auto [prop, dev_id] = vk.physical_device.getProperties2<vk::PhysicalDeviceProperties2, vk::PhysicalDeviceIDProperties>();
	xrt_system_compositor_info res{
	        .view_type_count = 1,
	        .view_types = {
	                XRT_VIEW_TYPE_STEREO,
	        },
	        .max_layers = images[0].squasher.max_layers(prop.properties),
	        .supported_blend_modes = {
	                XRT_BLEND_MODE_OPAQUE,
	                XRT_BLEND_MODE_ALPHA_BLEND,
	        },
	        .supported_blend_mode_count = uint8_t(1 + info.passthrough),
	        .refresh_rate_count = std::min<uint32_t>(info.available_refresh_rates.size(), std::size(res.refresh_rates_hz)),
	        .supports_fov_mutable = true,
	};

	std::ranges::copy(dev_id.deviceUUID, res.compositor_vk_deviceUUID.data);
	std::ranges::copy(dev_id.deviceUUID, res.client_vk_deviceUUID.data);
	std::ranges::copy(std::span(info.available_refresh_rates).subspan(0, res.refresh_rate_count), res.refresh_rates_hz);
	return res;
}

void compositor::set_bitrate(uint32_t bitrate)
{
	for (auto & encoder: encoders)
		encoder->set_bitrate(bitrate);
}

void compositor::set_framerate(float hz)
{
	if (frame_rate.exchange(hz) == hz)
		return;
	U_LOG_IFL_D(log_level, "Framerate change from %.0f to %.0f", frame_rate.load(), hz);
	pacer.set_frame_duration(U_TIME_1S_IN_NS / hz);
	for (auto & encoder: encoders)
		encoder->set_framerate(hz);
}

void compositor::update_foveation(const from_headset::foveation & packet)
{
	for (auto & slot: images)
		slot.foveation.update_foveation(packet);
}

void compositor::resume()
{
	for (auto & encoder: encoders)
		encoder->reset();
	send_video_stream_description();
	std::lock_guard lock(submit_mutex);
	// A stopped compositor has no encoder threads left.
	paused = stopped;
}

void compositor::on_feedback(const from_headset::feedback & feedback, const clock_offset & o)
{
	uint8_t stream = feedback.stream_index;
	if (stream >= encoders.size())
		return;
	encoders[stream]->on_feedback(feedback);
	if (not o)
		return;
	pacer.on_feedback(feedback, o);
}

} // namespace wivrn
