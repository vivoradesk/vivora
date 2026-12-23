// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#ifdef VIVORA_WINDOWS

#include "app/win_service/user_session.h"

#include <windows.h>
#include <knownfolders.h>
#include <sddl.h>
#include <shlobj.h>
#include <wtsapi32.h>

#include <vector>

namespace vivora::win {

namespace {
std::string to_utf8(const wchar_t* w) {
    if (!w || !*w) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1) return {};
    std::string s(static_cast<size_t>(n - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w, -1, s.data(), n, nullptr, nullptr);
    return s;
}
} // namespace

bool session_locked(unsigned long session) {
    LPWSTR buf = nullptr;
    DWORD bytes = 0;
    if (!WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE, session,
                                     WTSSessionInfoEx, &buf, &bytes))
        return false;
    bool locked = false;
    if (bytes >= sizeof(WTSINFOEXW)) {
        const auto* info = reinterpret_cast<const WTSINFOEXW*>(buf);
        // Level 1 is the only level Windows fills.  The flag reads the
        // right way round from Windows 8 on (inverted on 7 / 2008 R2).
        if (info->Level == 1)
            locked = info->Data.WTSInfoExLevel1.SessionFlags == WTS_SESSIONSTATE_LOCK;
    }
    WTSFreeMemory(buf);
    return locked;
}

bool session_user(unsigned long session, SessionUser& out) {
    HANDLE token = nullptr;
    if (!WTSQueryUserToken(session, &token)) return false;   // nobody signed in

    bool ok = false;
    DWORD need = 0;
    GetTokenInformation(token, TokenUser, nullptr, 0, &need);
    std::vector<uint8_t> buf(need ? need : 1);
    if (need && GetTokenInformation(token, TokenUser, buf.data(), need, &need)) {
        auto* tu = reinterpret_cast<TOKEN_USER*>(buf.data());
        wchar_t* sid = nullptr;
        if (ConvertSidToStringSidW(tu->User.Sid, &sid)) {
            out.sid = sid;
            LocalFree(sid);
            ok = true;
        }
    }
    if (ok) {
        PWSTR dl = nullptr;
        if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Downloads, 0, token, &dl)))
            out.downloads = to_utf8(dl);
        if (dl) CoTaskMemFree(dl);
    }
    CloseHandle(token);
    return ok;
}

} // namespace vivora::win

#endif // VIVORA_WINDOWS
