#pragma once

#include <Limelight.h>
#include "SDL_compat.h"
#include "settings/streamingpreferences.h"
#include "ffmpeg-renderers/pacer/vrr/readinesswindow.h"

#define SDL_CODE_FRAME_READY 0

#define MAX_SLICES 4

typedef struct _VIDEO_STATS {
    uint32_t receivedFrames;
    uint32_t decodedFrames;
    uint32_t renderedFrames;
    uint32_t totalFrames;
    uint32_t networkDroppedFrames;
    uint32_t pacerDroppedFrames;
    // Received frames discarded before decoding because they were stale.
    uint32_t decoderSkippedFrames;
    // Pacer telemetry is merged into decoder-owned windows from coherent
    // cumulative snapshots. These remain zero on non-VRR pacing paths.
    bool vrrTelemetryActive;
    uint64_t vrrPacingDroppedFrames;
    uint64_t vrrEligibleFrames;
    uint64_t vrrPrepareLateFrames;
    Vrr13::ReadinessWindow::Snapshot vrrReadiness;
    uint64_t vrrOnTimeTargetPerMillion;
    bool vrrBufferAtLimit;
    uint64_t vrrQueueResidenceUs;
    uint64_t vrrDecodeWaitUs;
    uint64_t vrrBufferUs;
    uint64_t vrrPreparationUs, vrrPresentCallUs, vrrGpuReadyWaitUs;
    uint64_t vrrGpuReadyWaitFrames;
    uint64_t vrrPresentedFrames, vrrQueuePacingUs;
    uint64_t vrrLatchedFrames;
    uint64_t vrrMotionPairs;
    uint64_t vrrMotionHitches;
    uint64_t vrrCadenceIntervals;
    uint64_t vrrCadenceHitches;
    uint64_t vrrEstimatedCadenceIntervals;
    uint64_t vrrEstimatedCadenceHitches;
    uint64_t vrrTargetWaitEntryLateFrames;
    uint64_t vrrPresentFailedFrames;
    uint64_t vrrPresentCancelledFrames;
    uint64_t vrrSpacingCorrections;
    uint64_t vrrPrepareLatenessP50Us;
    uint64_t vrrPrepareLatenessP95Us;
    uint64_t vrrPrepareLatenessP99Us;
    int64_t vrrSubmitErrorP50Us;
    int64_t vrrSubmitErrorP95Us;
    int64_t vrrSubmitErrorP99Us;
    int64_t vrrSubmitErrorMaxUs;
    uint64_t vrrStateSequence;
    uint64_t vrrStateSampleTimeUs;
    int64_t vrrReadinessBudgetUs;
    uint64_t vrrTimingBudgetUs;
    uint64_t vrrRenderLeadUs;
    uint64_t vrrRenderWakeLeadUs;
    uint64_t vrrTargetWakeLeadUs;
    uint64_t vrrGuardUs;
    uint64_t vrrSourcePeriodUs;
    uint64_t vrrAppliedBufferUs, vrrBufferCapUs, vrrGpuReadinessLeadUs;
    uint64_t vrrAppliedSmoothingUs;
    // Timestamp pacing, merged the same way. Zero on other pacing paths.
    bool timestampActive;
    uint64_t timestampPacedFrames;
    uint64_t timestampLateFrames;
    // Paced frames whose lateness was left out of sizing the buffer
    uint64_t timestampIgnoredFrames;
    uint64_t timestampUnpacedFrames;
    uint64_t timestampSupersededFrames;
    // Latest state rather than counters
    bool timestampVblankGrid;
    // TimestampPacer::DisplayMode; 0 without a compositor probe
    uint8_t timestampDisplayMode;
    // Set when the mode was measured from V-blank times (Windows) rather
    // than reported by the compositor (Gamescope)
    bool timestampDisplayModeMeasured;
    // Counters of frames shown on, or a refresh after, their planned V-blank
    uint64_t timestampVblankHits;
    uint64_t timestampVblankMisses;
    uint64_t timestampExtraMarginUs;
    uint64_t timestampBufferUs;
    uint64_t timestampSourcePeriodUs;
    int64_t timestampTrimUs;
    uint16_t minHostProcessingLatency;         // low-res from RTP
    uint16_t maxHostProcessingLatency;         // low-res from RTP
    uint32_t totalHostProcessingLatency;       // low-res from RTP
    uint32_t framesWithHostProcessingLatency;  // low-res from RTP
    uint64_t totalReassemblyTimeUs;            // high-res (1us)
    uint64_t totalDecodeTimeUs;                // high-res (1us)
    uint64_t totalDecodeHoldTimeUs;            // deliberate pre-decode pacing wait
    uint64_t totalDecodeQueueTimeUs;           // high-res (1us), part of totalDecodeTimeUs
    uint64_t totalClientProcessingTimeUs;      // high-res (1us)
    uint64_t totalQueuePacingTimeUs;           // high-res (1us)
    uint64_t totalRenderingTimeUs;             // high-res (1us)
    uint32_t lastRtt;                          // low-res from enet (1ms)
    uint32_t lastRttVariance;                  // low-res from enet (1ms)
    double totalFps;                           // high-res
    double receivedFps;                        // high-res
    double decodedFps;                         // high-res
    double renderedFps;                        // high-res
    double videoMegabitsPerSec;                // current video bitrate in Mbps, not including FEC overhead
    uint64_t measurementStartUs;               // microseconds
} VIDEO_STATS, *PVIDEO_STATS;

