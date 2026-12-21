// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

// Wake-on-LAN readiness on Linux and macOS (VIV-207).  Both only report and
// show the command that fixes it: changing these settings needs root, and a
// desktop app asking for a root password is worse than a copyable line.

#include "app/gui/wake_readiness.h"

#include <QRegularExpression>
#include <QStringList>

namespace vivora::gui::wake_platform {

#if defined(__APPLE__)

QString program() { return QStringLiteral("/usr/bin/pmset"); }
QStringList arguments() { return {QStringLiteral("-g")}; }

WakePlatformReport parse(const QByteArray& output, int exitCode) {
    WakePlatformReport r;
    const QRegularExpressionMatch m =
        QRegularExpression(QStringLiteral(R"(^\s*womp\s+(\d))"), QRegularExpression::MultilineOption)
            .match(QString::fromUtf8(output));
    if (exitCode != 0 || !m.hasMatch()) {
        r.items.push_back({QStringLiteral("Wake for network access"), WakeCheckItem::Warn,
                           QStringLiteral("This Mac doesn't report the setting.")});
    } else if (m.captured(1) == QLatin1String("1")) {
        r.items.push_back({QStringLiteral("Wake for network access"), WakeCheckItem::Ok,
                           QStringLiteral("On.")});
    } else {
        r.items.push_back({QStringLiteral("Wake for network access"), WakeCheckItem::Bad,
                           QStringLiteral("Off. Turn it on in System Settings → Battery (or Energy) → "
                                          "Options, or run: sudo pmset -a womp 1")});
    }
    return r;
}

#else   // Linux

// One line per physical card: "<name> <wifi|wired> <sysfs wakeup> <ethtool Wake-on or ->".
QString program() { return QStringLiteral("/bin/sh"); }
QStringList arguments() {
    return {QStringLiteral("-c"), QStringLiteral(
        "E=$(command -v ethtool || ls /usr/sbin/ethtool /sbin/ethtool 2>/dev/null | head -n1); "
        "for i in /sys/class/net/*; do [ -e \"$i/device\" ] || continue; n=${i##*/}; "
        "[ -e \"$i/wireless\" ] && k=wifi || k=wired; "
        "w=$(cat \"$i/device/power/wakeup\" 2>/dev/null || echo -); "
        "o=-; [ -n \"$E\" ] && o=$(\"$E\" \"$n\" 2>/dev/null | sed -n 's/^[[:space:]]*Wake-on: *//p'); "
        "echo \"$n $k ${w:--} ${o:--}\"; done")};
}

WakePlatformReport parse(const QByteArray& output, int exitCode) {
    WakePlatformReport r;
    bool anyWired = false, anyWifi = false;
    const QStringList lines = QString::fromUtf8(output).split('\n', Qt::SkipEmptyParts);
    for (const QString& line : lines) {
        const QStringList f = line.split(' ', Qt::SkipEmptyParts);
        if (f.size() < 4) continue;
        if (f[1] == QLatin1String("wifi")) { anyWifi = true; continue; }
        anyWired = true;
        const QString& dev = f[0];
        const QString& wakeup = f[2];
        const QString& wol = f[3];
        WakeCheckItem i;
        i.title = dev;
        const QString cmd = QStringLiteral("sudo ethtool -s %1 wol g").arg(dev);
        const QString keep = QStringLiteral(" To keep it after a reboot with NetworkManager: "
                                            "nmcli connection modify <wired connection> "
                                            "802-3-ethernet.wake-on-lan magic");
        if (wol == QLatin1String("-")) {
            i.state = WakeCheckItem::Warn;
            i.detail = QStringLiteral("Can't tell whether it wakes on a magic packet: install ethtool to "
                                      "check. To turn it on: %1.").arg(cmd) + keep;
        } else if (!wol.contains('g')) {
            i.state = WakeCheckItem::Bad;
            i.detail = QStringLiteral("Doesn't wake on a magic packet (Wake-on: %1). Turn it on: %2.")
                           .arg(wol, cmd) + keep;
        } else if (wakeup == QLatin1String("disabled")) {
            i.state = WakeCheckItem::Warn;
            i.detail = QStringLiteral("Wakes on a magic packet, but the system doesn't let the card wake "
                                      "it (power/wakeup is disabled).");
        } else {
            i.state = WakeCheckItem::Ok;
            i.detail = QStringLiteral("Wakes the computer on a magic packet.");
        }
        r.items.push_back(i);
    }
    if (exitCode != 0 && lines.isEmpty()) {
        r.items.push_back({QStringLiteral("Network cards"), WakeCheckItem::Warn,
                           QStringLiteral("Couldn't read the network settings of this computer.")});
    } else if (!anyWired) {
        r.items.push_back({QStringLiteral("Wired network"), WakeCheckItem::Bad,
                           anyWifi ? QStringLiteral("This computer is on Wi-Fi only. Waking over Wi-Fi rarely "
                                                    "works; connect it by cable.")
                                   : QStringLiteral("No wired network card found.")});
    }
    return r;
}

#endif

bool fix() { return false; }

} // namespace vivora::gui::wake_platform
