#pragma once

#include "ivrrframepresenter.h"
#include "vrrpreparedframe.h"
#include "renderer.h"

#ifdef Q_OS_WIN32
#define VK_USE_PLATFORM_WIN32_KHR
#endif

#include <libplacebo/log.h>
#include <libplacebo/renderer.h>
#include <libplacebo/vulkan.h>
#include <libplacebo/shaders/custom.h>
#ifdef Q_OS_LINUX
#include "ls1vulkan.h"
#endif
#include "overlaycompletion.h"
#include "diagnostics/gputrace.h"
#include "dithergrainhook.h"

#include <array>
#include <atomic>
#include <deque>
#include <mutex>
#include <QMutex>
#include <QWaitCondition>

#ifdef Q_OS_LINUX
#include "vulkantiming.h"
#endif

#if defined(HAVE_PYROWAVE) && defined(Q_OS_LINUX)
#include "streaming/video/pyrowave/pyrowaveplacebo.h"
#endif

#ifdef HAS_WAYLAND
#include "waylandfeedback/wayland.h"
#ifdef Q_OS_LINUX
#include "gamescoperepaint.h"
#endif
#endif

#ifdef Q_OS_DARWIN
class MetalVulkanTextureFactory {
public:
    MetalVulkanTextureFactory(pl_vulkan vulkan);
    ~MetalVulkanTextureFactory();

    bool mapVideoToolboxToPlacebo(const AVFrame *frame, pl_frame* mappedFrame);
    void unmapVideoToolboxFromPlacebo(pl_frame* mappedFrame);

private:
    pl_vulkan m_Vulkan;
    /* CVMetalTextureCacheRef */ void* m_TextureCache = nullptr;
};

// Work around direct-to-display mode sometimes (but not always!) blocking us
// from getting a new drawable while the current one is getting scanned out.
#define PLVK_USE_DYNAMIC_SWAPCHAIN_DEPTH 1

// MoltenVK will block for the next drawable when we render the next frame
// rather than inside pl_swapchain_start_frame(), so we will force it to wait
// by rendering some no-op work right after we get the new swapchain frame.
#define PLVK_USE_EARLY_RENDER_TO_WAIT 1

#endif