typedef struct _DECODER_PARAMETERS {
    SDL_Window* window;
    StreamingPreferences::VideoDecoderSelection vds;
    StreamingPreferences::RendererSelection renderer;

    int videoFormat;
    int width;
    int height;
    int frameRate;
    bool enableVsync;
    bool enableFramePacing;
    // VRR is an opt-in, session-snapshotted third pacing mode.
    bool enableVrr;
    // VRR Pacing Mode with V-Sync: the display follows each submission.
    // Nonary also runs its adaptive buffer on fixed refresh, where this is
    // false; the fork keeps the stock pacer there.
    bool vrrDisplay = false;
    bool ultraLowLatencyVrr = false;
    // Select the VRR-capable renderer without activating VRR presentation.
    // Used by the startup probe so negotiated color policy matches playback.
    bool preferVrrRenderer = false;
    int vrrLatencyMode = 0;
    VrrTimingOptions vrrTimingOptions;
    // Pace to smoothed host timestamps instead of fixed pacing. Never set
    // together with enableVrr.
    TimestampPacingOptions timestampPacing;
    bool gamescopeMailbox = false;
    bool gamescopeRepaint = false;
    bool smoothVrrFrameTiming;
    // StreamingPreferences::DitheringMode. Dithers video (8-bit, 10-bit SDR,
    // and 10-bit HDR to a 10-bit output) down to the output bit depth in the renderer rather than letting it be quantized
    // without dithering. libplacebo honors the exact kernel; D3D11VA has a
    // single ordered kernel and approximates the rest. Other renderers ignore
    // this entirely.
    int ditheringMode = 0;
    // Vary the dither pattern per frame. Ignored when ditheringMode is off.
    bool temporalDithering = false;
    // StreamingPreferences::DitherGrainMode. Blue noise grain added before the
    // dithering quantizer, which still runs unchanged afterward. Ignored when
    // ditheringMode is off. See dithergrain.h.
    int ditherGrainMode = 0;
    // StreamingPreferences::DebandMode. libplacebo implements this, and the
    // D3D11VA renderer has a port of its shader.
    int debandMode = 0;
    // FSR1, LS1 and MAKO Scaler in the D3D11 and Linux Vulkan renderers;
    // ignored by others.
    bool fsr1Upscaling = false;
    int downscalingFilter = StreamingPreferences::DF_BILINEAR;
    double fsr1RcasSharpness = 20.0;
    bool ls1Upscaling = false;
    int ls1Sharpness = 0;
    bool makoUpscaling = false;
    // 0-100, MAKO's 0.0-1.0 sharpness
    int makoSharpness = 80;
    // Strictly obtained during Session initialization. A value of zero means
    // the session was not qualified for VRR; Pacer must not substitute a
    // legacy 60 Hz fallback when this path is requested.
    int vrrDisplayRefreshHz;
    bool testOnly;
} DECODER_PARAMETERS, *PDECODER_PARAMETERS;

// Optional decoder parameters a renderer may apply, which the in-stream menu
// only offers where they take effect
#define VIDEO_OPTION_DOWNSCALING_FILTER 0x01
#define VIDEO_OPTION_FSR1 0x02
#define VIDEO_OPTION_LS1 0x04
#define VIDEO_OPTION_DITHERING 0x08
// The High Quality and Highest Quality dithering kernels
#define VIDEO_OPTION_ERROR_DIFFUSION 0x10
#define VIDEO_OPTION_DEBANDING 0x20
#define VIDEO_OPTION_MAKO_SCALER 0x40

#define WINDOW_STATE_CHANGE_SIZE 0x01
#define WINDOW_STATE_CHANGE_DISPLAY 0x02
#define WINDOW_STATE_CHANGE_MINIMIZED 0x04
#define WINDOW_STATE_CHANGE_RESTORED 0x08
#define WINDOW_STATE_CHANGE_SUSPENDED 0x10

typedef struct _WINDOW_STATE_CHANGE_INFO {
    SDL_Window* window;
    uint32_t stateChangeFlags;

    // Populated if WINDOW_STATE_CHANGE_SIZE is set
    int width;
    int height;

    // Populated if WINDOW_STATE_CHANGE_DISPLAY is set
    int displayIndex;
} WINDOW_STATE_CHANGE_INFO, *PWINDOW_STATE_CHANGE_INFO;

class IVideoDecoder {
public:
    virtual ~IVideoDecoder() {}
    virtual bool initialize(PDECODER_PARAMETERS params) = 0;
    virtual bool isHardwareAccelerated() = 0;
    virtual bool probeNativePresentation(bool, bool) const { return false; }
    virtual bool isAlwaysFullScreen() = 0;
    virtual bool isHdrSupported() = 0;
    virtual int getDecoderCapabilities() = 0;
    virtual int getDecoderColorspace() = 0;
    virtual int getDecoderColorRange() = 0;
    virtual QSize getDecoderMaxResolution() = 0;
    virtual int submitDecodeUnit(PDECODE_UNIT du) = 0;
    virtual void renderFrameOnMainThread() = 0;
    virtual void setHdrMode(bool enabled) = 0;
    virtual bool notifyWindowChanged(PWINDOW_STATE_CHANGE_INFO info) = 0;
    // The VIDEO_OPTION_* flags this decoder's renderer applies
    virtual int getVideoOptions() { return 0; }
};
