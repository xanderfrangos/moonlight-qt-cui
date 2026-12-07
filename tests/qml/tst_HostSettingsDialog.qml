import QtQuick 2.9
import QtQuick.Controls 2.2
import QtTest 1.2
import StreamingPreferences 1.0
import "../../app/gui"

// qmltestrunner -input tests/qml/tst_HostSettingsDialog.qml -import tests/qml/mocks -platform offscreen
Item {
    width: 1000; height: 1400

    // NavigableDialog restores focus through the app's page stack
    Item {
        id: stackView
        property bool focusViewAfterDialog: false
        property Item currentItem: null
    }

    HostSettingsDialog {
        id: dialog
        uuid: "host-1"
        pcName: "Test PC"
    }

    TestCase {
        name: "HostSettingsDialog"
        when: windowShown

        function init() {
            StreamingPreferences.hostOverrides = {}
            StreamingPreferences.enableHdr = false
            StreamingPreferences.bitrateKbps = 20000
            StreamingPreferences.videoCodecConfig = StreamingPreferences.VCC_AUTO
        }

        function cleanup() {
            if (dialog.opened) {
                dialog.reject()
            }
            tryCompare(dialog, "visible", false)
        }

        function openDialog() {
            dialog.open()
            tryCompare(dialog, "opened", true)
        }

        function control(name) { return findChild(dialog.contentItem, name) }

        function test_controls_show_global_settings() {
            openDialog()
            verify(!control("hdrCheckBox").checked)
            compare(control("bitrateSlider").value, 20000)
            verify(!control("hdrRow").resetButton.visible)
            verify(!control("bitrateRow").resetButton.visible)
            verify(!control("codecRow").resetButton.visible)
        }

        function test_changing_a_control_overrides_it() {
            openDialog()
            var hdr = control("hdrCheckBox")
            mouseClick(hdr)
            verify(hdr.checked)
            verify(dialog.hdrOn)
            verify(control("hdrRow").resetButton.visible)
            dialog.accept()
            compare(StreamingPreferences.getHostOverrides("host-1"), { "hdr": { "enabled": true } })
        }

        function test_use_global_setting_returns_to_global_value() {
            StreamingPreferences.setHostOverrides("host-1", { "hdr": { "enabled": true },
                                                              "bitrate": { "kbps": 45000 } })
            openDialog()
            var hdr = control("hdrCheckBox")
            verify(hdr.checked)
            compare(control("bitrateSlider").value, 45000)

            mouseClick(control("hdrRow").resetButton)
            verify(!dialog.hdrOn)
            verify(!hdr.checked, "the check box shows the global setting again")
            verify(!control("hdrRow").resetButton.visible)

            mouseClick(control("bitrateRow").resetButton)
            verify(!dialog.bitrateOn)
            compare(control("bitrateSlider").value, 20000)

            dialog.accept()
            compare(StreamingPreferences.getHostOverrides("host-1"), {})
        }

        function test_reset_after_clicking_keeps_the_check_box_in_step() {
            openDialog()
            var hdr = control("hdrCheckBox")
            // A click replaces the check box's binding
            mouseClick(hdr)
            verify(hdr.checked)
            mouseClick(control("hdrRow").resetButton)
            verify(!hdr.checked)
            StreamingPreferences.enableHdr = true
            dialog.resetGroup("hdr")
            verify(hdr.checked, "the check box still follows the dialog")
        }

        function test_codec_override_and_reset() {
            openDialog()
            var codec = control("codecComboBox")
            codec.currentIndex = 1
            codec.activated(1)
            verify(dialog.codecOn)
            compare(dialog.codecValue, StreamingPreferences.VCC_FORCE_H264)
            mouseClick(control("codecRow").resetButton)
            verify(!dialog.codecOn)
            compare(dialog.codecValue, StreamingPreferences.VCC_AUTO)
            compare(codec.currentIndex, 0)
        }
    }
}
