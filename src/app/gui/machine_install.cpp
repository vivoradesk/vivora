// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#include "app/gui/machine_install.h"

#include "common/utils/log.h"

#if defined(VIVORA_WINDOWS)
#  include "app/win_service/provisioning.h"
#  include <windows.h>
#  include <msi.h>
#  include <shellapi.h>
#  include <shlobj.h>
#  include <string>
#  include <vector>
#endif

namespace vivora::gui::machine_install {

#if defined(VIVORA_WINDOWS)

namespace {

constexpr const char* TAG = "MachineInstall";

// The per-user MSI's UpgradeCode (packaging/windows/vivora.wxs).
constexpr const wchar_t* kPerUserUpgradeCode = L"{32E196D8-905D-419D-B044-7DFF9B8A75BF}";

std::wstring self_path() {
    std::wstring buf(MAX_PATH, L'\0');
    for (;;) {
        const DWORD n = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
        if (n == 0) return {};
        if (n < buf.size()) { buf.resize(n); return buf; }
        buf.resize(buf.size() * 2);
    }
}

bool running_from_program_files() {
    PWSTR pf = nullptr;
    if (FAILED(SHGetKnownFolderPath(FOLDERID_ProgramFiles, 0, nullptr, &pf))) return false;
    std::wstring dir = std::wstring(pf) + L"\\Vivora\\";
    CoTaskMemFree(pf);
    const std::wstring self = self_path();
    return self.size() > dir.size() && _wcsnicmp(self.c_str(), dir.c_str(), dir.size()) == 0;
}

} // namespace

bool service_installed() {
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!scm) return false;
    // SERVICE_QUERY_STATUS is granted to interactive users by default.
    SC_HANDLE svc = OpenServiceW(scm, L"VivoraHost", SERVICE_QUERY_STATUS);
    const bool found = svc != nullptr;
    if (svc) CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    return found;
}

QString service_binary_path() {
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!scm) return {};
    QString out;
    if (SC_HANDLE svc = OpenServiceW(scm, L"VivoraHost", SERVICE_QUERY_CONFIG)) {
        DWORD need = 0;
        QueryServiceConfigW(svc, nullptr, 0, &need);
        std::vector<uint8_t> buf(need ? need : 1);
        auto* cfg = reinterpret_cast<QUERY_SERVICE_CONFIGW*>(buf.data());
        if (need && QueryServiceConfigW(svc, cfg, need, &need) && cfg->lpBinaryPathName) {
            // The quoted part of: "C:\Program Files\Vivora\vivora.exe" --service
            QString cmd = QString::fromWCharArray(cfg->lpBinaryPathName).trimmed();
            if (cmd.startsWith('"')) out = cmd.mid(1, cmd.indexOf('"', 1) - 1);
            else out = cmd.section(' ', 0, 0);
        }
        CloseServiceHandle(svc);
    }
    CloseServiceHandle(scm);
    return out;
}

QString machine_peer_code() {
    return QString::fromStdString(win::read_machine_peer_code());
}

void retire_per_user_install() {
    if (!running_from_program_files()) return;
    wchar_t code[39];
    for (DWORD i = 0; MsiEnumRelatedProductsW(kPerUserUpgradeCode, 0, i, code) == ERROR_SUCCESS; ++i) {
        // Related products include per-machine ones in principle; only touch
        // this user's own, unmanaged install.
        wchar_t loc[MAX_PATH] = {};
        DWORD n = MAX_PATH;
        if (MsiGetProductInfoExW(code, nullptr, MSIINSTALLCONTEXT_USERUNMANAGED,
                                 INSTALLPROPERTY_PRODUCTNAME, loc, &n) != ERROR_SUCCESS)
            continue;
        std::wstring cmd = L"msiexec.exe /x ";
        cmd += code;
        cmd += L" /qn /norestart";
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        PROCESS_INFORMATION pi{};
        if (CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE,
                           CREATE_NO_WINDOW | DETACHED_PROCESS, nullptr, nullptr, &si, &pi)) {
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
            log::info(TAG, "Removing the per-user install %ls (now installed for all users)", code);
        } else {
            log::warn(TAG, "Could not start msiexec to remove %ls: %lu", code, GetLastError());
        }
        // msiexec serialises installs; the enumeration may shift while it
        // runs, so one per start is enough.  A second one, if ever, goes next time.
        return;
    }
}

