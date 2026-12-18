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

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <vector>

namespace wivrn::audio_convert
{
enum class sample_type
{
	f32,
	s16,
	s24, // packed, 3 bytes
	s32, // also 24-bit samples left-justified in a 32-bit container
};

// Speaker position bits, same values as the Windows SPEAKER_* channel mask.
enum speaker : uint32_t
{
	front_left = 0x1,
	front_right = 0x2,
	front_center = 0x4,
	low_frequency = 0x8,
	back_left = 0x10,
	back_right = 0x20,
	front_left_of_center = 0x40,
	front_right_of_center = 0x80,
	back_center = 0x100,
	side_left = 0x200,
	side_right = 0x400,
};

struct source_format
{
	sample_type type;
	uint32_t sample_rate;
	uint32_t channels;
	uint32_t frame_bytes;      // block alignment, >= channels * sample size
	uint32_t channel_mask = 0; // 0: default order FL FR FC LFE BL BR SL SR
};

inline size_t sample_bytes(sample_type type)
{
	switch (type)
	{
		case sample_type::s16:
			return 2;
		case sample_type::s24:
			return 3;
		case sample_type::f32:
		case sample_type::s32:
			return 4;
	}
	return 0;
}

// Converts interleaved captured frames to interleaved S16 at the headset
// rate and channel count: downmix, then streaming linear resampling.
class pcm_converter
{
public:
	pcm_converter(const source_format & src, uint32_t dst_rate, uint32_t dst_channels) :
	        src(src), dst_channels(dst_channels), step(double(src.sample_rate) / dst_rate)
	{
		if (src.channels == 0 || dst_channels == 0 || src.sample_rate == 0 || dst_rate == 0)
			throw std::invalid_argument("Invalid audio format");
		if (src.frame_bytes < src.channels * sample_bytes(src.type))
			throw std::invalid_argument("Invalid audio frame size");
		build_matrix();
		prev.assign(dst_channels, 0.f);
		cur.assign(dst_channels, 0.f);
	}

	// Appends converted samples to out. Null data means silence.
	void process(const uint8_t * data, size_t frames, std::vector<int16_t> & out)
	{
		out.reserve(out.size() + size_t(double(frames) / step + 2) * dst_channels);
		for (size_t frame = 0; frame < frames; ++frame)
		{
			std::fill(cur.begin(), cur.end(), 0.f);
			if (data)
			{
				const uint8_t * f = data + frame * src.frame_bytes;
				for (uint32_t c = 0; c < src.channels; ++c)
				{
					float v = read(f + c * sample_bytes(src.type));
					const float * gains = &matrix[c * dst_channels];
					for (uint32_t d = 0; d < dst_channels; ++d)
						cur[d] += v * gains[d];
				}
				// Large finite inputs can still overflow the downmix sum.
				for (float & v: cur)
					if (!std::isfinite(v))
						v = 0.f;
			}

			// Emit every output sample between the previous and this frame.
			while (position < 1.0)
			{
				float t = float(position);
				for (uint32_t d = 0; d < dst_channels; ++d)
					out.push_back(to_s16(prev[d] + (cur[d] - prev[d]) * t));
				position += step;
			}
			position -= 1.0;
			std::swap(prev, cur);
		}
	}

private:
	source_format src;
	uint32_t dst_channels;
	double step;
	double position = 0;
	std::vector<float> matrix; // [src channel][dst channel]
	std::vector<float> prev;
	std::vector<float> cur;

	static int16_t to_s16(float v)
	{
		if (!std::isfinite(v)) // interpolation overflow
			v = 0.f;
		v = std::clamp(v, -1.f, 1.f);
		return int16_t(std::lrintf(v * 32767.f));
	}

	float read(const uint8_t * p) const
	{
		switch (src.type)
		{
			case sample_type::f32: {
				float v;
				std::memcpy(&v, p, sizeof(v));
				return std::isfinite(v) ? v : 0.f;
			}
			case sample_type::s16: {
				int16_t v;
				std::memcpy(&v, p, sizeof(v));
				return v / 32768.f;
			}
			case sample_type::s24: {
				int32_t v = int32_t(uint32_t(p[0]) << 8 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 24);
				return float(v / 2147483648.0);
			}
			case sample_type::s32: {
				int32_t v;
				std::memcpy(&v, p, sizeof(v));
				return float(v / 2147483648.0);
			}
		}
		return 0.f;
	}

	void build_matrix()
	{
		matrix.assign(size_t(src.channels) * dst_channels, 0.f);
		if (src.channels == dst_channels || dst_channels > 2)
		{
			for (uint32_t c = 0; c < std::min(src.channels, dst_channels); ++c)
				matrix[c * dst_channels + c] = 1.f;
			return;
		}

		std::vector<uint32_t> positions = channel_positions();
		constexpr float minus_3db = 0.70710678f;
		for (uint32_t c = 0; c < src.channels; ++c)
		{
			float left = 0, right = 0;
			if (src.channels == 1)
				left = right = 1;
			else
			{
				switch (positions[c])
				{
					case front_left:
					case front_left_of_center:
						left = 1;
						break;
					case front_right:
					case front_right_of_center:
						right = 1;
						break;
					case front_center:
						left = right = minus_3db;
						break;
					case back_left:
					case side_left:
						left = minus_3db;
						break;
					case back_right:
					case side_right:
						right = minus_3db;
						break;
					case back_center:
						left = right = 0.5f;
						break;
					default: // LFE and unknown positions are dropped
						break;
				}
			}

			if (dst_channels == 1)
				matrix[c] = (left + right) / 2;
			else
			{
				matrix[c * 2] = left;
				matrix[c * 2 + 1] = right;
			}
		}
	}

	std::vector<uint32_t> channel_positions() const
	{
		static constexpr uint32_t default_order[] = {
		        front_left, front_right, front_center, low_frequency, back_left, back_right, side_left, side_right};
		std::vector<uint32_t> positions;
		if (src.channel_mask)
		{
			for (uint32_t bit = 0; bit < 32 && positions.size() < src.channels; ++bit)
				if (src.channel_mask & (1u << bit))
					positions.push_back(1u << bit);
		}
		else
		{
			for (uint32_t p: default_order)
				if (positions.size() < src.channels)
					positions.push_back(p);
		}
		positions.resize(src.channels, 0);
		return positions;
	}
};
} // namespace wivrn::audio_convert
