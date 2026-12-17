#include "apple_vulkan_metal_bridge.h"

#include "wivrn_vk_bundle.h"
#include "vk/vk_helpers.h"

#include <CoreVideo/CVMetalTextureCache.h>
#include <Foundation/Foundation.h>
#include <Metal/Metal.h>

#include <array>
#include <stdexcept>
#include <string>
#include <map>

namespace wivrn
{
namespace
{
std::string
ns_error_string(NSError * error, const char * fallback)
{
	if (error == nil || error.localizedDescription == nil)
		return fallback;
	return error.localizedDescription.UTF8String;
}

class mtl_texture_handle
{
public:
	mtl_texture_handle() = default;

	explicit mtl_texture_handle(id<MTLTexture> texture) :
	        texture_([texture retain])
	{}

	mtl_texture_handle(mtl_texture_handle && other) noexcept :
	        texture_(other.texture_)
	{
		other.texture_ = nil;
	}

	mtl_texture_handle & operator=(mtl_texture_handle && other) noexcept
	{
		if (this == &other)
			return *this;
		reset();
		texture_ = other.texture_;
		other.texture_ = nil;
		return *this;
	}

	mtl_texture_handle(const mtl_texture_handle &) = delete;
	mtl_texture_handle & operator=(const mtl_texture_handle &) = delete;

	~mtl_texture_handle()
	{
		reset();
	}

	id<MTLTexture> get() const
	{
		return texture_;
	}

private:
	void reset()
	{
		if (texture_ != nil)
		{
			[texture_ release];
			texture_ = nil;
		}
	}

	id<MTLTexture> texture_ = nil;
};

class cv_metal_texture_handle
{
public:
	cv_metal_texture_handle() = default;

	explicit cv_metal_texture_handle(CVMetalTextureRef texture) :
	        texture_(texture)
	{}

	cv_metal_texture_handle(cv_metal_texture_handle && other) noexcept :
	        texture_(other.texture_)
	{
		other.texture_ = nullptr;
	}

	cv_metal_texture_handle & operator=(cv_metal_texture_handle && other) noexcept
	{
		if (this == &other)
			return *this;
		reset();
		texture_ = other.texture_;
		other.texture_ = nullptr;
		return *this;
	}

	cv_metal_texture_handle(const cv_metal_texture_handle &) = delete;
	cv_metal_texture_handle & operator=(const cv_metal_texture_handle &) = delete;

	~cv_metal_texture_handle()
	{
		reset();
	}

	id<MTLTexture> get() const
	{
		return texture_ ? CVMetalTextureGetTexture(texture_) : nil;
	}

private:
	void reset()
	{
		if (texture_ != nullptr)
		{
			CFRelease(texture_);
			texture_ = nullptr;
		}
	}

	CVMetalTextureRef texture_ = nullptr;
};
} // namespace

struct apple_vulkan_metal_bridge::impl
{
	struct slot_texture
	{
		cv_metal_texture_handle luma;
		cv_metal_texture_handle chroma;
		bool ten_bit;
	};

	struct source_texture
	{
		vk::raii::ImageView image_view = nullptr;
		mtl_texture_handle texture;
	};

	wivrn::vk_bundle & vk;
	vk::Extent2D extent;
	id<MTLDevice> device = nil;
	id<MTLCommandQueue> queue = nil;
	id<MTLLibrary> library = nil;
	id<MTLComputePipelineState> pipeline = nil;
	CVMetalTextureCacheRef texture_cache = nullptr;
	std::array<slot_texture, 2> slot_textures = {};
	std::map<std::pair<uint64_t, uint32_t>, source_texture> source_textures;

	impl(wivrn::vk_bundle & vk, vk::Extent2D extent) : vk(vk), extent(extent) {}

