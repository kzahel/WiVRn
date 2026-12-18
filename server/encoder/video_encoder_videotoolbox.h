#pragma once

#include "encoder_settings.h"
#include "video_encoder.h"
#include "vk/allocation.h"

#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <VideoToolbox/VideoToolbox.h>

namespace wivrn
{
class apple_vulkan_metal_bridge;

class video_encoder_videotoolbox : public video_encoder
{
	struct encode_request
	{
		std::mutex mutex;
		std::condition_variable cv;
		bool completed = false;
		bool sync = false;
		std::string error;
		std::vector<uint8_t> bitstream;
	};

	struct input
	{
		buffer_allocation rgba;
		vk::raii::CommandBuffer cmd = nullptr;
		vk::raii::Fence fence = nullptr;
		vk::Image source;
		vk::SemaphoreSubmitInfo ready;
		CVPixelBufferRef pixels = nullptr;

		~input();
	};

	wivrn::vk_bundle & vk;
	const bool alpha;
	const bool ten_bit;
	const videotoolbox_options options;
	const CMVideoCodecType codec;
	const OSType format;
	uint32_t current_bitrate;
	videotoolbox_options::mode current_mode;
	VTCompressionSessionRef active_session = nullptr;
	vk::raii::CommandPool cmd_pool = nullptr;
	std::array<input, num_slots> inputs;
	std::unique_ptr<apple_vulkan_metal_bridge> bridge;
	std::shared_ptr<encode_request> pending_request;
	CMTime next_pts = kCMTimeZero;
	CMTime frame_duration = kCMTimeInvalid;

	void close_session();
	void create_session(float fps, uint32_t bitrate_bps);
	void configure_session(VTCompressionSessionRef, float fps, uint32_t bitrate_bps);
	void update_frame_rate(float fps, uint32_t bitrate_bps);
	void update_bitrate(VTCompressionSessionRef, uint32_t bitrate_bps);
	void copy_pixels(uint8_t slot);

	static void output_callback(void *, void *, OSStatus, VTEncodeInfoFlags, CMSampleBufferRef);

public:
	video_encoder_videotoolbox(wivrn::vk_bundle &, const encoder_settings &, uint8_t stream_idx);
	~video_encoder_videotoolbox() override;

	void present_image(vk::Image, vk::SemaphoreSubmitInfo, uint8_t slot, uint64_t frame_index) override;
	std::optional<data> encode(uint8_t slot, uint64_t frame_index) override;
};

} // namespace wivrn
