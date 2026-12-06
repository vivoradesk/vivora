// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

// The chat itself (VIV-153), shared by the host's chat window (light, like
// the app) and the viewer's (dark, like the in-stream menu), so both sides
// look and behave the same: bubbles, sender names, selectable text and a
// Cut/Copy/Paste menu.
//
// Each row of `messages`: { mine, from, text, time }.  An empty `from` makes
// a grey system note across the width.  The owner decides what a send does:
// on sendRequested it delivers the text and calls clearInput() if it went.
Item {
    id: view

    property ListModel messages
    property bool   dark: false
    property bool   canSend: true
    property string heading: ""
    property string placeholder: canSend ? "Message" : "Nobody is connected"

    signal sendRequested(string text)

    function focusInput() { input.forceActiveFocus() }
    function clearInput()  { input.text = "" }

    QtObject {
        id: t
        readonly property color bg:        view.dark ? "#1c1e22" : "#fbfaf7"
        readonly property color text:      view.dark ? "#e6e8ec" : "#1a1a1f"
        readonly property color textMuted: view.dark ? "#8a909a" : "#6f6b60"
        readonly property color time:      view.dark ? "#6f757f" : "#a39e8e"
        readonly property color border:    view.dark ? "#33363d" : "#d8d2c2"
        readonly property color accent:    view.dark ? "#4a8cff" : "#3D6BFA"
        readonly property color accentHover: view.dark ? "#5b98ff" : "#5580fb"
        readonly property color fieldBg:   view.dark ? "#15171a" : "white"
        readonly property color mineBg:    view.dark ? "#22355a" : "#e8eefe"
        readonly property color theirBg:   view.dark ? "#2a2d33" : "#efece3"
        readonly property color mineName:  view.dark ? "#7fb0ff" : "#3D6BFA"
        readonly property color select:    view.dark ? "#34507f" : "#b9cbfd"
        readonly property color disabled:  view.dark ? "#2c2f35" : "#c9c3b4"
        readonly property color menuBg:    view.dark ? "#25282d" : "#f6f3ec"
        // Sender names in a group chat: a stable colour per name.
        readonly property var names: view.dark
            ? ["#3ddc84", "#f0a35e", "#c58af9", "#4fc3f7", "#f48fb1", "#d4c24a"]
            : ["#22a85c", "#c46a12", "#8a4fd8", "#1f8fc4", "#c43d78", "#8f7d0f"]
    }

    function nameColor(name) {
        var h = 0
        for (var i = 0; i < name.length; ++i) h = (h * 31 + name.charCodeAt(i)) % 9973
        return t.names[h % t.names.length]
    }

    function submit() {
        var s = input.text.trim()
        if (s.length > 0) view.sendRequested(s)
    }

    // Right-click menu shared by every message and the input box.
    Menu {
        id: editMenu
        property var target: null
        readonly property bool onInput: target === input
        padding: 6
        background: Rectangle {
            implicitWidth: 150
            color: t.menuBg
            radius: 10
            border.color: t.border
            border.width: 1
        }
        component EditItem: MenuItem {
            id: ei
            implicitHeight: visible ? 30 : 0
            height: implicitHeight
            contentItem: Label {
                text: ei.text
                color: ei.enabled ? t.text : t.textMuted
                font.pixelSize: 13
                leftPadding: 6
                verticalAlignment: Text.AlignVCenter
            }
            background: Rectangle {
                radius: 6
                color: ei.highlighted ? (view.dark ? "#33373e" : "#ebe6da") : "transparent"
            }
        }
        EditItem {
            text: "Cut"
            visible: editMenu.onInput
            enabled: editMenu.onInput && input.selectedText.length > 0
            onTriggered: input.cut()
        }
        EditItem {
            text: "Copy"
            enabled: !!editMenu.target && editMenu.target.selectedText.length > 0
            onTriggered: editMenu.target.copy()
        }
        EditItem {
            text: "Paste"
            visible: editMenu.onInput
            enabled: editMenu.onInput && input.canPaste
            onTriggered: input.paste()
        }
        EditItem {
            text: "Select all"
            enabled: !!editMenu.target
            onTriggered: editMenu.target.selectAll()
        }
    }

    Rectangle { anchors.fill: parent; color: t.bg }

    ColumnLayout {
        anchors.fill: parent
        anchors.margins: 16
        spacing: 10

        Label {
            visible: view.heading.length > 0
            text: view.heading
            textFormat: Text.PlainText
            color: t.textMuted
            font.pixelSize: 10
            font.bold: true
            font.letterSpacing: 1.2
            elide: Text.ElideRight
            Layout.fillWidth: true
        }

        ListView {
            id: list
            Layout.fillWidth: true
            Layout.fillHeight: true
            clip: true
            spacing: 6
            model: view.messages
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
                            // The sender is a device name someone chose:
                            // plain text, never markup.
                            Label {
                                text: model.from
                                textFormat: Text.PlainText
                                color: model.mine ? t.mineName : view.nameColor(model.from)
                                font.pixelSize: 11
                                font.bold: true
                            }
                            Label {
                                text: model.time
                                color: t.time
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
                placeholderText: view.placeholder
                placeholderTextColor: t.textMuted
                enabled: view.canSend
                maximumLength: 1000
                selectByMouse: true
                selectionColor: t.select
                selectedTextColor: t.text
                color: t.text
                font.pixelSize: 13
                background: Rectangle {
                    implicitHeight: 34
                    radius: 8
                    color: t.fieldBg
                    border.width: 1
                    border.color: input.activeFocus ? t.accent : t.border
                }
                onAccepted: view.submit()
                MouseArea {
                    anchors.fill: parent
                    acceptedButtons: Qt.RightButton
                    cursorShape: Qt.IBeamCursor
                    onClicked: { input.forceActiveFocus(); editMenu.target = input; editMenu.popup() }
                }
            }
            Button {
                id: sendBtn
                text: "Send"
                enabled: view.canSend && input.text.trim().length > 0
                onClicked: view.submit()
                contentItem: Label {
                    text: sendBtn.text
                    color: sendBtn.enabled ? "white" : t.textMuted
                    font.bold: true
                    font.pixelSize: 13
                    horizontalAlignment: Text.AlignHCenter
                    verticalAlignment: Text.AlignVCenter
                }
                background: Rectangle {
                    implicitWidth: 64
                    implicitHeight: 34
                    radius: 8
                    color: !sendBtn.enabled ? t.disabled
                         : sendBtn.hovered  ? t.accentHover : t.accent
                }
            }
        }
    }
}
