#pragma once

#include <QObject>
#include <QRect>
#include <QVariantMap>

#include "SDL_compat.h"

class SystemProperties : public QObject
{
    Q_OBJECT

    friend class SystemPropertyQueryThread;

public:
    SystemProperties();
    ~SystemProperties();

    // Static properties queried synchronously during the constructor
    Q_PROPERTY(bool isRunningWayland MEMBER isRunningWayland CONSTANT)
    Q_PROPERTY(bool isRunningXWayland MEMBER isRunningXWayland CONSTANT)
    // Gamescope owns V-Sync, so the settings page hides its own controls
    Q_PROPERTY(bool isGamescope MEMBER isGamescope CONSTANT)
    Q_PROPERTY(bool isWow64 MEMBER isWow64 CONSTANT)
    Q_PROPERTY(bool isDarwin MEMBER isDarwin CONSTANT)
    Q_PROPERTY(bool supportsVideoDithering MEMBER supportsVideoDithering CONSTANT)
    Q_PROPERTY(bool supportsVideoDebanding MEMBER supportsVideoDebanding CONSTANT)
    Q_PROPERTY(bool supportsDownscalingFilters MEMBER supportsDownscalingFilters CONSTANT)
    Q_PROPERTY(bool libplaceboRequiresForcedVulkan MEMBER libplaceboRequiresForcedVulkan CONSTANT)
    Q_PROPERTY(bool supportsFsr1Upscaling MEMBER supportsFsr1Upscaling CONSTANT)
    Q_PROPERTY(bool supportsLs1Upscaling MEMBER supportsLs1Upscaling CONSTANT)
    Q_PROPERTY(bool supportsMakoUpscaling MEMBER supportsMakoUpscaling CONSTANT)
    Q_PROPERTY(QString friendlyNativeArchName MEMBER friendlyNativeArchName CONSTANT)
    Q_PROPERTY(bool hasDesktopEnvironment MEMBER hasDesktopEnvironment CONSTANT)
    Q_PROPERTY(bool hasBrowser MEMBER hasBrowser CONSTANT)
    Q_PROPERTY(bool hasDiscordIntegration MEMBER hasDiscordIntegration CONSTANT)
    Q_PROPERTY(bool hasPyroWave MEMBER hasPyroWave CONSTANT)
    Q_PROPERTY(bool usesMaterial3Theme MEMBER usesMaterial3Theme CONSTANT)
    Q_PROPERTY(QString versionString MEMBER versionString CONSTANT)
    Q_PROPERTY(bool supportsUiScale MEMBER supportsUiScale CONSTANT)
    Q_PROPERTY(int activeUiScale MEMBER activeUiScale CONSTANT)
    Q_PROPERTY(bool uiScaleOverridden MEMBER uiScaleOverridden CONSTANT)
    Q_PROPERTY(bool hoverEffectsDisabled MEMBER hoverEffectsDisabled CONSTANT)
    Q_PROPERTY(bool tvMode MEMBER tvMode CONSTANT)
    Q_PROPERTY(bool tvModeOverridden MEMBER tvModeOverridden CONSTANT)

    // Properties queried asynchronously (startAsyncLoad() must be called!)
    Q_PROPERTY(bool hasHardwareAcceleration MEMBER hasHardwareAcceleration NOTIFY hasHardwareAccelerationChanged)
    Q_PROPERTY(bool rendererAlwaysFullScreen MEMBER rendererAlwaysFullScreen NOTIFY rendererAlwaysFullScreenChanged)
    Q_PROPERTY(QString unmappedGamepads MEMBER unmappedGamepads NOTIFY unmappedGamepadsChanged)
    Q_PROPERTY(QSize maximumResolution MEMBER maximumResolution NOTIFY maximumResolutionChanged)
    Q_PROPERTY(bool supportsHdr MEMBER supportsHdr NOTIFY supportsHdrChanged)
    Q_PROPERTY(bool supportsIntraRefresh MEMBER supportsIntraRefresh NOTIFY supportsIntraRefreshChanged)
    Q_PROPERTY(bool intraRefreshProbeComplete MEMBER intraRefreshProbeComplete NOTIFY intraRefreshProbeCompleteChanged)

