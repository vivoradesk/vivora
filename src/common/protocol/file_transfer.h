// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#pragma once

#include <cstdint>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace vivora::protocol {

// File transfer between viewer and host (VIV-39).
//
// Everything rides the one sealed UDP socket as PacketType::FileTransfer, so
// this engine supplies what TCP would have: in-order delivery by byte
// offset, acks, retransmission and congestion control.  One engine per peer;
// it both sends and receives, and transfers in either direction can run at
// the same time.
//
// Rate (VIV-194): the sender paces at the delivery rate the receiver
// actually achieves, measured from acks (the BBR idea), not at whatever rate
// last saw no loss.  Random loss -- Wi-Fi drops and reorders all the time --
// costs a retransmission, not half the speed.  What does slow it down is a
// queue: the cycle probes 25% above the measured rate for one phase and
// drains below it for the next, and backs off further while the round-trip
// time sits well above its minimum, so a transfer does not build a standing
// queue in front of the video.
//
// Messages (first byte = kind, integers little-endian):
//   OFFER        id(4) size(8) tag(8) name_len(2) name     sender -> receiver
//   ACCEPT       id(4) offset(8)                            receiver -> sender
//   REJECT       id(4) reason                               receiver -> sender
//   DATA         id(4) seq(4) offset(8) bytes               sender -> receiver
//   ACK          id(4) received(8) have(8) seq(4) n(1) n x [start(8) end(8)]
//                                                           receiver -> sender
//     received: everything below is on disk.  have: unique bytes held,
//     in order or not (the delivery counter).  seq: the latest DATA that
//     arrived (RTT and rate sample).  Then up to MAX_HOLES missing ranges
//     above `received`, so the sender resends only what is gone.
//   DONE         id(4) status(1)                            receiver -> sender
//   CANCEL_SEND  id(4)                                      sender -> receiver
//   CANCEL_RECV  id(4)                                      receiver -> sender
//
// Ids are chosen by the sender; incoming and outgoing transfers live in
// separate tables, and every kind has one direction, so the two sides' ids
// never collide.
//
// Resume: the receiver writes "<name>.<tag>.vivora-part" next to the final
// file, where tag is derived from the file's size and modification time.  A
// later OFFER of the same file finds the part file and ACCEPTs from its
// length.  The final file gets a unique name ("report (1).pdf").
//
// Not thread-safe.  Times are caller-supplied monotonic milliseconds; the
// owner calls tick() often (every loop iteration) and feeds every received
// payload to on_packet().
class FileTransferEngine {
public:
    enum Kind : uint8_t {
        OFFER = 1, ACCEPT = 2, REJECT = 3, DATA = 4, ACK = 5, DONE = 6,
        CANCEL_SEND = 7, CANCEL_RECV = 8,
    };

    // Data bytes per packet.  DATA carries 4 more header bytes than before
    // the seq field existed, so the chunk shrank by 4 to keep the datagram
    // the same size.
    static constexpr size_t   CHUNK            = 1146;
    static constexpr uint64_t RECV_WINDOW      = 16u << 20;  // out-of-order buffer cap
    static constexpr size_t   MAX_HOLES        = 16;    // missing ranges per ACK
    static constexpr int64_t  OFFER_RESEND_MS  = 500;
    static constexpr int64_t  OFFER_TIMEOUT_MS = 30000;  // nobody answered
    static constexpr int64_t  STALL_TIMEOUT_MS = 20000;  // no progress at all
    static constexpr double   RATE_START       = 4.0e6;  // bytes/s, before any measurement
    static constexpr double   RATE_MIN         = 256.0e3;
    static constexpr double   RATE_MAX         = 125.0e6;  // 1 Gbit/s

    // What the sending side of one transfer currently believes (tests, logs).
    struct SendStats {
        double   pacing_bps   = 0;   // bytes/s
        double   bw_bps       = 0;   // measured delivery rate, bytes/s
        double   min_rtt_ms   = 0;
        double   srtt_ms      = 0;
        uint64_t sent_bytes   = 0;   // including retransmissions
        uint64_t retx_bytes   = 0;
        bool     startup      = true;
    };
    bool send_stats(uint32_t id, SendStats& out) const;

    struct Event {
        enum Type { Offered, Started, Progress, Completed, Failed, Cancelled };
        Type        type      = Progress;
        uint32_t    id        = 0;
        bool        incoming  = false;
        std::string name;          // file name (as sent; sanitised when incoming)
        uint64_t    size      = 0;
        uint64_t    done      = 0;  // bytes delivered so far
        std::string path;          // incoming: final path once Completed
        std::string error;         // Failed / Cancelled
    };

    using SendFn = std::function<void(const std::vector<uint8_t>&)>;

    explicit FileTransferEngine(SendFn send);
    ~FileTransferEngine();

    // Where incoming files go, and whether they are accepted at all.  With
    // receiving off every OFFER is rejected.
    void set_receive_dir(const std::string& utf8_dir) { receive_dir_ = utf8_dir; }
    void set_allow_receive(bool on) { allow_receive_ = on; }
    bool allow_receive() const { return allow_receive_; }

    // Start sending a file (UTF-8 path).  Returns the transfer id, or 0 with
    // `error` set if the file can't be opened.
    uint32_t send_file(const std::string& utf8_path, int64_t now_ms,
                       std::string* error = nullptr);

    // Cancel one transfer, either direction.  Unknown ids are ignored.
    void cancel(uint32_t id, bool incoming);
    // Cancel everything (session ending).  Part files stay for a resume.
    void cancel_all(const std::string& reason);

    void on_packet(const uint8_t* data, size_t len, int64_t now_ms);
    void tick(int64_t now_ms);

    std::vector<Event> take_events();
    bool active() const { return !out_.empty() || !in_.empty(); }

    // The user's Downloads folder from the environment (USERPROFILE / HOME),
    // for hosts that have no Qt to ask.
    static std::string default_download_dir();

    // Exposed for tests.
    static std::string sanitize_name(const std::string& name);
    static std::string unique_path(const std::string& dir, const std::string& name);

private:
    struct Outgoing;
    struct Incoming;

    void send_msg(Kind kind, uint32_t id, const uint8_t* body, size_t body_len);
    void send_data(Outgoing& o, uint64_t offset, int64_t now_ms);
    void send_ack(Incoming& in, int64_t now_ms);
    void pace(Outgoing& o, int64_t now_ms);
    void fail_out(uint32_t id, const std::string& why, bool cancelled);
    void fail_in(uint32_t id, const std::string& why, bool cancelled, bool tell_peer);
    void handle_offer(uint32_t id, const uint8_t* p, size_t n, int64_t now_ms);
    void handle_data(uint32_t id, const uint8_t* p, size_t n, int64_t now_ms);
    void handle_ack(uint32_t id, const uint8_t* p, size_t n, int64_t now_ms);
    void flush_in_order(Incoming& in);
    void finish_in(uint32_t id);
    void push(Event e) { events_.push_back(std::move(e)); }

    SendFn                                   send_;
    std::string                              receive_dir_;
    bool                                     allow_receive_ = false;
    uint32_t                                 next_id_;
    std::map<uint32_t, std::unique_ptr<Outgoing>> out_;
    std::map<uint32_t, std::unique_ptr<Incoming>> in_;
    // Ids of incoming transfers already finished, with their status, so a
    // repeated last DATA (our DONE was lost) is answered again.
    std::map<uint32_t, uint8_t>              finished_in_;
    std::vector<Event>                       events_;
};

} // namespace vivora::protocol
