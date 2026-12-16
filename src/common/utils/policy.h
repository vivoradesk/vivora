// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#pragma once

#include <optional>
#include <string>

namespace vivora::policy {

// Machine-wide settings an administrator sets for every user (VIV-152,
// VIV-155).  Read from, in order of precedence:
//
//   Windows  HKLM\SOFTWARE\Policies\Vivora     (Group Policy, the machine MSI)
//            %ProgramData%\Vivora\policy.ini
//   macOS    /Library/Application Support/Vivora/policy.ini
//   Linux    /etc/vivora/policy.ini
//
// VIVORA_POLICY_FILE replaces the file path (for testing).  A key present in
// the registry wins over the same key in the file.  Plain C++ with no Qt, so
// the SYSTEM service agent, which has no QCoreApplication, reads the same
// values the GUI does.
//
// The ini is the subset QSettings writes: optional [General] section,
// `Key=value` lines, `;` or `#` comments, values optionally in double quotes.
// Keys outside [General] are ignored.

// Keys.  Documented for administrators in docs/deploying.md.
inline constexpr const char* kRendezvous      = "RendezvousServer";   // "host:port"
inline constexpr const char* kRelay           = "RelayServer";        // "host:port"
inline constexpr const char* kUpdateCheck     = "UpdateCheck";        // 0 = never look
inline constexpr const char* kLockSettings    = "LockSettings";       // 1 = Settings read-only
inline constexpr const char* kCrashReports    = "CrashReports";       // 0/1 forces the switch
inline constexpr const char* kCrashReportsDsn = "CrashReportsDsn";    // "" = off
inline constexpr const char* kRememberPasswordDevices = "RememberPasswordDevices"; // 0 = service forgets

// The ini path that applies on this platform (after VIVORA_POLICY_FILE).
std::string file_path();

// A string value; nullopt when no source sets the key.  An empty string is a
// real value ("set to nothing"), not absence.  Surrounding spaces are trimmed.
std::optional<std::string> get_string(const char* key);

// An integer value (REG_DWORD, or a decimal string in either source); nullopt
// when the key is absent or not a number.
std::optional<int> get_int(const char* key);

// get_int(key) != 0, or `fallback` when unset.
bool get_bool(const char* key, bool fallback);

// Where a key came from, for log lines: "Group Policy", the ini path, or "".
std::string source_of(const char* key);

} // namespace vivora::policy
