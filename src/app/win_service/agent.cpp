// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#ifdef VIVORA_WINDOWS

#include "app/win_service/agent.h"
#include "app/host_loop.h"
#include "app/win_service/machine_store.h"
#include "app/win_service/service.h"
#include "common/utils/log.h"

#include <windows.h>

namespace vivora::win {

namespace {
constexpr const char* TAG = "Agent";
// How often the loop re-checks the input desktop. A UAC prompt or Win+L
// shows up within this long; the check itself costs microseconds.
constexpr uint64_t kDesktopPollMs = 100;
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

    gate_ = std::make_shared<host::HostApprovalGate>();
    gate_->set_callback([this](uint64_t key, const std::string&, const std::string& pubkey_hex,
                               const std::string& ip_port, const std::string&) {
        decide(key, pubkey_hex, ip_port);
    });
    return true;
}

void AgentContext::decide(uint64_t key, const std::string& pubkey_hex,
                          const std::string& ip_port) {
    // Re-read every time: an admin editing the file takes effect on the next
    // connection, and a removed key is out at once.
    const auto trusted = load_trusted_peers();
    if (trusted.count(pubkey_hex)) {
        gate_->set_grant(key, host::CapabilityGrant{true, true, true, false});
        gate_->set_state(key, host::ApprovalState::Approved);
        log::info(TAG, "Trusted viewer %.16s… from %s let in", pubkey_hex.c_str(), ip_port.c_str());
    } else {
        // Nobody is guaranteed to be at the machine to approve, so an unknown
        // viewer is refused outright.
        gate_->set_state(key, host::ApprovalState::Rejected);
        log::warn(TAG, "Unknown viewer %s from %s refused (not in trusted_peers.txt)",
                  pubkey_hex.c_str(), ip_port.c_str());
    }
}

void AgentContext::apply(HostLoopConfig& cfg) {
    cfg.host_identity_path = identity_path_;
    cfg.approval_gate      = gate_;
    cfg.stop_flag          = &stop_;
    cfg.per_tick = [this] {
        const uint64_t now = GetTickCount64();
        if (now - last_sync_ms_ < kDesktopPollMs) return;
        last_sync_ms_ = now;
        // A move drops DXGI's duplication on its own (ACCESS_LOST); the next
        // capture re-creates it on the desktop this thread is now on.
        follower_.sync();
    };
}

} // namespace vivora::win

#endif // VIVORA_WINDOWS
