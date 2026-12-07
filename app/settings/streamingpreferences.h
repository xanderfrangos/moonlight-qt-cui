#pragma once

#include <QObject>
#include <QRect>
#include <QQmlEngine>
#include <QStringList>
#include <QVariantList>
#include <QVector>
#include "vrrtimingoptions.h"
#include "timestamppacingoptions.h"

class StreamingPreferences : public QObject
{
    Q_OBJECT

public:
    static StreamingPreferences* get(QQmlEngine *qmlEngine = nullptr);

    Q_INVOKABLE static int
    getDefaultBitrate(int width, int height, int fps, bool yuv444);

    // PyroWave needs roughly an order of magnitude more bandwidth than the
    // other codecs; see docs/pyrowave-protocol.md.
    Q_INVOKABLE static int
    getDefaultPyroWaveBitrate(int width, int height, int fps, bool yuv444, bool hdr);

    Q_INVOKABLE void save();

    void reload();
    Q_INVOKABLE void applyVrrPreset(int mode);
    int vrrBufferPerMille() const { return m_VrrTimingOptions.bufferPerMille; }
    int vrrTargetHundredths() const { return m_VrrTimingOptions.targetHundredths; }
    int vrrHistorySeconds() const { return m_VrrTimingOptions.historySeconds; }
    void setVrrBufferPerMille(int value);
    void setVrrTargetHundredths(int value);
    void setVrrHistorySeconds(int value);
    int vrrToleranceUs() const { return m_VrrTimingOptions.toleranceUs; }
    void setVrrToleranceUs(int value);
    VrrTimingOptions vrrTimingOptions() const { return m_VrrTimingOptions; }

    // Timestamp pacing and VRR are mutually exclusive. Turning timestamp
    // pacing on turns VRR off; the settings page keeps VRR unavailable while
    // it is on.
    bool timestampPacing() const { return m_TimestampPacing.enabled; }
    // V-Sync as a session applies it. Gamescope owns V-Sync (its Allow
    // Tearing setting decides), so it is always on there, whatever was saved.
    bool effectiveVsync() const;
    void setTimestampPacing(bool enabled);
    int timestampSmoothing() const { return m_TimestampPacing.smoothing; }
    void setTimestampSmoothing(int value);
    // The buffer target, its limits and the V-blank margin have no settings
    // page controls; they are still read from and written back to the
    // settings file, so they can be changed there for testing
    TimestampPacingOptions timestampPacingOptions() const { return m_TimestampPacing; }

    // Settings a PC can use in place of the global ones. The map has an entry
    // for each group of settings the PC overrides (resolution, fps, bitrate,
    // hdr, vsync, codec, yuv444), holding that group's values; a group that
    // is missing uses the global settings.
    Q_INVOKABLE static QVariantMap getHostOverrides(const QString& uuid);
    Q_INVOKABLE static void setHostOverrides(const QString& uuid, const QVariantMap& overrides);
    // Removes the PC's overrides and those of all its apps
    static void removeHostOverrides(const QString& uuid);

    // Settings an app on a PC can use in place of the PC's, in the same form.
    // A group the app overrides replaces the PC's whole group; a group it
    // doesn't uses the PC's, or else the global settings.
    Q_INVOKABLE static QVariantMap getAppOverrides(const QString& uuid, int appId);
    Q_INVOKABLE static void setAppOverrides(const QString& uuid, int appId, const QVariantMap& overrides);

    // Whether one of the PC's apps overrides anything, or if appId is 0,
    // whether the PC or any of its apps does
    Q_INVOKABLE static bool hasOverrides(const QString& uuid, int appId = 0);

    // Changes each time any PC's or app's overrides are saved, so QML can
    // check hasOverrides() again
    Q_PROPERTY(int overridesRevision READ overridesRevision NOTIFY overridesChanged)
    int overridesRevision() const;

    // The saved preferences with a PC's overrides applied, and then the
    // app's if appId isn't 0, for a stream from it, or nullptr if neither
    // overrides anything. The caller owns the result; in QML it is garbage
    // collected.
    Q_INVOKABLE static StreamingPreferences* createForHost(const QString& uuid, int appId = 0);

    // Settings the in-stream menu can change, for saveStreamSetting()
    enum StreamSetting
    {
        // The bitrate and whether it follows the stream mode
        SS_BITRATE,
        // V-Sync, VRR Pacing Mode and timestamp pacing, which depend on each other
        SS_PACING,
        SS_DOWNSCALING_FILTER,
        // FSR1, LS1 and MAKO Scaler, which exclude each other
        SS_UPSCALER,
        SS_FSR1_SHARPNESS,
        SS_LS1_SHARPNESS,
        SS_MAKO_SHARPNESS,
        SS_DITHERING,
        SS_DITHER_GRAIN,
        SS_DEBAND,
    };

