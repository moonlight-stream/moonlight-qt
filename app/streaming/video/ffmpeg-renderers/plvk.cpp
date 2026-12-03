// Before any Windows header, whose min and max macros would break std::min and std::max
#include "shaders/enhancer/MWSR/mwsr.h"

#include "plvk.h"

#include "streaming/session.h"
#include "streaming/streamutils.h"
#include "utils.h"

// Implementation in plvk_c.c
#define PL_LIBAV_IMPLEMENTATION 0
#include <libplacebo/utils/libav.h>

#include <SDL_vulkan.h>

extern "C" {
#include <libavutil/hwcontext_drm.h>
#include <libavutil/hwcontext_vulkan.h>
}

#include <set>
#include <cmath>
#include <string.h>
#include <vector>

#ifndef VK_KHR_video_decode_av1
#define VK_KHR_VIDEO_DECODE_AV1_EXTENSION_NAME "VK_KHR_video_decode_av1"
#define VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR ((VkVideoCodecOperationFlagBitsKHR)0x00000004)
#endif

#ifdef HAVE_DRM_MASTER_HOOKS
extern "C" {
void lockDrmMaster();
void unlockDrmMaster();
}
#endif

// Many operations like setting a display mode or creating a swapchain
// may require the Vulkan implementation to have DRM master in a KMSDRM
// environment. Since this will not necessarily be the case during decoder
// probing (when the Qt UI is still rendering), we need to grab the DRM
// master lock to prevent Qt from taking it out from under us.
class DrmMasterLocker {
public:
    DrmMasterLocker() {
#ifdef HAVE_DRM_MASTER_HOOKS
        lockDrmMaster();
#endif
    }

    ~DrmMasterLocker() {
#ifdef HAVE_DRM_MASTER_HOOKS
        unlockDrmMaster();
#endif
    }

    // Disallow copies and moves
    DrmMasterLocker(const DrmMasterLocker&) = delete;
    DrmMasterLocker& operator=(const DrmMasterLocker&) = delete;
    DrmMasterLocker(DrmMasterLocker&&) noexcept = delete;
    DrmMasterLocker& operator=(DrmMasterLocker&&) noexcept = delete;
};

// MWSR's hook takes its HDR (PQ), 4:4:4 and Quality variants from its parameters
static void setMwsrParameters(const pl_hook* hook, bool hdr, bool yuv444, bool quality)
{
    if (hook == nullptr) {
        return;
    }
    for (int i = 0; i < hook->num_parameters; i++) {
        const pl_hook_par& par = hook->parameters[i];
        if (strcmp(par.name, "MWSR_HDR") == 0) {
            par.data->i = hdr ? 1 : 0;
        }
        else if (strcmp(par.name, "MWSR_CHROMA444") == 0) {
            par.data->i = yuv444 ? 1 : 0;
        }
        else if (strcmp(par.name, "MWSR_QUALITY") == 0) {
            par.data->i = quality ? 1 : 0;
        }
    }
}

#if LIBAVUTIL_VERSION_INT < AV_VERSION_INT(60, 26, 100)
static const char *k_OptionalDeviceExtensions[] = {
    /* Misc or required by other extensions */
    //VK_KHR_PORTABILITY_SUBSET_EXTENSION_NAME,
    VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME,
    VK_KHR_SAMPLER_YCBCR_CONVERSION_EXTENSION_NAME,
    VK_EXT_DESCRIPTOR_BUFFER_EXTENSION_NAME,
    VK_EXT_PHYSICAL_DEVICE_DRM_EXTENSION_NAME,
    VK_EXT_SHADER_ATOMIC_FLOAT_EXTENSION_NAME,
    VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME,

    /* Imports/exports */
    VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME,
    VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME,
    VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME,
    VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME,
    VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME,
#ifdef Q_OS_WIN32
    VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME,
    VK_KHR_EXTERNAL_SEMAPHORE_WIN32_EXTENSION_NAME,
#endif

    /* Video encoding/decoding */
    VK_KHR_VIDEO_QUEUE_EXTENSION_NAME,
    VK_KHR_VIDEO_DECODE_QUEUE_EXTENSION_NAME,
    VK_KHR_VIDEO_DECODE_H264_EXTENSION_NAME,
    VK_KHR_VIDEO_DECODE_H265_EXTENSION_NAME,
#if LIBAVCODEC_VERSION_MAJOR >= 61
    VK_KHR_VIDEO_DECODE_AV1_EXTENSION_NAME, // FFmpeg 7.0 uses the official Khronos AV1 extension
#else
    "VK_MESA_video_decode_av1", // FFmpeg 6.1 uses the Mesa AV1 extension
#endif
};
#endif

static void pl_log_cb(void*, enum pl_log_level level, const char *msg)
{
    switch (level) {
    case PL_LOG_FATAL:
        SDL_LogCritical(SDL_LOG_CATEGORY_APPLICATION, "libplacebo: %s", msg);
        break;
    case PL_LOG_ERR:
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "libplacebo: %s", msg);
        break;
    case PL_LOG_WARN:
        if (strncmp(msg, "Masking `", 9) == 0) {
            return;
        }
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "libplacebo: %s", msg);
        break;
    case PL_LOG_INFO:
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "libplacebo: %s", msg);
        break;
    case PL_LOG_DEBUG:
        SDL_LogDebug(SDL_LOG_CATEGORY_APPLICATION, "libplacebo: %s", msg);
        break;
    case PL_LOG_NONE:
    case PL_LOG_TRACE:
        SDL_LogVerbose(SDL_LOG_CATEGORY_APPLICATION, "libplacebo: %s", msg);
        break;
    }
}

void PlVkRenderer::lockQueue(struct AVHWDeviceContext *dev_ctx, uint32_t queue_family, uint32_t index)
{
    auto me = (PlVkRenderer*)dev_ctx->user_opaque;
    me->m_Vulkan->lock_queue(me->m_Vulkan, queue_family, index);
}

void PlVkRenderer::unlockQueue(struct AVHWDeviceContext *dev_ctx, uint32_t queue_family, uint32_t index)
{
    auto me = (PlVkRenderer*)dev_ctx->user_opaque;
    me->m_Vulkan->unlock_queue(me->m_Vulkan, queue_family, index);
}

void PlVkRenderer::overlayUploadComplete(void* opaque)
{
    SDL_FreeSurface((SDL_Surface*)opaque);
}

PlVkRenderer::PlVkRenderer(AVHWDeviceType hwDeviceType, IFFmpegRenderer *backendRenderer) :
    IFFmpegRenderer(RendererType::Vulkan),
    m_Backend(backendRenderer),
    m_HwDeviceType(hwDeviceType),
    m_VideoEnhancement(&VideoEnhancement::getInstance())
{
    bool ok;

    pl_log_params logParams = pl_log_default_params;
    logParams.log_cb = pl_log_cb;
    logParams.log_level = (pl_log_level)qEnvironmentVariableIntValue("PLVK_LOG_LEVEL", &ok);
    if (!ok) {
#ifdef QT_DEBUG
        logParams.log_level = PL_LOG_DEBUG;
#else
        logParams.log_level = PL_LOG_WARN;
#endif
    }

    m_Log = pl_log_create(PL_API_VER, &logParams);
}

PlVkRenderer::~PlVkRenderer()
{
    // The render context must have been cleaned up by now
    SDL_assert(!m_HasPendingSwapchainFrame);

    if (m_Vulkan != nullptr) {
#ifdef PLVK_USE_EARLY_RENDER_TO_WAIT
        pl_tex_destroy(m_Vulkan->gpu, &m_EmptyOverlay.tex);
#endif

        for (int i = 0; i < (int)SDL_arraysize(m_Overlays); i++) {
            pl_tex_destroy(m_Vulkan->gpu, &m_Overlays[i].overlay.tex);
            pl_tex_destroy(m_Vulkan->gpu, &m_Overlays[i].stagingOverlay.tex);
        }

        for (int i = 0; i < (int)SDL_arraysize(m_Textures); i++) {
            pl_tex_destroy(m_Vulkan->gpu, &m_Textures[i]);
        }

        pl_tex_destroy(m_Vulkan->gpu, &m_MwsrSharpenTex);
    }

    {
        // Hold DRM master in case the Vulkan implmentation wants to restore DRM state
        DrmMasterLocker locker;

        pl_renderer_destroy(&m_Renderer);
        pl_dispatch_destroy(&m_MwsrDispatch);

        // The FSR hooks own GPU resources, so they must be released while the
        // pl_gpu they were parsed on is still alive. m_FsrHookHDR stays null when
        // only the SDR variant was parsed and m_RenderParamsHDR points at m_FsrHook.
        if (m_FsrHookHDR != nullptr && m_FsrHookHDR != m_FsrHook) {
            pl_mpv_user_shader_destroy(&m_FsrHookHDR);
        }
        m_FsrHookHDR = nullptr;
        if (m_FsrHook != nullptr) {
            pl_mpv_user_shader_destroy(&m_FsrHook);
        }

        pl_swapchain_destroy(&m_Swapchain);
#ifdef Q_OS_DARWIN
        m_MetalTextureFactory.reset();
#endif
        av_buffer_unref(&m_HwDeviceCtx);
        pl_vulkan_destroy(&m_Vulkan);

        // This surface was created by SDL, so there's no libplacebo API to destroy it
        if (fn_vkDestroySurfaceKHR && m_VkSurface) {
            fn_vkDestroySurfaceKHR(m_PlVkInstance->instance, m_VkSurface, nullptr);
        }

        pl_vk_inst_destroy(&m_PlVkInstance);
    }

    // m_Log must always be the last object destroyed
    pl_log_destroy(&m_Log);
}

