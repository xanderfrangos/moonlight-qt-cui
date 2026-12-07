pragma Singleton
import QtQuick 2.9
QtObject {
    property bool usesMaterial3Theme: false
    property bool hasBrowser: true
    property bool tvMode: false

    // For HostSettingsDialog: one 1080p 60 Hz display
    property bool hoverEffectsDisabled: false
    property bool isGamescope: false
    property bool supportsHdr: true
    property bool hasPyroWave: false
    property rect maximumResolution: Qt.rect(0, 0, 3840, 2160)
    function refreshDisplays() {}
    function getNativeResolution(displayIndex) { return displayIndex === 0 ? Qt.rect(0, 0, 1920, 1080) : Qt.rect(0, 0, 0, 0) }
    function getSafeAreaResolution(displayIndex) { return getNativeResolution(displayIndex) }
    function getRefreshRate(displayIndex) { return displayIndex === 0 ? 60 : 0 }
    function getStreamDisplayMode() { return { "width": 1920, "height": 1080, "refreshRate": 60, "vrr": false, "vrrDetectable": true } }
}
