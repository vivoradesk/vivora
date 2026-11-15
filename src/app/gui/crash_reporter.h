// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#pragma once

#include <QString>

namespace vivora::gui::crash_reporter {

// Thin wrapper over sentry-native (VIV-155).  Holds no policy: whether to
// start, and with which endpoint, is CrashReporting's decision.  Everything
// here is a no-op returning false in a build without VIVORA_CRASH_REPORTING.

struct StartOptions {
    QString dsn;            // where reports go
    QString database_dir;   // sentry's own state + minidumps awaiting upload
    QString environment;    // "production" unless overridden
};

bool compiled_in();

// Installs the crash handler and uploads whatever a previous crash left
// behind.  Safe to call again after stop().  Needs a QCoreApplication.
bool start(const StartOptions& opts, QString* error);
// Removes the crash handler.  Waits briefly for uploads in flight.
void stop();
bool running();

// Crashes the process on purpose (null write), for checking the whole path
// end to end.  Never reached from the UI.
[[noreturn]] void crash_now();

} // namespace vivora::gui::crash_reporter
