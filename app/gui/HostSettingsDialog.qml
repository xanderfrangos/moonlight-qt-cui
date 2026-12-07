import QtQuick 2.9
import QtQuick.Controls 2.5
import QtQuick.Controls.Material 2.2
import QtQuick.Layouts 1.3
import QtQuick.Window 2.2

import StreamingPreferences 1.0
import SystemProperties 1.0
import SdlGamepadKeyNavigation 1.0
import InputModeTracker 1.0
import TvTheme 1.0

// Settings a PC streams with in place of the global ones, or an app on a PC
// streams with in place of the PC's. Each setting either uses the global (or
// the PC's) setting or overrides it for this PC (or app). Its controls always
// show the value a stream would use; changing one overrides that setting, and
// the setting's "Use global setting" button drops the override. Changes are
// edited here and only saved with Save.
NavigableDialog {
    id: dialog

    property string uuid: ""
    property string pcName: ""
    // The app being edited, or 0 for the PC itself
    property int appId: 0
    property string appName: ""

    readonly property bool forApp: appId !== 0

    // The settings a setting that isn't overridden uses: the global ones
    // for a PC, or the PC's own for an app
    property var basePrefs: StreamingPreferences

    title: qsTr("Stream settings for %1").arg(forApp ? appName : pcName)
    standardButtons: Dialog.Ok | Dialog.Cancel
    acceptText: qsTr("Save")
    tvContentWidth: 760

    contentWidth: SystemProperties.tvMode ? tvContentWidth : 560
    contentHeight: settingsColumn.implicitHeight
    // Scroll the settings when they don't fit in the window
    height: Math.min(implicitHeight, (Overlay.overlay ? Overlay.overlay.height : 1080) - (SystemProperties.tvMode ? 2 * TvTheme.spacingXLarge : 40))

    // The overrides being edited. A setting that isn't overridden keeps the
    // global (or PC's) value here, which its controls show.
    property bool resolutionOn: false
    property int resolutionWidth: 0
    property int resolutionHeight: 0
    property bool resolutionNative: false

    property bool fpsOn: false
    property int fpsValue: 0
    property bool fpsNative: false
    property bool fpsRecommended: false

    property bool bitrateOn: false
    property int bitrateKbps: 0

    property bool hdrOn: false
    property bool hdrEnabled: false

    property bool vsyncOn: false
    property bool vsyncEnabled: true
    property bool framePacing: false
    property bool vrrEnabled: false
    property bool ultraLowLatencyVrr: false
    property bool timestampPacing: false
    property int timestampSmoothing: 1
    property int vrrLatencyMode: 1
    property int vrrBufferPerMille: 1000
    property int vrrTargetHundredths: 9950
    property int vrrHistorySeconds: 120
    property int vrrToleranceUs: 500
    property bool smoothVrrFrameTiming: true

    property bool codecOn: false
    property int codecValue: StreamingPreferences.VCC_AUTO

    property bool yuv444On: false
    property bool yuv444Enabled: false

    // What a stream from this PC (or app) would use
    readonly property int effectiveWidth: resolutionOn ? resolutionWidth : dialog.basePrefs.width
    readonly property int effectiveHeight: resolutionOn ? resolutionHeight : dialog.basePrefs.height
    readonly property int effectiveFps: fpsOn ? fpsValue : dialog.basePrefs.fps
    readonly property bool effectiveHdr: hdrOn ? hdrEnabled : dialog.basePrefs.enableHdr
    readonly property bool effectiveYuv444: yuv444On ? yuv444Enabled : dialog.basePrefs.enableYUV444
    readonly property bool effectivePyroWave: (codecOn ? codecValue : dialog.basePrefs.videoCodecConfig) === StreamingPreferences.VCC_FORCE_PYROWAVE
    // Gamescope owns V-Sync, so it is always on there
    readonly property bool effectiveVsync: SystemProperties.isGamescope || (vsyncOn ? vsyncEnabled : dialog.basePrefs.enableVsync)
    readonly property bool effectiveVrr: effectiveVsync && (vsyncOn ? vrrEnabled && !timestampPacing : dialog.basePrefs.enableVrr)

    // The global bitrate follows the global settings, and follows this PC's
    // (or app's) settings the same way when they differ
    readonly property bool bitrateFollowsSettings: dialog.basePrefs.autoAdjustBitrate &&
                                                   (resolutionOn || fpsOn || hdrOn || yuv444On || codecOn)
    readonly property int bitrateWithoutOverride: bitrateFollowsSettings ? defaultBitrate() : dialog.basePrefs.bitrateKbps

    readonly property var codecNames: {
        var names = {}
        names[StreamingPreferences.VCC_AUTO] = qsTr("Automatic (Recommended)")
        names[StreamingPreferences.VCC_FORCE_H264] = qsTr("H.264")
        names[StreamingPreferences.VCC_FORCE_HEVC] = qsTr("HEVC (H.265)")
        names[StreamingPreferences.VCC_FORCE_AV1] = qsTr("AV1")
        names[StreamingPreferences.VCC_FORCE_PYROWAVE] = qsTr("PyroWave (wired LAN, experimental)")
        return names
    }

    function defaultBitrate() {
        if (effectivePyroWave) {
            return StreamingPreferences.getDefaultPyroWaveBitrate(effectiveWidth, effectiveHeight, effectiveFps,
                                                                  effectiveYuv444, effectiveHdr)
        }
        return StreamingPreferences.getDefaultBitrate(effectiveWidth, effectiveHeight, effectiveFps, effectiveYuv444)
    }

    function onOff(on) {
        return on ? qsTr("On") : qsTr("Off")
    }

    function vsyncSummary(vsync, pacing, vrr, timestamps, ultraLowLatency) {
        var parts = []
        if (!SystemProperties.isGamescope) {
            parts.push(vsync ? qsTr("V-Sync on") : qsTr("V-Sync off"))
        }
        if (timestamps) {
            parts.push(qsTr("timestamp pacing"))
        }
        else {
            if (vsync && pacing && !SystemProperties.isGamescope) {
                parts.push(qsTr("frame pacing"))
            }
            if ((vsync || SystemProperties.isGamescope) && vrr) {
                parts.push(ultraLowLatency ? qsTr("VRR, Ultra Low Latency") : qsTr("VRR"))
            }
        }
        if (parts.length === 0) {
            return qsTr("Controlled by Gamescope")
        }
        return parts.join(", ")
    }

    // Fills one setting's values from its saved override, or from the global
    // (or PC's) settings when there is none
    function loadGroup(group, saved) {
        var values = saved[group]
        var on = values !== undefined
        function value(key, fallback) {
            return on && values[key] !== undefined ? values[key] : fallback
        }

        switch (group) {
        case "resolution":
            resolutionOn = on
            resolutionWidth = value("width", dialog.basePrefs.width)
            resolutionHeight = value("height", dialog.basePrefs.height)
            resolutionNative = value("native", dialog.basePrefs.nativeResolution)
            break
        case "fps":
            fpsOn = on
            fpsValue = value("fps", dialog.basePrefs.fps)
            fpsNative = value("native", dialog.basePrefs.nativeFps)
            fpsRecommended = value("recommended", dialog.basePrefs.recommendedFps)
            break
        case "hdr":
            hdrOn = on
            hdrEnabled = value("enabled", dialog.basePrefs.enableHdr)
            break
        case "yuv444":
            yuv444On = on
            yuv444Enabled = value("enabled", dialog.basePrefs.enableYUV444)
            break
        case "codec":
            codecOn = on
            codecValue = value("value", dialog.basePrefs.videoCodecConfig)
            break
        case "vsync":
            vsyncOn = on
            vsyncEnabled = value("vsync", dialog.basePrefs.enableVsync)
            framePacing = value("framePacing", dialog.basePrefs.framePacing)
            vrrEnabled = value("vrr", dialog.basePrefs.enableVrr)
            ultraLowLatencyVrr = value("ultraLowLatencyVrr", dialog.basePrefs.ultraLowLatencyVrr)
            timestampPacing = value("timestampPacing", dialog.basePrefs.timestampPacing)
            timestampSmoothing = value("timestampSmoothing", dialog.basePrefs.timestampSmoothing)
            vrrLatencyMode = value("vrrLatencyMode", dialog.basePrefs.vrrLatencyMode)
            vrrBufferPerMille = value("vrrBufferPerMille", dialog.basePrefs.vrrBufferPerMille)
            vrrTargetHundredths = value("vrrTargetHundredths", dialog.basePrefs.vrrTargetHundredths)
            vrrHistorySeconds = value("vrrHistorySeconds", dialog.basePrefs.vrrHistorySeconds)
            vrrToleranceUs = value("vrrToleranceUs", dialog.basePrefs.vrrToleranceUs)
            smoothVrrFrameTiming = value("smoothVrrFrameTiming", dialog.basePrefs.smoothVrrFrameTiming)
            break
        case "bitrate":
            bitrateOn = on
            bitrateKbps = value("kbps", bitrateWithoutOverride)
            break
        }
    }

    function load() {
        // An app's settings start from its PC's
        basePrefs = forApp ? (StreamingPreferences.createForHost(uuid) || StreamingPreferences) : StreamingPreferences

        var saved = forApp ? StreamingPreferences.getAppOverrides(uuid, appId) : StreamingPreferences.getHostOverrides(uuid)
        // The bitrate is loaded after the settings it depends on
        var groups = ["resolution", "fps", "hdr", "yuv444", "codec", "vsync", "bitrate"]
        for (var i = 0; i < groups.length; i++) {
            loadGroup(groups[i], saved)
        }

        resolutionComboBox.rebuild()
        fpsComboBox.rebuild()
        codecComboBox.select()
    }

    // Use global setting (or Use PC setting): drops the override and shows
    // the setting it falls back to
    function resetGroup(group) {
        loadGroup(group, {})
        if (group === "resolution") {
            resolutionComboBox.rebuild()
        }
        else if (group === "fps") {
            fpsComboBox.rebuild()
        }
        else if (group === "codec") {
            codecComboBox.select()
        }
    }

    function save() {
        var overrides = {}
        if (resolutionOn) {
            overrides.resolution = { "width": resolutionWidth, "height": resolutionHeight, "native": resolutionNative }
        }
        if (fpsOn) {
            overrides.fps = { "fps": fpsValue, "native": fpsNative, "recommended": fpsRecommended }
        }
        if (bitrateOn) {
            overrides.bitrate = { "kbps": Math.max(bitrateSlider.from, Math.min(bitrateSlider.to, bitrateKbps)) }
        }
        if (hdrOn) {
            overrides.hdr = { "enabled": hdrEnabled }
        }
        if (vsyncOn) {
            overrides.vsync = {
                "vsync": vsyncEnabled,
                "framePacing": framePacing,
                "vrr": vrrEnabled && !timestampPacing,
                "ultraLowLatencyVrr": ultraLowLatencyVrr,
                "timestampPacing": timestampPacing,
                "timestampSmoothing": timestampSmoothing,
                "vrrLatencyMode": vrrLatencyMode,
                "vrrBufferPerMille": vrrBufferPerMille,
                "vrrTargetHundredths": vrrTargetHundredths,
                "vrrHistorySeconds": vrrHistorySeconds,
                "vrrToleranceUs": vrrToleranceUs,
                "smoothVrrFrameTiming": smoothVrrFrameTiming
            }
        }
        if (codecOn) {
            overrides.codec = { "value": codecValue }
        }
        if (yuv444On) {
            overrides.yuv444 = { "enabled": yuv444Enabled }
        }
        if (forApp) {
            StreamingPreferences.setAppOverrides(uuid, appId, overrides)
        }
        else {
            StreamingPreferences.setHostOverrides(uuid, overrides)
        }
    }

    // The frame rate choices depend on whether VRR is on
    onEffectiveVrrChanged: {
        if (visible) {
            fpsComboBox.rebuild()
        }
    }

    // A bitrate that isn't overridden follows the settings it depends on
    onBitrateWithoutOverrideChanged: {
        if (!bitrateOn) {
            bitrateKbps = bitrateWithoutOverride
        }
    }

    // Dragging the slider replaces its binding, so keep it in step
    onBitrateKbpsChanged: bitrateSlider.value = bitrateKbps

    onAboutToShow: load()

    onOpened: {
        // Up and down move between the controls, as on the settings page
        SdlGamepadKeyNavigation.setUiNavMode(true)
        flickable.contentY = 0
        // Only show the focus cue when the gamepad or keyboard opened it
        resolutionComboBox.forceActiveFocus(InputModeTracker.gamepadActive ? Qt.TabFocusReason : Qt.OtherFocusReason)
    }

    onClosed: SdlGamepadKeyNavigation.setUiNavMode(false)

    onAccepted: save()

    Component.onCompleted: {
        // Desktop mode uses the style's buttons, which don't take acceptText
        if (!SystemProperties.tvMode && standardButton(Dialog.Ok)) {
            standardButton(Dialog.Ok).text = acceptText
        }
    }

    Flickable {
        id: flickable
        anchors.fill: parent
        contentHeight: settingsColumn.implicitHeight
        clip: true
        boundsBehavior: Flickable.StopAtBounds

        ScrollBar.vertical: ScrollBar {}

        NumberAnimation on contentY {
            id: autoScrollAnimation
            duration: 100
        }

        // Keep the focused control in view while moving through the
        // settings with a gamepad or keyboard
        Window.onActiveFocusItemChanged: {
            var item = Window.activeFocusItem
            if (!item || !dialog.visible) {
                return
            }

            for (var ancestor = item.parent; ancestor && ancestor !== flickable.contentItem; ancestor = ancestor.parent) {
            }
            if (!ancestor) {
                return
            }

            var pos = item.mapToItem(flickable.contentItem, 0, 0)
            var margin = SystemProperties.tvMode ? TvTheme.spacingLarge : 20
            if (pos.y - margin < flickable.contentY) {
                autoScrollAnimation.from = flickable.contentY
                autoScrollAnimation.to = Math.max(pos.y - margin, 0)
                autoScrollAnimation.start()
            }
            else if (pos.y + item.height + margin > flickable.contentY + flickable.height) {
                autoScrollAnimation.from = flickable.contentY
                autoScrollAnimation.to = Math.min(pos.y + item.height + margin - flickable.height,
                                                  flickable.contentHeight - flickable.height)
                autoScrollAnimation.start()
            }
        }

        ColumnLayout {
            id: settingsColumn
            // Leave room for the scroll bar when the settings scroll
            width: flickable.width - (flickable.contentHeight > flickable.height ? 12 : 0)
            spacing: SystemProperties.tvMode ? TvTheme.spacingMedium : 10

            Label {
                Layout.fillWidth: true
                Layout.bottomMargin: SystemProperties.tvMode ? TvTheme.spacingSmall : 0
                text: dialog.forApp ?
                          qsTr("Choose the settings this app streams with instead of the settings for %1. The rest of your settings still apply.").arg(dialog.pcName) :
                          qsTr("Choose the settings this PC streams with instead of your global settings. The rest of your settings still apply.")
                color: SystemProperties.tvMode ? TvTheme.textSecondary : Material.foreground
                wrapMode: Text.Wrap
            }

            HostSettingRow {
                forApp: dialog.forApp
                id: resolutionRow
                Layout.fillWidth: true
                title: qsTr("Resolution")
                globalText: dialog.basePrefs.nativeResolution ? qsTr("Native") :
                                qsTr("%1x%2").arg(dialog.basePrefs.width).arg(dialog.basePrefs.height)
                overridden: dialog.resolutionOn
                onResetRequested: dialog.resetGroup("resolution")

                AutoResizingComboBox {
                    id: resolutionComboBox
                    Layout.fillWidth: true
                    textRole: "text"
                    hoverEnabled: !SystemProperties.hoverEffectsDisabled
                    model: ListModel {
                        id: resolutionModel
                    }

                    readonly property bool customSelected: currentIndex >= 0 && currentIndex < count &&
                                                           resolutionModel.get(currentIndex).custom

                    function rebuild() {
                        SystemProperties.refreshDisplays()

                        var choices = [
                            { "text": qsTr("720p"), "w": 1280, "h": 720 },
                            { "text": qsTr("1080p"), "w": 1920, "h": 1080 },
                            { "text": qsTr("1440p"), "w": 2560, "h": 1440 },
                            { "text": qsTr("4K"), "w": 3840, "h": 2160 }
                        ]
                        function addDisplay(prefix, rect) {
                            if (rect.width <= 0 || rect.height <= 0) {
                                return
                            }
                            for (var j = 0; j < choices.length; j++) {
                                if (choices[j].w === rect.width && choices[j].h === rect.height) {
                                    return
                                }
                            }
                            var size = rect.width + "x" + rect.height
                            choices.push({ "text": prefix ? prefix + " (" + size + ")" : size, "w": rect.width, "h": rect.height })
                        }
                        for (var displayIndex = 0; ; displayIndex++) {
                            var screenRect = SystemProperties.getNativeResolution(displayIndex)
                            if (screenRect.width === 0) {
                                break
                            }
                            addDisplay("", screenRect)
                            addDisplay(qsTr("Excluding Notch"), SystemProperties.getSafeAreaResolution(displayIndex))
                        }

                        // Only what the decoder can handle
                        var maxPixels = SystemProperties.maximumResolution.width * SystemProperties.maximumResolution.height
                        choices = choices.filter(function(choice) { return maxPixels <= 0 || choice.w * choice.h <= maxPixels })
                        choices.sort(function(a, b) { return a.w * a.h - b.w * b.h })

                        resolutionModel.clear()

                        // Native follows the stream's display, detected again at launch
                        var display = SystemProperties.getStreamDisplayMode()
                        var hasNative = display.width > 0 && display.height > 0
                        resolutionModel.append({
                            "text": hasNative ? qsTr("Native (%1x%2)").arg(display.width).arg(display.height) : qsTr("Native"),
                            "w": hasNative ? display.width : dialog.resolutionWidth,
                            "h": hasNative ? display.height : dialog.resolutionHeight,
                            "native": true,
                            "custom": false
                        })

                        var selected = dialog.resolutionNative ? 0 : -1
                        for (var i = 0; i < choices.length; i++) {
                            resolutionModel.append({ "text": choices[i].text, "w": choices[i].w, "h": choices[i].h,
                                                     "native": false, "custom": false })
                            if (selected < 0 && choices[i].w === dialog.resolutionWidth && choices[i].h === dialog.resolutionHeight) {
                                selected = resolutionModel.count - 1
                            }
                        }

                        resolutionModel.append({ "text": selected >= 0 ? qsTr("Custom") :
                                                             qsTr("Custom (%1x%2)").arg(dialog.resolutionWidth).arg(dialog.resolutionHeight),
                                                 "w": dialog.resolutionWidth, "h": dialog.resolutionHeight,
                                                 "native": false, "custom": true })
                        currentIndex = selected >= 0 ? selected : resolutionModel.count - 1
                        if (dialog.resolutionNative) {
                            dialog.resolutionWidth = resolutionModel.get(0).w
                            dialog.resolutionHeight = resolutionModel.get(0).h
                        }

                        customWidthField.text = dialog.resolutionWidth
                        customHeightField.text = dialog.resolutionHeight
                        recalculateWidth()
                    }

                    function updateCustomText() {
                        resolutionModel.setProperty(currentIndex, "text",
                                                    qsTr("Custom (%1x%2)").arg(dialog.resolutionWidth).arg(dialog.resolutionHeight))
                    }

                    onActivated: {
                        var choice = resolutionModel.get(currentIndex)
                        dialog.resolutionOn = true
                        dialog.resolutionNative = choice.native
                        if (!choice.custom) {
                            dialog.resolutionWidth = choice.w
                            dialog.resolutionHeight = choice.h
                        }
                        customWidthField.text = dialog.resolutionWidth
                        customHeightField.text = dialog.resolutionHeight
                    }
                }

                // A custom resolution is typed in here
                RowLayout {
                    Layout.fillWidth: true
                    visible: resolutionComboBox.customSelected
                    spacing: 10

                    TextField {
                        id: customWidthField
                        Layout.fillWidth: true
                        maximumLength: 5
                        inputMethodHints: Qt.ImhDigitsOnly
                        validator: IntValidator { bottom: 256; top: 8192 }
                        Accessible.name: qsTr("Custom width")
                        onTextEdited: dialog.resolutionOn = true
                        onTextChanged: {
                            if (acceptableInput && resolutionComboBox.customSelected) {
                                dialog.resolutionWidth = parseInt(text)
                                resolutionComboBox.updateCustomText()
                            }
                        }
                    }

                    Label {
                        text: "x"
                        font.bold: true
                    }

                    TextField {
                        id: customHeightField
                        Layout.fillWidth: true
                        maximumLength: 5
                        inputMethodHints: Qt.ImhDigitsOnly
                        validator: IntValidator { bottom: 256; top: 8192 }
                        Accessible.name: qsTr("Custom height")
                        onTextEdited: dialog.resolutionOn = true
                        onTextChanged: {
                            if (acceptableInput && resolutionComboBox.customSelected) {
                                dialog.resolutionHeight = parseInt(text)
                                resolutionComboBox.updateCustomText()
                            }
                        }
                    }
                }
            }

            HostSettingRow {
                forApp: dialog.forApp
                Layout.fillWidth: true
                title: qsTr("Frame rate")
                globalText: dialog.basePrefs.nativeFps ? qsTr("Native") :
                            dialog.basePrefs.recommendedFps ? qsTr("Recommended") :
                            qsTr("%1 FPS").arg(dialog.basePrefs.fps)
                overridden: dialog.fpsOn
                onResetRequested: dialog.resetGroup("fps")

                AutoResizingComboBox {
                    id: fpsComboBox
                    Layout.fillWidth: true
                    textRole: "text"
                    hoverEnabled: !SystemProperties.hoverEffectsDisabled
                    model: ListModel {
                        id: fpsModel
                    }

                    readonly property bool customSelected: currentIndex >= 0 && currentIndex < count &&
                                                           fpsModel.get(currentIndex).custom

                    function rebuild() {
                        var refreshRates = []
                        for (var displayIndex = 0; ; displayIndex++) {
                            var refreshRate = SystemProperties.getRefreshRate(displayIndex)
                            if (refreshRate === 0) {
                                break
                            }
                            refreshRates.push(refreshRate)
                        }

                        // Native and Recommended follow the stream's display,
                        // detected again at launch. Where VRR can't be
                        // detected, Recommended is named VRR and assumes it.
                        var display = SystemProperties.getStreamDisplayMode()
                        var nativeFps = display.refreshRate
                        var detectable = display.vrrDetectable
                        var vrrDisplay = (detectable ? display.vrr : true) || dialog.effectiveVrr
                        var recommended = nativeFps > 0 ? (vrrDisplay ? StreamingPreferences.getVrrFps(nativeFps) : nativeFps) : 0
                        if (dialog.fpsNative && nativeFps > 0) {
                            dialog.fpsValue = nativeFps
                        }
                        else if (dialog.fpsRecommended && recommended > 0) {
                            dialog.fpsValue = recommended
                        }

                        fpsModel.clear()
                        fpsModel.append({
                            "text": nativeFps > 0 ? qsTr("Native (%1 Hz)").arg(nativeFps) : qsTr("Native"),
                            "fps": nativeFps > 0 ? nativeFps : dialog.fpsValue,
                            "native": true, "recommended": false, "custom": false
                        })
                        fpsModel.append({
                            "text": detectable ?
                                        (recommended > 0 ? qsTr("Recommended (%1 FPS)").arg(recommended) : qsTr("Recommended")) :
                                        (recommended > 0 ? qsTr("VRR (%1 FPS)").arg(recommended) : qsTr("VRR")),
                            "fps": recommended > 0 ? recommended : dialog.fpsValue,
                            "native": false, "recommended": true, "custom": false
                        })

                        var selected = dialog.fpsNative ? 0 : dialog.fpsRecommended ? 1 : -1
                        var hasCustomChoice = false
                        var choices = StreamingPreferences.getFpsChoicesFor(refreshRates, dialog.fpsValue)
                        for (var i = 0; i < choices.length; i++) {
                            var choice = choices[i]
                            var choiceFps = parseInt(choice.video_fps)
                            // A saved rate that isn't one of the choices
                            if (choice.is_custom) {
                                hasCustomChoice = true
                                fpsModel.append({ "text": qsTr("Custom (%1 FPS)").arg(choiceFps), "fps": choiceFps,
                                                  "native": false, "recommended": false, "custom": true })
                                if (selected < 0 && choiceFps === dialog.fpsValue) {
                                    selected = fpsModel.count - 1
                                }
                                continue
                            }
                            // Already listed as the VRR choice
                            if (!detectable && choiceFps === recommended) {
                                if (selected < 0 && choiceFps === dialog.fpsValue) {
                                    selected = 1
                                }
                                continue
                            }

                            fpsModel.append({ "text": qsTr("%1 FPS").arg(choiceFps), "fps": choiceFps, "native": false, "recommended": false, "custom": false })
                            if (selected < 0 && choiceFps === dialog.fpsValue) {
                                selected = fpsModel.count - 1
                            }
                        }

                        if (!hasCustomChoice) {
                            fpsModel.append({ "text": qsTr("Custom"), "fps": dialog.fpsValue,
                                              "native": false, "recommended": false, "custom": true })
                        }
                        currentIndex = selected >= 0 ? selected : fpsModel.count - 1
                        customFpsField.text = dialog.fpsValue
                        recalculateWidth()
                    }

                    onActivated: {
                        var choice = fpsModel.get(currentIndex)
                        dialog.fpsOn = true
                        dialog.fpsNative = choice.native
                        dialog.fpsRecommended = choice.recommended
                        if (!choice.custom) {
                            dialog.fpsValue = choice.fps
                        }
                        customFpsField.text = dialog.fpsValue
                    }
                }

                // A custom frame rate is typed in here
                TextField {
                    id: customFpsField
                    Layout.fillWidth: true
                    visible: fpsComboBox.customSelected
                    maximumLength: 4
                    inputMethodHints: Qt.ImhDigitsOnly
                    validator: IntValidator { bottom: 10; top: 9999 }
                    Accessible.name: qsTr("Custom frame rate")
                    onTextEdited: dialog.fpsOn = true
                    onTextChanged: {
                        if (acceptableInput && fpsComboBox.customSelected) {
                            dialog.fpsValue = parseInt(text)
                            fpsModel.setProperty(fpsComboBox.currentIndex, "text", qsTr("Custom (%1 FPS)").arg(dialog.fpsValue))
                        }
                    }
                }
            }

            HostSettingRow {
                forApp: dialog.forApp
                Layout.fillWidth: true
                objectName: "bitrateRow"
                title: qsTr("Video bitrate")
                globalText: dialog.bitrateFollowsSettings ?
                                (dialog.forApp ? qsTr("Automatic, %1 Mbps for this app's settings") :
                                                 qsTr("Automatic, %1 Mbps for this PC's settings")).arg(dialog.bitrateWithoutOverride / 1000.0) :
                                qsTr("%1 Mbps").arg(dialog.basePrefs.bitrateKbps / 1000.0)
                overridden: dialog.bitrateOn
                onResetRequested: dialog.resetGroup("bitrate")

                Label {
                    Layout.fillWidth: true
                    text: qsTr("%1 Mbps").arg(dialog.bitrateKbps / 1000.0)
                    wrapMode: Text.Wrap
                }

                RowLayout {
                    Layout.fillWidth: true
                    spacing: 10

                    NavigableSlider {
                        id: bitrateSlider
                        objectName: "bitrateSlider"
                        Layout.fillWidth: true
                        hoverEnabled: !SystemProperties.hoverEffectsDisabled
                        stepSize: dialog.effectivePyroWave ? 5000 : 500
                        from: dialog.effectivePyroWave ? 5000 : 500
                        to: dialog.effectivePyroWave ? 3000000 : (dialog.basePrefs.unlockBitrate ? 500000 : 150000)
                        snapMode: "SnapOnRelease"
                        value: dialog.bitrateKbps
                        onMoved: {
                            dialog.bitrateOn = true
                            dialog.bitrateKbps = Math.round(value / stepSize) * stepSize
                        }
                        Accessible.name: qsTr("Video bitrate")
                    }

                    Button {
                        text: qsTr("Use Default (%1 Mbps)").arg(dialog.defaultBitrate() / 1000.0)
                        enabled: dialog.bitrateKbps !== dialog.defaultBitrate()
                        hoverEnabled: !SystemProperties.hoverEffectsDisabled
                        onClicked: {
                            dialog.bitrateOn = true
                            dialog.bitrateKbps = dialog.defaultBitrate()
                        }
                    }
                }
            }

            HostSettingRow {
                forApp: dialog.forApp
                Layout.fillWidth: true
                objectName: "hdrRow"
                title: qsTr("HDR")
                globalText: dialog.onOff(dialog.basePrefs.enableHdr)
                overridden: dialog.hdrOn
                onResetRequested: dialog.resetGroup("hdr")

                CheckBox {
                    objectName: "hdrCheckBox"
                    Layout.fillWidth: true
                    text: qsTr("Enable HDR / 10-bit color")
                    hoverEnabled: !SystemProperties.hoverEffectsDisabled
                    enabled: SystemProperties.supportsHdr
                    checked: dialog.hdrEnabled
                    onToggled: {
                        dialog.hdrOn = true
                        dialog.hdrEnabled = checked
                        checked = Qt.binding(function() { return dialog.hdrEnabled })
                    }
                }

                Label {
                    Layout.fillWidth: true
                    visible: !SystemProperties.supportsHdr
                    text: qsTr("HDR streaming is not supported on this PC.")
                    opacity: 0.7
                    wrapMode: Text.Wrap
                }
            }

            HostSettingRow {
                forApp: dialog.forApp
                Layout.fillWidth: true
                title: qsTr("V-Sync and pacing")
                globalText: dialog.vsyncSummary(dialog.basePrefs.enableVsync, dialog.basePrefs.framePacing,
                                                dialog.basePrefs.enableVrr, dialog.basePrefs.timestampPacing,
                                                dialog.basePrefs.ultraLowLatencyVrr)
                overridden: dialog.vsyncOn
                onResetRequested: dialog.resetGroup("vsync")

                // Gamescope owns V-Sync, and Moonlight has no V-sync source
                // to pace frames by there
                Label {
                    Layout.fillWidth: true
                    visible: SystemProperties.isGamescope
                    text: qsTr("Gamescope controls V-Sync. To allow tearing, use Allow Tearing in Steam's Quick Access menu.")
                    opacity: 0.7
                    wrapMode: Text.Wrap
                }

                CheckBox {
                    Layout.fillWidth: true
                    visible: !SystemProperties.isGamescope
                    text: qsTr("V-Sync")
                    hoverEnabled: !SystemProperties.hoverEffectsDisabled
                    checked: dialog.vsyncEnabled
                    onToggled: {
                        dialog.vsyncOn = true
                        dialog.vsyncEnabled = checked
                        checked = Qt.binding(function() { return dialog.vsyncEnabled })
                    }
                }

                CheckBox {
                    Layout.fillWidth: true
                    visible: !SystemProperties.isGamescope
                    text: qsTr("Frame pacing")
                    hoverEnabled: !SystemProperties.hoverEffectsDisabled
                    // Timestamp pacing replaces it
                    enabled: dialog.vsyncEnabled && !dialog.timestampPacing
                    checked: dialog.vsyncEnabled && dialog.framePacing
                    onToggled: {
                        dialog.vsyncOn = true
                        dialog.framePacing = checked
                        checked = Qt.binding(function() { return dialog.vsyncEnabled && dialog.framePacing })
                    }
                }

                CheckBox {
                    Layout.fillWidth: true
                    text: qsTr("VRR")
                    hoverEnabled: !SystemProperties.hoverEffectsDisabled
                    // VRR and timestamp pacing are mutually exclusive
                    enabled: dialog.effectiveVsync && !dialog.timestampPacing
                    checked: dialog.vrrEnabled && !dialog.timestampPacing
                    onToggled: {
                        dialog.vsyncOn = true
                        dialog.vrrEnabled = checked
                        checked = Qt.binding(function() { return dialog.vrrEnabled && !dialog.timestampPacing })
                    }
                }

                CheckBox {
                    objectName: "ultraLowLatencyCheckBox"
                    Layout.fillWidth: true
                    visible: dialog.effectiveVrr
                    text: qsTr("Ultra Low Latency")
                    hoverEnabled: !SystemProperties.hoverEffectsDisabled
                    checked: dialog.ultraLowLatencyVrr
                    onToggled: {
                        dialog.vsyncOn = true
                        dialog.ultraLowLatencyVrr = checked
                        checked = Qt.binding(function() { return dialog.ultraLowLatencyVrr })
                    }
                }

                CheckBox {
                    Layout.fillWidth: true
                    text: qsTr("Timestamp pacing")
                    hoverEnabled: !SystemProperties.hoverEffectsDisabled
                    checked: dialog.timestampPacing
                    onToggled: {
                        dialog.vsyncOn = true
                        // Turning it on also turns VRR off
                        dialog.timestampPacing = checked
                        if (checked) {
                            dialog.vrrEnabled = false
                        }
                        checked = Qt.binding(function() { return dialog.timestampPacing })
                    }
                }

                TimestampPacingSettings {
                    Layout.fillWidth: true
                    visible: dialog.timestampPacing
                    smoothing: dialog.timestampSmoothing
                    vsyncEnabled: dialog.effectiveVsync
                    onSmoothingEdited: function(value) {
                        dialog.vsyncOn = true
                        dialog.timestampSmoothing = value
                    }
                }

                VrrTimingSettings {
                    Layout.fillWidth: true
                    visible: dialog.effectiveVrr
                    bufferPerMille: dialog.vrrBufferPerMille
                    targetHundredths: dialog.vrrTargetHundredths
                    historySeconds: dialog.vrrHistorySeconds
                    toleranceUs: dialog.vrrToleranceUs
                    onPresetPicked: function(mode) {
                        var preset = StreamingPreferences.getVrrPreset(mode)
                        dialog.vsyncOn = true
                        dialog.vrrLatencyMode = mode
                        dialog.vrrBufferPerMille = preset.bufferPerMille
                        dialog.vrrTargetHundredths = preset.targetHundredths
                        dialog.vrrHistorySeconds = preset.historySeconds
                        dialog.vrrToleranceUs = preset.toleranceUs
                    }
                    // Same limits as the global settings
                    onBufferEdited: function(value) {
                        dialog.vsyncOn = true
                        dialog.vrrBufferPerMille = Math.max(250, Math.min(4000, value))
                    }
                    onTargetEdited: function(value) {
                        dialog.vsyncOn = true
                        dialog.vrrTargetHundredths = Math.max(9000, Math.min(9999, value))
                    }
                    onHistoryEdited: function(value) {
                        dialog.vsyncOn = true
                        dialog.vrrHistorySeconds = Math.max(10, Math.min(300, value))
                    }
                    onToleranceEdited: function(value) {
                        dialog.vsyncOn = true
                        dialog.vrrToleranceUs = Math.round(Math.max(200, Math.min(2000, value)) / 50) * 50
                    }
                }

                CheckBox {
                    Layout.fillWidth: true
                    visible: dialog.effectiveVrr
                    text: qsTr("Reduce judder")
                    hoverEnabled: !SystemProperties.hoverEffectsDisabled
                    checked: dialog.smoothVrrFrameTiming
                    onToggled: {
                        dialog.vsyncOn = true
                        dialog.smoothVrrFrameTiming = checked
                        checked = Qt.binding(function() { return dialog.smoothVrrFrameTiming })
                    }
                }
            }

            HostSettingRow {
                forApp: dialog.forApp
                Layout.fillWidth: true
                objectName: "codecRow"
                title: qsTr("Video codec")
                globalText: dialog.codecNames[dialog.basePrefs.videoCodecConfig] || qsTr("Automatic (Recommended)")
                overridden: dialog.codecOn
                onResetRequested: dialog.resetGroup("codec")

                AutoResizingComboBox {
                    id: codecComboBox
                    objectName: "codecComboBox"
                    Layout.fillWidth: true
                    textRole: "text"
                    hoverEnabled: !SystemProperties.hoverEffectsDisabled
                    model: ListModel {
                        id: codecModel
                    }

                    function select() {
                        if (codecModel.count === 0) {
                            var codecs = [StreamingPreferences.VCC_AUTO, StreamingPreferences.VCC_FORCE_H264,
                                          StreamingPreferences.VCC_FORCE_HEVC, StreamingPreferences.VCC_FORCE_AV1]
                            if (SystemProperties.hasPyroWave) {
                                codecs.push(StreamingPreferences.VCC_FORCE_PYROWAVE)
                            }
                            for (var j = 0; j < codecs.length; j++) {
                                codecModel.append({ "text": dialog.codecNames[codecs[j]], "val": codecs[j] })
                            }
                        }

                        currentIndex = 0
                        for (var i = 0; i < codecModel.count; i++) {
                            if (codecModel.get(i).val === dialog.codecValue) {
                                currentIndex = i
                                break
                            }
                        }
                        recalculateWidth()
                    }

                    onActivated: {
                        dialog.codecOn = true
                        dialog.codecValue = codecModel.get(currentIndex).val
                    }
                }
            }

            HostSettingRow {
                forApp: dialog.forApp
                Layout.fillWidth: true
                title: qsTr("YUV 4:4:4")
                globalText: dialog.onOff(dialog.basePrefs.enableYUV444)
                overridden: dialog.yuv444On
                onResetRequested: dialog.resetGroup("yuv444")

                CheckBox {
                    Layout.fillWidth: true
                    text: qsTr("Enable YUV 4:4:4")
                    hoverEnabled: !SystemProperties.hoverEffectsDisabled
                    checked: dialog.yuv444Enabled
                    onToggled: {
                        dialog.yuv444On = true
                        dialog.yuv444Enabled = checked
                        checked = Qt.binding(function() { return dialog.yuv444Enabled })
                    }
                }
            }
        }
    }
}
