import QtQuick 2.9
import QtQuick.Controls 2.2
import QtTest 1.2
import "../../app/gui"

// qmltestrunner -input tests/qml/tst_HostSettingRow.qml -import tests/qml/mocks -platform offscreen
Item {
    width: 600; height: 400

    HostSettingRow {
        id: row
        width: 500
        title: "HDR"
        globalText: "Off"
        // As the settings dialog does: drop the override
        onResetRequested: overridden = false

        CheckBox {
            id: editor
            text: "Enable HDR / 10-bit color"
        }
    }

    SignalSpy {
        id: resets
        target: row
        signalName: "resetRequested"
    }

    TestCase {
        name: "HostSettingRow"
        when: windowShown

        function init() {
            row.forApp = false
            row.overridden = false
            resets.clear()
        }

        function status() { return findChild(row, "hostSettingStatus") }

        function test_follows_global_setting() {
            verify(editor.visible, "the controls show while the global setting is used")
            verify(!row.resetButton.visible, "nothing to reset")
            compare(status().text, "Uses the global setting: Off")
        }

        function test_use_global_setting() {
            row.overridden = true
            verify(row.resetButton.visible)
            compare(row.resetButton.text, "Use global setting")
            compare(row.resetButton.tvHintSelect, "Use global")
            compare(status().text, "Set for this PC. Global setting: Off")

            // From a gamepad or keyboard, focus moves to the setting's
            // control once the button hides
            row.resetButton.forceActiveFocus(Qt.TabFocusReason)
            keyClick(Qt.Key_Space)
            compare(resets.count, 1)
            verify(!row.resetButton.visible)
            verify(editor.activeFocus, "focus stays in the row")
            compare(status().text, "Uses the global setting: Off")
        }

        function test_use_pc_setting() {
            row.forApp = true
            row.overridden = true
            compare(row.resetButton.text, "Use PC setting")
            compare(row.resetButton.tvHintSelect, "Use PC's")
            compare(status().text, "Set for this app. PC setting: Off")
            mouseClick(row.resetButton)
            compare(resets.count, 1)
            compare(status().text, "Uses the PC setting: Off")
        }
    }
}
