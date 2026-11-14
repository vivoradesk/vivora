// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#pragma once

#include <mutex>
#include <string>
#include <vector>

namespace vivora {

// Thread-safe handoff of host-side chat messages between the GUI thread and
// the host loop that owns the session (VIV-153).  Same shape as
// ClipboardBridge, but a queue rather than a latest-wins slot: every message
// matters.
class ChatBridge {
public:
    struct Line {
        std::string from;
        std::string text;
    };

    // GUI -> loop: text the person at the host typed.
    void push_outbound(std::string text) {
        std::lock_guard<std::mutex> lock(mu_);
        if (outbound_.size() < kMaxQueued) outbound_.push_back(std::move(text));
    }
    std::vector<std::string> take_outbound() {
        std::lock_guard<std::mutex> lock(mu_);
        std::vector<std::string> out;
        out.swap(outbound_);
        return out;
    }

    // Loop -> GUI: what viewers sent.
    void push_inbound(Line line) {
        std::lock_guard<std::mutex> lock(mu_);
        if (inbound_.size() < kMaxQueued) inbound_.push_back(std::move(line));
    }
    std::vector<Line> take_inbound() {
        std::lock_guard<std::mutex> lock(mu_);
        std::vector<Line> out;
        out.swap(inbound_);
        return out;
    }

private:
    static constexpr size_t kMaxQueued = 256;
    std::mutex               mu_;
    std::vector<std::string> outbound_;
    std::vector<Line>        inbound_;
};

} // namespace vivora
