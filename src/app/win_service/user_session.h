// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#pragma once

#ifdef VIVORA_WINDOWS

#include <string>

namespace vivora::win {

// Who is signed in on a session, as the SYSTEM agent sees it (VIV-195).
struct SessionUser {
    std::wstring sid;          // string SID, e.g. S-1-5-21-...
    std::string  downloads;    // their Downloads folder, UTF-8
};

// False when nobody is signed in on `session` (the sign-in screen) or the
// token can't be had.  Needs SeTcbPrivilege, i.e. runs as SYSTEM.
bool session_user(unsigned long session, SessionUser& out);

} // namespace vivora::win

#endif // VIVORA_WINDOWS
