/*
 * WiVRn VR streaming
 * Copyright (C) 2026  WiVRn contributors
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

#include "util/comp_layer_accum.h"
#include "xrt/xrt_compositor.h"

#include <algorithm>
#include <cstdint>
#include <mutex>
#include <utility>
#include <vector>

namespace wivrn
{

// Tracks per-image swapchain use pins (xrt_swapchain_inc_image_use + reference)
// for a single compositor slot until its GPU read completes.
class swapchain_pin_set
{
public:
	struct entry
	{
		xrt_swapchain * xsc = nullptr;
		uint32_t image_index = 0;
		bool image_use_pinned = false;
	};

private:
	mutable std::mutex mutex;
	std::vector<entry> pins;

	static void release_entries(std::vector<entry> & entries) noexcept
	{
		for (auto & e: entries)
		{
			if (e.xsc == nullptr)
				continue;
			if (e.image_use_pinned && e.xsc->dec_image_use != nullptr)
				xrt_swapchain_dec_image_use(e.xsc, e.image_index);
			xrt_swapchain_reference(&e.xsc, nullptr);
		}
		entries.clear();
	}

	static void pin_image(std::vector<entry> & out, xrt_swapchain * xsc, uint32_t image_index)
	{
		if (xsc == nullptr)
			return;

		// Deduplicate identical (swapchain, image_index) pairs within a single slot;
		// overlapping slots maintain independent pins and increment use_count separately.
		for (const auto & existing: out)
		{
			if (existing.xsc == xsc && existing.image_index == image_index)
				return;
		}

		entry e{};
		e.image_index = image_index;
		xrt_swapchain_reference(&e.xsc, xsc);
		if (xsc->inc_image_use != nullptr && xsc->dec_image_use != nullptr && image_index < xsc->image_count)
		{
			if (xrt_swapchain_inc_image_use(xsc, image_index) == XRT_SUCCESS)
				e.image_use_pinned = true;
		}
		try
		{
			out.push_back(e);
		}
		catch (...)
		{
			if (e.image_use_pinned && e.xsc->dec_image_use != nullptr)
				xrt_swapchain_dec_image_use(e.xsc, e.image_index);
			xrt_swapchain_reference(&e.xsc, nullptr);
			throw;
		}
	}

public:
	swapchain_pin_set() = default;
	swapchain_pin_set(const swapchain_pin_set &) = delete;
	swapchain_pin_set & operator=(const swapchain_pin_set &) = delete;

	swapchain_pin_set(swapchain_pin_set && other) noexcept
	{
		std::lock_guard lock(other.mutex);
		pins = std::move(other.pins);
	}

	swapchain_pin_set & operator=(swapchain_pin_set && other) noexcept
	{
		if (this == &other)
			return *this;
		std::vector<entry> old_pins;
		{
			std::scoped_lock lock(mutex, other.mutex);
			old_pins = std::move(pins);
			pins = std::move(other.pins);
		}
		release_entries(old_pins);
		return *this;
	}

	~swapchain_pin_set()
	{
		unpin();
	}

	// Pin every swapchain image referenced by layers. Any stale pins are
	// released only after the new pins are acquired so overlapping images
	// never transiently drop to zero. Partial pins are unwound on exception.
	void pin_layers(const comp_layer_accum & layers)
	{
		std::vector<entry> next;
		const uint32_t count = std::min<uint32_t>(layers.layer_count, XRT_MAX_LAYERS);
		next.reserve(count * 2u);
		try
		{
			for (uint32_t li = 0; li < count; ++li)
			{
				const auto & layer = layers.layers[li];
				switch (layer.data.type)
				{
					case XRT_LAYER_PROJECTION:
					{
						const uint32_t views = std::min<uint32_t>(layer.data.view_count, XRT_MAX_VIEWS);
						for (uint32_t v = 0; v < views; ++v)
							pin_image(next, comp_layer_get_swapchain(&layer, v), layer.data.proj.v[v].sub.image_index);
						break;
					}
					case XRT_LAYER_PROJECTION_DEPTH:
					{
						const uint32_t views = std::min<uint32_t>(layer.data.view_count, XRT_MAX_VIEWS);
						for (uint32_t v = 0; v < views; ++v)
						{
							pin_image(next, comp_layer_get_swapchain(&layer, v), layer.data.depth.v[v].sub.image_index);
							pin_image(next, comp_layer_get_depth_swapchain(&layer, v), layer.data.depth.d[v].sub.image_index);
						}
						break;
					}
					case XRT_LAYER_QUAD:
						pin_image(next, comp_layer_get_swapchain(&layer, 0), layer.data.quad.sub.image_index);
						break;
					case XRT_LAYER_CUBE:
						pin_image(next, comp_layer_get_swapchain(&layer, 0), layer.data.cube.sub.image_index);
						break;
					case XRT_LAYER_CYLINDER:
						pin_image(next, comp_layer_get_swapchain(&layer, 0), layer.data.cylinder.sub.image_index);
						break;
					case XRT_LAYER_EQUIRECT1:
						pin_image(next, comp_layer_get_swapchain(&layer, 0), layer.data.equirect1.sub.image_index);
						break;
					case XRT_LAYER_EQUIRECT2:
						pin_image(next, comp_layer_get_swapchain(&layer, 0), layer.data.equirect2.sub.image_index);
						break;
					case XRT_LAYER_PASSTHROUGH:
						break;
				}
			}
		}
		catch (...)
		{
			release_entries(next);
			throw;
		}

		std::vector<entry> stale;
		{
			std::lock_guard lock(mutex);
			stale = std::move(pins);
			pins = std::move(next);
		}
		release_entries(stale);
	}

	// Unpin all currently held swapchain images exactly once. Thread-safe and
	// idempotent: concurrent or repeated calls never double-decrement.
	void unpin() noexcept
	{
		std::vector<entry> to_release;
		{
			std::lock_guard lock(mutex);
			if (pins.empty())
				return;
			to_release = std::move(pins);
			pins.clear();
		}
		release_entries(to_release);
	}

	bool has_pins() const noexcept
	{
		std::lock_guard lock(mutex);
		return not pins.empty();
	}

	size_t count() const noexcept
	{
		std::lock_guard lock(mutex);
		return pins.size();
	}
};

} // namespace wivrn
