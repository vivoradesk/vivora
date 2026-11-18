// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <string>
#include <vector>

namespace vivora::protocol {

// Text chat between the person at the host and every viewer (VIV-153).  It is
// one shared conversation: the host relays each viewer's message to the
// other viewers, labelled with that viewer's device name.
//
// Messages ride the sealed UDP transport as PacketType::Chat, so they can be
// lost.  ChatChannel adds just enough on top: every message carries an id,
// the receiver acks it, and the sender resends until the ack arrives or it
// gives up.  The receiver remembers recent ids so a resend whose ack was lost
// is not shown twice.
//
// Payload layout (inside the sealed packet):
//   Message: kind(1) | id(4, LE) | from_len(1) | from | text
//   Ack:     kind(1) | id(4, LE)
// `from` (UTF-8, at most MAX_FROM bytes) is empty for the host's own words and
// for anything a viewer sends; when the host relays one viewer's message to
// the others it carries that viewer's device name.  The host never trusts a
// `from` that a viewer sends; it labels the message itself.  `text` is UTF-8,
// at most MAX_TEXT bytes.
//
// Not thread-safe; owned by the session that owns the socket.  Times are
// caller-supplied milliseconds from any monotonic clock.
class ChatChannel {
public:
    enum Kind : uint8_t { KIND_MESSAGE = 1, KIND_ACK = 2 };

    static constexpr size_t  MAX_TEXT    = 1024;  // fits one datagram with room to spare
    static constexpr size_t  MAX_FROM    = 64;
    static constexpr int64_t RESEND_MS   = 400;
    static constexpr int     MAX_SENDS   = 15;    // ~6 s of trying, then drop
    static constexpr size_t  DEDUP_IDS   = 64;
    static constexpr size_t  MAX_PENDING = 32;    // oldest dropped past this

    ChatChannel();

    // Queue `text` (truncated to MAX_TEXT on a UTF-8 boundary) and return the
    // payload to send right away.  `from` labels a relayed message (see the
    // layout above).  Empty text returns an empty payload.
    std::vector<uint8_t> send(const std::string& text, int64_t now_ms,
                              const std::string& from = std::string());

    // Feed a received payload.  `reply` gets the ack to send back (empty if
    // none).  Returns true and fills `text` (and `from`, when given) only for
    // a message not seen before.
    bool receive(const uint8_t* data, size_t len,
                 std::vector<uint8_t>& reply, std::string& text,
                 std::string* from = nullptr);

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
    static std::vector<uint8_t> make_ack(uint32_t id);
    static std::vector<uint8_t> make_message(uint32_t id, const std::string& from,
                                             const std::string& text);
    bool seen(uint32_t id) const;

    uint32_t             next_id_;
    std::deque<Pending>  pending_;
    std::deque<uint32_t> recent_ids_;
    uint32_t             dropped_ = 0;
};

} // namespace vivora::protocol
