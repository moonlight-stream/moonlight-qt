// Nasty hack to avoid conflict between AVFoundation and
// libavutil both defining AVMediaType
#define AVMediaType AVMediaType_FFmpeg
#include "vt.h"
#include "pacer/pacer.h"
#undef AVMediaType

#include <SDL_syswm.h>
#include <Limelight.h>
#include "streaming/session.h"
#include "streaming/streamutils.h"
#include "path.h"

#import <Cocoa/Cocoa.h>
#import <VideoToolbox/VideoToolbox.h>
#import <AVFoundation/AVFoundation.h>
#import <dispatch/dispatch.h>
#import <MetalFx/MetalFx.h>
#import <MetalKit/MetalKit.h>
#import <MetalPerformanceShaders/MetalPerformanceShaders.h>

#include "streaming/video/videoenhancement.h"
#include "shaders/enhancer/MWSR/mwsr.h"

#include <QFile>

extern "C" {
    #include <libavutil/pixdesc.h>
}

#include <QtGlobal>

#include <math.h>

struct CscParams
{
    simd_half3x3 matrix;
    simd_half3 offsets;
};

struct ParamBuffer
{
    CscParams cscParams;
    simd_half2 chromaOffset;
    simd_half1 bitnessScaleFactor;
};

struct Vertex
{
    simd_float4 position;
    simd_float2 texCoord;
};

#define MAX_VIDEO_PLANES 3

class VTMetalRenderer;

@interface DisplayLinkDelegate : NSObject <CAMetalDisplayLinkDelegate>

- (id)initWithRenderer:(VTMetalRenderer *)renderer;

@end

class VTMetalRenderer : public VTBaseRenderer
{
public:
    VTMetalRenderer(bool hwAccel)
        : VTBaseRenderer(RendererType::VTMetal),
          m_HwAccel(hwAccel),
          m_Window(nullptr),
          m_HwContext(nullptr),
          m_MetalLayer(nullptr),
          m_MetalDisplayLink(nullptr),
          m_LatestUnrenderedFrame(nullptr),
          m_FrameLock(SDL_CreateMutex()),
          m_FrameReady(SDL_CreateCond()),
          m_TextureCache(nullptr),
          m_CscParamsBuffer(nullptr),
          m_VideoVertexBuffer(nullptr),
          m_OverlayTextures{},
          m_OverlayLock(0),
          m_VideoPipelineState(nullptr),
          m_OverlayPipelineState(nullptr),
          m_ShaderLibrary(nullptr),
          m_CommandQueue(nullptr),
          m_SwMappingTextures{},
          m_MetalView(nullptr),
          m_LastFrameWidth(-1),
          m_LastFrameHeight(-1),
          m_LastDrawableWidth(-1),
          m_LastDrawableHeight(-1),
          m_LumaUpscaledTexture(nullptr),
          m_LumaUpscaler(nullptr),
          m_ChromaUpscaledTexture(nullptr),
          m_ChromaUpscaler(nullptr)
    {
        m_VideoEnhancement = &VideoEnhancement::getInstance();
    }

    virtual ~VTMetalRenderer() override
    { @autoreleasepool {
        // Stop the display link and free associated state
        stopDisplayLink();
        av_frame_free(&m_LatestUnrenderedFrame);
        SDL_DestroyCond(m_FrameReady);
        SDL_DestroyMutex(m_FrameLock);

        if (m_HwContext != nullptr) {
            av_buffer_unref(&m_HwContext);
        }

        if (m_CscParamsBuffer != nullptr) {
            [m_CscParamsBuffer release];
        }

        if (m_VideoVertexBuffer != nullptr) {
            [m_VideoVertexBuffer release];
        }

        if (m_VideoPipelineState != nullptr) {
            [m_VideoPipelineState release];
        }

        for (int i = 0; i < Overlay::OverlayMax; i++) {
            if (m_OverlayTextures[i] != nullptr) {
                [m_OverlayTextures[i] release];
            }
        }

        for (int i = 0; i < MAX_VIDEO_PLANES; i++) {
            if (m_SwMappingTextures[i] != nullptr) {
                [m_SwMappingTextures[i] release];
            }
        }

        if (m_OverlayPipelineState != nullptr) {
            [m_OverlayPipelineState release];
        }

        if (m_ShaderLibrary != nullptr) {
            [m_ShaderLibrary release];
        }

        if (m_CommandQueue != nullptr) {
            [m_CommandQueue release];
        }

        if (m_LumaUpscaledTexture != nullptr) {
            [m_LumaUpscaledTexture release];
        }

        if (m_LumaUpscaler != nullptr) {
            [m_LumaUpscaler release];
        }

        if (m_ChromaUpscaledTexture != nullptr) {
            [m_ChromaUpscaledTexture release];
        }

        if (m_ChromaUpscaler != nullptr) {
            [m_ChromaUpscaler release];
        }

        if (m_MwsrRgbTexture != nullptr) {
            [m_MwsrRgbTexture release];
        }

        if (m_MwsrPipelineState != nullptr) {
            [m_MwsrPipelineState release];
        }

        if (m_MwsrLibrary != nullptr) {
            [m_MwsrLibrary release];
        }

        if (m_MwsrSharpenTexture != nullptr) {
            [m_MwsrSharpenTexture release];
        }

        if (m_MwsrSharpenPipelineState != nullptr) {
            [m_MwsrSharpenPipelineState release];
        }

        if (m_MwsrSharpenLibrary != nullptr) {
            [m_MwsrSharpenLibrary release];
        }

        // Note: CFRelease makes the application crash sometime as the m_TextureCache seems to be cleared before it is called
        // if (m_TextureCache != nullptr) {
        //     CFRelease(m_TextureCache);
        // }

        if (m_MetalView != nullptr) {
            SDL_Metal_DestroyView(m_MetalView);
        }
    }}