bool PlVkRenderer::chooseVulkanDevice(PDECODER_PARAMETERS params, bool hdrOutputRequired)
{
    uint32_t physicalDeviceCount = 0;
    fn_vkEnumeratePhysicalDevices(m_PlVkInstance->instance, &physicalDeviceCount, nullptr);
    std::vector<VkPhysicalDevice> physicalDevices(physicalDeviceCount);
    fn_vkEnumeratePhysicalDevices(m_PlVkInstance->instance, &physicalDeviceCount, physicalDevices.data());

    std::set<uint32_t> devicesTried;
    VkPhysicalDeviceProperties deviceProps;

    if (physicalDeviceCount == 0) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "No Vulkan devices found!");
        m_InitFailureReason = InitFailureReason::NoSoftwareSupport;
        return false;
    }

    // First, try the first device in the list to support device selection layers
    // that put the user's preferred GPU in the first slot.
    fn_vkGetPhysicalDeviceProperties(physicalDevices[0], &deviceProps);
    if (tryInitializeDevice(physicalDevices[0], &deviceProps, params, hdrOutputRequired)) {
        return true;
    }
    devicesTried.emplace(0);

    // Next, we'll try to match an integrated GPU, since we want to minimize
    // power consumption and inter-GPU copies.
    for (uint32_t i = 0; i < physicalDeviceCount; i++) {
        // Skip devices we've already tried
        if (devicesTried.find(i) != devicesTried.end()) {
            continue;
        }

        VkPhysicalDeviceProperties deviceProps;
        fn_vkGetPhysicalDeviceProperties(physicalDevices[i], &deviceProps);
        if (deviceProps.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU) {
            if (tryInitializeDevice(physicalDevices[i], &deviceProps, params, hdrOutputRequired)) {
                return true;
            }
            devicesTried.emplace(i);
        }
    }

    // Next, we'll try to match a discrete GPU.
    for (uint32_t i = 0; i < physicalDeviceCount; i++) {
        // Skip devices we've already tried
        if (devicesTried.find(i) != devicesTried.end()) {
            continue;
        }

        VkPhysicalDeviceProperties deviceProps;
        fn_vkGetPhysicalDeviceProperties(physicalDevices[i], &deviceProps);
        if (deviceProps.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) {
            if (tryInitializeDevice(physicalDevices[i], &deviceProps, params, hdrOutputRequired)) {
                return true;
            }
            devicesTried.emplace(i);
        }
    }

    // Finally, we'll try matching any non-software device.
    for (uint32_t i = 0; i < physicalDeviceCount; i++) {
        // Skip devices we've already tried
        if (devicesTried.find(i) != devicesTried.end()) {
            continue;
        }

        VkPhysicalDeviceProperties deviceProps;
        fn_vkGetPhysicalDeviceProperties(physicalDevices[i], &deviceProps);
        if (tryInitializeDevice(physicalDevices[i], &deviceProps, params, hdrOutputRequired)) {
            return true;
        }
        devicesTried.emplace(i);
    }

    SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                 "No suitable %sVulkan devices found!",
                 hdrOutputRequired ? "HDR-capable " : "");
    return false;
}

bool PlVkRenderer::tryInitializeDevice(VkPhysicalDevice device, VkPhysicalDeviceProperties* deviceProps,
                                       PDECODER_PARAMETERS decoderParams, bool hdrOutputRequired)
{
    // Check the Vulkan API version first to ensure it meets libplacebo's minimum
    if (deviceProps->apiVersion < PL_VK_MIN_VERSION) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "Vulkan device '%s' does not meet minimum Vulkan version",
                    deviceProps->deviceName);
        return false;
    }

    // If we're acting as the decoder backend, we need a physical device with Vulkan video support
    if (m_HwDeviceType == AV_HWDEVICE_TYPE_VULKAN) {
        const char* videoDecodeExtension;

        if (decoderParams->videoFormat & VIDEO_FORMAT_MASK_H264) {
            videoDecodeExtension = VK_KHR_VIDEO_DECODE_H264_EXTENSION_NAME;
        }
        else if (decoderParams->videoFormat & VIDEO_FORMAT_MASK_H265) {
            videoDecodeExtension = VK_KHR_VIDEO_DECODE_H265_EXTENSION_NAME;
        }
        else if (decoderParams->videoFormat & VIDEO_FORMAT_MASK_AV1) {
            // FFmpeg 6.1 implemented an early Mesa extension for Vulkan AV1 decoding.
            // FFmpeg 7.0 replaced that implementation with one based on the official extension.
#if LIBAVCODEC_VERSION_MAJOR >= 61
            videoDecodeExtension = VK_KHR_VIDEO_DECODE_AV1_EXTENSION_NAME;
#else
            videoDecodeExtension = "VK_MESA_video_decode_av1";
#endif
        }
        else {
            SDL_assert(false);
            return false;
        }

        if (!isExtensionSupportedByPhysicalDevice(device, videoDecodeExtension)) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "Vulkan device '%s' does not support %s",
                        deviceProps->deviceName,
                        videoDecodeExtension);
            return false;
        }

#ifdef Q_OS_WIN32
        // Intel's Windows drivers seem to have interoperability issues as of FFmpeg 7.0.1
        // when using Vulkan Video decoding. Since they also expose HEVC REXT profiles using
        // D3D11VA, let's reject them here so we can select a different Vulkan device or
        // just allow D3D11VA to take over.
        if (deviceProps->vendorID == 0x8086 && !qEnvironmentVariableIntValue("PLVK_ALLOW_INTEL")) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "Skipping Intel GPU for Vulkan Video due to broken drivers");
            return false;
        }
#endif
    }

    if (!isSurfacePresentationSupportedByPhysicalDevice(device)) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "Vulkan device '%s' does not support presenting on window surface",
                    deviceProps->deviceName);
        return false;
    }

    if (hdrOutputRequired && !isColorSpaceSupportedByPhysicalDevice(device, VK_COLOR_SPACE_HDR10_ST2084_EXT)) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "Vulkan device '%s' does not support HDR10 (ST.2084 PQ)",
                    deviceProps->deviceName);
        return false;
    }

    // Avoid software GPUs
    if (deviceProps->deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU && qgetenv("PLVK_ALLOW_SOFTWARE") != "1") {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "Vulkan device '%s' is a (probably slow) software renderer. Set PLVK_ALLOW_SOFTWARE=1 to allow using this device.",
                    deviceProps->deviceName);
        return false;
    }

    pl_vulkan_params vkParams = pl_vulkan_default_params;
    vkParams.instance = m_PlVkInstance->instance;
    vkParams.get_proc_addr = m_PlVkInstance->get_proc_addr;
    vkParams.surface = m_VkSurface;
    vkParams.device = device;

    if (m_HwDeviceType == AV_HWDEVICE_TYPE_VULKAN) {
#if LIBAVUTIL_VERSION_INT >= AV_VERSION_INT(60, 26, 100)
        vkParams.opt_extensions = av_vk_get_optional_device_extensions(&vkParams.num_opt_extensions);
#else
        vkParams.opt_extensions = k_OptionalDeviceExtensions;
        vkParams.num_opt_extensions = SDL_arraysize(k_OptionalDeviceExtensions);
#endif
        vkParams.extra_queues = VK_QUEUE_FLAG_BITS_MAX_ENUM;
    }

#if LIBAVUTIL_VERSION_INT >= AV_VERSION_INT(60, 31, 101) && defined(VK_KHR_internally_synchronized_queues)
    // libplacebo needs explicit opt-in to use internally synchronized queues, since
    // it requires cooperation with the app (ex: using vkGetDeviceQueue2). We know
    // FFmpeg 9.0+ always wants internally synchronized queues if available, so we
    // will turn it on when supported by the physical device.
    if (isExtensionSupportedByPhysicalDevice(device, "VK_KHR_internally_synchronized_queues")) {
        bool internallySynchronizedQueues;
        if (!Utils::getEnvironmentVariableOverride("PLVK_INT_SYNC_QUEUES", &internallySynchronizedQueues)) {
#if LIBAVUTIL_VERSION_MAJOR < 62
            // The Gamescope WSI layer currently breaks apps using internally synchronized queues
            // (failing to use vkGetDeviceQueue2), so we disable this feature when the Gamescope
            // WSI layer is enabled. See gamescope#2261 for details.
            internallySynchronizedQueues = (qEnvironmentVariableIntValue("ENABLE_GAMESCOPE_WSI") == 0 ||
                                            qEnvironmentVariableIntValue("DISABLE_GAMESCOPE_WSI") == 1);
#else
            // We have no choice but to enable it since the queue locking callbacks are gone
            internallySynchronizedQueues = true;
#endif
        }

        static VkPhysicalDeviceInternallySynchronizedQueuesFeaturesKHR featInternalSyncQueues = {
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_INTERNALLY_SYNCHRONIZED_QUEUES_FEATURES_KHR,
            nullptr,
            internallySynchronizedQueues,
        };

        static const VkPhysicalDeviceFeatures2 features = {
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,
            (void*)&featInternalSyncQueues,
        };

        vkParams.features = &features;
    }
#endif

    {
        // Don't let Qt take DRM master from us during pl_vulkan_create()
        DrmMasterLocker locker;

        m_Vulkan = pl_vulkan_create(m_Log, &vkParams);
    }

#if LIBAVUTIL_VERSION_INT >= AV_VERSION_INT(60, 26, 100)
    av_free((void*)vkParams.opt_extensions);
#endif

    if (m_Vulkan == nullptr) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "pl_vulkan_create() failed for '%s'",
                     deviceProps->deviceName);
        return false;
    }

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "Vulkan rendering device chosen: %s",
                deviceProps->deviceName);
    m_IsDiscreteGPU = deviceProps->deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU;
    return true;
}

bool PlVkRenderer::isExtensionSupportedByPhysicalDevice(VkPhysicalDevice device, const char *extensionName)
{
    uint32_t extensionCount = 0;
    fn_vkEnumerateDeviceExtensionProperties(device, nullptr, &extensionCount, nullptr);
    std::vector<VkExtensionProperties> extensions(extensionCount);
    fn_vkEnumerateDeviceExtensionProperties(device, nullptr, &extensionCount, extensions.data());

    for (const VkExtensionProperties& extension : extensions) {
        if (strcmp(extension.extensionName, extensionName) == 0) {
            return true;
        }
    }

    return false;
}

