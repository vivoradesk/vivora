// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#pragma once

#include <QObject>
#include <QString>
#include <QVariantList>
#include <QVector>

class QProcess;

namespace vivora::gui {

// One line of the Wake-on-LAN readiness check (VIV-207).
struct WakeCheckItem {
    enum State { Ok = 0, Warn = 1, Bad = 2, Info = 3 };
    QString title;
    State   state = Info;
    QString detail;
};

// What the platform backend reports (wake_readiness_{win,posix}.cpp).
struct WakePlatformReport {
    QVector<WakeCheckItem> items;
    bool    canFix = false;   // fix() can turn the missing settings on
    QString fixLabel;         // e.g. "Turn on Wake-on-LAN"
};

namespace wake_platform {
// The probe to run without privileges, and how to read its output.
QString program();
QStringList arguments();
WakePlatformReport parse(const QByteArray& output, int exitCode);
// Turn Wake-on-LAN on for the wired cards (elevated where the OS needs it).
// Blocks until done; false if refused or impossible here.
bool fix();
} // namespace wake_platform

// "Settings → Wake-on-LAN": checks whether this machine can be woken over the
// network and, where the OS allows, fixes it in one click.  BIOS/UEFI
// settings cannot be read from the OS, so the last line always says so.
class WakeReadiness : public QObject {
    Q_OBJECT
    Q_PROPERTY(bool busy READ busy NOTIFY changed)
    Q_PROPERTY(QVariantList items READ items NOTIFY changed)
    Q_PROPERTY(bool canFix READ canFix NOTIFY changed)
    Q_PROPERTY(QString fixLabel READ fixLabel NOTIFY changed)
    Q_PROPERTY(bool checked READ checked NOTIFY changed)

public:
    explicit WakeReadiness(QObject* parent = nullptr);

    bool busy() const { return busy_; }
    QVariantList items() const;
    bool canFix() const { return report_.canFix; }
    QString fixLabel() const { return report_.fixLabel; }
    bool checked() const { return checked_; }

    // Whether another device of the account could relay a wake from outside
    // this network (fed by AppController from the device list).
    void setRelayState(bool signedIn, bool pro, bool relayOnline);

    Q_INVOKABLE void check();
    Q_INVOKABLE void fix();

signals:
    void changed();

private:
    void finish(const QByteArray& out, int exitCode);

    QProcess*          proc_ = nullptr;
    bool               busy_ = false;
    bool               checked_ = false;
    WakePlatformReport report_;
    bool signedIn_ = false, pro_ = false, relayOnline_ = false;
};

} // namespace vivora::gui
