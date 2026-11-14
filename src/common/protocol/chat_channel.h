// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <string>
#include <vector>

namespace vivora::protocol {

// Text chat between the viewer and the person at the host (VIV-153).
//
// Messages ride the sealed UDP transport as PacketType::Chat, so they can be
// lost.  ChatChannel adds just enough on top: every message carries an id,
// the receiver acks it, and the sender resends until the ack arrives or it
// gives up.  The receiver remembers recent ids so a resend whose ack was lost
// is not shown twice.
//
// Payload layout (inside the sealed packet):
//   kind(1) | id(4, LE) | text (UTF-8, Message only, at most MAX_TEXT bytes)
//
// Not thread-safe; owned by the session that owns the socket.  Times are
// caller-supplied milliseconds from any monotonic clock.
class ChatChannel {
public:
    enum Kind : uint8_t { KIND_MESSAGE = 1, KIND_ACK = 2 };

    static constexpr size_t  MAX_TEXT    = 1024;  // fits one datagram with room to spare
    static constexpr int64_t RESEND_MS   = 400;
    static constexpr int     MAX_SENDS   = 15;    // ~6 s of trying, then drop
    static constexpr size_t  DEDUP_IDS   = 64;
    static constexpr size_t  MAX_PENDING = 32;    // oldest dropped past this

    ChatChannel();

    // Queue `text` (truncated to MAX_TEXT on a UTF-8 boundary) and return the
    // payload to send right away.  Empty text returns an empty payload.
    std::vector<uint8_t> send(const std::string& text, int64_t now_ms);

    // Feed a received payload.  `reply` gets the ack to send back (empty if
    // none).  Returns true and fills `text` only for a message not seen
    // before.
    bool receive(const uint8_t* data, size_t len,
                 std::vector<uint8_t>& reply, std::string& text);

    // Payloads to resend now.  Messages past MAX_SENDS are dropped and
    // counted in dropped().
    std::vector<std::vector<uint8_t>> due(int64_t now_ms);

    size_t   pending() const { return pending_.size(); }
    uint32_t dropped() const { return dropped_; }

    // Cut `text` to at most `max` bytes without splitting a UTF-8 sequence.
    static std::string truncate_utf8(const std::string& text, size_t max);

private:
    struct Pending {
        uint32_t             id;
        std::vector<uint8_t> payload;
        int64_t              last_sent_ms;
        int                  sends;
    };
    static std::vector<uint8_t> make_payload(Kind kind, uint32_t id,
                                             const std::string& text);
    bool seen(uint32_t id) const;

    uint32_t             next_id_;
    std::deque<Pending>  pending_;
    std::deque<uint32_t> recent_ids_;
    uint32_t             dropped_ = 0;
};

} // namespace vivora::protocol
