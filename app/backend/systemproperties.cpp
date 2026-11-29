#include "systemproperties.h"
#include "utils.h"

#include <QGuiApplication>
#include <QQuickWindow>
#include <QLibraryInfo>
#include <QDir>
#include <QProcess>
#include <QHash>

#include "settings/streamingpreferences.h"

#include "streaming/session.h"
#include "streaming/streamutils.h"
#include "streaming/video/ffmpeg-renderers/pacer/gamescopedisplaystate.h"
#include "streaming/vrrratepolicy.h"

#ifdef Q_OS_DARWIN
#include "streaming/video/ffmpeg-renderers/macdisplaytiming.h"
#endif

#ifdef Q_OS_WIN32
#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#include "streaming/video/ffmpeg-renderers/d3d11ls1.h"
#elif defined(Q_OS_LINUX) && defined(HAVE_LIBPLACEBO_VULKAN)
#include "streaming/video/ffmpeg-renderers/ls1shaders.h"
#endif

class SystemPropertyQueryThread : public QThread
{
public:
    SystemPropertyQueryThread(SystemProperties* properties)
        : QThread(properties),
          m_Properties(properties),
          m_DecoderSelection(StreamingPreferences::get()->videoDecoderSelection),
          m_VideoCodecConfig(StreamingPreferences::get()->videoCodecConfig)
    {
        setObjectName("System Properties Async Query Thread");
    }

private:
    void run() override
    {
        bool hasHardwareAcceleration;
        bool rendererAlwaysFullScreen;
        bool supportsHdr;
        bool supportsIntraRefresh;
        QSize maximumResolution;

        Session::getDecoderInfo(m_Properties->testWindow, hasHardwareAcceleration, rendererAlwaysFullScreen, supportsHdr, maximumResolution);
        supportsIntraRefresh = Session::supportsIntraRefresh(m_Properties->testWindow, m_DecoderSelection, m_VideoCodecConfig);

        // Propagate the decoder properties to the SystemProperties singleton and emit any change signals on the main thread
        QMetaObject::invokeMethod(m_Properties, "updateDecoderProperties",
                                  Qt::QueuedConnection,
                                  Q_ARG(bool, hasHardwareAcceleration),
                                  Q_ARG(bool, rendererAlwaysFullScreen),
                                  Q_ARG(QSize, maximumResolution),
                                  Q_ARG(bool, supportsHdr),
                                  Q_ARG(bool, supportsIntraRefresh));
    }

private:
    SystemProperties* m_Properties;
    StreamingPreferences::VideoDecoderSelection m_DecoderSelection;
    StreamingPreferences::VideoCodecConfig m_VideoCodecConfig;
};

class IntraRefreshQueryThread : public QThread
{
public:
    IntraRefreshQueryThread(SystemProperties* properties,
                            SDL_Window* testWindow,
                            StreamingPreferences::VideoDecoderSelection decoderSelection,
                            StreamingPreferences::VideoCodecConfig videoCodecConfig)
        : QThread(properties),
          m_Properties(properties),
          m_TestWindow(testWindow),
          m_DecoderSelection(decoderSelection),
          m_VideoCodecConfig(videoCodecConfig)
    {
        setObjectName("Intra Refresh Capability Query Thread");
    }

private:
    void run() override
    {
        const bool supportsIntraRefresh = Session::supportsIntraRefresh(m_TestWindow, m_DecoderSelection, m_VideoCodecConfig);
        QMetaObject::invokeMethod(m_Properties, "updateIntraRefreshAvailability",
                                  Qt::QueuedConnection,
                                  Q_ARG(bool, supportsIntraRefresh));
    }

    SystemProperties* m_Properties;
    SDL_Window* m_TestWindow;
    StreamingPreferences::VideoDecoderSelection m_DecoderSelection;
    StreamingPreferences::VideoCodecConfig m_VideoCodecConfig;
};

static bool s_TvMode = false;
static bool s_TvModeOverridden = false;
static bool s_UiScaleOverridden = false;

