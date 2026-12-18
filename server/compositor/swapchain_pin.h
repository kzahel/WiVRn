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
// for a single compositor slot or pending frame until its GPU read completes.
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

	static bool is_valid_image_ref(const xrt_swapchain * xsc, uint32_t image_index) noexcept
	{
		return xsc != nullptr && image_index < xsc->image_count;
	}

	static bool pin_image(std::vector<entry> & out, xrt_swapchain * xsc, uint32_t image_index)
	{
		if (not is_valid_image_ref(xsc, image_index))
			return false;

		// Deduplicate identical (swapchain, image_index) pairs within a single slot;
		// overlapping slots maintain independent pins and increment use_count separately.
		for (const auto & existing: out)
		{
			if (existing.xsc == xsc && existing.image_index == image_index)
				return true;
		}

		entry e{};
		e.image_index = image_index;
		xrt_swapchain_reference(&e.xsc, xsc);
		if (xsc->inc_image_use != nullptr && xsc->dec_image_use != nullptr)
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
		return true;
	}

	static bool collect_layer_pins(std::vector<entry> & out, const comp_layer & layer)
	{
		switch (layer.data.type)
		{
			case XRT_LAYER_PROJECTION:
			{
				if (layer.data.view_count == 0 || layer.data.view_count > XRT_MAX_VIEWS)
					return false;
				for (uint32_t v = 0; v < layer.data.view_count; ++v)
				{
					if (not pin_image(out, comp_layer_get_swapchain(&layer, v), layer.data.proj.v[v].sub.image_index))
						return false;
				}
				return true;
			}
			case XRT_LAYER_PROJECTION_DEPTH:
			{
				if (layer.data.view_count == 0 || layer.data.view_count > XRT_MAX_VIEWS)
					return false;
				for (uint32_t v = 0; v < layer.data.view_count; ++v)
				{
					if (not pin_image(out, comp_layer_get_swapchain(&layer, v), layer.data.depth.v[v].sub.image_index))
						return false;
					if (not pin_image(out, comp_layer_get_depth_swapchain(&layer, v), layer.data.depth.d[v].sub.image_index))
						return false;
				}
				return true;
			}
			case XRT_LAYER_QUAD:
				return pin_image(out, comp_layer_get_swapchain(&layer, 0), layer.data.quad.sub.image_index);
			case XRT_LAYER_CUBE:
				return pin_image(out, comp_layer_get_swapchain(&layer, 0), layer.data.cube.sub.image_index);
			case XRT_LAYER_CYLINDER:
				return pin_image(out, comp_layer_get_swapchain(&layer, 0), layer.data.cylinder.sub.image_index);
			case XRT_LAYER_EQUIRECT1:
				return pin_image(out, comp_layer_get_swapchain(&layer, 0), layer.data.equirect1.sub.image_index);
			case XRT_LAYER_EQUIRECT2:
				return pin_image(out, comp_layer_get_swapchain(&layer, 0), layer.data.equirect2.sub.image_index);
			case XRT_LAYER_PASSTHROUGH:
				return true;
		}
		return false;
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

	static bool validate_layer(const comp_layer & layer) noexcept
	{
		switch (layer.data.type)
		{
			case XRT_LAYER_PROJECTION:
				if (layer.data.view_count == 0 || layer.data.view_count > XRT_MAX_VIEWS)
					return false;
				for (uint32_t v = 0; v < layer.data.view_count; ++v)
				{
					if (not is_valid_image_ref(comp_layer_get_swapchain(&layer, v), layer.data.proj.v[v].sub.image_index))
						return false;
				}
				return true;
			case XRT_LAYER_PROJECTION_DEPTH:
				if (layer.data.view_count == 0 || layer.data.view_count > XRT_MAX_VIEWS)
					return false;
				for (uint32_t v = 0; v < layer.data.view_count; ++v)
				{
					if (not is_valid_image_ref(comp_layer_get_swapchain(&layer, v), layer.data.depth.v[v].sub.image_index))
						return false;
					if (not is_valid_image_ref(comp_layer_get_depth_swapchain(&layer, v), layer.data.depth.d[v].sub.image_index))
						return false;
				}
				return true;
			case XRT_LAYER_QUAD:
				return is_valid_image_ref(comp_layer_get_swapchain(&layer, 0), layer.data.quad.sub.image_index);
			case XRT_LAYER_CUBE:
				return is_valid_image_ref(comp_layer_get_swapchain(&layer, 0), layer.data.cube.sub.image_index);
			case XRT_LAYER_CYLINDER:
				return is_valid_image_ref(comp_layer_get_swapchain(&layer, 0), layer.data.cylinder.sub.image_index);
			case XRT_LAYER_EQUIRECT1:
				return is_valid_image_ref(comp_layer_get_swapchain(&layer, 0), layer.data.equirect1.sub.image_index);
			case XRT_LAYER_EQUIRECT2:
				return is_valid_image_ref(comp_layer_get_swapchain(&layer, 0), layer.data.equirect2.sub.image_index);
			case XRT_LAYER_PASSTHROUGH:
				return true;
		}
		return false;
	}

	static bool validate_layers(const comp_layer_accum & layers) noexcept
	{
		if (layers.layer_count > XRT_MAX_LAYERS)
			return false;
		for (uint32_t li = 0; li < layers.layer_count; ++li)
		{
			if (not validate_layer(layers.layers[li]))
				return false;
		}
		return true;
	}

	// Validate and append pins for a single layer (deduplicating against already
	// pinned entries). Intended to be called while the caller guarantees every
	// referenced swapchain is alive (e.g. under multi_system_compositor's lock).
	bool pin_layer(const comp_layer & layer)
	{
		if (not validate_layer(layer))
			return false;

		std::vector<entry> added;
		try
		{
			if (not collect_layer_pins(added, layer))
			{
				release_entries(added);
				return false;
			}
		}
		catch (...)
		{
			release_entries(added);
			throw;
		}

		std::vector<entry> duplicates;
		{
			std::lock_guard lock(mutex);
			for (auto & e: added)
			{
				bool exists = false;
				for (const auto & existing: pins)
				{
					if (existing.xsc == e.xsc && existing.image_index == e.image_index)
					{
						exists = true;
						break;
					}
				}
				if (exists)
					duplicates.push_back(e);
				else
					pins.push_back(e);
			}
		}
		release_entries(duplicates);
		return true;
	}

	// Validate and pin every swapchain image referenced by layers. Returns false
	// (leaving existing pins untouched and unwinding partial pins) if any layer
	// references a null swapchain or out-of-range image_index.
	bool pin_layers(const comp_layer_accum & layers)
	{
		if (not validate_layers(layers))
			return false;

		std::vector<entry> next;
		next.reserve(layers.layer_count * 2u);
		try
		{
			for (uint32_t li = 0; li < layers.layer_count; ++li)
			{
				if (not collect_layer_pins(next, layers.layers[li]))
				{
					release_entries(next);
					return false;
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
		return true;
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
