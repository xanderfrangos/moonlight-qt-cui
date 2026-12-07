#include "streaming/input/dualsensehaptics.h"
#include "streaming/input/steamcontroller/steamcontrollerhost.h"
#include <QNetworkInterface>
#include <QSysInfo>
#include <QDir>
#include "session.h"
#include "settings/streamingpreferences.h"
#include "settings/controllerbuttonstyle.h"
#include "streaming/streamutils.h"
#ifdef Q_OS_DARWIN
#include <CoreFoundation/CoreFoundation.h>
#include <QElapsedTimer>
#include "video/ffmpeg-renderers/macdisplaytiming.h"
#endif
#include "streaming/vrrratepolicy.h"
#include "backend/richpresencemanager.h"
#include "backend/systemproperties.h"
#include "streaming/gpuperformancehold.h"
#include "backend/networkbuffers.h"

#include <Limelight.h>
#include "SDL_compat.h"
#include "utils.h"

#include <algorithm>

// Header-only; the reassembly deadline callback is installed for every decoder
#include "video/ffmpeg-renderers/pacer/vrr/receivedeadline.h"
#include "video/ffmpeg-renderers/pacer/gamescopedisplaystate.h"

#ifdef HAVE_FFMPEG
#include "video/ffmpeg.h"
#ifdef Q_OS_WIN
#include "video/ffmpeg-renderers/pacer/vrrpacingworker.h"
#endif
#endif

#ifdef HAVE_SLVIDEO
#include "video/slvid.h"
#endif

#ifdef Q_OS_WIN32
// Scaling the icon down on Win32 looks dreadful, so render at lower res
#define ICON_SIZE 32
#else
#define ICON_SIZE 64
#endif

#define SDL_CODE_FLUSH_WINDOW_EVENT_BARRIER 100
#define SDL_CODE_GAMECONTROLLER_RUMBLE 101
#define SDL_CODE_GAMECONTROLLER_RUMBLE_TRIGGERS 102
#define SDL_CODE_GAMECONTROLLER_SET_MOTION_EVENT_STATE 103
#define SDL_CODE_GAMECONTROLLER_SET_CONTROLLER_LED 104
#define SDL_CODE_GAMECONTROLLER_SET_ADAPTIVE_TRIGGERS 105

#include <openssl/rand.h>
#include <QtEndian>
#include <QCoreApplication>
#include <QThreadPool>
#include <QSvgRenderer>
#include <QPainter>
#include <QImage>
#include <QGuiApplication>
#include <QCursor>
#include <QScreen>

extern "C" void setIntraRefreshEnabled(int enabled);

#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
#include <QQuickOpenGLUtils>
#endif

#define CONN_TEST_SERVER "qt.conntest.moonlight-stream.org"

CONNECTION_LISTENER_CALLBACKS Session::k_ConnCallbacks = {
    Session::clStageStarting,
    nullptr,
    Session::clStageFailed,
    nullptr,
    Session::clConnectionTerminated,
    Session::clLogMessage,
    Session::clRumble,
    Session::clConnectionStatusUpdate,
    Session::clSetHdrMode,
    Session::clRumbleTriggers,
    Session::clSetMotionEventState,
    Session::clSetControllerLED,
    Session::clSetAdaptiveTriggers,
#if (defined(Q_OS_LINUX) || defined(Q_OS_WIN)) && SDL_VERSION_ATLEAST(2, 24, 0)
    DualSenseHaptics::receive,
#else
    nullptr,
#endif
};

Session* Session::s_ActiveSession;
QSemaphore Session::s_ActiveSessionSemaphore(1);

void Session::clStageStarting(int stage)
{
    // We know this is called on the same thread as LiStartConnection()
    // which happens to be the main thread, so it's cool to interact
    // with the GUI in these callbacks.
    emit s_ActiveSession->stageStarting(QString::fromLocal8Bit(LiGetStageName(stage)));
}

void Session::clStageFailed(int stage, int errorCode)
{
    // Perform the port test now, while we're on the async connection thread and not blocking the UI.
    unsigned int portFlags = LiGetPortFlagsFromStage(stage);
    s_ActiveSession->m_PortTestResults = LiTestClientConnectivity(CONN_TEST_SERVER, 443, portFlags);

    char failingPorts[128];
    LiStringifyPortFlags(portFlags, ", ", failingPorts, sizeof(failingPorts));
    emit s_ActiveSession->stageFailed(QString::fromLocal8Bit(LiGetStageName(stage)), errorCode, QString(failingPorts));
}

void Session::clConnectionTerminated(int errorCode)
{
    unsigned int portFlags = LiGetPortFlagsFromTerminationErrorCode(errorCode);
    s_ActiveSession->m_PortTestResults = LiTestClientConnectivity(CONN_TEST_SERVER, 443, portFlags);

    // Display the termination dialog if this was not intended
    switch (errorCode) {
    case ML_ERROR_GRACEFUL_TERMINATION:
        break;

    case ML_ERROR_NO_VIDEO_TRAFFIC:
        s_ActiveSession->m_UnexpectedTermination = true;

        char ports[128];
        SDL_assert(portFlags != 0);
        LiStringifyPortFlags(portFlags, ", ", ports, sizeof(ports));
        emit s_ActiveSession->displayLaunchError(tr("No video received from host.") + "\n\n"+
                                                 tr("Check your firewall and port forwarding rules for port(s): %1").arg(ports));
        break;

    case ML_ERROR_NO_VIDEO_FRAME:
        s_ActiveSession->m_UnexpectedTermination = true;
        emit s_ActiveSession->displayLaunchError(tr("Your network connection isn't performing well. Reduce your video bitrate setting or try a faster connection."));
        break;

    case ML_ERROR_PROTECTED_CONTENT:
    case ML_ERROR_UNEXPECTED_EARLY_TERMINATION:
        s_ActiveSession->m_UnexpectedTermination = true;
        emit s_ActiveSession->displayLaunchError(tr("Something went wrong on your host PC when starting the stream.") + "\n\n" +
                                                 tr("Make sure you don't have any DRM-protected content open on your host PC. You can also try restarting your host PC."));
        break;

    case ML_ERROR_FRAME_CONVERSION:
        s_ActiveSession->m_UnexpectedTermination = true;
        emit s_ActiveSession->displayLaunchError(tr("The host PC reported a fatal video encoding error.") + "\n\n" +
                                                 tr("Try disabling HDR mode, changing the streaming resolution, or changing your host PC's display resolution."));
        break;

    default:
        s_ActiveSession->m_UnexpectedTermination = true;

        // We'll assume large errors are hex values
        bool hexError = qAbs(errorCode) > 1000;
        emit s_ActiveSession->displayLaunchError(tr("Connection terminated") + "\n\n" +
                                                 tr("Error code: %1").arg(errorCode, hexError ? 8 : 0, hexError ? 16 : 10, QChar('0')));
        break;
    }

    SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                 "Connection terminated: %d",
                 errorCode);

    // Push a quit event to the main loop
    SDL_Event event;
    event.type = SDL_QUIT;
    event.quit.timestamp = SDL_GetTicks();
    SDL_PushEvent(&event);
}

void Session::clLogMessage(const char* format, ...)
{
    va_list ap;

    va_start(ap, format);
    SDL_LogMessageV(SDL_LOG_CATEGORY_APPLICATION,
                    SDL_LOG_PRIORITY_INFO,
                    format,
                    ap);
    va_end(ap);
}

void Session::clRumble(unsigned short controllerNumber, unsigned short lowFreqMotor, unsigned short highFreqMotor)
{
    // We push an event for the main thread to handle in order to properly synchronize
    // with the removal of game controllers that could result in our game controller
    // going away during this callback.
    SDL_Event rumbleEvent = {};
    rumbleEvent.type = SDL_USEREVENT;
    rumbleEvent.user.code = SDL_CODE_GAMECONTROLLER_RUMBLE;
    rumbleEvent.user.data1 = (void*)(uintptr_t)controllerNumber;
    rumbleEvent.user.data2 = (void*)(uintptr_t)((lowFreqMotor << 16) | highFreqMotor);
    SDL_PushEvent(&rumbleEvent);
}

void Session::clConnectionStatusUpdate(int connectionStatus)
{
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "Connection status update: %d",
                connectionStatus);

    if (!s_ActiveSession->m_Preferences->connectionWarnings) {
        return;
    }

    if (s_ActiveSession->m_MouseEmulationRefCount > 0 || s_ActiveSession->m_GamepadMenuOpen) {
        // Don't display the overlay if mouse emulation or the gamepad menu is already using it
        return;
    }

    switch (connectionStatus)
    {
    case CONN_STATUS_POOR:
        s_ActiveSession->m_OverlayManager.setStatusMessage(Overlay::StatusSource::Network,
                                                            s_ActiveSession->m_StreamConfig.bitrate > 5000 ?
                                                                "Slow connection to PC\nReduce your bitrate" : "Poor connection to PC");
        break;
    case CONN_STATUS_OKAY:
        s_ActiveSession->m_OverlayManager.setStatusMessage(Overlay::StatusSource::Network, "");
        break;
    }
}

void Session::clSetHdrMode(bool enabled)
{
    // If we're in the process of recreating our decoder when we get
    // this callback, we'll drop it. The main thread will make the
    // callback when it finishes creating the new decoder.
    if (SDL_TryLockMutex(s_ActiveSession->m_DecoderLock) == 0) {
        IVideoDecoder* decoder = s_ActiveSession->m_VideoDecoder;
        if (decoder != nullptr) {
            decoder->setHdrMode(enabled);
        }
        SDL_UnlockMutex(s_ActiveSession->m_DecoderLock);
    }
}

void Session::clRumbleTriggers(uint16_t controllerNumber, uint16_t leftTrigger, uint16_t rightTrigger)
{
    // We push an event for the main thread to handle in order to properly synchronize
    // with the removal of game controllers that could result in our game controller
    // going away during this callback.
    SDL_Event rumbleEvent = {};
    rumbleEvent.type = SDL_USEREVENT;
    rumbleEvent.user.code = SDL_CODE_GAMECONTROLLER_RUMBLE_TRIGGERS;
    rumbleEvent.user.data1 = (void*)(uintptr_t)controllerNumber;
    rumbleEvent.user.data2 = (void*)(uintptr_t)((leftTrigger << 16) | rightTrigger);
    SDL_PushEvent(&rumbleEvent);
}

void Session::clSetMotionEventState(uint16_t controllerNumber, uint8_t motionType, uint16_t reportRateHz)
{
    // We push an event for the main thread to handle in order to properly synchronize
    // with the removal of game controllers that could result in our game controller
    // going away during this callback.
    SDL_Event setMotionEventStateEvent = {};
    setMotionEventStateEvent.type = SDL_USEREVENT;
    setMotionEventStateEvent.user.code = SDL_CODE_GAMECONTROLLER_SET_MOTION_EVENT_STATE;
    setMotionEventStateEvent.user.data1 = (void*)(uintptr_t)controllerNumber;
    setMotionEventStateEvent.user.data2 = (void*)(uintptr_t)((motionType << 16) | reportRateHz);
    SDL_PushEvent(&setMotionEventStateEvent);
}

void Session::clSetControllerLED(uint16_t controllerNumber, uint8_t r, uint8_t g, uint8_t b)
{
    // We push an event for the main thread to handle in order to properly synchronize
    // with the removal of game controllers that could result in our game controller
    // going away during this callback.
    SDL_Event setControllerLEDEvent = {};
    setControllerLEDEvent.type = SDL_USEREVENT;
    setControllerLEDEvent.user.code = SDL_CODE_GAMECONTROLLER_SET_CONTROLLER_LED;
    setControllerLEDEvent.user.data1 = (void*)(uintptr_t)controllerNumber;
    setControllerLEDEvent.user.data2 = (void*)(uintptr_t)(r << 16 | g << 8 | b);
    SDL_PushEvent(&setControllerLEDEvent);
}

void Session::clSetAdaptiveTriggers(uint16_t controllerNumber, uint8_t eventFlags, uint8_t typeLeft, uint8_t typeRight, uint8_t *left, uint8_t *right){
    if (controllerNumber >= MAX_GAMEPADS || !left || !right) return;
    // We push an event for the main thread to handle in order to properly synchronize
    // with the removal of game controllers that could result in our game controller
    // going away during this callback.
    SDL_Event setControllerLEDEvent = {};
    setControllerLEDEvent.type = SDL_USEREVENT;
    setControllerLEDEvent.user.code = SDL_CODE_GAMECONTROLLER_SET_ADAPTIVE_TRIGGERS;
    setControllerLEDEvent.user.data1 = (void*)(uintptr_t)controllerNumber;

    // Based on the following SDL code:
    // https://github.com/libsdl-org/SDL/blob/120c76c84bbce4c1bfed4e9eb74e10678bd83120/test/testgamecontroller.c#L286-L307
    DualSenseOutputReport *state = (DualSenseOutputReport *) SDL_malloc(sizeof(DualSenseOutputReport));
    if (!state) return;
    *state = makeDualSenseTriggerReport(eventFlags, typeLeft, typeRight, left, right);

    setControllerLEDEvent.user.data2 = (void *) state;
    if (SDL_PushEvent(&setControllerLEDEvent) <= 0) SDL_free(state);
}

// Under Gamescope, timestamp pacing needs the Vulkan renderer: it presents
// with Mailbox and reports Gamescope's present times for the V-blank grid.
// Linux chooses the renderer through the same preference as VRR, which the
// startup probe must share so the negotiated color range matches playback.
static bool timestampPacingPrefersVulkan(bool timestampPacing)
{
    return timestampPacing && GamescopeDisplayState::runningUnderGamescope();
}

bool Session::chooseDecoder(StreamingPreferences::VideoDecoderSelection vds,
                            StreamingPreferences::RendererSelection renderer,
                            SDL_Window* window, int videoFormat, int width, int height,
                            int frameRate, bool enableVsync, bool enableFramePacing,
                            bool testOnly, IVideoDecoder*& chosenDecoder,
                            bool enableVrr, bool preferVrrRenderer, bool fsr1Upscaling,
                            double fsr1RcasSharpness,
                            bool ls1Upscaling, int ls1Sharpness,
                            bool makoUpscaling, int makoSharpness,
                            int downscalingFilter,
                            int vrrDisplayRefreshHz,
                            [[maybe_unused]] bool* effectiveVrr, bool smoothVrrFrameTiming,
                            bool gamescopeMailbox, int vrrLatencyMode, bool gamescopeRepaint,
                            VrrTimingOptions vrrTimingOptions,
                            int ditheringMode, bool temporalDithering, int debandMode,
                            int ditherGrainMode, TimestampPacingOptions timestampPacing,
                            bool ultraLowLatencyVrr)
{
    DECODER_PARAMETERS params = {};

    // We should never have vsync enabled for test-mode.
    // It introduces unnecessary delay for renderers that may
    // block while waiting for a backbuffer swap.
    SDL_assert(!enableVsync || !testOnly);
    SDL_assert(!enableVrr || !testOnly);

    params.width = width;
    params.height = height;
    params.frameRate = frameRate;
    params.videoFormat = videoFormat;
    params.window = window;
    params.enableVsync = enableVsync;
    params.enableFramePacing = enableFramePacing;
    params.enableVrr = enableVrr;
    // VRR Pacing Mode presents to a variable refresh display. The fork has
    // no adaptive fixed-refresh mode, so this follows the VRR request.
    params.vrrDisplay = enableVrr && enableVsync;
    params.ultraLowLatencyVrr = ultraLowLatencyVrr;
    // Playback already sets enableVrr; the probe uses preferVrrRenderer alone so
    // it can match that renderer/color policy without starting VRR presentation.
    params.preferVrrRenderer = preferVrrRenderer || enableVrr;
    params.vrrLatencyMode = vrrLatencyMode;
    params.vrrTimingOptions = vrrTimingOptions;
    params.timestampPacing = timestampPacing;
    params.gamescopeMailbox = gamescopeMailbox;
    params.gamescopeRepaint = gamescopeRepaint;
    params.smoothVrrFrameTiming = smoothVrrFrameTiming;
    params.ditheringMode = ditheringMode;
    params.temporalDithering = temporalDithering;
    params.ditherGrainMode = ditherGrainMode;
    params.debandMode = debandMode;
    params.fsr1Upscaling = fsr1Upscaling;
    params.downscalingFilter = downscalingFilter;
    params.fsr1RcasSharpness = fsr1RcasSharpness;
    params.ls1Upscaling = ls1Upscaling;
    params.ls1Sharpness = ls1Sharpness;
    params.makoUpscaling = makoUpscaling;
    params.makoSharpness = makoSharpness;
    params.vrrDisplayRefreshHz = vrrDisplayRefreshHz;
    params.testOnly = testOnly;
    params.vds = vds;
    params.renderer = renderer;

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "V-sync %s",
                enableVsync ? "enabled" : "disabled");
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "VRR %s",
                enableVrr ? "enabled" : "disabled");
    if (params.preferVrrRenderer && !enableVrr) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "VRR-capable renderer policy active; VRR presentation disabled");
    }

#ifdef HAVE_SLVIDEO
    // SLVideo owns its own presentation path and has no VRR backend. Try it
    // as the normal fixed-presentation fallback without passing a misleading
    // active-VRR request; if it cannot initialize, FFmpeg still receives the
    // original parameters and may provide a real VRR-capable renderer.
    DECODER_PARAMETERS slVideoParams = params;
    slVideoParams.enableVrr = false;
    slVideoParams.vrrDisplayRefreshHz = 0;
    chosenDecoder = new SLVideoDecoder(testOnly);
    if (chosenDecoder->initialize(&slVideoParams)) {
        if (enableVrr) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "VRR pacing unavailable: unsupported renderer (SLVideo); using fixed presentation");
            if (effectiveVrr != nullptr) {
                // Keep the session snapshot aligned with the decoder that was
                // actually selected without changing the stored preference.
                *effectiveVrr = false;
            }
        }
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "SLVideo video decoder chosen");
        return true;
    }
    else {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "Unable to load SLVideo decoder");
        delete chosenDecoder;
        chosenDecoder = nullptr;
    }
#endif

#ifdef HAVE_FFMPEG
    chosenDecoder = new FFmpegVideoDecoder(testOnly);
    if (chosenDecoder->initialize(&params)) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "FFmpeg-based video decoder chosen");
        return true;
    }
    else {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "Unable to load FFmpeg decoder");
        delete chosenDecoder;
        chosenDecoder = nullptr;
    }
#endif

#if !defined(HAVE_FFMPEG) && !defined(HAVE_SLVIDEO)
#error No video decoding libraries available!
#endif

    // If we reach this, we didn't initialize any decoders successfully
    return false;
}

int Session::drSetup(int videoFormat, int width, int height, int frameRate, void *, int)
{
    s_ActiveSession->m_ActiveVideoFormat = videoFormat;
    s_ActiveSession->m_ActiveVideoWidth = width;
    s_ActiveSession->m_ActiveVideoHeight = height;
    s_ActiveSession->m_ActiveVideoFrameRate = frameRate;

    // Defer decoder setup until we've started streaming so we
    // don't have to hide and show the SDL window (which seems to
    // cause pointer hiding to break on Windows).

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "Video stream is %dx%dx%d (format 0x%x)",
                width, height, frameRate, videoFormat);

    return 0;
}

int Session::drSubmitDecodeUnit(PDECODE_UNIT du)
{
    // Use a lock since we'll be yanking this decoder out
    // from underneath the session when we initiate destruction.
    // We need to destroy the decoder on the main thread to satisfy
    // some API constraints (like DXVA2). If we can't acquire it,
    // that means the decoder is about to be destroyed, so we can
    // safely return DR_OK and wait for the IDR frame request by
    // the decoder reinitialization code.

    if (SDL_TryLockMutex(s_ActiveSession->m_DecoderLock) == 0) {
        IVideoDecoder* decoder = s_ActiveSession->m_VideoDecoder;
        if (decoder != nullptr) {
            int ret = decoder->submitDecodeUnit(du);
            SDL_UnlockMutex(s_ActiveSession->m_DecoderLock);
            return ret;
        }
        else {
            SDL_UnlockMutex(s_ActiveSession->m_DecoderLock);
            return DR_OK;
        }
    }
    else {
        // Decoder is going away. Ignore anything coming in until
        // the lock is released.
        return DR_OK;
    }
}

void Session::getDecoderInfo(SDL_Window* window,
                             bool& isHardwareAccelerated, bool& isFullScreenOnly,
                             bool& isHdrSupported, QSize& maxResolution)
{
    IVideoDecoder* decoder;

    // Since AV1 support on the host side is in its infancy, let's not consider
    // _only_ a working AV1 decoder to be acceptable and still show the warning
    // dialog indicating lack of hardware decoding support.

    // Try an HEVC Main10 decoder first to see if we have HDR support
    if (chooseDecoder(StreamingPreferences::VDS_FORCE_HARDWARE,
                      StreamingPreferences::RS_PROBE_ONLY,
                      window, VIDEO_FORMAT_H265_MAIN10, 1920, 1080, 60,
                      false, false, true, decoder)) {
        isHardwareAccelerated = decoder->isHardwareAccelerated();
        isFullScreenOnly = decoder->isAlwaysFullScreen();
        isHdrSupported = decoder->isHdrSupported();
        maxResolution = decoder->getDecoderMaxResolution();
        delete decoder;

        return;
    }

    // Try an AV1 Main10 decoder next to see if we have HDR support
    if (chooseDecoder(StreamingPreferences::VDS_FORCE_HARDWARE,
                      StreamingPreferences::RS_PROBE_ONLY,
                      window, VIDEO_FORMAT_AV1_MAIN10, 1920, 1080, 60,
                      false, false, true, decoder)) {
        // If we've got a working AV1 Main 10-bit decoder, we'll enable the HDR checkbox
        // but we will still continue probing to get other attributes for HEVC or H.264
        // decoders. See the AV1 comment at the top of the function for more info.
        isHdrSupported = decoder->isHdrSupported();
        delete decoder;
    }
    else {
        // If we found no hardware decoders with HDR, check for a renderer
        // that supports HDR rendering with software decoded frames.
        if (chooseDecoder(StreamingPreferences::VDS_FORCE_SOFTWARE,
                          StreamingPreferences::RS_PROBE_ONLY,
                          window, VIDEO_FORMAT_H265_MAIN10, 1920, 1080, 60,
                          false, false, true, decoder) ||
            chooseDecoder(StreamingPreferences::VDS_FORCE_SOFTWARE,
                          StreamingPreferences::RS_PROBE_ONLY,
                          window, VIDEO_FORMAT_AV1_MAIN10, 1920, 1080, 60,
                          false, false, true, decoder)) {
            isHdrSupported = decoder->isHdrSupported();
            delete decoder;
        }
        else {
            // We weren't compiled with an HDR-capable renderer or we don't
            // have the required GPU driver support for any HDR renderers.
            isHdrSupported = false;
        }
    }

    // Try a regular hardware accelerated HEVC decoder now
    if (chooseDecoder(StreamingPreferences::VDS_FORCE_HARDWARE,
                      StreamingPreferences::RS_PROBE_ONLY,
                      window, VIDEO_FORMAT_H265, 1920, 1080, 60,
                      false, false, true, decoder)) {
        isHardwareAccelerated = decoder->isHardwareAccelerated();
        isFullScreenOnly = decoder->isAlwaysFullScreen();
        maxResolution = decoder->getDecoderMaxResolution();
        delete decoder;

        return;
    }


#if 0 // See AV1 comment at the top of this function
    if (chooseDecoder(StreamingPreferences::VDS_FORCE_HARDWARE,
                      StreamingPreferences::RS_PROBE_ONLY,
                      window, VIDEO_FORMAT_AV1_MAIN8, 1920, 1080, 60,
                      false, false, true, decoder)) {
        isHardwareAccelerated = decoder->isHardwareAccelerated();
        isFullScreenOnly = decoder->isAlwaysFullScreen();
        maxResolution = decoder->getDecoderMaxResolution();
        delete decoder;

        return;
    }
#endif

    // If we still didn't find a hardware decoder, try H.264 now.
    // This will fall back to software decoding, so it should always work.
    if (chooseDecoder(StreamingPreferences::VDS_AUTO,
                      StreamingPreferences::RS_PROBE_ONLY,
                      window, VIDEO_FORMAT_H264, 1920, 1080, 60,
                      false, false, true, decoder)) {
        isHardwareAccelerated = decoder->isHardwareAccelerated();
        isFullScreenOnly = decoder->isAlwaysFullScreen();
        maxResolution = decoder->getDecoderMaxResolution();
        delete decoder;

        return;
    }

    SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                 "Failed to find ANY working H.264 or HEVC decoder!");
}