void SystemProperties::setTvModeState(bool enabled, bool overridden)
{
    s_TvMode = enabled;
    s_TvModeOverridden = overridden;
}

void SystemProperties::setUiScaleOverridden(bool overridden)
{
    s_UiScaleOverridden = overridden;
}

bool SystemProperties::isTvMode()
{
    return s_TvMode;
}

SystemProperties::SystemProperties()
{
    versionString = QString(VERSION_STR);
    hasDesktopEnvironment = WMUtils::isRunningDesktopEnvironment();
    isRunningWayland = WMUtils::isRunningWayland();
    isRunningXWayland = isRunningWayland && QGuiApplication::platformName() == "xcb";
    isGamescope = GamescopeDisplayState::runningUnderGamescope();
    usesMaterial3Theme = QLibraryInfo::version() >= QVersionNumber(6, 5, 0);

    // GUI scaling is applied at startup via QT_SCALE_FACTOR (see main.cpp),
    // but not on EGLFS where we don't enable High DPI support.
    supportsUiScale = WMUtils::isRunningWindowManager();
    uiScaleOverridden = supportsUiScale && s_UiScaleOverridden;
    activeUiScale = 100;
    if (qEnvironmentVariableIsSet("QT_SCALE_FACTOR")) {
        double scaleFactor = qEnvironmentVariable("QT_SCALE_FACTOR").toDouble();
        if (scaleFactor > 0) {
            activeUiScale = qRound(scaleFactor * 100);
        }
    }

    // Mirrors how Qt Quick Controls interprets this variable
    bool hoverEnvValid;
    int hoverEnvValue = qEnvironmentVariableIntValue("QT_QUICK_CONTROLS_HOVER_ENABLED", &hoverEnvValid);
    hoverEffectsDisabled = hoverEnvValid && hoverEnvValue == 0;

    tvMode = s_TvMode;
    tvModeOverridden = s_TvModeOverridden;

#ifdef Q_OS_DARWIN
    isDarwin = true;
#else
    isDarwin = false;
#endif

    // Dithering is implemented by the D3D11VA renderer (its own shaders) and by
    // the libplacebo renderer (libplacebo's built-in dithering). Other
    // renderers ignore the preference, so hide it where neither can run.
#if defined(Q_OS_WIN32) || defined(HAVE_LIBPLACEBO_VULKAN)
    supportsVideoDithering = true;
    supportsDownscalingFilters = true;
#else
    supportsVideoDithering = false;
    supportsDownscalingFilters = false;
#endif

    // Debanding is libplacebo's, with a port of its shader in the D3D11VA
    // renderer. Error diffusion is libplacebo-only, and on Windows the default
    // renderer is D3D11VA, so it is only offered when Vulkan is forced.
#if defined(HAVE_LIBPLACEBO_VULKAN) || defined(Q_OS_WIN32)
    supportsVideoDebanding = true;
#else
    supportsVideoDebanding = false;
#endif
#ifdef Q_OS_WIN32
    libplaceboRequiresForcedVulkan = true;
#else
    libplaceboRequiresForcedVulkan = false;
#endif

    // FSR1, LS1 and MAKO Scaler are integrated with the D3D11 renderer on
    // Windows and the libplacebo Vulkan renderer on Linux. LS1 is only offered
    // when the user has Lossless Scaling installed through Steam.
#if defined(Q_OS_WIN32)
    supportsFsr1Upscaling = true;
    supportsLs1Upscaling = !D3D11Ls1Upscaler::findLosslessScalingDll().isEmpty();
    supportsMakoUpscaling = true;
#elif defined(Q_OS_LINUX) && defined(HAVE_LIBPLACEBO_VULKAN)
    supportsFsr1Upscaling = true;
    supportsLs1Upscaling = !findLosslessScalingDll().isEmpty();
    supportsMakoUpscaling = true;
#else
    supportsFsr1Upscaling = false;
    supportsLs1Upscaling = false;
    supportsMakoUpscaling = false;
#endif

    QString nativeArch = QSysInfo::currentCpuArchitecture();

#ifdef Q_OS_WIN32
    {
        USHORT processArch, machineArch;

        // Use IsWow64Process2() because it doesn't lie on ARM64
        if (IsWow64Process2(GetCurrentProcess(), &processArch, &machineArch)) {
            switch (machineArch) {
            case IMAGE_FILE_MACHINE_I386:
                nativeArch = "i386";
                break;
            case IMAGE_FILE_MACHINE_AMD64:
                nativeArch = "x86_64";
                break;
            case IMAGE_FILE_MACHINE_ARM64:
                nativeArch = "arm64";
                break;
            }
        }

        isWow64 = nativeArch != QSysInfo::buildCpuArchitecture();
    }
#else
    isWow64 = false;
#endif

    if (nativeArch == "i386") {
        friendlyNativeArchName = "x86";
    }
    else if (nativeArch == "x86_64") {
        friendlyNativeArchName = "x64";
    }
    else {
        friendlyNativeArchName = nativeArch.toUpper();
    }

    // Assume we can probably launch a browser if we're in a GUI environment
    hasBrowser = hasDesktopEnvironment;

#ifdef HAVE_DISCORD
    hasDiscordIntegration = true;
#else
    hasDiscordIntegration = false;
#endif

    // PyroWave uses Vulkan decoding with each platform's GPU surface renderer.
#if defined(HAVE_PYROWAVE) && (defined(Q_OS_WIN32) || defined(Q_OS_LINUX) || defined(Q_OS_DARWIN))
    hasPyroWave = true;
#else
    hasPyroWave = false;
#endif

    // These will be queried asynchronously to avoid blocking the UI
    hasHardwareAcceleration = true;
    rendererAlwaysFullScreen = false;
    supportsHdr = true;
    supportsIntraRefresh = false;
    intraRefreshProbeComplete = false;
    maximumResolution = QSize(0, 0);
}

