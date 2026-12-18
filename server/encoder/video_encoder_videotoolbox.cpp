#include "video_encoder_videotoolbox.h"

#include "utils/apple_vulkan_metal_bridge.h"
#include "utils/wivrn_vk_bundle.h"
#include "util/u_logging.h"

#include <simd/simd.h>
#include <algorithm>
#include <cmath>
#include <limits>
#include <stdexcept>

namespace wivrn
{
namespace
{
CFNumberRef
create_cf_number_s32(int32_t value)
{
	return CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &value);
}

CFNumberRef
create_cf_number_s64(int64_t value)
{
	return CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt64Type, &value);
}

std::string
osstatus_string(OSStatus status)
{
	return std::to_string(static_cast<int32_t>(status));
}

void
set_session_property(VTCompressionSessionRef session, CFStringRef key, CFTypeRef value)
{
	OSStatus status = VTSessionSetProperty(session, key, value);
	if (status != noErr)
		throw std::runtime_error("VTSessionSetProperty failed: " + osstatus_string(status));
}

void set_expected_frame_rate(VTCompressionSessionRef session, float fps)
{
	auto rate = create_cf_number_s32(std::max(1, int32_t(std::lround(fps))));
	const auto status = VTSessionSetProperty(session, kVTCompressionPropertyKey_ExpectedFrameRate, rate);
	CFRelease(rate);
	if (status != noErr)
		throw std::runtime_error("VideoToolbox frame rate: " + osstatus_string(status));
}

// IDR handler for the alpha stream (stream 2): never skip frames, every frame
// is forced IDR by the session config so no feedback cycle is needed.
class alpha_idr_handler : public idr_handler
{
public:
	void on_feedback(const from_headset::feedback &) override {}
	void reset() override {}
	bool should_skip(uint64_t, uint8_t) override { return false; }
};
CFDictionaryRef
create_source_attributes(uint32_t width, uint32_t height, OSType pixel_format)
{
	CFNumberRef width_number = create_cf_number_s32(width);
	CFNumberRef height_number = create_cf_number_s32(height);
	CFNumberRef pixel_format_number = create_cf_number_s32(int32_t(pixel_format));
	CFDictionaryRef io_surface_properties = CFDictionaryCreate(
	        kCFAllocatorDefault,
	        nullptr,
	        nullptr,
	        0,
	        &kCFTypeDictionaryKeyCallBacks,
	        &kCFTypeDictionaryValueCallBacks);

	const void * source_keys[] = {
	        kCVPixelBufferPixelFormatTypeKey,
	        kCVPixelBufferWidthKey,
	        kCVPixelBufferHeightKey,
	        kCVPixelBufferIOSurfacePropertiesKey,
	        kCVPixelBufferMetalCompatibilityKey,
	};
	const void * source_values[] = {
	        pixel_format_number,
	        width_number,
	        height_number,
	        io_surface_properties,
	        kCFBooleanTrue,
	};
	CFDictionaryRef source_attributes = CFDictionaryCreate(
	        kCFAllocatorDefault,
	        source_keys,
	        source_values,
	        5,
	        &kCFTypeDictionaryKeyCallBacks,
	        &kCFTypeDictionaryValueCallBacks);

	CFRelease(io_surface_properties);
	CFRelease(pixel_format_number);
	CFRelease(height_number);
	CFRelease(width_number);
	return source_attributes;
}

void
append_annexb_nal(std::vector<uint8_t> & out, const uint8_t * data, size_t size)
{
	static constexpr uint8_t start_code[] = {0, 0, 0, 1};
	out.insert(out.end(), std::begin(start_code), std::end(start_code));
	out.insert(out.end(), data, data + size);
}

bool
is_sync_sample(CMSampleBufferRef sample_buffer)
{
	CFArrayRef attachments = CMSampleBufferGetSampleAttachmentsArray(sample_buffer, false);
	if (attachments == nullptr || CFArrayGetCount(attachments) == 0)
		return true;

	auto * attachment = static_cast<CFDictionaryRef>(const_cast<void *>(CFArrayGetValueAtIndex(attachments, 0)));
	CFTypeRef not_sync = CFDictionaryGetValue(attachment, kCMSampleAttachmentKey_NotSync);
	return not_sync == nullptr || not_sync == kCFBooleanFalse;
}

