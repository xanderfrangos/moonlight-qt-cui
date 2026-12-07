#include "pacer.h"
#include "../../videothreadpriority.h"
#include "path.h"
#include "vrrpacingworker.h"
#include "timestamppacer.h"
#include "gamescopedisplaystate.h"
#include "../ivrrframepresenter.h"
#include "streaming/streamutils.h"
#include "streaming/vrrratepolicy.h"
#include "streaming/video/pacinglog.h"
#include "streaming/session.h"
#include "utils.h"

#ifdef Q_OS_WIN32
#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#include "dxvsyncsource.h"
#endif

#ifdef HAS_WAYLAND
#include "waylandvsyncsource.h"
#endif

#include <SDL_syswm.h>

#include <utility>

// Limit the number of queued frames to prevent excessive memory consumption
// if the V-Sync source or renderer is blocked for a while. It's important
// that the sum of all queued frames between both pacing and rendering queues
// must not exceed the number buffer pool size to avoid running the decoder
// out of available decoding surfaces.
#define MAX_QUEUED_FRAMES 3
static_assert(PACER_MAX_OUTSTANDING_FRAMES == MAX_QUEUED_FRAMES + 2,
              "PACER_MAX_OUTSTANDING_FRAMES and MAX_QUEUED_FRAMES must agree");

// We may be woken up slightly late so don't go all the way
// up to the next V-sync since we may accidentally step into
// the next V-sync period. It also takes some amount of time
// to do the render itself, so we can't render right before
// V-sync happens.
#define TIMER_SLACK_MS 3

// TEMPORARY: see pacinglog.h
static void logPacerFrame(PacingLog::Event event, const AVFrame* frame,
                          PacingLog::DropReason reason, uint64_t eventUs,
                          uint64_t renderBeginUs, uint32_t queueDepth)
{
    if (!PacingLog::active()) {
        return;
    }
    PacingLog::Record record;
    record.event = event;
    record.reason = reason;
    record.rtpValid = frame->pts >= 0 && frame->pts <= UINT32_MAX;
    record.rtpTimestamp = record.rtpValid ? static_cast<uint32_t>(frame->pts) : 0;
    record.decoderOutputUs = static_cast<uint64_t>(frame->pkt_dts);
    record.eventUs = eventUs;
    record.renderBeginUs = renderBeginUs;
    record.queueDepth = queueDepth;
    PacingLog::record(record);
}

Pacer::Pacer(IFFmpegRenderer* renderer) :
    m_RenderThread(nullptr),
    m_VsyncThread(nullptr),
    m_DeferredFreeFrame(nullptr),
    m_Stopping(false),
    m_Shutdown(false),
    m_VsyncPending(false),
    m_VsyncSource(nullptr),
    m_VsyncRenderer(renderer),
    m_MaxVideoFps(0),
    m_DisplayFps(0),
    m_Telemetry(LiGetCaptureClockEstimate)
{

}

Pacer::~Pacer()
{
    shutdown();
}

void Pacer::shutdown()
{
    if (m_Shutdown) {
        return;
    }
    m_Shutdown = true;
    if (auto capture = m_Telemetry.captureHistory().lock()) capture->close();

    if (m_VrrWorker != nullptr) {
        // The VRR worker renders on its own thread, with no V-sync source or
        // render thread here. Stop it, then stop overlay callbacks as the
        // render thread does once it has rendered its last frame.
        m_VrrWorker.reset();
        Session::get()->getOverlayManager().setOverlayRenderer(nullptr);
        return;
    }

    // The timestamp pacer feeds the render queue, so stop it before the
    // render thread. Its V-sync input stops with the V-sync thread below.
    if (m_TimestampPacer != nullptr) {
        m_TimestampPacer->stop();
    }

    {
        QMutexLocker locker(&m_FrameQueueLock);
        m_Stopping = true;
        m_PacingQueueNotEmpty.wakeAll();
        m_VsyncSignalled.wakeAll();
        m_RenderQueueNotEmpty.wakeAll();
    }

    // Stop the V-sync thread
    if (m_VsyncThread != nullptr) {
        SDL_WaitThread(m_VsyncThread, nullptr);
    }

    // Stop V-sync callbacks
    delete m_VsyncSource;
    m_VsyncSource = nullptr;

    // Stop the render thread
    if (m_RenderThread != nullptr) {
        SDL_WaitThread(m_RenderThread, nullptr);
    }
    else {
        // Stop any further overlay callbacks
        Session::get()->getOverlayManager().setOverlayRenderer(nullptr);

        // Notify the renderer that it is being destroyed soon
        // NB: This must happen on the same thread that calls renderFrame().
        m_VsyncRenderer->cleanupRenderContext();
    }

    // Nothing renders any more, so nothing can report a displayed frame
    if (m_TimestampPacer != nullptr) {
        m_VsyncRenderer->setDisplayEventSink(nullptr);
        m_VsyncRenderer->setFrameDisplayedSink(nullptr);
    }

    // Delete any remaining unconsumed frames
    while (!m_RenderQueue.isEmpty()) {
        AVFrame* frame = m_RenderQueue.dequeue();
        av_frame_free(&frame);
    }
    while (!m_PacingQueue.isEmpty()) {
        AVFrame* frame = m_PacingQueue.dequeue();
        av_frame_free(&frame);
    }
    av_frame_free(&m_DeferredFreeFrame);
}

