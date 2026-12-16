// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#ifdef VIVORA_WINDOWS

#include "app/win_service/machine_store.h"
#include "common/utils/log.h"

#include <windows.h>
#include <aclapi.h>
#include <sddl.h>
#include <shlobj.h>

#include <algorithm>
#include <cctype>
#include <cstring>
#include <fstream>

namespace vivora::win {

namespace {
constexpr const char* TAG = "MachineStore";

// Owner Administrators; protected DACL: full control for SYSTEM and
// Administrators, inherited by everything created below.
constexpr const wchar_t* kDirSddl = L"O:BAD:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)";
} // namespace

std::string machine_dir() {
    PWSTR wide = nullptr;
    std::string out = "C:\\ProgramData";
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_ProgramData, 0, nullptr, &wide))) {
        char buf[MAX_PATH] = {};
        if (WideCharToMultiByte(CP_ACP, 0, wide, -1, buf, sizeof(buf), nullptr, nullptr) > 0)
            out = buf;
    }
    CoTaskMemFree(wide);
    return out + "\\Vivora";
}

std::string machine_path(const char* file) {
    return machine_dir() + "\\" + file;
}

bool ensure_machine_dir() {
    const std::string dir = machine_dir();
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
            kDirSddl, SDDL_REVISION_1, &sd, nullptr)) {
        log::error(TAG, "SDDL conversion failed: %lu", GetLastError());
        return false;
    }
    SECURITY_ATTRIBUTES sa{sizeof(sa), sd, FALSE};
    if (!CreateDirectoryA(dir.c_str(), &sa) && GetLastError() != ERROR_ALREADY_EXISTS) {
        log::error(TAG, "Cannot create %s: %lu", dir.c_str(), GetLastError());
        LocalFree(sd);
        return false;
    }

    // Re-assert owner and DACL whether we created it or found it: someone
    // could have made the folder first.
    BOOL present = FALSE, defaulted = FALSE;
    PACL dacl = nullptr;
    PSID owner = nullptr;
    GetSecurityDescriptorDacl(sd, &present, &dacl, &defaulted);
    GetSecurityDescriptorOwner(sd, &owner, &defaulted);
    const DWORD rc = SetNamedSecurityInfoA(
        const_cast<char*>(dir.c_str()), SE_FILE_OBJECT,
        OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION
            | PROTECTED_DACL_SECURITY_INFORMATION,
        owner, nullptr, dacl, nullptr);
    LocalFree(sd);
    if (rc != ERROR_SUCCESS) {
        log::error(TAG, "Cannot secure %s: %lu", dir.c_str(), rc);
        return false;
    }
    return true;
}

bool is_admin_owned(const std::string& path) {
    PSID owner = nullptr;
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (GetNamedSecurityInfoA(path.c_str(), SE_FILE_OBJECT,
                              OWNER_SECURITY_INFORMATION,
                              &owner, nullptr, nullptr, nullptr, &sd) != ERROR_SUCCESS)
        return false;
    const bool ok = IsWellKnownSid(owner, WinLocalSystemSid)
                 || IsWellKnownSid(owner, WinBuiltinAdministratorsSid);
    LocalFree(sd);
    return ok;
}

namespace {
// A peer list: one lowercase hex public key per line, '#' starts a comment.
// Empty when the file is missing or fails the ownership check.
std::unordered_set<std::string> load_peer_file(const std::string& path) {
    std::unordered_set<std::string> out;
    if (GetFileAttributesA(path.c_str()) == INVALID_FILE_ATTRIBUTES) return out;
    if (!is_admin_owned(path)) {
        log::warn(TAG, "Ignoring %s: not owned by SYSTEM or Administrators", path.c_str());
        return out;
    }
    std::ifstream in(path);
    std::string line;
    while (std::getline(in, line)) {
        if (auto hash = line.find('#'); hash != std::string::npos) line.erase(hash);
        line.erase(std::remove_if(line.begin(), line.end(),
                                  [](unsigned char c) { return std::isspace(c); }),
                   line.end());
        if (line.size() != 64) continue;
        std::transform(line.begin(), line.end(), line.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (line.find_first_not_of("0123456789abcdef") != std::string::npos) continue;
        out.insert(line);
    }
    return out;
}

constexpr const char* kRememberedFile = "remembered_peers.txt";
constexpr const char* kPasswordTag    = "# password ";

// The password stamp the remembered list was made under, 0 when the file is
// missing or has no stamp line.
uint64_t remembered_stamp(const std::string& path) {
    std::ifstream in(path);
    std::string line;
    if (!std::getline(in, line) || line.rfind(kPasswordTag, 0) != 0) return 0;
    try {
        return std::stoull(line.substr(std::strlen(kPasswordTag)));
    } catch (...) {
        return 0;
    }
}
} // namespace

std::unordered_set<std::string> load_trusted_peers() {
    return load_peer_file(machine_path("trusted_peers.txt"));
}

std::unordered_set<std::string> load_remembered_peers(uint64_t password_stamp) {
    const std::string path = machine_path(kRememberedFile);
    if (password_stamp == 0 || remembered_stamp(path) != password_stamp) return {};
    return load_peer_file(path);
}

bool remember_peer(const std::string& pubkey_hex, uint64_t password_stamp) {
    if (password_stamp == 0 || pubkey_hex.size() != 64) return false;
    std::unordered_set<std::string> peers = load_remembered_peers(password_stamp);
    if (!peers.insert(pubkey_hex).second) return true;   // already there

    // Write a new file and move it over the old one, so a crash midway never
    // leaves half a list.  Both inherit the directory's SYSTEM/Administrators
    // ACL, and a file SYSTEM creates is owned by SYSTEM.
    const std::string path = machine_path(kRememberedFile);
    const std::string tmp  = path + ".new";
    {
        std::ofstream out(tmp, std::ios::trunc);
        out << kPasswordTag << password_stamp << '\n';
        out << "# Viewers that connected with the access password. Cleared when\n"
               "# the password changes; delete a line to make that viewer ask again.\n";
        for (const auto& k : peers) out << k << '\n';
        if (!out.flush()) {
            log::error(TAG, "Cannot write %s", tmp.c_str());
            DeleteFileA(tmp.c_str());
            return false;
        }
    }
    if (!MoveFileExA(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        log::error(TAG, "Cannot replace %s: %lu", path.c_str(), GetLastError());
        DeleteFileA(tmp.c_str());
        return false;
    }
    return true;
}

void forget_remembered_peers() {
    const std::string path = machine_path(kRememberedFile);
    if (DeleteFileA(path.c_str()) || GetLastError() == ERROR_FILE_NOT_FOUND) return;
    log::warn(TAG, "Cannot delete %s: %lu", path.c_str(), GetLastError());
}

} // namespace vivora::win

#endif // VIVORA_WINDOWS