    // Saves a setting that a stream using these preferences changed, to where
    // the stream got it: the PC's own settings if it overrides that setting's
    // group, or else the global settings, which are also updated in memory so
    // the settings page shows the change. Only that setting is written, so
    // options the command line applied to this stream alone aren't saved with
    // it. An app's own settings come before its PC's. An empty uuid always
    // saves to the global settings.
    void saveStreamSetting(const QString& hostUuid, int appId, StreamSetting setting) const;

    // The four VRR timing values a VrrLatencyMode preset fills in
    Q_INVOKABLE static QVariantMap getVrrPreset(int mode);

    // These preferences must be applied before the QGuiApplication is created,
    // so they can be read directly from storage without a preferences instance.
    static bool isValidUiScale(int scale);
    static int loadUiScale();
    static bool loadTvMode();

    enum AudioConfig
    {
        AC_STEREO,
        AC_51_SURROUND,
        AC_71_SURROUND
    };
    Q_ENUM(AudioConfig)

    enum VideoCodecConfig
    {
        VCC_AUTO,
        VCC_FORCE_H264,
        VCC_FORCE_HEVC,
        VCC_FORCE_HEVC_HDR_DEPRECATED, // Kept for backwards compatibility
        VCC_FORCE_AV1,
        VCC_FORCE_PYROWAVE
    };
    Q_ENUM(VideoCodecConfig)

    enum VideoDecoderSelection
    {
        VDS_AUTO,
        VDS_FORCE_HARDWARE,
        VDS_FORCE_SOFTWARE
    };
    Q_ENUM(VideoDecoderSelection)

    // Persisted IDs also identify the VRR controller's timing profile. Keep
    // the numeric values stable when changing the user-facing names.
    enum VrrLatencyMode
    {
        VLM_SMOOTH = 0,
        VLM_BALANCED_TARGET = 1,
        VLM_LOW_LATENCY = 2,

        // Source compatibility for code using the former profile names.
        VLM_SMOOTHEST = VLM_SMOOTH,
        VLM_BALANCED = VLM_BALANCED_TARGET,
        VLM_LOWEST_LATENCY = VLM_LOW_LATENCY
    };
    Q_ENUM(VrrLatencyMode)

    // Full selection is Mac only. Other platforms only toggle between RS_AUTO and RS_VULKAN.
    enum RendererSelection
    {
        RS_PROBE_ONLY = -1, // Only valid for probing decoder properties
        RS_AUTO,
        RS_VULKAN,
        RS_METAL,
        RS_AVSBDL
    };
    Q_ENUM(RendererSelection)

    // Persisted IDs must remain stable. Bicubic is the smooth B-spline variant.
    enum DownscalingFilter
    {
        DF_BILINEAR = 0,
        DF_BICUBIC = 1,
        DF_MITCHELL = 2,
        DF_LANCZOS = 3
    };
    Q_ENUM(DownscalingFilter)

    enum WindowMode
    {
        WM_FULLSCREEN,
        WM_FULLSCREEN_DESKTOP,
        WM_WINDOWED
    };
    Q_ENUM(WindowMode)

    enum UIDisplayMode
    {
        UI_WINDOWED,
        UI_MAXIMIZED,
        UI_FULLSCREEN
    };
    Q_ENUM(UIDisplayMode)

    // New entries must go at the end of the enum
    // to avoid renumbering existing entries (which
    // would affect existing user preferences).
    enum Language
    {
        LANG_AUTO,
        LANG_EN,
        LANG_FR,
        LANG_ZH_CN,
        LANG_DE,
        LANG_NB_NO,
        LANG_RU,
        LANG_ES,
        LANG_JA,
        LANG_VI,
        LANG_TH,
        LANG_KO,
        LANG_HU,
        LANG_NL,
        LANG_SV,
        LANG_TR,
        LANG_UK,
        LANG_ZH_TW,
        LANG_PT,
        LANG_PT_BR,
        LANG_EL,
        LANG_IT,
        LANG_HI,
        LANG_PL,
        LANG_CS,
        LANG_HE,
        LANG_CKB,
        LANG_LT,
        LANG_ET,
        LANG_BG,
        LANG_EO,
        LANG_TA,
    };
    Q_ENUM(Language);

    // Dithering kernel, ordered from cheapest to highest quality. Persisted
    // IDs must stay stable when changing the user-facing names.
    enum DitheringMode
    {
        DM_OFF = 0,
        DM_ORDERED = 1,
        DM_BLUE_NOISE = 2,
        DM_ERROR_DIFFUSION = 3,
        DM_ERROR_DIFFUSION_HQ = 4,
    };
    Q_ENUM(DitheringMode)