namespace {

// Runs this exe elevated with `args`, waits for it, and maps its exit code.
ElevatedResult run_elevated(const std::wstring& args) {
    const std::wstring exe = self_path();
    SHELLEXECUTEINFOW sei{};
    sei.cbSize       = sizeof(sei);
    sei.fMask        = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC | SEE_MASK_FLAG_NO_UI;
    sei.lpVerb       = L"runas";
    sei.lpFile       = exe.c_str();
    sei.lpParameters = args.c_str();
    sei.nShow        = SW_HIDE;
    if (!ShellExecuteExW(&sei)) {
        const DWORD err = GetLastError();
        if (err == ERROR_CANCELLED) {
            log::info(TAG, "Elevation for the service password was declined");
            return ElevatedResult::Cancelled;
        }
        log::warn(TAG, "Could not start the elevated helper: %lu", err);
        return ElevatedResult::Failed;
    }
    if (!sei.hProcess) return ElevatedResult::Failed;
    WaitForSingleObject(sei.hProcess, 60000);
    DWORD code = 1;
    GetExitCodeProcess(sei.hProcess, &code);
    CloseHandle(sei.hProcess);
    if (code != 0) log::warn(TAG, "Elevated helper exited with %lu", code);
    return code == 0 ? ElevatedResult::Ok : ElevatedResult::Failed;
}

// Overwrite, then delete: the file held the password in clear.
void shred(const std::wstring& path, size_t len) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h != INVALID_HANDLE_VALUE) {
        std::string zeros(len + 2, '\0');
        DWORD n = 0;
        WriteFile(h, zeros.data(), static_cast<DWORD>(zeros.size()), &n, nullptr);
        FlushFileBuffers(h);
        CloseHandle(h);
    }
    DeleteFileW(path.c_str());
}

} // namespace

ElevatedResult set_machine_access_password(const std::string& password) {
    // The elevated copy cannot be given a pipe, so the password goes through
    // a file in this user's temp folder.  That folder is readable only by
    // the user, SYSTEM and Administrators, which is also who may set the
    // password; the file is shredded as soon as the helper exits.  Never on
    // the command line, where any process could read it.
    wchar_t dir[MAX_PATH + 1] = {};
    wchar_t file[MAX_PATH + 1] = {};
    if (!GetTempPathW(MAX_PATH, dir) || !GetTempFileNameW(dir, L"viv", 0, file)) {
        log::warn(TAG, "No temp file for the service password: %lu", GetLastError());
        return ElevatedResult::Failed;
    }
    const std::wstring path = file;
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, TRUNCATE_EXISTING,
                           FILE_ATTRIBUTE_TEMPORARY, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        DeleteFileW(path.c_str());
        return ElevatedResult::Failed;
    }
    DWORD n = 0;
    const bool wrote = WriteFile(h, password.data(), static_cast<DWORD>(password.size()), &n, nullptr)
                    && n == password.size();
    CloseHandle(h);
    if (!wrote) {
        shred(path, password.size());
        return ElevatedResult::Failed;
    }
    // The helper opens the file with the narrow CRT, so hand it the 8.3 name
    // when the long one holds characters outside the ANSI code page (a
    // Cyrillic user name, say).
    wchar_t shortp[MAX_PATH + 1] = {};
    const DWORD sn = GetShortPathNameW(path.c_str(), shortp, MAX_PATH);
    const std::wstring arg = (sn > 0 && sn < MAX_PATH) ? std::wstring(shortp) : path;

    const ElevatedResult r = run_elevated(
        L"--set-access-password --machine --password-file \"" + arg + L"\"");
    shred(path, password.size());
    return r;
}

ElevatedResult clear_machine_access_password() {
    return run_elevated(L"--clear-access-password --machine");
}

int machine_access_password_state() {
    return win::read_machine_access_password();
}

#else

bool service_installed() { return false; }
QString machine_peer_code() { return {}; }
QString service_binary_path() { return {}; }
void retire_per_user_install() {}
ElevatedResult set_machine_access_password(const std::string&) { return ElevatedResult::Failed; }
ElevatedResult clear_machine_access_password() { return ElevatedResult::Failed; }
int machine_access_password_state() { return -1; }

#endif

} // namespace vivora::gui::machine_install
