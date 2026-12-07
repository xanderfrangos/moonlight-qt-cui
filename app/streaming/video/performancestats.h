#pragma once

#include "ffmpeg-renderers/pacer/vrr/inputbuffer.h"
#include "ffmpeg-renderers/pacer/vrr/presenttiming.h"
#include "ffmpeg-renderers/pacer/capturelatency.h"
#include <algorithm>
#include <cstdio>
#include <optional>
#include <string>

// Presentation only: these values never become controller feedback.
// The normal overlay keeps Moonlight's original stats and appends this short
// VRR summary; the full breakdown remains in the session log.
namespace PerformanceStats {
struct Snapshot {
    bool vrr = false, adaptive = false, atLimit = false;
    uint64_t bufferUs = 0;
    // Scheduled beyond the input buffer by cadence smoothing and late-frame
    // recovery. Show it and the total separately from the input buffer so the
    // value labeled "VRR buffer" matches the timing graph's Buffer line.
    // Label the combined positive correction "extra delay": display-spacing
    // and recovery holds can exceed the cadence smoother's tolerance budget.
    uint64_t smoothingUs = 0;
    uint64_t targetPpm = 0, toleranceUs = 0;
    uint64_t nowUs = 0;
    Vrr13::InputGoalBuffer::Stats input;
    // Timely-input intervals can be attributed past the reassembly boundary.
    bool clientTimingValid = false;
    double clientTimingPercent = 0;
    bool pacingTimingValid = false;
    double pacingTimingPercent = 0;
    // Display error added after submission, judged against the plan. Source
    // timestamp jitter is the host's cadence, not a display error.
    Vrr13::PresentTiming::Stats present;
};

inline bool fresh(uint64_t atUs, uint64_t nowUs)
{
    return atUs && nowUs >= atUs && nowUs - atUs <= 1000000;
}

// Counters share the rendered-frame population and window. The residual is
// the bounded GPU decode synchronization removed from queue/render accounting;
// it is not inferred from the latest buffer budget or from dropped frames.
inline std::string formatClientTiming(uint64_t totalUs, uint64_t queueUs,
                                      uint64_t renderUs, uint64_t frames)
{
    if (!frames) return "";
    // Never turn inconsistent/reset counters into an unsigned latency spike.
    if (queueUs > totalUs || renderUs > totalUs - queueUs)
        return "Average post-output client time: N/A (timing counters unavailable)\n";
    const uint64_t decodeWaitUs = totalUs - queueUs - renderUs;
    const double divisor = frames * 1000.0;
    char text[320];
    std::snprintf(text, sizeof(text),
        "Average post-output client time: %.2f ms (to Present return)\n"
        "  Includes queue/pacing %.2f ms | GPU decode wait %.2f ms | CPU render/submit %.2f ms\n",
        totalUs / divisor, queueUs / divisor, decodeWaitUs / divisor, renderUs / divisor);
    return text;
}

inline std::string formatVrr(const Snapshot& s)
{
    if (!s.vrr) return "VRR pacing: inactive\n";

    char buffer[96], coverage[192] = {}, timing[32], pacing[32], present[128], text[768];
    const double totalMs = (s.bufferUs + s.smoothingUs) / 1000.0;
    if (s.adaptive && s.input.samples)
        std::snprintf(buffer, sizeof(buffer), "%.2f ms%s (target %.2f%s)",
            s.bufferUs / 1000.0, s.atLimit ? " at limit" : "",
            s.input.targetUs / 1000.0, s.input.tailUncertain ? " learning" : "");
    else
        std::snprintf(buffer, sizeof(buffer), "%.2f ms%s",
            s.bufferUs / 1000.0, s.atLimit ? " at limit" : "");

    // The goal belongs to the severity-weighted interval score. Binary input
    // coverage is independent: recovery may still present an uncovered input smoothly.
    const double target = s.targetPpm / 10000.0;
    if (s.adaptive) {
        if (s.input.recentEligible) {
            const auto covered = s.input.recentEligible - std::min(s.input.recentMissed, s.input.recentEligible);
            std::snprintf(coverage, sizeof(coverage), "Input coverage: %.2f%%\n",
                100.0 * double(covered) / double(s.input.recentEligible));
        }
        else std::snprintf(coverage, sizeof(coverage), "Input coverage: N/A\n");
        if (s.input.reportingWindowUs) {
            char recent[32], history[32];
            const auto percent=[](char* out, uint64_t count, uint64_t misses) {
                if (count) std::snprintf(out, 32, "%.2f%%", 100.0 * double(count-std::min(count,misses))/double(count));
                else std::snprintf(out, 32, "N/A");
            };
            percent(recent, s.input.reportingEligible, s.input.reportingMissed);
            percent(history, s.input.recentEligible, s.input.recentMissed);
            std::snprintf(coverage, sizeof(coverage), "Input coverage (%llus): %s | %llus %s\n",
                static_cast<unsigned long long>(s.input.reportingWindowUs/1000000), recent,
                static_cast<unsigned long long>(s.input.windowUs/1000000), history);
        }
    }
    if (s.clientTimingValid)
        std::snprintf(timing, sizeof(timing), "%.2f%%", s.clientTimingPercent);
    else std::snprintf(timing, sizeof(timing), "collecting");
    if (s.pacingTimingValid)
        std::snprintf(pacing, sizeof(pacing), "%.2f%%", s.pacingTimingPercent);
    else std::snprintf(pacing, sizeof(pacing), "collecting");

    if (s.present.intervals && fresh(s.present.lastObservedUs, s.nowUs))
        std::snprintf(present, sizeof(present), "%.2f%% >%.2f ms | hitches %llu | worst +%.1f ms",
            s.present.issuePercent(), s.toleranceUs / 1000.0,
            static_cast<unsigned long long>(s.present.hitches), s.present.worstAddedUs / 1000.0);
    else if (fresh(s.present.lastPausedUs, s.nowUs))
        std::snprintf(present, sizeof(present), "paused below VRR range");
    else std::snprintf(present, sizeof(present), "N/A (no recent display feedback)");

    std::snprintf(text, sizeof(text),
        "VRR buffer: %s | Pacing score: %s / %.2f%% target\n"
        "Client timing (CPU): %s\n"
        "%s"
        "Extra delay: %.2f ms (smoothing/recovery) | Planned total: %.2f ms\n"
        "Present timing issues (30s): %s\n",
        buffer, pacing, target, timing, coverage, s.smoothingUs / 1000.0, totalMs, present);
    return text;
}
// Host processing, half the control RTT, frame receive, decode and the
// measured client time to Present return. The decode and Present spans
// already include actual waits. Half of control RTT approximates transit to
// the first video packet.
inline std::optional<double> estimateLatencyToPresent(double hostMs, uint32_t rttMs, double receiveMs,
                                                       double decodeMs, double presentMs)
{
    if (hostMs <= 0 || rttMs == 0) {
        return std::nullopt;
    }
    return hostMs + rttMs / 2.0 + receiveMs + decodeMs + presentMs;
}

// The HUD's last row. It starts when the host begins capturing the frame and
// ends at the display time the OS or compositor reports, so it leaves out the
// game's rendering before capture and the panel's response. Without a measured
// value it falls back to the estimate above, under a different label.
inline std::string formatCaptureToDisplay(const CaptureLatencyStats& capture,
                                          std::optional<double> latencyToPresentMs)
{
    using Vrr13::PresentationTimeKind;
    char text[160];
    if (capture.valid && capture.displayKind != PresentationTimeKind::Unavailable) {
        // Round the timing uncertainty upward to the displayed precision
        const double boundMs =
            (capture.uncertaintyUs / 100 + (capture.uncertaintyUs % 100 != 0)) / 10.0;
        std::snprintf(text, sizeof(text),
                      "Capture to display latency: %.1f / %.1f ms (median / p95, \xC2\xB1%.1f ms%s)\n",
                      capture.medianUs / 1000.0, capture.p95Us / 1000.0, boundMs,
                      capture.displayKind == PresentationTimeKind::DisplayEstimate ?
                          ", predicted scanout" : "");
    }
    else if (latencyToPresentMs) {
        std::snprintf(text, sizeof(text), "Estimated latency to present: %.1f ms\n",
                      *latencyToPresentMs);
    }
    else {
        std::snprintf(text, sizeof(text), "Estimated latency to present: N/A\n");
    }
    return text;
}
}