SystemProperties::~SystemProperties()
{
    waitForAsyncLoad();
    if (intraRefreshQueryThread) {
        intraRefreshQueryThread->wait();
    }
    if (testWindow) {
        SDL_DestroyWindow(testWindow);
        testWindow = nullptr;
        SDL_QuitSubSystem(SDL_INIT_VIDEO);
    }
}

void SystemProperties::updateDecoderProperties(bool hasHardwareAcceleration, bool rendererAlwaysFullScreen, QSize maximumResolution, bool supportsHdr, bool supportsIntraRefresh)
{
    SDL_assert(testWindow);

    if (hasHardwareAcceleration != this->hasHardwareAcceleration) {
        this->hasHardwareAcceleration = hasHardwareAcceleration;
        emit hasHardwareAccelerationChanged();
    }

    if (rendererAlwaysFullScreen != this->rendererAlwaysFullScreen) {
        this->rendererAlwaysFullScreen = rendererAlwaysFullScreen;
        emit rendererAlwaysFullScreenChanged();
    }

    if (maximumResolution != this->maximumResolution) {
        this->maximumResolution = maximumResolution;
        emit maximumResolutionChanged();
    }

    if (supportsHdr != this->supportsHdr) {
        this->supportsHdr = supportsHdr;
        emit supportsHdrChanged();
    }

    if (supportsIntraRefresh != this->supportsIntraRefresh) {
        this->supportsIntraRefresh = supportsIntraRefresh;
        emit supportsIntraRefreshChanged();
    }
    if (!intraRefreshQueryPending && !intraRefreshProbeComplete) {
        intraRefreshProbeComplete = true;
        emit intraRefreshProbeCompleteChanged();
    }

    SDL_DestroyWindow(testWindow);
    testWindow = nullptr;
    SDL_QuitSubSystem(SDL_INIT_VIDEO);

    if (intraRefreshQueryPending) {
        if (systemPropertyQueryThread) {
            systemPropertyQueryThread->wait();
        }
        startPendingIntraRefreshQuery();
    }
}