    // Either startAsyncLoad()+waitForAsyncLoad() or refreshDisplays() must be invoked first
    Q_INVOKABLE QRect getNativeResolution(int displayIndex);
    Q_INVOKABLE QRect getSafeAreaResolution(int displayIndex);
    Q_INVOKABLE int getRefreshRate(int displayIndex);
    Q_INVOKABLE int getUltraLowLatencyVrrFpsLimit();

    // The current mode of the display a stream started now would use, as a
    // map with "width", "height" and "refreshRate" (0 if unknown), "vrr"
    // when it refreshes adaptively (StreamUtils::displayUsesVrr()), and
    // "vrrDetectable" when that can be told at all
    Q_INVOKABLE QVariantMap getStreamDisplayMode();

    // Audio backends that SDL can open on this system, as maps with "value"
    // (the SDL driver name, or empty for SDL's default) and "text". The
    // default backend comes first. Empty if an environment variable already
    // forces the backend. Probed on first use.
    Q_INVOKABLE QVariantList getAudioDrivers();

    Q_INVOKABLE void startAsyncLoad();
    Q_INVOKABLE void waitForAsyncLoad();
    Q_INVOKABLE void refreshIntraRefreshAvailability();
    Q_INVOKABLE void refreshDisplays();

    // Saves preferences, launches a new instance of Moonlight, and quits this one
    Q_INVOKABLE void restartApplication();

    // Called by main() with the TV mode state for this launch, and whether it
    // was forced by a command line option rather than the saved preference
    static void setTvModeState(bool enabled, bool overridden);
    // Called by main() when --gui-scale overrides the saved preference.
    static void setUiScaleOverridden(bool overridden);

    // For code outside QML, such as the stream's overlays
    static bool isTvMode();

signals:
    void unmappedGamepadsChanged();
    void hasHardwareAccelerationChanged();
    void rendererAlwaysFullScreenChanged();
    void maximumResolutionChanged();
    void supportsHdrChanged();
    void supportsIntraRefreshChanged();
    void intraRefreshProbeCompleteChanged();

private slots:
    void updateDecoderProperties(bool hasHardwareAcceleration, bool rendererAlwaysFullScreen, QSize maximumResolution, bool supportsHdr, bool supportsIntraRefresh);
    void updateIntraRefreshAvailability(bool supportsIntraRefresh);

private:
    void startPendingIntraRefreshQuery();

    QThread* systemPropertyQueryThread = nullptr;
    QThread* intraRefreshQueryThread = nullptr;
    bool intraRefreshQueryPending = false;
    int pendingIntraRefreshDecoderSelection = 0;
    int pendingIntraRefreshCodecConfig = 0;
    SDL_Window* testWindow = nullptr;

    // Properties set by the constructor
    bool isRunningWayland;
    bool isRunningXWayland;
    bool isGamescope;
    bool isWow64;
    QString friendlyNativeArchName;
    bool hasDesktopEnvironment;
    bool hasBrowser;
    bool hasDiscordIntegration;
    bool hasPyroWave;
    QString versionString;
    bool usesMaterial3Theme;
    bool isDarwin;
    bool supportsVideoDithering;
    bool supportsVideoDebanding;
    bool supportsDownscalingFilters;
    bool libplaceboRequiresForcedVulkan;
    bool supportsFsr1Upscaling;
    bool supportsLs1Upscaling;
    bool supportsMakoUpscaling;
    bool supportsUiScale;
    int activeUiScale;
    bool uiScaleOverridden;
    bool hoverEffectsDisabled;
    bool tvMode;
    bool tvModeOverridden;

    // Properties only set if startAsyncLoad() is called
    bool hasHardwareAcceleration;
    bool rendererAlwaysFullScreen;
    QSize maximumResolution;
    bool supportsHdr;
    bool supportsIntraRefresh;
    bool intraRefreshProbeComplete;
    QString unmappedGamepads;

    // Properties set by refreshDisplays()
    QList<QRect> monitorNativeResolutions;
    QList<QRect> monitorSafeAreaResolutions;
    QList<int> monitorRefreshRates;

    QVariantList audioDrivers;
    bool audioDriversProbed = false;
    int ultraLowLatencyVrrFpsLimit = -1;
};