void
append_annexb_sample(std::vector<uint8_t> & out, CMSampleBufferRef sample_buffer, bool sync)
{
	const auto desc = CMSampleBufferGetFormatDescription(sample_buffer);
	const auto get_parameter_set = CMFormatDescriptionGetMediaSubType(desc) == kCMVideoCodecType_HEVC
	                                     ? CMVideoFormatDescriptionGetHEVCParameterSetAtIndex
	                                     : CMVideoFormatDescriptionGetH264ParameterSetAtIndex;
	size_t count = 0;
	int nal_length = 0;
	auto status = get_parameter_set(desc, 0, nullptr, nullptr, &count, &nal_length);
	if (status != noErr || nal_length <= 0 || nal_length > 4)
		throw std::runtime_error("Invalid VideoToolbox NAL length: " + osstatus_string(status));

	// Prepend all parameter sets (VPS/SPS/PPS for HEVC, SPS/PPS for H.264).
	if (sync)
	{
		for (size_t i = 0; i < count; ++i)
		{
			const uint8_t * data = nullptr;
			size_t size = 0;
			status = get_parameter_set(desc, i, &data, &size, nullptr, nullptr);
			if (status != noErr)
				throw std::runtime_error("Failed to read VideoToolbox parameter set: " + osstatus_string(status));
			append_annexb_nal(out, data, size);
		}
	}

	CMBlockBufferRef block = CMSampleBufferGetDataBuffer(sample_buffer);
	if (block == nullptr)
		throw std::runtime_error("VideoToolbox sample is missing block buffer");

	const size_t total_size = CMBlockBufferGetDataLength(block);
	std::vector<uint8_t> payload(total_size);
	status = CMBlockBufferCopyDataBytes(block, 0, total_size, payload.data());
	if (status != noErr)
		throw std::runtime_error("Failed to copy VideoToolbox block buffer: " + osstatus_string(status));

	size_t offset = 0;
	while (offset + nal_length <= payload.size())
	{
		size_t unit_size = 0;
		for (size_t i = 0; i < nal_length; ++i)
			unit_size = (unit_size << 8) | payload[offset + i];
		offset += nal_length;
		if (offset + unit_size > payload.size())
			throw std::runtime_error("Invalid NAL unit size from VideoToolbox");
		append_annexb_nal(out, payload.data() + offset, unit_size);
		offset += unit_size;
	}
	if (offset != payload.size())
		throw std::runtime_error("Truncated NAL length in VideoToolbox sample");
}

class pixel_buffer_lock
{
	CVPixelBufferRef pixels;

public:
	explicit pixel_buffer_lock(CVPixelBufferRef pixels) : pixels(pixels)
	{
		if (const auto status = CVPixelBufferLockBaseAddress(pixels, 0))
			throw std::runtime_error("CVPixelBufferLockBaseAddress: " + osstatus_string(status));
	}

	~pixel_buffer_lock()
	{
		CVPixelBufferUnlockBaseAddress(pixels, 0);
	}
};

// Match the Metal kernel, including the high-bit alignment of 10-bit samples.
template <typename T>
void convert_pixels(const uint16_t * rgba, CVPixelBufferRef pixels, vk::Extent2D extent, bool alpha)
{
	auto pack = [](float value) -> T {
		value = std::clamp(value, 0.f, 1.f);
		if constexpr (sizeof(T) == 2)
			return std::lround(value * 1023) << 6;
		return std::lround(value * 255);
	};
	auto * luma = static_cast<T *>(CVPixelBufferGetBaseAddressOfPlane(pixels, 0));
	auto * chroma = static_cast<T *>(CVPixelBufferGetBaseAddressOfPlane(pixels, 1));
	const auto y_stride = CVPixelBufferGetBytesPerRowOfPlane(pixels, 0) / sizeof(T);
	const auto uv_stride = CVPixelBufferGetBytesPerRowOfPlane(pixels, 1) / sizeof(T);
	for (uint32_t row = 0; row < extent.height; row += 2)
	{
		for (uint32_t col = 0; col < extent.width; col += 2)
		{
			simd_float3 sum{};
			for (uint32_t y = row; y < row + 2; ++y)
				for (uint32_t x = col; x < col + 2; ++x)
				{
					const auto * p = rgba + (y * extent.width + x) * 4;
					const auto rgb = simd_make_float3(p[0], p[1], p[2]) / 65535.f;
					luma[y * y_stride + x] = pack(alpha ? rgb.x : simd_dot(rgb, simd_float3{0.2126f, 0.7152f, 0.0722f}));
					sum += rgb;
				}
			const auto avg = sum * 0.25f;
			auto * uv = chroma + row / 2 * uv_stride + col;
			uv[0] = pack(alpha ? 0.5f : 0.5f + simd_dot(avg, simd_float3{-0.1146f, -0.3854f, 0.5f}));
			uv[1] = pack(alpha ? 0.5f : 0.5f + simd_dot(avg, simd_float3{0.5f, -0.4542f, -0.0458f}));
		}
	}
}
} // namespace