void SystemProperties::refreshIntraRefreshAvailability()
{
    const StreamingPreferences* preferences = StreamingPreferences::get();
    pendingIntraRefreshDecoderSelection = preferences->videoDecoderSelection;
    pendingIntraRefreshCodecConfig = preferences->videoCodecConfig;
    intraRefreshQueryPending = true;

    if (intraRefreshProbeComplete) {
        intraRefreshProbeComplete = false;
        emit intraRefreshProbeCompleteChanged();
    }

    startPendingIntraRefreshQuery();
}

void SystemProperties::startPendingIntraRefreshQuery()
{
    if (!intraRefreshQueryPending || testWindow ||
            (systemPropertyQueryThread && systemPropertyQueryThread->isRunning()) ||
            (intraRefreshQueryThread && intraRefreshQueryThread->isRunning())) {
        return;
    }

    if (intraRefreshQueryThread) {
        intraRefreshQueryThread->wait();
        delete intraRefreshQueryThread;
        intraRefreshQueryThread = nullptr;
    }

    if (intraRefreshProbeComplete) {
        intraRefreshProbeComplete = false;
        emit intraRefreshProbeCompleteChanged();
    }

    if (SDL_InitSubSystem(SDL_INIT_VIDEO) != 0) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "SDL_InitSubSystem(SDL_INIT_VIDEO) failed while checking Intra Refresh support: %s",
                     SDL_GetError());
        intraRefreshQueryPending = false;
        if (supportsIntraRefresh) {
            supportsIntraRefresh = false;
            emit supportsIntraRefreshChanged();
        }
        intraRefreshProbeComplete = true;
        emit intraRefreshProbeCompleteChanged();
        return;
    }

    testWindow = StreamUtils::createTestWindow();
    if (!testWindow) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "Failed to create window while checking Intra Refresh support: %s",
                     SDL_GetError());
        SDL_QuitSubSystem(SDL_INIT_VIDEO);
        intraRefreshQueryPending = false;
        if (supportsIntraRefresh) {
            supportsIntraRefresh = false;
            emit supportsIntraRefreshChanged();
        }
        intraRefreshProbeComplete = true;
        emit intraRefreshProbeCompleteChanged();
        return;
    }

    intraRefreshQueryPending = false;
    intraRefreshQueryThread = new IntraRefreshQueryThread(
                this, testWindow,
                static_cast<StreamingPreferences::VideoDecoderSelection>(pendingIntraRefreshDecoderSelection),
                static_cast<StreamingPreferences::VideoCodecConfig>(pendingIntraRefreshCodecConfig));
    intraRefreshQueryThread->start();
}

void SystemProperties::updateIntraRefreshAvailability(bool supportsIntraRefresh)
{
    if (intraRefreshQueryThread) {
        intraRefreshQueryThread->wait();
        delete intraRefreshQueryThread;
        intraRefreshQueryThread = nullptr;
    }

    if (supportsIntraRefresh != this->supportsIntraRefresh) {
        this->supportsIntraRefresh = supportsIntraRefresh;
        emit supportsIntraRefreshChanged();
    }
    if (!intraRefreshQueryPending && !intraRefreshProbeComplete) {
        intraRefreshProbeComplete = true;
        emit intraRefreshProbeCompleteChanged();
    }

    SDL_DestroyWindow(testWindow);
    testWindow = nullptr;
    SDL_QuitSubSystem(SDL_INIT_VIDEO);

    if (intraRefreshQueryPending) {
        startPendingIntraRefreshQuery();
    }
}

QRect SystemProperties::getNativeResolution(int displayIndex)
{
    // Returns default constructed QRect if out of bounds
    return monitorNativeResolutions.value(displayIndex);
}

QRect SystemProperties::getSafeAreaResolution(int displayIndex)
{
    // Returns default constructed QRect if out of bounds
    return monitorSafeAreaResolutions.value(displayIndex);
}

int SystemProperties::getRefreshRate(int displayIndex)
{
    // Returns 0 if out of bounds
    return monitorRefreshRates.value(displayIndex);
}