#define POPULATE_FUNCTION(name) \
    fn_##name = (PFN_##name)m_PlVkInstance->get_proc_addr(m_PlVkInstance->instance, #name); \
    if (fn_##name == nullptr) { \
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, \
                     "Missing required Vulkan function: " #name); \
        return false; \
    }

bool PlVkRenderer::initialize(PDECODER_PARAMETERS params)
{
    m_Window = params->window;
    m_MaxVideoFps = params->frameRate;

    unsigned int instanceExtensionCount = 0;
    if (!SDL_Vulkan_GetInstanceExtensions(params->window, &instanceExtensionCount, nullptr)) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "SDL_Vulkan_GetInstanceExtensions() #1 failed: %s",
                     SDL_GetError());
        m_InitFailureReason = InitFailureReason::NoSoftwareSupport;
        return false;
    }

    std::vector<const char*> instanceExtensions(instanceExtensionCount);
    if (!SDL_Vulkan_GetInstanceExtensions(params->window, &instanceExtensionCount, instanceExtensions.data())) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "SDL_Vulkan_GetInstanceExtensions() #2 failed: %s",
                     SDL_GetError());
        m_InitFailureReason = InitFailureReason::NoSoftwareSupport;
        return false;
    }

    pl_vk_inst_params vkInstParams = pl_vk_inst_default_params;
    {
        vkInstParams.debug_extra = !!qEnvironmentVariableIntValue("PLVK_DEBUG_EXTRA");
        vkInstParams.debug = vkInstParams.debug_extra || !!qEnvironmentVariableIntValue("PLVK_DEBUG");
    }
    vkInstParams.get_proc_addr = (PFN_vkGetInstanceProcAddr)SDL_Vulkan_GetVkGetInstanceProcAddr();
    vkInstParams.extensions = instanceExtensions.data();
    vkInstParams.num_extensions = (int)instanceExtensions.size();
    m_PlVkInstance = pl_vk_inst_create(m_Log, &vkInstParams);
    if (m_PlVkInstance == nullptr) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "pl_vk_inst_create() failed");
        m_InitFailureReason = InitFailureReason::NoSoftwareSupport;
        return false;
    }

    // Lookup all Vulkan functions we require
    POPULATE_FUNCTION(vkDestroySurfaceKHR);
    POPULATE_FUNCTION(vkGetPhysicalDeviceQueueFamilyProperties2);
    POPULATE_FUNCTION(vkGetPhysicalDeviceSurfacePresentModesKHR);
    POPULATE_FUNCTION(vkGetPhysicalDeviceSurfaceFormatsKHR);
    POPULATE_FUNCTION(vkEnumeratePhysicalDevices);
    POPULATE_FUNCTION(vkGetPhysicalDeviceProperties);
    POPULATE_FUNCTION(vkGetPhysicalDeviceSurfaceSupportKHR);
    POPULATE_FUNCTION(vkEnumerateDeviceExtensionProperties);

    {
        // Don't let Qt take DRM master from us during SDL_Vulkan_CreateSurface()
        DrmMasterLocker locker;

        if (!SDL_Vulkan_CreateSurface(params->window, m_PlVkInstance->instance, &m_VkSurface)) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "SDL_Vulkan_CreateSurface() failed: %s",
                         SDL_GetError());
            m_InitFailureReason = InitFailureReason::NoSoftwareSupport;
            return false;
        }
    }

    // Enumerate physical devices and choose one that is suitable for our needs.
    //
    // For HDR streaming, we try to find an HDR-capable Vulkan device first then
    // try another search without the HDR requirement if the first attempt fails.
    if (!chooseVulkanDevice(params, params->videoFormat & VIDEO_FORMAT_MASK_10BIT) &&
        (!(params->videoFormat & VIDEO_FORMAT_MASK_10BIT) || !chooseVulkanDevice(params, false))) {
        return false;
    }

    if (params->enableVsync) {
        // FIFO mode improves frame pacing compared with Mailbox, especially for
        // platforms like X11 that lack a VSyncSource implementation for Pacer.
        m_VkPresentMode = VK_PRESENT_MODE_FIFO_KHR;
    }
    else {
        // We want immediate mode for V-Sync disabled if possible
        if (isPresentModeSupportedByPhysicalDevice(m_Vulkan->phys_device, VK_PRESENT_MODE_IMMEDIATE_KHR)) {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "Using Immediate present mode with V-Sync disabled");
            m_VkPresentMode = VK_PRESENT_MODE_IMMEDIATE_KHR;
        }
        else {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "Immediate present mode is not supported by the Vulkan driver. Latency may be higher than normal with V-Sync disabled.");

            // FIFO Relaxed can tear if the frame is running late
            if (isPresentModeSupportedByPhysicalDevice(m_Vulkan->phys_device, VK_PRESENT_MODE_FIFO_RELAXED_KHR)) {
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "Using FIFO Relaxed present mode with V-Sync disabled");
                m_VkPresentMode = VK_PRESENT_MODE_FIFO_RELAXED_KHR;
            }
            // Mailbox at least provides non-blocking behavior
            else if (isPresentModeSupportedByPhysicalDevice(m_Vulkan->phys_device, VK_PRESENT_MODE_MAILBOX_KHR)) {
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "Using Mailbox present mode with V-Sync disabled");
                m_VkPresentMode = VK_PRESENT_MODE_MAILBOX_KHR;
            }
            // FIFO is always supported
            else {
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "Using FIFO present mode with V-Sync disabled");
                m_VkPresentMode = VK_PRESENT_MODE_FIFO_KHR;
            }
        }
    }

    // Start with a swapchain that is double-buffered for lowest display latency
    if (!createSwapchain(1)) {
        return false;
    }

    m_Renderer = pl_renderer_create(m_Log, m_Vulkan->gpu);
    if (m_Renderer == nullptr) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "pl_renderer_create() failed");
        return false;
    }

#ifdef PLVK_USE_EARLY_RENDER_TO_WAIT
    SDL_Surface *emptySurface = SDL_CreateRGBSurfaceWithFormat(0, 1, 1, 0, SDL_PIXELFORMAT_ARGB8888);
    if (emptySurface == nullptr) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "SDL_CreateRGBSurfaceWithFormat() failed: %s", SDL_GetError());
        return false;
    }

    // emptySurface is owned now by the overlay upload code (even on failure)
    if (!createOverlay(&m_EmptyOverlay, emptySurface)) {
        return false;
    }

    m_EmptyOverlayPart.src = { 0.0f, 0.0f, 1.0f, 1.0f };
    m_EmptyOverlayPart.dst = { 0.0f, 0.0f, 1.0f, 1.0f };
    m_EmptyOverlay.num_parts = 1;
    m_EmptyOverlay.parts = &m_EmptyOverlayPart;
#endif

    // We only need an hwaccel device context if we're going to act as the backend renderer too
    if (m_HwDeviceType == AV_HWDEVICE_TYPE_VULKAN) {
        m_HwDeviceCtx = av_hwdevice_ctx_alloc(AV_HWDEVICE_TYPE_VULKAN);
        if (m_HwDeviceCtx == nullptr) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "av_hwdevice_ctx_alloc(AV_HWDEVICE_TYPE_VULKAN) failed");
            return false;
        }

        auto hwDeviceContext = ((AVHWDeviceContext *)m_HwDeviceCtx->data);
        hwDeviceContext->user_opaque = this; // Used by lockQueue()/unlockQueue()

        auto vkDeviceContext = (AVVulkanDeviceContext*)((AVHWDeviceContext *)m_HwDeviceCtx->data)->hwctx;
        vkDeviceContext->get_proc_addr = m_PlVkInstance->get_proc_addr;
        vkDeviceContext->inst = m_PlVkInstance->instance;
        vkDeviceContext->phys_dev = m_Vulkan->phys_device;
        vkDeviceContext->act_dev = m_Vulkan->device;
        vkDeviceContext->device_features = *m_Vulkan->features;
        vkDeviceContext->enabled_inst_extensions = m_PlVkInstance->extensions;
        vkDeviceContext->nb_enabled_inst_extensions = m_PlVkInstance->num_extensions;
        vkDeviceContext->enabled_dev_extensions = m_Vulkan->extensions;
        vkDeviceContext->nb_enabled_dev_extensions = m_Vulkan->num_extensions;
#if LIBAVUTIL_VERSION_INT > AV_VERSION_INT(58, 9, 100) && LIBAVUTIL_VERSION_MAJOR < 62
        vkDeviceContext->lock_queue = lockQueue;
        vkDeviceContext->unlock_queue = unlockQueue;
#endif

        // Populate the device queues for decoding this video format
        if (!populateQueues(params->videoFormat)) {
            return false;
        }

        int err = av_hwdevice_ctx_init(m_HwDeviceCtx);
        if (err < 0) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "av_hwdevice_ctx_init() failed: %d",
                         err);
            return false;
        }
    }
    else if (m_HwDeviceType != AV_HWDEVICE_TYPE_NONE) {
        int err = av_hwdevice_ctx_create(&m_HwDeviceCtx,
                                         m_HwDeviceType,
                                         nullptr,
                                         nullptr,
                                         0);
        if (err < 0) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "av_hwdevice_ctx_create() failed: %d",
                         err);
            return false;
        }
    }

#ifdef Q_OS_DARWIN
    m_MetalTextureFactory = std::make_unique<MetalVulkanTextureFactory>(m_Vulkan);

    // Set an initial wide colorspace hint to ensure that MoltenVK sets wantsExtendedDynamicRangeContent
    // before we request the first drawable. If we don't do this, our Metal layer ends up stuck in SDR
    // mode even if we later change the colorspace to VK_COLOR_SPACE_HDR10_ST2084_EXT.
    if (params->videoFormat & VIDEO_FORMAT_MASK_10BIT) {
        pl_color_space wideColorspace = {};
        wideColorspace.primaries = PL_COLOR_PRIM_BT_709;
        wideColorspace.transfer = PL_COLOR_TRC_SCRGB;
        pl_swapchain_colorspace_hint(m_Swapchain, &wideColorspace);
    }