    bool updateVideoRegionSizeForFrame(AVFrame* frame)
    {
        int drawableWidth, drawableHeight;
        SDL_Metal_GetDrawableSize(m_Window, &drawableWidth, &drawableHeight);

        // Check if anything has changed since the last vertex buffer upload
        if (m_VideoVertexBuffer &&
                frame->width == m_LastFrameWidth && frame->height == m_LastFrameHeight &&
                drawableWidth == m_LastDrawableWidth && drawableHeight == m_LastDrawableHeight) {
            // Nothing to do
            return true;
        }

        m_VideoEnhancement->setRatio(static_cast<float>(drawableHeight) / static_cast<float>(frame->height));

        // Determine the correct scaled size for the video region
        SDL_Rect src, dst;
        src.x = src.y = 0;
        src.w = frame->width;
        src.h = frame->height;
        dst.x = dst.y = 0;
        dst.w = drawableWidth;
        dst.h = drawableHeight;
        StreamUtils::scaleSourceToDestinationSurface(&src, &dst);

        // MWSR draws into this region, its size in pixels
        m_VideoRegionWidth = dst.w;
        m_VideoRegionHeight = dst.h;

        // Convert screen space to normalized device coordinates
        SDL_FRect renderRect;
        StreamUtils::screenSpaceToNormalizedDeviceCoords(&dst, &renderRect, drawableWidth, drawableHeight);

        Vertex verts[] =
        {
            { { renderRect.x, renderRect.y, 0.0f, 1.0f }, { 0.0f, 1.0f } },
            { { renderRect.x, renderRect.y+renderRect.h, 0.0f, 1.0f }, { 0.0f, 0} },
            { { renderRect.x+renderRect.w, renderRect.y, 0.0f, 1.0f }, { 1.0f, 1.0f} },
            { { renderRect.x+renderRect.w, renderRect.y+renderRect.h, 0.0f, 1.0f }, { 1.0f, 0} },
        };

        [m_VideoVertexBuffer release];
        auto bufferOptions = MTLCPUCacheModeWriteCombined | MTLResourceStorageModeManaged;
        m_VideoVertexBuffer = [m_MetalLayer.device newBufferWithBytes:verts length:sizeof(verts) options:bufferOptions];
        if (!m_VideoVertexBuffer) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "Failed to create video vertex buffer");
            return false;
        }

        m_LastFrameWidth = frame->width;
        m_LastFrameHeight = frame->height;
        m_LastDrawableWidth = drawableWidth;
        m_LastDrawableHeight = drawableHeight;

        return true;
    }

    int getFramePlaneCount(AVFrame* frame)
    {
        if (frame->format == AV_PIX_FMT_VIDEOTOOLBOX) {
            return CVPixelBufferGetPlaneCount((CVPixelBufferRef)frame->data[3]);
        }
        else {
            return av_pix_fmt_count_planes((AVPixelFormat)frame->format);
        }
    }

    int getBitnessScaleFactor(AVFrame* frame)
    {
        if (frame->format == AV_PIX_FMT_VIDEOTOOLBOX) {
            // VideoToolbox frames never require scaling
            return 1;
        }
        else {
            const AVPixFmtDescriptor* formatDesc = av_pix_fmt_desc_get((AVPixelFormat)frame->format);
            if (!formatDesc) {
                // This shouldn't be possible but handle it anyway
                SDL_assert(formatDesc);
                return 1;
            }

            // This assumes plane 0 is exclusively the Y component
            SDL_assert(formatDesc->comp[0].step == 1 || formatDesc->comp[0].step == 2);
            return pow(2, (formatDesc->comp[0].step * 8) - formatDesc->comp[0].depth);
        }
    }

    bool updateColorSpaceForFrame(AVFrame* frame)
    {
        if (!hasFrameFormatChanged(frame) && !m_HdrMetadataChanged) {
            return true;
        }

        int colorspace = getFrameColorspace(frame);
        CGColorSpaceRef newColorSpace;
        ParamBuffer paramBuffer;

        // Stop the display link before changing the Metal layer
        stopDisplayLink();

        switch (colorspace) {
        case COLORSPACE_REC_709:
            m_MetalLayer.colorspace = newColorSpace = CGColorSpaceCreateWithName(kCGColorSpaceITUR_709);
            m_MetalLayer.pixelFormat = MTLPixelFormatBGRA8Unorm;
            break;
        case COLORSPACE_REC_2020:
            m_MetalLayer.pixelFormat = MTLPixelFormatBGR10A2Unorm;
            if (frame->color_trc == AVCOL_TRC_SMPTE2084) {
                // https://developer.apple.com/documentation/metal/hdr_content/using_color_spaces_to_display_hdr_content
                m_MetalLayer.colorspace = newColorSpace = CGColorSpaceCreateWithName(kCGColorSpaceITUR_2100_PQ);
            }
            else {
                m_MetalLayer.colorspace = newColorSpace = CGColorSpaceCreateWithName(kCGColorSpaceITUR_2020);
            }
            break;
        default:
        case COLORSPACE_REC_601:
            m_MetalLayer.colorspace = newColorSpace = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
            m_MetalLayer.pixelFormat = MTLPixelFormatBGRA8Unorm;
            break;
        }

        std::array<float, 9> cscMatrix;
        std::array<float, 3> yuvOffsets;
        std::array<float, 2> chromaOffset;
        getFramePremultipliedCscConstants(frame, cscMatrix, yuvOffsets);
        getFrameChromaCositingOffsets(frame, chromaOffset);

        paramBuffer.cscParams.matrix = simd_matrix(simd_make_half3(cscMatrix[0], cscMatrix[3], cscMatrix[6]),
                                                   simd_make_half3(cscMatrix[1], cscMatrix[4], cscMatrix[7]),
                                                   simd_make_half3(cscMatrix[2], cscMatrix[5], cscMatrix[8]));
        paramBuffer.cscParams.offsets = simd_make_half3(yuvOffsets[0],
                                                        yuvOffsets[1],
                                                        yuvOffsets[2]);
        paramBuffer.chromaOffset = simd_make_half2(chromaOffset[0],
                                                   chromaOffset[1]);

        // Set the EDR metadata for HDR10 to enable OS tonemapping
        if (frame->color_trc == AVCOL_TRC_SMPTE2084 && m_MasteringDisplayColorVolume != nullptr) {
            m_MetalLayer.EDRMetadata = [CAEDRMetadata HDR10MetadataWithDisplayInfo:(__bridge NSData*)m_MasteringDisplayColorVolume
                                                                       contentInfo:(__bridge NSData*)m_ContentLightLevelInfo
                                                                opticalOutputScale:203.0];
        }
        else {
            m_MetalLayer.EDRMetadata = nullptr;
        }

        paramBuffer.bitnessScaleFactor = getBitnessScaleFactor(frame);

        // The CAMetalLayer retains the CGColorSpace
        CGColorSpaceRelease(newColorSpace);

        // Create the new colorspace parameter buffer for our fragment shader
        [m_CscParamsBuffer release];
        auto bufferOptions = MTLCPUCacheModeWriteCombined | MTLResourceStorageModeManaged;
        m_CscParamsBuffer = [m_MetalLayer.device newBufferWithBytes:(void*)&paramBuffer length:sizeof(paramBuffer) options:bufferOptions];
        if (!m_CscParamsBuffer) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "Failed to create CSC parameters buffer");
            return false;
        }

        int planes = getFramePlaneCount(frame);
        SDL_assert(planes == 2 || planes == 3);

        MTLRenderPipelineDescriptor *pipelineDesc = [[MTLRenderPipelineDescriptor new] autorelease];
        pipelineDesc.vertexFunction = [[m_ShaderLibrary newFunctionWithName:@"vs_draw"] autorelease];
        pipelineDesc.fragmentFunction = [[m_ShaderLibrary newFunctionWithName:planes == 2 ? @"ps_draw_biplanar" : @"ps_draw_triplanar"] autorelease];
        pipelineDesc.colorAttachments[0].pixelFormat = m_MetalLayer.pixelFormat;
        [m_VideoPipelineState release];
        m_VideoPipelineState = [m_MetalLayer.device newRenderPipelineStateWithDescriptor:pipelineDesc error:nullptr];
        if (!m_VideoPipelineState) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "Failed to create video pipeline state");
            return false;
        }

        // MWSR draws the RGB frame into the same layer
        if (m_MwsrLibrary) {
            pipelineDesc = [[MTLRenderPipelineDescriptor new] autorelease];
            pipelineDesc.vertexFunction = [[m_ShaderLibrary newFunctionWithName:@"vs_draw"] autorelease];
            pipelineDesc.fragmentFunction = [[m_MwsrLibrary newFunctionWithName:@"mwsr_up"] autorelease];
            pipelineDesc.colorAttachments[0].pixelFormat = m_MetalLayer.pixelFormat;
            [m_MwsrPipelineState release];
            m_MwsrPipelineState = [m_MetalLayer.device newRenderPipelineStateWithDescriptor:pipelineDesc error:nullptr];
            if (!m_MwsrPipelineState) {
                SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                             "Failed to create MWSR pipeline state");
                return false;
            }
        }

        // The Quality mode's sharpening pass, from the upscaled picture into the same layer
        if (m_MwsrSharpenLibrary) {
            pipelineDesc = [[MTLRenderPipelineDescriptor new] autorelease];
            pipelineDesc.vertexFunction = [[m_ShaderLibrary newFunctionWithName:@"vs_draw"] autorelease];
            pipelineDesc.fragmentFunction = [[m_MwsrSharpenLibrary newFunctionWithName:@"mwsr_sharpen"] autorelease];
            pipelineDesc.colorAttachments[0].pixelFormat = m_MetalLayer.pixelFormat;
            [m_MwsrSharpenPipelineState release];
            m_MwsrSharpenPipelineState = [m_MetalLayer.device newRenderPipelineStateWithDescriptor:pipelineDesc error:nullptr];
            if (!m_MwsrSharpenPipelineState) {
                SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                             "Failed to create MWSR sharpening pipeline state");
                return false;
            }
        }

        pipelineDesc = [[MTLRenderPipelineDescriptor new] autorelease];
        pipelineDesc.vertexFunction = [[m_ShaderLibrary newFunctionWithName:@"vs_draw"] autorelease];
        pipelineDesc.fragmentFunction = [[m_ShaderLibrary newFunctionWithName:@"ps_draw_rgb"] autorelease];
        pipelineDesc.colorAttachments[0].pixelFormat = m_MetalLayer.pixelFormat;
        pipelineDesc.colorAttachments[0].blendingEnabled = YES;
        pipelineDesc.colorAttachments[0].rgbBlendOperation = MTLBlendOperationAdd;
        pipelineDesc.colorAttachments[0].alphaBlendOperation = MTLBlendOperationAdd;
        pipelineDesc.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
        pipelineDesc.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorSourceAlpha;
        pipelineDesc.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
        pipelineDesc.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
        [m_OverlayPipelineState release];
        m_OverlayPipelineState = [m_MetalLayer.device newRenderPipelineStateWithDescriptor:pipelineDesc error:nullptr];
        if (!m_OverlayPipelineState) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "Failed to create overlay pipeline state");
            return false;
        }

        m_HdrMetadataChanged = false;
        return true;
    }

    id<MTLTexture> mapPlaneForSoftwareFrame(AVFrame* frame, int planeIndex)
    {
        const AVPixFmtDescriptor* formatDesc = av_pix_fmt_desc_get((AVPixelFormat)frame->format);
        if (!formatDesc) {
            // This shouldn't be possible but handle it anyway
            SDL_assert(formatDesc);
            return nil;
        }

        SDL_assert(planeIndex < MAX_VIDEO_PLANES);

        NSUInteger planeWidth = planeIndex ? AV_CEIL_RSHIFT(frame->width, formatDesc->log2_chroma_w) : frame->width;
        NSUInteger planeHeight = planeIndex ? AV_CEIL_RSHIFT(frame->height, formatDesc->log2_chroma_h) : frame->height;

        // Recreate the texture if the plane size changes
        if (m_SwMappingTextures[planeIndex] && (m_SwMappingTextures[planeIndex].width != planeWidth ||
                                                m_SwMappingTextures[planeIndex].height != planeHeight)) {
            [m_SwMappingTextures[planeIndex] release];
            m_SwMappingTextures[planeIndex] = nil;
        }

        if (!m_SwMappingTextures[planeIndex]) {
            MTLPixelFormat metalFormat;

            switch (formatDesc->comp[planeIndex].step) {
            case 1:
                metalFormat = MTLPixelFormatR8Unorm;
                break;
            case 2:
                metalFormat = MTLPixelFormatR16Unorm;
                break;
            default:
                SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                             "Unhandled plane step: %d (plane: %d)",
                             formatDesc->comp[planeIndex].step,
                             planeIndex);
                SDL_assert(false);
                return nil;
            }

            auto texDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:metalFormat
                                                                              width:planeWidth
                                                                             height:planeHeight
                                                                          mipmapped:NO];
            texDesc.cpuCacheMode = MTLCPUCacheModeWriteCombined;
            texDesc.storageMode = MTLStorageModeManaged;
            texDesc.usage = MTLTextureUsageShaderRead;

            m_SwMappingTextures[planeIndex] = [m_MetalLayer.device newTextureWithDescriptor:texDesc];
            if (!m_SwMappingTextures[planeIndex]) {
                SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                             "Failed to allocate software frame texture");
                return nil;
            }
        }

        [m_SwMappingTextures[planeIndex] replaceRegion:MTLRegionMake2D(0, 0, planeWidth, planeHeight)
                                           mipmapLevel:0
                                             withBytes:frame->data[planeIndex]
                                           bytesPerRow:frame->linesize[planeIndex]];

        return m_SwMappingTextures[planeIndex];
    }

    bool createTexturesFromFrame(AVFrame* frame, std::array<CVMetalTextureRef, MAX_VIDEO_PLANES>& cvMetalTextures)
    {
        SDL_assert(frame->format == AV_PIX_FMT_VIDEOTOOLBOX);

        CVPixelBufferRef pixBuf = reinterpret_cast<CVPixelBufferRef>(frame->data[3]);
        size_t planes = getFramePlaneCount(frame);

        // Create Metal textures for the planes of the CVPixelBuffer
        for (size_t i = 0; i < planes; i++) {
            MTLPixelFormat fmt;

            switch (CVPixelBufferGetPixelFormatType(pixBuf)) {
            case kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange:
            case kCVPixelFormatType_444YpCbCr8BiPlanarVideoRange:
            case kCVPixelFormatType_420YpCbCr8BiPlanarFullRange:
            case kCVPixelFormatType_444YpCbCr8BiPlanarFullRange:
                fmt = (i == 0) ? MTLPixelFormatR8Unorm : MTLPixelFormatRG8Unorm;
                break;

            case kCVPixelFormatType_420YpCbCr10BiPlanarFullRange:
            case kCVPixelFormatType_444YpCbCr10BiPlanarFullRange:
            case kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange:
            case kCVPixelFormatType_444YpCbCr10BiPlanarVideoRange:
                fmt = (i == 0) ? MTLPixelFormatR16Unorm : MTLPixelFormatRG16Unorm;
                break;

            default:
                SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                             "Unknown pixel format: %x",
                             CVPixelBufferGetPixelFormatType(pixBuf));
                return false;
            }

            CVReturn err = CVMetalTextureCacheCreateTextureFromImage(kCFAllocatorDefault, m_TextureCache, pixBuf, nullptr, fmt,
                                                                     CVPixelBufferGetWidthOfPlane(pixBuf, i),
                                                                     CVPixelBufferGetHeightOfPlane(pixBuf, i),
                                                                     i,
                                                                     &cvMetalTextures[i]);
            if (err != kCVReturnSuccess) {
                for (size_t j = 0; j < i; j++) {
                    CFRelease(cvMetalTextures[j]);
                }
                SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                             "CVMetalTextureCacheCreateTextureFromImage() failed: %d",
                             err);
                return false;
            }
        }

        return true;
    }

    bool testRenderFrame(AVFrame *frame) override
    { @autoreleasepool {
        if (frame->format == AV_PIX_FMT_VIDEOTOOLBOX) {
            std::array<CVMetalTextureRef, MAX_VIDEO_PLANES> cvMetalTextures;
            size_t planes = getFramePlaneCount(frame);
            SDL_assert(planes <= MAX_VIDEO_PLANES);

            // Test that we can actually create Metal textures from the CVPixelBufferRef
            if (!createTexturesFromFrame(frame, cvMetalTextures)) {
                return false;
            }

            for (size_t i = 0; i < planes; i++) {
                CFRelease(cvMetalTextures[i]);
            }
        }
        else {
            // Mapping software frames should always work
        }

        return true;
    }}

    // Caller frees frame after we return
    virtual void renderFrameIntoDrawable(AVFrame* frame, id<CAMetalDrawable> drawable)
    { @autoreleasepool {
        std::array<CVMetalTextureRef, MAX_VIDEO_PLANES> cvMetalTextures;
        size_t planes = getFramePlaneCount(frame);
        SDL_assert(planes <= MAX_VIDEO_PLANES);

        CVPixelBufferRef pixBuf = reinterpret_cast<CVPixelBufferRef>(frame->data[3]);

        CVMetalTextureRef cvLumaTexture = nullptr;
        CVMetalTextureRef cvChromaTexture = nullptr;
        
        if (frame->format == AV_PIX_FMT_VIDEOTOOLBOX) {

            // Create Metal textures for the planes of the CVPixelBuffer

            switch (CVPixelBufferGetPixelFormatType(pixBuf)) {
              case kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange:
              case kCVPixelFormatType_444YpCbCr8BiPlanarVideoRange:
              case kCVPixelFormatType_420YpCbCr8BiPlanarFullRange:
              case kCVPixelFormatType_444YpCbCr8BiPlanarFullRange:
                  m_LumaPixelFormart = MTLPixelFormatR8Unorm;
                  m_ChromaPixelFormart = MTLPixelFormatRG8Unorm;
                  break;
              case kCVPixelFormatType_420YpCbCr10BiPlanarFullRange:
              case kCVPixelFormatType_444YpCbCr10BiPlanarFullRange:
              case kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange:
              case kCVPixelFormatType_444YpCbCr10BiPlanarVideoRange:
                  m_LumaPixelFormart = MTLPixelFormatR16Unorm;
                  m_ChromaPixelFormart = MTLPixelFormatRG16Unorm;
                  break;
              default:
                  SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                               "Unknown pixel format: %x",
                               CVPixelBufferGetPixelFormatType(pixBuf));
                  return;
            }

            CVReturn err;

            err = CVMetalTextureCacheCreateTextureFromImage(kCFAllocatorDefault,
                                                                     m_TextureCache,
                                                                     pixBuf,
                                                                     nullptr,
                                                                     m_LumaPixelFormart,
                                                                     CVPixelBufferGetWidthOfPlane(pixBuf, 0),
                                                                     CVPixelBufferGetHeightOfPlane(pixBuf, 0),
                                                                     0,
                                                                     &cvLumaTexture);
            if (err != kCVReturnSuccess) {
                SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                             "CVMetalTextureCacheCreateTextureFromImage() failed: %d",
                             err);
                return;
            }

            err = CVMetalTextureCacheCreateTextureFromImage(kCFAllocatorDefault,
                                                                     m_TextureCache,
                                                                     pixBuf,
                                                                     nullptr,
                                                                     m_ChromaPixelFormart,
                                                                     CVPixelBufferGetWidthOfPlane(pixBuf, 1),
                                                                     CVPixelBufferGetHeightOfPlane(pixBuf, 1),
                                                                     1,
                                                                     &cvChromaTexture);
            if (err != kCVReturnSuccess) {
                SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                             "CVMetalTextureCacheCreateTextureFromImage() failed: %d",
                             err);
                CFRelease(cvLumaTexture);
                return;
            }
        }

        id<MTLCommandBuffer> commandBuffer = [m_CommandQueue commandBuffer];

        // MWSR: the frame converted to RGB at its own size, then drawn by MWSR into the video region, when both axes grow
        bool useMwsr = false;
        mwsr::Constants mwsrConstants{};
        bool useMwsrSharpen = false;
        mwsr::SharpenConstants mwsrSharpenConstants{};
        if (frame->format == AV_PIX_FMT_VIDEOTOOLBOX && m_VideoEnhancement->isVideoEnhancementEnabled() && m_IsMWSR && m_MwsrPipelineState) {
            const int inWidth = (int)CVPixelBufferGetWidthOfPlane(pixBuf, 0);
            const int inHeight = (int)CVPixelBufferGetHeightOfPlane(pixBuf, 0);
            useMwsr = m_VideoRegionWidth > inWidth && m_VideoRegionHeight > inHeight;

            if (useMwsr && (m_MwsrRgbTexture == nullptr ||
                            (int)m_MwsrRgbTexture.width != inWidth || (int)m_MwsrRgbTexture.height != inHeight ||
                            m_MwsrRgbTexture.pixelFormat != m_MetalLayer.pixelFormat)) {
                [m_MwsrRgbTexture release];
                MTLTextureDescriptor* rgbDescriptor = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:m_MetalLayer.pixelFormat
                                                                                                     width:inWidth
                                                                                                    height:inHeight
                                                                                                 mipmapped:NO];
                rgbDescriptor.storageMode = MTLStorageModePrivate;
                rgbDescriptor.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
                m_MwsrRgbTexture = [m_MetalLayer.device newTextureWithDescriptor:rgbDescriptor];
                useMwsr = m_MwsrRgbTexture != nullptr;
            }

            if (useMwsr) {
                MTLRenderPassDescriptor* rgbPassDescriptor = [MTLRenderPassDescriptor renderPassDescriptor];
                rgbPassDescriptor.colorAttachments[0].texture = m_MwsrRgbTexture;
                rgbPassDescriptor.colorAttachments[0].loadAction = MTLLoadActionDontCare;
                rgbPassDescriptor.colorAttachments[0].storeAction = MTLStoreActionStore;

                // The whole texture, in the video region's orientation
                Vertex wholeVerts[] =
                {
                    { { -1.0f, -1.0f, 0.0f, 1.0f }, { 0.0f, 1.0f } },
                    { { -1.0f, 1.0f, 0.0f, 1.0f }, { 0.0f, 0} },
                    { { 1.0f, -1.0f, 0.0f, 1.0f }, { 1.0f, 1.0f} },
                    { { 1.0f, 1.0f, 0.0f, 1.0f }, { 1.0f, 0} },
                };

                id<MTLRenderCommandEncoder> rgbEncoder = [commandBuffer renderCommandEncoderWithDescriptor:rgbPassDescriptor];
                [rgbEncoder setRenderPipelineState:m_VideoPipelineState];
                [rgbEncoder setFragmentTexture:CVMetalTextureGetTexture(cvLumaTexture) atIndex:0];
                [rgbEncoder setFragmentTexture:CVMetalTextureGetTexture(cvChromaTexture) atIndex:1];
                [rgbEncoder setFragmentBuffer:m_CscParamsBuffer offset:0 atIndex:0];
                [rgbEncoder setVertexBytes:wholeVerts length:sizeof(wholeVerts) atIndex:0];
                [rgbEncoder drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:SDL_arraysize(wholeVerts)];
                [rgbEncoder endEncoding];

                // PQ (HDR) takes no margin on the bound, as on Windows
                // The Quality mode's kernel has its own sharpness, the pass being drawn after it
                mwsr::Options options;
                options.hdr = frame->color_trc == AVCOL_TRC_SMPTE2084;
                options.quality = m_MwsrQuality && m_MwsrSharpenPipelineState;
                mwsrConstants = mwsr::constants(inWidth, inHeight, m_VideoRegionWidth, m_VideoRegionHeight, options);

                // Quality mode: the upscale draws into a texture of the drawable's size, which the
                // sharpening pass reads, where the pass has a gain (above 1:1 and below x2, on SDR)
                if (options.quality) {
                    mwsrSharpenConstants = mwsr::sharpenConstants(inWidth, inHeight, m_VideoRegionWidth, m_VideoRegionHeight, options.hdr);
                    useMwsrSharpen = mwsrSharpenConstants.gain > 0.0f;
                }
                if (useMwsrSharpen && (m_MwsrSharpenTexture == nullptr ||
                                       m_MwsrSharpenTexture.width != drawable.texture.width ||
                                       m_MwsrSharpenTexture.height != drawable.texture.height ||
                                       m_MwsrSharpenTexture.pixelFormat != m_MetalLayer.pixelFormat)) {
                    [m_MwsrSharpenTexture release];
                    MTLTextureDescriptor* sharpenDescriptor = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:m_MetalLayer.pixelFormat
                                                                                                             width:drawable.texture.width
                                                                                                            height:drawable.texture.height
                                                                                                         mipmapped:NO];
                    sharpenDescriptor.storageMode = MTLStorageModePrivate;
                    sharpenDescriptor.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
                    m_MwsrSharpenTexture = [m_MetalLayer.device newTextureWithDescriptor:sharpenDescriptor];
                    useMwsrSharpen = m_MwsrSharpenTexture != nullptr;
                }

                if (useMwsrSharpen) {
                    MTLRenderPassDescriptor* upscalePassDescriptor = [MTLRenderPassDescriptor renderPassDescriptor];
                    upscalePassDescriptor.colorAttachments[0].texture = m_MwsrSharpenTexture;
                    upscalePassDescriptor.colorAttachments[0].loadAction = MTLLoadActionClear;
                    upscalePassDescriptor.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 0.0);
                    upscalePassDescriptor.colorAttachments[0].storeAction = MTLStoreActionStore;

                    // The video region of the drawable, as the main pass draws it
                    id<MTLRenderCommandEncoder> upscaleEncoder = [commandBuffer renderCommandEncoderWithDescriptor:upscalePassDescriptor];
                    [upscaleEncoder setRenderPipelineState:m_MwsrPipelineState];
                    [upscaleEncoder setFragmentTexture:m_MwsrRgbTexture atIndex:0];
                    [upscaleEncoder setFragmentBytes:&mwsrConstants length:sizeof(mwsrConstants) atIndex:1];
                    [upscaleEncoder setFragmentBuffer:m_CscParamsBuffer offset:0 atIndex:0];
                    [upscaleEncoder setVertexBuffer:m_VideoVertexBuffer offset:0 atIndex:0];
                    [upscaleEncoder drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
                    [upscaleEncoder endEncoding];
                }
            }
        }

        if(frame->format == AV_PIX_FMT_VIDEOTOOLBOX && m_VideoEnhancement->isVideoEnhancementEnabled() && !m_IsMWSR){
          m_LumaWidth = CVPixelBufferGetWidthOfPlane(pixBuf, 0);
          m_LumaHeight = CVPixelBufferGetHeightOfPlane(pixBuf, 0);
          m_ChromaWidth = CVPixelBufferGetWidthOfPlane(pixBuf, 1);
          m_ChromaHeight = CVPixelBufferGetHeightOfPlane(pixBuf, 1);

          // Setup the Spatial scaler for Luma texture
          if(m_LumaUpscaler == nullptr){
            MTLFXSpatialScalerDescriptor* Ldescriptor = [MTLFXSpatialScalerDescriptor new];
            Ldescriptor.inputWidth = m_LumaWidth;
            Ldescriptor.inputHeight = m_LumaHeight;
            Ldescriptor.outputWidth = m_LastDrawableWidth;
            Ldescriptor.outputHeight = m_LastDrawableHeight;
            Ldescriptor.colorTextureFormat = m_LumaPixelFormart;
            Ldescriptor.outputTextureFormat = m_LumaPixelFormart;
            // Perceptual is faster than Linear, Linear for HDR only
            Ldescriptor.colorProcessingMode = m_IsTexture10bits ?
                                                  MTLFXSpatialScalerColorProcessingModeLinear
                                                : MTLFXSpatialScalerColorProcessingModePerceptual;
            m_LumaUpscaler = [Ldescriptor newSpatialScalerWithDevice:m_MetalLayer.device];
            [Ldescriptor release];

            MTLTextureDescriptor *LtextureDescriptor = [[MTLTextureDescriptor alloc] init];
            LtextureDescriptor.pixelFormat = m_LumaPixelFormart;
            LtextureDescriptor.width = m_LastDrawableWidth;
            LtextureDescriptor.height = m_LastDrawableHeight;
            LtextureDescriptor.storageMode = MTLStorageModePrivate;
            LtextureDescriptor.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;

            m_LumaUpscaledTexture = [m_MetalLayer.device newTextureWithDescriptor:LtextureDescriptor];
          }

          // Setup the Spacial scaler for Chroma texture
          if(m_ChromaUpscaler == nullptr){

            // Using Bilinear does not have have visual impact on Chroma and is faster to upscale than Lanczos
            m_ChromaUpscaler = [[MPSImageBilinearScale alloc] initWithDevice:m_MetalLayer.device];
            // m_ChromaUpscaler = [[MPSImageLanczosScale alloc] initWithDevice:m_MetalLayer.device];
            m_ChromaUpscaler.edgeMode = MPSImageEdgeModeClamp;

            MTLTextureDescriptor* CtextureDescriptor = [MTLTextureDescriptor
                texture2DDescriptorWithPixelFormat:m_ChromaPixelFormart
                                             width:m_LastDrawableWidth
                                            height:m_LastDrawableHeight
                                          mipmapped:NO];
            CtextureDescriptor.storageMode = MTLStorageModePrivate;
            CtextureDescriptor.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;

            m_ChromaUpscaledTexture = [m_MetalLayer.device newTextureWithDescriptor:CtextureDescriptor];
          }

          m_LumaUpscaler.colorTexture = CVMetalTextureGetTexture(cvLumaTexture);
          m_LumaUpscaler.outputTexture = m_LumaUpscaledTexture;
          [m_LumaUpscaler encodeToCommandBuffer:commandBuffer];

          [m_ChromaUpscaler encodeToCommandBuffer:commandBuffer
                                    sourceTexture:CVMetalTextureGetTexture(cvChromaTexture)
                               destinationTexture:m_ChromaUpscaledTexture];
        }

        // Prepare a render pass to render into the next drawable
        MTLRenderPassDescriptor *renderPassDescriptor = [MTLRenderPassDescriptor renderPassDescriptor];
        renderPassDescriptor.colorAttachments[0].texture = drawable.texture;
        renderPassDescriptor.colorAttachments[0].loadAction = MTLLoadActionClear;
        renderPassDescriptor.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 0.0);
        renderPassDescriptor.colorAttachments[0].storeAction = MTLStoreActionStore;

        id<MTLRenderCommandEncoder> renderEncoder = [commandBuffer renderCommandEncoderWithDescriptor:renderPassDescriptor];

        // Bind textures and buffers then draw the video region
        [renderEncoder setRenderPipelineState:useMwsrSharpen ? m_MwsrSharpenPipelineState :
                                              useMwsr ? m_MwsrPipelineState : m_VideoPipelineState];
        if (frame->format == AV_PIX_FMT_VIDEOTOOLBOX) {
            if (useMwsrSharpen) {
                // The sharpening pass reads the upscaled picture and its constants
                [renderEncoder setFragmentTexture:m_MwsrSharpenTexture atIndex:0];
                [renderEncoder setFragmentBytes:&mwsrSharpenConstants length:sizeof(mwsrSharpenConstants) atIndex:1];
            }
            else if (useMwsr) {
                // MWSR reads the RGB frame and its constants
                [renderEncoder setFragmentTexture:m_MwsrRgbTexture atIndex:0];
                [renderEncoder setFragmentBytes:&mwsrConstants length:sizeof(mwsrConstants) atIndex:1];
            }
            else if(m_VideoEnhancement->isVideoEnhancementEnabled() && !m_IsMWSR){
                // Use scaled textures
                [renderEncoder setFragmentTexture:m_LumaUpscaledTexture atIndex:0];
                [renderEncoder setFragmentTexture:m_ChromaUpscaledTexture atIndex:1];
            } else {
                [renderEncoder setFragmentTexture:CVMetalTextureGetTexture(cvLumaTexture) atIndex:0];
                [renderEncoder setFragmentTexture:CVMetalTextureGetTexture(cvChromaTexture) atIndex:1];
            }

            [commandBuffer addCompletedHandler:^(id<MTLCommandBuffer>) {
                // Free textures after completion of rendering per CVMetalTextureCache requirements
                if(cvLumaTexture != nullptr) CFRelease(cvLumaTexture);
                if(cvChromaTexture != nullptr) CFRelease(cvChromaTexture);
            }];
        }
        else {
            for (size_t i = 0; i < planes; i++) {
                [renderEncoder setFragmentTexture:mapPlaneForSoftwareFrame(frame, i) atIndex:i];
            }
        }
        [renderEncoder setFragmentBuffer:m_CscParamsBuffer offset:0 atIndex:0];
        [renderEncoder setVertexBuffer:m_VideoVertexBuffer offset:0 atIndex:0];
        [renderEncoder drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];

        // Now draw any overlays that are enabled
        for (int i = 0; i < Overlay::OverlayMax; i++) {
            id<MTLTexture> overlayTexture = nullptr;

            // Try to acquire a reference on the overlay texture
            SDL_AtomicLock(&m_OverlayLock);
            overlayTexture = [m_OverlayTextures[i] retain];
            SDL_AtomicUnlock(&m_OverlayLock);

            if (overlayTexture) {
                SDL_FRect renderRect = {};
                if (i == Overlay::OverlayStatusUpdate) {
                    // Bottom Left
                    renderRect.x = 0;
                    renderRect.y = 0;
                }
                else if (i == Overlay::OverlayDebug) {
                    // Top left
                    renderRect.x = 0;
                    renderRect.y = m_LastDrawableHeight - overlayTexture.height;
                }

                renderRect.w = overlayTexture.width;
                renderRect.h = overlayTexture.height;

                // Convert screen space to normalized device coordinates
                StreamUtils::screenSpaceToNormalizedDeviceCoords(&renderRect, m_LastDrawableWidth, m_LastDrawableHeight);

                Vertex verts[] =
                {
                    { { renderRect.x, renderRect.y, 0.0f, 1.0f }, { 0.0f, 1.0f } },
                    { { renderRect.x, renderRect.y+renderRect.h, 0.0f, 1.0f }, { 0.0f, 0} },
                    { { renderRect.x+renderRect.w, renderRect.y, 0.0f, 1.0f }, { 1.0f, 1.0f} },
                    { { renderRect.x+renderRect.w, renderRect.y+renderRect.h, 0.0f, 1.0f }, { 1.0f, 0} },
                };

                [renderEncoder setRenderPipelineState:m_OverlayPipelineState];
                [renderEncoder setFragmentTexture:overlayTexture atIndex:0];
                [renderEncoder setVertexBytes:verts length:sizeof(verts) atIndex:0];
                [renderEncoder drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:SDL_arraysize(verts)];

                [overlayTexture release];
            }
        }

        [renderEncoder endEncoding];

        // Flip to the newly rendered buffer
        [commandBuffer presentDrawable:drawable];
        [commandBuffer commit];

        // Note: cvLumaTexture and cvChromaTexture are already released, waitUntilCompleted should be unecessary now
        if(!m_VideoEnhancement->isVideoEnhancementEnabled()){
          // Wait for the command buffer to complete and free our CVMetalTextureCache references
          [commandBuffer waitUntilCompleted];
        }
    }}

    // Caller frees frame after we return
    virtual void renderFrame(AVFrame* frame) override
    { @autoreleasepool {
        // Handle changes to the frame's colorspace from last time we rendered
        if (!updateColorSpaceForFrame(frame)) {
            // Trigger the main thread to recreate the decoder
            SDL_Event event;
            event.type = SDL_RENDER_DEVICE_RESET;
            SDL_PushEvent(&event);
            return;
        }

        // Handle changes to the video size or drawable size
        if (!updateVideoRegionSizeForFrame(frame)) {
            // Trigger the main thread to recreate the decoder
            SDL_Event event;
            event.type = SDL_RENDER_DEVICE_RESET;
            SDL_PushEvent(&event);
            return;
        }

        // Start the display link if necessary
        startDisplayLink();

        if (hasDisplayLink()) {
            // Move the buffers into a new AVFrame
            AVFrame* newFrame = av_frame_alloc();
            av_frame_move_ref(newFrame, frame);

            // Replace any existing unrendered frame with this new one
            // and signal the CAMetalDisplayLink callback
            AVFrame* oldFrame = nullptr;
            SDL_LockMutex(m_FrameLock);
            if (m_LatestUnrenderedFrame != nullptr) {
                oldFrame = m_LatestUnrenderedFrame;
            }
            m_LatestUnrenderedFrame = newFrame;
            SDL_UnlockMutex(m_FrameLock);
            SDL_CondSignal(m_FrameReady);

            av_frame_free(&oldFrame);
        }
        else {
            // Render to the next drawable right now when CAMetalDisplayLink is not in use
            id<CAMetalDrawable> drawable = [m_MetalLayer nextDrawable];
            if (drawable == nullptr) {
                return;
            }

            renderFrameIntoDrawable(frame, drawable);
        }
    }}

    id<MTLDevice> getMetalDevice() {
        if (qgetenv("VT_FORCE_METAL") == "0") {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "Avoiding Metal renderer due to VT_FORCE_METAL=0 override.");
            return nullptr;
        }

        NSArray<id<MTLDevice>> *devices = [MTLCopyAllDevices() autorelease];
        if (devices.count == 0) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "No Metal device found!");
            return nullptr;
        }

        // First, try to find a low power (Intel) or unified memory (Apple Silicon) GPU
        for (id<MTLDevice> device in devices) {
            if (device.isLowPower || device.hasUnifiedMemory) {
                return device;
            }
        }

        // Next, we'll just try to pick something internal to the system
        for (id<MTLDevice> device in devices) {
            if (!device.isRemovable) {
                return device;
            }
        }

        // Use the system-default device
        return [MTLCreateSystemDefaultDevice() autorelease];
    }

    virtual bool initialize(PDECODER_PARAMETERS params) override
    { @autoreleasepool {
        int err;

        m_Window = params->window;
        m_DecoderParams = *params;
        m_FrameRateRange = CAFrameRateRangeMake(params->frameRate, params->frameRate, params->frameRate);

        // Check if HDR is enabled by the user in the UI settings.
        m_IsTexture10bits = m_DecoderParams.videoFormat & VIDEO_FORMAT_MASK_10BIT;

        id<MTLDevice> device = getMetalDevice();
        if (!device) {
            m_InitFailureReason = InitFailureReason::NoSoftwareSupport;
            return false;
        }

        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "Selected Metal device: %s",
                    device.name.UTF8String);

        if (m_HwAccel && !checkDecoderCapabilities(device, params)) {
            return false;
        }

        // Video Super Resolution from MetalFX is available starting from MacOS 13+
        if (@available(macOS 13.0, *) && m_DecoderParams.enableVideoEnhancement) {
            // Check if the user has enable Video enhancement
            m_VideoEnhancement->setVSRcapable(true);
            // MWSR when one of its modes is selected, MetalFX otherwise
            const StreamingPreferences::SuperResolutionMode srMode = StreamingPreferences::get()->superResolutionMode;
            m_IsMWSR = srMode == StreamingPreferences::SRM_03 || srMode == StreamingPreferences::SRM_04;
            m_MwsrQuality = srMode == StreamingPreferences::SRM_04;
            m_VideoEnhancement->setAlgo(!m_IsMWSR ? "MetalFX" :
                                        m_MwsrQuality ? "Shader MWSR Quality" : "Shader MWSR Performance");
        } else {
          m_VideoEnhancement->enableVideoEnhancement(false);
        }

        err = av_hwdevice_ctx_create(&m_HwContext,
                                     AV_HWDEVICE_TYPE_VIDEOTOOLBOX,
                                     nullptr,
                                     nullptr,
                                     0);
        if (err < 0) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "av_hwdevice_ctx_create() failed for VT decoder: %d",
                        err);
            m_InitFailureReason = InitFailureReason::NoSoftwareSupport;
            return false;
        }

        // Create the Metal texture cache for our CVPixelBuffers
        NSDictionary *textureAttributes = @{
            // NB: kCVMetalTextureUsage is documented as if it's a key used in the
            // cacheAttributes dictionary, but it is actually for textureAttributes
            // (as confirmed by Metal Validation failures for incorrect usages).
            (__bridge NSString *)kCVMetalTextureUsage: @(MTLTextureUsageShaderRead)
        };

        err = CVMetalTextureCacheCreate(kCFAllocatorDefault,
                                        nullptr,
                                        device,
                                        (__bridge CFDictionaryRef)textureAttributes,
                                        &m_TextureCache);

        if (err != kCVReturnSuccess) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "CVMetalTextureCacheCreate() failed: %d",
                         err);
            return false;
        }

        // Compile our shaders
        QString shaderSource = QString::fromUtf8(Path::readDataFile("vt_renderer.metal"));
        m_ShaderLibrary = [device newLibraryWithSource:shaderSource.toNSString() options:nullptr error:nullptr];
        if (!m_ShaderLibrary) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "Failed to compile shaders");
            return false;
        }

        // MWSR's shader, its 4:4:4 variant by a macro; MetalFX takes over if it does not compile
        if (m_IsMWSR) {
            MTLCompileOptions* mwsrOptions = [[MTLCompileOptions new] autorelease];
            if (m_DecoderParams.videoFormat & VIDEO_FORMAT_MASK_YUV444) {
                mwsrOptions.preprocessorMacros = @{ @"MWSR_CHROMA444" : @1 };
            }
            NSError* mwsrError = nil;
            QFile mwsrFile(":/enhancer/mwsr-up.metal");
            if (mwsrFile.open(QIODevice::ReadOnly)) {
                QString mwsrSource = QString::fromUtf8(mwsrFile.readAll());
                m_MwsrLibrary = [device newLibraryWithSource:mwsrSource.toNSString() options:mwsrOptions error:&mwsrError];
            }
            if (!m_MwsrLibrary) {
                SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                             "Failed to compile the MWSR shader, MetalFX is used instead: %s",
                             mwsrError ? mwsrError.localizedDescription.UTF8String : "the shader file is missing");
                m_IsMWSR = false;
                m_VideoEnhancement->setAlgo("MetalFX");
            }
        }

        // The Quality mode's sharpening pass; without it, MWSR draws in its Performance mode
        if (m_IsMWSR && m_MwsrQuality) {
            NSError* sharpenError = nil;
            QFile sharpenFile(":/enhancer/mwsr-sharpen.metal");
            if (sharpenFile.open(QIODevice::ReadOnly)) {
                QString sharpenSource = QString::fromUtf8(sharpenFile.readAll());
                m_MwsrSharpenLibrary = [device newLibraryWithSource:sharpenSource.toNSString()
                                                            options:[[MTLCompileOptions new] autorelease]
                                                              error:&sharpenError];
            }
            if (!m_MwsrSharpenLibrary) {
                SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                             "Failed to compile the MWSR sharpening pass, MWSR Performance is used instead: %s",
                             sharpenError ? sharpenError.localizedDescription.UTF8String : "the shader file is missing");
                m_MwsrQuality = false;
                m_VideoEnhancement->setAlgo("Shader MWSR Performance");
            }
        }

        // Create a command queue for submission
        m_CommandQueue = [device newCommandQueue];

        // Add the Metal view to the window if we're not in test-only mode
        //
        // NB: Test-only renderers may be created on a non-main thread, so
        // we don't want to touch the view hierarchy in that context.
        if (!params->testOnly) {
            m_MetalView = SDL_Metal_CreateView(m_Window);
            if (!m_MetalView) {
                SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                             "SDL_Metal_CreateView() failed: %s",
                             SDL_GetError());
                return false;
            }

            m_MetalLayer = (CAMetalLayer*)SDL_Metal_GetLayer(m_MetalView);

            // Choose a device
            m_MetalLayer.device = device;

            // Allow EDR content if we're streaming in a 10-bit format
            m_MetalLayer.wantsExtendedDynamicRangeContent = !!(params->videoFormat & VIDEO_FORMAT_MASK_10BIT);

            // Allow tearing if V-Sync is off (also requires direct display path)
            m_MetalLayer.displaySyncEnabled = params->enableVsync;
        }

        return true;
    }}

    virtual void notifyOverlayUpdated(Overlay::OverlayType type) override
    { @autoreleasepool {
        SDL_Surface* newSurface = Session::get()->getOverlayManager().getUpdatedOverlaySurface(type);
        bool overlayEnabled = Session::get()->getOverlayManager().isOverlayEnabled(type);
        if (newSurface == nullptr && overlayEnabled) {
            // The overlay is enabled and there is no new surface. Leave the old texture alone.
            return;
        }

        SDL_AtomicLock(&m_OverlayLock);
        auto oldTexture = m_OverlayTextures[type];
        m_OverlayTextures[type] = nullptr;
        SDL_AtomicUnlock(&m_OverlayLock);

        [oldTexture release];

        // If the overlay is disabled, we're done
        if (!overlayEnabled) {
            SDL_FreeSurface(newSurface);
            return;
        }

        // Create a texture to hold our pixel data
        SDL_assert(!SDL_MUSTLOCK(newSurface));
        SDL_assert(newSurface->format->format == SDL_PIXELFORMAT_ARGB8888);
        auto texDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                          width:newSurface->w
                                                                         height:newSurface->h
                                                                      mipmapped:NO];
        texDesc.cpuCacheMode = MTLCPUCacheModeWriteCombined;
        texDesc.storageMode = MTLStorageModeManaged;
        texDesc.usage = MTLTextureUsageShaderRead;
        auto newTexture = [m_MetalLayer.device newTextureWithDescriptor:texDesc];

        // Load the pixel data into the new texture
        [newTexture replaceRegion:MTLRegionMake2D(0, 0, newSurface->w, newSurface->h)
                      mipmapLevel:0
                        withBytes:newSurface->pixels
                      bytesPerRow:newSurface->pitch];

        // The surface is no longer required
        SDL_FreeSurface(newSurface);
        newSurface = nullptr;

        SDL_AtomicLock(&m_OverlayLock);
        m_OverlayTextures[type] = newTexture;
        SDL_AtomicUnlock(&m_OverlayLock);
    }}

    virtual bool prepareDecoderContext(AVCodecContext* context, AVDictionary**) override
    {
        if (m_HwAccel) {
            context->hw_device_ctx = av_buffer_ref(m_HwContext);
        }

        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "Using Metal renderer with %s decoding",
                    m_HwAccel ? "hardware" : "software");

        return true;
    }

    void startDisplayLink()
    {
        if (@available(macOS 14, *)) {
            if (m_MetalDisplayLink != nullptr || !m_MetalLayer.displaySyncEnabled || !isAppleSilicon()) {
                return;
            }

            m_MetalDisplayLink = [[CAMetalDisplayLink alloc] initWithMetalLayer:m_MetalLayer];
            m_MetalDisplayLink.preferredFrameLatency = 1.0f;
            m_MetalDisplayLink.preferredFrameRateRange = m_FrameRateRange;
            m_MetalDisplayLink.delegate = [[DisplayLinkDelegate alloc] initWithRenderer:this];
            [m_MetalDisplayLink addToRunLoop:[NSRunLoop mainRunLoop] forMode:NSRunLoopCommonModes];
        }
    }

    void stopDisplayLink()
    {
        if (@available(macOS 14, *)) {
            if (m_MetalDisplayLink == nullptr) {
                return;
            }

            [m_MetalDisplayLink invalidate];
            m_MetalDisplayLink = nullptr;
        }
    }

    bool hasDisplayLink()
    {
        if (@available(macOS 14, *)) {
            if (m_MetalDisplayLink != nullptr) {
                return true;
            }
        }

        return false;
    }

    int getDecoderColorspace() override
    {
        // macOS seems to handle Rec 601 best
        return COLORSPACE_REC_601;
    }

    int getDecoderCapabilities() override
    {
        return CAPABILITY_REFERENCE_FRAME_INVALIDATION_HEVC |
               CAPABILITY_REFERENCE_FRAME_INVALIDATION_AV1;
    }

    int getRendererAttributes() override
    {
        // Metal supports HDR output
        return RENDERER_ATTRIBUTE_HDR_SUPPORT;
    }

    bool isPixelFormatSupported(int videoFormat, AVPixelFormat pixelFormat) override
    {
        if (m_HwAccel) {
            return pixelFormat == AV_PIX_FMT_VIDEOTOOLBOX;
        }
        else {
            if (pixelFormat == AV_PIX_FMT_VIDEOTOOLBOX) {
                // VideoToolbox frames are always supported
                return true;
            }
            else {
                // Otherwise it's supported if we can map it
                const int expectedPixelDepth = (videoFormat & VIDEO_FORMAT_MASK_10BIT) ? 10 : 8;
                const int expectedLog2ChromaW = (videoFormat & VIDEO_FORMAT_MASK_YUV444) ? 0 : 1;
                const int expectedLog2ChromaH = (videoFormat & VIDEO_FORMAT_MASK_YUV444) ? 0 : 1;

                const AVPixFmtDescriptor* formatDesc = av_pix_fmt_desc_get(pixelFormat);
                if (!formatDesc) {
                    // This shouldn't be possible but handle it anyway
                    SDL_assert(formatDesc);
                    return false;
                }

                int planes = av_pix_fmt_count_planes(pixelFormat);
                return (planes == 2 || planes == 3) &&
                       formatDesc->comp[0].depth == expectedPixelDepth &&
                       formatDesc->log2_chroma_w == expectedLog2ChromaW &&
                       formatDesc->log2_chroma_h == expectedLog2ChromaH;
            }
        }
    }

    bool notifyWindowChanged(PWINDOW_STATE_CHANGE_INFO info) override
    {
        auto unhandledStateFlags = info->stateChangeFlags;

        // We can always handle size changes
        unhandledStateFlags &= ~WINDOW_STATE_CHANGE_SIZE;

        // We can handle monitor changes
        unhandledStateFlags &= ~WINDOW_STATE_CHANGE_DISPLAY;

        // If nothing is left, we handled everything
        return unhandledStateFlags == 0;
    }

    void renderLatestFrameOnDrawable(id<CAMetalDrawable> drawable, CFTimeInterval targetTimestamp)
    {
        AVFrame* frame = nullptr;

        // Determine how long we can wait depending on how long our CAMetalDisplayLink
        // says we have until the next frame needs to be rendered. We will wait up to
        // half the per-frame interval for a new frame to become available.
        int waitTimeMs = ((targetTimestamp - CACurrentMediaTime()) * 1000) / 2;
        if (waitTimeMs < 0) {
            return;
        }

        // Wait for a new frame to be ready
        SDL_LockMutex(m_FrameLock);
        if (m_LatestUnrenderedFrame != nullptr || SDL_CondWaitTimeout(m_FrameReady, m_FrameLock, waitTimeMs) == 0) {
            frame = m_LatestUnrenderedFrame;
            m_LatestUnrenderedFrame = nullptr;
        }
        SDL_UnlockMutex(m_FrameLock);

        // Render a frame if we got one in time
        if (frame != nullptr) {
            renderFrameIntoDrawable(frame, drawable);
            av_frame_free(&frame);
        }
    }

