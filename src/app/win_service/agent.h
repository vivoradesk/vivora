// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#pragma once

#ifdef VIVORA_WINDOWS

#include "app/win_service/agent_link.h"
#include "app/win_service/desktop_follower.h"
#include "app/win_service/service_clipboard.h"
#include "host/session/host_approval_gate.h"

#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_set>

namespace vivora { struct HostLoopConfig; }

namespace vivora::win {

// What turns an ordinary --host run into the service's agent (VIV-150).
// Lives for the whole run; see service.h for the overall picture.
class AgentContext {
public:
    AgentContext() = default;
    ~AgentContext();
    AgentContext(const AgentContext&) = delete;
    AgentContext& operator=(const AgentContext&) = delete;

    // Before the platform is built: log to ProgramData, verify the machine
    // identity has not been planted, attach to the input desktop (DXGI
    // duplication fails on any other one), and start watching for the
    // service's stop event. False means do not start hosting.
    bool begin();

    // Point the host loop at the machine identity, the trusted-peers-only
    // approval policy, the stop flag and the per-tick desktop sync.
    void apply(HostLoopConfig& cfg);

private:
    void decide(uint64_t key, const std::string& peer_code, const std::string& pubkey_hex,
                const std::string& ip_port, const std::string& device_name, bool view_only);
    // VIV-186: the refusal when nobody can be asked.
    void refuse(uint64_t key);
    // Viewers put to the window and not answered yet.  Touched from the host
    // thread (ask, viewer gone) and the link thread (answer, window gone).
    std::mutex                   asked_mu_;
    std::unordered_set<uint64_t> asked_;

    DesktopFollower follower_;
    std::atomic<bool> stop_{false};
    std::atomic<bool> watcher_done_{false};
    std::thread watcher_;
    std::shared_ptr<host::HostApprovalGate> gate_;
    std::string identity_path_;
    uint64_t last_sync_ms_ = 0;
    // VIV-152: servers from machine policy (kept here: the loop config only
    // holds pointers), and the access_psk watch that makes a password changed
    // with --set-access-password --machine apply without a restart.
    std::string rendezvous_;
    std::string relay_;
    std::string psk_path_;
    uint64_t psk_stamp_ = 0;
    std::atomic<bool> has_psk_{false};   // psk_stamp_ != 0, for the link thread
    uint64_t last_psk_check_ms_ = 0;
    std::atomic<bool> psk_reload_{false};

    // VIV-195: chat and file transfers reach the signed-in user's window
    // through link_; their files go to that user's Downloads, and nowhere
    // while nobody is signed in.  Re-checked every few seconds, because a
    // sign-in or sign-out happens inside our session without restarting us.
    void follow_user();
    std::shared_ptr<ChatBridge> chat_;
    std::shared_ptr<FileBridge> files_;
    std::atomic<int>            viewers_{0};
    std::unique_ptr<AgentLink>  link_;
    std::wstring                user_sid_;
    bool                        user_known_ = false;
    uint64_t                    last_user_check_ms_ = 0;

    // VIV-201: the clipboard, served from the Win32 clipboard of our own
    // window station (see service_clipboard.h for why not over link_).
    // Shared only while someone is signed in and the Default desktop has
    // input; the reason it is not is logged once per change.
    void follow_clipboard_policy();
    std::shared_ptr<ClipboardBridge>  clipboard_;
    std::unique_ptr<ServiceClipboard> clipboard_sync_;
    const char*                       clipboard_refusal_ = nullptr;
    bool                              clipboard_state_known_ = false;
};

} // namespace vivora::win

#endif // VIVORA_WINDOWS