#endif

    // Video Super Resolution via the Shader MWSR in Auto or when it is selected, otherwise FSR1
    // https://gist.github.com/agyild/82219c545228d70c5604f865ce0b0ce5
    if (m_VideoEnhancement->isVideoEnhancementEnabled()) {

        // MWSR: one text for SDR and HDR, each hook told by its parameters which one it draws
        // Auto runs its Quality mode on a dGPU and its Performance mode otherwise
        const StreamingPreferences::SuperResolutionMode srMode = StreamingPreferences::get()->superResolutionMode;
        const bool isMWSR = srMode == StreamingPreferences::SRM_00 || srMode == StreamingPreferences::SRM_03 ||
                            srMode == StreamingPreferences::SRM_04;
        const bool isYUV444 = (params->videoFormat & VIDEO_FORMAT_MASK_YUV444) != 0;
        m_MwsrQuality = srMode == StreamingPreferences::SRM_04 || (srMode == StreamingPreferences::SRM_00 && m_IsDiscreteGPU);

        // FSR1 (SDR)
        // The shader has been customized to set the sharpening at 0.75
        std::string FsrShader = loadGLSL(isMWSR ? ":/enhancer/mwsr-up.hook" : ":/enhancer/FSR1.glsl");
        m_FsrHook = pl_mpv_user_shader_parse(m_Vulkan->gpu, FsrShader.c_str(), FsrShader.size());
        if (isMWSR) {
            setMwsrParameters(m_FsrHook, false, isYUV444, m_MwsrQuality);
        }
        m_RenderParams.hooks     = &m_FsrHook;
        m_RenderParams.num_hooks = m_FsrHook ? 1 : 0;

        // FSR1 (HDR)
        // The shader has been customized to set the sharpening at 0.75 and PQ at true for HDR.
        // Only a 10-bit stream can carry PQ frames, so for anything else the SDR hook is reused
        // rather than parsing and allocating GPU resources for a second identical copy of it.
        if (params->videoFormat & VIDEO_FORMAT_MASK_10BIT) {
            std::string FsrShaderHDR = isMWSR ? FsrShader : loadGLSL(":/enhancer/FSR1_HDR.glsl");
            m_FsrHookHDR = pl_mpv_user_shader_parse(m_Vulkan->gpu, FsrShaderHDR.c_str(), FsrShaderHDR.size());
            if (isMWSR) {
                setMwsrParameters(m_FsrHookHDR, true, isYUV444, m_MwsrQuality);
            }
            m_RenderParamsHDR.hooks     = &m_FsrHookHDR;
            m_RenderParamsHDR.num_hooks = m_FsrHookHDR ? 1 : 0;
        }
        else {
            m_RenderParamsHDR.hooks     = &m_FsrHook;
            m_RenderParamsHDR.num_hooks = m_FsrHook ? 1 : 0;
        }

        // MWSR is drawn in one pass straight from the decoder's planes whenever the frame allows it
        // (renderMwsrPlanes), the hook above being kept for the other frames
        if (isMWSR) {
            m_MwsrPlanesShader = loadGLSL(":/enhancer/mwsr-up-planes.glsl");
            // The Quality mode's pass after it, without which the hook draws every frame
            if (m_MwsrQuality) {
                m_MwsrSharpenShader = loadGLSL(":/enhancer/mwsr-sharpen-planes.glsl");
                if (m_MwsrSharpenShader.empty()) {
                    m_MwsrPlanesShader.clear();
                }
            }
            if (!m_MwsrPlanesShader.empty()) {
                m_MwsrDispatch = pl_dispatch_create(m_Log, m_Vulkan->gpu);
            }
            m_MwsrYUV444 = isYUV444;
        }

        if (m_RenderParams.num_hooks == 0 || m_RenderParamsHDR.num_hooks == 0) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "Failed to parse the %s shader. Video enhancement is disabled for this session.",
                         isMWSR ? "MWSR" : "FSR1");
            m_VideoEnhancement->enableVideoEnhancement(false);
        }
        else {
            int drawableWidth, drawableHeight;
            SDL_Vulkan_GetDrawableSize(m_Window, &drawableWidth, &drawableHeight);
            m_VideoEnhancement->setRatio(static_cast<float>(drawableHeight) / static_cast<float>(params->height));

            m_VideoEnhancement->setAlgo(!isMWSR ? "Shader FSR1" :
                                        m_MwsrQuality ? "Shader MWSR Quality" : "Shader MWSR Performance");
        }
    }

    return true;
}

/**
 * \brief Load a GLSL shader file from the given path.
 *
 * Reads the file content and returns it as a string. Logs an error if the file cannot be opened.
 *
 * \param const QString& path Path to the GLSL shader file
 * \return std::string File content as a string, or an empty string on failure
 */
std::string PlVkRenderer::loadGLSL(const QString& path)
{
    QFile file(path);

    if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "Cannot open GLSL file: %s", path.toUtf8().constData());
        return {};
    }

    QByteArray data = file.readAll();
    file.close();

    return std::string(data.constData(), data.size());
}

