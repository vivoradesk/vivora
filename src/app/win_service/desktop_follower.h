// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#pragma once

#ifdef VIVORA_WINDOWS

#include <string>

namespace vivora::win {

// Keeps the calling thread attached to whatever desktop currently receives
// input (VIV-150).
//
// The interactive window station has several desktops. "Default" holds the
// user's windows. "Winlogon" holds the lock screen, the sign-in screen and
// every UAC prompt. Windows switches between them on its own. DXGI duplication
// and SendInput both act on the *calling thread's* desktop, so a host left on
// Default sees a frozen picture and types into nothing the moment a UAC prompt
// appears.
//
// Only a process running as SYSTEM may open the Winlogon desktop, which is why
// this is used by the service-launched agent only. An ordinary user process
// cannot follow the switch and must not try.
//
// SetThreadDesktop fails for a thread that owns windows or hooks, so the
// thread calling this must own neither. The host loop thread in agent mode
// owns neither.
class DesktopFollower {
public:
    DesktopFollower() = default;
    ~DesktopFollower();
    DesktopFollower(const DesktopFollower&) = delete;
    DesktopFollower& operator=(const DesktopFollower&) = delete;

    // Attach the calling thread to the current input desktop if it differs
    // from the one we are on. Returns true when the thread actually moved,
    // false when nothing changed or the switch failed. Cheap enough to call a
    // few times a second: one OpenInputDesktop + one name query.
    bool sync();

    // Name of the desktop the thread is on now ("Default", "Winlogon", or
    // empty before the first successful sync).
    const std::wstring& current() const { return current_name_; }

private:
    void* current_ = nullptr;    // HDESK we attached to; closed on next switch
    std::wstring current_name_;
    bool warned_ = false;        // log the first failure only, not every tick
};

} // namespace vivora::win

#endif // VIVORA_WINDOWS
