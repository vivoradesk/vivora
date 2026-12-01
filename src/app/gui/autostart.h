// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#pragma once

#include <QString>
#include <QtGlobal>

namespace vivora::gui {

// Start-at-login backend (VIV-18).  Registers/unregisters the running
// executable so the OS launches Vivora when the user signs in.
//
// Windows: a "Vivora" value under HKCU\Software\Microsoft\Windows\
// CurrentVersion\Run holding the quoted absolute path of vivora.exe.
// The registry — not our ini — is the source of truth: the user can
// remove the entry externally (Task Manager, regedit) and the Settings
// checkbox must follow reality on next launch.
//
// Linux: an XDG autostart entry at $XDG_CONFIG_HOME/autostart/
// dev.vivora.app.desktop.  Same rule as Windows -- the file on disk is the
// source of truth, so removing it externally is reflected in the UI.
//
// macOS (LaunchAgent) is still a stub; there supported() is false and the
// UI keeps the toggle disabled.
class Autostart {
public:
    // True when this build has a real backend for the current OS.
    static bool supported();
    // True when the OS is currently set to launch Vivora at login.
    static bool enabled();
    // Register (on=true) or unregister (on=false) the running executable.
    // Registering overwrites any previous entry: this is the user's explicit
    // choice in Settings, so this copy takes the slot.
    static void setEnabled(bool on);

    // At startup, with start-at-login on (VIV-141): keep the entry pointing
    // at a copy that exists.  It takes the slot only when the entry is
    // missing its target -- a moved, updated or deleted install -- and
    // leaves it alone when it names a different copy that still exists, so
    // running a portable zip once from Downloads no longer steals the slot
    // from the installed app (and then strands it when the zip is deleted).
    static void refresh();

    // Pure decision behind refresh(), testable without a registry: should a
    // copy at `self` take over an entry that currently points at
    // `registered` (empty = no entry), given whether that path exists?
    static bool shouldClaim(const QString& registered, bool registered_exists,
                            const QString& self);
};

#if !defined(Q_OS_WIN) && !defined(Q_OS_LINUX)
// Stub for platforms with no backend yet (macOS).  autostart_win.cpp and
// autostart_linux.cpp are added per-platform in src/app/CMakeLists.txt.
inline bool Autostart::supported()   { return false; }
inline bool Autostart::enabled()     { return false; }
inline void Autostart::setEnabled(bool) {}
inline void Autostart::refresh() {}
#endif

inline bool Autostart::shouldClaim(const QString& registered, bool registered_exists,
                                   const QString& self) {
    if (registered.isEmpty() || !registered_exists) return true;
#if defined(Q_OS_WIN)
    return registered.compare(self, Qt::CaseInsensitive) == 0;   // already ours: rewrite is a no-op
#else
    return registered == self;
#endif
}

} // namespace vivora::gui
