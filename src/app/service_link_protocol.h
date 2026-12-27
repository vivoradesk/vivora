// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace vivora::svclink {

// The pipe between the Windows service's agent and the Vivora window of the
// person signed in on that console (VIV-195).  The agent hosts as SYSTEM and
// has no window; whatever a viewer sends the person at the machine -- chat,
// files -- and what they answer travels over this pipe.
//
// Framing: u32 length (little-endian) + body.  The body is one Msg with
// every field present, whatever the type: the messages are few and small,
// and one layout keeps the codec trivial to get right.
//   type(1) client_key(8) size(8) done(8) id(4) count(4) incoming(1)
//   ev_type(1) then five strings from, text, name, path, error, each u32
//   length + UTF-8.
enum class MsgType : uint8_t {
    // agent -> window
    ChatIn     = 1,    // from, text
    FileEvent  = 2,    // a host::HostFileEvent, flattened
    Viewers    = 3,    // count: approved viewers attached right now
    // VIV-186: a viewer with no password and no trust wants in.  The person
    // at the machine answers in the window, as for the app's own host.
    //   client_key = the approval-gate key, name = peer code, path = pubkey
    //   hex, text = ip:port, from = device name, incoming = view-only asked
    ApprovalAsk       = 4,
    ApprovalWithdrawn = 5,  // client_key: that viewer left; drop the prompt
    // window -> agent
    ChatOut    = 10,   // text
    FileSend   = 11,   // path: offer this file to every viewer
    FileCancel = 12,   // client_key, id, incoming
    // VIV-186: the answer to ApprovalAsk.  client_key; incoming = 1 accept,
    // 0 decline; count = the grant, kGrant* bits.
    ApprovalReply = 13,
};

struct Msg {
    MsgType     type = MsgType::ChatIn;
    uint64_t    client_key = 0;
    uint64_t    size = 0;
    uint64_t    done = 0;
    uint32_t    id = 0;
    uint32_t    count = 0;
    uint8_t     incoming = 0;
    uint8_t     ev_type = 0;     // FileTransferEngine::Event::Type
    std::string from, text, name, path, error;
};

// ApprovalReply grant bits (host::CapabilityGrant).
constexpr uint32_t kGrantInput     = 1u << 0;
constexpr uint32_t kGrantClipboard = 1u << 1;
constexpr uint32_t kGrantAudio     = 1u << 2;
constexpr uint32_t kGrantFiles     = 1u << 3;

constexpr size_t kMaxFrame  = 64 * 1024;
constexpr size_t kMaxString = 16 * 1024;

inline void put_le(std::vector<uint8_t>& v, uint64_t x, int bytes) {
    for (int i = 0; i < bytes; ++i) v.push_back(static_cast<uint8_t>(x >> (8 * i)));
}

inline uint64_t get_le(const uint8_t* p, int bytes) {
    uint64_t x = 0;
    for (int i = 0; i < bytes; ++i) x |= static_cast<uint64_t>(p[i]) << (8 * i);
    return x;
}

// One framed message.  Strings longer than kMaxString are cut (on a UTF-8
// boundary) so a frame always fits kMaxFrame.
inline std::vector<uint8_t> encode(const Msg& m) {
    std::vector<uint8_t> b;
    b.reserve(64);
    put_le(b, 0, 4);   // length, patched below
    b.push_back(static_cast<uint8_t>(m.type));
    put_le(b, m.client_key, 8);
    put_le(b, m.size, 8);
    put_le(b, m.done, 8);
    put_le(b, m.id, 4);
    put_le(b, m.count, 4);
    b.push_back(m.incoming);
    b.push_back(m.ev_type);
    for (const std::string* s : {&m.from, &m.text, &m.name, &m.path, &m.error}) {
        size_t n = std::min(s->size(), kMaxString);
        while (n > 0 && n < s->size() && (static_cast<uint8_t>((*s)[n]) & 0xC0) == 0x80) --n;
        put_le(b, n, 4);
        b.insert(b.end(), s->begin(), s->begin() + static_cast<std::ptrdiff_t>(n));
    }
    const uint64_t body = b.size() - 4;
    for (int i = 0; i < 4; ++i) b[i] = static_cast<uint8_t>(body >> (8 * i));
    return b;
}

// Reassembles frames from a byte stream.  A malformed or oversized frame
// puts it in the error state for good: the caller drops the connection.
class Decoder {
public:
    void feed(const uint8_t* data, size_t len) {
        if (!bad_) buf_.insert(buf_.end(), data, data + len);
    }

    bool next(Msg& out) {
        if (bad_ || buf_.size() < 4) return false;
        const size_t len = static_cast<size_t>(get_le(buf_.data(), 4));
        if (len > kMaxFrame || len < 55) { bad_ = true; return false; }
        if (buf_.size() < 4 + len) return false;
        const uint8_t* p   = buf_.data() + 4;
        const uint8_t* end = p + len;
        Msg m;
        m.type       = static_cast<MsgType>(p[0]);
        m.client_key = get_le(p + 1, 8);
        m.size       = get_le(p + 9, 8);
        m.done       = get_le(p + 17, 8);
        m.id         = static_cast<uint32_t>(get_le(p + 25, 4));
        m.count      = static_cast<uint32_t>(get_le(p + 29, 4));
        m.incoming   = p[33];
        m.ev_type    = p[34];
        p += 35;
        for (std::string* s : {&m.from, &m.text, &m.name, &m.path, &m.error}) {
            if (end - p < 4) { bad_ = true; return false; }
            const size_t n = static_cast<size_t>(get_le(p, 4));
            p += 4;
            if (n > kMaxString || static_cast<size_t>(end - p) < n) { bad_ = true; return false; }
            s->assign(reinterpret_cast<const char*>(p), n);
            p += n;
        }
        if (p != end) { bad_ = true; return false; }
        buf_.erase(buf_.begin(), buf_.begin() + static_cast<std::ptrdiff_t>(4 + len));
        out = std::move(m);
        return true;
    }

    bool bad() const { return bad_; }

private:
    std::vector<uint8_t> buf_;
    bool bad_ = false;
};

} // namespace vivora::svclink