class PlVkRenderer : public IFFmpegRenderer, public IVrrFramePresenter {
public:
    QString getCalibrationIdentity() override;
    PlVkRenderer(AVHWDeviceType hwDeviceType = AV_HWDEVICE_TYPE_NONE, IFFmpegRenderer *backendRenderer = nullptr);
    virtual ~PlVkRenderer() override;
    virtual bool initialize(PDECODER_PARAMETERS params) override;
    virtual bool prepareDecoderContext(AVCodecContext* context, AVDictionary** options) override;
    virtual void renderFrame(AVFrame* frame) override;
    virtual uint64_t lastDecodeWaitUs() override { return m_LastDecodeWaitUs; }
    void renderFrameWithCaptureTiming(AVFrame* frame, const CapturePresentObserver& observer) override;
    bool synchronizesBufferedPresentation(bool) const override {
        return m_VkPresentMode == VK_PRESENT_MODE_FIFO_KHR || m_VkPresentMode == VK_PRESENT_MODE_MAILBOX_KHR;
    }
    virtual IVrrFramePresenter* getVrrFramePresenter() override;
    virtual VrrFallbackReason checkSupport() const override;
    virtual bool canLatchAdaptivePresent() const override;
    bool probeNativePresentation(bool allowTearing, bool) override;
    bool supportsUltraLowLatencyVrr() const override { return m_UltraLowLatencyVrr; }
#ifdef Q_OS_LINUX
    static bool supportsUltraLowLatencyOnWindow(SDL_Window* window, int refreshHz, bool hdr);
#endif
    // A VRR display is synchronized only by a native scheduler. On fixed
    // refresh every latching swapchain mode waits for a refresh.
    bool alwaysSynchronizesAdaptivePresent() const override {
        return m_VrrDisplay ? supportsScheduledPresentation() : canLatchAdaptivePresent();
    }
    bool supportsScheduledPresentation() const override;
    VrrCompositorCadence compositorCadence() const override;
    bool waitForFrameAdmission() override;
    void collectCaptureEstimate(VrrPresentFeedback& feedback) override;
    bool canPrepareBeforeFrameAdmission() const override;
    bool keepsNewestQueuedFrame() const override {
        return m_VrrDisplay ? supportsScheduledPresentation() : canLatchAdaptivePresent();
    }
    virtual uint64_t waitForDecode(AVFrame* frame) override;
    std::shared_ptr<VrrPreparedFrame> queueFramePreparation(AVFrame*, uint64_t) override;
    VrrPrepareResult activatePreparedFrame(const std::shared_ptr<VrrPreparedFrame>&,
        AVFrame*, uint64_t, const VrrPresentRequest&) override;
    void stopFramePreparation() override;
    GpuTrace* gpuDiagnosticTrace() override { return m_GpuTrace.get(); }
    virtual VrrPrepareResult prepareFrame(AVFrame* frame,
                                          uint64_t decodeBoundary) override;
    virtual VrrPrepareResult prepareFrame(AVFrame* frame,
                                          uint64_t decodeBoundary,
                                          const VrrPresentRequest& request) override;
    virtual VrrPresentFeedback presentAdaptive(
        const VrrPresentRequest& request) override;
    virtual VrrPresentFeedback cancelFrame() override;
    virtual void setSuspended(bool suspended) override;
    virtual bool restoreFixedPresentation(VrrFallbackReason reason) override;
    virtual bool testRenderFrame(AVFrame* frame) override;
    virtual void waitToRender() override;
    virtual bool supportsDisplayEvents() override;
    virtual void setDisplayEventSink(DisplayEventSink sink) override;
    virtual void cleanupRenderContext() override;
    virtual void notifyOverlayUpdated(Overlay::OverlayType) override;
    virtual bool notifyWindowChanged(PWINDOW_STATE_CHANGE_INFO) override;
    virtual int getRendererAttributes() override;
    virtual int getDecoderColorspace() override;
    virtual int getDecoderColorRange() override;
    virtual int getDecoderCapabilities() override;
    virtual bool isPixelFormatSupported(int videoFormat, enum AVPixelFormat pixelFormat) override;
    virtual AVPixelFormat getPreferredPixelFormat(int videoFormat) override;
    virtual int getOutputBitsPerComponent() const override {
        return m_OutputBitsPerComponent.load(std::memory_order_relaxed);
    }
    virtual const char* getActiveUpscalerName() const override;
    virtual int getVideoOptions() override;
#if defined(HAVE_PYROWAVE) && defined(Q_OS_LINUX)
    IPyroWaveVulkanPool* getPyroWaveVulkanPool() override { return m_PyroWavePool.get(); }
#endif

private:
#ifdef HAS_WAYLAND
    void pollWaylandPresentation(VrrPresentFeedback& feedback);
    std::atomic<bool> m_CaptureOutputChanged{false};
#endif
    static void lockQueue(AVHWDeviceContext *dev_ctx, uint32_t queue_family, uint32_t index);
    static void unlockQueue(AVHWDeviceContext *dev_ctx, uint32_t queue_family, uint32_t index);
    void takeCompletedOverlays();
    static void gpuRenderInfo(void* opaque, const pl_render_info* info);
    bool renderMappedImage(pl_renderer renderer, const pl_frame& source,
                           pl_frame target, const pl_render_params& params);
    pl_render_params renderParamsForFrame(const AVFrame* frame) const;
    void buildHookLists();
    void updateUpscalingNeeded();
    std::unique_ptr<GpuTrace> m_GpuTrace;
    int64_t m_GpuTracePts = -1;
    uint64_t m_GpuTraceOutputUs = 0;

    void beginRenderTiming();
    void endRenderTiming();
    void selectPresentationMode(PDECODER_PARAMETERS params);
    void selectLegacyPresentMode(PDECODER_PARAMETERS params);
    VkPresentModeKHR vsyncPresentMode(bool timestampPacing);
    bool acquirePendingSwapchainFrame(const char* earlyRenderFailureMessage);
    bool acquireVrrSwapchainFrame();
    bool waitForScheduledPresentSlot();
    void recoverFromScheduledPresentationFailure(const char* reason);
    bool submitPendingSwapchainFrame();
    bool submitSwapchainFrame(uint64_t* submissionUs = nullptr);
    void finishVrrRenderTiming();
    bool cancelVrrFrame();
    bool waitForVrrGpuReady(VrrPresentFeedback& feedback);
    void queueRenderDeviceReset();
#ifdef Q_OS_LINUX
    bool ensureVrrSourceRetentionSlot();
    bool vrrSourceFrameBusy(const pl_frame& frame) const;
    void retireCompletedVrrSourceFrames();
    void retainVrrSourceFrame(pl_frame& frame, AVFrame* owner = nullptr);
    void releaseAllVrrSourceFrames();
#endif