private:
    bool m_HwAccel;
    SDL_Window* m_Window;
    AVBufferRef* m_HwContext;
    CAMetalLayer* m_MetalLayer;
    CAMetalDisplayLink* m_MetalDisplayLink API_AVAILABLE(macos(14.0));
    CAFrameRateRange m_FrameRateRange;
    bool m_IsTexture10bits = false;
    AVFrame* m_LatestUnrenderedFrame;
    SDL_mutex* m_FrameLock;
    SDL_cond* m_FrameReady;
    CVMetalTextureCacheRef m_TextureCache;
    id<MTLBuffer> m_CscParamsBuffer;
    id<MTLBuffer> m_VideoVertexBuffer;
    id<MTLTexture> m_OverlayTextures[Overlay::OverlayMax];
    SDL_SpinLock m_OverlayLock;
    id<MTLRenderPipelineState> m_VideoPipelineState;
    id<MTLRenderPipelineState> m_OverlayPipelineState;
    id<MTLLibrary> m_ShaderLibrary;
    id<MTLCommandQueue> m_CommandQueue;
    id<MTLTexture> m_SwMappingTextures[MAX_VIDEO_PLANES];
    SDL_MetalView m_MetalView;
    int m_LastFrameWidth;
    int m_LastFrameHeight;
    int m_LastDrawableWidth;
    int m_LastDrawableHeight;

    VideoEnhancement* m_VideoEnhancement;
    DECODER_PARAMETERS m_DecoderParams;
    id<MTLTexture> m_LumaUpscaledTexture;
    id<MTLFXSpatialScaler> m_LumaUpscaler;
    id<MTLTexture> m_ChromaUpscaledTexture;
    MPSImageBilinearScale* m_ChromaUpscaler;
    size_t m_LumaWidth;
    size_t m_LumaHeight;
    size_t m_ChromaWidth;
    size_t m_ChromaHeight;
    MTLPixelFormat m_LumaPixelFormart;
    MTLPixelFormat m_ChromaPixelFormart;

    // MWSR
    bool m_IsMWSR = false;
    id<MTLLibrary> m_MwsrLibrary = nullptr;
    id<MTLRenderPipelineState> m_MwsrPipelineState = nullptr;
    id<MTLTexture> m_MwsrRgbTexture = nullptr;
    int m_VideoRegionWidth = 0;
    int m_VideoRegionHeight = 0;

    // MWSR Quality: the upscale draws into m_MwsrSharpenTexture, then the sharpening pass into the layer
    bool m_MwsrQuality = false;
    id<MTLLibrary> m_MwsrSharpenLibrary = nullptr;
    id<MTLRenderPipelineState> m_MwsrSharpenPipelineState = nullptr;
    id<MTLTexture> m_MwsrSharpenTexture = nullptr;
};

@implementation DisplayLinkDelegate {
    VTMetalRenderer* _renderer;
}

- (id)initWithRenderer:(VTMetalRenderer *)renderer {
    _renderer = renderer;
    return self;
}

- (void)metalDisplayLink:(CAMetalDisplayLink *)link
             needsUpdate:(CAMetalDisplayLinkUpdate *)update API_AVAILABLE(macos(14.0)) {
    _renderer->renderLatestFrameOnDrawable(update.drawable, update.targetTimestamp);
}

@end

IFFmpegRenderer* VTMetalRendererFactory::createRenderer(bool hwAccel) {
    return new VTMetalRenderer(hwAccel);
}