video_encoder_videotoolbox::input::~input()
{
	if (pixels)
		CVPixelBufferRelease(pixels);
}

video_encoder_videotoolbox::video_encoder_videotoolbox(
        wivrn::vk_bundle & vk, const encoder_settings & settings, uint8_t stream_idx) :
        video_encoder(vk, stream_idx, vk.queue.family_index, settings,
                      stream_idx == 2 ? std::unique_ptr<idr_handler>(std::make_unique<alpha_idr_handler>())
                                      : std::unique_ptr<idr_handler>(std::make_unique<default_idr_handler>()),
                      true),
        vk(vk),
        alpha(stream_idx == 2),
        ten_bit(settings.bit_depth == 10),
        options(settings.videotoolbox),
        codec(settings.codec == h265 ? kCMVideoCodecType_HEVC : kCMVideoCodecType_H264),
        format(ten_bit ? kCVPixelFormatType_420YpCbCr10BiPlanarFullRange : kCVPixelFormatType_420YpCbCr8BiPlanarFullRange),
        current_bitrate(std::min<uint64_t>(settings.bitrate, std::numeric_limits<uint32_t>::max())),
        current_mode(options.effective(settings.fps))
{
	if ((settings.codec != h265 && settings.codec != h264) ||
	    (settings.bit_depth != 8 && !ten_bit) || (settings.codec == h264 && ten_bit))
		throw std::runtime_error("VideoToolbox requires 8-bit H.264 or 8/10-bit HEVC");

	update_frame_rate(settings.fps, current_bitrate);
	try
	{
		for (auto & input: inputs)
		{
			const auto attrs = create_source_attributes(extent.width, extent.height, format);
			const auto status = CVPixelBufferCreate(kCFAllocatorDefault, extent.width, extent.height, format, attrs, &input.pixels);
			CFRelease(attrs);
			if (status != noErr)
				throw std::runtime_error("CVPixelBufferCreate: " + osstatus_string(status));
			CVBufferSetAttachment(input.pixels, kCVImageBufferColorPrimariesKey,
			                      kCVImageBufferColorPrimaries_ITU_R_709_2, kCVAttachmentMode_ShouldPropagate);
			CVBufferSetAttachment(input.pixels, kCVImageBufferYCbCrMatrixKey,
			                      kCVImageBufferYCbCrMatrix_ITU_R_709_2, kCVAttachmentMode_ShouldPropagate);
			CVBufferSetAttachment(input.pixels, kCVImageBufferTransferFunctionKey,
			                      kCVImageBufferTransferFunction_ITU_R_709_2, kCVAttachmentMode_ShouldPropagate);
		}

		if (apple_vulkan_metal_bridge::supported(vk))
		{
			try
			{
				const std::array buffers{inputs[0].pixels, inputs[1].pixels};
				bridge = std::make_unique<apple_vulkan_metal_bridge>(vk, extent, buffers);
			}
			catch (const std::exception & e)
			{
				U_LOG_W("VideoToolbox Metal bridge unavailable: %s", e.what());
			}
		}
		if (!bridge)
		{
			target_layout = vk::ImageLayout::eTransferSrcOptimal;
			cmd_pool = vk.device.createCommandPool({
			        .flags = vk::CommandPoolCreateFlagBits::eResetCommandBuffer,
			        .queueFamilyIndex = vk.queue.family_index,
			});
			auto cmds = vk.device.allocateCommandBuffers({.commandPool = *cmd_pool, .commandBufferCount = num_slots});
			for (size_t i = 0; i < num_slots; ++i)
			{
				auto & input = inputs[i];
				input.cmd = std::move(cmds[i]);
				input.fence = vk.device.createFence({.flags = vk::FenceCreateFlagBits::eSignaled});
				input.rgba = buffer_allocation(
				        vk.device,
				        {.size = vk::DeviceSize(extent.width) * extent.height * 4 * sizeof(uint16_t), .usage = vk::BufferUsageFlagBits::eTransferDst},
				        {.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT, .usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST},
				        "VideoToolbox RGBA staging");
			}
		}
	}
	catch (...)
	{
		close_session();
		throw;
	}
}

