// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#include "app/gui/machine_install.h"

#include "common/utils/log.h"

#if defined(VIVORA_WINDOWS)
#  include "app/win_service/provisioning.h"
#  include <windows.h>
#  include <msi.h>
#  include <shlobj.h>
#  include <string>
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

#else

bool service_installed() { return false; }
QString machine_peer_code() { return {}; }
void retire_per_user_install() {}

#endif

} // namespace vivora::gui::machine_install