PacerTelemetrySnapshot Pacer::telemetrySnapshot() const
{
    return m_Telemetry.snapshot();
}

CaptureLatencyStats Pacer::captureLatencyStats() const
{
    return m_Telemetry.captureLatencyStats(LiGetMicroseconds());
}

Overlay::TimingGraphSnapshot Pacer::timingGraphSnapshot() const
{
    return m_Telemetry.timingGraphSnapshot(LiGetMicroseconds());
}

PacerTelemetryCounters Pacer::telemetryCounters() const
{
    return m_Telemetry.counters();
}

Vrr13::ReadinessWindow::Snapshot Pacer::vrrReadiness(bool* active) const
{
    return m_Telemetry.vrrReadiness(active);
}

PacerFrametimeStats Pacer::takeFrametimeStats()
{
    return m_Telemetry.takeFrametimeStats();
}

CaptureDisplayLatency Pacer::takeCaptureDisplayLatency()
{
    return m_Telemetry.takeCaptureDisplayLatency();
}

uint32_t Pacer::queueDepth()
{
    if (m_VrrWorker != nullptr) {
        return (uint32_t)m_VrrWorker->queueDepth();
    }

    const uint32_t timestampDepth = m_TimestampPacer != nullptr ?
        (uint32_t)m_TimestampPacer->queueDepth() : 0;

    // This lock is only ever held across an individual enqueue or dequeue, so
    // sampling it ten times a second costs nothing measurable.
    QMutexLocker lock(&m_FrameQueueLock);
    return timestampDepth + (uint32_t)(m_PacingQueue.count() + m_RenderQueue.count());
}

void Pacer::renderOnMainThread()
{
    if (m_VrrWorker != nullptr) {
        return;
    }

    // Ignore this call for renderers that work on a dedicated render thread
    if (m_RenderThread != nullptr) {
        return;
    }

    m_FrameQueueLock.lock();

    if (!m_RenderQueue.isEmpty()) {
        AVFrame* frame = m_RenderQueue.dequeue();
        m_FrameQueueLock.unlock();

        renderFrame(frame);
    }
    else {
        m_FrameQueueLock.unlock();
    }
}

int Pacer::vsyncThread(void *context)
{
    Pacer* me = reinterpret_cast<Pacer*>(context);

    const VideoThreadPriority priority("VSync", VideoThreadPriority::Role::Deadline);

    bool async = me->m_VsyncSource->isAsync();
    for (;;) {
        bool stopping;
        // Whether a V-blank was actually observed, not a timeout or failure
        bool vblank;
        if (async) {
            // Wait for the VSync source to invoke signalVsync() or 100ms to elapse
            QMutexLocker locker(&me->m_FrameQueueLock);
            while (!me->m_Stopping && !me->m_VsyncPending) {
                if (!me->m_VsyncSignalled.wait(&me->m_FrameQueueLock, 100)) {
                    break;
                }
            }
            vblank = me->m_VsyncPending;
            me->m_VsyncPending = false;
            stopping = me->m_Stopping;
        }
        else {
            // Let the VSync source wait in the context of our thread
            vblank = me->m_VsyncSource->waitForVsync();
            if (!vblank) {
                // Fall back to a fixed delay if the VSync source fails
                //
                // NB: We don't actually expect signalVsync() to be called, since
                // this is a synchronous VSync source, but we wait on m_VsyncSignalled
                // anyway so that the destructor can immediately wake us on shutdown.
                QMutexLocker locker(&me->m_FrameQueueLock);
                if (!me->m_Stopping) {
                    me->m_VsyncSignalled.wait(&me->m_FrameQueueLock, 1000 / me->m_DisplayFps);
                }
                stopping = me->m_Stopping;
            }
            else {
                QMutexLocker locker(&me->m_FrameQueueLock);
                stopping = me->m_Stopping;
            }
        }

        if (stopping) {
            break;
        }

        const uint64_t vsyncUs = LiGetMicroseconds();
        if (vblank && PacingLog::active()) {
            PacingLog::Record record;
            record.event = PacingLog::Event::Vsync;
            record.eventUs = vsyncUs;
            PacingLog::record(record);
        }

        // The timestamp pacer only needs the V-blank times; it decides
        // which frame each one shows itself. A timeout or failed wait is not
        // a V-blank time.
        if (me->m_TimestampPacer != nullptr) {
            if (vblank) {
                me->m_TimestampPacer->onVsync(vsyncUs);
            }
            continue;
        }

        me->handleVsync(1000 / me->m_DisplayFps);
    }

    return 0;
}

