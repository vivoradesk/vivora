// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import QtQuick.Window

// VIV-169: this computer's code as a QR code for the Vivora phone app.  The
// code is a vivora://connect link carrying the public key too, so a phone
// that scans it pins this computer straight away instead of asking the user
// to compare a fingerprint.  The phone's own camera app opens the link too.
//
// The caller sets code (+ keyHex when it has one) and open()s the dialog.
Dialog {
    id: dialog
    modal: true
    closePolicy: Popup.CloseOnEscape | Popup.CloseOnPressOutside
    padding: 20
    width: 340
    anchors.centerIn: Overlay.overlay

    property string code: ""
    property string keyHex: ""
    readonly property string link: App.connectLink(code, keyHex)

    QtObject {
        id: t
        readonly property color bg:        "#fbfaf7"
        readonly property color text:      "#1a1a1f"
        readonly property color textMuted: "#6f6b60"
        readonly property color border:    "#d8d2c2"
        readonly property string mono:     App.monoFont
    }

    background: Rectangle {
        color: t.bg
        radius: 14
        border.color: t.border
        border.width: 1
    }
    header: Item { implicitHeight: 0 }

    contentItem: ColumnLayout {
        spacing: 12

        Label {
            text: "CONNECT FROM A PHONE"
            color: t.textMuted
            font.pixelSize: 10
            font.bold: true
            font.letterSpacing: 1.2
        }
        Label {
            text: "Scan this with the Vivora app, or with the phone's camera."
            color: t.text
            font.pixelSize: 13
            wrapMode: Text.WordWrap
            Layout.fillWidth: true
        }

        // White under the code whatever the theme: scanners want dark on light.
        Rectangle {
            Layout.alignment: Qt.AlignHCenter
            Layout.preferredWidth: 236
            Layout.preferredHeight: 236
            color: "white"
            radius: 8
            border.color: t.border
            border.width: 1
            Image {
                id: qr
                anchors.centerIn: parent
                width: 224
                height: 224
                smooth: false
                cache: false
                sourceSize.width: Math.round(width * Screen.devicePixelRatio)
                sourceSize.height: Math.round(height * Screen.devicePixelRatio)
                source: dialog.link.length > 0 ? "image://qr/" + encodeURIComponent(dialog.link) : ""
            }
        }

        Label {
            text: dialog.code
            color: t.text
            font.family: t.mono
            font.pixelSize: 16
            font.bold: true
            Layout.alignment: Qt.AlignHCenter
        }

        Rectangle {
            Layout.fillWidth: true
            Layout.preferredHeight: 40
            Layout.topMargin: 2
            radius: 8
            color: closeHover.containsMouse ? "#efe9dc" : t.bg
            border.color: t.border
            border.width: 1
            Label {
                anchors.centerIn: parent
                text: "Done"
                color: t.text
                font.pixelSize: 13
            }
            MouseArea {
                id: closeHover
                anchors.fill: parent
                hoverEnabled: true
                cursorShape: Qt.PointingHandCursor
                onClicked: dialog.close()
            }
        }
    }
}
