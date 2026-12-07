// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#pragma once

#ifdef VIVORA_WINDOWS

#include "common/crypto/noise_nk.h"

#include <string>

namespace vivora::win {

// What the machine-wide MSI (VIV-152) hands to the service, and what the
// service hands back.
//
// In:  HKLM\SOFTWARE\Vivora\Provisioning, value AccessPassword (REG_SZ).
//      The MSI writes it from its ACCESSPASSWORD property, with a protected
//      ACL (SYSTEM and Administrators only).  The service turns it into the
//      machine's access_psk on its next start and deletes the value, so the
//      password itself does not stay on the machine.  It has to travel as
//      the password, not a hash: the stored key is Argon2id(password,
//      host public key), and each machine's host key is only made on that
//      machine (VIV-151).
//
// Out: HKLM\SOFTWARE\Vivora\Machine, values PeerCode and PublicKey (REG_SZ),
//      readable by every user.  This is how an administrator (reg query,
//      an inventory tool, Intune) finds out which code to connect to, and
//      how the GUI shows the machine's code instead of the user's own.
//      AccessPassword (REG_DWORD 0/1) says whether the service has an
//      unattended-access password (VIV-184): the GUI cannot read
//      %ProgramData%\Vivora to find out itself.

inline constexpr const wchar_t* kProvisioningKey = L"SOFTWARE\\Vivora\\Provisioning";
inline constexpr const wchar_t* kMachineInfoKey  = L"SOFTWARE\\Vivora\\Machine";

// Writes PeerCode / PublicKey for `id`.  Needs SYSTEM or elevation.
bool publish_machine_info(const crypto::KeyPair& id);

// If a provisioned password is waiting: derive the key for `id`, save it to
// `psk_path`, and delete the value.  A password shorter than the minimum is
// refused and deleted too, with an error in the log.  Returns true when a
// new password was stored.
bool consume_provisioned_password(const crypto::KeyPair& id, const std::string& psk_path);

// The PeerCode published above, or "" when no service has run yet.  Any user.
std::string read_machine_peer_code();

// The PublicKey published with it (hex), or "".  Any user.
std::string read_machine_public_key();

// Writes AccessPassword = on.  Needs SYSTEM or elevation.
bool publish_access_password_state(bool on);

// The published AccessPassword: 1 or 0, or -1 when nothing was published
// yet.  Any user.
int read_machine_access_password();

} // namespace vivora::win

#endif // VIVORA_WINDOWS
