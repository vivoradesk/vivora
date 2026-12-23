// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#pragma once

#ifdef VIVORA_WINDOWS

#include "app/clipboard_bridge.h"
#include "app/win_service/service_clipboard_rules.h"

#include <atomic>
#include <memory>
#include <thread>

namespace vivora::win {

// The service agent's stand-in for the GUI's ClipboardSync (VIV-201): it
// serves the host loop's ClipboardBridge from the Win32 clipboard.
//
// Why the agent and not the user's Vivora window over AgentLink, as chat
// and files go: the clipboard belongs to the window station, and the agent
// already lives in the user's (winsta0 of the console session), so it can
// read and write the very clipboard the user's programs use.  That works
// whether or not the window is running, and needs no new pipe messages
// for payloads four times the pipe's frame limit.
//
// It runs on a thread of its own with a message-only window: the clipboard
// wants a window to own what we write and to be told of changes, and the
// host loop thread must own no windows (DesktopFollower moves it between
// desktops, which a thread with windows cannot do).  That thread stays on
// "Default"; the clipboard is shared by every desktop of the window
// station, so it need not follow the input desktop.  Nothing here blocks
// the host loop: the bridge is the only thing the two threads share.
//
// Local copies are read only while viewers are attached and sharing is
// allowed (see set_allowed); viewers' text is dropped while it is not.
// The session's lock state is asked at the moment text would cross: the
// lock screen's curtain sits on "Default", so the agent's desktop check
// alone misses the first seconds of a lock.  Asking here, not in the
// agent's 100 ms poll, keeps that query (up to ~2 ms) off the host loop.
class ServiceClipboard {
public:
    ServiceClipboard(std::shared_ptr<ClipboardBridge> bridge, const std::atomic<int>* viewers);
    ~ServiceClipboard();
    ServiceClipboard(const ServiceClipboard&) = delete;
    ServiceClipboard& operator=(const ServiceClipboard&) = delete;

    void start();

    // Whether the clipboard may be shared now (clipboard_refusal() said
    // nothing).  Thread-safe; the agent sets it from the host loop.
    void set_allowed(bool allowed);

private:
    friend struct ServiceClipboardWnd;   // the window procedure, in the .cpp

    void run();
    void on_local_change();
    void on_tick();
    bool locked_now();
    bool read_text(std::string& out);
    bool write_text(const std::string& utf8);

    std::shared_ptr<ClipboardBridge> bridge_;
    const std::atomic<int>*          viewers_;
    std::atomic<bool>                allowed_{false};
    std::atomic<bool>                stop_{false};
    std::thread                      thread_;
    void*                            hwnd_ = nullptr;   // clipboard thread only
    ClipboardEchoGuard               guard_;            // clipboard thread only
    bool                             warned_drop_ = false;
    bool                             warned_locked_ = false;   // clipboard thread only
    unsigned long                    session_ = 0;             // set before the thread starts
    std::atomic<bool>                reset_warning_{false};
};

} // namespace vivora::win

#endif // VIVORA_WINDOWS