int Pacer::renderThread(void* context)
{
    Pacer* me = reinterpret_cast<Pacer*>(context);

    const VideoThreadPriority priority("Render");

    for (;;) {
        // Wait for the renderer to be ready for the next frame
        me->m_VsyncRenderer->waitToRender();

        AVFrame* frame;
        {
            // Acquire the frame queue lock to protect the queue and
            // the not empty condition
            QMutexLocker locker(&me->m_FrameQueueLock);

            // Wait for a frame to be ready to render
            while (!me->m_Stopping && me->m_RenderQueue.isEmpty()) {
                me->m_RenderQueueNotEmpty.wait(&me->m_FrameQueueLock);
            }

            if (me->m_Stopping) {
                // Exit this thread
                break;
            }

            frame = me->m_RenderQueue.dequeue();
        }

        me->renderFrame(frame);
    }

    // Stop any further overlay callbacks
    Session::get()->getOverlayManager().setOverlayRenderer(nullptr);

    // Notify the renderer that it is being destroyed soon
    // NB: This must happen on the same thread that calls renderFrame().
    me->m_VsyncRenderer->cleanupRenderContext();

    return 0;
}

void Pacer::enqueueFrameForRenderingAndUnlock(AVFrame *frame)
{
    dropFrameForEnqueue(m_RenderQueue);
    m_RenderQueue.enqueue(frame);

    m_FrameQueueLock.unlock();

    if (m_RenderThread != nullptr) {
        m_RenderQueueNotEmpty.wakeOne();
    }
    else {
        SDL_Event event;

        // For main thread rendering, we'll push an event to trigger a callback
        event.type = SDL_USEREVENT;
        event.user.code = SDL_CODE_FRAME_READY;
        SDL_PushEvent(&event);
    }
}

// Called in an arbitrary thread by the IVsyncSource on V-sync
// or an event synchronized with V-sync
void Pacer::handleVsync(int timeUntilNextVsyncMillis)
{
    // Make sure initialize() has been called
    SDL_assert(m_MaxVideoFps != 0);

    m_FrameQueueLock.lock();

    // If the queue length history entries are large, be strict
    // about dropping excess frames.
    int frameDropTarget = 1;

    // If we may get more frames per second than we can display, use
    // frame history to drop frames only if consistently above the
    // one queued frame mark.
    if (m_MaxVideoFps >= m_DisplayFps) {
        for (int queueHistoryEntry : std::as_const(m_PacingQueueHistory)) {
            if (queueHistoryEntry <= 1) {
                // Be lenient as long as the queue length
                // resolves before the end of frame history
                frameDropTarget = 3;
                break;
            }
        }

        // Keep a rolling 500 ms window of pacing queue history
        if (m_PacingQueueHistory.count() == m_DisplayFps / 2) {
            m_PacingQueueHistory.dequeue();
        }

        m_PacingQueueHistory.enqueue(m_PacingQueue.count());
    }

    // Catch up if we're several frames ahead
    while (m_PacingQueue.count() > frameDropTarget) {
        AVFrame* frame = m_PacingQueue.dequeue();
        const uint32_t depth = (uint32_t)(m_PacingQueue.count() + m_RenderQueue.count());
        m_LegacyCaptureStarts.remove(frame);

        // Drop the lock while we call av_frame_free()
        m_FrameQueueLock.unlock();
        logPacerFrame(PacingLog::Event::Dropped, frame, PacingLog::DropReason::VsyncCatchUp,
                      LiGetMicroseconds(), 0, depth);
        m_Telemetry.recordLegacyDrop();
        av_frame_free(&frame);
        m_FrameQueueLock.lock();
    }

    if (m_PacingQueue.isEmpty()) {
        // Wait for a frame to arrive or our V-sync timeout to expire
        unsigned long waitTimeMs = timeUntilNextVsyncMillis > 0
            ? SDL_max(timeUntilNextVsyncMillis - TIMER_SLACK_MS, 1)
            : 0;
        if (!m_PacingQueueNotEmpty.wait(&m_FrameQueueLock, waitTimeMs)) {
            // Wait timed out - unlock and bail
            m_FrameQueueLock.unlock();
            return;
        }

        if (m_Stopping || m_PacingQueue.isEmpty()) {
            m_FrameQueueLock.unlock();
            return;
        }
    }

    // Place the first frame on the render queue
    enqueueFrameForRenderingAndUnlock(m_PacingQueue.dequeue());
}

