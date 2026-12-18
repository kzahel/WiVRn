/*
 * WiVRn VR streaming
 * Copyright (C) 2022  Guillaume Meunier <guillaume.meunier@centraliens.net>
 * Copyright (C) 2022  Patrick Nicolas <patricknicolas@laposte.net>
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

#include "wivrn_packets.h"

#include <map>
#include <optional>
#include <string>

namespace wivrn
{
struct vk_bundle;
class wivrn_session;

// Keep mode selection independent of the Apple frameworks so that all
// server builds can test it. Only automatic HEVC eyes change with fps.
struct videotoolbox_options
{
	static constexpr uint32_t alpha_bitrate_floor = 5'000'000;

	enum mode
	{
		automatic,
		low_latency,
		quality,
		speed,
	};
	mode selected = low_latency;

	mode effective(float fps) const
	{
		if (selected == automatic)
			return fps >= 100 ? speed : quality;
		return selected;
	}

	static videotoolbox_options parse(const std::map<std::string, std::string> & options, video_codec codec, bool alpha, auto warn)
	{
		videotoolbox_options result;
		if (codec == h265 and not alpha)
			result.selected = automatic;

		for (const auto & [key, value]: options)
		{
			if (key != "mode")
				warn("unknown option '" + key + "', ignoring");
			else if (value == "auto")
				continue;
			else if (value == "low_latency")
				result.selected = low_latency;
			else if (codec == h265 and (value == "speed" or value == "quality"))
				result.selected = value == "speed" ? speed : quality;
			else
				warn("invalid mode '" + value + "' (auto, low_latency, or HEVC speed/quality), using auto");
		}
		return result;
	}
};

struct encoder_settings
{
	uint16_t width;
	uint16_t height;
	video_codec codec; // left, right, alpha
	float fps;
	// encoder identifier, such as nvenc, vaapi or x264
	std::string encoder_name;
	uint64_t bitrate;                           // bit/s
	double bitrate_multiplier;                  // encoder bitrate / global bitrate
	std::map<std::string, std::string> options; // additional encoder-specific configuration
	int bit_depth;
	std::optional<std::string> device;
	videotoolbox_options videotoolbox{};
};

std::array<encoder_settings, 3> get_encoder_settings(wivrn::vk_bundle &, wivrn_session &);

void print_encoders(const std::array<wivrn::encoder_settings, 3> & encoders);

} // namespace wivrn
