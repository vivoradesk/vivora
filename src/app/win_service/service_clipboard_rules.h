// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#pragma once

// The parts of the service agent's clipboard sync (VIV-201) that need no
// Windows: when the clipboard may be shared at all, newline conversion,
// and echo suppression.  Kept free of <windows.h> so they run in the unit
// tests on every platform; service_clipboard.cpp is the Win32 side.

#include <string>

namespace vivora::win {

// Why the clipboard must not be shared right now, or nullptr when it may.
// `desktop` is the input desktop's name as DesktopFollower reports it.
//
// Nobody signed in: the clipboard belongs to the sign-in screen, and there
// is nobody for a viewer's text to be meant for.  Any desktop but "Default"
// is Winlogon (lock screen, sign-in, UAC) or a screen saver: a viewer could
// otherwise paste into the lock screen's password box, or read what the
// person copied before they locked the machine.
inline const char* clipboard_refusal(bool signed_in, const std::wstring& desktop) {
    if (!signed_in) return "nobody is signed in";
    if (desktop.empty()) return "the input desktop is not known yet";
    auto lower = [](wchar_t c) { return (c >= L'A' && c <= L'Z') ? wchar_t(c - L'A' + L'a') : c; };
    const std::wstring want = L"default";
    bool is_default = desktop.size() == want.size();
    for (size_t i = 0; is_default && i < want.size(); ++i)
        is_default = lower(desktop[i]) == want[i];
    if (!is_default) return "the lock screen or a secure desktop is up";
    return nullptr;
}

// Windows text uses CRLF, the wire uses LF (what QClipboard hands the GUI
// host on every platform).  Converting both ways keeps the agent's text
// identical to the GUI host's, which is what makes the echo check below
// see its own write as the same text.
inline std::string crlf_to_lf(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '\r' && i + 1 < s.size() && s[i + 1] == '\n') continue;
        out.push_back(s[i]);
    }
    return out;
}

inline std::string lf_to_crlf(const std::string& s) {
    std::string out;
    out.reserve(s.size() + s.size() / 16);
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '\n' && (i == 0 || s[i - 1] != '\r')) out.push_back('\r');
        out.push_back(s[i]);
    }
    return out;
}

// Remembers the last text that crossed in either direction, as the GUI's
// ClipboardSync does with last_payload_.  Writing a viewer's text makes
// Windows report a clipboard change; without this it would be sent
// straight back to the viewers.  It also keeps an identical re-copy from
// going out again.  Single-threaded: the clipboard thread owns it.
class ClipboardEchoGuard {
public:
    // The local clipboard changed to `text` (LF newlines).  True when it
    // should go to the viewers; it is then remembered.
    bool local_changed(const std::string& text) {
        if (text.empty() || text == last_) return false;
        last_ = text;
        return true;
    }

    // Whether a viewer's `text` should be written to the local clipboard.
    bool should_apply(const std::string& text) const {
        return !text.empty() && text != last_;
    }

    // Call once `text` has been written, before Windows reports the change.
    void applied(const std::string& text) { last_ = text; }

private:
    std::string last_;
};

} // namespace vivora::win
