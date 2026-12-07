// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#pragma once

#include <QString>

#include <string>

namespace vivora::gui::machine_install {

// The GUI's view of a machine-wide install (VIV-152).  Everything here is a
// no-op returning false/empty outside Windows.

// The VivoraHost service (VIV-150) exists on this machine, however it was
// installed.  The GUI then leaves hosting to the service: two hosts on one
// machine would fight over the port and show two different codes.
bool service_installed();

// The service's peer code as it published it (provisioning.h), or "" until
// the service has run once.
QString machine_peer_code();

// The service's public key (hex) published beside the code, or "".
QString machine_public_key();

// When this copy runs from the per-machine install and the same user still
// has the old per-user MSI (0.1.x, %LOCALAPPDATA%\Programs\Vivora), remove
// that one quietly so the Start menu does not list Vivora twice.  The
// per-machine MSI cannot do it itself: it runs as SYSTEM and Windows
// Installer keeps each user's products to that user.  Per-user uninstall
// needs no elevation.  Returns at once; msiexec runs detached.
void retire_per_user_install();

// The service's unattended-access password (VIV-184).  Settings must change
// the password the service uses, not this user's, and only an administrator
// may: it lets a viewer in as SYSTEM.  Both calls start an elevated copy of
// this exe (one UAC prompt) and block until it exits, so call them off the
// GUI thread.
enum class ElevatedResult { Ok, Cancelled, Failed };
ElevatedResult set_machine_access_password(const std::string& password);
ElevatedResult clear_machine_access_password();

// Whether the service has a password, as it published it: 1 or 0, or -1
// when it has not said yet.
int machine_access_password_state();

} // namespace vivora::gui::machine_install