bool Pacer::initialize(SDL_Window* window, int maxVideoFps,
                       bool enablePacing, bool enableVsync,
                       bool enableVrr, int vrrDisplayRefreshHz,
                       bool smoothVrrFrameTiming, const QString& calibrationKey,
                       int vrrLatencyMode, VrrTimingOptions vrrTimingOptions,
                       TimestampPacingOptions timestampPacing,
                       bool ultraLowLatencyVrr)
{
    m_MaxVideoFps = maxVideoFps;
    m_RendererAttributes = m_VsyncRenderer->getRendererAttributes();

    // VRR is deliberately a third pacing mode. It is selected once, before
    // any legacy V-sync source or render thread can be created, and every
    // rejection continues through the original fixed path below.
    if (enableVrr) {
        VrrSessionConfig config;
        config.latencyMode = vrrLatencyMode >= 0 && vrrLatencyMode <= 2 ? vrrLatencyMode : 1;
        config.timingOptions = vrrTimingOptions.resolved(config.latencyMode);
        config.streamRateHz = maxVideoFps;
        config.displayRefreshHz = vrrDisplayRefreshHz;
        config.smoothFrameTiming = smoothVrrFrameTiming;
        // A VRR display: never Nonary's fixed-refresh slots or tearing
        // deadlines, which the fork leaves to the stock pacer
        config.fixedRefresh = false;
        config.allowTearing = true;
        config.presentAtSourceDeadline = false;
        // A saved startup reserve describes a settled VRR schedule. Gamescope
        // only keeps one while its VRR is actually on.
        config.cacheStartupReserve = WMUtils::allowsGamescopeStartupReserveCache();
        config = vrrProductionSessionConfig(config);
        VrrFallbackReason fallbackReason = VrrFallbackReason::NoFallback;
        if (!calibrationKey.isEmpty()) {
            const QString display = QString::fromUtf8(SDL_GetDisplayName(SDL_GetWindowDisplayIndex(window)));
            // The worker hashes this device context with its resolved policy and
            // presenter capabilities after the presenter has been selected.
            config.calibrationKey = (calibrationKey + QStringLiteral("|display=%1|stream=%2|refresh=%3")
                .arg(display).arg(maxVideoFps).arg(vrrDisplayRefreshHz)).toStdString();
            config.calibrationPath = Path::getCacheFileInfo("vrr13-calibration.json").absoluteFilePath().toStdString();
        }
        // The retired extra-queue flag remains only for historical replay;
        // the timing profile controls delay and stale-frame replacement.

        if (!enableVsync) {
            fallbackReason = VrrFallbackReason::IneffectiveVsync;
        }
        else if (config.displayRefreshHz <= 0) {
            fallbackReason = VrrFallbackReason::InvalidRefresh;
        }
        else if (!VrrRatePolicy::hasAdaptiveHeadroom(config.streamRateHz,
                                                     config.displayRefreshHz)) {
            fallbackReason = VrrFallbackReason::InsufficientHeadroom;
            IVrrFramePresenter* presenter =
                m_VsyncRenderer->getVrrFramePresenter();
            if (presenter != nullptr &&
                    presenter->checkSupport() == VrrFallbackReason::NoFallback &&
                    !presenter->restoreFixedPresentation(fallbackReason)) {
                SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                             "VRR pacing lacks adaptive-refresh headroom and the presenter cannot restore fixed presentation");
                return false;
            }
        }
        else {
            IVrrFramePresenter* presenter =
                m_VsyncRenderer->getVrrFramePresenter();
            if (presenter == nullptr) {
                fallbackReason = VrrFallbackReason::UnsupportedRenderer;
            }
            else {
                fallbackReason = presenter->checkSupport();
                if (fallbackReason == VrrFallbackReason::NoFallback &&
                        ultraLowLatencyVrr && !presenter->supportsUltraLowLatencyVrr()) {
                    SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                                "Ultra Low Latency VRR: playback presenter unavailable; retaining the negotiated stream rate");
#ifdef Q_OS_DARWIN
                    fallbackReason = VrrFallbackReason::AdaptivePresentationUnavailable;
                    if (!presenter->restoreFixedPresentation(fallbackReason)) {
                        return false;
                    }
#endif
                }
                if (fallbackReason == VrrFallbackReason::NoFallback) {
                    m_VrrWorker = std::make_unique<VrrPacingWorker>(
                        presenter, config, &m_Telemetry);
                    if (m_VrrWorker->start()) {
                        // As on the render thread path below. The worker has
                        // nothing to render until the decoder starts.
                        m_VsyncRenderer->prepareToRender();
                        Session::get()->getOverlayManager().setOverlayRenderer(m_VsyncRenderer);

                        m_DisplayFps = config.displayRefreshHz;
                        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                    "VRR pacing: target %d Hz with %d FPS stream (adaptive timestamp playout, frame timing %s, buffer %.2f frames, target %.2f%%, history %d s, tolerance %.2f ms)",
                                    m_DisplayFps, m_MaxVideoFps,
                                    config.smoothFrameTiming ? "smoothed" : "follows host timestamps",
                                    config.timingOptions.bufferPerMille / 1000.0,
                                    config.timingOptions.targetHundredths / 100.0,
                                    config.timingOptions.historySeconds,
                                    config.timingOptions.toleranceUs / 1000.0);
                        return true;
                    }

                    fallbackReason = VrrFallbackReason::InitializationFailed;
                    if (!presenter->restoreFixedPresentation(fallbackReason)) {
                        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                                     "VRR pacing worker failed to start and the presenter cannot restore fixed presentation");
                        m_VrrWorker.reset();
                        return false;
                    }

                    m_VrrWorker.reset();
                }
            }
        }

        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "VRR pacing unavailable: %s; falling back to fixed V-sync pacing",
                    vrrFallbackReasonName(fallbackReason));

        // VRR requires V-sync at the session boundary, so its rejection still
        // has a valid fixed-pacing fallback even if the user did not select
        // the older frame-pacing checkbox. Gamescope paces its own
        // presentation and has no V-sync source for us.
        enablePacing = enablePacing ||
                       (enableVsync && !GamescopeDisplayState::runningUnderGamescope());
    }

    // The VRR success path uses its strict session refresh snapshot and
    // returned above. Keep the legacy fallback query out of that path so it
    // cannot invent a 60 Hz value or produce an unrelated warning.
    m_DisplayFps = StreamUtils::getDisplayRefreshRate(window);

    // Timestamp pacing replaces fixed pacing's frame selection. With V-Sync it
    // still wants the V-sync source, for the V-blank times alone.
    const bool timestampMode = timestampPacing.enabled;
    if (timestampMode) {
        enablePacing = enableVsync;
    }

    if (enablePacing) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "Frame pacing: target %d Hz with %d FPS stream",
                    m_DisplayFps, m_MaxVideoFps);

        SDL_SysWMinfo info;
        SDL_VERSION(&info.version);
        if (!SDL_GetWindowWMInfo(window, &info)) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "SDL_GetWindowWMInfo() failed: %s",
                         SDL_GetError());
            return false;
        }

        switch (info.subsystem) {
    #ifdef Q_OS_WIN32
        case SDL_SYSWM_WINDOWS:
            m_VsyncSource = new DxVsyncSource(this);
            break;
    #endif

    #if defined(SDL_VIDEO_DRIVER_WAYLAND) && defined(HAS_WAYLAND)
        case SDL_SYSWM_WAYLAND:
            m_VsyncSource = new WaylandVsyncSource(this);
            break;
    #endif

        default:
            // Platforms without a VsyncSource will just render frames
            // immediately like they used to.
            break;
        }

        SDL_assert(m_VsyncSource != nullptr || !(m_RendererAttributes & RENDERER_ATTRIBUTE_FORCE_PACING));

        if (m_VsyncSource != nullptr && !m_VsyncSource->initialize(window, m_DisplayFps)) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "Vsync source failed to initialize. Frame pacing will not be available!");
            delete m_VsyncSource;
            m_VsyncSource = nullptr;
        }
    }
    else {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "Frame pacing disabled: target %d Hz with %d FPS stream",
                    m_DisplayFps, m_MaxVideoFps);
    }

    if (timestampMode) {
        TimestampPacer::Callbacks callbacks;
        callbacks.release = [this](AVFrame* frame) {
            m_FrameQueueLock.lock();
            enqueueFrameForRenderingAndUnlock(frame);
        };
        callbacks.drop = [this](AVFrame* frame, bool queueFull) {
            logPacerFrame(PacingLog::Event::Dropped, frame,
                          queueFull ? PacingLog::DropReason::TimestampQueueFull :
                                      PacingLog::DropReason::TimestampSuperseded,
                          LiGetMicroseconds(), 0, 0);
            m_Telemetry.recordTimestampSuperseded();
            av_frame_free(&frame);
        };
        // The V-blank grid comes from a V-sync source or, where there is
        // none (Gamescope), from the renderer's reports of displayed frames
        const bool displayEvents = enableVsync && m_VsyncSource == nullptr &&
                                   m_VsyncRenderer->supportsDisplayEvents();

        // Renderers that need forced pacing flip at once when they present
        // Gamescope composites before each refresh: on a Steam Deck capture
        // (2026-09-28, mailbox-test branch), frames handed over less than
        // about 6 ms before a refresh mostly missed it, and a learned lead
        // settled near 4.5 ms. Start there rather than learn it from misses.
        // A margin set through the test key is kept.
        if (GamescopeDisplayState::runningUnderGamescope() &&
                timestampPacing.vsyncMarginUs == TimestampPacingOptions().vsyncMarginUs) {
            timestampPacing.vsyncMarginUs = TimestampPacingOptions::GamescopeVsyncMarginUs;
        }
        m_TimestampPacer = std::make_unique<TimestampPacer>(timestampPacing, m_MaxVideoFps, m_DisplayFps,
                                                            m_VsyncSource != nullptr || displayEvents,
                                                            (m_RendererAttributes & RENDERER_ATTRIBUTE_FORCE_PACING) != 0,
                                                            &m_Telemetry, std::move(callbacks));
        if (displayEvents) {
            // Cleared in shutdown() once the render thread has stopped
            m_VsyncRenderer->setDisplayEventSink([this](uint64_t displayUs, uint64_t refreshPeriodUs) {
                m_TimestampPacer->onDisplayEvent(displayUs, refreshPeriodUs);
            });
        }
        // Where the V-sync source builds the grid, a renderer that can say
        // when each frame reached the screen (D3D11) still lets missed
        // V-blanks widen the submit margin
        else if (enableVsync && m_VsyncSource != nullptr && m_VsyncRenderer->supportsFrameDisplayedEvents()) {
            m_VsyncRenderer->setFrameDisplayedSink([this](uint64_t presentStartUs, uint64_t displayUs,
                                                          uint64_t refreshPeriodUs) {
                m_TimestampPacer->onFrameDisplayed(presentStartUs, displayUs, refreshPeriodUs);
            });
        }

        // Gamescope can switch between fixed refresh, VRR, a frame limit and
        // tearing from Steam's quick access menu mid-stream. Follow it:
        // fixed refresh and the frame limit's FIFO show frames at refreshes,
        // so they use the V-blank grid, whose period comes from Gamescope's
        // reported output refresh. The limit forces FIFO, which overrides
        // Allow Tearing.
        if (GamescopeDisplayState::runningUnderGamescope()) {
            // Shared, because the pacer copies the probe for each poll
            struct ProbeState {
                GamescopeDisplayState gamescope;
                bool opened = false;
                bool warnedLimitedVrr = false;
            };
            auto probeState = std::make_shared<ProbeState>();
            m_TimestampPacer->setDisplayModeProbe([probeState]() {
                GamescopeDisplayState* const gamescope = &probeState->gamescope;
                bool& warnedLimitedVrr = probeState->warnedLimitedVrr;
                if (!probeState->opened) {
                    probeState->opened = true;
                    gamescope->open();
                }
                TimestampPacer::CompositorState result;
                const GamescopeDisplayState::State state = gamescope->read();
                if (!state.valid) {
                    return result;
                }
                result.refreshHz = int(state.refreshHz);
                // With VRR the display follows the limited cadence, which
                // Gamescope doesn't report, so there is no grid to use
                const bool limitedVrr = state.vrrInUse && state.frameLimited;
                if (limitedVrr && !warnedLimitedVrr) {
                    SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                                "Timestamp pacing: Steam's frame limit is on with VRR, so Gamescope presents in FIFO. A limit below the stream's frame rate makes frames queue; turn it off or set it at or above the stream's frame rate.");
                }
                warnedLimitedVrr = limitedVrr;
                if (state.vrrInUse) {
                    result.mode = TimestampPacer::DisplayMode::Adaptive;
                }
                else if (state.frameLimited) {
                    result.mode = TimestampPacer::DisplayMode::FrameLimited;
                }
                else if (state.tearingAllowed) {
                    result.mode = TimestampPacer::DisplayMode::Tearing;
                }
                else {
                    result.mode = TimestampPacer::DisplayMode::FixedRefresh;
                }
                return result;
            });
        }