    // Blue noise grain added ahead of the dithering quantizer, after Lilium's
    // ReShade blue noise dithering. Persisted IDs must stay stable when
    // changing the user-facing names.
    enum DitherGrainMode
    {
        DG_OFF = 0,
        DG_LIGHT = 1,
        DG_MEDIUM = 2,
        DG_STRONG = 3,
    };
    Q_ENUM(DitherGrainMode)

    // Debanding strength. Persisted IDs must stay stable when changing the
    // user-facing names.
    enum DebandMode
    {
        DB_OFF = 0,
        DB_GRAIN_ONLY = 1,
        DB_LIGHT = 2,
        DB_MEDIUM = 3,
        DB_STRONG = 4,
    };
    Q_ENUM(DebandMode)

    enum CaptureSysKeysMode
    {
        CSK_OFF,
        CSK_FULLSCREEN,
        CSK_ALWAYS,
    };
    Q_ENUM(CaptureSysKeysMode);

    // What opens the in-stream gamepad menu. Start+Select+L1+R1 always works
    // as well. Persisted IDs must stay stable.
    enum GamepadMenuTrigger
    {
        GMT_COMBO = 0,
        GMT_START_SELECT = 1,
        GMT_HOLD_SELECT = 2,
        GMT_HOLD_START = 3,
    };
    Q_ENUM(GamepadMenuTrigger);

    // Persisted IDs must stay stable when changing the user-facing names.
    enum PerformanceOverlayMode
    {
        POM_TEXT_ONLY = 0,
        POM_TEXT_AND_GRAPHS = 1,
        POM_GRAPHS_ONLY = 2,
    };
    Q_ENUM(PerformanceOverlayMode)

    // Bit positions in performanceGraphsToggled. These are persisted, so they
    // must stay stable when graphs are renamed or reordered on screen.
    enum PerformanceGraph
    {
        PG_INCOMING_FRAMETIME = 0,
        PG_BANDWIDTH = 1,
        PG_NETWORK_LATENCY = 2,
        PG_NETWORK_JITTER = 3,
        PG_NETWORK_DROPS = 4,
        PG_RENDERING_FRAMETIME = 5,
        PG_HOST_PROCESSING_LATENCY = 6,
        PG_REASSEMBLY = 7,
        PG_QUEUE_DEPTH = 8,
        PG_JITTER_DROPS = 9,
        PG_DECODING_FRAMETIME = 10,
        PG_DECODING_TIME = 11,
        PG_RENDERING_TIME = 12,
        PG_INCOMING_SMOOTHNESS = 13,
        PG_VRR_SMOOTHNESS = 14,
        PG_AUDIO_BUFFER = 15,
        PG_AUDIO_TROUBLE = 16,
        PG_AUDIO_DEVICE_INTERVAL = 17,
        PG_PRESENTATION_LATENESS = 18,
        // Timestamp pacing only
        PG_TS_BUFFER = 19,
        PG_TS_SMOOTHNESS = 20,
        PG_TS_SCHEDULE_ERROR = 21,
        PG_TS_CORRECTION = 22,
        PG_TS_VBLANK = 23,
        PG_TS_RELEASE = 24,
        // Needs capture timing from the host
        PG_CAPTURE_TO_DISPLAY_LATENCY = 25,
    };
    Q_ENUM(PerformanceGraph)

    enum PerformanceGraphType
    {
        PGT_NETWORK,
        PGT_CLIENT,
        PGT_AUDIO
    };
    Q_ENUM(PerformanceGraphType)

    // Any other value of performanceGraphSize is a fixed scale in percent.
    enum PerformanceGraphSize
    {
        PGS_AUTO = 0,
    };
    Q_ENUM(PerformanceGraphSize)

    // Persisted IDs must stay stable when changing the user-facing names.
    enum PerformanceGraphHeight
    {
        PGH_COMPACT = 0,
        PGH_NORMAL = 1,
        PGH_TALL = 2,
    };
    Q_ENUM(PerformanceGraphHeight)

    // Which side of the stream the graphs sit on. The text stats take the
    // other side. Persisted IDs must stay stable.
    enum PerformanceGraphPosition
    {
        PGP_RIGHT = 0,
        PGP_LEFT = 1,
    };
    Q_ENUM(PerformanceGraphPosition)

    // The one list of performance graphs, in the order the settings page
    // shows them. The stream lays them out in its own order, but takes their
    // names from here so the two can't drift apart.
    struct PerformanceGraphInfo {
        PerformanceGraph id;
        // Untranslated. Use performanceGraphName() for display.
        const char* name;
        PerformanceGraphType type;
        bool defaultVisible;
    };
    static const QVector<PerformanceGraphInfo>& performanceGraphs();
    static QString performanceGraphName(int id);