bool Session::supportsIntraRefresh(SDL_Window* window,
                                   StreamingPreferences::VideoDecoderSelection decoderSelection,
                                   StreamingPreferences::VideoCodecConfig codecConfig)
{
    struct CodecCandidate {
        int videoFormat;
        int requiredCapability;
    };
    static const CodecCandidate candidates[] = {
        {VIDEO_FORMAT_H265, CAPABILITY_REFERENCE_FRAME_INVALIDATION_HEVC},
        {VIDEO_FORMAT_AV1_MAIN8, CAPABILITY_REFERENCE_FRAME_INVALIDATION_AV1},
        {VIDEO_FORMAT_H264, CAPABILITY_REFERENCE_FRAME_INVALIDATION_AVC},
    };

    int firstCandidate = 0;
    int candidateCount = sizeof(candidates) / sizeof(candidates[0]);
    switch (codecConfig) {
    case StreamingPreferences::VCC_FORCE_H264:
        firstCandidate = 2;
        candidateCount = 1;
        break;
    case StreamingPreferences::VCC_FORCE_HEVC:
    case StreamingPreferences::VCC_FORCE_HEVC_HDR_DEPRECATED:
        firstCandidate = 0;
        candidateCount = 1;
        break;
    case StreamingPreferences::VCC_FORCE_AV1:
        firstCandidate = 1;
        candidateCount = 1;
        break;
    case StreamingPreferences::VCC_FORCE_PYROWAVE:
        return false;
    case StreamingPreferences::VCC_AUTO:
        break;
    }

    for (int i = firstCandidate; i < firstCandidate + candidateCount; i++) {
        IVideoDecoder* decoder;
        if (!chooseDecoder(decoderSelection,
                           StreamingPreferences::RS_PROBE_ONLY,
                           window, candidates[i].videoFormat, 1920, 1080, 60,
                           false, false, true, decoder)) {
            continue;
        }

        const bool supported = (decoder->getDecoderCapabilities() & candidates[i].requiredCapability) != 0;
        delete decoder;
        if (supported) {
            return true;
        }
    }

    return false;
}

Session::DecoderAvailability
Session::getDecoderAvailability(SDL_Window* window,
                                StreamingPreferences::VideoDecoderSelection vds,
                                int videoFormat, int width, int height, int frameRate)
{
    IVideoDecoder* decoder;

    if (!chooseDecoder(vds,
                       StreamingPreferences::RS_PROBE_ONLY,
                       window, videoFormat, width, height, frameRate,
                       false, false, true, decoder)) {
        return DecoderAvailability::None;
    }

    bool hw = decoder->isHardwareAccelerated();

    delete decoder;

    return hw ? DecoderAvailability::Hardware : DecoderAvailability::Software;
}

bool Session::populateDecoderProperties(SDL_Window* window, int frameRate, bool probeMacUltraLowLatency)
{
    IVideoDecoder* decoder;

    // Match playback's renderer selection and VRR preference so that the host
    // color-range request is valid for the renderer that will present.
    // Test-only probing must not start VRR presentation.
    if (!chooseDecoder(m_PresentationSettings.decoderSelection,
                       m_PresentationSettings.rendererSelection,
                       window,
                       m_SupportedVideoFormats.first(),
                       m_StreamConfig.width,
                       m_StreamConfig.height,
                       frameRate,
                       false, false, true, decoder,
                       false,
                       m_PresentationSettings.enableVrr ||
                           timestampPacingPrefersVulkan(m_PresentationSettings.timestampPacing.enabled),
                       m_PresentationSettings.fsr1Upscaling,
                       m_PresentationSettings.fsr1RcasSharpness,
                       m_PresentationSettings.ls1Upscaling,
                       m_PresentationSettings.ls1Sharpness,
                       m_PresentationSettings.makoUpscaling,
                       m_PresentationSettings.makoSharpness,
                       m_PresentationSettings.downscalingFilter)) {
        return false;
    }

    std::unique_ptr<IVideoDecoder> decoderOwner(decoder);
#if defined(Q_OS_DARWIN) && defined(HAVE_FFMPEG)
    if (probeMacUltraLowLatency) {
        auto* ffmpeg = dynamic_cast<FFmpegVideoDecoder*>(decoder);
        if (ffmpeg == nullptr || !ffmpeg->probeUltraLowLatencyVrr()) {
            return false;
        }
        const auto timing = queryMacDisplayTiming(window);
        if (!timing.nativeFullscreen || !timing.matchesExternalVariableRefresh(m_MacUltraLowLatencyTarget)) {
            return false;
        }
    }
#else
    Q_UNUSED(probeMacUltraLowLatency);
#endif

    m_VideoCallbacks.capabilities = decoder->getDecoderCapabilities();
    if (m_VideoCallbacks.capabilities & CAPABILITY_PULL_RENDERER) {
        // It is an error to pass a push callback when in pull mode
        m_VideoCallbacks.submitDecodeUnit = nullptr;
    }
    else {
        m_VideoCallbacks.submitDecodeUnit = drSubmitDecodeUnit;
    }

    if (Utils::getEnvironmentVariableOverride("COLOR_SPACE_OVERRIDE", &m_StreamConfig.colorSpace)) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "Using colorspace override: %d",
                    m_StreamConfig.colorSpace);
    }
    else {
        m_StreamConfig.colorSpace = decoder->getDecoderColorspace();
    }

    if (Utils::getEnvironmentVariableOverride("COLOR_RANGE_OVERRIDE", &m_StreamConfig.colorRange)) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "Using color range override: %d",
                    m_StreamConfig.colorRange);
    }
    else {
        m_StreamConfig.colorRange = decoder->getDecoderColorRange();
    }

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "Negotiated host color range: %s (VRR renderer policy %s)",
                m_StreamConfig.colorRange == COLOR_RANGE_FULL ? "full" : "limited",
                m_PresentationSettings.enableVrr ? "active" : "inactive");

    if (decoder->isAlwaysFullScreen()) {
        m_IsFullScreen = true;
    }

    return true;
}

// The global preferences with the PC's and the app's own settings applied,
// or nullptr if neither has any
static StreamingPreferences* createHostPreferences(NvComputer* computer, const NvApp& app)
{
    QString uuid;
    {
        QReadLocker lock(&computer->lock);
        uuid = computer->uuid;
    }
    return StreamingPreferences::createForHost(uuid, app.id);
}

Session::Session(NvComputer* computer, NvApp& app, StreamingPreferences *preferences)
    : m_HostPreferences(preferences ? nullptr : createHostPreferences(computer, app)),
      m_CallerPreferences(preferences),
      m_Preferences(preferences ? preferences :
                    m_HostPreferences ? m_HostPreferences.get() : StreamingPreferences::get()),
      m_IsFullScreen(m_Preferences->windowMode != StreamingPreferences::WM_WINDOWED || !WMUtils::isRunningDesktopEnvironment()),
      m_Computer(computer),
      m_App(app),
      m_Window(nullptr),
      m_VideoDecoder(nullptr),
      m_DecoderLock(SDL_CreateMutex()),
      m_AudioMuted(false),
      m_QtWindow(nullptr),
      m_UnexpectedTermination(true), // Failure prior to streaming is unexpected
      m_InputHandler(nullptr),
      m_MouseEmulationRefCount(0),
      m_GamepadMenuOpen(false),
      m_GamepadMenuGamepadIndex(0),
      m_GamepadMenuJsId(-1),
      m_FlushingWindowEventsRef(0),
      m_ShouldExit(false),
      m_QuitHostAppRequested(false),
      m_AsyncConnectionSuccess(false),
      m_PortTestResults(0),
      m_ConnectionStartedAtTicks(0),
      m_OpusDecoder(nullptr),
      m_AudioRenderer(nullptr),
      m_AudioSampleCount(0),
      m_DropAudioEndTime(0)
{
}

Session::~Session()
{
    // NB: This may not get destroyed for a long time! Don't put any non-trivial cleanup here.
    // Use Session::exec() or DeferredSessionCleanupTask instead.

    SDL_DestroyMutex(m_DecoderLock);
}

bool Session::canUseVrr(SDL_Window* window, bool effectiveVsync, bool log) const
{
    bool hasAdaptiveDisplay = true;
#ifdef Q_OS_DARWIN
    hasAdaptiveDisplay = queryMacDisplayTiming(window).supportsVariableRefresh();
    if (!hasAdaptiveDisplay && log) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "VRR disabled: the current Mac display has no variable-refresh range");
    }
#endif
    int strictRefreshRate = 0;
    const bool hasStrictRefreshRate = StreamUtils::tryGetDisplayRefreshRate(window, strictRefreshRate);
    const bool hasAdaptiveHeadroom = hasStrictRefreshRate &&
        VrrRatePolicy::hasAdaptiveHeadroom(m_StreamConfig.fps,
                                           strictRefreshRate);
    if (log) {
        if (!hasStrictRefreshRate) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "VRR disabled: invalid display refresh");
        }
        if (!effectiveVsync) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "VRR disabled: ineffective V-sync");
        }
        if (hasStrictRefreshRate && effectiveVsync && !hasAdaptiveHeadroom) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "VRR disabled: %d FPS exceeds the display maximum of %d Hz",
                        m_StreamConfig.fps, strictRefreshRate);
        }
    }
    return hasStrictRefreshRate && effectiveVsync && hasAdaptiveHeadroom && hasAdaptiveDisplay;
}

Session::PacingSettings Session::resolvePacingSettings(SDL_Window* window, bool log) const
{
    PacingSettings pacing;

    // Timestamp pacing and VRR are mutually exclusive, and timestamp pacing
    // makes VRR unavailable.
    pacing.timestampPacing = m_Preferences->timestampPacingOptions().resolved();
    const bool timestampPacing = pacing.timestampPacing.enabled;
    if (timestampPacing && m_Preferences->enableVrr && log) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "VRR unavailable: timestamp pacing is enabled");
    }
    const bool requestedVrr = m_Preferences->enableVrr && !timestampPacing;

    int strictRefreshRate = 0;
    const bool hasStrictRefreshRate = StreamUtils::tryGetDisplayRefreshRate(window, strictRefreshRate);
    pacing.refreshRate = hasStrictRefreshRate ? strictRefreshRate : 0;

    // Retain the legacy V-sync behavior when display information is incomplete,
    // but do not use its 60 Hz fallback to qualify VRR.
    const int vsyncRefreshRate = hasStrictRefreshRate ? strictRefreshRate : 60;
    if (!hasStrictRefreshRate && log) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "Refresh rate unavailable; assuming 60 Hz for legacy pacing");
    }
    // Gamescope owns V-Sync: renderers hand it each frame without blocking,
    // and its Allow Tearing setting decides whether frames tear. A stream
    // faster than the display then costs only dropped frames, never a queue.
    // There is no V-sync source for Gamescope's Xwayland, so fixed frame
    // pacing would render frames on arrival anyway.
    const bool gamescope = GamescopeDisplayState::runningUnderGamescope();
    pacing.effectiveVsync = m_Preferences->effectiveVsync();
    if (gamescope) {
        if (log) {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "Gamescope controls V-Sync; V-Sync preference %s, frame pacing unused",
                        m_Preferences->enableVsync ? "on" : "off");
        }
    }
    else if (pacing.effectiveVsync && vsyncRefreshRate + 5 < m_StreamConfig.fps) {
        if (log) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "Disabling V-sync because refresh rate limit exceeded");
        }
        pacing.effectiveVsync = false;
    }

    // Timestamp pacing replaces fixed frame pacing, with or without V-Sync
    pacing.enableFramePacing = pacing.effectiveVsync &&
                               m_Preferences->framePacing &&
                               !timestampPacing && !gamescope;
    pacing.enableVrr = requestedVrr && canUseVrr(window, pacing.effectiveVsync, log);

    // A rejected VRR request still uses the seamless fixed-V-sync fallback.
    // Keep that fallback paced even when the separate frame-pacing preference
    // is off, matching renderer-level VRR rejection later in initialization.
    if (requestedVrr &&
            !pacing.enableVrr &&
            pacing.effectiveVsync &&
            !gamescope) {
        pacing.enableFramePacing = true;
    }

    return pacing;
}

void Session::snapshotPresentationSettings(SDL_Window* window)
{
    // Ultra Low Latency caps the stream below the display maximum before
    // VRR checks its headroom. Native streams at the near-refresh rate, like
    // Recommended does. A chosen number is kept, even above it.
    m_PresentationSettings.ultraLowLatencyVrr = false;
    const bool requestedVrr = m_Preferences->enableVrr && !m_Preferences->timestampPacing();
    int ullRefreshRate = 0;
    if (requestedVrr && m_Preferences->effectiveVsync() && m_Preferences->ultraLowLatencyVrr &&
            StreamUtils::tryGetDisplayRefreshRate(window, ullRefreshRate)) {
        m_PresentationSettings.ultraLowLatencyVrr =
            StreamUtils::supportsUltraLowLatencyVrr(window, ullRefreshRate, m_Preferences->enableHdr);
        const int nearRefresh = VrrRatePolicy::ultraLowLatencyMaxFps(
            ullRefreshRate, m_PresentationSettings.ultraLowLatencyVrr);
        if (m_Preferences->nativeFps && nearRefresh > 0) {
            m_StreamConfig.fps = std::min(m_StreamConfig.fps, nearRefresh);
        }
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "Ultra Low Latency VRR: %s, streaming at %d FPS",
                    m_PresentationSettings.ultraLowLatencyVrr ? "native presenter qualified" :
                                                                "native presenter unavailable",
                    m_StreamConfig.fps);
    }

    const PacingSettings pacing = resolvePacingSettings(window, true);
    m_PresentationSettings.timestampPacing = pacing.timestampPacing;
    m_PresentationSettings.effectiveVsync = pacing.effectiveVsync;
    m_PresentationSettings.enableFramePacing = pacing.enableFramePacing;
    m_PresentationSettings.enableVrr = pacing.enableVrr;
    m_PresentationSettings.refreshRate = pacing.refreshRate;
    m_PresentationSettings.decoderSelection = m_Preferences->videoDecoderSelection;
    m_PresentationSettings.rendererSelection = m_Preferences->rendererSelection;
    m_PresentationSettings.effectiveWindowMode = m_Preferences->windowMode;

    // The controller UI always streams borderless, like its own fullscreen
    // window, without overwriting the saved display mode
    if (SystemProperties::isTvMode()) {
        m_PresentationSettings.effectiveWindowMode = StreamingPreferences::WM_FULLSCREEN_DESKTOP;
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "Controller UI active; using borderless desktop fullscreen for this session");
    }

    m_PresentationSettings.vrrLatencyMode = m_Preferences->vrrLatencyMode;
    m_PresentationSettings.vrrTimingOptions = m_Preferences->vrrTimingOptions();
    m_PresentationSettings.gamescopeRepaint = false; // Retired repaint experiment.
    m_PresentationSettings.gamescopeMailbox = false; // Retired Mailbox experiment.
    m_PresentationSettings.smoothVrrFrameTiming = m_Preferences->smoothVrrFrameTiming;
    m_PresentationSettings.ditheringMode = m_Preferences->ditheringMode;
    m_PresentationSettings.temporalDithering = m_Preferences->temporalDithering;
    m_PresentationSettings.ditherGrainMode = m_Preferences->ditherGrainMode;
    m_PresentationSettings.debandMode = m_Preferences->debandMode;
    m_PresentationSettings.fsr1Upscaling = m_Preferences->fsr1Upscaling;
    m_PresentationSettings.downscalingFilter = m_Preferences->downscalingFilter;
    m_PresentationSettings.fsr1RcasSharpness = m_Preferences->fsr1RcasSharpness;
    m_PresentationSettings.ls1Upscaling = m_Preferences->ls1Upscaling;
    m_PresentationSettings.ls1Sharpness = m_Preferences->ls1Sharpness;
    m_PresentationSettings.makoUpscaling = m_Preferences->makoUpscaling;
    m_PresentationSettings.makoSharpness = m_Preferences->makoSharpness;

    if (m_PresentationSettings.enableVrr) {
        m_PresentationSettings.effectiveWindowMode = StreamingPreferences::WM_FULLSCREEN_DESKTOP;
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "VRR requested at %d Hz; forcing borderless desktop fullscreen for this session",
                    m_PresentationSettings.refreshRate);
    }

    // This is session-local state.  The stored window preference remains
    // untouched, so disabling VRR for a later stream returns to that choice.
    m_IsFullScreen = m_PresentationSettings.effectiveWindowMode != StreamingPreferences::WM_WINDOWED ||
                     !WMUtils::isRunningDesktopEnvironment();

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "Presentation snapshot: V-sync %s, timestamp pacing %s, VRR requested %s, VRR enabled %s, refresh %d Hz, window mode %d",
                m_PresentationSettings.effectiveVsync ? "enabled" : "disabled",
                m_PresentationSettings.timestampPacing.enabled ? "enabled" : "disabled",
                m_Preferences->enableVrr && !m_PresentationSettings.timestampPacing.enabled ? "yes" : "no",
                m_PresentationSettings.enableVrr ? "yes" : "no",
                m_PresentationSettings.refreshRate,
                static_cast<int>(m_PresentationSettings.effectiveWindowMode));
}

void Session::applyNativeStreamMode()
{
    if (!m_Preferences->nativeResolution && !m_Preferences->nativeFps && !m_Preferences->recommendedFps) {
        return;
    }

    // The stream window opens on the display showing the Qt UI
    int displayIndex = StreamUtils::getDisplayIndexForScreen(m_QtWindow != nullptr ? m_QtWindow->screen() : nullptr);
    int width, height, refreshHz;
    StreamUtils::getDisplayOutputMode(displayIndex, width, height, refreshHz);

    if (m_Preferences->nativeResolution) {
        if (width > 0 && height > 0) {
            m_StreamConfig.width = width;
            m_StreamConfig.height = height;
        }
        else {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "Native resolution unavailable; using %dx%d",
                        m_StreamConfig.width, m_StreamConfig.height);
        }
    }

    if (m_Preferences->nativeFps) {
        if (refreshHz > 0) {
            m_StreamConfig.fps = refreshHz;
        }
        else {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "Native frame rate unavailable; using %d FPS",
                        m_StreamConfig.fps);
        }
    }
    else if (m_Preferences->recommendedFps) {
        // Where VRR can't be detected, this is the menu's VRR choice: the
        // user said the display is VRR
        const bool detectable = StreamUtils::canDetectVrr();
        const bool vrrDisplay = detectable ? StreamUtils::displayUsesVrr(displayIndex) : true;
        const int recommendedFps = m_Preferences->getRecommendedFps(refreshHz, vrrDisplay);
        if (recommendedFps > 0) {
            m_StreamConfig.fps = recommendedFps;
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "%s frame rate: %d FPS for a %d Hz %s display",
                        detectable ? "Recommended" : "VRR", recommendedFps, refreshHz,
                        vrrDisplay ? "VRR" : "fixed refresh");
        }
        else {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "Recommended frame rate unavailable; using %d FPS",
                        m_StreamConfig.fps);
        }
    }

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "Native stream mode for display %d: %dx%d at %d FPS",
                displayIndex, m_StreamConfig.width, m_StreamConfig.height, m_StreamConfig.fps);

    // The saved bitrate was sized for the settings page's placeholder mode,
    // so follow the mode actually detected here
    if (m_Preferences->autoAdjustBitrate &&
            (m_StreamConfig.width != m_Preferences->width ||
             m_StreamConfig.height != m_Preferences->height ||
             m_StreamConfig.fps != m_Preferences->fps)) {
        if (m_Preferences->videoCodecConfig == StreamingPreferences::VCC_FORCE_PYROWAVE) {
            m_StreamConfig.bitrate = StreamingPreferences::getDefaultPyroWaveBitrate(
                m_StreamConfig.width, m_StreamConfig.height, m_StreamConfig.fps,
                m_Preferences->enableYUV444, m_Preferences->enableHdr);
        }
        else {
            m_StreamConfig.bitrate = StreamingPreferences::getDefaultBitrate(
                m_StreamConfig.width, m_StreamConfig.height, m_StreamConfig.fps,
                m_Preferences->enableYUV444);
        }
    }
}

bool Session::initialize(QQuickWindow* qtWindow)
{
    m_QtWindow = qtWindow;

#ifdef Q_OS_DARWIN
    if (qEnvironmentVariableIntValue("I_WANT_BUGGY_FULLSCREEN") == 0) {
        // If we have a notch and the user specified one of the two native display modes
        // (notched or notchless), override the fullscreen mode to ensure it works as expected.
        // - SDL_HINT_VIDEO_MAC_FULLSCREEN_SPACES=0 will place the video underneath the notch
        // - SDL_HINT_VIDEO_MAC_FULLSCREEN_SPACES=1 will place the video below the notch
        bool shouldUseFullScreenSpaces = m_Preferences->windowMode != StreamingPreferences::WM_FULLSCREEN;
        SDL_DisplayMode desktopMode;
        SDL_Rect safeArea;
        for (int displayIndex = 0; StreamUtils::getNativeDesktopMode(displayIndex, &desktopMode, &safeArea); displayIndex++) {
            // Check if this display has a notch (safeArea != desktopMode)
            if (desktopMode.h != safeArea.h || desktopMode.w != safeArea.w) {
                // Check if we're trying to stream at the full native resolution (including notch)
                if (m_Preferences->width == desktopMode.w && m_Preferences->height == desktopMode.h) {
                    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                "Overriding default fullscreen mode for native fullscreen resolution");
                    shouldUseFullScreenSpaces = false;
                    break;
                }
                else if (m_Preferences->width == safeArea.w && m_Preferences->height == safeArea.h) {
                    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                "Overriding default fullscreen mode for native safe area resolution");
                    shouldUseFullScreenSpaces = true;
                    break;
                }
            }
        }

        // Using modesetting on modern versions of macOS is extremely unreliable
        // and leads to hangs, deadlocks, and other nasty stuff. The only time
        // people seem to use it is to get the full screen on notched Macs,
        // which setting SDL_HINT_VIDEO_MAC_FULLSCREEN_SPACES=1 also accomplishes
        // with much less headache.
        //
        // https://github.com/moonlight-stream/moonlight-qt/issues/973
        // https://github.com/moonlight-stream/moonlight-qt/issues/999
        // https://github.com/moonlight-stream/moonlight-qt/issues/1211
        // https://github.com/moonlight-stream/moonlight-qt/issues/1218
        SDL_SetHint(SDL_HINT_VIDEO_MAC_FULLSCREEN_SPACES, shouldUseFullScreenSpaces ? "1" : "0");
    }

    // SDL caches this hint when its Cocoa video driver starts. Adaptive-Sync
    // presentation needs native fullscreen, including on an external display;
    // the saved window preference or notch override must not select the older
    // borderless path for a requested VRR session.
    if (m_Preferences->enableVrr && m_Preferences->enableVsync && !m_Preferences->timestampPacing()) {
        SDL_SetHint(SDL_HINT_VIDEO_MAC_FULLSCREEN_SPACES, "1");
    }