    bool createSwapchain(int depth);
    // Creates or refills overlay->tex. Takes m_CommandLock for the upload, so
    // the caller must not hold it. Never call this from a rendering thread.
    bool createOverlay(pl_overlay* overlay, SDL_Surface* surface,
                       uint64_t* completionValue = nullptr);
    bool mapAvFrameToPlacebo(const AVFrame *frame, pl_frame* mappedFrame,
                            pl_tex* textures = nullptr);
    void unmapAvFrameFromPlacebo(const AVFrame *frame, pl_frame* mappedFrame);
    bool populateQueues(int videoFormat);
    bool chooseVulkanDevice(PDECODER_PARAMETERS params, bool hdrOutputRequired);
    bool tryInitializeDevice(VkPhysicalDevice device, VkPhysicalDeviceProperties* deviceProps,
                             PDECODER_PARAMETERS decoderParams, bool hdrOutputRequired);
    bool isExtensionSupportedByPhysicalDevice(VkPhysicalDevice device, const char* extensionName);
    bool isPresentModeSupportedByPhysicalDevice(VkPhysicalDevice device, VkPresentModeKHR presentMode);
    bool isColorSpaceSupportedByPhysicalDevice(VkPhysicalDevice device, VkColorSpaceKHR colorSpace);
    bool isSurfacePresentationSupportedByPhysicalDevice(VkPhysicalDevice device);

    // The backend renderer if we're frontend-only
    IFFmpegRenderer* m_Backend;
    AVHWDeviceType m_HwDeviceType;

#ifdef Q_OS_DARWIN
    std::unique_ptr<MetalVulkanTextureFactory> m_MetalTextureFactory;
#endif

#ifdef PLVK_USE_DYNAMIC_SWAPCHAIN_DEPTH
    int m_DelayedPresents = 0;
    Uint32 m_RenderStartTime = 0;
#endif

    // SDL state
    SDL_Window* m_Window = nullptr;

    // Stream state
    int m_MaxVideoFps = 0;
    std::atomic<int> m_OutputBitsPerComponent{0};

    // The libplacebo rendering state
    pl_log m_Log = nullptr;
    pl_vk_inst m_PlVkInstance = nullptr;
    VkSurfaceKHR m_VkSurface = VK_NULL_HANDLE;
    int m_SwapchainDepth = 0;
    VkPresentModeKHR m_VkPresentMode = VK_PRESENT_MODE_FIFO_KHR;
    VkPresentModeKHR m_VrrAdaptivePresentMode = VK_PRESENT_MODE_FIFO_KHR;
    pl_vulkan m_Vulkan = nullptr;
    pl_swapchain m_Swapchain = nullptr;
    pl_renderer m_Renderer = nullptr;
    pl_tex m_Textures[PL_MAX_PLANES] = {};
    pl_color_space m_LastColorspace = {};
    // pl_swapchain_submit_frame() takes libplacebo's pending graphics command
    // outside the lock that guards command recording. Work recorded on other
    // threads (offscreen preparation, overlay uploads, PyroWave surface holds)
    // must not begin a command inside that window, so it and every swapchain
    // submit hold this lock. Texture creation records nothing and stays out.
    std::mutex m_CommandLock;
#if defined(HAVE_PYROWAVE) && defined(Q_OS_LINUX)
    std::unique_ptr<PyroWavePlaceboPool> m_PyroWavePool;
#endif

