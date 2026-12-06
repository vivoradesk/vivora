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

std::unordered_set<std::string> load_trusted_peers() {
    std::unordered_set<std::string> out;
    const std::string path = machine_path("trusted_peers.txt");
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

} // namespace vivora::win

#endif // VIVORA_WINDOWS
