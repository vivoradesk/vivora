// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#ifdef VIVORA_WINDOWS

#include "app/win_service/desktop_follower.h"
#include "common/utils/log.h"

#include <windows.h>

namespace vivora::win {

namespace {
constexpr const char* TAG = "Desktop";

std::wstring desktop_name(HDESK d) {
    wchar_t buf[256] = {};
    DWORD need = 0;
    if (!GetUserObjectInformationW(d, UOI_NAME, buf, sizeof(buf), &need))
        return {};
    return buf;
}

std::string narrow(const std::wstring& w) {
    std::string out;
    out.reserve(w.size());
    for (wchar_t c : w) out.push_back(c < 0x80 ? static_cast<char>(c) : '?');
    return out;
}
} // namespace

DesktopFollower::~DesktopFollower() {
    if (current_) CloseDesktop(static_cast<HDESK>(current_));
}

bool DesktopFollower::sync() {
    // GENERIC_ALL is what SetThreadDesktop + SendInput + DXGI need between
    // them; as SYSTEM we are allowed it on every desktop of winsta0.
    HDESK input = OpenInputDesktop(0, FALSE, GENERIC_ALL);
    if (!input) {
        if (!warned_) {
            log::warn(TAG, "OpenInputDesktop failed: %lu", GetLastError());
            warned_ = true;
        }
        return false;
    }
    const std::wstring name = desktop_name(input);
    if (!name.empty() && name == current_name_) {
        CloseDesktop(input);
        return false;
    }
    if (!SetThreadDesktop(input)) {
        if (!warned_) {
            // ERROR_BUSY here means this thread owns a window or a hook.
            log::warn(TAG, "SetThreadDesktop(%s) failed: %lu",
                      narrow(name).c_str(), GetLastError());
            warned_ = true;
        }
        CloseDesktop(input);
        return false;
    }
    // The old handle may only be closed once no thread uses it any more.
    if (current_) CloseDesktop(static_cast<HDESK>(current_));
    current_ = input;
    log::info(TAG, "Input desktop: %s -> %s",
              current_name_.empty() ? "(none)" : narrow(current_name_).c_str(),
              narrow(name).c_str());
    current_name_ = name;
    warned_ = false;
    return true;
}

} // namespace vivora::win

#endif // VIVORA_WINDOWS
