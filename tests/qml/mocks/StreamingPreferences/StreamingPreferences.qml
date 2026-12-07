pragma Singleton
import QtQuick 2.9

// The global settings and the per-PC/per-app override store, for
// HostSettingsDialog. Overrides are kept in memory.
QtObject {
    enum VideoCodecConfig {
        VCC_AUTO = 0,
        VCC_FORCE_H264 = 1,
        VCC_FORCE_HEVC = 2,
        VCC_FORCE_AV1 = 4,
        VCC_FORCE_PYROWAVE = 5
    }

    property int width: 1920
    property int height: 1080
    property bool nativeResolution: false
    property int fps: 60
    property bool nativeFps: false
    property bool recommendedFps: false
    property int bitrateKbps: 20000
    property bool autoAdjustBitrate: false
    property bool unlockBitrate: false
    property bool enableHdr: false
    property bool enableYUV444: false
    property int videoCodecConfig: 0
    property bool enableVsync: true
    property bool framePacing: false
    property bool enableVrr: false
    property bool timestampPacing: false
    property int timestampSmoothing: 1
    property int vrrLatencyMode: 1
    property int vrrBufferPerMille: 1000
    property int vrrTargetHundredths: 9950
    property int vrrHistorySeconds: 120
    property int vrrToleranceUs: 500
    property bool smoothVrrFrameTiming: true
    property bool ultraLowLatencyVrr: false

    property var hostOverrides: ({})
    property var appOverrides: ({})

    function getHostOverrides(uuid) { return hostOverrides[uuid] || {} }
    function setHostOverrides(uuid, overrides) {
        var all = hostOverrides
        all[uuid] = overrides
        hostOverrides = all
    }
    function getAppOverrides(uuid, appId) { return appOverrides[uuid + "/" + appId] || {} }
    function setAppOverrides(uuid, appId, overrides) {
        var all = appOverrides
        all[uuid + "/" + appId] = overrides
        appOverrides = all
    }
    function createForHost(uuid) { return null }

    function getDefaultBitrate(width, height, fps, yuv444) { return Math.round(width * height * fps / 6220.8) }
    function getDefaultPyroWaveBitrate(width, height, fps, yuv444, hdr) { return 500000 }
    function getVrrFps(refreshRate) { return refreshRate }
    function getFpsChoicesFor(refreshRates, savedFps) {
        return [{ "video_fps": "30", "is_custom": false }, { "video_fps": "60", "is_custom": false },
                { "video_fps": "120", "is_custom": false }]
    }
    function getVrrPreset(mode) {
        return { "bufferPerMille": 1000, "targetHundredths": 9950, "historySeconds": 120, "toleranceUs": 500 }
    }
}
