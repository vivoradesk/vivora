// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#include "common/protocol/file_transfer.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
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
constexpr int64_t ACK_DELAY_MS      = 20;
constexpr int     ACK_EVERY_CHUNKS  = 8;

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
    uint64_t      next  = 0;        // next offset to send
    double        rate  = RATE_START;
    double        tokens = 0;
    int64_t       last_tick_ms = 0;
    int64_t       last_progress_ms = 0;   // acked last moved
    int64_t       last_rate_up_ms = 0;
    int64_t       last_loss_ms = 0;
    int64_t       last_event_ms = 0;
    int64_t       last_finish_poke_ms = 0;
    int           dup_acks = 0;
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

void FileTransferEngine::send_data(Outgoing& o, uint64_t offset) {
    const uint64_t len = std::min<uint64_t>(CHUNK, o.size - std::min(offset, o.size));
    std::vector<uint8_t> m;
    m.reserve(13 + len);
    m.push_back(DATA);
    put_u32(m, o.id);
    put_u64(m, offset);
    if (len) {
        const size_t at = m.size();
        m.resize(at + len);
        o.file.clear();
        o.file.seekg(static_cast<std::streamoff>(offset));
        o.file.read(reinterpret_cast<char*>(m.data() + at), static_cast<std::streamsize>(len));
        if (o.file.gcount() != static_cast<std::streamsize>(len)) {
            fail_out(o.id, "Couldn't read the file", false);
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

void FileTransferEngine::handle_ack(uint32_t id, uint64_t received, int64_t now_ms) {
    auto it = out_.find(id);
    if (it == out_.end()) return;
    Outgoing& o = *it->second;
    if (o.state == Outgoing::Offering) return;
    received = std::min(received, o.size);
    if (received > o.acked) {
        o.acked = received;
        o.last_progress_ms = now_ms;
        o.dup_acks = 0;
        if (o.next < o.acked) o.next = o.acked;
        if (o.acked == o.size) {
            o.state = Outgoing::Finishing;
            o.last_finish_poke_ms = now_ms;
        }
    } else if (received == o.acked && o.next > o.acked) {
        // A duplicate ack: the receiver has a hole at `acked`.  Three in a
        // row means that chunk was lost: resend it now instead of waiting
        // for the timeout, and slow down.
        if (++o.dup_acks == 3) {
            send_data(o, o.acked);
            if (now_ms - o.last_loss_ms > 200) {
                o.rate = std::max(RATE_MIN, o.rate * 0.7);
                o.last_loss_ms = now_ms;
            }
        }
    }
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
    if (receive_dir_.empty()) { reject("No folder to save files in"); return; }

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
    if (n < 8) return;
    Incoming& in = *it->second;
    const uint64_t offset = get_u64(p);
    const uint8_t* bytes  = p + 8;
    const size_t   len    = n - 8;
    in.last_data_ms = now_ms;
    if (offset + len > in.size) return;   // malformed

    if (offset + len <= in.received) {
        in.ack_now = true;                // a resend of something we have
    } else if (offset <= in.received) {
        const size_t skip = static_cast<size_t>(in.received - offset);
        in.file.write(reinterpret_cast<const char*>(bytes + skip),
                      static_cast<std::streamsize>(len - skip));
        in.received = offset + len;
        flush_in_order(in);
        if (++in.unacked >= ACK_EVERY_CHUNKS) in.ack_now = true;
    } else {
        // Ahead of a hole: keep it if it fits the window, and ack at once so
        // the sender sees the duplicate and fills the hole.
        if (offset + len - in.received <= RECV_WINDOW && !in.ooo.count(offset)) {
            in.ooo.emplace(offset, std::vector<uint8_t>(bytes, bytes + len));
            in.ooo_bytes += len;
        }
        in.ack_now = true;
    }
    if (!in.file) {
        fail_in(id, "Couldn't write the file", false, true);
        return;
    }
    if (in.received == in.size) finish_in(id);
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

    std::vector<uint8_t> b;
    put_u64(b, in.size);
    send_msg(ACK, id, b.data(), b.size());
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
            o.acked = o.next = std::min(get_u64(p), o.size);
            o.state = o.acked == o.size ? Outgoing::Finishing : Outgoing::Sending;
            o.last_progress_ms = o.last_rate_up_ms = o.last_tick_ms = now_ms;
            o.last_finish_poke_ms = now_ms;
            o.tokens = 0;
            Event e;
            e.type = Event::Started; e.id = id; e.incoming = false;
            e.name = o.name; e.size = o.size; e.done = o.acked;
            push(e);
            if (o.state == Outgoing::Finishing) send_data(o, o.size);
            break;
        }
        case REJECT:
            fail_out(id, n ? std::string(reinterpret_cast<const char*>(p), n)
                           : std::string("Refused"), false);
            break;
        case ACK:
            if (n >= 8) handle_ack(id, get_u64(p), now_ms);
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
                // Pace: earn tokens at the current rate, allow ~20 ms of burst.
                o.tokens = std::min(o.tokens + o.rate * dt / 1000.0,
                                    std::max(o.rate * 0.02, 4.0 * CHUNK));
                const double cwnd = std::max(64.0 * 1024, o.rate * 0.25);

                // Retransmission timeout: nothing acked for a while although
                // data is out.  Go back to the first gap and slow down hard.
                if (o.next > o.acked && now_ms - o.last_progress_ms > RTO_MS) {
                    o.next = o.acked;
                    o.rate = std::max(RATE_MIN, o.rate * 0.5);
                    o.last_loss_ms = now_ms;
                    o.last_progress_ms = now_ms - RTO_MS / 2;   // don't fire every tick
                    o.dup_acks = 0;
                }
                while (o.next < o.size && static_cast<double>(o.next - o.acked) < cwnd
                       && o.tokens >= 1.0) {
                    const uint64_t len = std::min<uint64_t>(CHUNK, o.size - o.next);
                    send_data(o, o.next);
                    if (!out_.count(kv.first)) break;
                    o.next += len;
                    o.tokens -= static_cast<double>(len);
                }
                // Probe for more bandwidth while nothing is being lost.
                if (now_ms - o.last_rate_up_ms >= 100 && now_ms - o.last_loss_ms > 300) {
                    o.rate = std::min(RATE_MAX, o.rate * 1.12 + 64.0 * 1024);
                    o.last_rate_up_ms = now_ms;
                }
                break;
            }

            case Outgoing::Finishing:
                // Everything is acked; waiting for DONE.  Poke with the last
                // chunk so a lost DONE gets repeated.
                if (now_ms - o.last_finish_poke_ms >= OFFER_RESEND_MS) {
                    send_data(o, o.size > CHUNK ? o.size - CHUNK : 0);
                    o.last_finish_poke_ms = now_ms;
                }
                break;
        }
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
        if (in.ack_now || (in.unacked > 0 && now_ms - in.last_ack_ms >= ACK_DELAY_MS)) {
            std::vector<uint8_t> b;
            put_u64(b, in.received);
            send_msg(ACK, in.id, b.data(), b.size());
            in.ack_now = false;
            in.unacked = 0;
            in.last_ack_ms = now_ms;
        }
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
