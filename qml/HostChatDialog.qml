// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

// Text chat with whoever is viewing this desktop (VIV-153): "please don't
// touch the mouse, I'm fixing it".  Non-modal so the person at the host can
// keep working; opens on an incoming message or from the "Chat" link next to
// the client count.  A reply goes to every connected viewer.
Dialog {
    id: dialog
    modal: false
    closePolicy: Popup.CloseOnEscape
    padding: 16
    width: Math.min(380, parent ? parent.width - 24 : 380)
    height: Math.min(440, parent ? parent.height - 24 : 440)
    anchors.centerIn: Overlay.overlay

    // Shared with Main.qml so the history survives closing the dialog.
    property ListModel messages
    property bool canSend: App.sharing && App.clientCount > 0

    QtObject {
        id: t
        readonly property color bg:        "#fbfaf7"
        readonly property color text:      "#1a1a1f"
        readonly property color textMuted: "#6f6b60"
        readonly property color border:    "#d8d2c2"
        readonly property color accent:    "#3D6BFA"
        readonly property color green:     "#22a85c"
        readonly property color mineBg:    "#e8eefe"
        readonly property color theirBg:   "#efece3"
    }

    background: Rectangle {
        color: t.bg
        radius: 14
        border.width: 1
        border.color: t.border
    }

    function send() {
        var s = input.text.trim()
        if (s.length === 0) return
        if (App.sendHostChat(s)) {
            messages.append({ mine: true, from: "You", text: s,
                              time: Qt.formatTime(new Date(), "HH:mm") })
            input.text = ""
        } else {
            messages.append({ mine: false, from: "", text: "Nobody is connected. The message was not sent.",
                              time: "" })
        }
    }

    onOpened: input.forceActiveFocus()

    contentItem: ColumnLayout {
        spacing: 10

        RowLayout {
            Layout.fillWidth: true
            Label {
                text: "CHAT WITH VIEWERS"
                color: t.textMuted
                font.pixelSize: 10
                font.bold: true
                font.letterSpacing: 1.2
                Layout.fillWidth: true
            }
            Label {
                text: "✕"
                color: t.textMuted
                font.pixelSize: 14
                MouseArea {
                    anchors.fill: parent
                    anchors.margins: -6
                    cursorShape: Qt.PointingHandCursor
                    onClicked: dialog.close()
                }
            }
        }

        ListView {
            id: list
            Layout.fillWidth: true
            Layout.fillHeight: true
            clip: true
            spacing: 6
            model: dialog.messages
            onCountChanged: Qt.callLater(list.positionViewAtEnd)
            delegate: Item {
                id: row
                width: list.width
                height: bubble.height
                // A system note (empty sender) spans the width, unstyled.
                readonly property bool note: model.from.length === 0
                readonly property real maxW: list.width * 0.85
                Rectangle {
                    id: bubble
                    width: row.note ? list.width
                                    : Math.min(row.maxW, Math.max(header.implicitWidth,
                                                                  msg.implicitWidth) + 20)
                    height: col.implicitHeight + 14
                    x: model.mine ? list.width - width : 0
                    radius: 10
                    color: row.note ? "transparent" : (model.mine ? t.mineBg : t.theirBg)
                    Column {
                        id: col
                        x: 10; y: 7
                        width: bubble.width - 20
                        spacing: 2
                        Label {
                            id: header
                            visible: !row.note
                            text: model.from + "  <font color='#a39e8e'>" + model.time + "</font>"
                            textFormat: Text.StyledText
                            color: model.mine ? t.accent : t.green
                            font.pixelSize: 11
                            font.bold: true
                        }
                        Label {
                            id: msg
                            width: parent.width
                            text: model.text
                            color: row.note ? t.textMuted : t.text
                            font.italic: row.note
                            font.pixelSize: 13
                            wrapMode: Text.Wrap
                        }
                    }
                }
            }
        }

        RowLayout {
            Layout.fillWidth: true
            spacing: 8
            TextField {
                id: input
                Layout.fillWidth: true
                placeholderText: dialog.canSend ? "Message" : "Nobody is connected"
                enabled: dialog.canSend
                maximumLength: 1000
                color: t.text
                font.pixelSize: 13
                background: Rectangle {
                    radius: 8
                    color: "white"
                    border.width: 1
                    border.color: input.activeFocus ? t.accent : t.border
                }
                onAccepted: dialog.send()
            }
            Button {
                text: "Send"
                enabled: dialog.canSend && input.text.trim().length > 0
                onClicked: dialog.send()
                contentItem: Label {
                    text: parent.text
                    color: "white"
                    font.bold: true
                    font.pixelSize: 13
                    horizontalAlignment: Text.AlignHCenter
                    verticalAlignment: Text.AlignVCenter
                }
                background: Rectangle {
                    implicitWidth: 64
                    implicitHeight: 34
                    radius: 8
                    color: parent.enabled ? t.accent : "#c9c3b4"
                }
            }
        }
    }
}