#endif

    if (SDL_InitSubSystem(SDL_INIT_VIDEO) != 0) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "SDL_InitSubSystem(SDL_INIT_VIDEO) failed: %s",
                     SDL_GetError());
        return false;
    }

    // Stop text input. SDL enables it by default
    // when we initialize the video subsystem, but this
    // causes an IME popup when certain keys are held down
    // on macOS.
    SDL_StopTextInput();

    LiInitializeStreamConfiguration(&m_StreamConfig);
    m_StreamConfig.width = m_Preferences->width;
    m_StreamConfig.height = m_Preferences->height;
    m_StreamConfig.fps = m_Preferences->fps;
    m_StreamConfig.bitrate = m_Preferences->bitrateKbps;
    applyNativeStreamMode();

    int x, y, width, height;
    getWindowDimensions(x, y, width, height);

    // Create a hidden window to use for decoder initialization tests
    SDL_Window* testWindow = StreamUtils::createTestWindow();
    if (!testWindow) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "Failed to create window for hardware decode test: %s",
                     SDL_GetError());
        SDL_QuitSubSystem(SDL_INIT_VIDEO);
        return false;
    }

    // createTestWindow() normally starts on display zero.  Move it to the
    // display selected for the real streaming window before snapshotting the
    // refresh rate, otherwise a multi-monitor session could qualify VRR using
    // the wrong panel's refresh.
    SDL_SetWindowPosition(testWindow, x, y);

    qInfo() << "Server GPU:" << m_Computer->gpuModel;
    qInfo() << "Server GFE version:" << m_Computer->gfeVersion;

    LiInitializeVideoCallbacks(&m_VideoCallbacks);
    m_VideoCallbacks.setup = drSetup;

    snapshotPresentationSettings(testWindow);

#ifndef STEAM_LINK
    // Opt-in to all encryption features if we detect that the platform
    // has AES cryptography acceleration instructions and more than 2 cores.
    if (StreamUtils::hasFastAes() && SDL_GetCPUCount() > 2) {
        m_StreamConfig.encryptionFlags = ENCFLG_ALL;
    }
    else {
        // Enable audio encryption as long as we're not on Steam Link.
        // That hardware can hardly handle Opus decoding at all.
        m_StreamConfig.encryptionFlags = ENCFLG_AUDIO;
    }
#endif

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "Video bitrate: %d kbps",
                m_StreamConfig.bitrate);

    RAND_bytes(reinterpret_cast<unsigned char*>(m_StreamConfig.remoteInputAesKey),
               sizeof(m_StreamConfig.remoteInputAesKey));

    // Only the first 4 bytes are populated in the RI key IV
    RAND_bytes(reinterpret_cast<unsigned char*>(m_StreamConfig.remoteInputAesIv), 4);

    switch (m_Preferences->audioConfig)
    {
    case StreamingPreferences::AC_STEREO:
        m_StreamConfig.audioConfiguration = AUDIO_CONFIGURATION_STEREO;
        break;
    case StreamingPreferences::AC_51_SURROUND:
        m_StreamConfig.audioConfiguration = AUDIO_CONFIGURATION_51_SURROUND;
        break;
    case StreamingPreferences::AC_71_SURROUND:
        m_StreamConfig.audioConfiguration = AUDIO_CONFIGURATION_71_SURROUND;
        break;
    }

    LiInitializeAudioCallbacks(&m_AudioCallbacks);
    m_AudioCallbacks.init = arInit;
    m_AudioCallbacks.cleanup = arCleanup;
    m_AudioCallbacks.decodeAndPlaySample = arDecodeAndPlaySample;
    m_AudioCallbacks.capabilities = getAudioRendererCapabilities(m_StreamConfig.audioConfiguration);

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "Audio channel count: %d",
                CHANNEL_COUNT_FROM_AUDIO_CONFIGURATION(m_StreamConfig.audioConfiguration));
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "Audio channel mask: %X",
                CHANNEL_MASK_FROM_AUDIO_CONFIGURATION(m_StreamConfig.audioConfiguration));

    // Start with all codecs and profiles in priority order
    m_SupportedVideoFormats.append(VIDEO_FORMAT_AV1_HIGH10_444);
    m_SupportedVideoFormats.append(VIDEO_FORMAT_AV1_MAIN10);
    m_SupportedVideoFormats.append(VIDEO_FORMAT_H265_REXT10_444);
    m_SupportedVideoFormats.append(VIDEO_FORMAT_H265_MAIN10);
    m_SupportedVideoFormats.append(VIDEO_FORMAT_AV1_HIGH8_444);
    m_SupportedVideoFormats.append(VIDEO_FORMAT_AV1_MAIN8);
    m_SupportedVideoFormats.append(VIDEO_FORMAT_H265_REXT8_444);
    m_SupportedVideoFormats.append(VIDEO_FORMAT_H265);
    m_SupportedVideoFormats.append(VIDEO_FORMAT_H264_HIGH8_444);
    m_SupportedVideoFormats.append(VIDEO_FORMAT_H264);

    switch (m_Preferences->videoCodecConfig)
    {
    case StreamingPreferences::VCC_AUTO:
    {
        // Codecs are checked in order of ascending decode complexity to ensure
        // the the deprioritized list prefers lighter codecs for software decoding

        // H.264 is already the lowest priority codec, so we don't need to do
        // any probing for deprioritization for it here.

        auto hevcDA = getDecoderAvailability(testWindow,
                                             m_Preferences->videoDecoderSelection,
                                             m_Preferences->enableYUV444 ?
                                                 (m_Preferences->enableHdr ? VIDEO_FORMAT_H265_REXT10_444 : VIDEO_FORMAT_H265_REXT8_444) :
                                                 (m_Preferences->enableHdr ? VIDEO_FORMAT_H265_MAIN10 : VIDEO_FORMAT_H265),
                                             m_StreamConfig.width,
                                             m_StreamConfig.height,
                                             m_StreamConfig.fps);
        if (hevcDA == DecoderAvailability::None && m_Preferences->enableHdr) {
            // Remove all 10-bit HEVC profiles
            m_SupportedVideoFormats.removeByMask(VIDEO_FORMAT_MASK_H265 & VIDEO_FORMAT_MASK_10BIT);

            // Check if we have 10-bit AV1 support
            auto av1DA = getDecoderAvailability(testWindow,
                                                m_Preferences->videoDecoderSelection,
                                                m_Preferences->enableYUV444 ? VIDEO_FORMAT_AV1_HIGH10_444 : VIDEO_FORMAT_AV1_MAIN10,
                                                m_StreamConfig.width,
                                                m_StreamConfig.height,
                                                m_StreamConfig.fps);
            if (av1DA == DecoderAvailability::None) {
                // Remove all 10-bit AV1 profiles
                m_SupportedVideoFormats.removeByMask(VIDEO_FORMAT_MASK_AV1 & VIDEO_FORMAT_MASK_10BIT);

                // There are no available 10-bit profiles, so reprobe for 8-bit HEVC
                // and we'll proceed as normal for an SDR streaming scenario.
                SDL_assert(!(m_SupportedVideoFormats & VIDEO_FORMAT_MASK_10BIT));
                hevcDA = getDecoderAvailability(testWindow,
                                                m_Preferences->videoDecoderSelection,
                                                m_Preferences->enableYUV444 ? VIDEO_FORMAT_H265_REXT8_444 : VIDEO_FORMAT_H265,
                                                m_StreamConfig.width,
                                                m_StreamConfig.height,
                                                m_StreamConfig.fps);
            }
        }

        if (hevcDA != DecoderAvailability::Hardware) {
            // Deprioritize HEVC unless the user forced software decoding and enabled HDR.
            // We need HEVC in that case because we cannot support 10-bit content with H.264,
            // which would ordinarily be prioritized for software decoding performance.
            if (m_Preferences->videoDecoderSelection != StreamingPreferences::VDS_FORCE_SOFTWARE || !m_Preferences->enableHdr) {
                m_SupportedVideoFormats.deprioritizeByMask(VIDEO_FORMAT_MASK_H265);
            }
        }

        // Deprioritize AV1 unless we can't hardware decode HEVC, and have HDR enabled
        // or we're on Windows or a non-x86 Linux/BSD.
        //
        // Normally, we'd assume hardware that can't decode HEVC definitely can't decode
        // AV1 either, and we wouldn't even bother probing for AV1 support. However, some
        // Windows business systems have HEVC support disabled in firmware from the factory,
        // yet they can still decode AV1 in hardware. To avoid falling back to H.264 on
        // these systems, we don't deprioritize AV1. This firmware-based HEVC licensing
        // behavior seems to be unique to Windows, and Linux on the same system is able
        // to decode HEVC in hardware normally using VAAPI.
        // https://www.reddit.com/r/GeForceNOW/comments/1omsckt/psa_be_wary_of_purchasing_dell_computers_with/
        //
        // Some embedded Linux platforms have incomplete V4L2 decoding support which can
        // lead to unusual cases where a system might support H.264 and AV1 but not HEVC,
        // even if the underlying hardware supports all three. RK3588 is an example of
        // such a SoC. To handle this situation, we will also probe for AV1 if we're on
        // a non-x86 non-macOS UNIX system.
        //
        // We want to keep AV1 at the top of the list for HDR with software decoding
        // because dav1d is higher performance than FFmpeg's HEVC software decoder.
        if (hevcDA == DecoderAvailability::Hardware
#if !defined(Q_OS_WIN32) && (!(defined(Q_OS_UNIX) && !defined(Q_OS_DARWIN)) || defined(Q_PROCESSOR_X86))
            || !m_Preferences->enableHdr
#endif
            ) {
            m_SupportedVideoFormats.deprioritizeByMask(VIDEO_FORMAT_MASK_AV1);
        }
        else if (!m_Preferences->enableHdr &&
                   getDecoderAvailability(testWindow,
                                          m_Preferences->videoDecoderSelection,
                                          m_Preferences->enableYUV444 ? VIDEO_FORMAT_AV1_HIGH8_444 : VIDEO_FORMAT_AV1_MAIN8,
                                          m_StreamConfig.width,
                                          m_StreamConfig.height,
                                          m_StreamConfig.fps) != DecoderAvailability::Hardware) {
            m_SupportedVideoFormats.deprioritizeByMask(VIDEO_FORMAT_MASK_AV1);
        }

#ifdef Q_OS_DARWIN
        {
            // Prior to GFE 3.11, GFE did not allow us to constrain
            // the number of reference frames, so we have to fixup the SPS
            // to allow decoding via VideoToolbox on macOS. Since we don't
            // have fixup code for HEVC, just avoid it if GFE is too old.
            QVector<int> gfeVersion = NvHTTP::parseQuad(m_Computer->gfeVersion);
            if (gfeVersion.value(0) < 3 ||
                (gfeVersion.value(0) == 3 && gfeVersion.value(1) < 11)) {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "Disabling HEVC on macOS due to old GFE version");
                m_SupportedVideoFormats.removeByMask(VIDEO_FORMAT_MASK_H265);
            }
        }
#endif
        break;
    }
    case StreamingPreferences::VCC_FORCE_H264:
        m_SupportedVideoFormats.removeByMask(~VIDEO_FORMAT_MASK_H264);
        break;
    case StreamingPreferences::VCC_FORCE_HEVC:
    case StreamingPreferences::VCC_FORCE_HEVC_HDR_DEPRECATED:
        m_SupportedVideoFormats.removeByMask(~VIDEO_FORMAT_MASK_H265);
        break;
    case StreamingPreferences::VCC_FORCE_AV1:
        // We'll try to fall back to HEVC first if AV1 fails. We'd rather not fall back
        // straight to H.264 if the user asked for AV1 and the host doesn't support it.
        m_SupportedVideoFormats.removeByMask(~(VIDEO_FORMAT_MASK_AV1 | VIDEO_FORMAT_MASK_H265));
        break;
    case StreamingPreferences::VCC_FORCE_PYROWAVE:
        // PyroWave is only ever used on request, since it needs a wired link with
        // hundreds of Mbps to spare. H.264 remains the fallback for other hosts.
        // The 4:4:4 and 10-bit profiles are masked below like the other codecs'.
        m_SupportedVideoFormats.removeByMask(~VIDEO_FORMAT_MASK_H264);
        m_SupportedVideoFormats.prepend(VIDEO_FORMAT_PYROWAVE);
        m_SupportedVideoFormats.prepend(VIDEO_FORMAT_PYROWAVE_444);
        m_SupportedVideoFormats.prepend(VIDEO_FORMAT_PYROWAVE_HDR10);
        m_SupportedVideoFormats.prepend(VIDEO_FORMAT_PYROWAVE_HDR10_444);
        break;
    }

    // NB: Since deprioritization puts codecs in reverse order (at the bottom of the list),
    // we want to deprioritize for the most critical attributes last to ensure they are the
    // lowest priority codecs during server negotiation. Here we do that with YUV 4:4:4 and
    // HDR to ensure we never pick a codec profile that doesn't meet the user's requirement
    // if we can avoid it.

    // Mask off YUV 4:4:4 codecs if the option is not enabled
    if (!m_Preferences->enableYUV444) {
        m_SupportedVideoFormats.removeByMask(VIDEO_FORMAT_MASK_YUV444);
    }
    else {
        // Deprioritize YUV 4:2:0 codecs if the user wants YUV 4:4:4
        //
        // NB: Since this happens first before deprioritizing HDR, we will
        // pick a YUV 4:4:4 profile instead of a 10-bit profile if they
        // aren't both available together for any codec.
        m_SupportedVideoFormats.deprioritizeByMask(~VIDEO_FORMAT_MASK_YUV444);
    }

    // Mask off 10-bit codecs if HDR is not enabled
    if (!m_Preferences->enableHdr) {
        m_SupportedVideoFormats.removeByMask(VIDEO_FORMAT_MASK_10BIT);
    }
    else {
        // Deprioritize 8-bit codecs if HDR is enabled
        m_SupportedVideoFormats.deprioritizeByMask(~VIDEO_FORMAT_MASK_10BIT);
    }

    if (m_PresentationSettings.enableVrr) {
        // The session snapshot has already established that this is an active
        // VRR request.  Do not overwrite the saved mode, but always create the
        // streaming window in the compatible borderless mode.
        m_FullScreenFlag = SDL_WINDOW_FULLSCREEN_DESKTOP;
    }
    else {
        switch (m_PresentationSettings.effectiveWindowMode)
        {
        default:
            // Normally we'd default to fullscreen desktop when starting in windowed
            // mode, but in the case of a slow GPU, we want to use real fullscreen
            // to allow the display to assist with the video scaling work.
            if (WMUtils::isGpuSlow()) {
                m_FullScreenFlag = SDL_WINDOW_FULLSCREEN;
                break;
            }
            // Fall-through
        case StreamingPreferences::WM_FULLSCREEN_DESKTOP:
            // Only use full-screen desktop mode if we're running a desktop environment
            if (WMUtils::isRunningDesktopEnvironment()) {
                m_FullScreenFlag = SDL_WINDOW_FULLSCREEN_DESKTOP;
                break;
            }
            // Fall-through
        case StreamingPreferences::WM_FULLSCREEN:
#ifdef Q_OS_DARWIN
            if (qEnvironmentVariableIntValue("I_WANT_BUGGY_FULLSCREEN") == 0) {
                // Don't use "real" fullscreen on macOS by default. See comments above.
                m_FullScreenFlag = SDL_WINDOW_FULLSCREEN_DESKTOP;
            }
            else {
                m_FullScreenFlag = SDL_WINDOW_FULLSCREEN;
            }
#else
            m_FullScreenFlag = SDL_WINDOW_FULLSCREEN;
#endif
            break;
        }
    }

#if !SDL_VERSION_ATLEAST(2, 0, 11)
    // HACK: Using a full-screen window breaks mouse capture on the Pi's LXDE
    // GUI environment. Force the session to use windowed mode (which won't
    // really matter anyway because the MMAL renderer always draws full-screen).
    if (!m_PresentationSettings.enableVrr && qgetenv("DESKTOP_SESSION") == "LXDE-pi") {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "Forcing windowed mode on LXDE-Pi");
        m_FullScreenFlag = 0;
    }
#endif

    // Snapshot an alternative codec before force-AV1 validation removes it.
    // Match HDR/chroma and require hardware decoding at this stream size.
    m_HevcPacingAlternative = (m_SupportedVideoFormats & VIDEO_FORMAT_MASK_AV1) &&
        m_Computer->maxLumaPixelsHEVC != 0 &&
        getDecoderAvailability(testWindow, m_Preferences->videoDecoderSelection,
            m_Preferences->enableYUV444 ?
                (m_Preferences->enableHdr ? VIDEO_FORMAT_H265_REXT10_444 : VIDEO_FORMAT_H265_REXT8_444) :
                (m_Preferences->enableHdr ? VIDEO_FORMAT_H265_MAIN10 : VIDEO_FORMAT_H265),
            m_StreamConfig.width, m_StreamConfig.height, m_StreamConfig.fps) == DecoderAvailability::Hardware;

    // Check for validation errors/warnings and emit
    // signals for them, if appropriate
    bool ret = validateLaunch(testWindow);

    if (ret) {
        // Video format is now locked in
        m_StreamConfig.supportedVideoFormats = m_SupportedVideoFormats.front();

        // Populate decoder-dependent properties.
        // Must be done after validateLaunch() since m_StreamConfig is finalized.
        ret = populateDecoderProperties(testWindow, m_StreamConfig.fps);
    }

    SDL_DestroyWindow(testWindow);

    if (!ret) {
        SDL_QuitSubSystem(SDL_INIT_VIDEO);
        return false;
    }

    return true;
}

void Session::emitLaunchWarning(QString text)
{
    if (m_Preferences->configurationWarnings) {
        // Queue this launch warning to be displayed after validation
        m_LaunchWarnings.append(text);
        emit launchWarningsChanged();
    }
}

