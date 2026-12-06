// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#pragma once

#include "app/service_link_protocol.h"
#include "host/session/host_session.h"   // host::HostFileEvent

#include <QLocalSocket>
#include <QObject>
#include <QTimer>

#include <functional>

namespace vivora::gui {

// The window's end of the pipe to the Windows service's agent (VIV-195).
// With the service hosting, chat and file transfers with viewers arrive
// here instead of from a HostWorker in this process.  Keeps reconnecting
// while the agent restarts (sign-in, session switch, service restart).
//
// Before trusting the other end it checks that the pipe's server process
// is the service's own executable: any program of this user could create a
// pipe by that name first and pose as the service.
class ServiceLink : public QObject {
    Q_OBJECT
public:
    explicit ServiceLink(QObject* parent = nullptr);

    void start();
    bool connected() const { return verified_; }
    int  viewers() const { return viewers_; }

    // Nothing is sent while disconnected; each returns whether it went out.
    bool sendChat(const QString& text);
    bool sendFile(const QString& path);
    bool cancelFile(uint64_t client_key, uint32_t id, bool incoming);

    std::function<void(const QString& from, const QString& text)> onChat;
    std::function<void(const host::HostFileEvent&)>                onFileEvent;

signals:
    void connectedChanged();
    void viewersChanged();

private:
    void tryConnect();
    void onConnected();
    void onReadyRead();
    void onDisconnected();
    bool serverIsService() const;
    bool send(const svclink::Msg& m);

    QLocalSocket     sock_;
    QTimer           retry_;
    svclink::Decoder dec_;
    bool             verified_ = false;
    int              viewers_  = 0;
    bool             warned_   = false;
};

} // namespace vivora::gui
