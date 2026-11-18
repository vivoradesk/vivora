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

static void put_header(std::vector<uint8_t>& p, uint8_t kind, uint32_t id) {
    p.push_back(kind);
    p.push_back(static_cast<uint8_t>(id));
    p.push_back(static_cast<uint8_t>(id >> 8));
    p.push_back(static_cast<uint8_t>(id >> 16));
    p.push_back(static_cast<uint8_t>(id >> 24));
}

std::vector<uint8_t> ChatChannel::make_ack(uint32_t id) {
    std::vector<uint8_t> p;
    p.reserve(5);
    put_header(p, KIND_ACK, id);
    return p;
}

std::vector<uint8_t> ChatChannel::make_message(uint32_t id, const std::string& from,
                                               const std::string& text) {
    std::vector<uint8_t> p;
    p.reserve(6 + from.size() + text.size());
    put_header(p, KIND_MESSAGE, id);
    p.push_back(static_cast<uint8_t>(from.size()));
    p.insert(p.end(), from.begin(), from.end());
    p.insert(p.end(), text.begin(), text.end());
    return p;
}

std::vector<uint8_t> ChatChannel::send(const std::string& text, int64_t now_ms,
                                       const std::string& from) {
    const std::string body = truncate_utf8(text, MAX_TEXT);
    if (body.empty()) return {};
    const uint32_t id = next_id_++;
    auto payload = make_message(id, truncate_utf8(from, MAX_FROM), body);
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
                          std::vector<uint8_t>& reply, std::string& text,
                          std::string* from) {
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
            if (len < 6) return false;
            const size_t from_len = data[5];
            if (from_len > MAX_FROM || 6 + from_len > len) return false;
            // Always ack, even a repeat: the repeat means our ack was lost.
            reply = make_ack(id);
            if (seen(id)) return false;
            recent_ids_.push_back(id);
            if (recent_ids_.size() > DEDUP_IDS) recent_ids_.pop_front();
            const char*  body     = reinterpret_cast<const char*>(data + 6 + from_len);
            const size_t body_len = len - 6 - from_len;
            text = truncate_utf8(std::string(body, body_len), MAX_TEXT);
            if (from) {
                *from = truncate_utf8(
                    std::string(reinterpret_cast<const char*>(data + 6), from_len), MAX_FROM);
            }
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
