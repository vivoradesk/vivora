// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#include "app/gui/wake_readiness.h"



#include <QProcess>
#include <QThread>
#include <QVariantMap>

namespace vivora::gui {

WakeReadiness::WakeReadiness(QObject* parent) : QObject(parent) {}

void WakeReadiness::setRelayState(bool signedIn, bool pro, bool relayOnline) {
    if (signedIn == signedIn_ && pro == pro_ && relayOnline == relayOnline_) return;
    signedIn_ = signedIn;
    pro_ = pro;
    relayOnline_ = relayOnline;
    if (checked_) emit changed();
}

QVariantList WakeReadiness::items() const {
    QVariantList out;
    auto add = [&out](const WakeCheckItem& i) {
        QVariantMap m;
        m["title"]  = i.title;
        m["state"]  = static_cast<int>(i.state);
        m["detail"] = i.detail;
        out << m;
    };
    for (const WakeCheckItem& i : report_.items) add(i);
    if (!checked_) return out;

    // Who can send the packet when this machine sleeps.
    WakeCheckItem relay;
    relay.title = QStringLiteral("Someone to send the wake-up");
    if (!signedIn_) {
        relay.state = WakeCheckItem::Info;
        relay.detail = QStringLiteral("A phone or computer on this network can wake it. Sign in to wake it "
                                      "through your account from anywhere.");
    } else if (relayOnline_ && pro_) {
        relay.state = WakeCheckItem::Ok;
        relay.detail = QStringLiteral("Another of your devices is online on this network, so it can be "
                                      "woken from anywhere.");
    } else if (!pro_) {
        relay.state = WakeCheckItem::Info;
        relay.detail = QStringLiteral("Your phone wakes it when it is on the same Wi-Fi. Waking it from "
                                      "anywhere is part of Vivora Pro.");
    } else {
        relay.state = WakeCheckItem::Warn;
        relay.detail = QStringLiteral("No other device of yours is online on this network. Your phone "
                                      "wakes it on the same Wi-Fi; to wake it from anywhere, keep another "
                                      "computer with Vivora on in this network.");
    }
    add(relay);

    WakeCheckItem bios;
    bios.title = QStringLiteral("BIOS / UEFI");
    bios.state = WakeCheckItem::Info;
    bios.detail = QStringLiteral("Can't be checked from here. If it still doesn't wake, look for "
                                 "\"Wake on LAN\" or \"Power on by PCI-E\" in the BIOS setup.");
    add(bios);
    return out;
}

void WakeReadiness::check() {
    if (busy_) return;
    busy_ = true;
    emit changed();
    proc_ = new QProcess(this);
    connect(proc_, &QProcess::finished, this, [this](int code, QProcess::ExitStatus) {
        const QByteArray out = proc_->readAllStandardOutput();
        proc_->deleteLater();
        proc_ = nullptr;
        finish(out, code);
    });
    connect(proc_, &QProcess::errorOccurred, this, [this](QProcess::ProcessError e) {
        if (e != QProcess::FailedToStart || !proc_) return;
        proc_->deleteLater();
        proc_ = nullptr;
        finish({}, -1);
    });
    proc_->start(wake_platform::program(), wake_platform::arguments());
}

void WakeReadiness::finish(const QByteArray& out, int exitCode) {
    report_ = wake_platform::parse(out, exitCode);
    busy_ = false;
    checked_ = true;
    emit changed();
}

void WakeReadiness::fix() {
    if (busy_ || !report_.canFix) return;
    busy_ = true;
    emit changed();
    // The fix waits for an elevated helper; keep the UI responsive.
    QThread* t = QThread::create([] { return wake_platform::fix(); });
    connect(t, &QThread::finished, this, [this, t] {
        t->deleteLater();
        busy_ = false;
        check();   // show what actually changed
    });
    t->start();
}

} // namespace vivora::gui