#ifdef Q_OS_WIN32
        // Windows has no reliable query for whether VRR is engaged on this
        // window, but the V-sync source waits on hardware V-blanks (V-blank
        // virtualization is disabled at startup), and those come every
        // refresh only on a fixed-rate display. Measure it from them. Not for
        // renderers whose present flips at once (exclusive fullscreen): there
        // a wrong verdict would tear instead of only losing the grid.
        else if (enableVsync && m_VsyncSource != nullptr &&
                 !(m_RendererAttributes & RENDERER_ATTRIBUTE_FORCE_PACING)) {
            m_TimestampPacer->measureRefreshMode();
        }
#endif

        if (!m_TimestampPacer->start()) {
            m_VsyncRenderer->setDisplayEventSink(nullptr);
            m_VsyncRenderer->setFrameDisplayedSink(nullptr);
            m_TimestampPacer.reset();
            return false;
        }
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "Timestamp pacing: %d FPS stream on %d Hz display, V-Sync %s (%s)",
                    m_MaxVideoFps, m_DisplayFps, enableVsync ? "on" : "off",
                    qPrintable(m_TimestampPacer->describe()));
    }

    if (m_VsyncSource != nullptr) {
        m_VsyncThread = SDL_CreateThread(Pacer::vsyncThread, "PacerVsync", this);
    }

    // Allow the renderer to perform final preparations for rendering
    m_VsyncRenderer->prepareToRender();

    // Tell overlay manager to use this frontend renderer
    Session::get()->getOverlayManager().setOverlayRenderer(m_VsyncRenderer);

    if (m_VsyncRenderer->isRenderThreadSupported()) {
        m_RenderThread = SDL_CreateThread(Pacer::renderThread, "PacerRender", this);
    }

    return true;
}

