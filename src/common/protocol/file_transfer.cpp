// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#include "common/protocol/file_transfer.h"
#include "common/utils/log.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <random>
#include <system_error>

namespace fs = std::filesystem;

namespace vivora::protocol {

namespace {

void put_u16(std::vector<uint8_t>& v, uint16_t x) {
    v.push_back(static_cast<uint8_t>(x));
    v.push_back(static_cast<uint8_t>(x >> 8));
}
void put_u32(std::vector<uint8_t>& v, uint32_t x) {
    for (int i = 0; i < 4; ++i) v.push_back(static_cast<uint8_t>(x >> (8 * i)));
}
void put_u64(std::vector<uint8_t>& v, uint64_t x) {
    for (int i = 0; i < 8; ++i) v.push_back(static_cast<uint8_t>(x >> (8 * i)));
}
uint16_t get_u16(const uint8_t* p) {
    return static_cast<uint16_t>(p[0] | (p[1] << 8));
}
uint32_t get_u32(const uint8_t* p) {
    uint32_t x = 0;
    for (int i = 0; i < 4; ++i) x |= static_cast<uint32_t>(p[i]) << (8 * i);
    return x;
}
uint64_t get_u64(const uint8_t* p) {
    uint64_t x = 0;
    for (int i = 0; i < 8; ++i) x |= static_cast<uint64_t>(p[i]) << (8 * i);
    return x;
}

uint64_t fnv1a(uint64_t h, const void* data, size_t n) {
    const auto* b = static_cast<const uint8_t*>(data);
    for (size_t i = 0; i < n; ++i) { h ^= b[i]; h *= 0x100000001b3ULL; }
    return h;
}

std::string hex64(uint64_t v) {
    char buf[17];
    std::snprintf(buf, sizeof(buf), "%016llx", static_cast<unsigned long long>(v));
    return buf;
}

constexpr int64_t PROGRESS_EVERY_MS = 250;
constexpr int64_t ACK_DELAY_MS      = 10;
// Acked straight from the receive path every this many chunks, so the
// sender's rate samples do not depend on how often the owner ticks.
constexpr int     ACK_EVERY_CHUNKS  = 16;
constexpr int64_t STATS_LOG_MS      = 2000;
// Probe cycle: one phase above the measured rate, one below to drain what
// the probe queued, then six at it.
constexpr double  kGains[8] = {1.25, 0.75, 1.0, 1.0, 1.0, 1.0, 1.0, 1.0};
constexpr double  kStartupGain = 2.5;

} // namespace

// ── state ─────────────────────────────────────────────────────────────────────

struct FileTransferEngine::Outgoing {
    enum State { Offering, Sending, Finishing };
    uint32_t      id = 0;
    std::string   name;
    fs::path      path;
    uint64_t      size = 0;
    uint64_t      tag  = 0;
    std::ifstream file;
    State         state = Offering;
    int64_t       offered_ms = 0;
    int64_t       last_offer_ms = 0;
    uint64_t      acked = 0;        // peer has everything below this
    uint64_t      next  = 0;        // next new offset to send
    uint64_t      base  = 0;        // where sending started (resume point)
    uint64_t      have  = 0;        // peer's unique bytes, in order or not
    double        rate  = RATE_START;
    double        tokens = 0;
    int64_t       last_tick_ms = 0;
    int64_t       last_progress_ms = 0;   // acked last moved
    int64_t       last_rto_ms = 0;
    int64_t       last_event_ms = 0;
    int64_t       last_finish_poke_ms = 0;
    int64_t       last_log_ms = 0;
    bool          read_error = false;

    // One record per DATA packet still unanswered, by seq (contiguous).
    // delivered/delivered_ms/first_sent_ms are the connection's delivery
    // state when it was sent; the ack that echoes it turns them into a
    // delivery-rate sample.
    struct Sent {
        uint32_t seq;
        int64_t  send_ms;
        uint64_t delivered;
        int64_t  delivered_ms;
        int64_t  first_sent_ms;
    };
    std::deque<Sent> sent;
    uint32_t      next_seq = 1;
    uint64_t      c_delivered = 0;
    int64_t       c_delivered_ms = 0;
    int64_t       c_first_sent_ms = 0;

    // When each chunk in the window was last sent, so a reported hole is
    // resent only once the copy already on its way had time to arrive.
    std::vector<int64_t> chunk_sent_ms;
    std::vector<std::pair<uint64_t, uint64_t>> holes;   // from the last ACK

    // Delivery-rate and RTT estimates.
    std::deque<std::pair<int64_t, double>> bw_samples;   // (ms, bytes/s)
    double        bw = 0;
    double        min_rtt = -1;     // ms
    int64_t       min_rtt_ms = 0;   // when min_rtt was taken
    double        srtt = 0;         // ms
    double        rttvar = 0;       // ms, mean deviation from srtt
    // What stopped the send loop, per tick since the last stats line.
    int           lim_pace = 0, lim_cwnd = 0, lim_rwnd = 0;
    bool          startup = true;
    double        round_bw = 0;
    int           flat_rounds = 0;
    int64_t       round_start_ms = 0;
    int           phase = 0;
    int64_t       phase_start_ms = 0;
    double        phase_rtt_min = -1;   // best RTT since this phase/round began

