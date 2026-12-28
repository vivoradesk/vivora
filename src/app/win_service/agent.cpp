// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#ifdef VIVORA_WINDOWS

#include "app/win_service/agent.h"
#include "app/host_loop.h"
#include "app/win_service/machine_store.h"
#include "app/win_service/provisioning.h"
#include "app/win_service/service.h"
#include "app/win_service/user_session.h"
#include "common/crypto/access_password.h"
#include "common/crypto/host_identity.h"
#include "common/utils/log.h"
#include "common/utils/policy.h"

#include <windows.h>

#include <cstring>

namespace vivora::win {

namespace {
constexpr const char* TAG = "Agent";
// How often the loop re-checks the input desktop. A UAC prompt or Win+L
// shows up within this long; the check itself costs microseconds.
constexpr uint64_t kDesktopPollMs = 100;
constexpr uint64_t kPskPollMs     = 2000;
constexpr uint64_t kUserPollMs    = 2000;
// The same managed endpoints the GUI defaults to (settings.cpp).
constexpr const char* kDefaultRendezvous = "rdv.vivora.dev:7000";
constexpr const char* kDefaultRelay      = "relay.vivora.dev:7100";

// Last-write time of `path`, 0 when it does not exist.
uint64_t file_stamp(const std::string& path) {
    WIN32_FILE_ATTRIBUTE_DATA fa{};
    if (!GetFileAttributesExA(path.c_str(), GetFileExInfoStandard, &fa)) return 0;
    return (static_cast<uint64_t>(fa.ftLastWriteTime.dwHighDateTime) << 32)
         | fa.ftLastWriteTime.dwLowDateTime;
}
} // namespace

AgentContext::~AgentContext() {
    watcher_done_.store(true);
    if (watcher_.joinable()) watcher_.join();
}

bool AgentContext::begin() {
    if (!ensure_machine_dir()) return false;
    log::set_file(machine_path("agent.log").c_str());
    log::info(TAG, "Agent starting in session %lu", WTSGetActiveConsoleSessionId());

    identity_path_ = machine_path("host_key");
    if (GetFileAttributesA(identity_path_.c_str()) != INVALID_FILE_ATTRIBUTES
        && !is_admin_owned(identity_path_)) {
        // Whoever wrote this key could impersonate the machine. Refuse rather
        // than overwrite it: an admin should look at how it got there.
        log::error(TAG, "%s is not owned by SYSTEM or Administrators; refusing to host",
                   identity_path_.c_str());
        return false;
    }

    // VIV-152: load (or make) the machine identity now rather than leaving it
    // to the host loop, so the installer's password can be bound to it and
    // the peer code published before the first viewer arrives.
    {
        crypto::KeyPair id;
        if (!crypto::load_or_create_host_identity(id, identity_path_)) {
            log::error(TAG, "Cannot load or create %s", identity_path_.c_str());
            return false;
        }
        psk_path_ = crypto::access_psk_path_for(identity_path_);
        consume_provisioned_password(id, psk_path_);
        publish_machine_info(id);
        id.wipe();
    }
    psk_stamp_ = file_stamp(psk_path_);
    has_psk_.store(psk_stamp_ != 0);
    publish_access_password_state(psk_stamp_ != 0);

    follower_.sync();
    last_sync_ms_ = GetTickCount64();

    watcher_ = std::thread([this] {
        HANDLE ev = OpenEventW(SYNCHRONIZE, FALSE, kAgentStopEvent);
        if (!ev) {
            log::warn(TAG, "No stop event (%lu); running without one", GetLastError());
            return;
        }
        while (!watcher_done_.load()) {
            if (WaitForSingleObject(ev, 250) == WAIT_OBJECT_0) {
                log::info(TAG, "Stop requested by the service");
                stop_.store(true);
                break;
            }
        }
        CloseHandle(ev);
    });

    // VIV-195: the pipe to the signed-in user's window, and their Downloads.
    chat_  = std::make_shared<ChatBridge>();
    files_ = std::make_shared<FileBridge>();
    link_  = std::make_unique<AgentLink>(chat_, files_, &viewers_);
    // VIV-186: the person at the machine answers for viewers we don't know.
    link_->on_approval_reply = [this](uint64_t key, bool accept, uint32_t g) {
        {
            std::lock_guard<std::mutex> lock(asked_mu_);
            if (!asked_.erase(key)) return;   // answered already, or gone
        }
        if (accept) {
            gate_->set_grant(key, host::CapabilityGrant{
                (g & svclink::kGrantInput) != 0, (g & svclink::kGrantClipboard) != 0,
                (g & svclink::kGrantAudio) != 0, (g & svclink::kGrantFiles) != 0});
            gate_->set_state(key, host::ApprovalState::Approved);
            log::info(TAG, "Viewer at key=%llu accepted at the machine (grants %u)",
                      static_cast<unsigned long long>(key), g);
        } else {
            gate_->set_state(key, host::ApprovalState::Rejected);
            log::info(TAG, "Viewer at key=%llu declined at the machine",
                      static_cast<unsigned long long>(key));
        }
    };
    link_->on_window_lost = [this] {
        std::unordered_set<uint64_t> lost;
        {
            std::lock_guard<std::mutex> lock(asked_mu_);
            lost.swap(asked_);
        }
        for (uint64_t key : lost) refuse(key);
        if (!lost.empty())
            log::info(TAG, "Window closed with %zu viewer(s) unanswered; refused", lost.size());
    };
    DWORD session = 0;
    ProcessIdToSessionId(GetCurrentProcessId(), &session);
    follow_user();
    link_->start(session);

    // VIV-201: refused until the first tick has seen who is signed in and
    // which desktop has input.
    clipboard_      = std::make_shared<ClipboardBridge>();
    clipboard_sync_ = std::make_unique<ServiceClipboard>(clipboard_, &viewers_);
    clipboard_sync_->start();

    gate_ = std::make_shared<host::HostApprovalGate>();
    gate_->set_callback([this](uint64_t key, const std::string& peer_code,
                               const std::string& pubkey_hex, const std::string& ip_port,
                               const std::string& device_name, bool view_only) {
        decide(key, peer_code, pubkey_hex, ip_port, device_name, view_only);
    });
    // A viewer we asked about left before an answer: take the question down.
    gate_->set_ended_callback([this](uint64_t key) {
        {
            std::lock_guard<std::mutex> lock(asked_mu_);
            if (!asked_.erase(key)) return;
        }
        svclink::Msg m;
        m.type       = svclink::MsgType::ApprovalWithdrawn;
        m.client_key = key;
        link_->post(std::move(m));
    });
    // A viewer that got in with the access password skips it next time, as
    // with the GUI host's "Remember password devices" (on by default there
    // too).  An administrator can turn it off with RememberPasswordDevices=0.
    gate_->set_password_login_callback([this](uint64_t, const std::string&,
                                              const std::string& pubkey_hex,
                                              const std::string& ip_port,
                                              const std::string& device_name) {
        if (pubkey_hex.empty()) return;
        if (!policy::get_bool(policy::kRememberPasswordDevices, true)) return;
        if (remember_peer(pubkey_hex, psk_stamp_))
            log::info(TAG, "Remembered %s (%.16s…) from %s; no password next time",
                      device_name.empty() ? "viewer" : device_name.c_str(),
                      pubkey_hex.c_str(), ip_port.c_str());
    });
    return true;
}

void AgentContext::refuse(uint64_t key) {
    // Told to bring the access password when there is one (VIV-196), so
    // its window can ask for it.
    gate_->set_state(key, has_psk_.load() ? host::ApprovalState::PasswordRequired
                                          : host::ApprovalState::Rejected);
}

void AgentContext::decide(uint64_t key, const std::string& peer_code,
                          const std::string& pubkey_hex, const std::string& ip_port,
                          const std::string& device_name, bool view_only) {
    // Re-read every time: an admin editing the file takes effect on the next
    // connection, and a removed key is out at once.
    const bool trusted = load_trusted_peers().count(pubkey_hex) != 0;
    const bool remembered = !trusted
        && policy::get_bool(policy::kRememberPasswordDevices, true)
        && load_remembered_peers(psk_stamp_).count(pubkey_hex) != 0;
    DWORD session = 0;
    ProcessIdToSessionId(GetCurrentProcessId(), &session);
    if (trusted || remembered) {
        gate_->set_grant(key, host::CapabilityGrant{true, true, true, false});
        gate_->set_state(key, host::ApprovalState::Approved);
        log::info(TAG, "%s viewer %.16s… from %s let in",
                  trusted ? "Trusted" : "Remembered", pubkey_hex.c_str(), ip_port.c_str());
    } else if (link_ && link_->window_connected() && !user_sid_.empty()
               && follower_.current() == L"Default" && !session_locked(session)) {
        // The desktop name alone is not enough: Win+L shows the lock screen
        // on "Default" and only visits Winlogon for half a second, so the
        // question would sit unseen behind the lock screen until it timed out.
        // VIV-186: someone is signed in, at their own desktop, with Vivora
        // open: ask them, as the app does when it hosts.  The viewer waits
        // in Pending until the answer, or until it or the window goes.
        {
            std::lock_guard<std::mutex> lock(asked_mu_);
            asked_.insert(key);
        }
        svclink::Msg m;
        m.type       = svclink::MsgType::ApprovalAsk;
        m.client_key = key;
        m.name       = peer_code;
        m.path       = pubkey_hex;
        m.text       = ip_port;
        m.from       = device_name;
        m.incoming   = view_only ? 1 : 0;
        link_->post(std::move(m));
        log::info(TAG, "Unknown viewer %.16s… from %s: asking the signed-in user",
                  pubkey_hex.c_str(), ip_port.c_str());
    } else {
        // Nobody can answer: no window, nobody signed in, or the lock screen
        // (or a UAC prompt) has the input desktop.  Refuse outright.
        refuse(key);
        log::warn(TAG, "Unknown viewer %s from %s refused (nobody to ask, not in trusted_peers.txt)",
                  pubkey_hex.c_str(), ip_port.c_str());
    }
}

void AgentContext::follow_user() {
    DWORD session = 0;
    ProcessIdToSessionId(GetCurrentProcessId(), &session);
    SessionUser u;
    const bool signed_in = session_user(session, u);
    const std::wstring sid = signed_in ? u.sid : std::wstring();
    if (user_known_ && sid == user_sid_) return;
    user_known_ = true;
    user_sid_   = sid;
    if (link_) link_->set_user(sid);
    if (files_) {
        FileBridge::Command c;
        c.type = FileBridge::Command::SetReceiveDir;
        c.path = signed_in ? u.downloads : std::string();
        files_->push_command(std::move(c));
    }
    if (signed_in)
        log::info(TAG, "Signed-in user found; their files go to %s",
                  u.downloads.empty() ? "(no Downloads folder: refused)" : u.downloads.c_str());
    else
        log::info(TAG, "Nobody signed in; files from viewers are refused");
}

void AgentContext::follow_clipboard_policy() {
    const char* why = clipboard_refusal(!user_sid_.empty(), follower_.current());
    // By content: the standard leaves equal literals' addresses unspecified.
    const bool same = (why == nullptr) == (clipboard_refusal_ == nullptr)
                   && (why == nullptr || std::strcmp(why, clipboard_refusal_) == 0);
    if (clipboard_state_known_ && same) return;
    clipboard_state_known_ = true;
    clipboard_refusal_     = why;
    if (clipboard_sync_) clipboard_sync_->set_allowed(why == nullptr);
    if (why) log::info(TAG, "Clipboard not shared with viewers: %s", why);
    else     log::info(TAG, "Clipboard shared with viewers");
}

void AgentContext::apply(HostLoopConfig& cfg) {
    cfg.host_identity_path = identity_path_;
    cfg.chat               = chat_;
    cfg.files              = files_;
    cfg.clipboard          = clipboard_;
    cfg.client_count_out   = &viewers_;
    cfg.approval_gate      = gate_;
    cfg.stop_flag          = &stop_;
    cfg.access_password_reload_flag = &psk_reload_;

    // Servers: machine policy first, then what --install-service was given,
    // then the managed defaults.  Without a rendezvous the service would only
    // be reachable by IP on the LAN.
    if (auto v = policy::get_string(policy::kRendezvous))
        rendezvous_ = *v;
    else
        rendezvous_ = cfg.rendezvous_server ? cfg.rendezvous_server : kDefaultRendezvous;
    if (auto v = policy::get_string(policy::kRelay))
        relay_ = *v;
    else
        relay_ = cfg.relay_server ? cfg.relay_server : kDefaultRelay;
    cfg.rendezvous_server = rendezvous_.empty() ? nullptr : rendezvous_.c_str();
    cfg.relay_server      = relay_.empty() ? nullptr : relay_.c_str();
    log::info(TAG, "Rendezvous %s, relay %s",
              rendezvous_.empty() ? "(none)" : rendezvous_.c_str(),
              relay_.empty() ? "(none)" : relay_.c_str());

    cfg.per_tick = [this] {
        const uint64_t now = GetTickCount64();
        if (now - last_psk_check_ms_ >= kPskPollMs) {
            last_psk_check_ms_ = now;
            const uint64_t stamp = file_stamp(psk_path_);
            if (stamp != psk_stamp_) {
                psk_stamp_ = stamp;
                has_psk_.store(stamp != 0);
                psk_reload_.store(true);
                // Devices remembered under the old password must ask again.
                forget_remembered_peers();
                publish_access_password_state(stamp != 0);
                log::info(TAG, "access_psk changed; reloading the access password");
            }
        }
        if (now - last_user_check_ms_ >= kUserPollMs) {
            last_user_check_ms_ = now;
            follow_user();
        }
        if (now - last_sync_ms_ < kDesktopPollMs) return;
        last_sync_ms_ = now;
        // A move drops DXGI's duplication on its own (ACCESS_LOST); the next
        // capture re-creates it on the desktop this thread is now on.
        follower_.sync();
        follow_clipboard_policy();
    };
}

} // namespace vivora::win

#endif // VIVORA_WINDOWS