bool Session::validateLaunch(SDL_Window* testWindow)
{
    if (!m_Computer->isSupportedServerVersion) {
        emit displayLaunchError(tr("The version of GeForce Experience on %1 is not supported by this build of Moonlight. You must update Moonlight to stream from %1.").arg(m_Computer->name));
        return false;
    }

    if (m_Preferences->enableVrr && !m_Preferences->timestampPacing() && m_Preferences->effectiveVsync() &&
            m_Preferences->ultraLowLatencyVrr && !m_PresentationSettings.ultraLowLatencyVrr
#if defined(Q_OS_DARWIN) && defined(HAVE_FFMPEG)
            && false // macOS qualifies its real fullscreen window in start().
#endif
            ) {
#if defined(Q_OS_WIN)
        emitLaunchWarning(tr("Ultra Low Latency VRR is not supported on this display or system. Upgrade to Windows 11 or later if needed; a supported GPU and driver are also required. Low-latency presentation will not be used."));
#elif defined(Q_OS_LINUX)
        if (StreamUtils::isSteamOS()) {
            if (qgetenv("XDG_CURRENT_DESKTOP").toLower().split(':').contains("gamescope")) {
                emitLaunchWarning(tr("Ultra Low Latency VRR is not supported on this display or system. Upgrade to SteamOS 3.10 or later if needed; a supported GPU and driver are also required. Low-latency presentation will not be used."));
            }
            else {
                emitLaunchWarning(tr("Ultra Low Latency VRR is not supported on this display or system. Upgrade to SteamOS 3.10 or later if needed. Desktop Mode also requires Wayland, a compatible Vulkan driver, and compositor commit timing enabled in the desktop session. Low-latency presentation will not be used."));
            }
        }
        else if (qgetenv("XDG_CURRENT_DESKTOP").toLower().split(':').contains("kde")) {
            emitLaunchWarning(tr("Ultra Low Latency VRR is not supported on this display or system. KDE Plasma 6.8 or newer and a compatible Vulkan driver are recommended. Desktop commit timing must also be enabled. Low-latency presentation will not be used."));
        }
        else {
            emitLaunchWarning(tr("Ultra Low Latency VRR is not supported on this display or system. A Wayland compositor, GPU, and driver that support scheduled Vulkan presentation are required. Low-latency presentation will not be used."));
        }
#else
        emitLaunchWarning(tr("Ultra Low Latency VRR is not supported on this display or system. Low-latency presentation will not be used."));
#endif
    }

    if (m_Preferences->absoluteMouseMode && !m_App.isAppCollectorGame) {
        emitLaunchWarning(tr("Your selection to enable remote desktop mouse mode may cause problems in games."));
    }

    if (m_Preferences->videoDecoderSelection == StreamingPreferences::VDS_FORCE_SOFTWARE) {
        emitLaunchWarning(tr("Your settings selection to force software decoding may cause poor streaming performance."));
    }

    if (m_SupportedVideoFormats & VIDEO_FORMAT_MASK_PYROWAVE) {
        if (!(m_Computer->serverCodecModeSupport & SCM_PYROWAVE)) {
            emitLaunchWarning(tr("Your host PC doesn't support PyroWave. Using H.264 instead."));
            m_SupportedVideoFormats.removeByMask(VIDEO_FORMAT_MASK_PYROWAVE);
        }
        else if (getDecoderAvailability(testWindow,
                                        StreamingPreferences::VDS_FORCE_HARDWARE,
                                        m_SupportedVideoFormats.front(),
                                        m_StreamConfig.width,
                                        m_StreamConfig.height,
                                        m_StreamConfig.fps) == DecoderAvailability::None) {
            emitLaunchWarning(tr("This PC's GPU driver can't decode PyroWave. Using H.264 instead."));
            m_SupportedVideoFormats.removeByMask(VIDEO_FORMAT_MASK_PYROWAVE);
        }
        else {
            const int hostLinkMbps = int(m_Computer->pyrowaveHostLinkMbps);
            if (hostLinkMbps > 0 && m_StreamConfig.bitrate > hostLinkMbps * 1000) {
                emitLaunchWarning(tr("PyroWave is set to %1 Mbps, but the host's %2 Mbps wired link carries at most %3 Mbps including FEC and headers. Lower the bitrate or run calibration.")
                                  .arg(m_StreamConfig.bitrate / 1000).arg(hostLinkMbps).arg(hostLinkMbps));
            }
            const int clientLinkMbps = NetworkBuffers::routedWiredLinkMbps(
                QHostAddress(m_Computer->activeAddress.address()));
            if (clientLinkMbps > 0 && m_StreamConfig.bitrate > clientLinkMbps * 1000) {
                emitLaunchWarning(tr("PyroWave is set to %1 Mbps, but this PC's %2 Mbps wired link carries at most %3 Mbps including FEC and headers. Lower the bitrate or run calibration.")
                                  .arg(m_StreamConfig.bitrate / 1000).arg(clientLinkMbps).arg(clientLinkMbps));
            }
            const QString bufferWarning = NetworkBuffers::launchWarning();
            if (!bufferWarning.isEmpty()) {
                emitLaunchWarning(bufferWarning);
            }
        }
    }

    if (m_SupportedVideoFormats & VIDEO_FORMAT_MASK_AV1) {
        if (m_SupportedVideoFormats.maskByServerCodecModes(m_Computer->serverCodecModeSupport & SCM_MASK_AV1) == 0) {
            if (m_Preferences->videoCodecConfig == StreamingPreferences::VCC_FORCE_AV1) {
                emitLaunchWarning(tr("Your host software or GPU doesn't support encoding AV1."));
            }

            // Moonlight-common-c will handle this case already, but we want
            // to set this explicitly here so we can do our hardware acceleration
            // check below.
            m_SupportedVideoFormats.removeByMask(VIDEO_FORMAT_MASK_AV1);
        }
        else {
            if (!m_Preferences->enableHdr && // HDR is checked below
                 m_Preferences->videoDecoderSelection == StreamingPreferences::VDS_AUTO && // Force hardware decoding checked below
                 m_Preferences->videoCodecConfig != StreamingPreferences::VCC_AUTO && // Auto VCC is already checked in initialize()
                 getDecoderAvailability(testWindow,
                                        m_Preferences->videoDecoderSelection,
                                        VIDEO_FORMAT_AV1_MAIN8,
                                        m_StreamConfig.width,
                                        m_StreamConfig.height,
                                        m_StreamConfig.fps) != DecoderAvailability::Hardware) {
                emitLaunchWarning(tr("Using software decoding due to your selection to force AV1 without GPU support. This may cause poor streaming performance."));
            }

            if (m_Preferences->videoCodecConfig == StreamingPreferences::VCC_FORCE_AV1) {
                m_SupportedVideoFormats.removeByMask(~VIDEO_FORMAT_MASK_AV1);
            }
        }
    }

    if (m_SupportedVideoFormats & VIDEO_FORMAT_MASK_H265) {
        if (m_Computer->maxLumaPixelsHEVC == 0) {
            if (m_Preferences->videoCodecConfig == StreamingPreferences::VCC_FORCE_HEVC) {
                emitLaunchWarning(tr("Your host PC doesn't support encoding HEVC."));
            }

            // Moonlight-common-c will handle this case already, but we want
            // to set this explicitly here so we can do our hardware acceleration
            // check below.
            m_SupportedVideoFormats.removeByMask(VIDEO_FORMAT_MASK_H265);
        }
        else {
            if (!m_Preferences->enableHdr && // HDR is checked below
                 m_Preferences->videoDecoderSelection == StreamingPreferences::VDS_AUTO && // Force hardware decoding checked below
                 m_Preferences->videoCodecConfig != StreamingPreferences::VCC_AUTO && // Auto VCC is already checked in initialize()
                 getDecoderAvailability(testWindow,
                                        m_Preferences->videoDecoderSelection,
                                        VIDEO_FORMAT_H265,
                                        m_StreamConfig.width,
                                        m_StreamConfig.height,
                                        m_StreamConfig.fps) != DecoderAvailability::Hardware) {
                emitLaunchWarning(tr("Using software decoding due to your selection to force HEVC without GPU support. This may cause poor streaming performance."));
            }

            if (m_Preferences->videoCodecConfig == StreamingPreferences::VCC_FORCE_HEVC) {
                m_SupportedVideoFormats.removeByMask(~VIDEO_FORMAT_MASK_H265);
            }
        }
    }

    if (!(m_SupportedVideoFormats & ~VIDEO_FORMAT_MASK_H264) &&
            m_Preferences->videoDecoderSelection == StreamingPreferences::VDS_AUTO &&
            getDecoderAvailability(testWindow,
                                   m_Preferences->videoDecoderSelection,
                                   VIDEO_FORMAT_H264,
                                   m_StreamConfig.width,
                                   m_StreamConfig.height,
                                   m_StreamConfig.fps) != DecoderAvailability::Hardware) {

        if (m_Preferences->videoCodecConfig == StreamingPreferences::VCC_FORCE_H264) {
            emitLaunchWarning(tr("Using software decoding due to your selection to force H.264 without GPU support. This may cause poor streaming performance."));
        }
        else {
            if (m_Computer->maxLumaPixelsHEVC == 0 &&
                    getDecoderAvailability(testWindow,
                                           m_Preferences->videoDecoderSelection,
                                           VIDEO_FORMAT_H265,
                                           m_StreamConfig.width,
                                           m_StreamConfig.height,
                                           m_StreamConfig.fps) == DecoderAvailability::Hardware) {
                emitLaunchWarning(tr("Your host PC and client PC don't support the same video codecs. This may cause poor streaming performance."));
            }
            else {
                emitLaunchWarning(tr("Your client GPU doesn't support H.264 decoding. This may cause poor streaming performance."));
            }
        }
    }

    if (m_Preferences->enableHdr) {
        if (m_Preferences->videoCodecConfig == StreamingPreferences::VCC_FORCE_H264) {
            emitLaunchWarning(tr("HDR is not supported using the H.264 codec."));
            m_SupportedVideoFormats.removeByMask(VIDEO_FORMAT_MASK_10BIT);
        }
        else if (!(m_SupportedVideoFormats & VIDEO_FORMAT_MASK_10BIT)) {
            emitLaunchWarning(tr("This PC's GPU doesn't support 10-bit HEVC or AV1 decoding for HDR streaming."));
        }
        // Check that the server GPU supports HDR
        else if (m_SupportedVideoFormats.maskByServerCodecModes(m_Computer->serverCodecModeSupport & SCM_MASK_10BIT) == 0) {
            emitLaunchWarning(tr("Your host PC doesn't support HDR streaming."));
            m_SupportedVideoFormats.removeByMask(VIDEO_FORMAT_MASK_10BIT);
        }
        else if (m_Preferences->videoCodecConfig != StreamingPreferences::VCC_AUTO) { // Auto was already checked during init
            bool displayedHdrSoftwareDecodeWarning = false;

            // Check that the available HDR-capable codecs on the client and server are compatible
            if (m_SupportedVideoFormats.maskByServerCodecModes(m_Computer->serverCodecModeSupport & SCM_AV1_MAIN10)) {
                auto da = getDecoderAvailability(testWindow,
                                                 m_Preferences->videoDecoderSelection,
                                                 VIDEO_FORMAT_AV1_MAIN10,
                                                 m_StreamConfig.width,
                                                 m_StreamConfig.height,
                                                 m_StreamConfig.fps);
                if (da == DecoderAvailability::None) {
                    emitLaunchWarning(tr("This PC's GPU doesn't support AV1 Main10 decoding for HDR streaming."));
                    m_SupportedVideoFormats.removeByMask(VIDEO_FORMAT_AV1_MAIN10);
                }
                else if (da == DecoderAvailability::Software &&
                           m_Preferences->videoDecoderSelection != StreamingPreferences::VDS_FORCE_SOFTWARE &&
                           !displayedHdrSoftwareDecodeWarning) {
                    emitLaunchWarning(tr("Using software decoding due to your selection to force HDR without GPU support. This may cause poor streaming performance."));
                    displayedHdrSoftwareDecodeWarning = true;
                }
            }
            if (m_SupportedVideoFormats.maskByServerCodecModes(m_Computer->serverCodecModeSupport & SCM_HEVC_MAIN10)) {
                auto da = getDecoderAvailability(testWindow,
                                                 m_Preferences->videoDecoderSelection,
                                                 VIDEO_FORMAT_H265_MAIN10,
                                                 m_StreamConfig.width,
                                                 m_StreamConfig.height,
                                                 m_StreamConfig.fps);
                if (da == DecoderAvailability::None) {
                    emitLaunchWarning(tr("This PC's GPU doesn't support HEVC Main10 decoding for HDR streaming."));
                    m_SupportedVideoFormats.removeByMask(VIDEO_FORMAT_H265_MAIN10);
                }
                else if (da == DecoderAvailability::Software &&
                         m_Preferences->videoDecoderSelection != StreamingPreferences::VDS_FORCE_SOFTWARE &&
                         !displayedHdrSoftwareDecodeWarning) {
                    emitLaunchWarning(tr("Using software decoding due to your selection to force HDR without GPU support. This may cause poor streaming performance."));
                    displayedHdrSoftwareDecodeWarning = true;
                }
            }
        }

        // Check for compatibility between server and client codecs
        if ((m_SupportedVideoFormats & VIDEO_FORMAT_MASK_10BIT) && // Ignore this check if we already failed one above
            !(m_SupportedVideoFormats.maskByServerCodecModes(m_Computer->serverCodecModeSupport) & VIDEO_FORMAT_MASK_10BIT)) {
            emitLaunchWarning(tr("Your host PC and client PC don't support the same HDR video codecs."));
            m_SupportedVideoFormats.removeByMask(VIDEO_FORMAT_MASK_10BIT);
        }
    }

    if (m_Preferences->enableYUV444) {
        if (!(m_Computer->serverCodecModeSupport & SCM_MASK_YUV444)) {
            emitLaunchWarning(tr("Your host PC doesn't support YUV 4:4:4 streaming."));
            m_SupportedVideoFormats.removeByMask(VIDEO_FORMAT_MASK_YUV444);
        }
        else {
            m_SupportedVideoFormats.removeByMask(~m_SupportedVideoFormats.maskByServerCodecModes(m_Computer->serverCodecModeSupport));

            if (!m_SupportedVideoFormats.isEmpty() &&
                !(m_SupportedVideoFormats.front() & VIDEO_FORMAT_MASK_YUV444)) {
                emitLaunchWarning(tr("Your host PC doesn't support YUV 4:4:4 streaming for selected video codec."));
            }
            else if (m_Preferences->videoDecoderSelection != StreamingPreferences::VDS_FORCE_SOFTWARE) {
                while (!m_SupportedVideoFormats.isEmpty() &&
                       (m_SupportedVideoFormats.front() & VIDEO_FORMAT_MASK_YUV444) &&
                       getDecoderAvailability(testWindow,
                                              m_Preferences->videoDecoderSelection,
                                              m_SupportedVideoFormats.front(),
                                              m_StreamConfig.width,
                                              m_StreamConfig.height,
                                              m_StreamConfig.fps) != DecoderAvailability::Hardware) {
                    if (m_Preferences->videoDecoderSelection == StreamingPreferences::VDS_FORCE_HARDWARE) {
                        m_SupportedVideoFormats.removeFirst();
                    }
                    else {
                        emitLaunchWarning(tr("Using software decoding due to your selection to force YUV 4:4:4 without GPU support. This may cause poor streaming performance."));
                        break;
                    }
                }
                if (!m_SupportedVideoFormats.isEmpty() &&
                    !(m_SupportedVideoFormats.front() & VIDEO_FORMAT_MASK_YUV444)) {
                    emitLaunchWarning(tr("This PC's GPU doesn't support YUV 4:4:4 decoding for selected video codec."));
                }
            }
        }
    }

    if (m_StreamConfig.width >= 3840) {
        // Only allow 4K on GFE 3.x+
        if (m_Computer->gfeVersion.isEmpty() || m_Computer->gfeVersion.startsWith("2.")) {
            emitLaunchWarning(tr("GeForce Experience 3.0 or higher is required for 4K streaming."));

            m_StreamConfig.width = 1920;
            m_StreamConfig.height = 1080;
        }
    }

    // Test if audio works at the specified audio configuration
    bool audioTestPassed = testAudio(m_StreamConfig.audioConfiguration);

    // Gracefully degrade to stereo if surround sound doesn't work
    if (!audioTestPassed && CHANNEL_COUNT_FROM_AUDIO_CONFIGURATION(m_StreamConfig.audioConfiguration) > 2) {
        audioTestPassed = testAudio(AUDIO_CONFIGURATION_STEREO);
        if (audioTestPassed) {
            m_StreamConfig.audioConfiguration = AUDIO_CONFIGURATION_STEREO;
            emitLaunchWarning(tr("Your selected surround sound setting is not supported by the current audio device."));
        }
    }

    // If nothing worked, warn the user that audio will not work
    if (!audioTestPassed) {
        emitLaunchWarning(tr("Failed to open audio device. Audio will be unavailable during this session."));
    }

    // Check for unmapped gamepads
    if (!SdlInputHandler::getUnmappedGamepads().isEmpty()) {
        emitLaunchWarning(tr("An attached gamepad has no mapping and won't be usable. Visit the Moonlight help to resolve this."));
    }

    // If we removed all codecs with the checks above, use H.264 as the codec of last resort.
    if (m_SupportedVideoFormats.empty()) {
        m_SupportedVideoFormats.append(VIDEO_FORMAT_H264);
    }

    // NVENC will fail to initialize when any dimension exceeds 4096 using:
    // - H.264 on all versions of NVENC
    // - HEVC prior to Pascal
    //
    // However, if we aren't using Nvidia hosting software, don't assume anything about
    // encoding capabilities by using HEVC Main 10 support. It will likely be wrong.
    if ((m_StreamConfig.width > 4096 || m_StreamConfig.height > 4096) && m_Computer->isNvidiaServerSoftware) {
        // Pascal added support for 8K HEVC encoding support. Maxwell 2 could encode HEVC but only up to 4K.
        // We can't directly identify Pascal, but we can look for HEVC Main10 which was added in the same generation.
        if (m_Computer->maxLumaPixelsHEVC == 0 || !(m_Computer->serverCodecModeSupport & SCM_HEVC_MAIN10)) {
            emit displayLaunchError(tr("Your host PC's GPU doesn't support streaming video resolutions over 4K."));
            return false;
        }
        else if ((m_SupportedVideoFormats & ~VIDEO_FORMAT_MASK_H264) == 0) {
            emit displayLaunchError(tr("Video resolutions over 4K are not supported by the H.264 codec."));
            return false;
        }
    }

    if (m_Preferences->videoDecoderSelection == StreamingPreferences::VDS_FORCE_HARDWARE &&
            !(m_SupportedVideoFormats & VIDEO_FORMAT_MASK_10BIT) && // HDR was already checked for hardware decode support above
            getDecoderAvailability(testWindow,
                                   m_Preferences->videoDecoderSelection,
                                   m_SupportedVideoFormats.front(),
                                   m_StreamConfig.width,
                                   m_StreamConfig.height,
                                   m_StreamConfig.fps) != DecoderAvailability::Hardware) {
        if (m_Preferences->videoCodecConfig == StreamingPreferences::VCC_AUTO) {
            emit displayLaunchError(tr("Your selection to force hardware decoding cannot be satisfied due to missing hardware decoding support on this PC's GPU."));
        }
        else {
            emit displayLaunchError(tr("Your codec selection and force hardware decoding setting are not compatible. This PC's GPU lacks support for decoding your chosen codec."));
        }

        // Fail the launch, because we won't manage to get a decoder for the actual stream
        return false;
    }

    return true;
}


class DeferredSessionCleanupTask : public QRunnable
{
public:
    DeferredSessionCleanupTask(Session* session) :
        m_Session(session) {}

private:
    virtual ~DeferredSessionCleanupTask() override
    {
        // Allow another session to start now that we're cleaned up
        Session::s_ActiveSession = nullptr;
        Session::s_ActiveSessionSemaphore.release();

        // Notify that the session is ready to be cleaned up
        emit m_Session->readyForDeletion();
    }

    void run() override
    {
        // Only quit the running app if our session terminated gracefully,
        // and never when the stream is about to resume it
        bool shouldQuit =
                !m_Session->m_UnexpectedTermination &&
                !m_Session->m_RestartRequested &&
                (m_Session->m_Preferences->quitAppAfter ||
                 m_Session->m_QuitHostAppRequested);

        // Notify the UI
        if (shouldQuit) {
            emit m_Session->quitStarting();
        }
        else {
            emit m_Session->sessionFinished(m_Session->m_PortTestResults);
        }

        // The video decoder must already be destroyed, since it could
        // try to interact with APIs that can only be called between
        // LiStartConnection() and LiStopConnection().
        SDL_assert(m_Session->m_VideoDecoder == nullptr);

        // Finish cleanup of the connection state
        LiStopConnection();

        // Perform a best-effort app quit
        if (shouldQuit) {
            NvHTTP http(m_Session->m_Computer);

            // Logging is already done inside NvHTTP
            try {
                http.quitApp();
            } catch (const GfeHttpResponseException&) {
            } catch (const QtNetworkReplyException&) {
            }

            // Session is finished now
            emit m_Session->sessionFinished(m_Session->m_PortTestResults);
        }

        // Exit the entire program if requested
        if (m_Session->m_DiagnosticCapture) {
            Utils::flushLogs();
            m_Session->m_DiagnosticCapture.reset();
        }

        if (m_Session->m_ShouldExit) {
            if (QCoreApplication* app = QCoreApplication::instance()) {
                QMetaObject::invokeMethod(app, []() {
                    QCoreApplication::quit();
                }, Qt::QueuedConnection);
            }
        }
    }

    Session* m_Session;
};

int Session::getWindowDimensions(int& x, int& y, int& width, int& height)
{
    int displayIndex = 0;

    if (m_Window != nullptr) {
        displayIndex = SDL_GetWindowDisplayIndex(m_Window);
        SDL_assert(displayIndex >= 0);
    }
    // Create our window on the same display that Qt's UI
    // was being displayed on.
    else {
        Q_ASSERT(m_QtWindow != nullptr);
        if (m_QtWindow != nullptr) {
            displayIndex = StreamUtils::getDisplayIndexForScreen(m_QtWindow->screen());
        }
    }

    // Get the usable display bounds
    SDL_Rect usableBounds;
    if (SDL_GetDisplayUsableBounds(displayIndex, &usableBounds) != 0) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "SDL_GetDisplayUsableBounds() failed: %s",
                     SDL_GetError());
        SDL_zero(usableBounds);
    }

    // Use the usable display bounds if they are valid
    if (usableBounds.w != 0 &&
            WMUtils::hasDisplayUsableBounds() &&
            m_StreamConfig.width <= usableBounds.w &&
            m_StreamConfig.height <= usableBounds.h) {
        // We fit pixel-perfect in the usable area, so don't scale at all
        width = m_StreamConfig.width;
        height = m_StreamConfig.height;
    }
    else if (usableBounds.w != 0 || SDL_GetDisplayBounds(displayIndex, &usableBounds) == 0) {
        // Otherwise, use 80% of usable bounds and preserve aspect ratio
        SDL_Rect src, dst;
        src.x = src.y = dst.x = dst.y = 0;
        src.w = m_StreamConfig.width;
        src.h = m_StreamConfig.height;

        dst.w = ((int)(usableBounds.w * 0.80f)) & ~0x1;  // even width
        dst.h = ((int)(usableBounds.h * 0.80f)) & ~0x1;  // even height

        StreamUtils::scaleSourceToDestinationSurface(&src, &dst);

        // Only scale the size down, never up
        if (m_StreamConfig.width >= dst.w || m_StreamConfig.height >= dst.h) {
            width = dst.w;
            height = dst.h;
        }
        else {
            width = m_StreamConfig.width;
            height = m_StreamConfig.height;
        }
    }
    else {
        // Oh well, hope for the best
        width = m_StreamConfig.width;
        height = m_StreamConfig.height;
    }

    x = y = SDL_WINDOWPOS_CENTERED_DISPLAY(displayIndex);
    return displayIndex;
}

SDL_Window* Session::createStreamWindow(int x, int y, int width, int height, Uint32 flags)
{
    // macOS features the app name in the menu bar and the document name in the title bar.
#ifdef Q_OS_DARWIN
    const auto name = m_Computer->name.toUtf8();
#else
    const auto name = (m_Computer->name + " - Moonlight").toUtf8();
#endif
    auto* window = SDL_CreateWindow(name.constData(), x, y, width, height,
                                    flags | StreamUtils::getPlatformWindowFlags());
    if (!window) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "SDL_CreateWindow() failed with platform flags: %s", SDL_GetError());
        window = SDL_CreateWindow(name.constData(), x, y, width, height, flags);
    }
    return window;
}

#if defined(Q_OS_DARWIN) && defined(HAVE_FFMPEG)
void Session::qualifyMacUltraLowLatencyVrr()
{
    const int refresh = m_PresentationSettings.refreshRate;
    const int fps = m_StreamConfig.fps;
    if (!m_PresentationSettings.enableVrr || fps <= 0 ||
            (m_PresentationSettings.rendererSelection != StreamingPreferences::RS_AUTO &&
             m_PresentationSettings.rendererSelection != StreamingPreferences::RS_METAL)) {
        return;
    }

    int x, y, width, height;
    const int displayIndex = getWindowDimensions(x, y, width, height);
    m_MacUltraLowLatencyTarget = queryMacDisplayTimingForDisplay(displayIndex);
    if (m_MacUltraLowLatencyTarget.maximumFramesPerSecond != refresh ||
            !m_MacUltraLowLatencyTarget.supportsExternalVariableRefreshRate(fps)) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "Ultra Low Latency VRR: selected display does not expose an external VRR range for %d FPS",
                    fps);
        return;
    }

    // Keep this exact window for playback. A hidden window cannot enter
    // native Spaces fullscreen or establish that Metal can acquire a drawable.
    m_Window = createStreamWindow(x, y, width, height, SDL_WINDOW_ALLOW_HIGHDPI | SDL_WINDOW_RESIZABLE);
    if (!m_Window) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "Ultra Low Latency VRR: could not create the stream window: %s", SDL_GetError());
        return;
    }
    auto timing = queryMacDisplayTiming(m_Window);
    if (!timing.matchesExternalVariableRefresh(m_MacUltraLowLatencyTarget)) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "Ultra Low Latency VRR: stream window timing differs from the selected display");
    }
    else if (SDL_SetWindowFullscreen(m_Window, SDL_WINDOW_FULLSCREEN_DESKTOP) != 0) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "Ultra Low Latency VRR: could not enter native fullscreen: %s", SDL_GetError());
    }
    else {
        QElapsedTimer transition;
        transition.start();
        // SDL's Cocoa fullscreen transition can finish asynchronously.
        timing = queryMacDisplayTiming(m_Window);
        while ((!timing.nativeFullscreen || !timing.hasValidTiming()) && transition.elapsed() < 3000) {
            SDL_PumpEvents();
            CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.01, false);
            timing = queryMacDisplayTiming(m_Window);
        }
        if (!timing.nativeFullscreen || !timing.matchesExternalVariableRefresh(m_MacUltraLowLatencyTarget)) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "Ultra Low Latency VRR: stream window did not reach native fullscreen on the selected display (fullscreen %d, display %u, expected %u)",
                        timing.nativeFullscreen, timing.displayId, m_MacUltraLowLatencyTarget.displayId);
        }
        else if (populateDecoderProperties(m_Window, fps, true)) {
            m_PresentationSettings.ultraLowLatencyVrr = true;
            return;
        }
        else {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "Ultra Low Latency VRR: native Metal renderer probe failed");
        }
    }
    SDL_DestroyWindow(m_Window);
    m_Window = nullptr;
}

bool Session::invalidateMacUltraLowLatencyVrrIfDisplayChanged()
{
    if (!m_PresentationSettings.ultraLowLatencyVrr || !m_PresentationSettings.enableVrr) {
        return false;
    }
    const auto timing = queryMacDisplayTiming(m_Window);
    if (timing.nativeFullscreen && timing.matchesExternalVariableRefresh(m_MacUltraLowLatencyTarget)) {
        return false;
    }
    SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                "Ultra Low Latency VRR: native fullscreen display changed; retaining the negotiated stream rate with fixed pacing");
    m_PresentationSettings.enableVrr = false;
    m_PresentationSettings.enableFramePacing = m_PresentationSettings.effectiveVsync;
    return true;
}
#endif