    // Render parameters for this session. This is pl_render_fast_params unless
    // output dithering is enabled, in which case m_DitherParams is attached.
    // libplacebo dithers to the target's own bit depth as the final step of its
    // pipeline, so unlike the D3D11 shaders this needs no display query and is
    // correct for HDR targets too.
    pl_render_params m_RenderParams = pl_render_fast_params;
    pl_dither_params m_DitherParams = {};
    pl_deband_params m_DebandParams = {};
#ifdef Q_OS_LINUX
    const pl_hook* m_Fsr1Hook = nullptr;
    const pl_hook* m_Fsr1HdrHook = nullptr;
    std::unique_ptr<Ls1VulkanHook> m_Ls1Hook;
    const pl_hook* m_Ls1HookPtr = nullptr;
    // Serves SDR and PQ frames alike
    const pl_hook* m_MakoHook = nullptr;
#endif
    // Blue noise grain ahead of libplacebo's dithering, which still runs
    // unchanged after it. See dithergrainhook.h.
    std::unique_ptr<DitherGrainHook> m_DitherGrainHook;
    // Hooks handed to libplacebo for SDR and PQ frames. Fixed once
    // initialization finishes, so renders on any thread can read them.
    std::array<const pl_hook*, 2> m_SdrHooks = {};
    std::array<const pl_hook*, 2> m_PqHooks = {};
    int m_NumSdrHooks = 0;
    int m_NumPqHooks = 0;
    // Set once at initialization if an upscaler hook loaded
    const char* m_UpscalerName = nullptr;
    // LS1 leaves HDR frames unscaled
    bool m_UpscalerSkipsHdr = false;
    int m_StreamWidth = 0;
    int m_StreamHeight = 0;
    bool m_Stream10Bit = false;
    // Rechecked when the window is resized
    std::atomic<bool> m_UpscalingNeeded{false};

#ifdef Q_OS_LINUX
    struct PreparedImage;
    static int preparationThreadProc(void* opaque);
    void prepareImage(const std::shared_ptr<PreparedImage>& image);
    void updatePreparationTarget();
    QMutex m_PreparationLock;
    QWaitCondition m_PreparationChanged;
    std::deque<std::shared_ptr<PreparedImage>> m_PreparationQueue;
    std::shared_ptr<PreparedImage> m_PreparingImage;
    SDL_Thread* m_PreparationThread = nullptr;
    bool m_PreparationStopping = false;
    bool m_PreparationTargetValid = false;
    pl_swapchain_frame m_PreparationTarget = {};
    pl_tex_params m_PreparationTextureParams = {};
    pl_renderer m_PreparationRenderer = nullptr;
    pl_tex m_PreparationTextures[PL_MAX_PLANES] = {};
    std::vector<pl_tex> m_PreparationFreeTextures;
    // Deferred acquisition: render into a renderer-owned texture at
    // preparation and acquire, copy and present the swapchain image only at
    // the target. A held swapchain image keeps its buffer on the GPU's
    // residency list, so the next decode can delay its flip.
    bool m_DeferredAcquireEnabled = false;
    bool m_WaylandFullRefreshPresent = false;
    uint64_t m_GamescopeRefreshPeriodUs = 0;
    bool m_PrepareDuringGamescopePresent = false;
    uint64_t m_LastGamescopeRetirementUs = 0;
    bool m_DeferredTemplateValid = false;
    pl_swapchain_frame m_DeferredTemplate = {};
    pl_tex_params m_DeferredTextureParams = {};
    pl_tex m_DeferredTextures[2] = {};
    int m_DeferredIndex = 0;
    pl_tex m_DeferredPreparedTexture = nullptr;
    // The ordinary renderer can still handle an incompatible output epoch.
    // Serialize the shared overlay snapshot while either renderer records it.
    QMutex m_ImageRenderLock;
#endif

#ifdef PLVK_USE_EARLY_RENDER_TO_WAIT
    pl_overlay m_EmptyOverlay = {};
    pl_overlay_part m_EmptyOverlayPart = {};
#endif

    // Pending swapchain state shared between the legacy wait/render path and
    // the VRR preparation/presentation path. A successfully started frame
    // must always be submitted before it is resized, destroyed, or replaced.
    pl_swapchain_frame m_SwapchainFrame = {};
    bool m_HasPendingSwapchainFrame = false;
    uint64_t m_LastDecodeWaitUs = 0;