// MWSR in one pass: the kernel reads the decoder's luma and chroma planes, turns each read into RGB
// and writes the target itself, through the same colour mapping as pl_render_image. This replaces
// the three passes of the hook (the RGB picture at the stream's size, the hook, the output).
// Returns false, for pl_render_image to draw the frame, unless the frame is a two-plane YCbCr one
// (the hardware decoders' NV12 and P010) drawn larger on both axes, as the hook's //!WHEN asks.
bool PlVkRenderer::renderMwsrPlanes(const AVFrame* frame, const pl_frame* image, const pl_frame* target)
{
    if (m_MwsrDispatch == nullptr || m_MwsrPlanesShader.empty() ||
            image->num_planes != 2 || target->num_planes != 1 || image->repr.dovi != nullptr ||
            image->planes[0].flipped || image->planes[1].flipped || target->planes[0].flipped) {
        return false;
    }

    // Y, then Cb and Cr
    const pl_plane& luma = image->planes[0];
    const pl_plane& chroma = image->planes[1];
    if (luma.components != 1 || luma.component_mapping[0] != 0 ||
            chroma.components != 2 || chroma.component_mapping[0] != 1 || chroma.component_mapping[1] != 2) {
        return false;
    }
    switch (image->repr.sys) {
    case PL_COLOR_SYSTEM_BT_601:
    case PL_COLOR_SYSTEM_BT_709:
    case PL_COLOR_SYSTEM_SMPTE_240M:
    case PL_COLOR_SYSTEM_BT_2020_NC:
        break;
    default:
        return false;
    }
    pl_tex lumaTex = luma.texture;
    pl_tex chromaTex = chroma.texture;
    pl_tex fbo = target->planes[0].texture;
    if (!lumaTex->params.sampleable || !chromaTex->params.sampleable || !fbo->params.renderable ||
            !(lumaTex->params.format->caps & PL_FMT_CAP_LINEAR) || !(chromaTex->params.format->caps & PL_FMT_CAP_LINEAR)) {
        return false;
    }

    const float srcW = image->crop.x1 - image->crop.x0;
    const float srcH = image->crop.y1 - image->crop.y0;
    const float dstW = target->crop.x1 - target->crop.x0;
    const float dstH = target->crop.y1 - target->crop.y0;
    if (srcW <= 0 || srcH <= 0 || !(dstW > srcW && dstH > srcH)) {
        return false;
    }

    // The YCbCr to RGB transform, the bit depth folded in (P010 holds 10 bits at the top of 16)
    pl_color_repr repr = image->repr;
    const float bitScale = pl_color_repr_normalize(&repr);
    const pl_transform3x3 yuvToRgb = pl_color_repr_decode(&repr, nullptr);

    // The values mwsr-up-planes.glsl reads, in luma texture coordinates
    const float lw = lumaTex->params.w, lh = lumaTex->params.h;
    const float cw = chromaTex->params.w, ch = chromaTex->params.h;
    float yuv[3][3], yuvc[3];
    for (int i = 0; i < 3; i++) {
        for (int j = 0; j < 3; j++) {
            yuv[i][j] = yuvToRgb.mat.m[i][j] * bitScale;
        }
        yuvc[i] = yuvToRgb.c[i];
    }
    const float pt[2] = { 1.0f / lw, 1.0f / lh };
    const float dims[2] = { lw, lh };
    const float ymin[2] = { (image->crop.x0 + 0.5f) / lw, (image->crop.y0 + 0.5f) / lh };
    const float ymax[2] = { (image->crop.x1 - 0.5f) / lw, (image->crop.y1 - 0.5f) / lh };
    const float cmin[2] = { image->crop.x0 / lw + 0.5f / cw, image->crop.y0 / lh + 0.5f / ch };
    const float cmax[2] = { image->crop.x1 / lw - 0.5f / cw, image->crop.y1 / lh - 0.5f / ch };
    const float coff[2] = { -chroma.shift_x / lw, -chroma.shift_y / lh };
    const float scale[2] = { dstW / srcW, dstH / srcH };
    const float src0[2] = { image->crop.x0, image->crop.y0 };

    pl_rect2d rect;
    rect.x0 = (int)lroundf(target->crop.x0);
    rect.y0 = (int)lroundf(target->crop.y0);
    rect.x1 = (int)lroundf(target->crop.x1);
    rect.y1 = (int)lroundf(target->crop.y1);
    const float dst0[2] = { (float)rect.x0, (float)rect.y0 };

    pl_shader_desc descs[2] = {};
    descs[0].desc.name = "mwsr_luma";
    descs[0].desc.type = PL_DESC_SAMPLED_TEX;
    descs[0].binding.object = lumaTex;
    descs[0].binding.address_mode = PL_TEX_ADDRESS_CLAMP;
    descs[0].binding.sample_mode = PL_TEX_SAMPLE_LINEAR;
    descs[1] = descs[0];
    descs[1].desc.name = "mwsr_chroma";
    descs[1].binding.object = chromaTex;

    pl_shader_var vars[14] = {};
    int numVars = 0;
    auto addVar = [&](pl_var var, const void* data) {
        vars[numVars].var = var;
        vars[numVars].data = data;
        numVars++;
    };
    addVar(pl_var_vec3("mwsr_yuv0"), yuv[0]);
    addVar(pl_var_vec3("mwsr_yuv1"), yuv[1]);
    addVar(pl_var_vec3("mwsr_yuv2"), yuv[2]);
    addVar(pl_var_vec3("mwsr_yuvc"), yuvc);
    addVar(pl_var_vec2("mwsr_pt"), pt);
    addVar(pl_var_vec2("mwsr_dims"), dims);
    addVar(pl_var_vec2("mwsr_ymin"), ymin);
    addVar(pl_var_vec2("mwsr_ymax"), ymax);
    addVar(pl_var_vec2("mwsr_cmin"), cmin);
    addVar(pl_var_vec2("mwsr_cmax"), cmax);
    addVar(pl_var_vec2("mwsr_coff"), coff);
    addVar(pl_var_vec2("mwsr_scale"), scale);
    addVar(pl_var_vec2("mwsr_src0"), src0);
    addVar(pl_var_vec2("mwsr_dst0"), dst0);

    const bool hdr = frame->color_trc == AVCOL_TRC_SMPTE2084;
    const std::string header = std::string("#define MWSR_HDR ") + (hdr ? "1" : "0") +
                               "\n#define MWSR_CHROMA444 " + (m_MwsrYUV444 ? "1" : "0") +
                               "\n#define MWSR_QUALITY " + (m_MwsrQuality ? "1" : "0") + "\n" + m_MwsrPlanesShader;

    // The quality mode's sharpening pass, where it has a gain (above 1:1 and below x2, on SDR): the
    // upscale then draws into a texture of the target's size, which the pass reads
    const float gain = m_MwsrQuality ?
                           (float)mwsr::sharpenGain((int)lroundf(srcW), (int)lroundf(srcH),
                                                    (int)lroundf(dstW), (int)lroundf(dstH), true, hdr) : 0.0f;
    pl_tex upscaleTarget = fbo;
    if (gain > 0.0f) {
        pl_fmt format = fbo->params.format;
        if (!(format->caps & PL_FMT_CAP_SAMPLEABLE)) {
            format = pl_find_fmt(m_Vulkan->gpu, PL_FMT_UNORM, 4, 16, 16, (pl_fmt_caps)(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_RENDERABLE));
        }
        pl_tex_params texParams = {};
        texParams.w = fbo->params.w;
        texParams.h = fbo->params.h;
        texParams.format = format;
        texParams.sampleable = true;
        texParams.renderable = true;
        if (format == nullptr || !pl_tex_recreate(m_Vulkan->gpu, &m_MwsrSharpenTex, &texParams)) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "MWSR: no texture for the quality pass, the hook takes over");
            m_MwsrPlanesShader.clear();
            return false;
        }
        upscaleTarget = m_MwsrSharpenTex;
    }

    pl_custom_shader custom = {};
    custom.header = header.c_str();
    custom.description = "MWSR (MoonlightWeb Super Resolution) from the planes";
    custom.body = "color = mwsrPlanes();";
    custom.input = PL_SHADER_SIG_NONE;
    custom.output = PL_SHADER_SIG_COLOR;
    custom.descriptors = descs;
    custom.num_descriptors = 2;
    custom.variables = vars;
    custom.num_variables = numVars;

    pl_dispatch_reset_frame(m_MwsrDispatch);
    pl_shader sh = pl_dispatch_begin(m_MwsrDispatch);
    if (!pl_shader_custom(sh, &custom)) {
        pl_dispatch_abort(m_MwsrDispatch, &sh);
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "MWSR: the one-pass shader was refused, the hook takes over");
        m_MwsrPlanesShader.clear();
        return false;
    }

    // From the picture's colours to the target's, as pl_render_image maps them
    pl_color_space srcColor = image->color;
    pl_color_space dstColor = target->color;
    pl_color_space_infer_map(&srcColor, &dstColor);
    pl_color_map_args mapArgs = {};
    mapArgs.src = srcColor;
    mapArgs.dst = dstColor;
    pl_shader_color_map_ex(sh, &pl_color_map_default_params, &mapArgs);

    // The bars around a picture that does not fill the target, as pl_render_image clears them
    if (rect.x0 > 0 || rect.y0 > 0 || rect.x1 < fbo->params.w || rect.y1 < fbo->params.h) {
        static const float black[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
        pl_frame_clear_rgba(m_Vulkan->gpu, target, black);
    }

    // The decoder's planes are held outside libplacebo until the frame is acquired; pl_render_image()
    // does this itself, a direct dispatch must too (else vk_tex_barrier asserts !held)
    if (image->acquire && !image->acquire(m_Vulkan->gpu, const_cast<pl_frame*>(image))) {
        pl_dispatch_abort(m_MwsrDispatch, &sh);
        return false;
    }
    pl_dispatch_params dispatch = {};
    dispatch.shader = &sh;
    dispatch.target = upscaleTarget;
    dispatch.rect = rect;
    bool dispatched = pl_dispatch_finish(m_MwsrDispatch, &dispatch);
    if (image->release) {
        image->release(m_Vulkan->gpu, const_cast<pl_frame*>(image));
    }
    if (!dispatched) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "MWSR: the one-pass shader failed, the hook takes over");
        m_MwsrPlanesShader.clear();
        return false;
    }

    // Quality mode: the sharpening pass, from the upscaled picture to the target, within the same rect
    if (upscaleTarget != fbo && !renderMwsrSharpen(fbo, rect, gain)) {
        return false;
    }

    if (!m_MwsrPlanesInUse) {
        m_MwsrPlanesInUse = true;
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "MWSR (%s) drawn in one pass from the decoder's planes (%dx%d to %dx%d)%s",
                    m_MwsrQuality ? "Quality" : "Performance", (int)srcW, (int)srcH, (int)dstW, (int)dstH,
                    upscaleTarget != fbo ? ", then its sharpening pass" : "");
    }
    return true;
}

// The quality mode's sharpening pass (mwsr-sharpen-planes.glsl): it reads the picture the upscale
// drew into m_MwsrSharpenTex and draws it into the target's rect, sharpened by the gain
bool PlVkRenderer::renderMwsrSharpen(pl_tex fbo, const pl_rect2d& rect, float gain)
{
    pl_shader_desc desc = {};
    desc.desc.name = "mwsr_up";
    desc.desc.type = PL_DESC_SAMPLED_TEX;
    desc.binding.object = m_MwsrSharpenTex;
    desc.binding.address_mode = PL_TEX_ADDRESS_CLAMP;
    desc.binding.sample_mode = PL_TEX_SAMPLE_NEAREST;

    const float rmin[2] = { (float)rect.x0, (float)rect.y0 };
    const float rmax[2] = { (float)(rect.x1 - 1), (float)(rect.y1 - 1) };
    pl_shader_var vars[3] = {};
    vars[0].var = pl_var_vec2("mwsr_rmin");
    vars[0].data = rmin;
    vars[1].var = pl_var_vec2("mwsr_rmax");
    vars[1].data = rmax;
    vars[2].var = pl_var_float("mwsr_gain");
    vars[2].data = &gain;

    pl_custom_shader custom = {};
    custom.header = m_MwsrSharpenShader.c_str();
    custom.description = "MWSR (MoonlightWeb Super Resolution) quality pass";
    custom.body = "color = mwsrSharpen();";
    custom.input = PL_SHADER_SIG_NONE;
    custom.output = PL_SHADER_SIG_COLOR;
    custom.descriptors = &desc;
    custom.num_descriptors = 1;
    custom.variables = vars;
    custom.num_variables = 3;

    pl_shader sh = pl_dispatch_begin(m_MwsrDispatch);
    if (!pl_shader_custom(sh, &custom)) {
        pl_dispatch_abort(m_MwsrDispatch, &sh);
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "MWSR: the quality pass was refused, the hook takes over");
        m_MwsrPlanesShader.clear();
        return false;
    }

    pl_dispatch_params dispatch = {};
    dispatch.shader = &sh;
    dispatch.target = fbo;
    dispatch.rect = rect;
    if (!pl_dispatch_finish(m_MwsrDispatch, &dispatch)) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "MWSR: the quality pass failed, the hook takes over");
        m_MwsrPlanesShader.clear();
        return false;
    }
    return true;
}

bool PlVkRenderer::createSwapchain(int depth)
{
    pl_swapchain_destroy(&m_Swapchain);

    pl_vulkan_swapchain_params vkSwapchainParams = {};
    vkSwapchainParams.surface = m_VkSurface;
    vkSwapchainParams.present_mode = m_VkPresentMode;
    vkSwapchainParams.swapchain_depth = depth;
#if PL_API_VER >= 338
    vkSwapchainParams.disable_10bit_sdr = true; // Some drivers don't dither 10-bit SDR output correctly
#endif

    {
        // Don't let Qt take DRM master from us during pl_vulkan_create_swapchain()
        DrmMasterLocker locker;

        m_Swapchain = pl_vulkan_create_swapchain(m_Vulkan, &vkSwapchainParams);
        if (m_Swapchain == nullptr) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "pl_vulkan_create_swapchain() failed");
            return false;
        }
    }

    m_SwapchainDepth = depth;
    return true;
}

bool PlVkRenderer::prepareDecoderContext(AVCodecContext *context, AVDictionary **)
{
    if (m_HwDeviceCtx) {
        context->hw_device_ctx = av_buffer_ref(m_HwDeviceCtx);
    }

    if (m_HwDeviceType == AV_HWDEVICE_TYPE_VULKAN) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "Using Vulkan video decoding");
    }
    else {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "Using Vulkan renderer");
    }

    return true;
}