    // Each entry is a map with "bit" and "text" for QML
    Q_INVOKABLE static QVariantList getPerformanceGraphs(PerformanceGraphType type);
    // What the Steam Controller (2026)'s four grip buttons become on the host
    enum SteamControllerGrips
    {
        SCG_PADDLES,   // Xbox Elite paddles 1-4 (R4, L4, R5, L5)
        SCG_DS4,       // DualShock extras: L4 Share, R4 touchpad click, L5 L3, R5 R3
        SCG_OFF,
    };
    Q_ENUM(SteamControllerGrips);

    Q_PROPERTY(int width MEMBER width NOTIFY displayModeChanged)
    Q_PROPERTY(int height MEMBER height NOTIFY displayModeChanged)
    Q_PROPERTY(int fps MEMBER fps NOTIFY displayModeChanged)
    // Native options resolve width/height or fps from the stream's display
    // when it starts. The fields above keep the last placeholder values.
    Q_PROPERTY(bool nativeResolution MEMBER nativeResolution NOTIFY displayModeChanged)
    Q_PROPERTY(bool nativeFps MEMBER nativeFps NOTIFY displayModeChanged)
    // Like nativeFps, but a little below the refresh rate on a VRR display
    // (see getRecommendedFps()). Where VRR can't be detected, the menu
    // calls it "VRR" and it always uses the VRR rate.
    Q_PROPERTY(bool recommendedFps MEMBER recommendedFps NOTIFY displayModeChanged)
    Q_PROPERTY(int bitrateKbps MEMBER bitrateKbps NOTIFY bitrateChanged)
    // Calibrated PyroWave frame pace (0 = let the host choose); see PyroWaveLink::searchPace.
    Q_PROPERTY(int pyroWavePaceMbps MEMBER pyroWavePaceMbps NOTIFY bitrateChanged)
    Q_PROPERTY(bool unlockBitrate MEMBER unlockBitrate NOTIFY unlockBitrateChanged)
    Q_PROPERTY(bool autoAdjustBitrate MEMBER autoAdjustBitrate NOTIFY autoAdjustBitrateChanged)
    Q_PROPERTY(bool enableVsync MEMBER enableVsync NOTIFY enableVsyncChanged)
    Q_PROPERTY(bool effectiveVsync READ effectiveVsync NOTIFY enableVsyncChanged)
    Q_PROPERTY(bool enableVrr MEMBER enableVrr NOTIFY enableVrrChanged)
    Q_PROPERTY(bool ultraLowLatencyVrr MEMBER ultraLowLatencyVrr NOTIFY ultraLowLatencyVrrChanged)
    Q_PROPERTY(int vrrLatencyMode MEMBER vrrLatencyMode NOTIFY vrrLatencyModeChanged)
    Q_PROPERTY(int vrrBufferPerMille READ vrrBufferPerMille WRITE setVrrBufferPerMille NOTIFY vrrTimingChanged)
    Q_PROPERTY(int vrrTargetHundredths READ vrrTargetHundredths WRITE setVrrTargetHundredths NOTIFY vrrTimingChanged)
    Q_PROPERTY(int vrrHistorySeconds READ vrrHistorySeconds WRITE setVrrHistorySeconds NOTIFY vrrTimingChanged)
    Q_PROPERTY(int vrrToleranceUs READ vrrToleranceUs WRITE setVrrToleranceUs NOTIFY vrrTimingChanged)
    Q_PROPERTY(bool smoothVrrFrameTiming MEMBER smoothVrrFrameTiming NOTIFY smoothVrrFrameTimingChanged)
    Q_PROPERTY(bool timestampPacing READ timestampPacing WRITE setTimestampPacing NOTIFY timestampPacingChanged)
    Q_PROPERTY(int timestampSmoothing READ timestampSmoothing WRITE setTimestampSmoothing NOTIFY timestampPacingChanged)
    Q_PROPERTY(bool highPerformanceGpuPower MEMBER highPerformanceGpuPower NOTIFY highPerformanceGpuPowerChanged)
    Q_PROPERTY(bool traceVrrFrames MEMBER traceVrrFrames NOTIFY traceVrrFramesChanged)
    Q_PROPERTY(bool exportingDiagnostics MEMBER m_ExportingDiagnostics NOTIFY diagnosticsChanged)
    Q_PROPERTY(QString diagnosticsStatus MEMBER m_DiagnosticsStatus NOTIFY diagnosticsChanged)
    Q_PROPERTY(bool gameOptimizations MEMBER gameOptimizations NOTIFY gameOptimizationsChanged)
    Q_PROPERTY(bool playAudioOnHost MEMBER playAudioOnHost NOTIFY playAudioOnHostChanged)
    Q_PROPERTY(bool multiController MEMBER multiController NOTIFY multiControllerChanged)
    Q_PROPERTY(bool enableMdns MEMBER enableMdns NOTIFY enableMdnsChanged)
    Q_PROPERTY(bool quitAppAfter MEMBER quitAppAfter NOTIFY quitAppAfterChanged)
    Q_PROPERTY(bool absoluteMouseMode MEMBER absoluteMouseMode NOTIFY absoluteMouseModeChanged)
    Q_PROPERTY(bool absoluteTouchMode MEMBER absoluteTouchMode NOTIFY absoluteTouchModeChanged)
    Q_PROPERTY(bool framePacing MEMBER framePacing NOTIFY framePacingChanged)
    Q_PROPERTY(bool connectionWarnings MEMBER connectionWarnings NOTIFY connectionWarningsChanged)
    Q_PROPERTY(bool hideVrrBufferWarnings MEMBER hideVrrBufferWarnings NOTIFY hideVrrBufferWarningsChanged)
    Q_PROPERTY(bool configurationWarnings MEMBER configurationWarnings NOTIFY configurationWarningsChanged)
    Q_PROPERTY(bool richPresence MEMBER richPresence NOTIFY richPresenceChanged)
    Q_PROPERTY(bool gamepadMouse MEMBER gamepadMouse NOTIFY gamepadMouseChanged)
    Q_PROPERTY(bool detectNetworkBlocking MEMBER detectNetworkBlocking NOTIFY detectNetworkBlockingChanged)
    Q_PROPERTY(bool showPerformanceOverlay MEMBER showPerformanceOverlay NOTIFY showPerformanceOverlayChanged)
    Q_PROPERTY(int performanceOverlayMode MEMBER performanceOverlayMode NOTIFY performanceOverlayModeChanged)
    Q_PROPERTY(int performanceGraphsToggled MEMBER performanceGraphsToggled NOTIFY performanceGraphsToggledChanged)
    Q_PROPERTY(int performanceGraphsDefault READ getPerformanceGraphsDefault CONSTANT)
    Q_PROPERTY(int performanceGraphSize MEMBER performanceGraphSize NOTIFY performanceGraphSizeChanged)
    Q_PROPERTY(int performanceGraphHeight MEMBER performanceGraphHeight NOTIFY performanceGraphHeightChanged)
    Q_PROPERTY(int performanceGraphOpacity MEMBER performanceGraphOpacity NOTIFY performanceGraphOpacityChanged)
    Q_PROPERTY(int performanceGraphHistory MEMBER performanceGraphHistory NOTIFY performanceGraphHistoryChanged)
    Q_PROPERTY(int performanceGraphPosition MEMBER performanceGraphPosition NOTIFY performanceGraphPositionChanged)
    Q_PROPERTY(bool showFrametimeGraph MEMBER showFrametimeGraph NOTIFY showFrametimeGraphChanged)
    Q_PROPERTY(AudioConfig audioConfig MEMBER audioConfig NOTIFY audioConfigChanged)
    Q_PROPERTY(int audioBufferMs MEMBER audioBufferMs NOTIFY audioBufferMsChanged)
    Q_PROPERTY(QString audioDriver MEMBER audioDriver NOTIFY audioDriverChanged)
    Q_PROPERTY(VideoCodecConfig videoCodecConfig MEMBER videoCodecConfig NOTIFY videoCodecConfigChanged)
    Q_PROPERTY(bool useIntraRefresh MEMBER useIntraRefresh NOTIFY useIntraRefreshChanged)
    Q_PROPERTY(bool enableHdr MEMBER enableHdr NOTIFY enableHdrChanged)
    Q_PROPERTY(bool enableYUV444 MEMBER enableYUV444 NOTIFY enableYUV444Changed)
    Q_PROPERTY(int ditheringMode MEMBER ditheringMode NOTIFY ditheringModeChanged)
    Q_PROPERTY(bool temporalDithering MEMBER temporalDithering NOTIFY temporalDitheringChanged)
    Q_PROPERTY(int ditherGrainMode MEMBER ditherGrainMode NOTIFY ditherGrainModeChanged)
    Q_PROPERTY(int debandMode MEMBER debandMode NOTIFY debandModeChanged)
    Q_PROPERTY(int downscalingFilter MEMBER downscalingFilter NOTIFY downscalingFilterChanged)
    Q_PROPERTY(bool fsr1Upscaling MEMBER fsr1Upscaling NOTIFY fsr1UpscalingChanged)
    Q_PROPERTY(double fsr1RcasSharpness MEMBER fsr1RcasSharpness NOTIFY fsr1RcasSharpnessChanged)
    Q_PROPERTY(bool ls1Upscaling MEMBER ls1Upscaling NOTIFY ls1UpscalingChanged)
    Q_PROPERTY(int ls1Sharpness MEMBER ls1Sharpness NOTIFY ls1SharpnessChanged)
    Q_PROPERTY(bool makoUpscaling MEMBER makoUpscaling NOTIFY makoUpscalingChanged)
    Q_PROPERTY(int makoSharpness MEMBER makoSharpness NOTIFY makoSharpnessChanged)
    Q_PROPERTY(VideoDecoderSelection videoDecoderSelection MEMBER videoDecoderSelection NOTIFY videoDecoderSelectionChanged)
    Q_PROPERTY(RendererSelection rendererSelection MEMBER rendererSelection NOTIFY rendererSelectionChanged)
    Q_PROPERTY(WindowMode windowMode MEMBER windowMode NOTIFY windowModeChanged)
    Q_PROPERTY(WindowMode recommendedFullScreenMode MEMBER recommendedFullScreenMode CONSTANT)
    Q_PROPERTY(UIDisplayMode uiDisplayMode MEMBER uiDisplayMode NOTIFY uiDisplayModeChanged)
    Q_PROPERTY(int uiScale MEMBER uiScale NOTIFY uiScaleChanged)
    Q_PROPERTY(bool tvMode MEMBER tvMode NOTIFY tvModeChanged)
    Q_PROPERTY(bool swapMouseButtons MEMBER swapMouseButtons NOTIFY mouseButtonsChanged)
    Q_PROPERTY(bool muteOnFocusLoss MEMBER muteOnFocusLoss NOTIFY muteOnFocusLossChanged)
    Q_PROPERTY(bool backgroundGamepad MEMBER backgroundGamepad NOTIFY backgroundGamepadChanged)
    Q_PROPERTY(bool reverseScrollDirection MEMBER reverseScrollDirection NOTIFY reverseScrollDirectionChanged)
    Q_PROPERTY(bool swapFaceButtons MEMBER swapFaceButtons NOTIFY swapFaceButtonsChanged)
    Q_PROPERTY(GamepadMenuTrigger gamepadMenuTrigger MEMBER gamepadMenuTrigger NOTIFY gamepadMenuTriggerChanged)
    Q_PROPERTY(bool keepAwake MEMBER keepAwake NOTIFY keepAwakeChanged)
    Q_PROPERTY(CaptureSysKeysMode captureSysKeysMode MEMBER captureSysKeysMode NOTIFY captureSysKeysModeChanged)
    Q_PROPERTY(bool steamControllerDriver MEMBER steamControllerDriver NOTIFY steamControllerChanged)
    Q_PROPERTY(bool steamControllerMotion MEMBER steamControllerMotion NOTIFY steamControllerChanged)
    Q_PROPERTY(bool steamControllerSplitPads MEMBER steamControllerSplitPads NOTIFY steamControllerChanged)
    Q_PROPERTY(SteamControllerGrips steamControllerGrips MEMBER steamControllerGrips NOTIFY steamControllerChanged)
    Q_PROPERTY(int steamControllerRumbleHold MEMBER steamControllerRumbleHold NOTIFY steamControllerChanged)
    Q_PROPERTY(bool steamControllerStickStretch MEMBER steamControllerStickStretch NOTIFY steamControllerChanged)
    Q_PROPERTY(int steamControllerHapticBoost MEMBER steamControllerHapticBoost NOTIFY steamControllerChanged)
    Q_PROPERTY(int steamControllerHapticPulseScale MEMBER steamControllerHapticPulseScale NOTIFY steamControllerChanged)
    Q_PROPERTY(int steamControllerHapticMasterGain MEMBER steamControllerHapticMasterGain NOTIFY steamControllerChanged)
    Q_PROPERTY(Language language MEMBER language NOTIFY languageChanged);

