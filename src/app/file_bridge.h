// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#pragma once

#include "host/session/host_session.h"

#include <mutex>
#include <string>
#include <vector>

namespace vivora {

// Thread-safe handoff of host-side file transfers between the GUI thread and
// the host loop that owns the session (VIV-39).  Same shape as
// ClipboardBridge: plain std mutex, no Qt, shared_ptr-owned by the GUI.
class FileBridge {
public:
    struct Command {
        // SetReceiveDir (VIV-195): where viewers' files go from now on;
        // empty path = refuse them (the service with nobody signed in).
        enum Type { Send, Cancel, SetReceiveDir } type = Send;
        std::string path;               // Send: UTF-8 path, offered to every viewer
        uint64_t    client_key = 0;     // Cancel
        uint32_t    id = 0;             // Cancel
        bool        incoming = false;   // Cancel
    };

    void push_command(Command c) {
        std::lock_guard<std::mutex> lock(mu_);
        if (commands_.size() < 256) commands_.push_back(std::move(c));
    }
    std::vector<Command> take_commands() {
        std::lock_guard<std::mutex> lock(mu_);
        std::vector<Command> out;
        out.swap(commands_);
        return out;
    }

    void push_events(std::vector<host::HostFileEvent> evs) {
        if (evs.empty()) return;
        std::lock_guard<std::mutex> lock(mu_);
        for (auto& e : evs)
            if (events_.size() < 4096) events_.push_back(std::move(e));
    }
    std::vector<host::HostFileEvent> take_events() {
        std::lock_guard<std::mutex> lock(mu_);
        std::vector<host::HostFileEvent> out;
        out.swap(events_);
        return out;
    }

private:
    std::mutex                        mu_;
    std::vector<Command>              commands_;
    std::vector<host::HostFileEvent>  events_;
};

} // namespace vivora
