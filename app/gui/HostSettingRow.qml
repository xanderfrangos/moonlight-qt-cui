import QtQuick 2.9
import QtQuick.Controls 2.2
import QtQuick.Controls.Material 2.2
import QtQuick.Layouts 1.3

import SystemProperties 1.0
import TvTheme 1.0

// One setting in a PC's or app's settings dialog: its name, the global (or
// the PC's) setting, and controls that always show the value a stream would
// use. Changing a control overrides the setting for this PC (or app), and a
// button then returns it to the global (or PC's) setting. TV mode draws it
// as a card.
Rectangle {
    id: row

    property string title
    // The global setting, or the PC's for an app, in words
    property string globalText
    // Whether this overrides an app's PC instead of the global settings
    property bool forApp: false
    property bool overridden: false
    property alias resetButton: resetButton

    // The setting's controls
    default property alias editors: editorColumn.data

    // Asks the dialog to drop the override and use the global (or PC's)
    // setting again
    signal resetRequested()

    readonly property int padding: SystemProperties.tvMode ? TvTheme.spacingMediumLarge : 0

    // The first control a gamepad or keyboard can reach
    function firstEditor() {
        function search(item) {
            for (var i = 0; i < item.children.length; i++) {
                var child = item.children[i]
                if (!child.visible || !child.enabled) {
                    continue
                }
                if (child.activeFocusOnTab) {
                    return child
                }
                var found = search(child)
                if (found) {
                    return found
                }
            }
            return null
        }
        return search(editorColumn)
    }

    implicitHeight: content.implicitHeight + 2 * padding + (divider.visible ? TvTheme.spacingMedium : 0)
    color: SystemProperties.tvMode ? TvTheme.surface : "transparent"
    radius: TvTheme.cardRadius

    ColumnLayout {
        id: content
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.top: parent.top
        anchors.margins: row.padding
        spacing: SystemProperties.tvMode ? TvTheme.spacingMedium : 8

        ColumnLayout {
            Layout.fillWidth: true
            spacing: SystemProperties.tvMode ? 4 : 2

            Label {
                Layout.fillWidth: true
                text: row.title
                color: SystemProperties.tvMode ? TvTheme.textPrimary : Material.foreground
                font.weight: SystemProperties.tvMode ? Font.DemiBold : Font.Bold
                wrapMode: Text.Wrap
            }

            Label {
                id: globalLabel
                objectName: "hostSettingStatus"
                Layout.fillWidth: true
                text: row.forApp ? (row.overridden ? qsTr("Set for this app. PC setting: %1").arg(row.globalText)
                                                   : qsTr("Uses the PC setting: %1").arg(row.globalText))
                                 : (row.overridden ? qsTr("Set for this PC. Global setting: %1").arg(row.globalText)
                                                   : qsTr("Uses the global setting: %1").arg(row.globalText))
                color: SystemProperties.tvMode ? TvTheme.textSecondary : Material.foreground
                opacity: SystemProperties.tvMode ? 1.0 : 0.7
                font.pointSize: 9
                wrapMode: Text.Wrap

                // A size down from the dialog's text
                Binding {
                    target: globalLabel
                    property: "font.pixelSize"
                    value: TvTheme.dialogBodyFont - 3
                    when: SystemProperties.tvMode
                }
            }
        }

        ColumnLayout {
            id: editorColumn
            Layout.fillWidth: true
            spacing: SystemProperties.tvMode ? TvTheme.spacingSmall : 4
        }

        Button {
            id: resetButton
            objectName: "hostSettingReset"
            visible: row.overridden
            text: row.forApp ? qsTr("Use PC setting") : qsTr("Use global setting")
            hoverEnabled: !SystemProperties.hoverEffectsDisabled

            // What the gamepad's select button does here
            readonly property string tvHintSelect: row.forApp ? qsTr("Use PC's") : qsTr("Use global")

            Accessible.name: row.forApp ? qsTr("Use the PC's %1 setting for this app").arg(row.title)
                                        : qsTr("Use the global %1 setting for this PC").arg(row.title)

            onClicked: {
                // This button hides itself, so keep focus in the row
                var hadFocus = activeFocus
                row.resetRequested()
                if (hadFocus) {
                    var editor = row.firstEditor()
                    if (editor) {
                        editor.forceActiveFocus(Qt.TabFocusReason)
                    }
                }
            }
        }
    }

    // Desktop mode separates the settings with a line
    Rectangle {
        id: divider
        visible: !SystemProperties.tvMode
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.bottom: parent.bottom
        height: 1
        color: Material.foreground
        opacity: 0.12
    }
}
