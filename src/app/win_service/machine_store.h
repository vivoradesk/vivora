// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#pragma once

#ifdef VIVORA_WINDOWS

#include <cstdint>
#include <string>
#include <unordered_set>

namespace vivora::win {

// Per-machine state of the service host (VIV-150): %ProgramData%\Vivora.
//
// Everything in here decides who may control the machine as SYSTEM -- the
// host's private key and the list of viewers let in without a prompt -- so the
// directory is locked to SYSTEM and Administrators. ProgramData is writable by
// every user, though, and anyone could have created the folder first with an
// ACL of their own. ensure_machine_dir() therefore always re-asserts owner and
// DACL, and is_admin_owned() lets readers refuse a file planted before that.

// Absolute path of the directory, without a trailing slash. ANSI, because the
// log and identity code open files through the narrow CRT; ProgramData is an
// ASCII path on every Windows install we target.
std::string machine_dir();

// Create the directory if needed and force owner = Administrators and a
// protected DACL granting full control to SYSTEM and Administrators only.
// Needs to run as SYSTEM or elevated. Returns false if either step failed.
bool ensure_machine_dir();

std::string machine_path(const char* file);

// True when |path| exists and is owned by SYSTEM or Administrators, i.e. no
// ordinary user could have written it.
bool is_admin_owned(const std::string& path);

// Viewers allowed in without an approval prompt: lowercase hex Curve25519
// public keys, one per line, '#' starts a comment. Read from
// trusted_peers.txt; an empty set when the file is missing or fails the
// ownership check.
std::unordered_set<std::string> load_trusted_peers();

// Viewers that got in with the access password, remembered so they skip it
// next time (the GUI's "Remember password devices", for the service).  Kept in
// remembered_peers.txt, apart from trusted_peers.txt, which stays the
// administrator's own.  The file records which password it belongs to
// (|password_stamp|, the access_psk file's write time): a list made under
// another password reads as empty, so changing the password makes every
// device ask again, even if the change happened while the service was down.
std::unordered_set<std::string> load_remembered_peers(uint64_t password_stamp);
bool remember_peer(const std::string& pubkey_hex, uint64_t password_stamp);
void forget_remembered_peers();

} // namespace vivora::win

#endif // VIVORA_WINDOWS