bool PlVkRenderer::mapAvFrameToPlacebo(const AVFrame *frame, pl_frame* mappedFrame)
{
#ifdef Q_OS_DARWIN
    if (frame->format == AV_PIX_FMT_VIDEOTOOLBOX) {
        if (!m_MetalTextureFactory->mapVideoToolboxToPlacebo(frame, mappedFrame)) {
            return false;
        }
    }
    else
#endif
    {
        pl_avframe_params mapParams = {};
        mapParams.frame = frame;
        mapParams.tex = m_Textures;
        if (!pl_map_avframe_ex(m_Vulkan->gpu, mappedFrame, &mapParams)) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "pl_map_avframe_ex() failed");
            return false;
        }
    }

    // libplacebo assumes a minimum luminance value of 0 means the actual value was unknown.
    // Since we assume the host values are correct, we use the PL_COLOR_HDR_BLACK constant to
    // indicate infinite contrast.
    //
    // NB: We also have to check that the AVFrame actually had metadata in the first place,
    // because libplacebo may infer metadata if the frame didn't have any.
    if (av_frame_get_side_data(frame, AV_FRAME_DATA_MASTERING_DISPLAY_METADATA) && !mappedFrame->color.hdr.min_luma) {
        mappedFrame->color.hdr.min_luma = PL_COLOR_HDR_BLACK;
    }

    // HACK: AMF AV1 encoding on the host PC does not set full color range properly in the
    // bitstream data, so libplacebo incorrectly renders the content as limited range.
    //
    // As a workaround, set full range manually in the mapped frame ourselves.
    mappedFrame->repr.levels = PL_COLOR_LEVELS_FULL;

    return true;
}

void PlVkRenderer::unmapAvFrameFromPlacebo(const AVFrame *frame, pl_frame* mappedFrame)
{
#ifdef Q_OS_DARWIN
    if (frame->format == AV_PIX_FMT_VIDEOTOOLBOX) {
        m_MetalTextureFactory->unmapVideoToolboxFromPlacebo(mappedFrame);
    }
    else
#else
    Q_UNUSED(frame)
#endif
    {
        pl_unmap_avframe(m_Vulkan->gpu, mappedFrame);
    }
}

bool PlVkRenderer::populateQueues(int videoFormat)
{
    auto vkDeviceContext = (AVVulkanDeviceContext*)((AVHWDeviceContext *)m_HwDeviceCtx->data)->hwctx;

    uint32_t queueFamilyCount = 0;
    fn_vkGetPhysicalDeviceQueueFamilyProperties2(m_Vulkan->phys_device, &queueFamilyCount, nullptr);

    std::vector<VkQueueFamilyProperties2> queueFamilies(queueFamilyCount);
    std::vector<VkQueueFamilyVideoPropertiesKHR> queueFamilyVideoProps(queueFamilyCount);
    for (uint32_t i = 0; i < queueFamilyCount; i++) {
        queueFamilyVideoProps[i].sType = VK_STRUCTURE_TYPE_QUEUE_FAMILY_VIDEO_PROPERTIES_KHR;
        queueFamilies[i].sType = VK_STRUCTURE_TYPE_QUEUE_FAMILY_PROPERTIES_2;
        queueFamilies[i].pNext = &queueFamilyVideoProps[i];
    }

    fn_vkGetPhysicalDeviceQueueFamilyProperties2(m_Vulkan->phys_device, &queueFamilyCount, queueFamilies.data());

#if LIBAVUTIL_VERSION_INT >= AV_VERSION_INT(59, 34, 100)
    Q_UNUSED(videoFormat);

    uint32_t maxQf = SDL_min(queueFamilyCount, (uint32_t)SDL_arraysize(vkDeviceContext->qf));
    for (uint32_t i = 0; i < maxQf; i++) {
        vkDeviceContext->qf[i].idx = i;
        vkDeviceContext->qf[i].num = queueFamilies[i].queueFamilyProperties.queueCount;
        vkDeviceContext->qf[i].flags = (VkQueueFlagBits)queueFamilies[i].queueFamilyProperties.queueFlags;
        vkDeviceContext->qf[i].video_caps = (VkVideoCodecOperationFlagBitsKHR)queueFamilyVideoProps[i].videoCodecOperations;
    }
    vkDeviceContext->nb_qf = maxQf;
#else
    vkDeviceContext->queue_family_index = m_Vulkan->queue_graphics.index;
    vkDeviceContext->nb_graphics_queues = m_Vulkan->queue_graphics.count;
    vkDeviceContext->queue_family_tx_index = m_Vulkan->queue_transfer.index;
    vkDeviceContext->nb_tx_queues = m_Vulkan->queue_transfer.count;
    vkDeviceContext->queue_family_comp_index = m_Vulkan->queue_compute.index;
    vkDeviceContext->nb_comp_queues = m_Vulkan->queue_compute.count;

    // Select a video decode queue that is capable of decoding our chosen format
    vkDeviceContext->queue_family_decode_index = -1;
    for (uint32_t i = 0; i < queueFamilyCount; i++) {
        if (queueFamilies[i].queueFamilyProperties.queueFlags & VK_QUEUE_VIDEO_DECODE_BIT_KHR) {
            if (videoFormat & VIDEO_FORMAT_MASK_H264) {
                if (queueFamilyVideoProps[i].videoCodecOperations & VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR) {
                    vkDeviceContext->queue_family_decode_index = i;
                    vkDeviceContext->nb_decode_queues = queueFamilies[i].queueFamilyProperties.queueCount;
                    break;
                }
            }
            else if (videoFormat & VIDEO_FORMAT_MASK_H265) {
                if (queueFamilyVideoProps[i].videoCodecOperations & VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR) {
                    vkDeviceContext->queue_family_decode_index = i;
                    vkDeviceContext->nb_decode_queues = queueFamilies[i].queueFamilyProperties.queueCount;
                    break;
                }
            }
            else if (videoFormat & VIDEO_FORMAT_MASK_AV1) {
#if LIBAVCODEC_VERSION_MAJOR >= 61
                // VK_KHR_video_decode_av1 added VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR to check for AV1
                // decoding support on this queue. Since FFmpeg 6.1 used the older Mesa-specific AV1 extension,
                // we'll just assume all video decode queues on this device support AV1 (since we checked that
                // the physical device supports it earlier.
                if (queueFamilyVideoProps[i].videoCodecOperations & VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR)
#endif
                {
                    vkDeviceContext->queue_family_decode_index = i;
                    vkDeviceContext->nb_decode_queues = queueFamilies[i].queueFamilyProperties.queueCount;
                    break;
                }
            }
            else {
                SDL_assert(false);
            }
        }
    }

    if (vkDeviceContext->queue_family_decode_index < 0) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "Unable to find compatible video decode queue!");
        return false;
    }
#endif

    return true;
}

bool PlVkRenderer::isPresentModeSupportedByPhysicalDevice(VkPhysicalDevice device, VkPresentModeKHR presentMode)
{
    uint32_t presentModeCount = 0;
    fn_vkGetPhysicalDeviceSurfacePresentModesKHR(device, m_VkSurface, &presentModeCount, nullptr);

    std::vector<VkPresentModeKHR> presentModes(presentModeCount);
    fn_vkGetPhysicalDeviceSurfacePresentModesKHR(device, m_VkSurface, &presentModeCount, presentModes.data());

    for (uint32_t i = 0; i < presentModeCount; i++) {
        if (presentModes[i] == presentMode) {
            return true;
        }
    }

    return false;
}

bool PlVkRenderer::isColorSpaceSupportedByPhysicalDevice(VkPhysicalDevice device, VkColorSpaceKHR colorSpace)
{
    uint32_t formatCount = 0;
    fn_vkGetPhysicalDeviceSurfaceFormatsKHR(device, m_VkSurface, &formatCount, nullptr);

    std::vector<VkSurfaceFormatKHR> formats(formatCount);
    fn_vkGetPhysicalDeviceSurfaceFormatsKHR(device, m_VkSurface, &formatCount, formats.data());

    for (uint32_t i = 0; i < formatCount; i++) {
        if (formats[i].colorSpace == colorSpace) {
            return true;
        }
    }

    return false;
}

bool PlVkRenderer::isSurfacePresentationSupportedByPhysicalDevice(VkPhysicalDevice device)
{
    uint32_t queueFamilyCount = 0;
    fn_vkGetPhysicalDeviceQueueFamilyProperties2(device, &queueFamilyCount, nullptr);

    for (uint32_t i = 0; i < queueFamilyCount; i++) {
        VkBool32 supported = VK_FALSE;
        if (fn_vkGetPhysicalDeviceSurfaceSupportKHR(device, i, m_VkSurface, &supported) == VK_SUCCESS && supported == VK_TRUE) {
            return true;
        }
    }

    return false;
}

void PlVkRenderer::beginRenderTiming()
{
#ifdef PLVK_USE_DYNAMIC_SWAPCHAIN_DEPTH
    m_RenderStartTime = SDL_GetTicks();
#endif
}

void PlVkRenderer::endRenderTiming()
{
#ifdef PLVK_USE_DYNAMIC_SWAPCHAIN_DEPTH
    // Trigger a switch to triple-buffered mode if our frame presentation time
    // exceeds 110% of the frame interval for half a second of frames.
    if (SDL_GetTicks() - m_RenderStartTime > (1100U / m_MaxVideoFps)) {
        m_DelayedPresents++;
    }
    else if (m_DelayedPresents > 0) {
        m_DelayedPresents--;
    }
#endif
}

void PlVkRenderer::waitToRender()
{
    // Check if the GPU has failed before doing anything else
    if (pl_gpu_is_failed(m_Vulkan->gpu)) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "GPU is in failed state. Recreating renderer.");
        SDL_Event event;
        event.type = SDL_RENDER_DEVICE_RESET;
        SDL_PushEvent(&event);
        return;
    }

    // If a swapchain (re)creation failed, m_Swapchain is NULL. We can't render
    // or resize it, and a device reset has already been requested, so skip this
    // frame and let the main thread recreate the renderer.
    if (m_Swapchain == nullptr) {
        SDL_Event event;
        event.type = SDL_RENDER_DEVICE_RESET;
        SDL_PushEvent(&event);
        return;
    }