QVariantMap SystemProperties::getStreamDisplayMode()
{
    // Streams open on the screen showing the app's window
    QScreen* screen = QGuiApplication::primaryScreen();
    const auto windows = QGuiApplication::topLevelWindows();
    for (QWindow* window : windows) {
        if (qobject_cast<QQuickWindow*>(window) != nullptr && window->isVisible()) {
            screen = window->screen();
            break;
        }
    }

    int width = 0, height = 0, refreshHz = 0;
    bool vrr = false;
    if (SDL_InitSubSystem(SDL_INIT_VIDEO) == 0) {
        const int displayIndex = StreamUtils::getDisplayIndexForScreen(screen);
        StreamUtils::getDisplayOutputMode(displayIndex, width, height, refreshHz);
        vrr = StreamUtils::displayUsesVrr(displayIndex);
        SDL_QuitSubSystem(SDL_INIT_VIDEO);
    }
    else {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "SDL_InitSubSystem(SDL_INIT_VIDEO) failed: %s",
                     SDL_GetError());
    }

    QVariantMap mode;
    mode.insert("width", width);
    mode.insert("height", height);
    mode.insert("refreshRate", refreshHz);
    mode.insert("vrr", vrr);
    mode.insert("vrrDetectable", StreamUtils::canDetectVrr());
    return mode;
}

int SystemProperties::getUltraLowLatencyVrrFpsLimit()
{
    if (ultraLowLatencyVrrFpsLimit >= 0) return ultraLowLatencyVrrFpsLimit;
    if (SDL_InitSubSystem(SDL_INIT_VIDEO) != 0) return 0;

    int limit = 0;
    SDL_Window* probe = StreamUtils::ultraLowLatencyVrrPlatformSupported() ?
        StreamUtils::createTestWindow() : nullptr;
    for (int index = 0; index < SDL_GetNumVideoDisplays(); ++index) {
        SDL_DisplayMode desktopMode = {};
        if (SDL_GetDesktopDisplayMode(index, &desktopMode) != 0) continue;
        int refreshHz = desktopMode.refresh_rate;
#ifdef Q_OS_DARWIN
        const auto nativeTiming = queryMacDisplayTimingForDisplay(index);
        if (nativeTiming.hasValidTiming()) refreshHz = nativeTiming.maximumFramesPerSecond;
#endif
        if (probe) {
            SDL_SetWindowPosition(probe, SDL_WINDOWPOS_CENTERED_DISPLAY(index), SDL_WINDOWPOS_CENTERED_DISPLAY(index));
        }
#if defined(Q_OS_DARWIN) && defined(HAVE_FFMPEG)
        // This is the picker ceiling. Session startup verifies the chosen
        // renderer in native fullscreen on the actual display before launch.
        const bool supported = qgetenv("VT_FORCE_METAL") != "0" &&
            nativeTiming.supportsExternalVariableRefreshRate(VrrRatePolicy::ultraLowLatencyMaxFps(refreshHz, true));
#else
        const bool supported = probe && SDL_GetWindowDisplayIndex(probe) == index &&
            StreamUtils::supportsUltraLowLatencyVrr(probe, refreshHz);
#endif
        limit = qMax(limit, VrrRatePolicy::ultraLowLatencyMaxFps(refreshHz, supported));
    }
    if (probe) SDL_DestroyWindow(probe);
    SDL_QuitSubSystem(SDL_INIT_VIDEO);
    return ultraLowLatencyVrrFpsLimit = limit;
}