    Q_INVOKABLE bool retranslate();
    Q_INVOKABLE void openDiagnosticsFolder();
    Q_INVOKABLE void exportLatestDiagnostics();
    void setDiagnosticsStatus(const QString& message);

    // Rate choices are advisory; toggling VRR never rewrites the saved FPS
    // preference.
    // A positive fpsLimit (Ultra Low Latency) drops the native refresh and
    // five-sixths presets. A saved rate stays, even above the limit.
    Q_INVOKABLE QVariantList getFpsChoices(const QVariantList& refreshRates, int fpsLimit = 0) const;
    // The same, for a saved FPS other than the global one
    Q_INVOKABLE static QVariantList getFpsChoicesFor(const QVariantList& refreshRates, int savedFps,
                                                     int fpsLimit = 0);

    // The frame rate to stream at on a display: its refresh rate, or on a
    // VRR display a little below it, R - R*R/3600 rounded down (116 FPS at
    // 120 Hz), so frames never arrive faster than the display's maximum.
    // At the maximum, VRR stops following the stream and refreshes at a
    // fixed rate that drifts against the host's frames: a 120 FPS stream on
    // a 120 Hz VRR TV under Gamescope (2026-10-09) lost bursts of frames
    // about once a minute, while 116 FPS was smooth. VRR Pacing Mode counts
    // as a VRR display. Zero when the refresh rate is unknown.
    Q_INVOKABLE int getRecommendedFps(int refreshHz, bool vrrDisplay) const;
    // What getRecommendedFps() picks on a VRR display
    Q_INVOKABLE static int getVrrFps(int refreshHz);