void video_encoder_videotoolbox::create_session(float fps, uint32_t bitrate_bps)
{
	const auto attributes = create_source_attributes(extent.width, extent.height, format);
	const void * keys[] = {
	        kVTVideoEncoderSpecification_RequireHardwareAcceleratedVideoEncoder,
	        kVTVideoEncoderSpecification_EnableLowLatencyRateControl,
	};
	// On the M4 Pro the low-latency HEVC encoder blocks in EncodeFrame
	// and rejects the speed hint. Standard real-time HEVC can overlap the
	// eye encodes while we still wait for each slot's own callback.
	const auto mode = options.effective(fps);
	const void * values[] = {kCFBooleanTrue, mode == videotoolbox_options::low_latency ? kCFBooleanTrue : kCFBooleanFalse};
	const auto spec = CFDictionaryCreate(kCFAllocatorDefault, keys, values, std::size(keys),
	                                     &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	VTCompressionSessionRef session = nullptr;
	const auto status = VTCompressionSessionCreate(kCFAllocatorDefault, extent.width, extent.height,
	                                               codec, spec, attributes, nullptr,
	                                               output_callback, nullptr, &session);
	CFRelease(spec);
	CFRelease(attributes);

	try
	{
		if (status != noErr || !session)
			throw std::runtime_error("VTCompressionSessionCreate: " + osstatus_string(status));
		configure_session(session, fps, bitrate_bps);
	}
	catch (...)
	{
		if (session)
		{
			VTCompressionSessionInvalidate(session);
			CFRelease(session);
		}
		throw;
	}

	close_session();
	active_session = session;
	current_mode = mode;
	current_bitrate = bitrate_bps;
}

void video_encoder_videotoolbox::configure_session(VTCompressionSessionRef session, float fps, uint32_t bitrate_bps)
{
	set_session_property(session, kVTCompressionPropertyKey_RealTime, kCFBooleanTrue);
	set_session_property(session, kVTCompressionPropertyKey_AllowFrameReordering, kCFBooleanFalse);
	if (codec == kCMVideoCodecType_HEVC)
		set_session_property(session, kVTCompressionPropertyKey_ProfileLevel,
		                     ten_bit ? kVTProfileLevel_HEVC_Main10_AutoLevel : kVTProfileLevel_HEVC_Main_AutoLevel);
	else if (VTSessionSetProperty(session, kVTCompressionPropertyKey_ProfileLevel, kVTProfileLevel_H264_High_AutoLevel) != noErr)
		set_session_property(session, kVTCompressionPropertyKey_ProfileLevel, kVTProfileLevel_H264_Main_AutoLevel);
	set_session_property(session, kVTCompressionPropertyKey_TransferFunction, kCVImageBufferTransferFunction_ITU_R_709_2);
	set_session_property(session, kVTCompressionPropertyKey_ColorPrimaries, kCVImageBufferColorPrimaries_ITU_R_709_2);
	set_session_property(session, kVTCompressionPropertyKey_YCbCrMatrix, kCVImageBufferYCbCrMatrix_ITU_R_709_2);
	auto interval = create_cf_number_s32(alpha ? 1 : std::numeric_limits<int32_t>::max() / 2);
	VTSessionSetProperty(session, kVTCompressionPropertyKey_MaxKeyFrameInterval, interval);
	CFRelease(interval);
	set_expected_frame_rate(session, fps);
	const auto mode = options.effective(fps);
	if (mode != videotoolbox_options::low_latency)
	{
		const bool speed = mode == videotoolbox_options::speed;
		const auto result = VTSessionSetProperty(session, kVTCompressionPropertyKey_PrioritizeEncodingSpeedOverQuality,
		                                         speed ? kCFBooleanTrue : kCFBooleanFalse);
		if (result != noErr)
			U_LOG_W("VideoToolbox stream %u: speed preference rejected (%d), using encoder default",
			        unsigned(stream_idx), int(result));
		else
			U_LOG_I("VideoToolbox stream %u at %.2f Hz: %s", unsigned(stream_idx), fps, speed ? "speed" : "quality");
	}
	update_bitrate(session, bitrate_bps);

	if (const auto status = VTCompressionSessionPrepareToEncodeFrames(session))
		throw std::runtime_error("VTCompressionSessionPrepareToEncodeFrames: " + osstatus_string(status));
}

void video_encoder_videotoolbox::update_frame_rate(float fps, uint32_t bitrate_bps)
{
	const CMTime duration = CMTimeMake(1'000'000, std::max(1, int32_t(std::lround(fps * 1'000'000))));

	// The M4 Pro accepts a new speed hint after preparation but keeps
	// encoding at the original speed. Replace only on a mode transition,
	// between callbacks and before the rate change's forced IDR.
	if (active_session && options.effective(fps) == current_mode)
		set_expected_frame_rate(active_session, fps);
	else
	{
		try
		{
			create_session(fps, bitrate_bps);
		}
		catch (const std::exception & e)
		{
			if (!active_session)
				throw;
			U_LOG_W("VideoToolbox stream %u: keeping previous mode: %s", unsigned(stream_idx), e.what());
			set_expected_frame_rate(active_session, fps);
		}
	}
	frame_duration = duration;
}

void video_encoder_videotoolbox::update_bitrate(VTCompressionSessionRef session, uint32_t bitrate_bps)
{
	if (alpha)
		bitrate_bps = std::max(bitrate_bps, videotoolbox_options::alpha_bitrate_floor);

	auto rate = create_cf_number_s32(std::min<uint32_t>(bitrate_bps, std::numeric_limits<int32_t>::max()));
	const auto status = VTSessionSetProperty(session, kVTCompressionPropertyKey_AverageBitRate, rate);
	CFRelease(rate);
	if (status != noErr)
		throw std::runtime_error("VideoToolbox bitrate: " + osstatus_string(status));

	// Allow a one-second peak of 1.5 times the average for keyframe bursts.
	auto bytes = create_cf_number_s64(std::max<int64_t>(1, int64_t(bitrate_bps) * 3 / 16));
	auto seconds = create_cf_number_s64(1);
	const void * values[] = {bytes, seconds};
	auto limits = CFArrayCreate(kCFAllocatorDefault, values, 2, &kCFTypeArrayCallBacks);
	const auto limits_status = VTSessionSetProperty(session, kVTCompressionPropertyKey_DataRateLimits, limits);
	CFRelease(limits);
	CFRelease(seconds);
	CFRelease(bytes);
	if (limits_status != noErr && limits_status != kVTPropertyNotSupportedErr)
		U_LOG_W("VideoToolbox stream %u: DataRateLimits rejected (%d)", unsigned(stream_idx), int(limits_status));
}

void video_encoder_videotoolbox::present_image(vk::Image image, vk::SemaphoreSubmitInfo ready, uint8_t slot, uint64_t)
{
	auto & input = inputs[slot];
	input.source = image;
	input.ready = ready;
	if (bridge)
		return;

	// Start the fallback readback before handing the frame to the encoder.

	if (vk.device.waitForFences(*input.fence, true, UINT64_MAX) != vk::Result::eSuccess)
		throw std::runtime_error("VideoToolbox staging slot wait failed");
	input.cmd.begin({.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit});
	input.cmd.copyImageToBuffer(image, target_layout, input.rgba, vk::BufferImageCopy{
	        .imageSubresource = {.aspectMask = vk::ImageAspectFlagBits::eColor, .baseArrayLayer = stream_idx, .layerCount = 1},
	        .imageExtent = {.width = extent.width, .height = extent.height, .depth = 1},
	});
	input.cmd.end();

	std::lock_guard lock(vk.queue.mutex);
	ready.stageMask = vk::PipelineStageFlagBits2::eTransfer;
	const vk::CommandBufferSubmitInfo command{.commandBuffer = *input.cmd};
	vk.device.resetFences(*input.fence);
	vk.queue.queue.submit2(vk::SubmitInfo2{
	        .waitSemaphoreInfoCount = 1, .pWaitSemaphoreInfos = &ready,
	        .commandBufferInfoCount = 1, .pCommandBufferInfos = &command,
	}, *input.fence);
}

void video_encoder_videotoolbox::copy_pixels(uint8_t slot)
{
	auto & input = inputs[slot];
	if (bridge)
	{
		const vk::SemaphoreWaitInfo wait{
		        .semaphoreCount = 1, .pSemaphores = &input.ready.semaphore, .pValues = &input.ready.value,
		};
		if (vk.device.waitSemaphores(wait, UINT64_MAX) != vk::Result::eSuccess)
			throw std::runtime_error("VideoToolbox compositor wait failed");
		bridge->copy_image_to_slot(input.source, slot, stream_idx);
		return;
	}

	if (vk.device.waitForFences(*input.fence, true, UINT64_MAX) != vk::Result::eSuccess)
		throw std::runtime_error("VideoToolbox readback wait failed");
	const auto * rgba = input.rgba.data<uint16_t>();
	vk::detail::resultCheck(vk::Result(vmaInvalidateAllocation(vk_allocator::instance(), input.rgba, 0, VK_WHOLE_SIZE)),
	                        "VideoToolbox readback invalidate");

	const pixel_buffer_lock lock(input.pixels);
	if (ten_bit)
		convert_pixels<uint16_t>(rgba, input.pixels, extent, alpha);
	else
		convert_pixels<uint8_t>(rgba, input.pixels, extent, alpha);
}

void video_encoder_videotoolbox::output_callback(void *, void * frame, OSStatus status, VTEncodeInfoFlags flags, CMSampleBufferRef sample)
{
	auto & request = *static_cast<encode_request *>(frame);
	std::lock_guard lock(request.mutex);
	try
	{
		if (status != noErr)
			throw std::runtime_error("VideoToolbox callback: " + osstatus_string(status));
		if (!(flags & kVTEncodeInfo_FrameDropped))
		{
			if (!sample || !CMSampleBufferDataIsReady(sample))
				throw std::runtime_error("VideoToolbox returned an empty sample");
			request.sync = is_sync_sample(sample);
			append_annexb_sample(request.bitstream, sample, request.sync);
		}
	}
	catch (const std::exception & e)
	{
		request.error = e.what();
	}
	request.completed = true;
	request.cv.notify_one();
}

std::optional<video_encoder::data> video_encoder_videotoolbox::encode(uint8_t slot, uint64_t frame_index)
{
	if (pending_request)
	{
		bool completed;
		{
			std::lock_guard lock(pending_request->mutex);
			completed = pending_request->completed;
		}
		if (!completed)
		{
			idr->reset();
			return {};
		}
		pending_request.reset();
	}

	const auto rate = pending_framerate.exchange(0);
	auto bitrate = pending_bitrate.load();
	if (rate)
	{
		update_frame_rate(rate, bitrate ? bitrate : current_bitrate);
		idr->reset();
	}
	if (bitrate)
	{
		// A replacement session already applied this target before preparation.
		if (bitrate != current_bitrate)
		{
			update_bitrate(active_session, bitrate);
			current_bitrate = bitrate;
		}
		// Acknowledge only the applied target, preserving any newer request.
		pending_bitrate.compare_exchange_strong(bitrate, 0);
	}

	copy_pixels(slot);
	const bool keyframe = alpha || static_cast<default_idr_handler &>(*idr).get_type(frame_index, stream_idx) == default_idr_handler::frame_type::i;
	CFDictionaryRef props = nullptr;
	if (keyframe)
	{
		const void * keys[] = {kVTEncodeFrameOptionKey_ForceKeyFrame};
		const void * values[] = {kCFBooleanTrue};
		props = CFDictionaryCreate(kCFAllocatorDefault, keys, values, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	}

	auto request = std::make_shared<encode_request>();
	const auto pts = next_pts;
	next_pts = CMTimeAdd(next_pts, frame_duration);
	VTEncodeInfoFlags flags = 0;
	const auto status = VTCompressionSessionEncodeFrame(active_session, inputs[slot].pixels, pts, frame_duration,
	                                                   props, request.get(), &flags);
	if (props)
		CFRelease(props);
	if (status != noErr)
	{
		idr->reset();
		throw std::runtime_error("VTCompressionSessionEncodeFrame: " + osstatus_string(status));
	}

	{
		std::unique_lock lock(request->mutex);
		if (!request->cv.wait_for(lock, std::chrono::milliseconds(50), [&] { return request->completed; }))
		{
			// Keep the callback storage and pixel buffer alive until VT completes.
			pending_request = request;
			idr->reset();
			U_LOG_W("VideoToolbox callback late on stream %u", unsigned(stream_idx));
			return {};
		}
	}

	if (!request->error.empty())
	{
		idr->reset();
		throw std::runtime_error(request->error);
	}
	if (request->bitstream.empty())
	{
		idr->reset();
		return {};
	}

	return data{
	        .encoder = this,
	        .span = request->bitstream,
	        .mem = request,
	        .prefer_control = !alpha && request->sync,
	};
}

void video_encoder_videotoolbox::close_session()
{
	if (active_session)
	{
		VTCompressionSessionCompleteFrames(active_session, kCMTimeInvalid);
		VTCompressionSessionInvalidate(active_session);
		CFRelease(active_session);
		active_session = nullptr;
	}
}

video_encoder_videotoolbox::~video_encoder_videotoolbox()
{
	close_session();
}

} // namespace wivrn