void Session::updateOptimalWindowDisplayMode()
{
    SDL_DisplayMode desktopMode, bestMode, mode;
    int displayIndex = SDL_GetWindowDisplayIndex(m_Window);

    // Try the current display mode first. On macOS, this will be the normal
    // scaled desktop resolution setting.
    if (SDL_GetDesktopDisplayMode(displayIndex, &desktopMode) == 0) {
        // If this doesn't fit the selected resolution, use the native
        // resolution of the panel (unscaled).
        if (desktopMode.w < m_ActiveVideoWidth || desktopMode.h < m_ActiveVideoHeight) {
            SDL_Rect safeArea;
            if (!StreamUtils::getNativeDesktopMode(displayIndex, &desktopMode, &safeArea)) {
                return;
            }
        }
    }
    else {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "SDL_GetDesktopDisplayMode() failed: %s",
                    SDL_GetError());
        return;
    }

    // On devices with slow GPUs, we will try to match the display mode
    // to the video stream to offload the scaling work to the display.
    //
    // We also try to match the video resolution if we're using KMSDRM,
    // because scaling on the display is generally higher quality than
    // scaling performed by drmModeSetPlane().
    bool matchVideo;
    if (!Utils::getEnvironmentVariableOverride("MATCH_DISPLAY_MODE_TO_VIDEO", &matchVideo)) {
        matchVideo = WMUtils::isGpuSlow() || QString(SDL_GetCurrentVideoDriver()) == "KMSDRM";
    }

    bestMode = desktopMode;
    bestMode.refresh_rate = 0;
    if (!matchVideo) {
        // Start with the native desktop resolution and try to find
        // the highest refresh rate that our stream FPS evenly divides.
        int numDisplayModes = SDL_GetNumDisplayModes(displayIndex);
        for (int i = 0; i < numDisplayModes; i++) {
            if (SDL_GetDisplayMode(displayIndex, i, &mode) == 0) {
                if (mode.w == desktopMode.w && mode.h == desktopMode.h &&
                    mode.refresh_rate % m_StreamConfig.fps == 0) {
                    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                "Found display mode with desktop resolution: %dx%dx%d",
                                mode.w, mode.h, mode.refresh_rate);
                    if (mode.refresh_rate > bestMode.refresh_rate) {
                        bestMode = mode;
                    }
                }
            }
        }
    }

    // If we didn't find a mode that matched the current resolution and
    // had a high enough refresh rate, start looking for lower resolution
    // modes that can meet the required refresh rate and minimum video
    // resolution. We will also try to pick a display mode that matches
    // aspect ratio closest to the video stream.
    if (bestMode.refresh_rate == 0) {
        float bestModeAspectRatio = 0;
        float videoAspectRatio = (float)m_ActiveVideoWidth / (float)m_ActiveVideoHeight;
        int numDisplayModes = SDL_GetNumDisplayModes(displayIndex);
        for (int i = 0; i < numDisplayModes; i++) {
            if (SDL_GetDisplayMode(displayIndex, i, &mode) == 0) {
                float modeAspectRatio = (float)mode.w / (float)mode.h;
                if (mode.w >= m_ActiveVideoWidth && mode.h >= m_ActiveVideoHeight &&
                        mode.refresh_rate % m_StreamConfig.fps == 0) {
                    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                "Found display mode with video resolution: %dx%dx%d",
                                mode.w, mode.h, mode.refresh_rate);
                    if (mode.refresh_rate >= bestMode.refresh_rate &&
                            (bestModeAspectRatio == 0 || fabs(videoAspectRatio - modeAspectRatio) <= fabs(videoAspectRatio - bestModeAspectRatio))) {
                        bestMode = mode;
                        bestModeAspectRatio = modeAspectRatio;
                    }
                }
            }
        }
    }

    if (bestMode.refresh_rate == 0) {
        // We may find no match if the user has moved a 120 FPS
        // stream onto a 60 Hz monitor (since no refresh rate can
        // divide our FPS setting). We'll stick to the default in
        // this case.
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "No matching display mode found; using desktop mode");
        bestMode = desktopMode;
    }

    if ((SDL_GetWindowFlags(m_Window) & SDL_WINDOW_FULLSCREEN_DESKTOP) == SDL_WINDOW_FULLSCREEN) {
        // Only print when the window is actually in full-screen exclusive mode,
        // otherwise we're not actually using the mode we've set here
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "Chosen best display mode: %dx%dx%d",
                    bestMode.w, bestMode.h, bestMode.refresh_rate);
    }

    SDL_SetWindowDisplayMode(m_Window, &bestMode);
}

void Session::toggleFullscreen()
{
    bool fullScreen = !(SDL_GetWindowFlags(m_Window) & m_FullScreenFlag);

#if defined(Q_OS_WIN32) || defined(Q_OS_DARWIN)
    // Destroy the video decoder before toggling full-screen because D3D9 can try
    // to put the window back into full-screen before we've managed to destroy
    // the renderer. This leads to excessive flickering and can cause the window
    // decorations to get messed up as SDL and D3D9 fight over the window style.
    //
    // On Apple Silicon Macs, the AVSampleBufferDisplayLayer may cause WindowServer
    // to deadlock when transitioning out of fullscreen. Destroy the decoder before
    // exiting fullscreen as a workaround. See issue #973.
    SDL_LockMutex(m_DecoderLock);
    delete m_VideoDecoder;
    m_VideoDecoder = nullptr;
    SDL_UnlockMutex(m_DecoderLock);
#endif

    // Actually enter/leave fullscreen
    SDL_SetWindowFullscreen(m_Window, fullScreen ? m_FullScreenFlag : 0);

#ifdef Q_OS_DARWIN
    // SDL on macOS has a bug that causes the window size to be reset to crazy
    // large dimensions when exiting out of true fullscreen mode. We can work
    // around the issue by manually resetting the position and size here.
    if (!fullScreen && m_FullScreenFlag == SDL_WINDOW_FULLSCREEN) {
        int x, y, width, height;
        getWindowDimensions(x, y, width, height);
        SDL_SetWindowSize(m_Window, width, height);
        SDL_SetWindowPosition(m_Window, x, y);
    }
#endif

    // Input handler might need to start/stop keyboard grab after changing modes
    m_InputHandler->updateKeyboardGrabState();

    // Input handler might need stop/stop mouse grab after changing modes
    m_InputHandler->updatePointerRegionLock();
}

void Session::notifyMouseEmulationMode(bool enabled)
{
    m_MouseEmulationRefCount += enabled ? 1 : -1;
    SDL_assert(m_MouseEmulationRefCount >= 0);

    refreshStatusOverlay();
}

static const SDL_Color k_StatusColor = {0xCC, 0x00, 0x00, 0xFF};
static const SDL_Color k_MenuColor = {0xFF, 0xFF, 0xFF, 0xFF};
static const SDL_Color k_NoBackground = {0x00, 0x00, 0x00, 0x00};

// Darkens the stream behind the menu so the menu is the only thing in focus
static const QColor k_MenuDimColor(0x00, 0x00, 0x00, 0xA8);

// Keys in the menu's prompts, in the same neutral as a gamepad's unlettered buttons
static const QColor k_MenuKeyHintColor(0xE6, 0xE8, 0xEE);

// Returns the size of the stream window in the same pixel units the renderers
// use for their viewports, which is what the menu scales itself against.
void Session::getWindowPixelSize(SDL_Window* window, int& width, int& height)
{
    width = 0;
    height = 0;

    if (window != nullptr) {
#if SDL_VERSION_ATLEAST(2, 26, 0)
        SDL_GetWindowSizeInPixels(window, &width, &height);
#else
        SDL_GetWindowSize(window, &width, &height);
#endif
    }

    if (width <= 0 || height <= 0) {
        width = 1920;
        height = 1080;
    }
}

Overlay::StatsGraphConfig Session::getStatsGraphConfig() const
{
    Overlay::StatsGraphConfig config;
    config.visibleGraphs = (uint32_t)m_Preferences->visiblePerformanceGraphs();
    config.sizePercent = m_Preferences->performanceGraphSize;
    config.backgroundOpacity = m_Preferences->performanceGraphOpacity;
    config.windowSeconds = m_Preferences->performanceGraphHistory;
    switch (m_Preferences->performanceGraphHeight) {
    case StreamingPreferences::PGH_COMPACT:
        config.plotHeight = 28;
        break;
    case StreamingPreferences::PGH_TALL:
        config.plotHeight = 64;
        break;
    case StreamingPreferences::PGH_NORMAL:
    default:
        config.plotHeight = 40;
        break;
    }
    return config;
}

void Session::toggleStatsOverlay()
{
    const bool enabled = !m_OverlayManager.isStatsEnabled() &&
                         !m_OverlayManager.isOverlayEnabled(Overlay::OverlayDebugGraphs);

    setStatsOverlayEnabled(enabled);
}

void Session::setStatsOverlayEnabled(bool enabled)
{
    const int mode = m_Preferences->performanceOverlayMode;
    m_OverlayManager.setOverlayState(Overlay::OverlayDebug,
                                     enabled && mode != StreamingPreferences::POM_GRAPHS_ONLY);
    m_OverlayManager.setOverlayState(Overlay::OverlayDebugGraphs,
                                     enabled && mode != StreamingPreferences::POM_TEXT_ONLY);
}

// Settings pages show this many rows before they scroll
static const int k_GamepadMenuMaxRows = 8;

static QString onOffText(bool on)
{
    return on ? Session::tr("On") : Session::tr("Off");
}

static QString bitrateText(int kbps)
{
    return kbps % 1000 == 0 ? Session::tr("%1 Mbps").arg(kbps / 1000) :
                              Session::tr("%1 Mbps").arg(kbps / 1000.0, 0, 'f', 1);
}

static QString downscalingFilterText(int filter)
{
    switch (filter) {
    case StreamingPreferences::DF_BICUBIC:
        return Session::tr("Bicubic");
    case StreamingPreferences::DF_MITCHELL:
        return Session::tr("Mitchell");
    case StreamingPreferences::DF_LANCZOS:
        return Session::tr("Lanczos");
    case StreamingPreferences::DF_BILINEAR:
    default:
        return Session::tr("Bilinear");
    }
}

// The names the settings page uses
static QString ditheringModeText(int mode)
{
    switch (mode) {
    case StreamingPreferences::DM_ORDERED:
        return Session::tr("Fast");
    case StreamingPreferences::DM_BLUE_NOISE:
        return Session::tr("Balanced");
    case StreamingPreferences::DM_ERROR_DIFFUSION:
        return Session::tr("High Quality");
    case StreamingPreferences::DM_ERROR_DIFFUSION_HQ:
        return Session::tr("Highest Quality");
    case StreamingPreferences::DM_OFF:
    default:
        return Session::tr("Off");
    }
}

static QString ditherGrainText(int mode)
{
    switch (mode) {
    case StreamingPreferences::DG_LIGHT:
        return Session::tr("Light");
    case StreamingPreferences::DG_MEDIUM:
        return Session::tr("Medium");
    case StreamingPreferences::DG_STRONG:
        return Session::tr("Strong");
    case StreamingPreferences::DG_OFF:
    default:
        return Session::tr("Off");
    }
}

static QString debandText(int mode)
{
    switch (mode) {
    case StreamingPreferences::DB_GRAIN_ONLY:
        return Session::tr("Grain Only");
    case StreamingPreferences::DB_LIGHT:
        return Session::tr("Light");
    case StreamingPreferences::DB_MEDIUM:
        return Session::tr("Medium");
    case StreamingPreferences::DB_STRONG:
        return Session::tr("Strong");
    case StreamingPreferences::DB_OFF:
    default:
        return Session::tr("Off");
    }
}

// The dithering kernel a renderer runs. Without error diffusion, its two
// modes are Balanced, as the settings page shows them.
static int effectiveDitheringMode(int mode, int videoOptions)
{
    if (!(videoOptions & VIDEO_OPTION_ERROR_DIFFUSION) &&
            (mode == StreamingPreferences::DM_ERROR_DIFFUSION ||
             mode == StreamingPreferences::DM_ERROR_DIFFUSION_HQ)) {
        return StreamingPreferences::DM_BLUE_NOISE;
    }
    return mode;
}

void Session::refreshStatusOverlay()
{
    // The status update overlay is shared between the gamepad menu, gamepad mouse
    // mode, and connection warnings. The menu takes priority while it's up.
    if (m_GamepadMenuOpen) {
        GamepadMenuLevel& level = m_GamepadMenuStack.last();
        const QVector<GamepadMenuRow> rows = gamepadMenuRows(level);

        // Rows come and go as settings change, so keep the selection on one
        // and scrolled into view
        level.index = qBound(0, level.index, qMax(0, (int)rows.size() - 1));
        if (level.index < level.firstVisible) {
            level.firstVisible = level.index;
        }
        else if (level.index >= level.firstVisible + k_GamepadMenuMaxRows) {
            level.firstVisible = level.index - k_GamepadMenuMaxRows + 1;
        }
        level.firstVisible = qBound(0, level.firstVisible, qMax(0, (int)rows.size() - k_GamepadMenuMaxRows));

        const bool settingsPage = level.page >= GamepadMenuPageSettings;

        Overlay::Painter::Menu menu;
        switch (level.page) {
        case GamepadMenuPageMain:
            menu.title = QStringLiteral("Moonlight");
            menu.subtitle = m_App.name;
            break;
        case GamepadMenuPageAdvanced:
            menu.title = QStringLiteral("Moonlight");
            menu.subtitle = gamepadMenuItemLabel(GamepadMenuAdvanced);
            break;
        case GamepadMenuPageSettings:
            menu.title = gamepadMenuItemLabel(GamepadMenuAdvanced);
            menu.subtitle = gamepadMenuItemLabel(GamepadMenuChangeSettings);
            menu.footnote = tr("Changes apply now and are saved for later streams.");
            break;
        case GamepadMenuPageVsync:
            menu.title = gamepadMenuItemLabel(GamepadMenuChangeSettings);
            menu.subtitle = gamepadMenuItemLabel(GamepadMenuVsyncSettings);
            // Only where a change here can start or stop it
            if (m_HostVrrRequested ||
                    std::any_of(rows.cbegin(), rows.cend(),
                                [](const GamepadMenuRow& row) { return row.item == GamepadMenuVrr; })) {
                menu.footnote = tr("Starting or stopping VRR Pacing Mode reconnects the stream.");
            }
            break;
        case GamepadMenuPageChoices:
            menu.title = gamepadMenuItemLabel(GamepadMenuChangeSettings);
            menu.subtitle = gamepadMenuItemLabel(level.setting);
            if (level.setting == GamepadMenuBitrate) {
                menu.footnote = tr("Changing the bitrate reconnects the stream.");
            }
            break;
        }

        for (const GamepadMenuRow& row : rows) {
            menu.items.append(row.display);
        }
        menu.selectedIndex = level.index;
        menu.firstVisibleIndex = level.firstVisible;
        menu.maxVisibleItems = k_GamepadMenuMaxRows;
        menu.alignRows = settingsPage;

        if (m_GamepadMenuJsId == -1) {
            // Opened from the keyboard, so prompt for the keys keyboard.cpp
            // handles while the menu is up
            menu.hints.append({ tr("Enter"), k_MenuKeyHintColor, tr("Select") });
            menu.hints.append({ tr("Backspace"), k_MenuKeyHintColor, tr("Back") });
        }
        else {
            // Prompts for the buttons that gamepad.cpp handles while the menu is
            // up, labeled the way the gamepad that opened the menu labels them.
            // Swapped face buttons are swapped before the menu sees them.
            const auto style = (ControllerButtonStyle::Style)(m_InputHandler != nullptr ?
                                                                  m_InputHandler->getButtonStyle(m_GamepadMenuJsId) :
                                                                  ControllerButtonStyle::Xbox);
            const bool swapped = m_Preferences->swapFaceButtons;
            const ControllerButtonStyle::FacePosition selectPosition = swapped ? ControllerButtonStyle::East : ControllerButtonStyle::South;
            const ControllerButtonStyle::FacePosition backPosition = swapped ? ControllerButtonStyle::South : ControllerButtonStyle::East;
            menu.hints.append({ ControllerButtonStyle::glyph(style, selectPosition),
                                ControllerButtonStyle::color(style, selectPosition),
                                tr("Select") });
            menu.hints.append({ ControllerButtonStyle::glyph(style, backPosition),
                                ControllerButtonStyle::color(style, backPosition),
                                tr("Back") });
        }

        int windowWidth, windowHeight;
        getWindowPixelSize(m_Window, windowWidth, windowHeight);

        // The card brings its own colors, so only the anchor matters here.
        // Settings pages keep to the side, clear of the middle of the stream.
        m_OverlayManager.setOverlayStyle(Overlay::OverlayStatusUpdate,
                                         settingsPage ? Overlay::OverlayAnchorLeft : Overlay::OverlayAnchorCenter,
                                         k_MenuColor, k_NoBackground);
        m_OverlayManager.setOverlaySurface(Overlay::OverlayStatusUpdate,
                                           Overlay::Painter::paintGamepadMenu(menu, windowHeight));
        m_OverlayManager.setOverlayState(Overlay::OverlayStatusUpdate, true);

        if (settingsPage) {
            // Undimmed, so the effect of a change can be seen
            m_OverlayManager.setOverlayState(Overlay::OverlayMenuBackground, false);
        }
        // The dimmer is stretched to fill the viewport, so it only has to be
        // published when it appears. Republishing it as the selection moves
        // would make every renderer rebuild the texture for no visible change.
        else if (!m_OverlayManager.isOverlayEnabled(Overlay::OverlayMenuBackground)) {
            m_OverlayManager.setOverlaySurface(Overlay::OverlayMenuBackground,
                                               Overlay::Painter::paintFill(k_MenuDimColor));
            m_OverlayManager.setOverlayState(Overlay::OverlayMenuBackground, true);
        }

        return;
    }

    m_OverlayManager.setOverlayState(Overlay::OverlayMenuBackground, false);
    m_OverlayManager.setOverlaySurface(Overlay::OverlayMenuBackground, nullptr);
    m_OverlayManager.setOverlaySurface(Overlay::OverlayStatusUpdate, nullptr);

    if (m_MouseEmulationRefCount > 0) {
        // Holding Start opens the gamepad menu instead when it's set up that way
        m_OverlayManager.setStatusMessage(Overlay::StatusSource::Mouse,
                                          m_Preferences->gamepadMenuTrigger == StreamingPreferences::GMT_HOLD_START ?
                                              "Gamepad mouse mode active\nTurn it off from the Moonlight menu" :
                                              "Gamepad mouse mode active\nLong press Start to deactivate");
    }
    else {
        m_OverlayManager.setStatusMessage(Overlay::StatusSource::Mouse, "");
    }
}

QVector<Session::GamepadMenuRow> Session::gamepadMenuRows(const GamepadMenuLevel& level) const
{
    QVector<GamepadMenuRow> rows;
    auto addRow = [&](GamepadMenuItem item, const QString& value = QString(), bool submenu = false) {
        GamepadMenuRow row;
        row.item = item;
        row.display.label = gamepadMenuItemLabel(item);
        row.display.value = value;
        row.display.submenu = submenu;
        rows.append(row);
    };

    switch (level.page) {
    case GamepadMenuPageMain:
        addRow(GamepadMenuDisconnect);
        addRow(GamepadMenuEndSession);

        // Mouse mode is normally toggled by holding Start, but holding Start may
        // open this menu instead, so offer it here too. It belongs to the
        // gamepad that opened the menu, so not when the keyboard did.
        if (m_Preferences->gamepadMouse && m_GamepadMenuJsId != -1) {
            addRow(GamepadMenuToggleMouse);
        }

        // Opened from the keyboard, there may be no gamepad to press it on
        if (m_InputHandler != nullptr && m_InputHandler->getGamepadMask() != 0) {
            addRow(GamepadMenuPressGuide);
        }
        addRow(GamepadMenuAdvanced, QString(), true);
        break;

    case GamepadMenuPageAdvanced:
        addRow(GamepadMenuToggleStats);
        addRow(GamepadMenuChangeSettings, QString(), true);
        break;

    case GamepadMenuPageSettings: {
        const bool vsync = m_Preferences->effectiveVsync();
        QString pacing = onOffText(vsync);
        if (m_Preferences->timestampPacing()) {
            pacing = tr("%1, Timestamp").arg(pacing);
        }
        else if (m_Preferences->enableVrr && canUseVrr(m_Window, vsync, false)) {
            pacing = tr("%1, VRR Pacing").arg(pacing);
        }
        addRow(GamepadMenuVsyncSettings, pacing, true);
        addRow(GamepadMenuBitrate, bitrateText(m_StreamConfig.bitrate), true);

        // Each filter is listed only where the renderer runs it, and the
        // scaling ones only when the stream is scaled that way
        if ((m_VideoOptions & VIDEO_OPTION_DOWNSCALING_FILTER) && isStreamDownscaled()) {
            addRow(GamepadMenuDownscalingFilter, downscalingFilterText(m_Preferences->downscalingFilter), true);
        }

        // An upscaler that's on stays listed, so it can always be turned off
        const bool upscaled = isStreamUpscaled();
        if ((m_VideoOptions & VIDEO_OPTION_FSR1) && (upscaled || m_Preferences->fsr1Upscaling)) {
            addRow(GamepadMenuFsr1, onOffText(m_Preferences->fsr1Upscaling));
            if (m_Preferences->fsr1Upscaling) {
                addRow(GamepadMenuFsr1Sharpness, QString::number(qRound(m_Preferences->fsr1RcasSharpness)), true);
            }
        }

        // LS1 passes HDR through unscaled
        if ((m_VideoOptions & VIDEO_OPTION_LS1) &&
                ((upscaled && !LiGetCurrentHostDisplayHdrMode()) || m_Preferences->ls1Upscaling)) {
            addRow(GamepadMenuLs1, onOffText(m_Preferences->ls1Upscaling));
            if (m_Preferences->ls1Upscaling) {
                addRow(GamepadMenuLs1Sharpness, QString::number(m_Preferences->ls1Sharpness), true);
            }
        }

        if ((m_VideoOptions & VIDEO_OPTION_MAKO_SCALER) && (upscaled || m_Preferences->makoUpscaling)) {
            addRow(GamepadMenuMako, onOffText(m_Preferences->makoUpscaling));
            if (m_Preferences->makoUpscaling) {
                addRow(GamepadMenuMakoSharpness, QString::number(m_Preferences->makoSharpness), true);
            }
        }

        if (m_VideoOptions & VIDEO_OPTION_DITHERING) {
            addRow(GamepadMenuDithering,
                   ditheringModeText(effectiveDitheringMode(m_Preferences->ditheringMode, m_VideoOptions)),
                   true);

            // Grain is added ahead of dithering and never replaces it
            if (m_Preferences->ditheringMode != StreamingPreferences::DM_OFF) {
                addRow(GamepadMenuDitherGrain, ditherGrainText(m_Preferences->ditherGrainMode), true);
            }
        }

        if (m_VideoOptions & VIDEO_OPTION_DEBANDING) {
            addRow(GamepadMenuDeband, debandText(m_Preferences->debandMode), true);
        }
        break;
    }

    case GamepadMenuPageVsync:
        // Gamescope owns V-Sync
        if (!GamescopeDisplayState::runningUnderGamescope()) {
            addRow(GamepadMenuVsync, onOffText(m_Preferences->enableVsync));
        }

        // VRR Pacing Mode needs V-Sync and a display that can keep up with
        // the stream's frame rate
        if (canUseVrr(m_Window, m_Preferences->effectiveVsync(), false)) {
            addRow(GamepadMenuVrr, onOffText(m_Preferences->enableVrr && !m_Preferences->timestampPacing()));
        }

        addRow(GamepadMenuTimestampPacing, onOffText(m_Preferences->timestampPacing()));
        break;

    case GamepadMenuPageChoices:
        rows = gamepadMenuChoices(level.setting);
        break;
    }

    return rows;
}

