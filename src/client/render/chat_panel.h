// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#pragma once

#include <QString>
#include <QWidget>

class QQuickView;

namespace vivora {

// Viewer-side text chat (VIV-153), for the "please don't touch the mouse, I'm
// fixing it" kind of message.  One conversation for the host and every
// viewer: the host relays what other viewers write, labelled by device.
//
// A small top-level tool window, like the in-stream menu and for the same
// reason: the Windows stream window is owned by its D3D11 swap chain, so
// child widgets don't draw over it.  Unlike the menu it keeps a normal frame
// so the user can move it off the part of the screen they are working on,
// and it stays open until closed.
//
// The content is qml/ViewerChat.qml (the same ChatView as the host's chat
// window, in the dark palette), embedded through a window container so this
// stays a QWidget: show-without-activating and the placement code need that.
//
// It opens from the in-stream menu, and on its own when a message arrives
// (without taking keyboard focus from the stream).
class ChatPanel : public QWidget {
    Q_OBJECT
public:
    explicit ChatPanel(QWidget* parent = nullptr);

    // Who is on the other end, for the title ("Chat with <peer>").
    void set_peer(const QString& peer);

    // mine = typed here.  Otherwise `from` is empty for the person at the
    // host, or the device name of another viewer the host relayed.
    void add_message(const QString& from, bool mine, const QString& text);
    // A grey line in the history ("Not connected", ...).
    void add_note(const QString& text);

    // Show it beside `anchor` (or centred on the primary screen when there is
    // none).  activate=false leaves keyboard focus where it was.
    void show_near(QWidget* anchor, bool activate);

signals:
    void sendRequested(const QString& text);

private slots:
    void onQmlSend(const QString& text);

private:
    QQuickView* view_   = nullptr;
    bool        placed_ = false;   // positioned once; the user moves it after
};

} // namespace vivora