void SystemProperties::startAsyncLoad()
{
    if (systemPropertyQueryThread) {
        // Already started/completed
        return;
    }

    // This isn't actually asynchronous (due to the need to synchronize with
    // SdlGamepadKeyNavigation), but we don't query it in the constructor
    // because it's expensive.
    unmappedGamepads = SdlInputHandler::getUnmappedGamepads();
    if (!unmappedGamepads.isEmpty()) {
        emit unmappedGamepadsChanged();
    }

    // We initialize the video subsystem and test window on the main thread
    // because some platforms (macOS) do not support window creation on
    // non-main threads.
    if (SDL_InitSubSystem(SDL_INIT_VIDEO) != 0) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "SDL_InitSubSystem(SDL_INIT_VIDEO) failed: %s",
                     SDL_GetError());
        return;
    }

    testWindow = StreamUtils::createTestWindow();
    if (!testWindow) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "Failed to create window for hardware decode test: %s",
                     SDL_GetError());
        SDL_QuitSubSystem(SDL_INIT_VIDEO);
        return;
    }

    // Update display related attributes (max FPS, native resolution, etc).
    //
    // NB: SDL3 will forcefully refresh displays when a window is created,
    // so we place this after the window creation to ensure we don't pay
    // the penalty for mode enumeration twice.
    refreshDisplays();

    systemPropertyQueryThread = new SystemPropertyQueryThread(this);
    systemPropertyQueryThread->start();
}

void SystemProperties::waitForAsyncLoad()
{
    if (systemPropertyQueryThread) {
        systemPropertyQueryThread->wait();
    }
}

void SystemProperties::restartApplication()
{
    // Persist any changes made in the settings page before we exit
    StreamingPreferences::get()->save();

    // Don't pass along environment variables that we set ourselves from
    // preferences at startup, so the new process applies the new values.
    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    const QStringList injectedEnvVars = env.value("MOONLIGHT_INJECTED_ENV").split(',');
    for (const QString& var : injectedEnvVars) {
        if (!var.isEmpty()) {
            env.remove(var);
        }
    }
    env.remove("MOONLIGHT_INJECTED_ENV");

    QProcess process;
    process.setProgram(QCoreApplication::applicationFilePath());
    process.setArguments(QCoreApplication::arguments().mid(1));
    process.setProcessEnvironment(env);

    // Portable mode locates its settings using the working directory
    process.setWorkingDirectory(QDir::currentPath());

    if (!process.startDetached()) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "Failed to restart Moonlight: %s",
                     qPrintable(process.errorString()));
        return;
    }

    QCoreApplication::quit();
}

void SystemProperties::refreshDisplays()
{
    if (SDL_InitSubSystem(SDL_INIT_VIDEO) != 0) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "SDL_InitSubSystem(SDL_INIT_VIDEO) failed: %s",
                     SDL_GetError());
        return;
    }

    monitorNativeResolutions.clear();
    monitorSafeAreaResolutions.clear();
    monitorRefreshRates.clear();
    ultraLowLatencyVrrFpsLimit = -1;

    SDL_DisplayMode bestMode;
    for (int displayIndex = 0; displayIndex < SDL_GetNumVideoDisplays(); displayIndex++) {
        SDL_DisplayMode desktopMode;
        SDL_Rect safeArea;

        if (StreamUtils::getNativeDesktopMode(displayIndex, &desktopMode, &safeArea)) {
            if (desktopMode.w <= 8192 && desktopMode.h <= 8192) {
                // Keep these lists compact because their QML consumers iterate until
                // the first empty entry. Inserting by SDL display index is invalid if
                // an earlier display was skipped (for example, a >8K virtual display).
                monitorNativeResolutions.append(QRect(0, 0, desktopMode.w, desktopMode.h));
                monitorSafeAreaResolutions.append(QRect(0, 0, safeArea.w, safeArea.h));
            }
            else {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "Skipping resolution over 8K: %dx%d",
                            desktopMode.w, desktopMode.h);
            }

            // Start at desktop mode and work our way up
            bestMode = desktopMode;
            int numDisplayModes = SDL_GetNumDisplayModes(displayIndex);
            for (int i = 0; i < numDisplayModes; i++) {
                SDL_DisplayMode mode;
                if (SDL_GetDisplayMode(displayIndex, i, &mode) == 0) {
                    if (mode.w == desktopMode.w && mode.h == desktopMode.h) {
                        if (mode.refresh_rate > bestMode.refresh_rate) {
                            bestMode = mode;
                        }
                    }
                }
            }

#ifdef Q_OS_DARWIN
            const auto nativeTiming = queryMacDisplayTimingForDisplay(displayIndex);
            if (nativeTiming.hasValidTiming()) {
                bestMode.refresh_rate = nativeTiming.maximumFramesPerSecond;
            }
#endif

            // Try to normalize values around our our standard refresh rates.
            // Some displays/OSes report values that are slightly off.
            if (bestMode.refresh_rate >= 58 && bestMode.refresh_rate <= 62) {
                monitorRefreshRates.append(60);
            }
            else if (bestMode.refresh_rate >= 28 && bestMode.refresh_rate <= 32) {
                monitorRefreshRates.append(30);
            }
            else {
                monitorRefreshRates.append(bestMode.refresh_rate);
            }
        }
    }

    SDL_QuitSubSystem(SDL_INIT_VIDEO);
}

