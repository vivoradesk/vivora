// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#pragma once

#ifdef VIVORA_WINDOWS

#include "app/win_service/desktop_follower.h"
#include "host/session/host_approval_gate.h"

#include <atomic>
#include <memory>
#include <string>
#include <thread>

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
    void decide(uint64_t key, const std::string& pubkey_hex, const std::string& ip_port);

    DesktopFollower follower_;
    std::atomic<bool> stop_{false};
    std::atomic<bool> watcher_done_{false};
    std::thread watcher_;
    std::shared_ptr<host::HostApprovalGate> gate_;
    std::string identity_path_;
    uint64_t last_sync_ms_ = 0;
};

} // namespace vivora::win

#endif // VIVORA_WINDOWS