void Pacer::signalVsync()
{
    QMutexLocker locker(&m_FrameQueueLock);
    m_VsyncPending = true;
    m_VsyncSignalled.wakeOne();
}

void Pacer::notifyWindowChanged(PWINDOW_STATE_CHANGE_INFO info)
{
    if (m_VrrWorker != nullptr) {
        m_VrrWorker->notifyWindowChanged(info);
        return;
    }

    if (info && (info->stateChangeFlags & (WINDOW_STATE_CHANGE_DISPLAY |
            WINDOW_STATE_CHANGE_SIZE | WINDOW_STATE_CHANGE_SUSPENDED |
            WINDOW_STATE_CHANGE_RESTORED))) {
        QMutexLocker lock(&m_FrameQueueLock);
        m_LegacyCaptureStarts.clear();
        m_Telemetry.resetCaptureLatency();
    }

    // Legacy pacing has no additional window-state work. The VRR worker
    // overrides this path to discard stale work on suspension/minimize.
}

void Pacer::renderFrame(AVFrame* frame)
{
    const uint64_t decoderOutputUs =
        static_cast<uint64_t>(frame->pkt_dts);
    // The decoder stores the host's 90 kHz RTP timestamp here, or leaves it
    // unset when it couldn't match the frame to its decode unit
    const bool rtpTimestampValid = frame->pts >= 0 && frame->pts <= UINT32_MAX;
    const uint32_t rtpTimestamp = rtpTimestampValid ? static_cast<uint32_t>(frame->pts) : 0;
    // Capture latency follows the stock and VRR paths. Timestamp Pacing
    // keeps its plain render call.
    CapturePresentObserver observer;
    if (m_TimestampPacer == nullptr && LiIsCaptureTimingEnabled()) {
        QMutexLocker lock(&m_FrameQueueLock);
        const auto captureStartHostUs = m_LegacyCaptureStarts.take(frame);
        auto history = m_Telemetry.captureHistory();
        const auto epoch = history.lock()->epoch();
        observer = [history, epoch, captureStartHostUs](const VrrPresentFeedback& feedback) {
            if (auto active = history.lock()) {
                Overlay::TimingGraphInput event;
                event.backend = feedback.nativeBackendValid ? uint32_t(feedback.nativeBackend) : 0;
                event.submitted = feedback.presented && !feedback.cancelled &&
                    feedback.submissionTimeValid;
                event.idValid = feedback.submissionIdValid;
                event.submissionId = feedback.submissionId;
                event.submissionUs = feedback.submissionTimeUs;
                event.displayValid = feedback.latchSampleValid && !feedback.captureDisplayIsNested &&
                    (feedback.latchTimeKind == Vrr13::PresentationTimeKind::DisplayEstimate ||
                     (feedback.latchTimeKind == Vrr13::PresentationTimeKind::DisplayEvent &&
                      feedback.latchTimeUs <= LiGetMicroseconds()));
                event.displayId = feedback.latchSubmissionId;
                event.displayUs = feedback.latchTimeUs;
                active->record(event, captureStartHostUs, feedback.presentationUncertaintyUs,
                               feedback.latchTimeKind, epoch, feedback.captureTimingDiscontinuity);
            }
        };
    }
    const uint64_t beforeRender = LiGetMicroseconds();
    // Render it
    m_VsyncRenderer->acquireRenderLock();
    if (observer) m_VsyncRenderer->renderFrameWithCaptureTiming(frame, observer);
    else m_VsyncRenderer->renderFrame(frame);
    m_VsyncRenderer->releaseRenderLock();
    const uint64_t afterRender = LiGetMicroseconds();

    m_Telemetry.recordLegacyFrame(
        afterRender >= decoderOutputUs ?
            afterRender - decoderOutputUs : 0,
        afterRender >= beforeRender ? afterRender - beforeRender : 0,
        afterRender, rtpTimestampValid, rtpTimestamp);
    if (m_TimestampPacer != nullptr) {
        m_TimestampPacer->notePresented(beforeRender, afterRender, decoderOutputUs,
                                        m_VsyncRenderer->lastDecodeWaitUs(), rtpTimestampValid, rtpTimestamp);
    }

    // Wait until after next frame to free this one to ensure the GPU
    // doesn't stall or read garbage if the backing buffer gets returned
    // to the pool and the decoder tries to write a new frame into it
    std::swap(frame, m_DeferredFreeFrame);
    av_frame_free(&frame);

    // Drop frames if we have too many queued up for a while
    QMutexLocker frameQueueLocker(&m_FrameQueueLock);
    logPacerFrame(PacingLog::Event::Presented, m_DeferredFreeFrame, PacingLog::DropReason::NotDropped,
                  afterRender, beforeRender,
                  (uint32_t)(m_PacingQueue.count() + m_RenderQueue.count()));

    int frameDropTarget;

    if (m_RendererAttributes & RENDERER_ATTRIBUTE_NO_BUFFERING) {
        // Renderers that don't buffer any frames but don't support waitToRender() need us to buffer
        // an extra frame to ensure they don't starve while waiting to present.
        frameDropTarget = 1;
    }
    else {
        frameDropTarget = 0;
        for (int queueHistoryEntry : std::as_const(m_RenderQueueHistory)) {
            if (queueHistoryEntry == 0) {
                // Be lenient as long as the queue length
                // resolves before the end of frame history
                frameDropTarget = 2;
                break;
            }
        }

        // Keep a rolling 500 ms window of render queue history
        if (m_RenderQueueHistory.count() == m_MaxVideoFps / 2) {
            m_RenderQueueHistory.dequeue();
        }

        m_RenderQueueHistory.enqueue(m_RenderQueue.count());
    }

    // Catch up if we're several frames ahead
    while (m_RenderQueue.count() > frameDropTarget) {
        AVFrame* frame = m_RenderQueue.dequeue();
        const uint32_t depth = (uint32_t)(m_PacingQueue.count() + m_RenderQueue.count());
        m_LegacyCaptureStarts.remove(frame);

        // Drop the lock while we call av_frame_free()
        frameQueueLocker.unlock();
        logPacerFrame(PacingLog::Event::Dropped, frame, PacingLog::DropReason::RenderCatchUp,
                      LiGetMicroseconds(), 0, depth);
        m_Telemetry.recordLegacyDrop();
        av_frame_free(&frame);
        frameQueueLocker.relock();
    }
}