	void initialize(std::span<CVPixelBufferRef const> pixel_buffers)
	{
		if (pixel_buffers.size() != slot_textures.size())
			throw std::runtime_error("Apple VT GPU bridge received an unexpected slot count");

		@autoreleasepool
		{
			VkExportMetalDeviceInfoEXT metal{
			        .sType = VK_STRUCTURE_TYPE_EXPORT_METAL_DEVICE_INFO_EXT,
			};
			VkExportMetalObjectsInfoEXT export_info{
			        .sType = VK_STRUCTURE_TYPE_EXPORT_METAL_OBJECTS_INFO_EXT,
			        .pNext = &metal,
			};
			vk.device.getDispatcher()->vkExportMetalObjectsEXT(*vk.device, &export_info);
			device = [metal.mtlDevice retain];
			if (device == nil)
				throw std::runtime_error("Failed to create Metal device for Apple VT GPU bridge");

			queue = [device newCommandQueue];
			if (queue == nil)
				throw std::runtime_error("Failed to create Metal command queue for Apple VT GPU bridge");

			NSString * source = [NSString stringWithUTF8String:R"(
#include <metal_stdlib>
using namespace metal;

// Full-range 10-bit samples occupy the high bits of each 16-bit word.
float4 pack_sample(float4 value, bool ten_bit)
{
	value = saturate(value);
	return ten_bit ? round(value * 1023.0f) * (64.0f / 65535.0f) : value;
}

kernel void rgba_to_ycbcr(texture2d<float, access::read> src [[texture(0)]],
                          texture2d<float, access::write> luma [[texture(1)]],
                          texture2d<float, access::write> chroma [[texture(2)]],
                          constant uint2 & flags [[buffer(0)]],
                          uint2 gid [[thread_position_in_grid]])
{
	if (gid.x >= chroma.get_width() || gid.y >= chroma.get_height())
		return;

	bool alpha = flags.x;
	bool ten_bit = flags.y;
	float3 sum = 0;
	for (uint y = 0; y < 2; ++y)
		for (uint x = 0; x < 2; ++x)
		{
			uint2 pos = gid * 2 + uint2(x, y);
			float3 rgb = src.read(pos).rgb;
			float Y = alpha ? rgb.r : dot(rgb, float3(0.2126f, 0.7152f, 0.0722f));
			luma.write(pack_sample(float4(Y), ten_bit), pos);
			sum += rgb;
		}

	float2 uv = 0.5f;
	if (!alpha)
	{
		float3 avg = sum * 0.25f;
		uv.x += dot(avg, float3(-0.1146f, -0.3854f, 0.5f));
		uv.y += dot(avg, float3(0.5f, -0.4542f, -0.0458f));
	}
	chroma.write(pack_sample(float4(uv, 0, 0), ten_bit), gid);
}
)"];

			NSError * error = nil;
			library = [device newLibraryWithSource:source options:nil error:&error];
			if (library == nil)
				throw std::runtime_error("Failed to compile Metal shader library for Apple VT GPU bridge: " +
				                         ns_error_string(error, "unknown"));

			id<MTLFunction> function = [library newFunctionWithName:@"rgba_to_ycbcr"];
			if (function == nil)
				throw std::runtime_error("Failed to create Metal function rgba_to_ycbcr for Apple VT GPU bridge");

			pipeline = [device newComputePipelineStateWithFunction:function error:&error];
			[function release];
			if (pipeline == nil)
				throw std::runtime_error("Failed to create Metal compute pipeline for Apple VT GPU bridge: " +
				                         ns_error_string(error, "unknown"));

			const CVReturn cache_status = CVMetalTextureCacheCreate(kCFAllocatorDefault, nullptr, device, nullptr, &texture_cache);
			if (cache_status != kCVReturnSuccess || texture_cache == nullptr)
				throw std::runtime_error("Failed to create CVMetalTextureCache for Apple VT GPU bridge: " +
				                         std::to_string(int(cache_status)));

			NSDictionary *texture_attributes = @{
				(__bridge NSString *)kCVMetalTextureUsage: @(MTLTextureUsageShaderWrite)
			};
			for (size_t slot = 0; slot < slot_textures.size(); ++slot)
			{
				auto pixels = pixel_buffers[slot];
				auto make_plane = [&](size_t plane, MTLPixelFormat format) {
					CVMetalTextureRef texture = nullptr;
					const auto status = CVMetalTextureCacheCreateTextureFromImage(
					        kCFAllocatorDefault, texture_cache, pixels, (__bridge CFDictionaryRef)texture_attributes,
					        format, CVPixelBufferGetWidthOfPlane(pixels, plane), CVPixelBufferGetHeightOfPlane(pixels, plane),
					        plane, &texture);
					cv_metal_texture_handle handle(texture);
					if (status != kCVReturnSuccess || handle.get() == nil)
						throw std::runtime_error("Failed to create VideoToolbox Metal plane " +
						                         std::to_string(plane) + ": " + std::to_string(int(status)));
					return handle;
				};
				const bool ten_bit = CVPixelBufferGetPixelFormatType(pixels) == kCVPixelFormatType_420YpCbCr10BiPlanarFullRange;
				slot_textures[slot] = {
				        .luma = make_plane(0, ten_bit ? MTLPixelFormatR16Unorm : MTLPixelFormatR8Unorm),
				        .chroma = make_plane(1, ten_bit ? MTLPixelFormatRG16Unorm : MTLPixelFormatRG8Unorm),
				        .ten_bit = ten_bit,
				};
			}
		}
	}

	~impl()
	{
		source_textures.clear();
		if (texture_cache != nullptr)
		{
			CFRelease(texture_cache);
			texture_cache = nullptr;
		}
		if (pipeline != nil)
		{
			[pipeline release];
			pipeline = nil;
		}
		if (library != nil)
		{
			[library release];
			library = nil;
		}
		if (queue != nil)
		{
			[queue release];
			queue = nil;
		}
		if (device != nil)
		{
			[device release];
			device = nil;
		}
	}

