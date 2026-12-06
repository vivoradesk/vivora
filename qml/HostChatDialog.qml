// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

import QtQuick
import QtQuick.Controls

// Text chat with whoever is viewing this desktop (VIV-153): "please don't
// touch the mouse, I'm fixing it".  One conversation for everybody: what a
// viewer writes reaches the other viewers too, and a reply reaches them all.
//
// A window of its own, not a dialog inside the main window: the person at the
// host can move it aside and keep working, and it opens on an incoming
// message without bringing the main window up from the tray.
Window {
    id: win
    title: "Chat with viewers"
    width: 380
    height: 460
    minimumWidth: 300
    minimumHeight: 320
    color: "#fbfaf7"
    // Not transient for the main window: an owned window is hidden and
    // minimised along with its owner, and the main window often lives in
    // the tray while a host is being viewed.
    transientParent: null

    // Shared with Main.qml so the history survives closing the window.
    property ListModel messages

    // activate: the user asked for the window (the "Chat" link).  An
    // incoming message only shows and raises it, so keystrokes the person is
    // typing elsewhere do not land in the chat box.
    function open(activate) {
        if (win.visibility === Window.Minimized) win.showNormal()
        else win.show()
        win.raise()
        if (activate) {
            win.requestActivate()
            chat.focusInput()
        }
    }

    Shortcut {
        sequence: StandardKey.Cancel
        onActivated: win.close()
    }

    ChatView {
        id: chat
        anchors.fill: parent
        messages: win.messages
        heading: App.clientCount > 1 ? "CHAT WITH " + App.clientCount + " VIEWERS"
                                     : "CHAT WITH VIEWERS"
        canSend: (App.sharing || App.serviceLinked) && App.clientCount > 0
        onSendRequested: (text) => {
            if (App.sendHostChat(text)) {
                win.messages.append({ mine: true, from: "You", text: text,
                                      time: Qt.formatTime(new Date(), "HH:mm") })
                chat.clearInput()
            } else {
                win.messages.append({ mine: false, from: "",
                                      text: "Nobody is connected. The message was not sent.",
                                      time: "" })
            }
        }
    }
}