static QString friendlyAudioDriverName(const QString& driver)
{
    static const QHash<QString, QString> names = {
        { "wasapi", "WASAPI" },
        { "directsound", "DirectSound" },
        { "winmm", "WinMM" },
        { "pipewire", "PipeWire" },
        { "pulseaudio", "PulseAudio" },
        { "alsa", "ALSA" },
        { "jack", "JACK" },
        { "sndio", "sndio" },
        { "oss", "OSS" },
        { "coreaudio", "Core Audio" },
    };

    return names.value(driver, driver);
}

QVariantList SystemProperties::getAudioDrivers()
{
    if (audioDriversProbed) {
        return audioDrivers;
    }

    // An environment variable overrides our hint, so the setting would do nothing
    if (qEnvironmentVariableIsSet("SDL_AUDIODRIVER") || qEnvironmentVariableIsSet("SDL_AUDIO_DRIVER")) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "Audio backend is set by the environment; hiding the audio backend setting");
        audioDriversProbed = true;
        return audioDrivers;
    }

    // Probing opens and closes SDL's audio subsystem, which must not happen
    // while a stream's audio renderer owns it
    if (SDL_WasInit(SDL_INIT_AUDIO)) {
        return audioDrivers;
    }

    QString defaultDriver;
    QStringList availableDrivers;

    // Find the backend SDL picks by itself, then each one that can open here
    SDL_SetHint(SDL_HINT_AUDIODRIVER, "");
    if (SDL_InitSubSystem(SDL_INIT_AUDIO) == 0) {
        defaultDriver = SDL_GetCurrentAudioDriver();
        SDL_QuitSubSystem(SDL_INIT_AUDIO);
    }

    for (int i = 0; i < SDL_GetNumAudioDrivers(); i++) {
        QString driver = SDL_GetAudioDriver(i);

        // These don't play audio
        if (driver == "disk" || driver == "dummy" || driver == defaultDriver) {
            continue;
        }

        SDL_SetHint(SDL_HINT_AUDIODRIVER, driver.toUtf8().constData());
        if (SDL_InitSubSystem(SDL_INIT_AUDIO) == 0) {
            if (driver == SDL_GetCurrentAudioDriver()) {
                availableDrivers.append(driver);
            }
            SDL_QuitSubSystem(SDL_INIT_AUDIO);
        }
    }
    SDL_SetHint(SDL_HINT_AUDIODRIVER, "");

    if (!defaultDriver.isEmpty()) {
        QVariantMap entry;
        entry["value"] = QString();
        entry["text"] = tr("%1 (Default)").arg(friendlyAudioDriverName(defaultDriver));
        audioDrivers.append(entry);
    }
    for (const QString& driver : availableDrivers) {
        QVariantMap entry;
        entry["value"] = driver;
        entry["text"] = friendlyAudioDriverName(driver);
        audioDrivers.append(entry);
    }

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "Audio backends: default %s, also available: %s",
                qPrintable(defaultDriver.isEmpty() ? QString("none") : defaultDriver),
                qPrintable(availableDrivers.isEmpty() ? QString("none") : availableDrivers.join(", ")));

    audioDriversProbed = true;
    return audioDrivers;
}
