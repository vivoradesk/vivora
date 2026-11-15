// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

// First-run question for opt-in crash reporting (VIV-155).  Asked once; the
// answer can be changed in Settings > Security.  Nothing is installed or sent
// unless the user picks "Send crash reports".  Says plainly what a report
// contains and where it goes, because the people answering are often admins
// deciding for a whole fleet.
Dialog {
    id: dialog
    modal: true
    closePolicy: Popup.NoAutoClose
    padding: 20
    width: 440
    anchors.centerIn: Overlay.overlay

    // Host the reports go to (App.crash.endpointHost).
    property string endpointHost: ""

    signal answered(bool send)

    QtObject {
        id: t
        readonly property color bg:        "#fbfaf7"
        readonly property color text:      "#1a1a1f"
        readonly property color textMuted: "#6f6b60"
        readonly property color border:    "#d8d2c2"
        readonly property color accent:    "#3D6BFA"
        readonly property color infoBg:    "#e7edfe"
        readonly property color boxBg:     "#efece3"
    }

    background: Rectangle {
        color: t.bg
        radius: 14
        border.color: t.border
        border.width: 1
    }
    header: Item { implicitHeight: 0 }

    contentItem: ColumnLayout {
        spacing: 14

        RowLayout {
            Layout.fillWidth: true
            spacing: 11
            Rectangle {
                Layout.preferredWidth: 38
                Layout.preferredHeight: 38
                radius: 19
                color: t.infoBg
                Label {
                    anchors.centerIn: parent
                    text: "🛠"
                    font.pixelSize: 18
                }
            }
            ColumnLayout {
                Layout.fillWidth: true
                spacing: 1
                Label {
                    text: "CRASH REPORTS"
                    color: t.accent
                    font.pixelSize: 10
                    font.bold: true
                    font.letterSpacing: 1.2
                }
                Label {
                    text: "Send a report if Vivora crashes?"
                    color: t.text
                    font.pixelSize: 14
                    font.bold: true
                    wrapMode: Text.WordWrap
                    Layout.fillWidth: true
                }
            }
        }

        Label {
            text: "Most crashes never get reported, so we never get to fix them. "
                + "With this on, Vivora sends a report the next time it starts after a crash."
            color: t.textMuted
            font.pixelSize: 12
            lineHeight: 1.25
            wrapMode: Text.WordWrap
            Layout.fillWidth: true
        }

        Rectangle {
            Layout.fillWidth: true
            radius: 9
            color: t.boxBg
            implicitHeight: box.implicitHeight + 20
            ColumnLayout {
                id: box
                x: 12; y: 10
                width: parent.width - 24
                spacing: 6
                Label {
                    Layout.fillWidth: true
                    wrapMode: Text.WordWrap
                    color: t.text
                    font.pixelSize: 12
                    textFormat: Text.StyledText
                    text: "<b>A report contains</b> where in the program the crash happened "
                        + "(the call stack and processor state), the Vivora version, "
                        + "the operating system, and the GPU and video encoder in use."
                }
                Label {
                    Layout.fillWidth: true
                    wrapMode: Text.WordWrap
                    color: t.text
                    font.pixelSize: 12
                    textFormat: Text.StyledText
                    text: "<b>It leaves out</b> peer codes, IP addresses, keys, "
                        + "clipboard, files and anything on your screen. No usage "
                        + "statistics are sent, crash or not."
                }
                Label {
                    Layout.fillWidth: true
                    visible: dialog.endpointHost.length > 0
                    wrapMode: Text.WrapAnywhere
                    color: t.textMuted
                    font.pixelSize: 11
                    text: "Reports go to " + dialog.endpointHost
                }
            }
        }

        Label {
            text: "You can change this any time in Settings → Security."
            color: t.textMuted
            font.pixelSize: 11
            wrapMode: Text.WordWrap
            Layout.fillWidth: true
        }

        RowLayout {
            Layout.fillWidth: true
            Layout.topMargin: 2
            spacing: 9
            ConsentButton {
                label: "Don't send"
                Layout.preferredWidth: 130
                onClicked: dialog.answered(false)
            }
            ConsentButton {
                label: "Send crash reports"
                primary: true
                Layout.fillWidth: true
                onClicked: dialog.answered(true)
            }
        }
    }

    // Flat themed button (same look as the permission dialog's).
    component ConsentButton: Rectangle {
        property string label: ""
        property bool   primary: false
        signal clicked
        Layout.preferredHeight: 40
        radius: 8
        color: primary
               ? (hover.containsMouse ? "#2a2a32" : "#1a1a1f")
               : (hover.containsMouse ? "#efe9dc" : t.bg)
        border.color: primary ? "transparent" : t.border
        border.width: 1
        Label {
            anchors.centerIn: parent
            text: label
            color: primary ? "#ffffff" : t.text
            font.pixelSize: 13
            font.bold: primary
        }
        MouseArea {
            id: hover
            anchors.fill: parent
            hoverEnabled: true
            cursorShape: Qt.PointingHandCursor
            onClicked: parent.clicked()
        }
    }
}
