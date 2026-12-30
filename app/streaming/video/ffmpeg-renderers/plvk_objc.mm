#include "plvk.h"

#define PL_LIBAV_IMPLEMENTATION 0
#include <libplacebo/utils/libav.h>

#import <Metal/Metal.h>
#import <MetalKit/MetalKit.h>

#include <CoreVideo/CVPixelBuffer.h>
#include <CoreVideo/CVMetalTexture.h>

#include <vulkan/vulkan.h>
#include <vulkan/vulkan_metal.h>

static id<MTLDevice> getVulkanMetalDevice(pl_vulkan vulkan)
{
    VkExportMetalDeviceInfoEXT metalDeviceInfo = {};
    metalDeviceInfo.sType = VK_STRUCTURE_TYPE_EXPORT_METAL_DEVICE_INFO_EXT;

    VkExportMetalObjectsInfoEXT exportInfo = {};
    exportInfo.sType = VK_STRUCTURE_TYPE_EXPORT_METAL_OBJECTS_INFO_EXT;
    exportInfo.pNext = &metalDeviceInfo;

    auto vkExportMetalObjectsEXT = (PFN_vkExportMetalObjectsEXT)(vulkan->get_proc_addr(vulkan->instance, "vkExportMetalObjectsEXT"));
    if (vkExportMetalObjectsEXT) {
        vkExportMetalObjectsEXT(vulkan->device, &exportInfo);
        return metalDeviceInfo.mtlDevice;
    }

    return nullptr;
}

MetalVulkanTextureFactory::MetalVulkanTextureFactory(pl_vulkan vulkan) :
    m_Vulkan(vulkan)
{ @autoreleasepool {
    id<MTLDevice> device = getVulkanMetalDevice(vulkan);
    if (!device) {
        return;
    }

    // Create the Metal texture cache for our CVPixelBuffers
    NSDictionary *textureAttributes = @{
        // NB: kCVMetalTextureUsage is documented as if it's a key used in the
        // cacheAttributes dictionary, but it is actually for textureAttributes
        // (as confirmed by Metal Validation failures for incorrect usages).
        (__bridge NSString *)kCVMetalTextureUsage: @(MTLTextureUsageShaderRead)
    };

    int err = CVMetalTextureCacheCreate(kCFAllocatorDefault,
                                        nullptr,
                                        device,
                                        (__bridge CFDictionaryRef)textureAttributes,
                                        (CVMetalTextureCacheRef*)&m_TextureCache);

    if (err != kCVReturnSuccess) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "CVMetalTextureCacheCreate() failed: %d",
                     err);
    }
}}

MetalVulkanTextureFactory::~MetalVulkanTextureFactory()
{ @autoreleasepool {
    if (!m_PendingTextures.empty()) {
        // Wait for in-flight GPU work to finish before releasing CVMetalTextureRefs
        pl_gpu_finish(m_Vulkan->gpu);
        for (pl_tex& tex : m_PendingTextures) {
            auto cvTexture = (CVMetalTextureRef)tex->params.user_data;
            pl_tex_destroy(m_Vulkan->gpu, &tex);
            CFRelease(cvTexture);
        }
        m_PendingTextures.clear();
    }

    if (m_TextureCache) {
        CFRelease((CVMetalTextureCacheRef)m_TextureCache);
    }
}}

void MetalVulkanTextureFactory::releaseCompletedTextures()
{
    for (auto it = m_PendingTextures.begin(); it != m_PendingTextures.end(); ) {
        if (!pl_tex_poll(m_Vulkan->gpu, *it, 0)) {
            auto cvTexture = (CVMetalTextureRef)(*it)->params.user_data;
            pl_tex_destroy(m_Vulkan->gpu, &(*it));
            CFRelease(cvTexture);
            it = m_PendingTextures.erase(it);
        }
        else {
            ++it;
        }
    }
}