    // Directly accessible members for preferences
    int width;
    int height;
    int fps;
    bool nativeResolution;
    bool nativeFps;
    bool recommendedFps;
    int bitrateKbps;
    bool unlockBitrate;
    bool autoAdjustBitrate;
    bool enableVsync;
    bool enableVrr;
    bool ultraLowLatencyVrr;
    int vrrLatencyMode;
    // Re-present the last frame inside a host gap longer than the panel's
    // adaptive-refresh floor, so the panel never engages its own
    // low-framerate compensation.
    bool smoothVrrFrameTiming;
    bool highPerformanceGpuPower;
    bool traceVrrFrames;
    bool gameOptimizations;
    bool playAudioOnHost;
    bool multiController;
    // Stable controller IDs in preferred host player order. Controllers not
    // present in this list are appended when first discovered.
    QStringList controllerOrder;
    // Stable controller IDs that remain available to the Moonlight UI but are
    // not passed through to the streaming host.
    QStringList disabledControllers;
    bool enableMdns;
    bool quitAppAfter;
    bool absoluteMouseMode;
    bool absoluteTouchMode;
    bool framePacing;
    bool connectionWarnings;
    bool hideVrrBufferWarnings;
    bool configurationWarnings;
    bool richPresence;
    bool gamepadMouse;
    bool detectNetworkBlocking;
    bool showPerformanceOverlay;
    int performanceOverlayMode;
    // Graphs the user has flipped from their default visibility, rather than
    // the graphs shown, so a graph added later gets its own default for users
    // who already saved their selection.
    int performanceGraphsToggled;

