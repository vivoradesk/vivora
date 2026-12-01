// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

import QtQuick

// The viewer's chat (VIV-153), loaded by ChatPanel (chat_panel.cpp) into its
// own small window over the stream.  Dark, like the in-stream menu; the same
// ChatView as the host's window underneath.
//
// ChatPanel drives it through these functions and listens to the signals; it
// has no access to the app's QML context.
Rectangle {
    id: root
    color: "#1c1e22"
    implicitWidth: 360
    implicitHeight: 420

    signal sendRequested(string text)
    signal closeRequested()

    // from: "" for this viewer's own message (mine), else the sender's label.
    function addMessage(from, mine, text) {
        history.append({ mine: mine, from: mine ? "You" : from, text: text,
                          time: Qt.formatTime(new Date(), "HH:mm") })
    }
    function addNote(text) {
        history.append({ mine: false, from: "", text: text, time: "" })
    }
    function clearInput() { chat.clearInput() }
    function focusInput() { chat.focusInput() }

    ListModel { id: history }

    Shortcut {
        sequence: StandardKey.Cancel
        onActivated: root.closeRequested()
    }

    ChatView {
        id: chat
        anchors.fill: parent
        dark: true
        messages: history
        onSendRequested: (text) => root.sendRequested(text)
    }
}