QVector<Session::GamepadMenuRow> Session::gamepadMenuChoices(GamepadMenuItem setting) const
{
    QVector<GamepadMenuRow> rows;
    auto addChoice = [&](const QString& label, int value, const QString& note = QString()) {
        GamepadMenuRow row;
        row.item = GamepadMenuChoice;
        row.value = value;
        row.display.label = label;
        row.display.value = note;
        rows.append(row);
    };

    int current = 0;
    switch (setting) {
    case GamepadMenuBitrate: {
        const int defaultKbps = getDefaultStreamBitrate();
        for (int kbps : getBitrateChoices()) {
            addChoice(bitrateText(kbps), kbps, kbps == defaultKbps ? tr("Default") : QString());
        }
        current = m_StreamConfig.bitrate;
        break;
    }

    case GamepadMenuDownscalingFilter:
        for (int filter : { StreamingPreferences::DF_BILINEAR, StreamingPreferences::DF_BICUBIC,
                            StreamingPreferences::DF_MITCHELL, StreamingPreferences::DF_LANCZOS }) {
            addChoice(downscalingFilterText(filter), filter);
        }
        current = m_Preferences->downscalingFilter;
        break;

    case GamepadMenuFsr1Sharpness:
        // The settings page's slider steps
        for (int sharpness = 0; sharpness <= 100; sharpness += 10) {
            addChoice(QString::number(sharpness), sharpness, sharpness == 20 ? tr("Default") : QString());
        }
        current = qRound(m_Preferences->fsr1RcasSharpness);
        break;

    case GamepadMenuLs1Sharpness:
        for (int sharpness = 0; sharpness <= 100; sharpness += 25) {
            addChoice(QString::number(sharpness), sharpness);
        }
        current = m_Preferences->ls1Sharpness;
        break;

    case GamepadMenuMakoSharpness:
        // The settings page's slider steps
        for (int sharpness = 0; sharpness <= 100; sharpness += 10) {
            addChoice(QString::number(sharpness), sharpness, sharpness == 80 ? tr("Default") : QString());
        }
        current = m_Preferences->makoSharpness;
        break;

    case GamepadMenuDithering:
        addChoice(ditheringModeText(StreamingPreferences::DM_OFF), StreamingPreferences::DM_OFF);
        addChoice(ditheringModeText(StreamingPreferences::DM_ORDERED), StreamingPreferences::DM_ORDERED);
        addChoice(ditheringModeText(StreamingPreferences::DM_BLUE_NOISE), StreamingPreferences::DM_BLUE_NOISE);
        if (m_VideoOptions & VIDEO_OPTION_ERROR_DIFFUSION) {
            addChoice(ditheringModeText(StreamingPreferences::DM_ERROR_DIFFUSION), StreamingPreferences::DM_ERROR_DIFFUSION);
            addChoice(ditheringModeText(StreamingPreferences::DM_ERROR_DIFFUSION_HQ), StreamingPreferences::DM_ERROR_DIFFUSION_HQ);
        }
        current = effectiveDitheringMode(m_Preferences->ditheringMode, m_VideoOptions);
        break;

    case GamepadMenuDitherGrain:
        for (int mode : { StreamingPreferences::DG_OFF, StreamingPreferences::DG_LIGHT,
                          StreamingPreferences::DG_MEDIUM, StreamingPreferences::DG_STRONG }) {
            addChoice(ditherGrainText(mode), mode);
        }
        current = m_Preferences->ditherGrainMode;
        break;

    case GamepadMenuDeband:
        for (int mode : { StreamingPreferences::DB_OFF, StreamingPreferences::DB_GRAIN_ONLY,
                          StreamingPreferences::DB_LIGHT, StreamingPreferences::DB_MEDIUM,
                          StreamingPreferences::DB_STRONG }) {
            addChoice(debandText(mode), mode);
        }
        current = m_Preferences->debandMode;
        break;

    default:
        SDL_assert(false);
        break;
    }

    for (GamepadMenuRow& row : rows) {
        row.display.checked = row.value == current;
    }
    return rows;
}

QString Session::gamepadMenuItemLabel(GamepadMenuItem item) const
{
    switch (item) {
    case GamepadMenuDisconnect:
        return tr("Disconnect");
    case GamepadMenuEndSession:
        return tr("End Session");
    case GamepadMenuToggleStats:
        return tr("Toggle Stream Statistics");
    case GamepadMenuToggleMouse:
        return m_InputHandler != nullptr && m_InputHandler->isMouseEmulationActive(m_GamepadMenuJsId) ?
                   tr("Turn Off Gamepad Mouse Mode") : tr("Turn On Gamepad Mouse Mode");
    case GamepadMenuPressGuide:
        return tr("Press Guide Button");
    case GamepadMenuAdvanced:
        return tr("Advanced");
    case GamepadMenuChangeSettings:
        return tr("Change Settings");
    case GamepadMenuVsyncSettings:
    case GamepadMenuVsync:
        return tr("V-Sync");
    case GamepadMenuBitrate:
        return tr("Bitrate");
    case GamepadMenuDownscalingFilter:
        return tr("Downscaling filter");
    case GamepadMenuFsr1:
        return tr("FSR1 upscaling");
    case GamepadMenuFsr1Sharpness:
        return tr("FSR1 sharpening");
    case GamepadMenuLs1:
        return tr("LS1 upscaling");
    case GamepadMenuLs1Sharpness:
        return tr("LS1 sharpening");
    case GamepadMenuMako:
        return tr("MAKO Scaler upscaling");
    case GamepadMenuMakoSharpness:
        return tr("MAKO sharpening");
    case GamepadMenuDithering:
        return tr("Dither video");
    case GamepadMenuDitherGrain:
        return tr("Blue noise grain");
    case GamepadMenuDeband:
        return tr("Reduce banding");
    case GamepadMenuVrr:
        return tr("VRR Pacing Mode");
    case GamepadMenuTimestampPacing:
        return tr("Timestamp pacing");
    case GamepadMenuChoice:
        break;
    }

    SDL_assert(false);
    return QString();
}

void Session::openGamepadMenu(short gamepadIndex, SDL_JoystickID jsId)
{
    if (m_GamepadMenuOpen) {
        return;
    }

    // Actions that talk back to the host go to the gamepad that opened the menu
    m_GamepadMenuGamepadIndex = gamepadIndex;
    m_GamepadMenuJsId = jsId;
    m_GamepadMenuOpen = true;
    m_GamepadMenuStack = { { GamepadMenuPageMain, GamepadMenuChoice, 0, 0 } };
    refreshStatusOverlay();

    // The keyboard drives the menu too while it's up, so let go of any keys
    // the host thinks are held, such as the shortcut that opened it
    if (m_InputHandler != nullptr) {
        m_InputHandler->raiseAllKeys();
    }
}

void Session::closeGamepadMenu()
{
    if (!m_GamepadMenuOpen) {
        return;
    }

    m_GamepadMenuOpen = false;
    m_GamepadMenuStack.clear();

    // Status messages take the overlay back where the menu's first page was
    m_OverlayManager.setOverlayAnchor(Overlay::OverlayStatusUpdate, Overlay::OverlayAnchorCenter);
    refreshStatusOverlay();

    // Hide the buttons that worked the menu from the host and resynchronize it
    // with whatever else is actually held down now.
    if (m_InputHandler != nullptr) {
        m_InputHandler->notifyGamepadMenuClosed();
    }
}

void Session::gamepadMenuBack()
{
    SDL_assert(m_GamepadMenuOpen);

    if (m_GamepadMenuStack.size() <= 1) {
        closeGamepadMenu();
        return;
    }

    m_GamepadMenuStack.removeLast();
    refreshStatusOverlay();
}

void Session::pushGamepadMenuPage(GamepadMenuPage page, GamepadMenuItem setting)
{
    GamepadMenuLevel level = { page, setting, 0, 0 };

    // A list of values opens on the one in effect
    if (page == GamepadMenuPageChoices) {
        const QVector<GamepadMenuRow> rows = gamepadMenuChoices(setting);
        for (int i = 0; i < rows.size(); i++) {
            if (rows.at(i).display.checked) {
                level.index = i;
                break;
            }
        }
    }

    m_GamepadMenuStack.append(level);
    refreshStatusOverlay();
}

void Session::moveGamepadMenuSelection(int delta)
{
    SDL_assert(m_GamepadMenuOpen);

    GamepadMenuLevel& level = m_GamepadMenuStack.last();
    const int itemCount = gamepadMenuRows(level).size();
    if (itemCount == 0) {
        return;
    }

    level.index = (level.index + delta + itemCount) % itemCount;
    refreshStatusOverlay();
}

void Session::activateGamepadMenuSelection()
{
    SDL_assert(m_GamepadMenuOpen);

    const GamepadMenuLevel level = m_GamepadMenuStack.last();
    const QVector<GamepadMenuRow> rows = gamepadMenuRows(level);
    if (level.index < 0 || level.index >= rows.size()) {
        return;
    }

    const GamepadMenuRow selection = rows.at(level.index);
    switch (selection.item) {
    case GamepadMenuAdvanced:
        pushGamepadMenuPage(GamepadMenuPageAdvanced);
        return;

    case GamepadMenuChangeSettings:
        pushGamepadMenuPage(GamepadMenuPageSettings);
        return;

    case GamepadMenuVsyncSettings:
        pushGamepadMenuPage(GamepadMenuPageVsync);
        return;

    case GamepadMenuBitrate:
    case GamepadMenuDownscalingFilter:
    case GamepadMenuFsr1Sharpness:
    case GamepadMenuLs1Sharpness:
    case GamepadMenuMakoSharpness:
    case GamepadMenuDithering:
    case GamepadMenuDitherGrain:
    case GamepadMenuDeband:
        pushGamepadMenuPage(GamepadMenuPageChoices, selection.item);
        return;

    case GamepadMenuFsr1:
    case GamepadMenuLs1:
    case GamepadMenuMako:
    case GamepadMenuVsync:
    case GamepadMenuVrr:
    case GamepadMenuTimestampPacing:
        activateGamepadMenuSetting(selection.item, 0);
        return;

    case GamepadMenuChoice:
        // Back to the setting's row, which shows the new value
        m_GamepadMenuStack.removeLast();
        activateGamepadMenuSetting(level.setting, selection.value);
        return;

    default:
        break;
    }

    closeGamepadMenu();

    switch (selection.item) {
    case GamepadMenuPressGuide:
        // closeGamepadMenu() has already resynced the host, with the A button
        // that got us here suppressed. The Guide press is sent on its own so
        // the host doesn't read it as a chord.
        if (m_InputHandler != nullptr) {
            m_InputHandler->sendGuideButtonPress(m_GamepadMenuGamepadIndex);
        }
        return;

    case GamepadMenuToggleStats:
        toggleStatsOverlay();
        return;

    case GamepadMenuToggleMouse:
        if (m_InputHandler != nullptr) {
            m_InputHandler->toggleMouseEmulation(m_GamepadMenuJsId);
        }
        return;

    case GamepadMenuEndSession:
        // Quit the app running on the host in addition to ending our stream.
        // This is a per-session request; don't modify the shared preferences.
        m_QuitHostAppRequested = true;
        break;

    case GamepadMenuDisconnect:
        break;

    default:
        SDL_assert(false);
        return;
    }

    // Push a quit event to the main loop to tear down the stream
    SDL_Event event;
    event.type = SDL_QUIT;
    event.quit.timestamp = SDL_GetTicks();
    SDL_PushEvent(&event);
}

void Session::activateGamepadMenuSetting(GamepadMenuItem item, int value)
{
    StreamingPreferences::StreamSetting setting;
    bool changed = true;

    switch (item) {
    case GamepadMenuBitrate:
        changed = value != m_StreamConfig.bitrate;
        m_Preferences->bitrateKbps = value;
        // The default follows the stream mode from now on, like the settings
        // page's Use Default
        m_Preferences->autoAdjustBitrate = value == getDefaultStreamBitrate();
        setting = StreamingPreferences::SS_BITRATE;
        break;

    case GamepadMenuVsync:
        m_Preferences->enableVsync = !m_Preferences->enableVsync;
        setting = StreamingPreferences::SS_PACING;
        break;

    case GamepadMenuVrr: {
        const bool enable = !m_Preferences->enableVrr || m_Preferences->timestampPacing();
        m_Preferences->enableVrr = enable;
        // The two never run together, so this one takes over
        if (enable) {
            m_Preferences->setTimestampPacing(false);
        }
        setting = StreamingPreferences::SS_PACING;
        break;
    }

    case GamepadMenuTimestampPacing:
        // Turning it on turns VRR Pacing Mode off
        m_Preferences->setTimestampPacing(!m_Preferences->timestampPacing());
        setting = StreamingPreferences::SS_PACING;
        break;

    case GamepadMenuDownscalingFilter:
        changed = value != m_Preferences->downscalingFilter;
        m_Preferences->downscalingFilter = value;
        setting = StreamingPreferences::SS_DOWNSCALING_FILTER;
        break;

    case GamepadMenuFsr1:
        // The upscalers exclude each other
        m_Preferences->fsr1Upscaling = !m_Preferences->fsr1Upscaling;
        if (m_Preferences->fsr1Upscaling) {
            m_Preferences->ls1Upscaling = false;
            m_Preferences->makoUpscaling = false;
        }
        setting = StreamingPreferences::SS_UPSCALER;
        break;

    case GamepadMenuLs1:
        m_Preferences->ls1Upscaling = !m_Preferences->ls1Upscaling;
        if (m_Preferences->ls1Upscaling) {
            m_Preferences->fsr1Upscaling = false;
            m_Preferences->makoUpscaling = false;
        }
        setting = StreamingPreferences::SS_UPSCALER;
        break;

    case GamepadMenuMako:
        m_Preferences->makoUpscaling = !m_Preferences->makoUpscaling;
        if (m_Preferences->makoUpscaling) {
            m_Preferences->fsr1Upscaling = false;
            m_Preferences->ls1Upscaling = false;
        }
        setting = StreamingPreferences::SS_UPSCALER;
        break;

    case GamepadMenuFsr1Sharpness:
        changed = value != qRound(m_Preferences->fsr1RcasSharpness);
        m_Preferences->fsr1RcasSharpness = value;
        setting = StreamingPreferences::SS_FSR1_SHARPNESS;
        break;

    case GamepadMenuLs1Sharpness:
        changed = value != m_Preferences->ls1Sharpness;
        m_Preferences->ls1Sharpness = value;
        setting = StreamingPreferences::SS_LS1_SHARPNESS;
        break;

    case GamepadMenuMakoSharpness:
        changed = value != m_Preferences->makoSharpness;
        m_Preferences->makoSharpness = value;
        setting = StreamingPreferences::SS_MAKO_SHARPNESS;
        break;

    case GamepadMenuDithering:
        changed = value != effectiveDitheringMode(m_Preferences->ditheringMode, m_VideoOptions);
        m_Preferences->ditheringMode = value;
        setting = StreamingPreferences::SS_DITHERING;
        break;

    case GamepadMenuDitherGrain:
        changed = value != m_Preferences->ditherGrainMode;
        m_Preferences->ditherGrainMode = value;
        setting = StreamingPreferences::SS_DITHER_GRAIN;
        break;

    case GamepadMenuDeband:
        changed = value != m_Preferences->debandMode;
        m_Preferences->debandMode = value;
        setting = StreamingPreferences::SS_DEBAND;
        break;

    default:
        SDL_assert(false);
        return;
    }

    if (changed) {
        applyStreamSetting(setting);
    }
    else {
        refreshStatusOverlay();
    }
}

void Session::applyStreamSetting(StreamingPreferences::StreamSetting setting)
{
    // Saved where the stream got it: the app's or the PC's own settings if
    // they have it
    QString hostUuid;
    if (m_HostPreferences) {
        QReadLocker lock(&m_Computer->lock);
        hostUuid = m_Computer->uuid;
    }
    m_Preferences->saveStreamSetting(hostUuid, m_App.id, setting);

    // The host reads the bitrate when the stream starts
    if (setting == StreamingPreferences::SS_BITRATE) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "Restarting the stream at %d kbps",
                    m_Preferences->bitrateKbps);
        restartStream();
        return;
    }

    if (setting == StreamingPreferences::SS_PACING) {
        const PacingSettings pacing = resolvePacingSettings(m_Window, true);

        // The host also sets up its capture for VRR Pacing Mode when the
        // stream starts
        if (pacing.enableVrr != m_HostVrrRequested) {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "Restarting the stream to %s VRR Pacing Mode",
                        pacing.enableVrr ? "start" : "stop");
            restartStream();
            return;
        }

        m_PresentationSettings.timestampPacing = pacing.timestampPacing;
        m_PresentationSettings.effectiveVsync = pacing.effectiveVsync;
        m_PresentationSettings.enableFramePacing = pacing.enableFramePacing;
        m_PresentationSettings.enableVrr = pacing.enableVrr;
        m_PresentationSettings.refreshRate = pacing.refreshRate;
    }
    else {
        m_PresentationSettings.downscalingFilter = m_Preferences->downscalingFilter;
        m_PresentationSettings.fsr1Upscaling = m_Preferences->fsr1Upscaling;
        m_PresentationSettings.fsr1RcasSharpness = m_Preferences->fsr1RcasSharpness;
        m_PresentationSettings.ls1Upscaling = m_Preferences->ls1Upscaling;
        m_PresentationSettings.ls1Sharpness = m_Preferences->ls1Sharpness;
        m_PresentationSettings.makoUpscaling = m_Preferences->makoUpscaling;
        m_PresentationSettings.makoSharpness = m_Preferences->makoSharpness;
        m_PresentationSettings.ditheringMode = m_Preferences->ditheringMode;
        m_PresentationSettings.ditherGrainMode = m_Preferences->ditherGrainMode;
        m_PresentationSettings.debandMode = m_Preferences->debandMode;
    }

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "Rebuilding the renderer for a setting changed in the gamepad menu");

    // Renderers take these settings when they're created, so make a new one.
    // The connection stays up, and the host sends a new keyframe for it.
    SDL_Event event = {};
    event.type = SDL_RENDER_DEVICE_RESET;
    SDL_PushEvent(&event);

    refreshStatusOverlay();
}

void Session::restartStream()
{
    m_RestartRequested = true;
    closeGamepadMenu();

    // The main loop ends the stream, and the UI starts it again once it's gone
    SDL_Event event;
    event.type = SDL_QUIT;
    event.quit.timestamp = SDL_GetTicks();
    SDL_PushEvent(&event);
}

Session* Session::createRestartSession()
{
    // Command line preferences carry the change in memory. Otherwise the new
    // session reads the saved settings the change went to.
    auto session = new Session(m_Computer, m_App, m_CallerPreferences);

    // The PC may not have reported the app running yet if it launched moments ago
    session->m_ResumeApp = true;
    return session;
}

bool Session::isStreamUpscaled() const
{
    if (m_ActiveVideoWidth <= 0 || m_ActiveVideoHeight <= 0) {
        return false;
    }

    int windowWidth, windowHeight;
    getWindowPixelSize(m_Window, windowWidth, windowHeight);
    SDL_Rect src = { 0, 0, m_ActiveVideoWidth, m_ActiveVideoHeight };
    SDL_Rect dst = { 0, 0, windowWidth, windowHeight };
    StreamUtils::scaleSourceToDestinationSurface(&src, &dst);

    // As the upscalers decide it: the picture covers more pixels than it has
    return (int64_t)dst.w * dst.h > (int64_t)src.w * src.h;
}

bool Session::isStreamDownscaled() const
{
    if (m_ActiveVideoWidth <= 0 || m_ActiveVideoHeight <= 0) {
        return false;
    }

    int windowWidth, windowHeight;
    getWindowPixelSize(m_Window, windowWidth, windowHeight);
    SDL_Rect src = { 0, 0, m_ActiveVideoWidth, m_ActiveVideoHeight };
    SDL_Rect dst = { 0, 0, windowWidth, windowHeight };
    StreamUtils::scaleSourceToDestinationSurface(&src, &dst);

    // As the downscaling filters decide it
    return dst.w <= src.w && dst.h <= src.h && (dst.w < src.w || dst.h < src.h);
}

int Session::getDefaultStreamBitrate() const
{
    const bool yuv444 = m_ActiveVideoFormat & VIDEO_FORMAT_MASK_YUV444;
    if (m_ActiveVideoFormat & VIDEO_FORMAT_MASK_PYROWAVE) {
        return StreamingPreferences::getDefaultPyroWaveBitrate(m_StreamConfig.width, m_StreamConfig.height,
                                                               m_StreamConfig.fps, yuv444,
                                                               m_ActiveVideoFormat & VIDEO_FORMAT_MASK_10BIT);
    }
    return StreamingPreferences::getDefaultBitrate(m_StreamConfig.width, m_StreamConfig.height,
                                                   m_StreamConfig.fps, yuv444);
}

QVector<int> Session::getBitrateChoices() const
{
    // The settings page's slider limits
    const bool pyroWave = m_ActiveVideoFormat & VIDEO_FORMAT_MASK_PYROWAVE;
    const int minKbps = pyroWave ? 5000 : 500;
    const int maxKbps = pyroWave ? 3000000 : (m_Preferences->unlockBitrate ? 500000 : 150000);
    const int defaultKbps = getDefaultStreamBitrate();

    QVector<int> choices;
    auto addChoice = [&](int kbps) {
        if (!choices.contains(kbps)) {
            choices.append(kbps);
        }
    };

    // Steps either side of the default, rounded to numbers that read well
    for (double factor : { 0.25, 0.5, 0.75, 1.0, 1.5, 2.0, 3.0 }) {
        int kbps = qRound(defaultKbps * factor);
        if (factor != 1.0) {
            const int step = kbps < 10000 ? 500 : kbps < 50000 ? 1000 : kbps < 200000 ? 5000 : 10000;
            kbps = qMax(step, (kbps + (step / 2)) / step * step);
        }
        addChoice(qBound(minKbps, kbps, maxKbps));
    }

    // The bitrate in use is always there to go back to
    addChoice(m_StreamConfig.bitrate);

    std::sort(choices.begin(), choices.end());
    return choices;
}

class AsyncConnectionStartThread : public QThread
{
public:
    AsyncConnectionStartThread(Session* session) :
        QThread(nullptr),
        m_Session(session)
    {
        setObjectName("Async Conn Start");
    }

    void run() override
    {
        m_Session->m_AsyncConnectionSuccess = m_Session->startConnectionAsync();
    }

    Session* m_Session;
};