void Pacer::dropFrameForEnqueue(QQueue<AVFrame*>& queue)
{
    SDL_assert(queue.size() <= MAX_QUEUED_FRAMES);
    if (queue.size() == MAX_QUEUED_FRAMES) {
        AVFrame* frame = queue.dequeue();
        m_LegacyCaptureStarts.remove(frame);
        const uint32_t depth = (uint32_t)(m_PacingQueue.count() + m_RenderQueue.count());

        // Drop the lock while we call av_frame_free()
        m_FrameQueueLock.unlock();
        logPacerFrame(PacingLog::Event::Dropped, frame,
                      &queue == &m_PacingQueue ? PacingLog::DropReason::PacingQueueFull :
                                                 PacingLog::DropReason::RenderQueueFull,
                      LiGetMicroseconds(), 0, depth);
        m_Telemetry.recordLegacyDrop();
        av_frame_free(&frame);
        m_FrameQueueLock.lock();
    }
}

void Pacer::submitFrame(AVFrame* frame, uint64_t captureStartHostUs)
{
    // Make sure initialize() has been called
    SDL_assert(m_MaxVideoFps != 0);

    // Frames without pacing metadata are shown as soon as frames ahead of
    // them have been
    if (m_TimestampPacer != nullptr) {
        m_TimestampPacer->submit(PacedFrame(frame, -1, 0, false, LiGetMicroseconds()));
        return;
    }

    // Queue the frame and possibly wake up the render thread
    m_FrameQueueLock.lock();
    if (captureStartHostUs) {
        m_LegacyCaptureStarts.insert(frame, captureStartHostUs);
    }
    if (m_VsyncSource != nullptr) {
        dropFrameForEnqueue(m_PacingQueue);
        m_PacingQueue.enqueue(frame);
        m_FrameQueueLock.unlock();
        m_PacingQueueNotEmpty.wakeOne();
    }
    else {
        enqueueFrameForRenderingAndUnlock(frame);
    }
}