#ifndef Q_OS_WIN32
    // With libplacebo's Vulkan backend, all swap_buffers does is wait for queued
    // presents to finish. This happens to be exactly what we want to do here, since
    // it lets us wait to select a queued frame for rendering until we know that we
    // can present without blocking in renderFrame().
    //
    // NB: This seems to cause performance problems with the Windows display stack
    // (particularly on Nvidia) so we will only do this for non-Windows platforms.
    pl_swapchain_swap_buffers(m_Swapchain);
#endif

    // Handle the swapchain being resized
    int vkDrawableW, vkDrawableH;
    SDL_Vulkan_GetDrawableSize(m_Window, &vkDrawableW, &vkDrawableH);
    if (!pl_swapchain_resize(m_Swapchain, &vkDrawableW, &vkDrawableH)) {
        // Swapchain (re)creation can fail if the window is occluded
        return;
    }

    // Get the next swapchain buffer for rendering. If this fails, renderFrame()
    // will try again.
    //
    // NB: After calling this successfully, we *MUST* call pl_swapchain_submit_frame(),
    // hence the implementation of cleanupRenderContext() which does just this in case
    // renderFrame() wasn't called after waitToRender().
    if (pl_swapchain_start_frame(m_Swapchain, &m_SwapchainFrame)) {
        m_HasPendingSwapchainFrame = true;

#ifdef PLVK_USE_EARLY_RENDER_TO_WAIT
        // This is a workaround for MoltenVK which lazily fetches a drawable when the
        // swapchain frame is first modified (rather than in pl_swapchain_start_frame()).
        // By rendering an empty overlay on the swapchain here, we will trigger this wait
        // in the desired context (before we've latched the next frame to present), rather
        // than in the renderFrame() path where delays directly increase video latency.
        pl_frame targetFrame;
        pl_frame_from_swapchain(&targetFrame, &m_SwapchainFrame);
        targetFrame.num_overlays = 1;
        targetFrame.overlays = &m_EmptyOverlay;

        beginRenderTiming();
        if (!pl_render_image(m_Renderer, nullptr, &targetFrame, &pl_render_fast_params)) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "pl_render_image() failed during render wait");
        }
        endRenderTiming();
#endif
    }
}

void PlVkRenderer::cleanupRenderContext()
{
    // We have to submit a pending swapchain frame before shutting down
    // in order to release a mutex that pl_swapchain_start_frame() acquires.
    if (m_HasPendingSwapchainFrame) {
        pl_swapchain_submit_frame(m_Swapchain);
        m_HasPendingSwapchainFrame = false;
    }
}

void PlVkRenderer::renderFrame(AVFrame *frame)
{
    pl_frame mappedFrame, targetFrame;

    // If waitToRender() failed to get the next swapchain frame, skip
    // rendering this frame. It probably means the window is occluded.
    if (!m_HasPendingSwapchainFrame) {
        return;
    }

    if (!mapAvFrameToPlacebo(frame, &mappedFrame)) {
        // Submit the pending swapchain frame so swapchain state stays consistent
        m_HasPendingSwapchainFrame = false;
        if (!pl_swapchain_submit_frame(m_Swapchain)) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "pl_swapchain_submit_frame() failed");
            SDL_Event event;
            event.type = SDL_RENDER_DEVICE_RESET;
            SDL_PushEvent(&event);
        }
        return;
    }

    // Adjust the swapchain if the colorspace of incoming frames has changed
    if (!pl_color_space_equal(&mappedFrame.color, &m_LastColorspace)) {
        m_LastColorspace = mappedFrame.color;
        SDL_assert(pl_color_space_equal(&mappedFrame.color, &m_LastColorspace));

#ifdef Q_OS_DARWIN
        // There is a gamma mismatch on macOS between what libplacebo thinks BT.709
        // should use and what the Metal layer actually displays. Use sRGB for the
        // swapchain when the incoming frames are BT.709 as a workaround.
        if (pl_color_space_equal(&mappedFrame.color, &pl_color_space_bt709)) {
            pl_swapchain_colorspace_hint(m_Swapchain, &pl_color_space_srgb);
        }
        else
#endif
        {
            pl_swapchain_colorspace_hint(m_Swapchain, &mappedFrame.color);
        }
    }

    // Reserve enough space to avoid allocating under the overlay lock
    pl_overlay_part overlayParts[Overlay::OverlayMax] = {};
    std::vector<pl_tex> texturesToDestroy;
    std::vector<pl_overlay> overlays;
    texturesToDestroy.reserve(Overlay::OverlayMax);
    overlays.reserve(Overlay::OverlayMax);

    pl_frame_from_swapchain(&targetFrame, &m_SwapchainFrame);

    // We perform minimal processing under the overlay lock to avoid blocking threads updating the overlay
    SDL_AtomicLock(&m_OverlayLock);
    for (int i = 0; i < Overlay::OverlayMax; i++) {
        // If we have a staging overlay, we need to transfer ownership to us
        if (m_Overlays[i].hasStagingOverlay) {
            if (m_Overlays[i].hasOverlay) {
                texturesToDestroy.push_back(m_Overlays[i].overlay.tex);
            }

            // Copy the overlay fields from the staging area
            m_Overlays[i].overlay = m_Overlays[i].stagingOverlay;

            // We now own the staging overlay
            m_Overlays[i].hasStagingOverlay = false;
            SDL_zero(m_Overlays[i].stagingOverlay);
            m_Overlays[i].hasOverlay = true;
        }

        // If we have an overlay but it's been disabled, free the overlay texture
        if (m_Overlays[i].hasOverlay && !Session::get()->getOverlayManager().isOverlayEnabled((Overlay::OverlayType)i)) {
            texturesToDestroy.push_back(m_Overlays[i].overlay.tex);
            SDL_zero(m_Overlays[i].overlay);
            m_Overlays[i].hasOverlay = false;
        }

        // We have an overlay to draw
        if (m_Overlays[i].hasOverlay) {
            // Position the overlay
            overlayParts[i].src = { 0, 0, (float)m_Overlays[i].overlay.tex->params.w, (float)m_Overlays[i].overlay.tex->params.h };
            if (i == Overlay::OverlayStatusUpdate) {
                // Bottom Left
                overlayParts[i].dst.x0 = 0;
                overlayParts[i].dst.y0 = SDL_max(0, targetFrame.crop.y1 - overlayParts[i].src.y1);
            }
            else if (i == Overlay::OverlayDebug) {
                // Top left
                overlayParts[i].dst.x0 = 0;
                overlayParts[i].dst.y0 = 0;
            }
            overlayParts[i].dst.x1 = overlayParts[i].dst.x0 + overlayParts[i].src.x1;
            overlayParts[i].dst.y1 = overlayParts[i].dst.y0 + overlayParts[i].src.y1;

            m_Overlays[i].overlay.parts = &overlayParts[i];
            m_Overlays[i].overlay.num_parts = 1;

            overlays.push_back(m_Overlays[i].overlay);
        }
    }
    SDL_AtomicUnlock(&m_OverlayLock);

    SDL_Rect src;
    src.x = mappedFrame.crop.x0;
    src.y = mappedFrame.crop.y0;
    src.w = mappedFrame.crop.x1 - mappedFrame.crop.x0;
    src.h = mappedFrame.crop.y1 - mappedFrame.crop.y0;

    SDL_Rect dst;
    dst.x = targetFrame.crop.x0;
    dst.y = targetFrame.crop.y0;
    dst.w = targetFrame.crop.x1 - targetFrame.crop.x0;
    dst.h = targetFrame.crop.y1 - targetFrame.crop.y0;

    // Scale the video to the surface size while preserving the aspect ratio
    StreamUtils::scaleSourceToDestinationSurface(&src, &dst);

    targetFrame.crop.x0 = dst.x;
    targetFrame.crop.y0 = dst.y;
    targetFrame.crop.x1 = dst.x + dst.w;
    targetFrame.crop.y1 = dst.y + dst.h;

#ifndef PLVK_USE_EARLY_RENDER_TO_WAIT
    // For PLVK_USE_EARLY_RENDER_TO_WAIT, we already timed our early render in waitToRender()
    beginRenderTiming();
#endif

    // Render the video image and overlays into the swapchain buffer
    targetFrame.num_overlays = (int)overlays.size();
    targetFrame.overlays = overlays.data();

    pl_render_params renderParams = pl_render_fast_params;
    if (m_VideoEnhancement->isVideoEnhancementEnabled()) {
        // If the frame is HDR, load the Shader with HDR enabled
        renderParams = (frame->color_trc == AVCOL_TRC_SMPTE2084) ? m_RenderParamsHDR : m_RenderParams;
    }

    if (m_VideoEnhancement->isVideoEnhancementEnabled() && renderMwsrPlanes(frame, &mappedFrame, &targetFrame)) {
        // MWSR has drawn the video, only the overlays are left (a NULL image draws them alone)
        if (targetFrame.num_overlays > 0 && !pl_render_image(m_Renderer, nullptr, &targetFrame, &pl_render_fast_params)) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "pl_render_image() failed for the overlays");
        }
    }
    else if (!pl_render_image(m_Renderer, &mappedFrame, &targetFrame, &renderParams)) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "pl_render_image() failed");
        // NB: We must fallthrough to call pl_swapchain_submit_frame()
    }

    // Submit the frame for display and swap buffers
    m_HasPendingSwapchainFrame = false;
    if (!pl_swapchain_submit_frame(m_Swapchain)) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "pl_swapchain_submit_frame() failed");

        // Recreate the renderer
        SDL_Event event;
        event.type = SDL_RENDER_DEVICE_RESET;
        SDL_PushEvent(&event);
        goto UnmapExit;
    }

#ifndef PLVK_USE_EARLY_RENDER_TO_WAIT
    endRenderTiming();