// Called in a non-main thread
bool Session::startConnectionAsync()
{
    m_HostLaunchWarning.clear();
    // The UI should have ensured the old game was already quit
    // if we decide to stream a different game.
    Q_ASSERT(m_Computer->currentGameId == 0 ||
             m_Computer->currentGameId == m_App.id);

    bool enableGameOptimizations;
    if (m_Computer->isNvidiaServerSoftware) {
        // GFE will set all settings to 720p60 if it doesn't recognize
        // the chosen resolution. Avoid that by disabling SOPS when it
        // is not streaming a supported resolution.
        enableGameOptimizations = false;
        for (const NvDisplayMode &mode : std::as_const(m_Computer->displayModes)) {
            if (mode.width == m_StreamConfig.width &&
                    mode.height == m_StreamConfig.height) {
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "Found host supported resolution: %dx%d",
                            mode.width, mode.height);
                enableGameOptimizations = m_Preferences->gameOptimizations;
                break;
            }
        }
    }
    else {
        // Always send SOPS to Sunshine because we may repurpose the
        // option to control whether the display mode is adjusted
        enableGameOptimizations = m_Preferences->gameOptimizations;
    }

    QString rtspSessionUrl;
    LaunchWarning::Warning launchWarning;

    m_HostVrrRequested = m_PresentationSettings.enableVrr;

    try {
        NvHTTP http(m_Computer);
        http.startApp(m_Computer->currentGameId != 0 || m_ResumeApp ? "resume" : "launch",
                      m_Computer->isNvidiaServerSoftware,
                      m_App.id, &m_StreamConfig,
                      enableGameOptimizations,
                      m_Preferences->playAudioOnHost,
                      m_InputHandler->getAttachedGamepadMask(),
                      m_InputHandler->getAttachedPlayStationGamepadMask(),
                      !m_Preferences->multiController,
                      m_PresentationSettings.enableVrr,
                      rtspSessionUrl,
                      launchWarning);
    } catch (const GfeHttpResponseException& e) {
        emit displayLaunchError(tr("Host returned error: %1").arg(e.toQString()));
        return false;
    } catch (const QtNetworkReplyException& e) {
        emit displayLaunchError(e.toQString());
        return false;
    }

    QByteArray hostnameStr = m_Computer->activeAddress.address().toUtf8();
    QByteArray siAppVersion = m_Computer->appVersion.toUtf8();

    SERVER_INFORMATION hostInfo;
    hostInfo.address = hostnameStr.data();
    hostInfo.serverInfoAppVersion = siAppVersion.data();
    hostInfo.serverCodecModeSupport = m_Computer->serverCodecModeSupport;

    // Older GFE versions didn't have this field
    QByteArray siGfeVersion;
    if (!m_Computer->gfeVersion.isEmpty()) {
        siGfeVersion = m_Computer->gfeVersion.toUtf8();
    }
    if (!siGfeVersion.isEmpty()) {
        hostInfo.serverInfoGfeVersion = siGfeVersion.data();
    }

    // Older GFE and Sunshine versions didn't have this field
    QByteArray rtspSessionUrlStr;
    if (!rtspSessionUrl.isEmpty()) {
        rtspSessionUrlStr = rtspSessionUrl.toUtf8();
        hostInfo.rtspSessionUrl = rtspSessionUrlStr.data();
    }

    if (m_Preferences->packetSize != 0) {
        // Override default packet size and remote streaming detection
        // NB: Using STREAM_CFG_AUTO will cap our packet size at 1024 for remote hosts.
        m_StreamConfig.streamingRemotely = STREAM_CFG_LOCAL;
        m_StreamConfig.packetSize = m_Preferences->packetSize;
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "Using custom packet size: %d bytes",
                    m_Preferences->packetSize);
    }
    else {
        // Use 1392 byte video packets by default
        m_StreamConfig.packetSize = 1392;

        // getActiveAddressReachability() does network I/O, so we only attempt to check
        // reachability if we've already contacted the PC successfully.
        switch (m_Computer->getActiveAddressReachability()) {
        case NvComputer::RI_LAN:
            // This address is on-link, so treat it as a local address
            // even if it's not in RFC 1918 space or it's an IPv6 address.
            m_StreamConfig.streamingRemotely = STREAM_CFG_LOCAL;
            break;
        case NvComputer::RI_VPN:
            // It looks like our route to this PC is over a VPN, so cap at 1024 bytes.
            // Treat it as remote even if the target address is in RFC 1918 address space.
            m_StreamConfig.streamingRemotely = STREAM_CFG_REMOTE;
            m_StreamConfig.packetSize = 1024;
            break;
        default:
            // If we don't have reachability info, let moonlight-common-c decide.
            m_StreamConfig.streamingRemotely = STREAM_CFG_AUTO;
            break;
        }
    }

    // If the user has chosen YUV444 without adjusting the bitrate but the host doesn't
    // support YUV444 streaming, use the default non-444 bitrate for the stream instead.
    // This should provide equivalent image quality for YUV420 as the stream would have
    // had if the host supported YUV444 (though obviously with 4:2:0 subsampling).
    // If the user has adjusted the bitrate from default, we'll assume they really wanted
    // that value and not second guess them.
    if (m_Preferences->enableYUV444 &&
        !(m_StreamConfig.supportedVideoFormats & VIDEO_FORMAT_MASK_YUV444) &&
        m_StreamConfig.bitrate == StreamingPreferences::getDefaultBitrate(m_StreamConfig.width,
                                                                          m_StreamConfig.height,
                                                                          m_StreamConfig.fps,
                                                                          true)) {
        m_StreamConfig.bitrate = StreamingPreferences::getDefaultBitrate(m_StreamConfig.width,
                                                                         m_StreamConfig.height,
                                                                         m_StreamConfig.fps,
                                                                         false);
    }

    // Likewise, a PyroWave default bitrate is far too high for the H.264
    // fallback used when the host or this PC can't do PyroWave.
    if (m_Preferences->videoCodecConfig == StreamingPreferences::VCC_FORCE_PYROWAVE &&
        !(m_StreamConfig.supportedVideoFormats & VIDEO_FORMAT_MASK_PYROWAVE) &&
        m_StreamConfig.bitrate == StreamingPreferences::getDefaultPyroWaveBitrate(m_StreamConfig.width,
                                                                                  m_StreamConfig.height,
                                                                                  m_StreamConfig.fps,
                                                                                  m_Preferences->enableYUV444,
                                                                                  m_Preferences->enableHdr)) {
        m_StreamConfig.bitrate = StreamingPreferences::getDefaultBitrate(m_StreamConfig.width,
                                                                         m_StreamConfig.height,
                                                                         m_StreamConfig.fps,
                                                                         false);
    }

    setIntraRefreshEnabled(m_Preferences->useIntraRefresh);

    // PyroWave partial frames: let the receive thread release a frame that
    // lost optional detail by its VRR slot instead of after a fixed silence.
    // Nothing is published unless the VRR pacer runs timestamp playout.
#ifdef HAVE_FFMPEG
    VrrReceiveDeadline::clear();
#ifdef Q_OS_WIN
    LiSetVideoFrameStartCallback(qgetenv("MOONLIGHT_VRR_COMPOSITION_GAP_REFRESH") == "1" ?
                                    VrrPacingWorker::notifyFrameStart : nullptr);
#endif
    LiSetVideoReassemblyDeadlineCallback([](uint32_t rtpTimestamp) {
        return VrrReceiveDeadline::deadlineUs(rtpTimestamp, LiGetMicroseconds());
    });
#else
    LiSetVideoReassemblyDeadlineCallback(nullptr);
#endif

    if (m_StreamConfig.supportedVideoFormats & VIDEO_FORMAT_MASK_PYROWAVE) {
        m_StreamConfig.pyrowaveLinkMbps = NetworkBuffers::routedWiredLinkMbps(
            QHostAddress(m_Computer->activeAddress.address()));
        // Calibration's loss-free frame pace. Hosts without support ignore it.
        m_StreamConfig.pyrowavePaceMbps = (std::max)(0, m_Preferences->pyroWavePaceMbps);
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "PyroWave pacing hints: link %d Mbps, calibrated pace %d Mbps",
                    m_StreamConfig.pyrowaveLinkMbps, m_StreamConfig.pyrowavePaceMbps);
    }
    // The Steam Controller (2026) haptic and settings relays are registered here rather than in
    // k_ConnCallbacks, which keeps its V1 layout. They are delivered straight to the driver's
    // registry (not through the SDL event queue: haptics are latency sensitive and the driver
    // has its own writer thread). The extended common-c is required (steamcontrollerprotocol.h).
    int err = LiStartConnectionWithSteamController(&hostInfo, &m_StreamConfig,
                                                   &k_ConnCallbacks,
                                                   &m_VideoCallbacks,
                                                   &m_AudioCallbacks,
                                                   NULL, 0, NULL, 0,
#if defined(Q_OS_WIN) && SDL_VERSION_ATLEAST(2, 24, 0)
                                                   DualSenseHaptics::receiveSpeaker,
#else
                                                   nullptr,
#endif
                                                   SteamControllerHost::clSteamHaptic,
                                                   SteamControllerHost::clSteamSettings);
    if (err != 0) {
        // We already displayed an error dialog in the stage failure
        // listener.
        return false;
    }

    m_ConnectionStartedAtTicks = SDL_GetTicks();
    m_HostLaunchWarning = LaunchWarning::text(launchWarning);
    emit connectionStarted();
    return true;
}

void Session::flushWindowEvents()
{
    // Pump events to ensure all pending OS events are posted
    SDL_PumpEvents();

    // Insert a barrier to discard any additional window events.
    // We don't use SDL_FlushEvent() here because it could cause
    // important events to be lost.
    m_FlushingWindowEventsRef++;

    // This event will cause us to set m_FlushingWindowEvents back to false.
    SDL_Event flushEvent = {};
    flushEvent.type = SDL_USEREVENT;
    flushEvent.user.code = SDL_CODE_FLUSH_WINDOW_EVENT_BARRIER;
    SDL_PushEvent(&flushEvent);
}

void Session::setShouldExit(bool quitHostApp)
{
    // If the caller has explicitly asked us to quit the host app,
    // override whatever the preferences say and do it. If the
    // caller doesn't override to force quit, let the preferences
    // dictate what we do. This must not modify the shared preferences,
    // or a later save would persist it as the user's setting.
    if (quitHostApp) {
        m_QuitHostAppRequested = true;
    }

    m_ShouldExit = true;
}

void Session::start()
{
    // Wait for any old session to finish cleanup
    s_ActiveSessionSemaphore.acquire();

    // We're now active
    s_ActiveSession = this;

#if defined(Q_OS_DARWIN) && defined(HAVE_FFMPEG)
    if (m_Preferences->enableVrr && !m_Preferences->timestampPacing() && m_Preferences->effectiveVsync() &&
            m_Preferences->ultraLowLatencyVrr) {
        qualifyMacUltraLowLatencyVrr();
        const bool qualified = m_PresentationSettings.ultraLowLatencyVrr;
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "Ultra Low Latency VRR: %s, streaming at %d FPS",
                    qualified ? "native Metal presenter qualified" : "native Metal presenter unavailable",
                    m_StreamConfig.fps);
        if (!qualified) {
            emitLaunchWarning(tr("Ultra Low Latency VRR is not supported on this display or system. An external variable-refresh display and compatible native fullscreen Metal renderer are required. Low-latency presentation will not be used."));
        }
    }
#endif

    if (m_Preferences->traceVrrFrames) {
        Utils::flushLogs();
        const QJsonObject metadata{
            {"requested_width", m_StreamConfig.width},
            {"requested_height", m_StreamConfig.height},
            {"requested_fps", m_StreamConfig.fps},
            {"bitrate_kbps", m_StreamConfig.bitrate},
            {"vrr_requested", m_Preferences->enableVrr},
            {"vrr_qualified", m_PresentationSettings.enableVrr},
            {"display_refresh_hz", m_PresentationSettings.refreshRate},
            {"latency_mode", m_PresentationSettings.vrrLatencyMode},
            {"vrr_buffer_per_mille", m_PresentationSettings.vrrTimingOptions.bufferPerMille},
            {"vrr_target_hundredths", m_PresentationSettings.vrrTimingOptions.targetHundredths},
            {"vrr_history_seconds", m_PresentationSettings.vrrTimingOptions.historySeconds},
            {"vrr_tolerance_us", m_PresentationSettings.vrrTimingOptions.toleranceUs},
            {"reduce_judder", m_PresentationSettings.smoothVrrFrameTiming},
            {"timestamp_pacing", m_PresentationSettings.timestampPacing.enabled},
            {"timestamp_smoothing", m_PresentationSettings.timestampPacing.smoothing},
            {"timestamp_target_per_mille", m_PresentationSettings.timestampPacing.targetPerMille},
            {"timestamp_min_buffer_ms", m_PresentationSettings.timestampPacing.minBufferMs},
            {"timestamp_max_buffer_ms", m_PresentationSettings.timestampPacing.maxBufferMs},
            {"timestamp_vsync_margin_us", m_PresentationSettings.timestampPacing.vsyncMarginUs}
        };
        QString error;
        m_DiagnosticCapture = DiagnosticCapture::begin(DiagnosticCapture::rootDirectory(), metadata, error);
        if (m_DiagnosticCapture) {
            // The settings page shows the global preferences' status
            StreamingPreferences::get()->setDiagnosticsStatus(tr("Recording folder: %1. Disconnect before exporting.")
                .arg(QDir::toNativeSeparators(m_DiagnosticCapture->directory())));
            qInfo() << "VRR diagnostic capture:" << m_DiagnosticCapture->directory();
        }
        else {
            StreamingPreferences::get()->setDiagnosticsStatus(error);
            qWarning() << "Settings diagnostics not enabled:" << error;
        }
    }

    // Initialize the gamepad code with our preferences
    // NB: m_InputHandler must be initialize before starting the connection.
    m_InputHandler = new SdlInputHandler(*m_Preferences, m_StreamConfig.width, m_StreamConfig.height);

    // Kick off the async connection thread then return to the caller to pump the event loop
    auto thread = new AsyncConnectionStartThread(this);
    QObject::connect(thread, &QThread::finished, this, &Session::exec);
    QObject::connect(thread, &QThread::finished, thread, &QThread::deleteLater);
    thread->start();
}

void Session::interrupt()
{
    // Stop any connection in progress
    LiInterruptConnection();

    // Inject a quit event to our SDL event loop
    SDL_Event event;
    event.type = SDL_QUIT;
    event.quit.timestamp = SDL_GetTicks();
    SDL_PushEvent(&event);
}

void Session::exec()
{
    // If the connection failed, clean up and abort the connection.
    if (!m_AsyncConnectionSuccess) {
        if (m_Window) {
            SDL_DestroyWindow(m_Window);
            m_Window = nullptr;
        }
        delete m_InputHandler;
        m_InputHandler = nullptr;
        SDL_QuitSubSystem(SDL_INIT_VIDEO);
        QThreadPool::globalInstance()->start(new DeferredSessionCleanupTask(this));
        return;
    }

    // Pump the Qt event loop one last time before we create our SDL window
    // This is sometimes necessary for the QML code to process any signals
    // we've emitted from the async connection thread.
    QCoreApplication::processEvents(QEventLoop::ExcludeUserInputEvents);
    QCoreApplication::sendPostedEvents();

#ifdef STEAM_LINK
    // We need a little delay before creating the window or we will trigger some kind
    // of graphics driver bug on Steam Link that causes a jagged overlay to appear in
    // the top right corner randomly.
    SDL_Delay(500);
#endif

    // Request at least 8 bits per color for GL
    SDL_GL_SetAttribute(SDL_GL_RED_SIZE, 8);
    SDL_GL_SetAttribute(SDL_GL_GREEN_SIZE, 8);
    SDL_GL_SetAttribute(SDL_GL_BLUE_SIZE, 8);

    // Disable depth and stencil buffers
    SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 0);
    SDL_GL_SetAttribute(SDL_GL_STENCIL_SIZE, 0);

    // We always want a resizable window with High DPI enabled
    Uint32 defaultWindowFlags = SDL_WINDOW_ALLOW_HIGHDPI | SDL_WINDOW_RESIZABLE;

    // If we're starting in windowed mode and the Moonlight GUI is maximized or
    // minimized, match that with the streaming window.
    if (!m_IsFullScreen && m_QtWindow != nullptr) {
#if QT_VERSION >= QT_VERSION_CHECK(5, 10, 0)
        // Qt 5.10+ can propagate multiple states together
        if (m_QtWindow->windowStates() & Qt::WindowMaximized) {
            defaultWindowFlags |= SDL_WINDOW_MAXIMIZED;
        }
        if (m_QtWindow->windowStates() & Qt::WindowMinimized) {
            defaultWindowFlags |= SDL_WINDOW_MINIMIZED;
        }
#else
        // Qt 5.9 only supports a single state at a time
        if (m_QtWindow->windowState() == Qt::WindowMaximized) {
            defaultWindowFlags |= SDL_WINDOW_MAXIMIZED;
        }
        else if (m_QtWindow->windowState() == Qt::WindowMinimized) {
            defaultWindowFlags |= SDL_WINDOW_MINIMIZED;
        }
#endif
    }

    const bool reuseFullscreenWindow = m_Window != nullptr;
    if (!m_Window) {
        int x, y, width, height;
        getWindowDimensions(x, y, width, height);
        m_Window = createStreamWindow(x, y, width, height, defaultWindowFlags);
        if (!m_Window) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "SDL_CreateWindow() failed: %s",
                         SDL_GetError());

            delete m_InputHandler;
            m_InputHandler = nullptr;
            SDL_QuitSubSystem(SDL_INIT_VIDEO);
            QThreadPool::globalInstance()->start(new DeferredSessionCleanupTask(this));
            return;
        }
    }

    m_InputHandler->setWindow(m_Window);

    // Under Gamescope, record what each display source says for this stream
    m_DisplayProbe.start(m_Window);

    QSvgRenderer svgIconRenderer(QString(":/res/moonlight.svg"));
    QImage svgImage(ICON_SIZE, ICON_SIZE, QImage::Format_RGBA8888);
    svgImage.fill(0);

    QPainter svgPainter(&svgImage);
    svgIconRenderer.render(&svgPainter);
    SDL_Surface* iconSurface = SDL_CreateRGBSurfaceWithFormatFrom((void*)svgImage.constBits(),
                                                                  svgImage.width(),
                                                                  svgImage.height(),
                                                                  32,
                                                                  4 * svgImage.width(),
                                                                  SDL_PIXELFORMAT_RGBA32);
#ifndef Q_OS_DARWIN
    // Other platforms seem to preserve our Qt icon when creating a new window.
    if (iconSurface != nullptr) {
        // This must be called before entering full-screen mode on Windows
        // or our icon will not persist when toggling to windowed mode
        SDL_SetWindowIcon(m_Window, iconSurface);
    }
#endif

    if (!reuseFullscreenWindow) {
        // Configure the display mode before entering fullscreen.
        updateOptimalWindowDisplayMode();
        if (m_IsFullScreen) {
            SDL_SetWindowFullscreen(m_Window, m_FullScreenFlag);
        }
    }

    bool needsFirstEnterCapture = false;
    bool needsPostDecoderCreationCapture = false;

    // Avoid capturing the mouse initially for windowed relative mode.
    // We still capture in windowed absolute mode because it doesn't
    // constrain the motion of the cursor. This allows the user to
    // easily reposition or resize the window.
    if (m_IsFullScreen || m_Preferences->absoluteMouseMode) {
        // HACK: For Wayland, we wait until we get the first SDL_WINDOWEVENT_ENTER
        // event where it seems to work consistently on GNOME. For other platforms,
        // especially where SDL may call SDL_RecreateWindow(), we must only capture
        // after the decoder is created.
        if (strcmp(SDL_GetCurrentVideoDriver(), "wayland") == 0) {
            // Native Wayland: Capture on SDL_WINDOWEVENT_ENTER
            needsFirstEnterCapture = true;
        }
        else {
            // X11/XWayland: Capture after decoder creation
            needsPostDecoderCreationCapture = true;
        }
    }

    // Disable the screen saver if requested
    if (m_Preferences->keepAwake) {
        SDL_DisableScreenSaver();
    }

#ifdef HAVE_KWIN_SCANOUT_GUARD
    // Repairs KWin states that silently disable direct scanout of the stream.
    m_ScanoutGuard = KWinScanoutGuard::start(SDL_GetWindowFlags(m_Window) & SDL_WINDOW_FULLSCREEN);