    // VRR presentation state. The pacing worker is the only thread that
    // touches the non-atomic fields after initialization. Window callbacks on
    // the main thread only mark the atomic resize flag; the worker then safely
    // abandons a prepared image before resizing the swapchain.
    bool m_AllowTearing = false;
    // The session presents to a variable-refresh display (VRR setting with V-Sync).
    bool m_VrrDisplay = false;
    bool m_VrrRequested = false;
    bool m_UltraLowLatencyVrr = false;
    bool m_VrrSuspended = false;
    std::atomic<VrrFallbackReason> m_VrrFallbackReason { VrrFallbackReason::InitializationFailed };
    std::atomic<bool> m_VrrWindowChangePending { false };
    bool m_VrrPreparingFrame = false;
    // renderFrame() targets a deferred-acquisition texture (Linux Mailbox).
    bool m_VrrRenderIntoDeferred = false;
    bool m_VrrFramePrepared = false;
    bool m_VrrRenderSucceeded = false;
    bool m_VrrRenderTimingActive = false;
#ifdef Q_OS_LINUX
    // pl_map_avframe_ex() retains its own AVFrame reference. Keep that mapping
    // alive after swapchain submission until every imported source plane has
    // retired its GPU reads. This lets presentation use libplacebo's existing
    // render-complete semaphore without allowing the decoder to recycle a VA
    // surface underneath an in-flight Vulkan command.
    struct RetainedSource {
        pl_frame frame;
        int64_t pts;
        uint64_t outputUs;
        uint64_t lastBusyUs;
        // Pool-backed PyroWave frames have no libplacebo AVFrame mapping.
        AVFrame* poolOwner;
    };
    std::deque<RetainedSource> m_VrrRetainedSourceFrames;
    bool m_VrrCurrentSourceRetained = false;
    bool m_LoggedPyroWaveRenderFormat = false;
    uint64_t m_VrrRetainedSourceFrameTotal = 0;
    uint64_t m_VrrSourceRetirementWaits = 0;
    uint64_t m_VrrSourceRetirementWaitUs = 0;
    size_t m_VrrSourceRetentionHighWater = 0;
#endif
    // Readiness evidence from the current prepared frame is copied into the
    // eventual present or cancellation result. Vulkan may have to submit an
    // acquired image to abandon it, and the worker must not lose the GPU wait
    // that happened before that neutral submission.
    VrrPresentFeedback m_VrrGpuReadyFeedback;
    uint64_t m_PresentationId = 0;
    bool m_LoggedPresentationFeedback = false;
#ifdef Q_OS_LINUX
    std::unique_ptr<VulkanTiming> m_VulkanTiming;
    // Receives Gamescope's actual present times for frames presented by
    // renderFrame(), for the timestamp pacer's V-blank grid
    DisplayEventSink m_DisplayEventSink;
#endif
#ifdef HAS_WAYLAND
    std::unique_ptr<Vrr13::WaylandFeedback> m_PresentationFeedback;
#ifdef Q_OS_LINUX
    std::unique_ptr<GamescopeRepaint> m_GamescopeRepaint;
#endif
#endif

    // Overlay state
    //
    // The overlay worker uploads into a staging texture, waits for the GPU to
    // finish the copy, and only then publishes it. The rendering threads just
    // swap the finished texture in, so no texture creation, upload or wait
    // ever happens on the VRR presenting or preparation threads. The worker's
    // command recording takes m_CommandLock, which keeps it out of the
    // swapchain submit window that once tripped libplacebo's vk_cmd_submit()
    // timeline assertion.
    std::unique_ptr<OverlayCompletion> m_OverlayCompletion;
    // Overlay worker thread only
    bool m_OverlayCompletionWarned = false;
    SDL_SpinLock m_OverlayLock = 0;
    struct {
        // Only touched in renderMappedImage(), which m_ImageRenderLock
        // serializes on Linux. No other lock required.
        bool hasOverlay;
        pl_overlay overlay;

        // Owned by the overlay worker whenever hasStagingOverlay is false,
        // and swapped with overlay by the renderer when it is true.
        pl_overlay stagingOverlay;

        // Guarded by m_OverlayLock. hasStagingOverlay publishes a finished
        // upload; dropOverlay asks the renderer to stop drawing a disabled
        // overlay, which it can do without any GPU work.
        bool hasStagingOverlay;
        bool dropOverlay;
    } m_Overlays[Overlay::OverlayMax] = {};

    // Device context used for hwaccel decoders
    AVBufferRef* m_HwDeviceCtx = nullptr;

    // Vulkan functions we call directly
    PFN_vkDestroySurfaceKHR fn_vkDestroySurfaceKHR = nullptr;
    PFN_vkGetPhysicalDeviceQueueFamilyProperties2 fn_vkGetPhysicalDeviceQueueFamilyProperties2 = nullptr;
    PFN_vkGetPhysicalDeviceSurfacePresentModesKHR fn_vkGetPhysicalDeviceSurfacePresentModesKHR = nullptr;
    PFN_vkGetPhysicalDeviceSurfaceFormatsKHR fn_vkGetPhysicalDeviceSurfaceFormatsKHR = nullptr;
    PFN_vkEnumeratePhysicalDevices fn_vkEnumeratePhysicalDevices = nullptr;
    PFN_vkGetPhysicalDeviceProperties fn_vkGetPhysicalDeviceProperties = nullptr;
    PFN_vkGetPhysicalDeviceSurfaceSupportKHR fn_vkGetPhysicalDeviceSurfaceSupportKHR = nullptr;
    PFN_vkEnumerateDeviceExtensionProperties fn_vkEnumerateDeviceExtensionProperties = nullptr;
};