    uint64_t      sent_bytes = 0;
    uint64_t      retx_bytes = 0;

    size_t ring_index(uint64_t offset) const {
        return static_cast<size_t>(((offset - base) / CHUNK) % chunk_sent_ms.size());
    }
};

struct FileTransferEngine::Incoming {
    uint32_t      id = 0;
    std::string   name;            // sanitised
    uint64_t      size = 0;
    fs::path      part;
    std::fstream  file;
    uint64_t      received = 0;    // everything below this is on disk
    std::map<uint64_t, std::vector<uint8_t>> ooo;   // offset -> bytes
    uint64_t      ooo_bytes = 0;
    int64_t       last_data_ms = 0;
    int64_t       last_ack_ms = 0;
    int64_t       last_event_ms = 0;
    int           unacked = 0;
    bool          ack_now = false;
    uint32_t      last_seq = 0;    // latest DATA that arrived, echoed in ACKs
};

FileTransferEngine::FileTransferEngine(SendFn send) : send_(std::move(send)) {
    std::random_device rd;
    next_id_ = rd() | 1u;
}

FileTransferEngine::~FileTransferEngine() = default;

// ── helpers ───────────────────────────────────────────────────────────────────

std::string FileTransferEngine::sanitize_name(const std::string& name) {
    // Keep only the last path component, whichever separator the sender's OS
    // used — a peer must never pick the directory a file lands in.
    std::string base = name;
    const size_t cut = base.find_last_of("/\\");
    if (cut != std::string::npos) base = base.substr(cut + 1);

    std::string out;
    out.reserve(base.size());
    for (unsigned char c : base) {
        if (c < 0x20 || std::strchr("<>:\"/\\|?*", c)) out.push_back('_');
        else out.push_back(static_cast<char>(c));
    }
    while (!out.empty() && (out.back() == '.' || out.back() == ' ')) out.pop_back();
    while (!out.empty() && out.front() == ' ') out.erase(out.begin());
    if (out.empty() || out == "..") out = "file";

    // Windows reserved device names, with or without an extension.
    std::string stem = out.substr(0, out.find('.'));
    for (auto& ch : stem) ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
    static const char* const kReserved[] = {
        "CON", "PRN", "AUX", "NUL",
        "COM1", "COM2", "COM3", "COM4", "COM5", "COM6", "COM7", "COM8", "COM9",
        "LPT1", "LPT2", "LPT3", "LPT4", "LPT5", "LPT6", "LPT7", "LPT8", "LPT9",
    };
    for (const char* r : kReserved)
        if (stem == r) { out = "_" + out; break; }

    // Cap the length on a UTF-8 boundary, keeping the extension.
    constexpr size_t kMax = 180;
    if (out.size() > kMax) {
        const size_t dot = out.rfind('.');
        std::string ext = (dot != std::string::npos && out.size() - dot <= 16) ? out.substr(dot) : "";
        size_t keep = kMax - ext.size();
        while (keep > 0 && (static_cast<uint8_t>(out[keep]) & 0xC0) == 0x80) --keep;
        out = out.substr(0, keep) + ext;
    }
    return out;
}

std::string FileTransferEngine::default_download_dir() {
#ifdef _WIN32
    const char* home = std::getenv("USERPROFILE");
#else
    const char* home = std::getenv("HOME");
#endif
    if (!home || !*home) return std::string();
    return (fs::u8path(home) / "Downloads").u8string();
}

std::string FileTransferEngine::unique_path(const std::string& dir, const std::string& name) {
    const fs::path d = fs::u8path(dir);
    fs::path candidate = d / fs::u8path(name);
    std::error_code ec;
    if (!fs::exists(candidate, ec)) return candidate.u8string();
    const fs::path n = fs::u8path(name);
    const std::string stem = n.stem().u8string();
    const std::string ext  = n.extension().u8string();
    for (int i = 1; i < 10000; ++i) {
        candidate = d / fs::u8path(stem + " (" + std::to_string(i) + ")" + ext);
        if (!fs::exists(candidate, ec)) return candidate.u8string();
    }
    std::random_device rd;
    return (d / fs::u8path(stem + " (" + hex64((uint64_t(rd()) << 32) | rd()) + ")" + ext)).u8string();
}

void FileTransferEngine::send_msg(Kind kind, uint32_t id, const uint8_t* body, size_t body_len) {
    std::vector<uint8_t> m;
    m.reserve(5 + body_len);
    m.push_back(kind);
    put_u32(m, id);
    if (body_len) m.insert(m.end(), body, body + body_len);
    send_(m);
}

void FileTransferEngine::send_data(Outgoing& o, uint64_t offset, int64_t now_ms) {
    const uint64_t len = std::min<uint64_t>(CHUNK, o.size - std::min(offset, o.size));
    // Nothing in flight: the delivery clock restarts here, or the first
    // sample after an idle gap would average the gap in.
    if (o.sent.empty()) o.c_first_sent_ms = o.c_delivered_ms = now_ms;
    const uint32_t seq = o.next_seq++;
    o.sent.push_back({seq, now_ms, o.c_delivered, o.c_delivered_ms, o.c_first_sent_ms});
    if (o.sent.size() > 200000) o.sent.pop_front();   // acks stopped coming; keep it bounded
    if (!o.chunk_sent_ms.empty() && offset >= o.base) o.chunk_sent_ms[o.ring_index(offset)] = now_ms;
    o.sent_bytes += len;

    std::vector<uint8_t> m;
    m.reserve(17 + len);
    m.push_back(DATA);
    put_u32(m, o.id);
    put_u32(m, seq);
    put_u64(m, offset);
    if (len) {
        const size_t at = m.size();
        m.resize(at + len);
        o.file.clear();
        o.file.seekg(static_cast<std::streamoff>(offset));
        o.file.read(reinterpret_cast<char*>(m.data() + at), static_cast<std::streamsize>(len));
        if (o.file.gcount() != static_cast<std::streamsize>(len)) {
            // Reported by the caller: failing here would erase `o` while
            // tick() is iterating the table.
            o.read_error = true;
            return;
        }
    }
    send_(m);
}

// ── sending ───────────────────────────────────────────────────────────────────

uint32_t FileTransferEngine::send_file(const std::string& utf8_path, int64_t now_ms,
                                       std::string* error) {
    auto o = std::make_unique<Outgoing>();
    o->path = fs::u8path(utf8_path);
    std::error_code ec;
    if (!fs::is_regular_file(o->path, ec)) {
        if (error) *error = "Not a file";
        return 0;
    }
    o->size = fs::file_size(o->path, ec);
    if (ec) { if (error) *error = "Can't read the file size"; return 0; }
    o->file.open(o->path, std::ios::binary);
    if (!o->file) { if (error) *error = "Can't open the file"; return 0; }

    o->name = o->path.filename().u8string();
    // Resume tag: the same file (name, size, modification time) maps to the
    // same part file on the receiver.
    const auto mtime = fs::last_write_time(o->path, ec).time_since_epoch().count();
    uint64_t h = 0xcbf29ce484222325ULL;
    h = fnv1a(h, &o->size, sizeof(o->size));
    h = fnv1a(h, &mtime, sizeof(mtime));
    h = fnv1a(h, o->name.data(), o->name.size());
    o->tag = h;

    const uint32_t id = next_id_;
    next_id_ += 2;
    if (next_id_ == 0) next_id_ = 1;
    o->id = id;
    o->offered_ms = o->last_offer_ms = o->last_tick_ms = now_ms;

    std::vector<uint8_t> body;
    put_u64(body, o->size);
    put_u64(body, o->tag);
    const std::string nm = o->name.size() > 1000 ? o->name.substr(0, 1000) : o->name;
    put_u16(body, static_cast<uint16_t>(nm.size()));
    body.insert(body.end(), nm.begin(), nm.end());
    send_msg(OFFER, id, body.data(), body.size());

    Event e;
    e.type = Event::Offered; e.id = id; e.incoming = false;
    e.name = o->name; e.size = o->size;
    push(e);
    out_[id] = std::move(o);
    return id;
}

void FileTransferEngine::fail_out(uint32_t id, const std::string& why, bool cancelled) {
    auto it = out_.find(id);
    if (it == out_.end()) return;
    Event e;
    e.type = cancelled ? Event::Cancelled : Event::Failed;
    e.id = id; e.incoming = false;
    e.name = it->second->name; e.size = it->second->size; e.done = it->second->acked;
    e.error = why;
    push(e);
    out_.erase(it);
}

void FileTransferEngine::handle_ack(uint32_t id, const uint8_t* p, size_t n, int64_t now_ms) {
    auto it = out_.find(id);
    if (it == out_.end()) return;
    Outgoing& o = *it->second;
    if (o.state == Outgoing::Offering || n < 21) return;
    const uint64_t received = std::min(get_u64(p), o.size);
    const uint64_t have     = std::min(get_u64(p + 8), o.size);
    const uint32_t echo     = get_u32(p + 16);
    const size_t   nholes   = std::min<size_t>(p[20], MAX_HOLES);

    if (received > o.acked) {
        o.acked = received;
        o.last_progress_ms = now_ms;
        if (o.next < o.acked) o.next = o.acked;
        if (o.acked == o.size) {
            o.state = Outgoing::Finishing;
            o.last_finish_poke_ms = now_ms;
        }
    }
    if (have > o.have) o.have = have;

    o.holes.clear();
    for (size_t i = 0; i < nholes && 21 + (i + 1) * 16 <= n; ++i) {
        const uint64_t s = get_u64(p + 21 + i * 16);
        const uint64_t e = std::min(get_u64(p + 29 + i * 16), o.next);
        if (s < e && s >= o.acked) o.holes.emplace_back(s, e);
    }

    // RTT and delivery-rate sample from the packet this ack echoes.  Seqs
    // are contiguous, so its record sits at a fixed distance from the front.
    if (!o.sent.empty() && echo >= o.sent.front().seq && echo <= o.sent.back().seq) {
        const size_t idx = echo - o.sent.front().seq;
        const Outgoing::Sent s = o.sent[idx];
        o.sent.erase(o.sent.begin(), o.sent.begin() + static_cast<std::ptrdiff_t>(idx) + 1);

        const double rtt = static_cast<double>(now_ms - s.send_ms);
        if (o.srtt > 0) o.rttvar = o.rttvar * 0.75 + std::abs(rtt - o.srtt) * 0.25;
        o.srtt = o.srtt > 0 ? o.srtt * 0.875 + rtt * 0.125 : rtt;
        if (o.min_rtt < 0 || rtt <= o.min_rtt || now_ms - o.min_rtt_ms > 10000) {
            o.min_rtt = rtt;
            o.min_rtt_ms = now_ms;
        }
        if (o.phase_rtt_min < 0 || rtt < o.phase_rtt_min) o.phase_rtt_min = rtt;

        const int64_t interval = std::max(s.send_ms - s.first_sent_ms, now_ms - s.delivered_ms);
        if (o.have > s.delivered && interval >= 2) {
            const double sample = static_cast<double>(o.have - s.delivered) * 1000.0
                                / static_cast<double>(interval);
            o.bw_samples.emplace_back(now_ms, sample);
        }
        o.c_delivered    = o.have;
        o.c_delivered_ms = now_ms;
        o.c_first_sent_ms = s.send_ms;
    }
}

void FileTransferEngine::pace(Outgoing& o, int64_t now_ms) {
    // Bandwidth: the best delivery rate seen over the last few round trips
    // (at least 200 ms, at most a second), so one slow sample does not drag
    // the rate down and a real drop is believed within a second.
    const int64_t window = std::clamp<int64_t>(static_cast<int64_t>(o.min_rtt * 10), 200, 1000);
    while (!o.bw_samples.empty() && now_ms - o.bw_samples.front().first > window)
        o.bw_samples.pop_front();
    o.bw = 0;
    for (const auto& s : o.bw_samples) o.bw = std::max(o.bw, s.second);

    const int64_t round = std::max<int64_t>(static_cast<int64_t>(o.srtt), 20);
    if (o.startup) {
        // Grow until three rounds in a row bring no 25% gain (the pipe is
        // full), or a whole round never saw the RTT near its floor (we are
        // already queueing).
        if (now_ms - o.round_start_ms >= round) {
            o.round_start_ms = now_ms;
            const bool queued = o.phase_rtt_min >= 0 && o.min_rtt >= 0
                             && o.phase_rtt_min > o.min_rtt + std::max(10.0, o.min_rtt * 0.5);
            o.phase_rtt_min = -1;
            if (!queued && o.bw > o.round_bw * 1.25) { o.round_bw = o.bw; o.flat_rounds = 0; }
            else if (o.bw > 0 && (queued || ++o.flat_rounds >= 3)) {
                o.startup = false;
                o.phase = 1;                 // drain what startup queued first
                o.phase_start_ms = now_ms;
            }
        }
        o.rate = o.bw > 0 ? std::max(RATE_START, o.bw * kStartupGain) : RATE_START;
    } else {
        const int64_t phase_len = std::max<int64_t>(static_cast<int64_t>(o.min_rtt), 25);
        if (now_ms - o.phase_start_ms >= phase_len) {
            o.phase = (o.phase + 1) % 8;
            o.phase_start_ms = now_ms;
            o.phase_rtt_min = -1;
        }
        // No backing off on a high RTT alone: on Wi-Fi the delay wanders by
        // tens of milliseconds on its own, and a sender that reads that as
        // its own queue gives way for good and sinks to a crawl (VIV-194
        // retest: 1 MB/s on a gigabit LAN).  The 0.75 phase drains what the
        // probe queued, and the window below bounds the rest.
        o.rate = o.bw * kGains[o.phase];
    }
    o.rate = std::clamp(o.rate, RATE_MIN, RATE_MAX);
}

bool FileTransferEngine::send_stats(uint32_t id, SendStats& out) const {
    auto it = out_.find(id);
    if (it == out_.end()) return false;
    const Outgoing& o = *it->second;
    out.pacing_bps = o.rate;
    out.bw_bps     = o.bw;
    out.min_rtt_ms = std::max(0.0, o.min_rtt);
    out.srtt_ms    = o.srtt;
    out.sent_bytes = o.sent_bytes;
    out.retx_bytes = o.retx_bytes;
    out.startup    = o.startup;
    return true;
}

// ── receiving ─────────────────────────────────────────────────────────────────

void FileTransferEngine::handle_offer(uint32_t id, const uint8_t* p, size_t n, int64_t now_ms) {
    if (auto f = finished_in_.find(id); f != finished_in_.end()) {
        send_msg(DONE, id, &f->second, 1);
        return;
    }
    if (auto it = in_.find(id); it != in_.end()) {
        // Our ACCEPT was lost; say it again.
        std::vector<uint8_t> b;
        put_u64(b, it->second->received);
        send_msg(ACCEPT, id, b.data(), b.size());
        return;
    }
    if (n < 18) return;
    const uint64_t size = get_u64(p);
    const uint64_t tag  = get_u64(p + 8);
    const uint16_t nlen = get_u16(p + 16);
    if (n < 18u + nlen) return;
    const std::string raw_name(reinterpret_cast<const char*>(p + 18), nlen);

    auto reject = [&](const std::string& why) {
        send_msg(REJECT, id, reinterpret_cast<const uint8_t*>(why.data()), why.size());
    };
    if (!allow_receive_) { reject("File transfer is not allowed"); return; }
    // Empty: nobody is signed in to receive files (the Windows service at the
    // sign-in screen, VIV-195), or a host with no home folder at all.
    if (receive_dir_.empty()) { reject("Nobody is signed in there to receive files"); return; }

    auto in = std::make_unique<Incoming>();
    in->id   = id;
    in->name = sanitize_name(raw_name);
    in->size = size;

    std::error_code ec;
    const fs::path dir = fs::u8path(receive_dir_);
    fs::create_directories(dir, ec);
    in->part = dir / fs::u8path(in->name + "." + hex64(tag).substr(0, 8) + ".vivora-part");

    uint64_t resume = 0;
    if (fs::exists(in->part, ec)) {
        resume = fs::file_size(in->part, ec);
        if (ec || resume > size) resume = 0;
    }
    if (resume > 0) {
        in->file.open(in->part, std::ios::binary | std::ios::in | std::ios::out);
        if (in->file) in->file.seekp(static_cast<std::streamoff>(resume));
    }
    if (!in->file.is_open() || resume == 0) {
        in->file.close();
        in->file.clear();
        resume = 0;
        in->file.open(in->part, std::ios::binary | std::ios::out | std::ios::trunc);
    }
    if (!in->file) { reject("Can't write to the download folder"); return; }

    in->received = resume;
    in->last_data_ms = in->last_ack_ms = in->last_event_ms = now_ms;

    std::vector<uint8_t> b;
    put_u64(b, resume);
    send_msg(ACCEPT, id, b.data(), b.size());

    Event e;
    e.type = Event::Offered; e.id = id; e.incoming = true;
    e.name = in->name; e.size = size; e.done = resume;
    push(e);
    e.type = Event::Started;
    push(e);

    const bool already_complete = resume == size;
    in_[id] = std::move(in);
    if (already_complete) finish_in(id);
}

void FileTransferEngine::flush_in_order(Incoming& in) {
    for (auto it = in.ooo.begin(); it != in.ooo.end();) {
        if (it->first > in.received) break;
        const uint64_t end = it->first + it->second.size();
        if (end > in.received) {
            const size_t skip = static_cast<size_t>(in.received - it->first);
            in.file.write(reinterpret_cast<const char*>(it->second.data() + skip),
                          static_cast<std::streamsize>(it->second.size() - skip));
            in.received = end;
        }
        in.ooo_bytes -= it->second.size();
        it = in.ooo.erase(it);
    }
}

void FileTransferEngine::handle_data(uint32_t id, const uint8_t* p, size_t n, int64_t now_ms) {
    if (auto f = finished_in_.find(id); f != finished_in_.end()) {
        send_msg(DONE, id, &f->second, 1);
        return;
    }
    auto it = in_.find(id);
    if (it == in_.end()) {
        // We don't know this transfer (we restarted, or cancelled it): tell
        // the sender to stop.
        send_msg(CANCEL_RECV, id, nullptr, 0);
        return;
    }
    if (n < 12) return;
    Incoming& in = *it->second;
    const uint32_t seq    = get_u32(p);
    const uint64_t offset = get_u64(p + 4);
    const uint8_t* bytes  = p + 12;
    const size_t   len    = n - 12;
    in.last_data_ms = now_ms;
    if (offset + len > in.size) return;   // malformed
    in.last_seq = seq;

    if (offset + len <= in.received) {
        in.ack_now = true;                // a resend of something we have
    } else if (offset <= in.received) {
        const size_t skip = static_cast<size_t>(in.received - offset);
        in.file.write(reinterpret_cast<const char*>(bytes + skip),
                      static_cast<std::streamsize>(len - skip));
        in.received = offset + len;
        flush_in_order(in);
    } else if (offset + len - in.received <= RECV_WINDOW && !in.ooo.count(offset)) {
        // Ahead of a hole: keep it; the next ack lists the hole.
        in.ooo.emplace(offset, std::vector<uint8_t>(bytes, bytes + len));
        in.ooo_bytes += len;
    }
    if (!in.file) {
        fail_in(id, "Couldn't write the file", false, true);
        return;
    }
    if (in.received == in.size) { finish_in(id); return; }
    if (++in.unacked >= ACK_EVERY_CHUNKS) send_ack(in, now_ms);
}

void FileTransferEngine::send_ack(Incoming& in, int64_t now_ms) {
    std::vector<uint8_t> b;
    b.reserve(21 + MAX_HOLES * 16);
    put_u64(b, in.received);
    put_u64(b, in.received + in.ooo_bytes);
    put_u32(b, in.last_seq);
    const size_t count_at = b.size();
    b.push_back(0);
    uint8_t holes = 0;
    uint64_t at = in.received;
    for (const auto& kv : in.ooo) {
        if (holes >= MAX_HOLES) break;
        if (kv.first > at) {
            put_u64(b, at);
            put_u64(b, kv.first);
            ++holes;
        }
        at = std::max(at, kv.first + kv.second.size());
    }
    b[count_at] = holes;
    send_msg(ACK, in.id, b.data(), b.size());
    in.ack_now = false;
    in.unacked = 0;
    in.last_ack_ms = now_ms;
}

void FileTransferEngine::finish_in(uint32_t id) {
    auto it = in_.find(id);
    if (it == in_.end()) return;
    Incoming& in = *it->second;
    in.file.flush();
    in.file.close();
    std::error_code ec;
    const std::string final_path = unique_path(receive_dir_, in.name);
    fs::rename(in.part, fs::u8path(final_path), ec);
    const uint8_t status = ec ? 1 : 0;
    finished_in_[id] = status;
    if (finished_in_.size() > 256) finished_in_.erase(finished_in_.begin());

    send_ack(in, in.last_data_ms);
    send_msg(DONE, id, &status, 1);

    Event e;
    e.id = id; e.incoming = true; e.name = in.name; e.size = in.size; e.done = in.size;
    if (status == 0) {
        e.type = Event::Completed;
        e.path = final_path;
    } else {
        e.type = Event::Failed;
        e.error = "Couldn't save the file";
    }
    push(e);
    in_.erase(it);
}

void FileTransferEngine::fail_in(uint32_t id, const std::string& why, bool cancelled,
                                 bool tell_peer) {
    auto it = in_.find(id);
    if (it == in_.end()) return;
    if (tell_peer) send_msg(CANCEL_RECV, id, nullptr, 0);
    Event e;
    e.type = cancelled ? Event::Cancelled : Event::Failed;
    e.id = id; e.incoming = true;
    e.name = it->second->name; e.size = it->second->size; e.done = it->second->received;
    e.error = why;
    push(e);
    it->second->file.close();
    in_.erase(it);
}

// ── public control ────────────────────────────────────────────────────────────

void FileTransferEngine::cancel(uint32_t id, bool incoming) {
    if (incoming) {
        auto it = in_.find(id);
        if (it == in_.end()) return;
        const fs::path part = it->second->part;
        fail_in(id, "Cancelled", true, true);
        std::error_code ec;
        fs::remove(part, ec);   // a deliberate cancel: no resume
    } else {
        if (!out_.count(id)) return;
        send_msg(CANCEL_SEND, id, nullptr, 0);
        fail_out(id, "Cancelled", true);
    }
}

void FileTransferEngine::cancel_all(const std::string& reason) {
    std::vector<uint32_t> ids;
    for (auto& kv : out_) ids.push_back(kv.first);
    for (uint32_t id : ids) fail_out(id, reason, true);
    ids.clear();
    for (auto& kv : in_) ids.push_back(kv.first);
    for (uint32_t id : ids) fail_in(id, reason, true, false);   // part files stay
}

void FileTransferEngine::on_packet(const uint8_t* data, size_t len, int64_t now_ms) {
    if (!data || len < 5) return;
    const Kind kind = static_cast<Kind>(data[0]);
    const uint32_t id = get_u32(data + 1);
    const uint8_t* p = data + 5;
    const size_t   n = len - 5;
    switch (kind) {
        case OFFER: handle_offer(id, p, n, now_ms); break;
        case DATA:  handle_data(id, p, n, now_ms);  break;
        case ACCEPT: {
            auto it = out_.find(id);
            if (it == out_.end() || n < 8) break;
            Outgoing& o = *it->second;
            if (o.state != Outgoing::Offering) break;
            o.acked = o.next = o.base = o.have = std::min(get_u64(p), o.size);
            o.state = o.acked == o.size ? Outgoing::Finishing : Outgoing::Sending;
            o.last_progress_ms = o.last_tick_ms = o.round_start_ms = now_ms;
            o.last_finish_poke_ms = o.last_log_ms = now_ms;
            o.c_delivered = o.have;
            o.c_delivered_ms = o.c_first_sent_ms = now_ms;
            o.chunk_sent_ms.assign(RECV_WINDOW / CHUNK + 2, 0);
            o.tokens = 0;
            Event e;
            e.type = Event::Started; e.id = id; e.incoming = false;
            e.name = o.name; e.size = o.size; e.done = o.acked;
            push(e);
            if (o.state == Outgoing::Finishing) send_data(o, o.size, now_ms);
            break;
        }
        case REJECT:
            fail_out(id, n ? std::string(reinterpret_cast<const char*>(p), n)
                           : std::string("Refused"), false);
            break;
        case ACK:
            handle_ack(id, p, n, now_ms);
            break;
        case DONE: {
            auto it = out_.find(id);
            if (it == out_.end()) break;
            if (n >= 1 && p[0] == 0) {
                Event e;
                e.type = Event::Completed; e.id = id; e.incoming = false;
                e.name = it->second->name; e.size = it->second->size; e.done = e.size;
                push(e);
                out_.erase(it);
            } else {
                fail_out(id, "The other side couldn't save the file", false);
            }
            break;
        }
        case CANCEL_SEND:
            fail_in(id, "Cancelled by the sender", true, false);
            break;
        case CANCEL_RECV:
            fail_out(id, "Cancelled by the receiver", true);
            break;
        default:
            break;
    }
}

void FileTransferEngine::tick(int64_t now_ms) {
    // Outgoing.
    std::vector<std::pair<uint32_t, std::string>> failed;
    for (auto& kv : out_) {
        Outgoing& o = *kv.second;
        switch (o.state) {
            case Outgoing::Offering:
                if (now_ms - o.offered_ms > OFFER_TIMEOUT_MS) {
                    failed.emplace_back(o.id, "The other side didn't answer");
                } else if (now_ms - o.last_offer_ms >= OFFER_RESEND_MS) {
                    std::vector<uint8_t> body;
                    put_u64(body, o.size);
                    put_u64(body, o.tag);
                    const std::string nm = o.name.size() > 1000 ? o.name.substr(0, 1000) : o.name;
                    put_u16(body, static_cast<uint16_t>(nm.size()));
                    body.insert(body.end(), nm.begin(), nm.end());
                    send_msg(OFFER, o.id, body.data(), body.size());
                    o.last_offer_ms = now_ms;
                }
                break;

            case Outgoing::Sending: {
                const int64_t dt = std::max<int64_t>(0, now_ms - o.last_tick_ms);
                o.last_tick_ms = now_ms;
                pace(o, now_ms);
                // Earn tokens at the pacing rate.  The bucket holds one tick's
                // worth (up to 40 ms): owners tick every frame or so, and a
                // smaller bucket would silently cap the rate below `rate`.
                const double bucket = std::max(o.rate * std::clamp<int64_t>(dt, 5, 40) / 1000.0,
                                               8.0 * CHUNK);
                o.tokens = std::min(o.tokens + o.rate * dt / 1000.0, bucket);
                // In flight: one bandwidth-delay product plus 20 ms for acks
                // that arrive in batches once per owner tick (twice that in
                // startup).  The delay is the smoothed RTT when that is
                // higher: a window sized for the floor alone starves itself
                // whenever Wi-Fi delay wanders up, each smaller delivery
                // sample then shrinking the window further.
                const double bdp_s = std::max(std::max(o.min_rtt, 0.0) + 20.0, o.srtt + 10.0) / 1000.0;
                double cwnd = o.bw > 0 ? o.bw * bdp_s * (o.startup ? 2.0 : 1.0) + 16.0 * CHUNK
                                       : 256.0 * 1024;
                cwnd = std::max(cwnd, 64.0 * 1024);

                // Nothing acked for a long while although data is out: the
                // acks themselves may be lost, or the path died.  Resend the
                // first missing chunk and measure again from scratch.
                const int64_t rto = std::clamp<int64_t>(static_cast<int64_t>(o.srtt * 3) + 50, 200, 1000);
                const bool rto_fired = o.next > o.acked && now_ms - o.last_progress_ms > rto
                                    && now_ms - o.last_rto_ms > rto;
                if (rto_fired) {
                    o.last_rto_ms = now_ms;
                    o.holes.assign(1, {o.acked, std::min(o.acked + CHUNK, o.next)});
                    o.bw_samples.clear();
                    o.bw = 0;
                    o.startup = true;
                    o.round_bw = 0;
                    o.flat_rounds = 0;
                    o.rate = RATE_START;
                    o.tokens = std::max(o.tokens, static_cast<double>(CHUNK));
                }

                // Resend holes the receiver reported, once the copy already
                // sent had time to arrive (reordering is not loss).
                const int64_t reorder = static_cast<int64_t>(o.srtt * 1.25) + 10;
                for (const auto& h : o.holes) {
                    uint64_t off = o.base + (h.first - o.base) / CHUNK * CHUNK;
                    for (; off < h.second && o.tokens >= 1.0; off += CHUNK) {
                        const int64_t last = o.chunk_sent_ms[o.ring_index(off)];
                        if (!rto_fired && now_ms - last < reorder) continue;
                        const uint64_t len = std::min<uint64_t>(CHUNK, o.size - off);
                        send_data(o, off, now_ms);
                        if (o.read_error) break;
                        o.retx_bytes += len;
                        o.tokens -= static_cast<double>(len);
                    }
                    if (o.read_error || o.tokens < 1.0) break;
                }
                if (o.read_error) break;

                // New data, within the congestion window and the receiver's
                // out-of-order buffer.
                while (o.next < o.size && o.tokens >= 1.0
                       && static_cast<double>(o.next - std::min(o.have, o.next)) < cwnd
                       && o.next + CHUNK - o.acked <= RECV_WINDOW) {
                    const uint64_t len = std::min<uint64_t>(CHUNK, o.size - o.next);
                    send_data(o, o.next, now_ms);
                    if (o.read_error) break;
                    o.next += len;
                    o.tokens -= static_cast<double>(len);
                }
                if (o.read_error) break;
                if (o.next < o.size) {
                    if (o.next + CHUNK - o.acked > RECV_WINDOW) ++o.lim_rwnd;
                    else if (static_cast<double>(o.next - std::min(o.have, o.next)) >= cwnd) ++o.lim_cwnd;
                    else ++o.lim_pace;
                }

                if (now_ms - o.last_log_ms >= STATS_LOG_MS) {
                    o.last_log_ms = now_ms;
                    log::info("FileXfer",
                              "send %08x: %.1f%% done, pacing %.1f MB/s, bw %.1f MB/s, "
                              "rtt %.0f/%.0f+-%.0f ms, resent %.1f%%, ticks limited by "
                              "pace/cwnd/rwnd %d/%d/%d%s",
                              o.id, o.size ? 100.0 * static_cast<double>(o.acked) / static_cast<double>(o.size) : 100.0,
                              o.rate / 1e6, o.bw / 1e6, std::max(0.0, o.min_rtt), o.srtt, o.rttvar,
                              o.sent_bytes ? 100.0 * static_cast<double>(o.retx_bytes) / static_cast<double>(o.sent_bytes) : 0.0,
                              o.lim_pace, o.lim_cwnd, o.lim_rwnd, o.startup ? ", startup" : "");
                    o.lim_pace = o.lim_cwnd = o.lim_rwnd = 0;
                }
                break;
            }

            case Outgoing::Finishing:
                // Everything is acked; waiting for DONE.  Poke with the last
                // chunk so a lost DONE gets repeated.
                if (now_ms - o.last_finish_poke_ms >= OFFER_RESEND_MS) {
                    send_data(o, o.size > CHUNK ? o.size - CHUNK : 0, now_ms);
                    o.last_finish_poke_ms = now_ms;
                }
                break;
        }
        if (o.read_error) { failed.emplace_back(o.id, "Couldn't read the file"); continue; }
        if (o.state != Outgoing::Offering && now_ms - o.last_progress_ms > STALL_TIMEOUT_MS)
            failed.emplace_back(o.id, "The connection stalled");
        if (o.state == Outgoing::Sending && now_ms - o.last_event_ms >= PROGRESS_EVERY_MS) {
            o.last_event_ms = now_ms;
            Event e;
            e.type = Event::Progress; e.id = o.id; e.incoming = false;
            e.name = o.name; e.size = o.size; e.done = o.acked;
            push(e);
        }
    }
    for (auto& f : failed) {
        if (out_.count(f.first)) send_msg(CANCEL_SEND, f.first, nullptr, 0);
        fail_out(f.first, f.second, false);
    }

    // Incoming.
    std::vector<uint32_t> stalled;
    for (auto& kv : in_) {
        Incoming& in = *kv.second;
        if (in.ack_now || (in.unacked > 0 && now_ms - in.last_ack_ms >= ACK_DELAY_MS))
            send_ack(in, now_ms);
        if (now_ms - in.last_data_ms > STALL_TIMEOUT_MS) stalled.push_back(in.id);
        if (now_ms - in.last_event_ms >= PROGRESS_EVERY_MS) {
            in.last_event_ms = now_ms;
            Event e;
            e.type = Event::Progress; e.id = in.id; e.incoming = true;
            e.name = in.name; e.size = in.size; e.done = in.received;
            push(e);
        }
    }
    for (uint32_t id : stalled) fail_in(id, "The connection stalled", false, true);
}

std::vector<FileTransferEngine::Event> FileTransferEngine::take_events() {
    std::vector<Event> out;
    out.swap(events_);
    return out;
}

} // namespace vivora::protocol