    // Graphs shown unless the user hides them. The rest are opt-in.
    static int getPerformanceGraphsDefault();
    int visiblePerformanceGraphs() const
    {
        return getPerformanceGraphsDefault() ^ performanceGraphsToggled;
    }
    int performanceGraphSize;
    int performanceGraphHeight;
    // Background opacity in percent
    int performanceGraphOpacity;
    // Seconds of history plotted
    int performanceGraphHistory;
    int performanceGraphPosition;
    bool showFrametimeGraph;
    bool swapMouseButtons;
    bool muteOnFocusLoss;
    bool backgroundGamepad;
    bool reverseScrollDirection;
    bool swapFaceButtons;
    GamepadMenuTrigger gamepadMenuTrigger;
    bool keepAwake;
    int packetSize;
    int pyroWavePaceMbps;
    AudioConfig audioConfig;
    // Audio jitter buffer size in milliseconds, or 0 to size it automatically
    int audioBufferMs;
    // SDL audio backend name, or empty to let SDL choose
    QString audioDriver;
    VideoCodecConfig videoCodecConfig;
    bool useIntraRefresh;
    bool enableHdr;
    bool enableYUV444;
    // Dithering kernel used to reduce video to the output bit depth in
    // the renderer instead of letting it be quantized without dithering.
    // Renderers that cannot honor the exact kernel approximate it.
    int ditheringMode;
    // Vary the dither pattern per frame so it stops sitting still in screen
    // space. Off by default because it can alias on some LCD panels.
    bool temporalDithering;
    // DitherGrainMode. Extra blue noise that hides banding already in the
    // image. It runs ahead of the dithering quantizer and never replaces it,
    // so it only applies while ditheringMode is on.
    int ditherGrainMode;
    // Reconstruct banded gradients in the decoded frame before quantization.
    // Unlike dithering this can fix banding that arrived in the stream, at
    // the cost of some fine detail.
    int debandMode;
    // FSR1 upscaling (D3D11 on Windows, Vulkan on Linux). Takes effect on the next stream.
    bool fsr1Upscaling;
    int downscalingFilter;
    // RCAS sharpness slider (0-100) in steps of 10, defaulting to 20 (1.6 stops).
    double fsr1RcasSharpness;
    // LS1 (D3D11 on Windows, Vulkan on Linux) uses the user's Lossless Scaling DLL at runtime.
    bool ls1Upscaling;
    int ls1Sharpness;
    // MAKO's open spatial scaler (D3D11 on Windows, Vulkan on Linux)
    bool makoUpscaling;
    // 0-100 in steps of 10, MAKO's 0.0-1.0 sharpness. Defaults to MAKO's 0.8.
    int makoSharpness;
    VideoDecoderSelection videoDecoderSelection;
    WindowMode windowMode;
    WindowMode recommendedFullScreenMode;
    UIDisplayMode uiDisplayMode;
    // GUI scale in percent. Takes effect on the next launch.
    int uiScale;
    // Gamepad and TV friendly GUI. Takes effect on the next launch and can be
    // overridden with --gamepad-ui/--no-gamepad-ui (or the older aliases).
    bool tvMode;
    Language language;
    CaptureSysKeysMode captureSysKeysMode;
    RendererSelection rendererSelection;
    // Steam Controller (2026) over USB cable / wireless puck (app/streaming/input/steamcontroller)
    bool steamControllerDriver;
    bool steamControllerMotion;
    bool steamControllerSplitPads;
    SteamControllerGrips steamControllerGrips;
    int steamControllerRumbleHold;   // ms a host rumble is held without a refresh; 0 = unlimited
    bool steamControllerStickStretch;
    // Bluetooth LE links only (the Android BLE driver's haptic knobs); the USB/puck path ignores them
    int steamControllerHapticBoost;       // dB added to Steam's 0x82 tick/click gain byte (0, 6, 12, 20)
    int steamControllerHapticPulseScale;  // percent of the 0x81 pulse on-time (100, 150, 200, 300)
    int steamControllerHapticMasterGain;  // dB written as setting 76 in the link settings (0 = not written, 6, 12)

private:
    VrrTimingOptions m_VrrTimingOptions = VrrTimingOptions::preset(1);
    TimestampPacingOptions m_TimestampPacing;

signals:
    void displayModeChanged();
    void bitrateChanged();
    void unlockBitrateChanged();
    void autoAdjustBitrateChanged();
    void enableVsyncChanged();
    void enableVrrChanged();
    void ultraLowLatencyVrrChanged();
    void vrrLatencyModeChanged();
    void vrrTimingChanged();
    void smoothVrrFrameTimingChanged();
    void timestampPacingChanged();
    void highPerformanceGpuPowerChanged();
    void traceVrrFramesChanged();
    void diagnosticsChanged();
    void gameOptimizationsChanged();
    void playAudioOnHostChanged();
    void multiControllerChanged();
    void unsupportedFpsChanged();
    void enableMdnsChanged();
    void quitAppAfterChanged();
    void absoluteMouseModeChanged();
    void absoluteTouchModeChanged();
    void audioConfigChanged();
    void audioBufferMsChanged();
    void audioDriverChanged();
    void videoCodecConfigChanged();
    void useIntraRefreshChanged();
    void enableHdrChanged();
    void enableYUV444Changed();
    void ditheringModeChanged();
    void temporalDitheringChanged();
    void ditherGrainModeChanged();
    void debandModeChanged();
    void fsr1UpscalingChanged();
    void downscalingFilterChanged();
    void fsr1RcasSharpnessChanged();
    void ls1UpscalingChanged();
    void ls1SharpnessChanged();
    void makoUpscalingChanged();
    void makoSharpnessChanged();
    void videoDecoderSelectionChanged();
    void uiDisplayModeChanged();
    void uiScaleChanged();
    void tvModeChanged();
    void windowModeChanged();
    void framePacingChanged();
    void connectionWarningsChanged();
    void hideVrrBufferWarningsChanged();
    void configurationWarningsChanged();
    void richPresenceChanged();
    void gamepadMouseChanged();
    void detectNetworkBlockingChanged();
    void showPerformanceOverlayChanged();
    void performanceOverlayModeChanged();
    void performanceGraphsToggledChanged();
    void performanceGraphSizeChanged();
    void performanceGraphHeightChanged();
    void performanceGraphOpacityChanged();
    void performanceGraphHistoryChanged();
    void performanceGraphPositionChanged();
    void showFrametimeGraphChanged();
    void mouseButtonsChanged();
    void muteOnFocusLossChanged();
    void backgroundGamepadChanged();
    void reverseScrollDirectionChanged();
    void swapFaceButtonsChanged();
    void gamepadMenuTriggerChanged();
    void captureSysKeysModeChanged();
    void steamControllerChanged();
    void keepAwakeChanged();
    void languageChanged();
    void rendererSelectionChanged();
    void overridesChanged();

private:
    explicit StreamingPreferences(QQmlEngine *qmlEngine);

    void applyHostOverrides(const QVariantMap& overrides);

    // The default bitrate for these preferences' resolution, frame rate and codec
    int getDefaultBitrateForMode() const;

    QString getSuffixFromLanguage(Language lang);

    QQmlEngine* m_QmlEngine;
    bool m_ExportingDiagnostics = false;
    QString m_DiagnosticsStatus;
};