bool MetalVulkanTextureFactory::mapVideoToolboxToPlacebo(const AVFrame *frame, pl_frame* mappedFrame)
{ @autoreleasepool {
    SDL_assert(frame->format == AV_PIX_FMT_VIDEOTOOLBOX);

    if (!m_TextureCache) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "Unable to map VT frames without Metal texture cache");
        return false;
    }

    releaseCompletedTextures();

    CVPixelBufferRef pixBuf = (CVPixelBufferRef)(frame->data[3]);
    SDL_assert(pixBuf);

    size_t planes = CVPixelBufferGetPlaneCount(pixBuf);
    if (planes != 2) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "Unsupported VideoToolbox plane count %zu for pixel format: %x",
                     planes,
                     CVPixelBufferGetPixelFormatType(pixBuf));
        return false;
    }

    // Map the AVFrame metadata into the pl_frame
    pl_frame_from_avframe(mappedFrame, frame);

    // Create Metal textures for the planes of the CVPixelBuffer
    mappedFrame->num_planes = 0;
    for (size_t i = 0; i < planes; i++) {
        MTLPixelFormat fmt;

        pl_tex_params texParams = {};
        texParams.w = CVPixelBufferGetWidthOfPlane(pixBuf, i);
        texParams.h = CVPixelBufferGetHeightOfPlane(pixBuf, i);
        texParams.sampleable = true;

        switch (CVPixelBufferGetPixelFormatType(pixBuf)) {
        case kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange:
        case kCVPixelFormatType_444YpCbCr8BiPlanarVideoRange:
        case kCVPixelFormatType_420YpCbCr8BiPlanarFullRange:
        case kCVPixelFormatType_444YpCbCr8BiPlanarFullRange:
            fmt = (i == 0) ? MTLPixelFormatR8Unorm : MTLPixelFormatRG8Unorm;
            texParams.format = pl_find_named_fmt(m_Vulkan->gpu, (i == 0) ? "r8" : "rg8");
            mappedFrame->repr.bits.sample_depth = 8;
            mappedFrame->repr.bits.color_depth = 8;
            mappedFrame->repr.bits.bit_shift = 0;
            break;

        case kCVPixelFormatType_420YpCbCr10BiPlanarFullRange:
        case kCVPixelFormatType_444YpCbCr10BiPlanarFullRange:
        case kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange:
        case kCVPixelFormatType_444YpCbCr10BiPlanarVideoRange:
            fmt = (i == 0) ? MTLPixelFormatR16Unorm : MTLPixelFormatRG16Unorm;
            texParams.format = pl_find_named_fmt(m_Vulkan->gpu, (i == 0) ? "r16" : "rg16");
            mappedFrame->repr.bits.sample_depth = 16;
            mappedFrame->repr.bits.color_depth = 10;
            mappedFrame->repr.bits.bit_shift = 6;
            break;

        default:
            unmapVideoToolboxFromPlacebo(mappedFrame);
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "Unknown pixel format: %x",
                         CVPixelBufferGetPixelFormatType(pixBuf));
            return false;
        }

        CVMetalTextureRef cvTexture;
        CVReturn err = CVMetalTextureCacheCreateTextureFromImage(kCFAllocatorDefault, (CVMetalTextureCacheRef)m_TextureCache,
                                                                 pixBuf, nullptr, fmt, texParams.w, texParams.h, i,
                                                                 &cvTexture);
        if (err != kCVReturnSuccess) {
            unmapVideoToolboxFromPlacebo(mappedFrame);
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "CVMetalTextureCacheCreateTextureFromImage() failed: %d",
                         err);
            return false;
        }

        if (i == 0) {
            mappedFrame->planes[i].components = 1;
            mappedFrame->planes[i].component_mapping[0] = PL_CHANNEL_Y;
        }
        else {
            mappedFrame->planes[i].components = 2;
            mappedFrame->planes[i].component_mapping[0] = PL_CHANNEL_CB;
            mappedFrame->planes[i].component_mapping[1] = PL_CHANNEL_CR;
        }

        texParams.import_handle = PL_HANDLE_MTL_TEX;
        texParams.shared_mem.handle.handle = (__bridge void *)CVMetalTextureGetTexture(cvTexture);
        texParams.user_data = cvTexture;
        mappedFrame->planes[i].texture = pl_tex_create(m_Vulkan->gpu, &texParams);
        if (!mappedFrame->planes[i].texture) {
            CFRelease(cvTexture);
            unmapVideoToolboxFromPlacebo(mappedFrame);
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "pl_tex_create() failed");
            return false;
        }

        mappedFrame->num_planes++;
    }

    return true;
}}

void MetalVulkanTextureFactory::unmapVideoToolboxFromPlacebo(pl_frame* mappedFrame)
{ @autoreleasepool {
    for (int i = 0; i < mappedFrame->num_planes; i++) {
        if (mappedFrame->planes[i].texture) {
            m_PendingTextures.push_back(mappedFrame->planes[i].texture);
            mappedFrame->planes[i].texture = nullptr;
        }
    }
    mappedFrame->num_planes = 0;

    // Defer releasing CVMetalTextureRefs until the GPU is no longer referencing them
    releaseCompletedTextures();
}}
