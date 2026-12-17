#include "video_encoder_videotoolbox.h"

#include "encoder_settings.h"
#include "utils/apple_vulkan_metal_bridge.h"
#include "utils/wivrn_vk_bundle.h"
#include "util/u_logging.h"

#include <Accelerate/Accelerate.h>
#include <algorithm>
#include <cmath>
#include <cstring>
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

void
append_h264_parameter_sets(std::vector<uint8_t> & out, CMFormatDescriptionRef format_description)
{
	size_t parameter_set_count = 0;
	int nal_length = 0;
	const uint8_t * parameter_set = nullptr;
	size_t parameter_set_size = 0;
	OSStatus status = CMVideoFormatDescriptionGetH264ParameterSetAtIndex(
	        format_description,
	        0,
	        &parameter_set,
	        &parameter_set_size,
	        &parameter_set_count,
	        &nal_length);
	if (status != noErr)
		throw std::runtime_error("Failed to read H.264 parameter sets: " + osstatus_string(status));

	append_annexb_nal(out, parameter_set, parameter_set_size);
	for (size_t index = 1; index < parameter_set_count; ++index)
	{
		status = CMVideoFormatDescriptionGetH264ParameterSetAtIndex(
		        format_description,
		        index,
		        &parameter_set,
		        &parameter_set_size,
		        nullptr,
		        nullptr);
		if (status != noErr)
			throw std::runtime_error("Failed to read H.264 parameter set: " + osstatus_string(status));
		append_annexb_nal(out, parameter_set, parameter_set_size);
	}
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
append_h264_sample(std::vector<uint8_t> & out, CMSampleBufferRef sample_buffer)
{
	CMFormatDescriptionRef format_description = CMSampleBufferGetFormatDescription(sample_buffer);
	if (is_sync_sample(sample_buffer))
		append_h264_parameter_sets(out, format_description);

	int nal_length = 0;
	OSStatus status = CMVideoFormatDescriptionGetH264ParameterSetAtIndex(
	        format_description,
	        0,
	        nullptr,
	        nullptr,
	        nullptr,
	        &nal_length);
	if (status != noErr)
		throw std::runtime_error("Failed to query H.264 NAL length: " + osstatus_string(status));
	if (nal_length <= 0)
		throw std::runtime_error("Invalid H.264 NAL length from VideoToolbox");

	CMBlockBufferRef block = CMSampleBufferGetDataBuffer(sample_buffer);
	if (block == nullptr)
		throw std::runtime_error("VideoToolbox sample is missing block buffer");

	const size_t total_size = CMBlockBufferGetDataLength(block);
	std::vector<uint8_t> avcc(total_size);
	status = CMBlockBufferCopyDataBytes(block, 0, total_size, avcc.data());
	if (status != noErr)
		throw std::runtime_error("Failed to copy H.264 block buffer: " + osstatus_string(status));

	size_t offset = 0;
	while (offset + nal_length <= avcc.size())
	{
		size_t unit_size = 0;
		for (size_t i = 0; i < nal_length; ++i)
			unit_size = (unit_size << 8) | avcc[offset + i];
		offset += nal_length;
		if (offset + unit_size > avcc.size())
			throw std::runtime_error("Invalid AVCC NAL length from VideoToolbox");
		append_annexb_nal(out, avcc.data() + offset, unit_size);
		offset += unit_size;
	}
	if (offset != avcc.size())
		throw std::runtime_error("Trailing AVCC bytes from VideoToolbox sample");
}

constexpr uint32_t alpha_bitrate_floor = 5'000'000;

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
        alpha(stream_idx == 2)
{
	if (settings.bit_depth != 8 || settings.codec != h264)
		throw std::runtime_error("VideoToolbox requires 8-bit H.264");

	const OSType format = alpha ? kCVPixelFormatType_420YpCbCr8BiPlanarFullRange : kCVPixelFormatType_32BGRA;
	const auto attributes = create_source_attributes(extent.width, extent.height, format);
	const void * keys[] = {
	        kVTVideoEncoderSpecification_RequireHardwareAcceleratedVideoEncoder,
	        kVTVideoEncoderSpecification_EnableLowLatencyRateControl,
	};
	const void * values[] = {kCFBooleanTrue, kCFBooleanTrue};
	const auto spec = CFDictionaryCreate(kCFAllocatorDefault, keys, values, std::size(keys),
	                                     &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	const auto status = VTCompressionSessionCreate(kCFAllocatorDefault, extent.width, extent.height,
	                                               kCMVideoCodecType_H264, spec, attributes, nullptr,
	                                               output_callback, nullptr, &session);
	CFRelease(spec);
	CFRelease(attributes);

	if (status != noErr || !session)
		throw std::runtime_error("VTCompressionSessionCreate: " + osstatus_string(status));

	try
	{
		configure_session(settings);
		for (auto & input: inputs)
		{
			const auto attrs = create_source_attributes(extent.width, extent.height, format);
			const auto status = CVPixelBufferCreate(kCFAllocatorDefault, extent.width, extent.height, format, attrs, &input.pixels);
			CFRelease(attrs);
			if (status != noErr)
				throw std::runtime_error("CVPixelBufferCreate: " + osstatus_string(status));
		}

		if (!alpha && apple_vulkan_metal_bridge::supported(vk))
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
				        {.size = vk::DeviceSize(extent.width) * extent.height * 4, .usage = vk::BufferUsageFlagBits::eTransferDst},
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

void video_encoder_videotoolbox::configure_session(const encoder_settings & settings)
{
	set_session_property(session, kVTCompressionPropertyKey_RealTime, kCFBooleanTrue);
	set_session_property(session, kVTCompressionPropertyKey_AllowFrameReordering, kCFBooleanFalse);
	set_session_property(session, kVTCompressionPropertyKey_ProfileLevel, kVTProfileLevel_H264_Main_AutoLevel);
	VTSessionSetProperty(session, kVTCompressionPropertyKey_ColorPrimaries, kCVImageBufferColorPrimaries_ITU_R_709_2);
	VTSessionSetProperty(session, kVTCompressionPropertyKey_YCbCrMatrix, kCVImageBufferYCbCrMatrix_ITU_R_709_2);
	auto interval = create_cf_number_s32(alpha ? 1 : std::numeric_limits<int32_t>::max() / 2);
	VTSessionSetProperty(session, kVTCompressionPropertyKey_MaxKeyFrameInterval, interval);
	CFRelease(interval);
	update_frame_rate(settings.fps);
	update_bitrate(settings.bitrate);

	if (const auto status = VTCompressionSessionPrepareToEncodeFrames(session))
		throw std::runtime_error("VTCompressionSessionPrepareToEncodeFrames: " + osstatus_string(status));
}

void video_encoder_videotoolbox::update_frame_rate(float fps)
{
	frame_duration = CMTimeMake(1'000'000, std::max(1, int32_t(std::lround(fps * 1'000'000))));
	auto rate = create_cf_number_s32(std::max(1, int32_t(std::lround(fps))));
	const auto status = VTSessionSetProperty(session, kVTCompressionPropertyKey_ExpectedFrameRate, rate);
	CFRelease(rate);
	if (status != noErr)
		throw std::runtime_error("VideoToolbox frame rate: " + osstatus_string(status));
}

void video_encoder_videotoolbox::update_bitrate(uint32_t bitrate_bps)
{
	if (alpha)
		bitrate_bps = std::max(bitrate_bps, alpha_bitrate_floor);

	auto rate = create_cf_number_s32(std::min<uint32_t>(bitrate_bps, std::numeric_limits<int32_t>::max()));
	const auto status = VTSessionSetProperty(session, kVTCompressionPropertyKey_AverageBitRate, rate);
	CFRelease(rate);
	if (status != noErr)
		throw std::runtime_error("VideoToolbox bitrate: " + osstatus_string(status));

	auto bytes = create_cf_number_s64(std::max<uint32_t>(1, bitrate_bps / 8));
	auto seconds = create_cf_number_s64(1);
	const void * values[] = {bytes, seconds};
	auto limits = CFArrayCreate(kCFAllocatorDefault, values, 2, &kCFTypeArrayCallBacks);
	VTSessionSetProperty(session, kVTCompressionPropertyKey_DataRateLimits, limits);
	CFRelease(limits);
	CFRelease(seconds);
	CFRelease(bytes);
}

void video_encoder_videotoolbox::present_image(vk::Image image, vk::SemaphoreSubmitInfo ready, uint8_t slot, uint64_t)
{
	auto & input = inputs[slot];
	input.source = image;
	input.ready = ready;
	// Submit Vulkan readback before returning from layer_commit so that each
	// encoder can convert and compress independently once its fence signals.
	if (bridge)
		return;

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
	auto * rgba = input.rgba.data<uint8_t>();
	vk::detail::resultCheck(vk::Result(vmaInvalidateAllocation(vk_allocator::instance(), input.rgba, 0, VK_WHOLE_SIZE)),
	                        "VideoToolbox readback invalidate");

	const pixel_buffer_lock lock(input.pixels);
	if (alpha)
	{
		auto * y = static_cast<uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(input.pixels, 0));
		const auto y_stride = CVPixelBufferGetBytesPerRowOfPlane(input.pixels, 0);
		for (uint32_t row = 0; row < extent.height; ++row)
			for (uint32_t x = 0; x < extent.width; ++x)
				y[row * y_stride + x] = rgba[(row * extent.width + x) * 4];

		std::memset(CVPixelBufferGetBaseAddressOfPlane(input.pixels, 1), 128,
		            CVPixelBufferGetBytesPerRowOfPlane(input.pixels, 1) * CVPixelBufferGetHeightOfPlane(input.pixels, 1));
	}
	else
	{
		const vImage_Buffer src{rgba, extent.height, extent.width, size_t(extent.width) * 4};
		const vImage_Buffer dst{CVPixelBufferGetBaseAddress(input.pixels), extent.height, extent.width,
		                        CVPixelBufferGetBytesPerRow(input.pixels)};
		const uint8_t order[4] = {2, 1, 0, 3};
		if (vImagePermuteChannels_ARGB8888(&src, &dst, order, kvImageNoFlags) != kvImageNoError)
			throw std::runtime_error("VideoToolbox BGRA conversion failed");
	}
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
			append_h264_sample(request.bitstream, sample);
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
			return {};
		pending_request.reset();
	}

	const auto rate = pending_framerate.exchange(0);
	const auto bitrate = pending_bitrate.exchange(0);
	if (rate)
		update_frame_rate(rate);
	if (bitrate)
		update_bitrate(bitrate);
	if (rate || bitrate)
		idr->reset();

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
	const auto status = VTCompressionSessionEncodeFrame(session, inputs[slot].pixels, pts, frame_duration,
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
	        .prefer_control = request->sync,
	};
}

void video_encoder_videotoolbox::close_session()
{
	if (session)
	{
		VTCompressionSessionCompleteFrames(session, kCMTimeInvalid);
		VTCompressionSessionInvalidate(session);
		CFRelease(session);
		session = nullptr;
	}
}

video_encoder_videotoolbox::~video_encoder_videotoolbox()
{
	close_session();
}

} // namespace wivrn