	source_texture &
	get_source_texture(VkImage image, uint32_t source_layer)
	{
		const auto key = std::pair{wivrn::vk_handle(vk::Image(image)), source_layer};
		if (auto it = source_textures.find(key); it != source_textures.end())
			return it->second;

		const VkExportMetalObjectCreateInfoEXT export_texture{
		        .sType = VK_STRUCTURE_TYPE_EXPORT_METAL_OBJECT_CREATE_INFO_EXT,
		        .exportObjectType = VK_EXPORT_METAL_OBJECT_TYPE_METAL_TEXTURE_BIT_EXT,
		};
		source_texture entry;
		entry.image_view = vk::raii::ImageView(
		        vk.device,
		        vk::ImageViewCreateInfo{
		                .pNext = &export_texture,
		                .image = image,
		                .viewType = vk::ImageViewType::e2D,
		                .format = source_format,
		                .subresourceRange = {
		                        .aspectMask = vk::ImageAspectFlagBits::eColor,
		                        .baseMipLevel = 0,
		                        .levelCount = 1,
		                        .baseArrayLayer = source_layer,
		                        .layerCount = 1,
		                },
		        });

		VkExportMetalTextureInfoEXT texture_info = {
		        .sType = VK_STRUCTURE_TYPE_EXPORT_METAL_TEXTURE_INFO_EXT,
		        .imageView = *entry.image_view,
		        .plane = VK_IMAGE_ASPECT_PLANE_0_BIT,
		        .mtlTexture = nil,
		};
		VkExportMetalObjectsInfoEXT export_info = {
		        .sType = VK_STRUCTURE_TYPE_EXPORT_METAL_OBJECTS_INFO_EXT,
		        .pNext = &texture_info,
		};
		vk.device.getDispatcher()->vkExportMetalObjectsEXT(*vk.device, &export_info);
		if (texture_info.mtlTexture == nil)
			throw std::runtime_error("vkExportMetalObjectsEXT did not return a source Metal texture");

		entry.texture = mtl_texture_handle(texture_info.mtlTexture);
		return source_textures.emplace(key, std::move(entry)).first->second;
	}

	void
	copy_image_to_slot(VkImage image, uint8_t slot, uint32_t source_layer)
	{
		if (image == VK_NULL_HANDLE)
			throw std::runtime_error("Apple VT GPU bridge is missing a source image");

		source_texture & source = get_source_texture(image, source_layer);
		id<MTLTexture> src = source.texture.get();
		const auto & dst = slot_textures[slot];
		if (src == nil)
			throw std::runtime_error("Apple VT GPU bridge is missing a Metal texture");

		@autoreleasepool
		{
			id<MTLCommandBuffer> command_buffer = [queue commandBuffer];
			if (command_buffer == nil)
				throw std::runtime_error("Failed to create Metal command buffer for Apple VT GPU bridge");

			id<MTLComputeCommandEncoder> encoder = [command_buffer computeCommandEncoder];
			if (encoder == nil)
				throw std::runtime_error("Failed to create Metal compute encoder for Apple VT GPU bridge");

			[encoder setComputePipelineState:pipeline];
			[encoder setTexture:src atIndex:0];
			[encoder setTexture:dst.luma.get() atIndex:1];
			[encoder setTexture:dst.chroma.get() atIndex:2];
			const uint32_t flags[] = {source_layer == 2, dst.ten_bit};
			[encoder setBytes:flags length:sizeof(flags) atIndex:0];

			const MTLSize threads = MTLSizeMake(16, 16, 1);
			const MTLSize groups = MTLSizeMake(
			        (extent.width / 2 + threads.width - 1) / threads.width,
			        (extent.height / 2 + threads.height - 1) / threads.height,
			        1);
			[encoder dispatchThreadgroups:groups threadsPerThreadgroup:threads];
			[encoder endEncoding];

			[command_buffer commit];
			[command_buffer waitUntilCompleted];

			if (command_buffer.status != MTLCommandBufferStatusCompleted)
				throw std::runtime_error("Apple VT GPU bridge Metal command buffer failed: " +
				                         ns_error_string(command_buffer.error, "unknown"));
		}
	}
};

bool
apple_vulkan_metal_bridge::supported(const wivrn::vk_bundle & vk)
{
	return vk.has_device_ext(VK_EXT_METAL_OBJECTS_EXTENSION_NAME) && vk.device.getDispatcher()->vkExportMetalObjectsEXT != nullptr;
}

apple_vulkan_metal_bridge::apple_vulkan_metal_bridge(
        wivrn::vk_bundle & vk, vk::Extent2D extent, std::span<CVPixelBufferRef const> pixel_buffers) :
        impl_(std::make_unique<impl>(vk, extent))
{
	impl_->initialize(pixel_buffers);
}

apple_vulkan_metal_bridge::~apple_vulkan_metal_bridge() = default;

void
apple_vulkan_metal_bridge::copy_image_to_slot(VkImage image, uint8_t slot, uint32_t source_layer)
{
	impl_->copy_image_to_slot(image, slot, source_layer);
}

} // namespace wivrn
