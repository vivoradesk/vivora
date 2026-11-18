// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

// Text chat with whoever is viewing this desktop (VIV-153): "please don't
// touch the mouse, I'm fixing it".  A window of its own, not a dialog inside
// the main window: the person at the host can move it aside and keep working,
// and it opens on an incoming message without bringing the main window up
// from the tray.  A reply goes to every connected viewer.
Window {
    id: win
    title: "Chat with viewers"
    width: 380
    height: 460
    minimumWidth: 300
    minimumHeight: 320
    color: t.bg
    // Not transient for the main window: an owned window is hidden and
    // minimised along with its owner, and the main window often lives in
    // the tray while a host is being viewed.
    transientParent: null

    // Shared with Main.qml so the history survives closing the window.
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
        readonly property color select:    "#b9cbfd"
    }

    // activate: the user asked for the window (the "Chat" link).  An
    // incoming message only shows and raises it, so keystrokes the person is
    // typing elsewhere do not land in the chat box.
    function open(activate) {
        if (win.visibility === Window.Minimized) win.showNormal()
        else win.show()
        win.raise()
        if (activate) {
            win.requestActivate()
            input.forceActiveFocus()
        }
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

    Shortcut {
        sequence: StandardKey.Cancel
        onActivated: win.close()
    }

    // Right-click menu shared by every message and the input box.
    Menu {
        id: editMenu
        property var target: null
        readonly property bool onInput: target === input
        padding: 6
        background: Rectangle {
            implicitWidth: 150
            color: "#f6f3ec"
            radius: 11
            border.color: "#dcd6c5"
            border.width: 1
        }
        MenuItem {
            text: "Cut"
            visible: editMenu.onInput
            height: visible ? implicitHeight : 0
            enabled: editMenu.onInput && input.selectedText.length > 0
            onTriggered: input.cut()
        }
        MenuItem {
            text: "Copy"
            enabled: !!editMenu.target && editMenu.target.selectedText.length > 0
            onTriggered: editMenu.target.copy()
        }
        MenuItem {
            text: "Paste"
            visible: editMenu.onInput
            height: visible ? implicitHeight : 0
            enabled: editMenu.onInput && input.canPaste
            onTriggered: input.paste()
        }
        MenuItem {
            text: "Select all"
            enabled: !!editMenu.target
            onTriggered: editMenu.target.selectAll()
        }
    }

    ColumnLayout {
        anchors.fill: parent
        anchors.margins: 16
        spacing: 10

        Label {
            text: "CHAT WITH VIEWERS"
            color: t.textMuted
            font.pixelSize: 10
            font.bold: true
            font.letterSpacing: 1.2
            Layout.fillWidth: true
        }

        ListView {
            id: list
            Layout.fillWidth: true
            Layout.fillHeight: true
            clip: true
            spacing: 6
            model: win.messages
            onCountChanged: Qt.callLater(list.positionViewAtEnd)
            ScrollBar.vertical: ScrollBar { policy: ScrollBar.AsNeeded }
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
                        Row {
                            id: header
                            visible: !row.note
                            spacing: 8
                            // The sender is a device name a viewer chose:
                            // plain text, never markup.
                            Label {
                                text: model.from
                                textFormat: Text.PlainText
                                color: model.mine ? t.accent : t.green
                                font.pixelSize: 11
                                font.bold: true
                            }
                            Label {
                                text: model.time
                                color: "#a39e8e"
                                font.pixelSize: 11
                                font.bold: true
                            }
                        }
                        // Selectable so a message (a path, a command) can be
                        // copied: drag to select, then Ctrl+C or right-click.
                        TextEdit {
                            id: msg
                            width: parent.width
                            text: model.text
                            textFormat: TextEdit.PlainText
                            readOnly: true
                            selectByMouse: true
                            selectionColor: t.select
                            selectedTextColor: t.text
                            color: row.note ? t.textMuted : t.text
                            font.italic: row.note
                            font.pixelSize: 13
                            wrapMode: TextEdit.Wrap
                            MouseArea {
                                anchors.fill: parent
                                acceptedButtons: Qt.RightButton
                                cursorShape: Qt.IBeamCursor
                                onClicked: { editMenu.target = msg; editMenu.popup() }
                            }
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
                placeholderText: win.canSend ? "Message" : "Nobody is connected"
                enabled: win.canSend
                maximumLength: 1000
                selectByMouse: true
                color: t.text
                font.pixelSize: 13
                background: Rectangle {
                    radius: 8
                    color: "white"
                    border.width: 1
                    border.color: input.activeFocus ? t.accent : t.border
                }
                onAccepted: win.send()
                MouseArea {
                    anchors.fill: parent
                    acceptedButtons: Qt.RightButton
                    cursorShape: Qt.IBeamCursor
                    onClicked: { input.forceActiveFocus(); editMenu.target = input; editMenu.popup() }
                }
            }
            Button {
                text: "Send"
                enabled: win.canSend && input.text.trim().length > 0
                onClicked: win.send()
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