#endif

    // Hide Qt's fake mouse cursor on EGLFS systems
    if (QGuiApplication::platformName() == "eglfs") {
        QGuiApplication::setOverrideCursor(QCursor(Qt::BlankCursor));
    }

    // Set timer resolution to 1 ms on Windows for greater
    // sleep precision and more accurate callback timing.
    SDL_SetHint(SDL_HINT_TIMER_RESOLUTION, "1");

    int currentDisplayIndex = SDL_GetWindowDisplayIndex(m_Window);

    // Now that we're about to stream, any SDL_QUIT event is expected
    // unless it comes from the connection termination callback where
    // (m_UnexpectedTermination is set back to true).
    m_UnexpectedTermination = false;

    // Start rich presence to indicate we're in game
    RichPresenceManager presence(*m_Preferences, m_App.name);

    // Hold the display GPU at high-performance clocks if requested
    GpuPerformanceHold gpuPerformance(m_Preferences->highPerformanceGpuPower);

    // The graphs take the side the user picked and the text stats the other
    const bool graphsOnLeft =
            m_Preferences->performanceGraphPosition == StreamingPreferences::PGP_LEFT;
    m_OverlayManager.setOverlayAnchor(Overlay::OverlayDebugGraphs,
                                      graphsOnLeft ? Overlay::OverlayAnchorTopLeft
                                                   : Overlay::OverlayAnchorTopRight);
    m_OverlayManager.setOverlayAnchor(Overlay::OverlayDebug,
                                      graphsOnLeft ? Overlay::OverlayAnchorTopRight
                                                   : Overlay::OverlayAnchorTopLeft);

    // Show the configured stats overlay arrangement if requested by the user.
    setStatsOverlayEnabled(m_Preferences->showPerformanceOverlay);
    m_OverlayManager.setTimingGraphState(m_Preferences->showFrametimeGraph);

    // Switch to async logging mode when we enter the SDL loop
    StreamUtils::enterAsyncLoggingMode();

    m_InputHandler->initializeControllers();

    // Hijack this thread to be the SDL main thread. We have to do this
    // because we want to suspend all Qt processing until the stream is over.
    SDL_Event event;
    bool streamWindowFocused = false;
    auto notifyDecoderWindowState = [this](uint32_t stateChangeFlags) {
        if (m_VideoDecoder == nullptr) {
            return;
        }

        WINDOW_STATE_CHANGE_INFO windowChangeInfo = {};
        windowChangeInfo.window = m_Window;
        windowChangeInfo.stateChangeFlags = stateChangeFlags;

        // State-only notifications are advisory.  Legacy renderers may return
        // false for these new flags, but they must never force a renderer reset.
        m_VideoDecoder->notifyWindowChanged(&windowChangeInfo);
    };

    // The async thread only supplies this after RTSP connection success. Start
    // its lifetime when the streaming window is ready, without a Qt dialog.
    bool hostWarningVisible = !m_HostLaunchWarning.isEmpty();
    const auto hostWarningExpiresAt = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    if (hostWarningVisible) {
        m_OverlayManager.setStatusMessage(Overlay::StatusSource::HostLaunch,
                                         m_HostLaunchWarning.toUtf8().toStdString());
        m_HostLaunchWarning.clear();
    }

    for (;;) {
        if (hostWarningVisible && std::chrono::steady_clock::now() >= hostWarningExpiresAt) {
            m_OverlayManager.setStatusMessage(Overlay::StatusSource::HostLaunch, "");
            hostWarningVisible = false;
        }
#if SDL_VERSION_ATLEAST(2, 0, 18) && !defined(STEAM_LINK)
        Uint32 eventWaitTimeoutMs = 1000;
#endif
        if (!streamWindowFocused) {
            const Uint32 elapsedMs = SDL_GetTicks() - m_ConnectionStartedAtTicks;
            if (elapsedMs >= 2000) {
                SDL_RaiseWindow(m_Window);
                streamWindowFocused = true;
            }
            else {
#if SDL_VERSION_ATLEAST(2, 0, 18) && !defined(STEAM_LINK)
                eventWaitTimeoutMs = std::min(eventWaitTimeoutMs, 2000 - elapsedMs);
#endif
            }
        }

#if SDL_VERSION_ATLEAST(2, 0, 18) && !defined(STEAM_LINK)
        // SDL 2.0.18 has a proper wait event implementation that uses platform
        // support to block on events rather than polling on Windows, macOS, X11,
        // and Wayland. It will fall back to 1 ms polling if a joystick is
        // connected, so we don't use it for STEAM_LINK to ensure we only poll
        // every 10 ms.
        //
        // NB: This behavior was introduced in SDL 2.0.16, but had a few critical
        // issues that could cause indefinite timeouts, delayed joystick detection,
        // and other problems.
        if (!SDL_WaitEventTimeout(&event, static_cast<int>(eventWaitTimeoutMs))) {
            presence.runCallbacks();
            continue;
        }
#else
        // We explicitly use SDL_PollEvent() and SDL_Delay() because
        // SDL_WaitEvent() has an internal SDL_Delay(10) inside which
        // blocks this thread too long for high polling rate mice and high
        // refresh rate displays.
        if (!SDL_PollEvent(&event)) {
#ifndef STEAM_LINK
            SDL_Delay(1);
#else
            // Waking every 1 ms to process input is too much for the low performance
            // ARM core in the Steam Link, so we will wait 10 ms instead.
            SDL_Delay(10);
#endif
            presence.runCallbacks();
            continue;
        }
#endif
        switch (event.type) {
        case SDL_QUIT:
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "Quit event received");
            goto DispatchDeferredCleanup;

        case SDL_APP_WILLENTERBACKGROUND:
            notifyDecoderWindowState(WINDOW_STATE_CHANGE_SUSPENDED);
            break;

        case SDL_APP_DIDENTERFOREGROUND:
            LiResetCaptureClock();
            notifyDecoderWindowState(WINDOW_STATE_CHANGE_RESTORED);
            break;

        case SDL_USEREVENT:
            switch (event.user.code) {
            case SDL_CODE_FRAME_READY:
                if (m_VideoDecoder != nullptr) {
                    m_VideoDecoder->renderFrameOnMainThread();
                }
                break;
            case SDL_CODE_FLUSH_WINDOW_EVENT_BARRIER:
                m_FlushingWindowEventsRef--;
                break;
            case SDL_CODE_GAMECONTROLLER_RUMBLE:
                m_InputHandler->rumble((uint16_t)(uintptr_t)event.user.data1,
                                       (uint16_t)((uintptr_t)event.user.data2 >> 16),
                                       (uint16_t)((uintptr_t)event.user.data2 & 0xFFFF));
                break;
            case SDL_CODE_GAMECONTROLLER_RUMBLE_TRIGGERS:
                m_InputHandler->rumbleTriggers((uint16_t)(uintptr_t)event.user.data1,
                                               (uint16_t)((uintptr_t)event.user.data2 >> 16),
                                               (uint16_t)((uintptr_t)event.user.data2 & 0xFFFF));
                break;
            case SDL_CODE_GAMECONTROLLER_SET_MOTION_EVENT_STATE:
                m_InputHandler->setMotionEventState((uint16_t)(uintptr_t)event.user.data1,
                                                    (uint8_t)((uintptr_t)event.user.data2 >> 16),
                                                    (uint16_t)((uintptr_t)event.user.data2 & 0xFFFF));
                break;
            case SDL_CODE_GAMECONTROLLER_SET_CONTROLLER_LED:
                m_InputHandler->setControllerLED((uint16_t)(uintptr_t)event.user.data1,
                                                 (uint8_t)((uintptr_t)event.user.data2 >> 16),
                                                 (uint8_t)((uintptr_t)event.user.data2 >> 8),
                                                 (uint8_t)((uintptr_t)event.user.data2));
                break;
            case SDL_CODE_GAMECONTROLLER_SET_ADAPTIVE_TRIGGERS:
                m_InputHandler->setAdaptiveTriggers((uint16_t)(uintptr_t)event.user.data1,
                                                    (DualSenseOutputReport *)event.user.data2);
                break;
            case SDL_CODE_GAMEPAD_MENU_TRIGGER_TIMER:
                m_InputHandler->handleGamepadMenuTriggerTimers();
                break;
            case SDL_CODE_STEAM_CONTROLLER_LINK:
                m_InputHandler->handleSteamControllerEvent(&event.user);
                break;
            default:
                SDL_assert(false);
            }
            break;

        case SDL_WINDOWEVENT:
#ifdef HAVE_KWIN_SCANOUT_GUARD
            if (m_ScanoutGuard) {
                m_ScanoutGuard->setFullscreen(SDL_GetWindowFlags(m_Window) & SDL_WINDOW_FULLSCREEN);
            }
#endif
            switch (event.window.event) {
            case SDL_WINDOWEVENT_MINIMIZED:
            case SDL_WINDOWEVENT_HIDDEN:
                notifyDecoderWindowState(WINDOW_STATE_CHANGE_MINIMIZED);
                break;
            case SDL_WINDOWEVENT_RESTORED:
                LiResetCaptureClock();
                [[fallthrough]];
            case SDL_WINDOWEVENT_SHOWN:
                notifyDecoderWindowState(WINDOW_STATE_CHANGE_RESTORED);
                break;
            }

            // Early handling of some events
            switch (event.window.event) {
            case SDL_WINDOWEVENT_FOCUS_LOST:
                if (m_Preferences->muteOnFocusLoss) {
                    m_AudioMuted = true;
                }
                m_InputHandler->notifyFocusLost();
                break;
            case SDL_WINDOWEVENT_FOCUS_GAINED:
                if (m_Preferences->muteOnFocusLoss) {
                    m_AudioMuted = false;
                }
                m_InputHandler->notifyFocusGained();
                break;
            case SDL_WINDOWEVENT_LEAVE:
                m_InputHandler->notifyMouseLeave();
                break;
            }

            presence.runCallbacks();

            // Capture the mouse on SDL_WINDOWEVENT_ENTER if needed
            if (needsFirstEnterCapture && event.window.event == SDL_WINDOWEVENT_ENTER) {
                m_InputHandler->setCaptureActive(true);
                needsFirstEnterCapture = false;
            }

            // The gamepad menu is sized for the window it was drawn for, so
            // redraw it if the window changed size underneath it.
            if (event.window.event == SDL_WINDOWEVENT_SIZE_CHANGED && m_GamepadMenuOpen) {
                refreshStatusOverlay();
            }

            // We want to recreate the decoder for resizes (full-screen toggles) and the initial shown event.
            // We use SDL_WINDOWEVENT_SIZE_CHANGED rather than SDL_WINDOWEVENT_RESIZED because the latter doesn't
            // seem to fire when switching from windowed to full-screen on X11.
            if (event.window.event != SDL_WINDOWEVENT_SIZE_CHANGED &&
                (event.window.event != SDL_WINDOWEVENT_SHOWN || m_VideoDecoder != nullptr)) {
                // Check that the window display hasn't changed. If it has, we want
                // to recreate the decoder to allow it to adapt to the new display.
                // This will allow Pacer to pull the new display refresh rate.
#if SDL_VERSION_ATLEAST(2, 0, 18)
                // On SDL 2.0.18+, there's an event for this specific situation
                if (event.window.event != SDL_WINDOWEVENT_DISPLAY_CHANGED) {
                    break;
                }
#else
                // Prior to SDL 2.0.18, we must check the display index for each window event
                if (SDL_GetWindowDisplayIndex(m_Window) == currentDisplayIndex) {
                    break;
                }
#endif
            }
#ifdef Q_OS_WIN32
            // We can get a resize event after being minimized. Recreating the renderer at that time can cause
            // us to start drawing on the screen even while our window is minimized. Minimizing on Windows also
            // moves the window to -32000, -32000 which can cause a false window display index change. Avoid
            // that whole mess by never recreating the decoder if we're minimized.
            else if (SDL_GetWindowFlags(m_Window) & SDL_WINDOW_MINIMIZED) {
                break;
            }
#endif

            if (m_FlushingWindowEventsRef > 0) {
                // Ignore window events for renderer reset if flushing
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "Dropping window event during flush: %d (%d %d)",
                            event.window.event,
                            event.window.data1,
                            event.window.data2);
                break;
            }

            // Allow the renderer to handle the state change without being recreated
            if (m_VideoDecoder) {
                bool forceRecreation = false;

                WINDOW_STATE_CHANGE_INFO windowChangeInfo = {};
                windowChangeInfo.window = m_Window;

                if (event.window.event == SDL_WINDOWEVENT_SIZE_CHANGED) {
                    windowChangeInfo.stateChangeFlags |= WINDOW_STATE_CHANGE_SIZE;

                    windowChangeInfo.width = event.window.data1;
                    windowChangeInfo.height = event.window.data2;
                }

                int newDisplayIndex = SDL_GetWindowDisplayIndex(m_Window);

                // A DISPLAY_CHANGED notification can describe a refresh-mode
                // switch on the same monitor, not just a move to another
                // display. Some backends report that mode transition as a
                // size change instead, so cover both before letting an
                // adapter retain the old immutable timing period.
                bool refreshMayHaveChanged = newDisplayIndex != currentDisplayIndex ||
                    event.window.event == SDL_WINDOWEVENT_SIZE_CHANGED;
#if SDL_VERSION_ATLEAST(2, 0, 18)
                refreshMayHaveChanged = refreshMayHaveChanged ||
                    event.window.event == SDL_WINDOWEVENT_DISPLAY_CHANGED;
#endif
#if defined(Q_OS_DARWIN) && defined(HAVE_FFMPEG)
                forceRecreation = refreshMayHaveChanged && invalidateMacUltraLowLatencyVrrIfDisplayChanged();
#endif
                if (m_PresentationSettings.enableVrr && refreshMayHaveChanged) {
                    int currentRefreshRate = 0;
                    bool adaptiveDisplayAvailable = true;
#ifdef Q_OS_DARWIN
                    adaptiveDisplayAvailable = queryMacDisplayTiming(m_Window).supportsVariableRefresh();
#endif
                    if (!StreamUtils::tryGetDisplayRefreshRate(m_Window,
                                                               currentRefreshRate) ||
                            currentRefreshRate != m_PresentationSettings.refreshRate ||
                            !adaptiveDisplayAvailable) {
                        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                                    "VRR disabled for this session after display timing changed or became unavailable; falling back to fixed pacing");
                        m_PresentationSettings.enableVrr = false;
                        forceRecreation = true;
                    }
                }

                if (newDisplayIndex != currentDisplayIndex) {
                    windowChangeInfo.stateChangeFlags |= WINDOW_STATE_CHANGE_DISPLAY;

                    windowChangeInfo.displayIndex = newDisplayIndex;

                    // A VRR session's refresh is intentionally immutable. If
                    // the window crosses to a display with a different (or
                    // unreadable) refresh, recreate the decoder on the safe
                    // legacy path instead of pacing against a stale period.
                    SDL_DisplayMode oldMode, newMode;
                    if (SDL_GetCurrentDisplayMode(currentDisplayIndex, &oldMode) < 0 ||
                            SDL_GetCurrentDisplayMode(newDisplayIndex, &newMode) < 0 ||
                            oldMode.refresh_rate != newMode.refresh_rate) {
                        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                    "Forcing renderer recreation due to refresh rate change between displays");
                        if (m_PresentationSettings.enableVrr) {
                            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                                        "VRR disabled for this session after display refresh changed; falling back to fixed pacing");
                            m_PresentationSettings.enableVrr = false;
                        }
                        forceRecreation = true;
                    }
                }

                if (!forceRecreation && m_VideoDecoder->notifyWindowChanged(&windowChangeInfo)) {
                    // Update the window display mode based on our current monitor
                    // NB: Avoid a useless modeset by only doing this if it changed.
                    if (newDisplayIndex != currentDisplayIndex) {
                        currentDisplayIndex = newDisplayIndex;
                        updateOptimalWindowDisplayMode();
                    }

                    break;
                }
            }

            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "Recreating renderer for window event: %d (%d %d)",
                        event.window.event,
                        event.window.data1,
                        event.window.data2);

            // Fall through
        case SDL_RENDER_DEVICE_RESET:

            if (event.type != SDL_WINDOWEVENT) {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "Recreating renderer by internal request: %d",
                            event.type);
            }

            SDL_LockMutex(m_DecoderLock);

            // Destroy the old decoder
            delete m_VideoDecoder;

            // Insert a barrier to discard any additional window events
            // that could cause the renderer to be and recreated again.
            // We don't use SDL_FlushEvent() here because it could cause
            // important events to be lost.
            flushWindowEvents();

            // Update the window display mode based on our current monitor
            // NB: Avoid a useless modeset by only doing this if it changed.
            if (currentDisplayIndex != SDL_GetWindowDisplayIndex(m_Window)) {
                currentDisplayIndex = SDL_GetWindowDisplayIndex(m_Window);
                updateOptimalWindowDisplayMode();
            }

            // Now that the old decoder is dead, flush any events it may
            // have queued to reset itself (if this reset was the result
            // of device loss or an internal error).
            SDL_PumpEvents();
            SDL_FlushEvent(SDL_RENDER_DEVICE_RESET);

            // Choose a new decoder (hopefully the same one, but possibly not
            // if a GPU was removed).  Reset paths intentionally reuse the
            // presentation snapshot from Session::initialize() rather than
            // observing a mutable settings object midway through a stream.
            // Only applyStreamSetting() and the Mac display check below
            // change the snapshot, on purpose.
#if defined(Q_OS_DARWIN) && defined(HAVE_FFMPEG)
            invalidateMacUltraLowLatencyVrrIfDisplayChanged();
#endif
            if (!chooseDecoder(m_PresentationSettings.decoderSelection,
                               m_PresentationSettings.rendererSelection,
                               m_Window, m_ActiveVideoFormat, m_ActiveVideoWidth,
                               m_ActiveVideoHeight, m_ActiveVideoFrameRate,
                               m_PresentationSettings.effectiveVsync,
                               m_PresentationSettings.enableFramePacing,
                               false,
                               s_ActiveSession->m_VideoDecoder,
                               m_PresentationSettings.enableVrr,
                               m_PresentationSettings.enableVrr ||
                                   timestampPacingPrefersVulkan(m_PresentationSettings.timestampPacing.enabled),
                               m_PresentationSettings.fsr1Upscaling,
                               m_PresentationSettings.fsr1RcasSharpness,
                               m_PresentationSettings.ls1Upscaling,
                               m_PresentationSettings.ls1Sharpness,
                               m_PresentationSettings.makoUpscaling,
                               m_PresentationSettings.makoSharpness,
                               m_PresentationSettings.downscalingFilter,
                               m_PresentationSettings.refreshRate,
                               &m_PresentationSettings.enableVrr,
                               m_PresentationSettings.smoothVrrFrameTiming,
                               m_PresentationSettings.gamescopeMailbox,
                               m_PresentationSettings.vrrLatencyMode,
                               m_PresentationSettings.gamescopeRepaint,
                               m_PresentationSettings.vrrTimingOptions,
                               m_PresentationSettings.ditheringMode,
                               m_PresentationSettings.temporalDithering,
                               m_PresentationSettings.debandMode,
                               m_PresentationSettings.ditherGrainMode,
                               m_PresentationSettings.timestampPacing,
                               m_PresentationSettings.enableVrr && m_PresentationSettings.ultraLowLatencyVrr)) {
                SDL_UnlockMutex(m_DecoderLock);
                SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                             "Failed to recreate decoder after reset");
                emit displayLaunchError(tr("Unable to initialize video decoder. Please check your streaming settings and try again."));
                goto DispatchDeferredCleanup;
            }

            // As of SDL 2.0.12, SDL_RecreateWindow() doesn't carry over mouse capture
            // or mouse hiding state to the new window. By capturing after the decoder
            // is set up, this ensures the window re-creation is already done.
            if (needsPostDecoderCreationCapture) {
                m_InputHandler->setCaptureActive(true);
                needsPostDecoderCreationCapture = false;
            }

            // Request an IDR frame to complete the reset
            LiRequestIdrFrame();

            // Set HDR mode. We may miss the callback if we're in the middle
            // of recreating our decoder at the time the HDR transition happens.
            m_VideoDecoder->setHdrMode(LiGetCurrentHostDisplayHdrMode());

            // After a window resize, we need to reset the pointer lock region
            m_InputHandler->updatePointerRegionLock();

            // The gamepad menu offers the video options this renderer runs
            m_VideoOptions = m_VideoDecoder->getVideoOptions();
            if (m_GamepadMenuOpen) {
                refreshStatusOverlay();
            }

            SDL_UnlockMutex(m_DecoderLock);
            break;

        case SDL_KEYUP:
        case SDL_KEYDOWN:
            presence.runCallbacks();
            m_InputHandler->handleKeyEvent(&event.key);
            break;
        case SDL_MOUSEBUTTONDOWN:
        case SDL_MOUSEBUTTONUP:
            presence.runCallbacks();
            m_InputHandler->handleMouseButtonEvent(&event.button);
            break;
        case SDL_MOUSEMOTION:
            m_InputHandler->handleMouseMotionEvent(&event.motion);
            break;
        case SDL_MOUSEWHEEL:
            m_InputHandler->handleMouseWheelEvent(&event.wheel);
            break;
        case SDL_CONTROLLERAXISMOTION:
            m_InputHandler->handleControllerAxisEvent(&event.caxis);
            break;
        case SDL_CONTROLLERBUTTONDOWN:
        case SDL_CONTROLLERBUTTONUP:
            presence.runCallbacks();
            m_InputHandler->handleControllerButtonEvent(&event.cbutton);
            break;
#if SDL_VERSION_ATLEAST(2, 0, 14)
        case SDL_CONTROLLERSENSORUPDATE:
            m_InputHandler->handleControllerSensorEvent(&event.csensor);
            break;
        case SDL_CONTROLLERTOUCHPADDOWN:
        case SDL_CONTROLLERTOUCHPADUP:
        case SDL_CONTROLLERTOUCHPADMOTION:
            m_InputHandler->handleControllerTouchpadEvent(&event.ctouchpad);
            break;
#endif
#if SDL_VERSION_ATLEAST(2, 24, 0)
        case SDL_JOYBATTERYUPDATED:
            m_InputHandler->handleJoystickBatteryEvent(&event.jbattery);
            break;
#endif
        case SDL_CONTROLLERDEVICEADDED:
        case SDL_CONTROLLERDEVICEREMOVED:
            m_InputHandler->handleControllerDeviceEvent(&event.cdevice);
            break;
        case SDL_JOYDEVICEADDED:
            m_InputHandler->handleJoystickArrivalEvent(&event.jdevice);
            break;
        case SDL_FINGERDOWN:
        case SDL_FINGERMOTION:
        case SDL_FINGERUP:
            m_InputHandler->handleTouchFingerEvent(&event.tfinger);
            break;
        case SDL_DISPLAYEVENT:
            switch (event.display.event) {
            case SDL_DISPLAYEVENT_CONNECTED:
            case SDL_DISPLAYEVENT_DISCONNECTED:
                m_InputHandler->updatePointerRegionLock();
                break;
            }
            break;
        }
    }

DispatchDeferredCleanup:
    m_OverlayManager.setStatusMessage(Overlay::StatusSource::HostLaunch, "");
    m_HostLaunchWarning.clear();
    // Switch back to synchronous logging mode
    StreamUtils::exitAsyncLoggingMode();

    // Uncapture the mouse and hide the window immediately,
    // so we can return to the Qt GUI ASAP.
    m_InputHandler->setCaptureActive(false);
    SDL_EnableScreenSaver();
#ifdef HAVE_KWIN_SCANOUT_GUARD
    m_ScanoutGuard.reset();
#endif
    SDL_SetHint(SDL_HINT_TIMER_RESOLUTION, "0");
    if (QGuiApplication::platformName() == "eglfs") {
        QGuiApplication::restoreOverrideCursor();
    }

    // Raise any keys that are still down
    m_InputHandler->raiseAllKeys();

    // Destroy the input handler now. This must be destroyed
    // before allowwing the UI to continue execution or it could
    // interfere with SDLGamepadKeyNavigation.
    delete m_InputHandler;
    m_InputHandler = nullptr;

    // Destroy the decoder, since this must be done on the main thread
    // NB: This must happen before LiStopConnection() for pull-based
    // decoders.
    SDL_LockMutex(m_DecoderLock);
    delete m_VideoDecoder;
    m_VideoDecoder = nullptr;
    SDL_UnlockMutex(m_DecoderLock);

    // Propagate state changes from the SDL window back to the Qt window
    //
    // NB: We're making a conscious decision not to propagate the maximized
    // or normal state of the window here. The thinking is that users may
    // routinely maximize the streaming window simply to view the stream
    // in a larger window, but they don't necessarily want the UI in such
    // a large window.
    if (!m_IsFullScreen && m_QtWindow != nullptr && m_Window != nullptr) {
#if QT_VERSION >= QT_VERSION_CHECK(5, 10, 0)
        if (SDL_GetWindowFlags(m_Window) & SDL_WINDOW_MINIMIZED) {
            m_QtWindow->setWindowStates(m_QtWindow->windowStates() | Qt::WindowMinimized);
        }
        else if (m_QtWindow->windowStates() & Qt::WindowMinimized) {
            m_QtWindow->setWindowStates(m_QtWindow->windowStates() & ~Qt::WindowMinimized);
        }
#else
        if (SDL_GetWindowFlags(m_Window) & SDL_WINDOW_MINIMIZED) {
            m_QtWindow->setWindowState(Qt::WindowMinimized);
        }
        else if (m_QtWindow->windowState() & Qt::WindowMinimized) {
            m_QtWindow->setWindowState(Qt::WindowNoState);
        }
#endif
    }

    m_DisplayProbe.stop();

    // This must be called after the decoder is deleted, because
    // the renderer may want to interact with the window
    SDL_DestroyWindow(m_Window);
    m_Window = nullptr;

    if (iconSurface != nullptr) {
        SDL_FreeSurface(iconSurface);
    }

    SDL_QuitSubSystem(SDL_INIT_VIDEO);

    // Cleanup can take a while, so dispatch it to a worker thread.
    // When it is complete, it will release our s_ActiveSessionSemaphore
    // reference.
    QThreadPool::globalInstance()->start(new DeferredSessionCleanupTask(this));
}

QString Session::vrrCalibrationContext() const
{
    QStringList networks;
    for (const auto& iface : QNetworkInterface::allInterfaces()) {
        if (!(iface.flags() & QNetworkInterface::IsUp) ||
            !(iface.flags() & QNetworkInterface::IsRunning) ||
            (iface.flags() & QNetworkInterface::IsLoopBack)) continue;
        QStringList addresses;
        for (const auto& entry : iface.addressEntries()) addresses << entry.ip().toString();
        addresses.sort();
        networks << iface.hardwareAddress() + ":" + addresses.join(",");
    }
    networks.sort();
    return QString("vrr13-history-1|%1|%2|%3|%4|%5")
        .arg(m_Computer->uuid).arg(m_App.id).arg(m_StreamConfig.bitrate)
        .arg(QSysInfo::kernelVersion()).arg(networks.join(";"));
}
