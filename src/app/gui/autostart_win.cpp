// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#include "app/gui/autostart.h"

#include "common/utils/log.h"

#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QSettings>
#include <QString>

namespace vivora::gui {

namespace {

// Per-user Run key — no elevation needed, applies to the current user only.
constexpr const char* RUN_KEY =
    "HKEY_CURRENT_USER\\Software\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr const char* VALUE_NAME = "Vivora";

// Quoted absolute native path of the running executable, e.g.
//   "C:\Program Files\Vivora\vivora.exe"
// Quoting matters: unquoted paths with spaces are parsed up to the first
// space by the shell that processes the Run key.
QString quoted_exe_path() {
    return QLatin1Char('"')
         + QDir::toNativeSeparators(QCoreApplication::applicationFilePath())
         + QLatin1Char('"');
}

// The executable a Run value launches: the first quoted token, or the text
// up to the first space when unquoted.
QString exe_of(const QString& cmd) {
    const QString t = cmd.trimmed();
    if (t.startsWith(QLatin1Char('"'))) {
        const int end = t.indexOf(QLatin1Char('"'), 1);
        return end > 0 ? t.mid(1, end - 1) : t.mid(1);
    }
    const int sp = t.indexOf(QLatin1Char(' '));
    return sp > 0 ? t.left(sp) : t;
}

} // namespace

bool Autostart::supported() { return true; }

void Autostart::refresh() {
    QSettings run(QString::fromLatin1(RUN_KEY), QSettings::NativeFormat);
    const QString registered = exe_of(run.value(QString::fromLatin1(VALUE_NAME)).toString());
    const QString self = QDir::toNativeSeparators(QCoreApplication::applicationFilePath());
    const bool exists = !registered.isEmpty() && QFileInfo::exists(registered);
    if (shouldClaim(registered, exists, self)) {
        if (!registered.isEmpty() && !exists)
            log::info("GUI", "Start-at-login pointed at a missing file (%s) — taking it over",
                      registered.toUtf8().constData());
        setEnabled(true);
    } else {
        log::info("GUI", "Start-at-login belongs to %s — leaving it to that copy",
                  registered.toUtf8().constData());
    }
}

bool Autostart::enabled() {
    QSettings run(QString::fromLatin1(RUN_KEY), QSettings::NativeFormat);
    return run.contains(QString::fromLatin1(VALUE_NAME));
}

void Autostart::setEnabled(bool on) {
    QSettings run(QString::fromLatin1(RUN_KEY), QSettings::NativeFormat);
    if (on) {
        const QString cmd = quoted_exe_path();
        if (run.value(QString::fromLatin1(VALUE_NAME)).toString() != cmd) {
            run.setValue(QString::fromLatin1(VALUE_NAME), cmd);
            log::info("GUI", "Start-at-login enabled: %s",
                      cmd.toUtf8().constData());
        }
    } else if (run.contains(QString::fromLatin1(VALUE_NAME))) {
        run.remove(QString::fromLatin1(VALUE_NAME));
        log::info("GUI", "Start-at-login disabled");
    }
    run.sync();
    if (run.status() != QSettings::NoError)
        log::warn("GUI", "Start-at-login registry write failed (status %d)",
                  static_cast<int>(run.status()));
}

} // namespace vivora::gui
