// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#include "common/protocol/chat_channel.h"

#include <algorithm>
#include <random>

namespace vivora::protocol {

ChatChannel::ChatChannel() {
    // Random first id: the peer's dedup window outlives this object when one
    // side's session is rebuilt (a host that timed a viewer out and took it
    // back), and ids restarting at 1 would be swallowed as repeats.
    std::random_device rd;
    next_id_ = rd();
}

std::string ChatChannel::truncate_utf8(const std::string& text, size_t max) {
    if (text.size() <= max) return text;
    size_t cut = max;
    // Step back over continuation bytes (10xxxxxx) to the start of the
    // sequence that straddles the limit, and drop that whole sequence.
    while (cut > 0 && (static_cast<uint8_t>(text[cut]) & 0xC0) == 0x80) --cut;
    return text.substr(0, cut);
}

std::vector<uint8_t> ChatChannel::make_payload(Kind kind, uint32_t id,
                                               const std::string& text) {
    std::vector<uint8_t> p;
    p.reserve(5 + text.size());
    p.push_back(static_cast<uint8_t>(kind));
    p.push_back(static_cast<uint8_t>(id));
    p.push_back(static_cast<uint8_t>(id >> 8));
    p.push_back(static_cast<uint8_t>(id >> 16));
    p.push_back(static_cast<uint8_t>(id >> 24));
    p.insert(p.end(), text.begin(), text.end());
    return p;
}

std::vector<uint8_t> ChatChannel::send(const std::string& text, int64_t now_ms) {
    const std::string body = truncate_utf8(text, MAX_TEXT);
    if (body.empty()) return {};
    const uint32_t id = next_id_++;
    auto payload = make_payload(KIND_MESSAGE, id, body);
    if (pending_.size() >= MAX_PENDING) {
        pending_.pop_front();
        ++dropped_;
    }
    pending_.push_back(Pending{id, payload, now_ms, 1});
    return payload;
}

bool ChatChannel::seen(uint32_t id) const {
    return std::find(recent_ids_.begin(), recent_ids_.end(), id) != recent_ids_.end();
}

bool ChatChannel::receive(const uint8_t* data, size_t len,
                          std::vector<uint8_t>& reply, std::string& text) {
    reply.clear();
    if (!data || len < 5) return false;
    const uint32_t id = static_cast<uint32_t>(data[1])
                      | (static_cast<uint32_t>(data[2]) << 8)
                      | (static_cast<uint32_t>(data[3]) << 16)
                      | (static_cast<uint32_t>(data[4]) << 24);
    switch (data[0]) {
        case KIND_ACK:
            pending_.erase(std::remove_if(pending_.begin(), pending_.end(),
                               [id](const Pending& p) { return p.id == id; }),
                           pending_.end());
            return false;
        case KIND_MESSAGE: {
            // Always ack, even a repeat: the repeat means our ack was lost.
            reply = make_payload(KIND_ACK, id, std::string());
            if (seen(id)) return false;
            recent_ids_.push_back(id);
            if (recent_ids_.size() > DEDUP_IDS) recent_ids_.pop_front();
            const size_t n = std::min(len - 5, MAX_TEXT);
            text = truncate_utf8(std::string(reinterpret_cast<const char*>(data + 5),
                                             len - 5), n);
            return !text.empty();
        }
        default:
            return false;
    }
}

std::vector<std::vector<uint8_t>> ChatChannel::due(int64_t now_ms) {
    std::vector<std::vector<uint8_t>> out;
    for (auto it = pending_.begin(); it != pending_.end();) {
        if (now_ms - it->last_sent_ms < RESEND_MS) { ++it; continue; }
        if (it->sends >= MAX_SENDS) {
            it = pending_.erase(it);
            ++dropped_;
            continue;
        }
        it->last_sent_ms = now_ms;
        ++it->sends;
        out.push_back(it->payload);
        ++it;
    }
    return out;
}

} // namespace vivora::protocol