void Pacer::submitFrame(PacedFrame&& frame)
{
    if (m_VrrWorker != nullptr) {
        m_VrrWorker->submit(std::move(frame));
        return;
    }
    if (m_TimestampPacer != nullptr) {
        m_TimestampPacer->submit(std::move(frame));
        return;
    }

    const auto captureStartHostUs = frame.captureStartHostUs();
    submitFrame(frame.release(), captureStartHostUs);
}

bool Pacer::isVrrActive() const
{
    return m_VrrWorker != nullptr;
}

bool Pacer::isTimestampPacingActive() const
{
    return m_TimestampPacer != nullptr;
}

bool Pacer::isTimestampVblankGridAvailable() const
{
    return m_TimestampPacer != nullptr && m_TimestampPacer->usesVblankGrid();
}

QString Pacer::describeForPacingLog() const
{
    return QStringLiteral("pacing=%1 display_hz=%2 vsync_source=%3 render_thread=%4")
        .arg(m_VrrWorker != nullptr ? "vrr" : m_TimestampPacer != nullptr ? "timestamp" :
             m_VsyncSource != nullptr ? "vsync_source" : "unpaced")
        .arg(m_DisplayFps)
        .arg(m_VsyncSource == nullptr ? "none" : m_VsyncSource->isAsync() ? "async" : "sync")
        .arg(m_RenderThread != nullptr ? "yes" : "no");
}