#endif

#ifdef PLVK_USE_DYNAMIC_SWAPCHAIN_DEPTH
    if (m_DelayedPresents == m_MaxVideoFps / 2 && m_SwapchainDepth < 2) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "Switching to triple-buffered swapchain after delayed presentations");
        if (!createSwapchain(2)) {
            // Recreate the renderer
            SDL_Event event;
            event.type = SDL_RENDER_DEVICE_RESET;
            SDL_PushEvent(&event);
            goto UnmapExit;
        }

        // Restore the swapchain's colorspace from the previous swapchain frame
        pl_swapchain_colorspace_hint(m_Swapchain, &targetFrame.color);
    }
#endif

#ifdef Q_OS_WIN32
    // On Windows, we swap buffers here instead of waitToRender()
    // to avoid some performance problems on Nvidia GPUs.
    pl_swapchain_swap_buffers(m_Swapchain);
#endif

UnmapExit:
    // Delete any textures that need to be destroyed
    for (pl_tex& texture : texturesToDestroy) {
        pl_tex_destroy(m_Vulkan->gpu, &texture);
    }

    unmapAvFrameFromPlacebo(frame, &mappedFrame);
}

bool PlVkRenderer::testRenderFrame(AVFrame *frame)
{
#if PL_API_VER < 360
    {
        // Add a check for unrecognized pixel formats on older libplacebo
        // versions which will dereference a null pointer in this case.
        // See #1409 for details.
        pl_frame out;
        pl_frame_from_avframe(&out, frame);
        if (out.num_planes == 0) {
            return false;
        }
    }
#endif

    if (frame->format == AV_PIX_FMT_DRM_PRIME) {
        auto drmFrame = (AVDRMFrameDescriptor*)frame->data[0];

        // This can happen with out-of-tree FFmpeg patches if the V4L2
        // format lacks a mapping to a DRM format.
        if (drmFrame->nb_layers == 0) {
            return false;
        }

        // Current versions of libplacebo only support one plane per layer
        // and will assert if provided a frame that violates this constraint.
        for (int i = 0; i < drmFrame->nb_layers; i++) {
            if (drmFrame->layers[i].nb_planes != 1) {
                return false;
            }
        }
    }

    // Test if the frame can be mapped to libplacebo
    pl_frame mappedFrame;
    if (!mapAvFrameToPlacebo(frame, &mappedFrame)) {
        return false;
    }

    unmapAvFrameFromPlacebo(frame, &mappedFrame);
    return true;
}

// Takes ownership of surface in all cases!
bool PlVkRenderer::createOverlay(pl_overlay* overlay, SDL_Surface* surface)
{
    // Find a compatible texture format
    SDL_assert(surface->format->format == SDL_PIXELFORMAT_ARGB8888);
    pl_fmt texFormat = pl_find_named_fmt(m_Vulkan->gpu, "bgra8");
    if (!texFormat) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "pl_find_named_fmt(bgra8) failed");
        SDL_FreeSurface(surface);
        return false;
    }

    // Create a new texture for this overlay if necessary, otherwise reuse the existing texture.
    // NB: We're guaranteed that the render thread won't be reading this concurrently because
    // we set hasStagingOverlay to false above.
    pl_tex_params texParams = {};
    texParams.w = surface->w;
    texParams.h = surface->h;
    texParams.format = texFormat;
    texParams.sampleable = true;
    texParams.host_writable = true;
    texParams.blit_src = !!(texFormat->caps & PL_FMT_CAP_BLITTABLE);
    texParams.debug_tag = PL_DEBUG_TAG;
    if (!pl_tex_recreate(m_Vulkan->gpu, &overlay->tex, &texParams)) {
        pl_tex_destroy(m_Vulkan->gpu, &overlay->tex);
        SDL_zerop(overlay);
        SDL_FreeSurface(surface);
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "pl_tex_recreate() failed");
        return false;
    }

    // Upload the surface data to the new texture
    SDL_assert(!SDL_MUSTLOCK(surface));
    pl_tex_transfer_params xferParams = {};
    xferParams.tex = overlay->tex;
    xferParams.row_pitch = (size_t)surface->pitch;
    xferParams.ptr = surface->pixels;
    xferParams.callback = overlayUploadComplete;
    xferParams.priv = surface;
    if (!pl_tex_upload(m_Vulkan->gpu, &xferParams)) {
        pl_tex_destroy(m_Vulkan->gpu, &overlay->tex);
        SDL_zerop(overlay);
        SDL_FreeSurface(surface);
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "pl_tex_upload() failed");
        return false;
    }

    // surface is now owned by the texture upload process. It will be freed in overlayUploadComplete()

    // Initialize the rest of the overlay params
    overlay->mode = PL_OVERLAY_NORMAL;
    overlay->coords = PL_OVERLAY_COORDS_DST_FRAME;
    overlay->repr = pl_color_repr_rgb;
    overlay->color = pl_color_space_srgb;
    return true;
}

void PlVkRenderer::notifyOverlayUpdated(Overlay::OverlayType type)
{
    SDL_Surface* newSurface = Session::get()->getOverlayManager().getUpdatedOverlaySurface(type);
    if (newSurface == nullptr && Session::get()->getOverlayManager().isOverlayEnabled(type)) {
        // The overlay is enabled and there is no new surface. Leave the old texture alone.
        return;
    }

    SDL_AtomicLock(&m_OverlayLock);
    // We want to clear the staging overlay flag even if a staging overlay is still present,
    // since this ensures the render thread will not read from a partially initialized pl_tex
    // as we modify or recreate the staging overlay texture outside the overlay lock.
    m_Overlays[type].hasStagingOverlay = false;
    SDL_AtomicUnlock(&m_OverlayLock);

    // If there's no new staging overlay, free the old staging overlay texture.
    // NB: This is safe to do outside the overlay lock because we're guaranteed
    // to not have racing readers/writers if hasStagingOverlay is false.
    if (newSurface == nullptr) {
        pl_tex_destroy(m_Vulkan->gpu, &m_Overlays[type].stagingOverlay.tex);
        SDL_zero(m_Overlays[type].stagingOverlay);
        return;
    }

    // newSurface is now owned by the texture upload process
    if (!createOverlay(&m_Overlays[type].stagingOverlay, newSurface)) {
        return;
    }

    // Make this staging overlay visible to the render thread
    SDL_AtomicLock(&m_OverlayLock);
    SDL_assert(!m_Overlays[type].hasStagingOverlay);
    m_Overlays[type].hasStagingOverlay = true;
    SDL_AtomicUnlock(&m_OverlayLock);
}

bool PlVkRenderer::notifyWindowChanged(PWINDOW_STATE_CHANGE_INFO info)
{
    // We force the reinitialization of FFX API when the Window change
    if (m_VideoEnhancement->isVideoEnhancementEnabled()) {
        return !(info->stateChangeFlags & (WINDOW_STATE_CHANGE_DISPLAY | WINDOW_STATE_CHANGE_SIZE));
    }
    // We can transparently handle size and display changes
    return !(info->stateChangeFlags & ~(WINDOW_STATE_CHANGE_SIZE | WINDOW_STATE_CHANGE_DISPLAY));
}

int PlVkRenderer::getRendererAttributes()
{
    // This renderer supports HDR (including tone mapping to SDR displays)
    return RENDERER_ATTRIBUTE_HDR_SUPPORT;
}

int PlVkRenderer::getDecoderColorspace()
{
    // We rely on libplacebo for color conversion, pick colorspace with the same primaries as sRGB
    return COLORSPACE_REC_709;
}

int PlVkRenderer::getDecoderColorRange()
{
    // Explicitly set the color range to full to fix raised black levels on OLED displays,
    // should also reduce banding artifacts in all situations
    return COLOR_RANGE_FULL;
}

int PlVkRenderer::getDecoderCapabilities()
{
    return CAPABILITY_REFERENCE_FRAME_INVALIDATION_HEVC |
           CAPABILITY_REFERENCE_FRAME_INVALIDATION_AV1;
}

bool PlVkRenderer::isPixelFormatSupported(int videoFormat, AVPixelFormat pixelFormat)
{
    if (m_HwDeviceType == AV_HWDEVICE_TYPE_VULKAN) {
        return pixelFormat == AV_PIX_FMT_VULKAN;
    }
    else if (m_Backend) {
        return m_Backend->isPixelFormatSupported(videoFormat, pixelFormat);
    }
    else {
        if (pixelFormat == AV_PIX_FMT_VULKAN) {
            // Vulkan frames are always supported
            return true;
        }
        else if (videoFormat & VIDEO_FORMAT_MASK_YUV444) {
            if (videoFormat & VIDEO_FORMAT_MASK_10BIT) {
                switch (pixelFormat) {
                case AV_PIX_FMT_P410:
                case AV_PIX_FMT_YUV444P10:
                    return true;
                default:
                    return false;
                }
            }
            else {
                switch (pixelFormat) {
                case AV_PIX_FMT_NV24:
                case AV_PIX_FMT_NV42:
                case AV_PIX_FMT_YUV444P:
                case AV_PIX_FMT_YUVJ444P:
                    return true;
                default:
                    return false;
                }
            }
        }
        else if (videoFormat & VIDEO_FORMAT_MASK_10BIT) {
            switch (pixelFormat) {
            case AV_PIX_FMT_P010:
            case AV_PIX_FMT_YUV420P10:
                return true;
            default:
                return false;
            }
        }
        else {
            switch (pixelFormat) {
            case AV_PIX_FMT_NV12:
            case AV_PIX_FMT_NV21:
            case AV_PIX_FMT_YUV420P:
            case AV_PIX_FMT_YUVJ420P:
                return true;
            default:
                return false;
            }
        }
    }
}

AVPixelFormat PlVkRenderer::getPreferredPixelFormat(int videoFormat)
{
    if (m_Backend) {
        return m_Backend->getPreferredPixelFormat(videoFormat);
    }
    else {
        return AV_PIX_FMT_VULKAN;
    }
}
