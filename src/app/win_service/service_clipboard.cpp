// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#ifdef VIVORA_WINDOWS

#include "app/win_service/service_clipboard.h"
#include "app/win_service/user_session.h"
#include "common/utils/log.h"

#include <windows.h>

#include <cstring>
#include <cwchar>
#include <string>

namespace vivora::win {

namespace {
constexpr const char*    TAG        = "Clipboard";
constexpr const wchar_t* kClassName = L"VivoraAgentClipboard";
constexpr UINT_PTR       kTimerId   = 1;
// How often a viewer's clipboard parked in the bridge is looked for, and
// stop is checked.  Same cadence as the GUI's ClipboardSync poll.
constexpr UINT kPollMs = 100;
// Another program may hold the clipboard open for a moment.
constexpr int  kOpenTries   = 5;
constexpr DWORD kOpenWaitMs = 20;

bool open_clipboard(HWND hwnd) {
    for (int i = 0; i < kOpenTries; ++i) {
        if (OpenClipboard(hwnd)) return true;
        Sleep(kOpenWaitMs);
    }
    return false;
}

std::wstring utf8_to_wide(const std::string& s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring w(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

std::string wide_to_utf8(const wchar_t* w, size_t len) {
    if (!len) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w, static_cast<int>(len), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string s(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w, static_cast<int>(len), s.data(), n, nullptr, nullptr);
    return s;
}
} // namespace

struct ServiceClipboardWnd {
    static LRESULT CALLBACK proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        if (msg == WM_NCCREATE) {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
        }
        auto* self = reinterpret_cast<ServiceClipboard*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        switch (msg) {
        case WM_CLIPBOARDUPDATE:
            if (self) self->on_local_change();
            return 0;
        case WM_TIMER:
            if (!self) return 0;
            if (self->stop_.load()) DestroyWindow(hwnd);
            else self->on_tick();
            return 0;
        case WM_DESTROY:
            RemoveClipboardFormatListener(hwnd);
            KillTimer(hwnd, kTimerId);
            PostQuitMessage(0);
            return 0;
        default:
            return DefWindowProcW(hwnd, msg, wp, lp);
        }
    }
};

ServiceClipboard::ServiceClipboard(std::shared_ptr<ClipboardBridge> bridge,
                                   const std::atomic<int>* viewers)
    : bridge_(std::move(bridge)), viewers_(viewers) {}

ServiceClipboard::~ServiceClipboard() {
    stop_.store(true);   // seen on the next timer tick
    if (thread_.joinable()) thread_.join();
}

void ServiceClipboard::start() {
    DWORD session = 0;
    ProcessIdToSessionId(GetCurrentProcessId(), &session);
    session_ = session;
    thread_ = std::thread([this] { run(); });
}

void ServiceClipboard::set_allowed(bool allowed) {
    if (allowed && !allowed_.load()) reset_warning_.store(true);
    allowed_.store(allowed);
}

void ServiceClipboard::run() {
    // Pin this thread to Default before its first window call: that is
    // where a thread's desktop gets fixed, and the agent's other threads
    // may be on Winlogon.  The clipboard itself is per window station, so
    // Default is good enough for every desktop.
    if (HDESK desk = OpenDesktopW(L"Default", 0, FALSE, GENERIC_ALL)) {
        if (!SetThreadDesktop(desk))
            log::warn(TAG, "SetThreadDesktop(Default) failed (%lu)", GetLastError());
        // Not closed: the thread uses it until it exits.
    } else {
        log::warn(TAG, "OpenDesktop(Default) failed (%lu)", GetLastError());
    }

    HINSTANCE inst = GetModuleHandleW(nullptr);
    WNDCLASSEXW wc{};
    wc.cbSize        = sizeof(wc);
    wc.lpfnWndProc   = &ServiceClipboardWnd::proc;
    wc.hInstance     = inst;
    wc.lpszClassName = kClassName;
    if (!RegisterClassExW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        log::error(TAG, "RegisterClassEx failed (%lu); clipboard not shared", GetLastError());
        return;
    }
    HWND hwnd = CreateWindowExW(0, kClassName, L"", 0, 0, 0, 0, 0, HWND_MESSAGE,
                                nullptr, inst, this);
    if (!hwnd) {
        log::error(TAG, "CreateWindowEx failed (%lu); clipboard not shared", GetLastError());
        return;
    }
    hwnd_ = hwnd;
    if (!AddClipboardFormatListener(hwnd))
        log::warn(TAG, "AddClipboardFormatListener failed (%lu); copies here won't reach viewers",
                  GetLastError());
    SetTimer(hwnd, kTimerId, kPollMs, nullptr);
    log::info(TAG, "Clipboard sync ready");

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) DispatchMessageW(&msg);
    hwnd_ = nullptr;
}

void ServiceClipboard::on_local_change() {
    // Only read the user's clipboard when someone may receive it.
    if (!allowed_.load() || !viewers_ || viewers_->load() <= 0) return;
    HWND hwnd = static_cast<HWND>(hwnd_);
    if (GetClipboardOwner() == hwnd) return;   // our own write of a viewer's text
    if (locked_now()) return;
    if (!IsClipboardFormatAvailable(CF_UNICODETEXT)) return;   // text only, as the GUI
    // Password managers mark what they copy as not for clipboard monitors.
    static const UINT exclude = RegisterClipboardFormatW(L"ExcludeClipboardContentFromMonitorProcessing");
    if (exclude && IsClipboardFormatAvailable(exclude)) return;

    std::string text;
    if (!read_text(text)) return;
    text = crlf_to_lf(text);
    if (text.size() > protocol::ClipboardMessage::MAX_PAYLOAD) {
        log::debug(TAG, "Clipboard text too large to sync (%zu bytes)", text.size());
        return;
    }
    if (!guard_.local_changed(text)) return;

    protocol::ClipboardMessage msg;
    msg.mime = protocol::ClipboardMessage::text_mime();
    msg.data.assign(text.begin(), text.end());
    bridge_->push_outbound(std::move(msg));
}

void ServiceClipboard::on_tick() {
    if (reset_warning_.exchange(false)) warned_drop_ = false;
    protocol::ClipboardMessage msg;
    if (!bridge_->take_inbound(msg)) return;
    if (!allowed_.load()) {
        // The agent has logged why; say once that a viewer's text was lost.
        if (!warned_drop_) {
            log::info(TAG, "A viewer's clipboard was dropped: sharing is off right now");
            warned_drop_ = true;
        }
        return;
    }
    if (locked_now()) return;
    if (msg.mime.rfind("text/plain", 0) != 0 || msg.data.empty()) return;
    const std::string text(reinterpret_cast<const char*>(msg.data.data()), msg.data.size());
    if (!guard_.should_apply(text)) return;
    if (!write_text(lf_to_crlf(text))) return;
    guard_.applied(text);
    log::info(TAG, "Applied a viewer's clipboard (%zu bytes)", text.size());
}

bool ServiceClipboard::locked_now() {
    const bool locked = session_locked(session_);
    if (locked && !warned_locked_)
        log::info(TAG, "Clipboard not shared with viewers: the session is locked");
    warned_locked_ = locked;
    return locked;
}

bool ServiceClipboard::read_text(std::string& out) {
    HWND hwnd = static_cast<HWND>(hwnd_);
    if (!open_clipboard(hwnd)) {
        log::debug(TAG, "Clipboard busy; a copy was not sent (%lu)", GetLastError());
        return false;
    }
    bool ok = false;
    if (HANDLE h = GetClipboardData(CF_UNICODETEXT)) {
        if (const auto* p = static_cast<const wchar_t*>(GlobalLock(h))) {
            const size_t len = wcsnlen(p, GlobalSize(h) / sizeof(wchar_t));
            // UTF-8 is never shorter than UTF-16 in code units, so this is
            // over the cap already; don't convert megabytes to find out.
            if (len <= protocol::ClipboardMessage::MAX_PAYLOAD) {
                out = wide_to_utf8(p, len);
                ok = !out.empty();
            } else {
                log::debug(TAG, "Clipboard text too large to sync (%zu UTF-16 units)", len);
            }
            GlobalUnlock(h);
        }
    }
    CloseClipboard();
    return ok;
}

bool ServiceClipboard::write_text(const std::string& utf8) {
    const std::wstring w = utf8_to_wide(utf8);
    if (w.empty()) return false;
    HWND hwnd = static_cast<HWND>(hwnd_);
    if (!open_clipboard(hwnd)) {
        log::warn(TAG, "Clipboard busy; a viewer's clipboard was not applied (%lu)", GetLastError());
        return false;
    }
    bool ok = false;
    // EmptyClipboard makes our window the owner, which is how
    // on_local_change recognises the change notice this write causes.
    if (EmptyClipboard()) {
        const size_t bytes = (w.size() + 1) * sizeof(wchar_t);
        if (HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE, bytes)) {
            if (void* dst = GlobalLock(g)) {
                std::memcpy(dst, w.c_str(), bytes);
                GlobalUnlock(g);
                ok = SetClipboardData(CF_UNICODETEXT, g) != nullptr;
            }
            if (!ok) GlobalFree(g);   // owned by the system only on success
        }
    }
    if (!ok) log::warn(TAG, "Writing the clipboard failed (%lu)", GetLastError());
    CloseClipboard();
    return ok;
}

} // namespace vivora::win

#endif // VIVORA_WINDOWS
