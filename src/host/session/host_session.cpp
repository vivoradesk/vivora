// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#include "host/session/host_session.h"
#include "common/crypto/access_password.h"
#include "common/protocol/ltr_message.h"
#include "common/crypto/host_identity.h"
#include "common/crypto/packet_crypto.h"
#include "common/net/relay_protocol.h"
#include "common/net/rendezvous_protocol.h"
#include "common/net/stun_client.h"
#include "common/protocol/packet.h"
#include "common/protocol/input_event.h"
#include "common/utils/env.h"
#include "common/utils/log.h"
#include "common/utils/peer_code.h"
#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <chrono>
#include <thread>
#include <vector>

namespace vivora::host {

// Handshake magic: "VIVORA" + version byte
static const uint8_t HELLO_MAGIC[] = { 'D','E','S','K','B','E','A','M', 0x01 };
static const uint8_t HELLO_ACK[]   = { 'D','E','S','K','B','E','A','M', 0x01, 0x00 };

bool HostSession::start(uint16_t port) {
    // Load or mint the host's long-term Curve25519 keypair BEFORE binding —
    // if crypto setup fails we don't want a half-initialised session.
    if (!crypto::load_or_create_host_identity(host_identity_, host_identity_path_)) {
        log::error("HostSession", "Failed to load or create host identity");
        return false;
    }
    {
        const std::string code = peer_code::encode(host_identity_.public_key);
        log::info("HostSession", "Peer code: %s   (share this with your peer)",
                  code.c_str());
        log::info("HostSession", "Host public key: %s",
                  crypto::hex_encode(host_identity_.public_key, 32).c_str());
    }
    load_access_password();

    socket_ = net::IUdpSocket::create();
    if (!socket_) return false;

    // Try a few ports before giving up (VIV-19).  The usual reason the first
    // one is taken is another copy of Vivora already sharing, or a previous
    // session's socket the OS has not released yet -- neither of which the
    // user can do anything about except wait and retry, and nothing outside
    // depends on the number: peers learn the real port from the rendezvous
    // registration, which reports the socket we actually bound.
    //
    // In steps of two, because audio takes port + 1: stepping by one would
    // land the next attempt on our own audio port.
    constexpr int PORT_ATTEMPTS = 10;
    uint16_t bound = 0;
    for (int i = 0; i < PORT_ATTEMPTS; ++i) {
        const uint32_t candidate = static_cast<uint32_t>(port) + i * 2u;
        if (candidate > 65534u) break;          // no room left for port + 1
        if (socket_->bind(static_cast<uint16_t>(candidate))) {
            bound = static_cast<uint16_t>(candidate);
            break;
        }
        log::info("HostSession", "Port %u is busy, trying %u",
                  candidate, candidate + 2);
    }
    if (!bound) {
        log::error("HostSession", "Failed to bind port %u (and the %d after it)",
                   port, PORT_ATTEMPTS - 1);
        return false;
    }
    if (bound != port) {
        log::warn("HostSession", "Port %u was busy — listening on %u instead",
                  port, bound);
    }
    port_ = bound;
    port = bound;   // everything below (audio, logs) follows the real port

    socket_->set_nonblocking(true);
    socket_->set_sendbuf(512 * 1024);
    // 8 MB like the viewer: a file sent to us arrives at up to ~100 MB/s,
    // and poll() runs only between captures, which can be 15+ ms apart
    // (VIV-194).  Linux caps this at net.core.rmem_max unless raised.
    socket_->set_recvbuf(8 * 1024 * 1024);

    sender_ = std::make_unique<VideoSender>(*socket_);
    // Per-frame pooled FEC (VIV-82): one RS group per frame, parity as a % of
    // the frame — burst-resilient.  Opt-in while we validate; default legacy.
    if (const char* p = std::getenv("VIVORA_FEC_PERFRAME")) {
        if (std::atoi(p) != 0) {
            sender_->set_per_frame_fec(true);
            log::info("HostSession", "Per-frame pooled FEC enabled");
        }
    }
    if (const char* p = std::getenv("VIVORA_KF_PACE")) {
        if (std::atoi(p) != 0) {
            kf_pace_enabled_ = true;
            log::info("HostSession", "Keyframe send-pacing enabled");
        }
    }
    // VIV-82: enlarge the legacy FEC group.  At a fixed overhead %, a bigger
    // group recovers a bigger burst (K=10/M=5 → 5-pkt burst; K=24/M=12 → 12-pkt
    // burst).  A ~1ms WiFi glitch loses ~10 consecutive paced packets, which
    // wiped a whole K=10 group → P-frame freeze.  Default 24; tunable.  Only the
    // legacy path (per-frame computes K per frame).
    if (!sender_->per_frame_fec()) {
        int k = 24;
        if (const char* p = std::getenv("VIVORA_FEC_K")) {
            k = std::atoi(p);
            if (k < 4) k = 4; else if (k > 64) k = 64;
        }
        sender_->set_fec_group_size(static_cast<uint8_t>(k));
        log::info("HostSession", "Legacy FEC group size K=%d", k);
    }

    // VIV-82 burst-resilient FEC interleaving: split each frame into D groups and
    // transmit them round-robin so a consecutive-packet burst spreads across all
    // D groups (recoverable) instead of wiping one whole group.  ON by default
    // (D=6) — it made 10% bursty loss smooth in testing (~2x fps, no artifacts)
    // and the decoder needs no change.  Set VIVORA_FEC_INTERLEAVE=1 to disable.
    int interleave = 6;
    if (const char* p = std::getenv("VIVORA_FEC_INTERLEAVE")) {
        interleave = std::atoi(p);
        if (interleave < 1) interleave = 1; else if (interleave > 16) interleave = 16;
    }
    sender_->set_fec_interleave(static_cast<uint8_t>(interleave));
    log::info("HostSession", "FEC interleave depth D=%d", interleave);

    // Audio socket on port + 1.
    audio_socket_ = net::IUdpSocket::create();
    if (audio_socket_ && audio_socket_->bind(port + 1)) {
        audio_socket_->set_nonblocking(true);
        audio_socket_->set_sendbuf(256 * 1024);
        audio_socket_->set_recvbuf(256 * 1024);
        audio_sender_ = std::make_unique<AudioSender>(*audio_socket_);
        if (!audio_sender_->init(128000)) {
            log::warn("HostSession", "Audio encoder init failed — audio disabled");
            audio_sender_.reset();
            audio_socket_.reset();
        } else {
            log::info("HostSession", "Audio listening on port %u", port + 1);
        }
    } else {
        log::warn("HostSession", "Failed to bind audio port %u", port + 1);
        audio_socket_.reset();
    }

    input_injector_ = InputInjector::create();
    if (input_injector_ && pending_screen_w_ && pending_screen_h_) {
        input_injector_->set_screen_resolution(pending_screen_w_, pending_screen_h_);
        input_injector_->set_screen_origin(pending_origin_x_, pending_origin_y_);
    }
    state_ = SessionState::WaitingForClient;
    clients_.clear();
    new_client_flag_ = false;

    log::info("HostSession", "Listening on port %u", port);

    // STUN runs on the *same* socket so the NAT binding the STUN server
    // observes is exactly the binding any future peer will reach. No client
    // has connected yet — the socket is quiet. Failure is non-fatal: LAN
    // usage doesn't need a reflexive address and a misconfigured or
    // unreachable STUN server shouldn't block the session.
    if (stun_server_.ip != 0 && stun_server_.port != 0) {
        reflexive_addr_ = net::StunClient::discover(stun_server_, *socket_);
        if (reflexive_addr_.ip != 0) {
            log::info("HostSession",
                "Reflexive address: %u.%u.%u.%u:%u (share this with the peer)",
                (reflexive_addr_.ip >> 0) & 0xFF, (reflexive_addr_.ip >> 8) & 0xFF,
                (reflexive_addr_.ip >> 16) & 0xFF, (reflexive_addr_.ip >> 24) & 0xFF,
                reflexive_addr_.port);
        } else {
            log::warn("HostSession", "STUN discovery failed — reflexive address unknown");
        }
    }

    // Rendezvous registration — same socket as the future video traffic so
    // the binding the rdv server sees is the same one peers will hit.
    if (rendezvous_addr_.ip != 0) {
        send_rendezvous_register();
        last_rdv_send_ = Clock::now();
    }

    // Relay BIND (manual mode for v1) — must come AFTER VideoSender exists
    // because relay_bind_blocking flips its relay_active_ flag on success.
    if (relay_session_set_ && relay_addr_.ip != 0) {
        if (!relay_bind_blocking()) {
            log::error("HostSession", "Relay required but BIND failed — refusing to start");
            return false;
        }
    }

    // Paced sender (VIV-82): created last, after the synchronous STUN / relay
    // BIND exchanges, so those keep using the socket directly while it was
    // quiet.  From here on every sealed wire (video + control) goes out spread
    // by the send thread instead of as a WiFi-dropping micro-burst.  Default
    // 100 µs/packet (~88 Mbps cap, measured loss-free on WiFi); 0 = off.
    int pace_gap_us = 0;  // default off until the pacer is validated (VIV-82)
    if (const char* p = std::getenv("VIVORA_SEND_PACING_US")) pace_gap_us = std::atoi(p);
    if (pace_gap_us > 0) {
        paced_sender_ = std::make_unique<PacedSender>(*socket_, pace_gap_us);
        sender_->set_paced_sender(paced_sender_.get());
        log::info("HostSession", "Paced sender enabled (gap=%d us)", pace_gap_us);
    }

    return true;
}

void HostSession::stop() {
    // Stop the paced send thread (joins) before closing the socket it sends
    // on (VIV-82).
    paced_sender_.reset();
    if (socket_) {
        socket_->close();
        socket_.reset();
    }
    if (audio_socket_) {
        audio_socket_->close();
        audio_socket_.reset();
    }
    audio_sender_.reset();
    sender_.reset();
    clients_.clear();
    state_ = SessionState::Disconnected;
}

void HostSession::poll() {
    if (!socket_) return;

    if (access_reload_pending_.exchange(false)) load_access_password();

    // Reset retransmit budget so NACK handling doesn't starve capture.
    if (sender_) sender_->reset_retx_budget();

    uint8_t buf[RECV_BUF_SIZE];
    net::SocketAddr sender;

    for (;;) {
        int n = socket_->recv_from(buf, sizeof(buf), sender);
        if (n <= 0) break;
        handle_packet(buf, static_cast<size_t>(n), sender);
    }

    // Drain audio socket (reserved for future mic direction; ignored for now).
    if (audio_socket_) {
        net::SocketAddr a_sender;
        for (;;) {
            int n = audio_socket_->recv_from(buf, sizeof(buf), a_sender);
            if (n <= 0) break;
        }
    }

    auto now = Clock::now();

    // Per-client housekeeping: timeouts, pings, RTT feed, probe timeout.
    std::vector<net::SocketAddr> timed_out;
    for (auto& [addr, client] : clients_) {
        auto since_recv = std::chrono::duration_cast<std::chrono::milliseconds>(
            now - client.last_recv_time).count();
        if (since_recv > DISCONNECT_TIMEOUT_MS) {
            timed_out.push_back(addr);
            continue;
        }

        // VIV-53 approval gate: latch transitions Pending → Approved /
        // Rejected without re-querying the mutex on every send_frame.
        if (approval_gate_ && client.handshake_complete && !client.approved) {
            const uint64_t key = host::HostApprovalGate::make_key(addr.ip, addr.port);
            const auto s = approval_gate_->get_state(key);
            if (s == host::ApprovalState::Approved) {
                client.approved = true;
                client.grant = approval_gate_->get_grant(key);   // VIV-60
                if (client.view_only_requested) {                 // VIV-153
                    client.grant.input     = false;
                    client.grant.clipboard = false;
                    client.grant.file_transfer = false;   // nor upload files (VIV-39)
                }
                if (client.files) client.files->set_allow_receive(client.grant.file_transfer);
                log::info("HostSession",
                    "Client approved (input=%d clipboard=%d audio=%d file=%d)",
                    client.grant.input, client.grant.clipboard,
                    client.grant.audio, client.grant.file_transfer);
                client.idr_needed = true;   // fresh stream → start with keyframe
                new_client_flag_ = true;    // host_loop fires the IDR encode
                // Register the audio destination that was stashed at
                // handshake completion but held back pending approval.
                // VIV-65: skip registration entirely when the audio grant is
                // off — the viewer's destination never enters AudioSender's
                // list, so no host audio is ever sent to it.
                if (audio_sender_ && client.grant.audio
                    && client.audio_port_pending != 0
                    && !client.audio_registered) {
                    client.audio_dest.ip   = addr.ip;
                    client.audio_dest.port = client.audio_port_pending;
                    audio_sender_->add_destination(client.audio_dest,
                                                   &client.audio_send_cs);
                    client.audio_registered = true;
                    log::info("HostSession",
                        "Audio destination registered (post-approval): %u.%u.%u.%u:%u",
                        (addr.ip >> 0) & 0xFF, (addr.ip >> 8) & 0xFF,
                        (addr.ip >> 16) & 0xFF, (addr.ip >> 24) & 0xFF,
                        client.audio_port_pending);
                }
                send_grant(client);
                log::info("HostSession", "Client approved — streaming starts");
            } else if (s == host::ApprovalState::Rejected
                       || s == host::ApprovalState::PasswordRequired) {
                // VIV-196: "use the password" only when there is one.
                const bool need_pw = s == host::ApprovalState::PasswordRequired
                                  && access_psk_set_;
                log::info("HostSession", "Client rejected%s — disconnecting",
                          need_pw ? " (password required)" : "");
                // Tell the viewer explicitly so it shows "declined" and does
                // NOT auto-reconnect into an endless reject→re-prompt loop
                // (VIV-52).  Sent before eviction while the cipher is live.
                send_disconnect(client, need_pw ? protocol::DisconnectReason::PasswordRequired
                                                : protocol::DisconnectReason::Rejected);
                timed_out.push_back(addr);
                continue;
            } else if (now - client.last_pending_note >= std::chrono::seconds(1)) {
                // VIV-196: still waiting.  Say so, and whether the password
                // would do instead, so the viewer can offer to enter it.
                client.last_pending_note = now;
                protocol::Packet pkt;
                pkt.header.type        = protocol::PacketType::ApprovalPending;
                pkt.header.seq_no      = 0;
                pkt.header.timestamp   = 0;
                pkt.header.flags       = 0;
                pkt.payload.assign(1, access_psk_set_ ? protocol::PENDING_BIT_PASSWORD_ACCEPTED : 0);
                pkt.header.payload_len = 1;
                auto wire = pkt.serialize();
                send_sealed(client, wire);
            }
        }

        // Send periodic ping.
        auto since_ping = std::chrono::duration_cast<std::chrono::milliseconds>(
            now - client.last_ping_time).count();
        if (since_ping > PING_INTERVAL_MS) {
            send_ping(client);
            client.last_ping_time = now;
        }

        // VIV-153: resend chat messages this viewer hasn't acked yet.
        if (client.approved && client.chat.pending() > 0) {
            const int64_t now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                now.time_since_epoch()).count();
            for (const auto& p : client.chat.due(now_ms)) send_chat_payload(client, p);
        }

        // VIV-39: drive this viewer's file transfers and collect their events.
        if (client.files && client.approved) {
            const int64_t now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                now.time_since_epoch()).count();
            client.files->tick(now_ms);
            for (auto& ev : client.files->take_events()) {
                HostFileEvent he;
                he.client_key = host::HostApprovalGate::make_key(addr.ip, addr.port);
                he.from       = client_label(client);
                he.ev         = std::move(ev);
                if (file_events_.size() < 4096) file_events_.push_back(std::move(he));
            }
        }

        // Feed RTT to sender for proactive K lowering (use worst RTT).
        if (sender_ && client.rtt_ms != client.last_rtt_sent) {
            // RTT feed uses worst-case — handled in rtt_ms() aggregate.
            client.last_rtt_sent = client.rtt_ms;
        }

        // Probe timeout.
        if (client.probe_pending) {
            auto since_probe = std::chrono::duration_cast<std::chrono::milliseconds>(
                now - client.probe_sent_time).count();
            if (since_probe > BW_PROBE_TIMEOUT_MS) {
                client.probe_pending = false;
                log::warn("HostSession", "BW probe timeout for client");
            }
        }

        // Deferred BW probe: ~250ms after handshake completion, send the
        // 1000-packet bandwidth measurement burst.  We cannot send it
        // synchronously inside handle_hello() because the burst dominates
        // the WiFi radio for ~50-100ms and reliably wipes out the
        // HELLO_ACK that was sent moments earlier — clients then time
        // out on direct LAN and fall over to relay even when direct
        // would work for the real stream.
        if (client.handshake_complete && !client.probe_scheduled) {
            auto since_connect = std::chrono::duration_cast<std::chrono::milliseconds>(
                now - client.connected_time).count();
            if (since_connect >= 250) {
                send_bw_probe(client);
                client.probe_scheduled = true;
            }
        }
    }

    // Remove timed-out clients.  Also evict their audio destinations
    // from AudioSender — that list holds a raw pointer into the
    // CipherState that lives inside the per-client struct in clients_.
    // Without the eviction the pointer dangles, sealed audio packets
    // ship encrypted with a freed cipher and the receiver silently
    // drops them on AEAD authentication failure.  This was the cause
    // of "audio doesn't recover after Mac wake" — client timed out
    // during sleep, host kept sending garbled-encrypted audio to the
    // still-listening client socket, only manual reconnect (which
    // re-adds the destination with a fresh cipher) restored sound.
    for (const auto& addr : timed_out) {
        log::warn("HostSession", "Client %u.%u.%u.%u:%u timed out",
            (addr.ip >> 0) & 0xFF, (addr.ip >> 8) & 0xFF,
            (addr.ip >> 16) & 0xFF, (addr.ip >> 24) & 0xFF, addr.port);
        if (audio_sender_) {
            auto it = clients_.find(addr);
            if (it != clients_.end()) {
                audio_sender_->remove_destination(it->second.audio_dest);
            }
        }
        if (auto it = clients_.find(addr); it != clients_.end())
            release_held_input(it->second, "timed out");
        if (approval_gate_) {
            approval_gate_->forget(host::HostApprovalGate::make_key(addr.ip, addr.port));
        }
        if (auto it = clients_.find(addr); it != clients_.end())
            drain_files(it->second, "The viewer disconnected");
        clients_.erase(addr);
    }

    // Feed worst-case RTT to sender.
    if (sender_ && !clients_.empty()) {
        sender_->on_rtt(rtt_ms());
    }

    // Update aggregate state.
    if (clients_.empty() && state_ == SessionState::Connected) {
        log::info("HostSession", "All clients disconnected");
        state_ = SessionState::Disconnected;
    }

    // Refresh rendezvous registration well before TTL — TTL is 60s, send
    // every 30s so a single dropped keepalive doesn't drop us off the map.
    // GUI Refresh button can also force-fire via request_rendezvous_refresh.
    if (rendezvous_addr_.ip != 0) {
        const bool forced = rendezvous_refresh_pending_.exchange(false);
        auto since_rdv = std::chrono::duration_cast<std::chrono::seconds>(
            now - last_rdv_send_).count();
        if (forced || since_rdv >= RDV_KEEPALIVE_S) {
            send_rendezvous_register();
            last_rdv_send_ = now;
            if (forced) log::info("HostSession", "Forced rendezvous refresh");
        }
    }

    // VIV-22: one delayed clipboard re-broadcast for UDP-loss resilience.
    // Receivers dedup by clip_id, so the repeat is idempotent.
    if (clip_resend_pending_) {
        const auto since_clip = std::chrono::duration_cast<std::chrono::milliseconds>(
            now - clip_last_send_).count();
        if (since_clip >= CLIPBOARD_RESEND_MS) {
            broadcast_clipboard_wires();
            clip_resend_pending_ = false;
            clip_tx_wires_.clear();
        }
    }

    // Keep the relay binding warm.
    if (relay_active_) {
        const auto since_kp = std::chrono::duration_cast<std::chrono::seconds>(
            now - last_relay_keepalive_).count();
        if (since_kp >= RELAY_KEEPALIVE_S) {
            relay_send_keepalive();
        }
    }
}

void HostSession::apply_video_packet_size() {
    // One fragmenter serves every viewer, so the size is shared: small when
    // any viewer asked for it, but only if every viewer can assemble small
    // fragments.  An older viewer would place them at the classic offsets and
    // corrupt every frame, so it keeps everyone at full size.
    bool any_small = false, all_flex = true;
    for (const auto& kv : clients_) {
        any_small = any_small || kv.second.small_packets;
        all_flex  = all_flex && kv.second.flex_fragments;
    }
    const size_t want = (any_small && all_flex) ? net::FrameFragmenter::SMALL_MAX_PAYLOAD
                                                : net::FrameFragmenter::MAX_PAYLOAD;
    if (any_small && !all_flex && !small_packets_blocked_logged_) {
        log::warn("HostSession",
                  "A viewer asked for small packets, but an older viewer is connected "
                  "and needs full-size ones; keeping full size");
        small_packets_blocked_logged_ = true;
    }
    if (!any_small) small_packets_blocked_logged_ = false;
    if (want != sender_->max_payload()) {
        sender_->set_max_payload(want);
        log::info("HostSession", "Video packets: %s (%zu-byte payload)",
                  want == net::FrameFragmenter::MAX_PAYLOAD ? "full size" : "small",
                  want);
    }
}

int HostSession::send_frame(const uint8_t* data, size_t data_len,
                            uint16_t frame_seq, uint32_t timestamp, bool keyframe,
                            bool fec_enabled) {
    if (state_ != SessionState::Connected || !sender_ || clients_.empty())
        return -1;

    // Fragment + FEC once, then multicast the prepared wire packets.  Each
    // client seals the same plaintext wires through its own send_cs, so the
    // FEC plan is shared but the on-wire bytes differ per destination.
    apply_video_packet_size();
    sender_->prepare_frame(data, data_len, frame_seq, timestamp, keyframe, fec_enabled);

    // Send-pacing (VIV-82 option B): drain the frame a packet per ~100µs across
    // host-loop ticks instead of one burst the WiFi AP drops.  Applies to every
    // non-tiny frame — P-frames burst-lose too (smaller), which was cutting the
    // bitrate to 3-5 Mbps.  Tiny frames and heartbeats send immediately.
    if (kf_pace_enabled_ && fec_enabled &&
        sender_->prepared_wires().size() > PACE_MIN_PACKETS) {
        const auto& nw = sender_->prepared_wires();
        // If the previous frame is STILL draining, do NOT flush its tail as a
        // burst — that is exactly what lost the big 3440x1440 keyframe (it paces
        // in ~17ms > one 16ms frame interval, so the next frame used to flush
        // its tail) and drove the ~7s freeze cycle.  Instead APPEND this frame's
        // wires so the keyframe finishes pacing and this frame paces right after
        // it.  The pacer drains far faster than frames arrive (~10k vs ~2k
        // pkt/s), so the queue only builds during a keyframe overrun and then
        // drains — it never grows unbounded (VIV-82).
        if (kf_pacer_.active && kf_pacer_.pos < kf_pacer_.wires.size()) {
            if (kf_pacer_.pos > 0) {  // drop already-sent wires, keep bounded
                kf_pacer_.wires.erase(kf_pacer_.wires.begin(),
                                      kf_pacer_.wires.begin() + kf_pacer_.pos);
                kf_pacer_.pos = 0;
            }
            kf_pacer_.wires.insert(kf_pacer_.wires.end(), nw.begin(), nw.end());
            drain_kf_pacer();
            return static_cast<int>(nw.size());
        }
        kf_pacer_.wires = nw;   // fresh job
        kf_pacer_.dests.clear();
        for (auto& [addr, client] : clients_) {
            if (client.handshake_complete && client.approved)
                kf_pacer_.dests.push_back(addr);
        }
        kf_pacer_.pos = 0;
        kf_pacer_.last_chunk = {};   // first chunk fires immediately
        kf_pacer_.active = true;
        drain_kf_pacer();            // emit the first chunk now
        return static_cast<int>(kf_pacer_.wires.size());
    }

    int total = 0;
    for (auto& [addr, client] : clients_) {
        if (!client.handshake_complete) continue;
        if (!client.approved) continue;   // VIV-53 approval gate
        int n = sender_->send_prepared(addr, &client.send_cs);
        if (n > 0) total += n;
    }
    return total;
}

void HostSession::drain_kf_pacer() {
    if (!kf_pacer_.active || !sender_) return;
    const auto now = Clock::now();
    if (kf_pacer_.last_chunk.time_since_epoch().count() != 0 &&
        std::chrono::duration_cast<std::chrono::microseconds>(
            now - kf_pacer_.last_chunk).count() < KF_PACE_GAP_US) {
        return;  // chunk interval not elapsed yet
    }
    const size_t begin = kf_pacer_.pos;
    const size_t end   = std::min(begin + KF_PACE_CHUNK, kf_pacer_.wires.size());
    for (const auto& addr : kf_pacer_.dests) {
        auto it = clients_.find(addr);
        if (it == clients_.end() || !it->second.approved) continue;
        sender_->send_wire_range(kf_pacer_.wires, begin, end, addr,
                                 &it->second.send_cs);
    }
    kf_pacer_.pos = end;
    kf_pacer_.last_chunk = now;
    if (kf_pacer_.pos >= kf_pacer_.wires.size()) {
        kf_pacer_.active = false;
        kf_pacer_.wires.clear();
        kf_pacer_.dests.clear();
    }
}

int HostSession::flush_video_fec(uint16_t frame_seq, uint32_t timestamp) {
    if (state_ != SessionState::Connected || !sender_ || clients_.empty())
        return 0;
    if (!sender_->flush_pending_fec(frame_seq, timestamp)) return 0;
    int total = 0;
    for (auto& [addr, client] : clients_) {
        if (!client.handshake_complete) continue;
        if (!client.approved) continue;   // VIV-53 approval gate
        int n = sender_->send_prepared(addr, &client.send_cs);
        if (n > 0) total += n;
    }
    return total;
}

// ── Aggregate queries ────────────────────────────────────────────────

bool HostSession::idr_needed() const {
    for (const auto& [addr, client] : clients_) {
        if (client.idr_needed) return true;
    }
    return false;
}

void HostSession::clear_idr_needed() {
    for (auto& [addr, client] : clients_) {
        client.idr_needed = false;
    }
}

bool HostSession::ltr_recovery_needed() const {
    for (const auto& [addr, client] : clients_)
        if (client.ltr_recovery_needed) return true;
    return false;
}

bool HostSession::ltr_confirmed_by_recovering(uint32_t ts) const {
    bool any = false;
    for (const auto& [addr, client] : clients_) {
        if (!client.ltr_recovery_needed) continue;
        any = true;
        if (std::find(client.ltr_acked.begin(), client.ltr_acked.end(), ts)
            == client.ltr_acked.end())
            return false;
    }
    return any;
}

std::vector<uint32_t> HostSession::ltr_recovering_last_decoded() const {
    std::vector<uint32_t> out;
    for (const auto& [addr, client] : clients_)
        if (client.ltr_recovery_needed) out.push_back(client.ltr_last_decoded_ts);
    return out;
}

void HostSession::clear_ltr_recovery_needed() {
    for (auto& [addr, client] : clients_) client.ltr_recovery_needed = false;
}

void HostSession::send_ref_info(uint32_t frame_ts, uint8_t flags, uint32_t ref_ts) {
    if (!socket_ || clients_.empty()) return;
    protocol::RefInfoMessage msg;
    msg.frame_ts = frame_ts;
    msg.flags    = flags;
    msg.ref_ts   = ref_ts;
    protocol::Packet pkt;
    pkt.header.type        = protocol::PacketType::RefInfo;
    pkt.header.seq_no      = 0;
    pkt.header.timestamp   = frame_ts;
    pkt.header.flags       = 0;
    pkt.payload.resize(protocol::RefInfoMessage::WIRE_SIZE);
    msg.serialize(pkt.payload.data());
    pkt.header.payload_len = static_cast<uint16_t>(pkt.payload.size());
    const auto wire = pkt.serialize();
    for (auto& [addr, client] : clients_) {
        if (!client.handshake_complete || !client.approved) continue;
        send_sealed(client, wire);
    }
}

double HostSession::rtt_ms() const {
    double worst = 0.0;
    for (const auto& [addr, client] : clients_) {
        if (client.rtt_ms > worst) worst = client.rtt_ms;
    }
    return worst;
}

float HostSession::last_effective_loss() const {
    uint8_t worst = 0;
    for (const auto& [addr, client] : clients_) {
        worst = std::max(worst, std::max(client.perf_drop_pct,
                                         client.perf_reject_pct));
    }
    return static_cast<float>(worst) / 100.0f;
}

float HostSession::last_loss_rate() const {
    float worst = 0.0f;
    if (sender_) return sender_->last_loss_rate();
    for (const auto& [addr, client] : clients_) {
        if (client.loss_rate > worst) worst = client.loss_rate;
    }
    return worst;
}

uint32_t HostSession::probe_bw_bps() const {
    uint32_t lowest = 0;
    for (const auto& [addr, client] : clients_) {
        if (client.probe_bw_bps > 0) {
            if (lowest == 0 || client.probe_bw_bps < lowest)
                lowest = client.probe_bw_bps;
        }
    }
    return lowest;
}

bool HostSession::probe_pending() const {
    for (const auto& [addr, client] : clients_) {
        if (client.probe_pending) return true;
    }
    return false;
}

bool HostSession::any_client_relayed() const {
    // No relay binding → the host isn't forwarding through the relay at all.
    if (!relay_active_) return false;
    // The relay forwards each peer's inner payload verbatim (relay_server's
    // DATA handler send_to's the decoded payload as-is), so a relay-reached
    // client's packets arrive FROM the relay endpoint and it is keyed under
    // relay_addr_ in clients_ — exactly the predicate transport_send() uses
    // to decide whether to wrap a client's traffic in DBRL.  A real ip:port
    // key is a direct-LAN peer and must NOT trigger the relay clamp.
    for (const auto& [addr, client] : clients_) {
        if (addr == relay_addr_) return true;
    }
    return false;
}

uint16_t HostSession::min_perf_target_fps(uint16_t cap) const {
    // `cap` is the host-configured framerate ceiling (VIV-67).  Starting
    // `lowest` at the cap means a client reporting more than the host is
    // willing to stream is clamped, so adaptation composes with the cap:
    // it can only lower the effective rate, never raise it.
    if (clients_.empty()) return cap;
    uint16_t lowest = cap;
    for (const auto& [addr, client] : clients_) {
        if (client.perf_target_fps < lowest) lowest = client.perf_target_fps;
    }
    if (lowest < 15) lowest = 15;
    return lowest;
}

uint32_t HostSession::min_client_bitrate_cap_bps() const {
    uint32_t lowest_kbps = 0;
    for (const auto& [addr, client] : clients_) {
        if (client.bitrate_cap_kbps == 0) continue;
        if (lowest_kbps == 0 || client.bitrate_cap_kbps < lowest_kbps)
            lowest_kbps = client.bitrate_cap_kbps;
    }
    return lowest_kbps * 1000u;
}

// ── Packet handling ──────────────────────────────────────────────────

ClientInfo* HostSession::find_client(const net::SocketAddr& addr) {
    auto it = clients_.find(addr);
    return it != clients_.end() ? &it->second : nullptr;
}

void HostSession::handle_packet(const uint8_t* data, size_t len, const net::SocketAddr& sender) {
    // Demux rendezvous traffic before anything else — the wire magic ('D'
    // 0x44) doesn't collide with any PacketType enum value, so this is a
    // safe top-of-loop check.
    if (len >= 4 && data[0] == 'D' && data[1] == 'B' && data[2] == 'R' && data[3] == 'V') {
        handle_rendezvous_packet(data, len, sender);
        return;
    }
    // Relay-forwarded payload: only accept when it comes from our relay
    // endpoint, then unwrap and recurse with the inner bytes attributed
    // to the (single) bound client.  We use clients_.begin()'s addr as
    // the synthetic sender — v1 binds one peer at a time.
    if (relay_active_ && sender == relay_addr_
        && len >= 4 && data[0] == 'D' && data[1] == 'B'
        && data[2] == 'R' && data[3] == 'L') {
        namespace rly = net::relay;
        rly::MsgType t; size_t poff = 0, plen = 0;
        if (!rly::parse_header(data, len, t, poff, plen)) return;
        if (t != rly::MsgType::Data) return;
        uint8_t aid[8]; const uint8_t* inner = nullptr; size_t inner_len = 0;
        if (!rly::decode_data(data + poff, plen, aid, &inner, &inner_len)) return;
        if (std::memcmp(aid, relay_alloc_id_, 8) != 0) return;
        // The relay is a single conduit — synthesise a stable sender addr
        // so per-client tracking keys consistently.  Use 0.0.0.1:0 as a
        // sentinel that no real peer would have; the same struct identity
        // is what clients_.find() keys on.
        net::SocketAddr synth{ net::parse_ip("0.0.0.1"), 0 };
        handle_packet(inner, inner_len, synth);
        return;
    }

    if (len < protocol::PacketHeader::WIRE_SIZE) return;

    auto header = protocol::PacketHeader::deserialize(data);

    ClientInfo* client = find_client(sender);
    if (client) client->last_recv_time = Clock::now();

    // Control packets carry Noise handshake frames and travel in the clear.
    // handle_hello() is responsible for validating / installing cipher state.
    if (header.type == protocol::PacketType::Control) {
        const uint8_t* payload = data + protocol::PacketHeader::WIRE_SIZE;
        const size_t   payload_len = len - protocol::PacketHeader::WIRE_SIZE;
        handle_hello(payload, payload_len, sender);
        return;
    }

    // Every other packet type MUST be sealed.  Drop anything from an unknown
    // sender or a client whose handshake hasn't finished — there's nothing
    // safe we can do with pre-handshake traffic.
    if (!client || !client->handshake_complete) return;

    uint8_t opened[RECV_BUF_SIZE];
    size_t  opened_len = crypto::open_packet(data, len, client->recv_cs, opened);
    if (opened_len == 0) {
        // AEAD rejected the packet (wrong key, tamper, replay). UDP reordering
        // can push a late original past a retx-with-newer-nonce and get it
        // dropped here — that's harmless because the newer packet already
        // filled the fragment slot.  Keep quiet to avoid flooding the log.
        return;
    }

    if (!client->confirmed) {
        client->confirmed = true;
        drop_stale_sessions(sender);
        client = find_client(sender);   // the map changed; re-find to be safe
        if (!client) return;
    }

    auto h = protocol::PacketHeader::deserialize(opened);
    const uint8_t* payload     = opened + protocol::PacketHeader::WIRE_SIZE;
    const size_t   payload_len = opened_len - protocol::PacketHeader::WIRE_SIZE;

    switch (h.type) {
        case protocol::PacketType::Pong:
            handle_pong(payload, payload_len, sender);
            break;
        case protocol::PacketType::Input:
            // VIV-53: drop input from clients still awaiting approval.
            // Without this gate the host's mouse/keyboard would jump
            // around immediately on connect, before the user even saw
            // the approval popup.
            // VIV-60: also drop when the connection was granted view-only
            // (input capability off) — the viewer sees the screen but can't
            // control it.
            if (client && client->approved && client->grant.input) {
                handle_input(*client, payload, payload_len);
            }
            break;
        case protocol::PacketType::IdrRequest:
            // VIV-119: a viewer that still holds confirmed long-term
            // references says so, and the host may answer with a recovery
            // picture instead.  Anything else is a plain IDR request, and
            // means the viewer's decoder no longer holds its references.
            if (payload_len >= 5 && (payload[0] & protocol::IDR_REQ_LTR_OK)
                && !client->ltr_acked.empty()) {
                client->ltr_recovery_needed = true;
                client->ltr_last_decoded_ts = protocol::RefInfoMessage::get32(payload + 1);
                log::info("HostSession", "Client requested recovery (frame loss, "
                          "long-term reference acceptable)");
            } else {
                client->idr_needed = true;
                client->ltr_acked.clear();
                log::info("HostSession", "Client requested IDR (frame loss recovery)");
            }
            // A viewer that missed a codec announcement feeds the new bitstream
            // to the wrong decoder, which fails and lands here — so repeating
            // the live codec on every IDR request is what heals a lost one.
            // Skipped while a negotiated switch is still pending: codec_ is
            // about to change, and announcing it would bounce the viewer.
            if (!codec_change_pending_) send_codec(*client);
            // Same healing for the grant (VIV-153): every viewer asks for a
            // keyframe right after it is approved, so a lost SessionGrant
            // is repeated within one IDR retry.
            if (client->approved) send_grant(*client);
            break;
        case protocol::PacketType::FrameAck:
            // VIV-119: the viewer decoded this long-term reference intact.
            if (payload_len >= 4) {
                const uint32_t ts = protocol::RefInfoMessage::get32(payload);
                auto& v = client->ltr_acked;
                if (std::find(v.begin(), v.end(), ts) == v.end()) {
                    v.push_back(ts);
                    if (v.size() > 4) v.erase(v.begin());
                }
            }
            break;
        case protocol::PacketType::MonitorListRequest:
            // host_loop owns the capture platform — flag the request and let
            // it enumerate + reply on its next tick (VIV-50).
            monitor_list_requested_ = true;
            break;
        case protocol::PacketType::Chat: {
            // VIV-153: only an approved viewer may talk to the host user.
            if (!client->approved) break;
            std::vector<uint8_t> reply;
            std::string text;
            const bool fresh = client->chat.receive(payload, payload_len, reply, text);
            if (!reply.empty()) send_chat_payload(*client, reply);
            if (fresh) {
                IncomingChat in;
                if (!client->device_name.empty()) {
                    in.from = client->device_name;
                } else {
                    char ip[32];
                    std::snprintf(ip, sizeof(ip), "%u.%u.%u.%u",
                        (sender.ip >> 0) & 0xFF, (sender.ip >> 8) & 0xFF,
                        (sender.ip >> 16) & 0xFF, (sender.ip >> 24) & 0xFF);
                    in.from = ip;
                }
                // One conversation for everybody: pass it on to the other
                // viewers, labelled by the host (never by the sender).
                const int64_t now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                    Clock::now().time_since_epoch()).count();
                size_t relayed = 0;
                for (auto& [addr, other] : clients_) {
                    if (&other == client) continue;
                    if (!other.handshake_complete || !other.approved) continue;
                    const auto p = other.chat.send(text, now_ms, in.from);
                    if (p.empty()) continue;
                    send_chat_payload(other, p);
                    ++relayed;
                }
                in.text = std::move(text);
                log::info("HostSession", "Chat from %s (%zu bytes), relayed to %zu viewer(s)",
                          in.from.c_str(), in.text.size(), relayed);
                if (chat_inbox_.size() < 256) chat_inbox_.push_back(std::move(in));
            }
            break;
        }
        case protocol::PacketType::FileTransfer:
            // VIV-39: only approved viewers.  Whether their files are taken
            // is the engine's allow_receive (the grant); the host's own
            // offers to them work either way.
            if (client->approved && client->files) {
                const int64_t now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                    Clock::now().time_since_epoch()).count();
                client->files->on_packet(payload, payload_len, now_ms);
            }
            break;
        case protocol::PacketType::SelectMonitor: {
            protocol::SelectMonitorMessage m;
            if (protocol::SelectMonitorMessage::deserialize(payload, payload_len, m)) {
                monitor_select_pending_ = true;
                monitor_select_index_   = m.index;
                log::info("HostSession", "Client requested display switch -> %u", m.index);
            }
            break;
        }
        case protocol::PacketType::CodecRenegotiate:
            // VIV-112 runtime fallback: the client's decoder couldn't init the
            // negotiated codec.  Payload is its reduced decode-caps bitmask —
            // adopt it and re-run negotiation; host_loop applies any resulting
            // codec switch on its next tick (consume_codec_change).
            if (payload_len >= 1) {
                client->decode_caps = payload[0] ? payload[0] : CODEC_CAP_H264;
                log::warn("HostSession",
                          "Client reported decode failure — caps now 0x%02X, renegotiating",
                          client->decode_caps);
                recompute_negotiated_codec();
            }
            break;
        case protocol::PacketType::NackRequest:
            if (sender_ && payload_len >= 3) {
                uint16_t seq = payload[0] | (payload[1] << 8);
                uint8_t count = payload[2];
                if (payload_len >= 3u + count * 2u) {
                    std::vector<uint16_t> indices(count);
                    for (uint8_t i = 0; i < count; ++i) {
                        indices[i] = payload[3 + i * 2] | (payload[4 + i * 2] << 8);
                    }
                    sender_->handle_nack(seq, indices.data(), count,
                                         client->addr, &client->send_cs);
                }
            }
            break;
        case protocol::PacketType::FecReport:
            if (sender_ && payload_len >= 4) {
                float    loss_rate;
                uint32_t delta_failed = 0;
                std::memcpy(&loss_rate, payload, 4);
                if (payload_len >= 8) {
                    std::memcpy(&delta_failed, payload + 4, 4);
                }
                client->loss_rate = loss_rate;
                sender_->update_fec_from_loss(loss_rate, delta_failed);
            }
            break;
        case protocol::PacketType::PerfReport:
            // Phase B: just absorb the report and log.  Adaptive-fps
            // application (Phase C) will route into the encoder via
            // a HostPlatform method.
            if (payload_len >= 4) {
                uint16_t target_fps = static_cast<uint16_t>(payload[0])
                                    | (static_cast<uint16_t>(payload[1]) << 8);
                uint8_t  reject_pct = payload[2];
                uint8_t  drop_pct   = payload[3];
                client->perf_target_fps = target_fps;
                client->perf_reject_pct = reject_pct;
                client->perf_drop_pct   = drop_pct;
                // Bytes [4..8): client's user-configured bitrate cap in
                // kbps (LE u32, 0 = none).  Old clients send zeros here
                // (the bytes were reserved), which reads as "no cap".
                if (payload_len >= 8) {
                    client->bitrate_cap_kbps =
                          static_cast<uint32_t>(payload[4])
                        | (static_cast<uint32_t>(payload[5]) << 8)
                        | (static_cast<uint32_t>(payload[6]) << 16)
                        | (static_cast<uint32_t>(payload[7]) << 24);
                }
                log::info("HostSession",
                          "PerfReport: target_fps=%u reject=%u%% drop=%u%% cap=%u kbps",
                          target_fps, reject_pct, drop_pct,
                          client->bitrate_cap_kbps);
            }
            break;
        case protocol::PacketType::BwProbeAck:
            handle_bw_probe_ack(payload, payload_len, sender);
            break;
        case protocol::PacketType::Clipboard:
            // VIV-22: viewer -> host clipboard.  Honour the per-connection
            // clipboard capability (VIV-60) and the approval gate — an
            // unapproved or clipboard-denied viewer must not be able to
            // write the host's clipboard.
            if (client && client->approved && client->grant.clipboard) {
                protocol::ClipboardMessage msg;
                if (client->clipboard_rx.feed(payload, payload_len, msg)) {
                    pending_clipboard_       = std::move(msg);
                    pending_clipboard_valid_ = true;
                    log::info("HostSession", "Clipboard received from viewer (%zu bytes)",
                              pending_clipboard_.data.size());
                }
            }
            break;
        default:
            break;
    }
}

bool HostSession::send_sealed(ClientInfo& client, const std::vector<uint8_t>& wire) {
    uint8_t sealed[RECV_BUF_SIZE];
    size_t  sealed_len = crypto::seal_packet(wire.data(), wire.size(),
                                             client.send_cs, sealed);
    if (sealed_len == 0) {
        log::warn("HostSession", "seal_packet failed (nonce exhausted?)");
        return false;
    }
    return transport_send(sealed, sealed_len, client.addr) >= 0;
}

void HostSession::load_access_password() {
    const std::string path = crypto::access_psk_path_for(host_identity_path_);
    const bool was_set = access_psk_set_;
    access_psk_set_ = crypto::load_access_psk(path, host_identity_.public_key, access_psk_);
    if (!access_psk_set_) std::memset(access_psk_, 0, sizeof(access_psk_));
    if (access_psk_set_ != was_set || !was_set)
        log::info("HostSession", "Unattended access password: %s",
                  access_psk_set_ ? "on" : "off");
}

void HostSession::send_access_reply(const net::SocketAddr& to,
                                    protocol::AccessReplyCode code,
                                    int64_t retry_after_ms) {
    protocol::AccessReply reply;
    reply.code = code;
    const int64_t s = (retry_after_ms + 999) / 1000;
    reply.retry_after_s = static_cast<uint16_t>(std::min<int64_t>(s, 0xFFFF));
    uint8_t body[protocol::AccessReply::WIRE_SIZE];
    reply.serialize(body);

    protocol::Packet pkt;
    pkt.header.type = protocol::PacketType::Control;
    pkt.header.seq_no = 0;
    pkt.header.timestamp = 0;
    pkt.header.flags = 0;
    pkt.payload.assign(body, body + sizeof(body));
    pkt.header.payload_len = static_cast<uint16_t>(pkt.payload.size());
    auto wire = pkt.serialize();
    transport_send(wire.data(), wire.size(), to);
}

void HostSession::handle_hello(const uint8_t* payload, size_t len,
                               const net::SocketAddr& sender) {
    // Replay/flood damping (VIV-92): a valid msg1 that's captured and
    // replayed (or spoofed with a connected client's source addr) would
    // otherwise rebuild the handshake, re-key, reset idr_needed and re-fire
    // the approval prompt on every packet — clobbering the live session.
    // Drop HELLOs from an already-handshaked address that arrive faster than
    // the client's own 500ms retry cadence, before doing any crypto work.
    const auto hello_now = Clock::now();
    if (ClientInfo* existing = find_client(sender)) {
        if (existing->handshake_complete) {
            const auto since_hello = std::chrono::duration_cast<std::chrono::milliseconds>(
                hello_now - existing->last_hello_time).count();
            if (since_hello < REHANDSHAKE_COOLDOWN_MS) return;
        }
    }

    // The payload is a full Noise_NK msg1: 32 ephemeral pubkey + encrypted
    // payload + 16 tag.  The encrypted payload carries the same info the
    // legacy plaintext HELLO did: HELLO_MAGIC + optional client audio port.
    //
    // If the client retries HELLO (because msg2 was dropped), we always
    // build a fresh HandshakeStateNK — the client will have picked a new
    // ephemeral too, so the old handshake's state is worthless.
    auto handshake = std::make_unique<crypto::HandshakeStateNK>();
    if (!handshake->init_responder(host_identity_)) return;

    uint8_t inner[128] = {};
    int inner_len = handshake->read_message(payload, len, inner, sizeof(inner));

    // VIV-151: a msg1 that does not open as plain IK may be a viewer using
    // the unattended-access password (IKpsk1).  Plain goes first so viewers
    // without a password are never slowed down or counted by the throttle.
    bool via_password = false;
    if (inner_len < 0 && access_psk_set_) {
        const int64_t now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            hello_now.time_since_epoch()).count();
        char ip[32];
        std::snprintf(ip, sizeof(ip), "%u.%u.%u.%u:%u",
            (sender.ip >> 0) & 0xFF, (sender.ip >> 8) & 0xFF,
            (sender.ip >> 16) & 0xFF, (sender.ip >> 24) & 0xFF, sender.port);

        if (const int64_t wait = access_throttle_.blocked_for_ms(sender.ip, now_ms)) {
            // Locked out: do not even try the key, so a locked attacker learns
            // nothing from further guesses.
            send_access_reply(sender, protocol::AccessReplyCode::LockedOut, wait);
            return;
        }
        handshake = std::make_unique<crypto::HandshakeStateNK>();
        if (!handshake->init_responder(host_identity_, access_psk_)) return;
        inner_len = handshake->read_message(payload, len, inner, sizeof(inner));
        if (inner_len < 0) {
            // Only a msg1 whose static key opened is a real password attempt;
            // anything else is noise or a viewer pinned to another host key,
            // and counting it would let junk packets lock the owner out.
            uint8_t who[32];
            if (!handshake->peer_static_key(who)) {
                log::warn("HostSession", "Noise msg1 rejected from %s", ip);
                return;
            }
            const std::string who_hex = crypto::hex_encode(who, 32);
            const bool locked = access_throttle_.record_failure(sender.ip, now_ms);
            log::warn("HostSession", "Wrong access password from %s (viewer %s)",
                      ip, crypto::key_fingerprint_hex(who_hex).c_str());
            if (locked) {
                log::warn("HostSession",
                          "Too many wrong access passwords; password logins paused");
                send_access_reply(sender, protocol::AccessReplyCode::LockedOut,
                                  access_throttle_.blocked_for_ms(sender.ip, now_ms));
            } else {
                send_access_reply(sender, protocol::AccessReplyCode::WrongPassword, 0);
            }
            return;
        }
        access_throttle_.record_success(sender.ip);
        via_password = true;
    } else if (inner_len < 0) {
        // No password here.  In IKpsk1 the psk is mixed in only after the
        // static key, so a dummy psk still opens the viewer's static key: if
        // it does, this was a genuine password attempt and the viewer deserves
        // to hear why it cannot work, instead of waiting for its timeout.
        static const uint8_t no_psk[32] = {};
        auto probe = std::make_unique<crypto::HandshakeStateNK>();
        uint8_t who[32];
        if (probe->init_responder(host_identity_, no_psk)
            && probe->read_message(payload, len, inner, sizeof(inner)) < 0
            && probe->peer_static_key(who)) {
            log::info("HostSession", "Password login attempt from %u.%u.%u.%u:%u, but no access password is set",
                      (sender.ip >> 0) & 0xFF, (sender.ip >> 8) & 0xFF,
                      (sender.ip >> 16) & 0xFF, (sender.ip >> 24) & 0xFF, sender.port);
            send_access_reply(sender, protocol::AccessReplyCode::NoPassword, 0);
            return;
        }
    }
    if (inner_len < 0) {
        log::warn("HostSession", "Noise msg1 rejected from %u.%u.%u.%u:%u",
                  (sender.ip >> 0) & 0xFF, (sender.ip >> 8) & 0xFF,
                  (sender.ip >> 16) & 0xFF, (sender.ip >> 24) & 0xFF, sender.port);
        return;
    }
    if (inner_len < static_cast<int>(sizeof(HELLO_MAGIC))) return;
    if (std::memcmp(inner, HELLO_MAGIC, sizeof(HELLO_MAGIC)) != 0) return;

    // VIV-61: with the IK handshake the host now learns the connecting
    // viewer's long-term static pubkey.  Capture it here — while the
    // handshake object is still alive (it's reset right after finalize) —
    // so the approval gate can surface the viewer's identity / fingerprint.
    uint8_t client_pubkey[32] = {};
    const bool have_client_pubkey = handshake->peer_static_key(client_pubkey);

    // Preserve an existing approval when the SAME viewer (matching static
    // key) re-handshakes (VIV-92) — a dropped-msg2 retry or a replay must not
    // bounce an already-approved, streaming session back to a Pending prompt.
    // VIV-107: also from another address -- the same viewer reconnecting from
    // a new UDP port (or NAT rebinding) is authenticated by the same static
    // key, so it keeps its approval and grant rather than prompting again.
    bool prior_approved = false;
    CapabilityGrant prior_grant{};
    if (have_client_pubkey) {
        for (const auto& [addr, existing] : clients_) {
            if (existing.approved && existing.has_static_pubkey
                && std::memcmp(existing.static_pubkey, client_pubkey, 32) == 0) {
                prior_approved = true;
                prior_grant = existing.grant;
                if (addr.ip == sender.ip && addr.port == sender.port) break;   // exact match wins
            }
        }
    }

    uint16_t client_audio_port = 0;
    if (inner_len >= static_cast<int>(sizeof(HELLO_MAGIC)) + 2) {
        client_audio_port = static_cast<uint16_t>(inner[sizeof(HELLO_MAGIC)])
            | (static_cast<uint16_t>(inner[sizeof(HELLO_MAGIC) + 1]) << 8);
    }

    // Optional viewer device name (VIV-61): MAGIC(9) | port(2) | len(1) | name.
    // Self-asserted but integrity-protected by the Noise transcript — a
    // display hint for the approval prompt, as trustworthy as the static key.
    // VIV-112 appends after the name:  caps_len(1) | caps(caps_len).
    std::string client_name;
    uint8_t client_caps = CODEC_CAP_ALL_KNOWN;  // legacy client (no field) = both
    uint8_t hello_flags = 0;                    // VIV-153; legacy client = none
    {
        const int name_off = static_cast<int>(sizeof(HELLO_MAGIC)) + 2;
        if (inner_len > name_off) {
            const int nlen = inner[name_off];
            if (nlen > 0 && name_off + 1 + nlen <= inner_len) {
                client_name.assign(reinterpret_cast<const char*>(inner + name_off + 1),
                                   static_cast<size_t>(nlen));
            }
            // Codec-capability field sits right after the name bytes.
            const int caps_off = name_off + 1 + (nlen > 0 ? nlen : 0);
            if (caps_off < inner_len) {
                const int caps_len = inner[caps_off];
                if (caps_len >= 1 && caps_off + 1 + caps_len <= inner_len) {
                    client_caps = inner[caps_off + 1];   // byte 0 of the bitmask
                }
                // VIV-153 flags field right after the caps:
                //   flags_len(1) | flags(flags_len)
                const int flags_off = caps_off + 1 + caps_len;
                if (flags_off < inner_len) {
                    const int flags_len = inner[flags_off];
                    if (flags_len >= 1 && flags_off + 1 + flags_len <= inner_len)
                        hello_flags = inner[flags_off + 1];
                }
            }
        }
    }

    // VIV-112 negotiate the codec for the ACK: intersect this client's decode
    // caps with the codecs every already-connected client can decode, then pick
    // the best the host can encode (capped at the configured preference codec_).
    // The single shared encoder serves all clients, so the codec must be one
    // they all decode.
    uint8_t common_caps = client_caps;
    for (const auto& kv : clients_)
        if (kv.second.handshake_complete) common_caps &= kv.second.decode_caps;
    const VideoCodec negotiated = choose_codec(common_caps, host_encode_caps_, configured_codec_);

    // Build msg2: HELLO_ACK || negotiated codec byte, encrypted inside the
    // Noise frame.  The client inits its decoder for whatever we advertise here.
    uint8_t ack_inner[32];
    std::memcpy(ack_inner, HELLO_ACK, sizeof(HELLO_ACK));
    ack_inner[sizeof(HELLO_ACK)] = static_cast<uint8_t>(negotiated);
    // Host-features byte (VIV-161).  Older clients read only up to the codec
    // byte and ignore the rest.
    ack_inner[sizeof(HELLO_ACK) + 1] = static_cast<uint8_t>(
        ((input_injector_ && input_injector_->supports_text()) ? protocol::HOST_FEATURE_TEXT_INPUT : 0)
        | protocol::HOST_FEATURE_SMALL_PACKETS);
    const size_t ack_inner_len = sizeof(HELLO_ACK) + 2;

    uint8_t msg2_wire[128];
    size_t msg2_len = handshake->write_message(ack_inner, ack_inner_len,
                                               msg2_wire, sizeof(msg2_wire));
    if (msg2_len == 0) {
        log::warn("HostSession", "Noise msg2 write failed");
        return;
    }

    protocol::Packet ack;
    ack.header.type = protocol::PacketType::Control;
    ack.header.seq_no = 0;
    ack.header.timestamp = 0;
    ack.header.flags = 0;
    ack.payload.assign(msg2_wire, msg2_wire + msg2_len);
    ack.header.payload_len = static_cast<uint16_t>(ack.payload.size());

    auto wire = ack.serialize();
    transport_send(wire.data(), wire.size(), sender);

    // Add or re-arm client.
    auto now = Clock::now();
    auto& client = clients_[sender];
    client.addr           = sender;
    client.connected_time = now;
    client.last_recv_time = now;
    client.last_ping_time = now;
    client.last_hello_time = now;
    client.idr_needed     = true;
    if (have_client_pubkey) {
        std::memcpy(client.static_pubkey, client_pubkey, 32);
        client.has_static_pubkey = true;
    }
    client.probe_bw_bps   = 0;
    client.probe_pending  = false;
    client.probe_scheduled = false;   // re-arm deferred probe on each HELLO
    client.decode_caps    = client_caps;   // VIV-112
    client.device_name    = client_name;   // VIV-153 chat label
    client.flex_fragments = (hello_flags & protocol::HELLO_FLAG_FLEX_FRAGMENTS) != 0;   // VIV-118
    client.small_packets  = (hello_flags & protocol::HELLO_FLAG_SMALL_PACKETS) != 0;
    if (client.small_packets)
        log::info("HostSession", "Viewer asks for small video packets (its network drops full-size ones)");
    // VIV-153: a view-only request only ever narrows.  A re-handshake from the
    // same, already-approved viewer keeps the narrowed grant even if the new
    // HELLO drops the flag; anyone else at this address starts from its own.
    {
        const bool asked = (hello_flags & protocol::HELLO_FLAG_VIEW_ONLY) != 0;
        if (!prior_approved) client.grant = host::CapabilityGrant{};
        client.view_only_requested = asked || (prior_approved && client.view_only_requested);
        if (client.view_only_requested) {
            client.grant.input     = false;
            client.grant.clipboard = false;
            client.grant.file_transfer = false;   // nor upload files (VIV-39)
        }
    }
    if (!client.files) setup_files(client, sender);   // VIV-39

    // VIV-112: flag host_loop to switch the live encoder if the negotiated
    // codec differs from what it's currently producing (codec_ tracks the live
    // encoder codec — host_loop calls set_codec() after it applies a switch).
    // We advertised `negotiated` in the ACK above; make it real on the wire.
    negotiated_codec_ = negotiated;
    if (negotiated != codec_) {
        codec_change_pending_ = true;
        log::info("HostSession",
                  "Codec negotiated to %s (client caps 0x%02X, was %s)",
                  negotiated == VideoCodec::HEVC ? "HEVC" : "H.264",
                  client_caps, codec_ == VideoCodec::HEVC ? "HEVC" : "H.264");
    }

    // Seed the idle timer at handshake completion.  Without this a
    // client that connects and never sends any input (looks at a static
    // screen) leaves last_input_time_ at epoch zero, seconds_since_
    // last_input() returns 0, and the GUI idle-timeout never fires.
    last_input_time_ = now;

    // Derive transport cipher pairs — main (video/control) and audio — from
    // the same Noise HKDF.  The handshake object can go away now; keys are
    // committed to CipherStates.
    if (!handshake->finalize(client.send_cs,       client.recv_cs,
                             client.audio_send_cs, client.audio_recv_cs)) {
        log::error("HostSession", "Noise finalize failed — transport not keyed");
        clients_.erase(sender);
        return;
    }
    client.handshake.reset();  // not needed anymore
    client.handshake_complete = true;

    state_ = SessionState::Connected;
    new_client_flag_ = true;

    // VIV-53: connection approval gate.  When the GUI has installed
    // one, every new client lands in Pending and won't receive video
    // or audio frames until the user clicks Accept in the popup that
    // the gate's callback raises.  audio_port is stashed in
    // audio_port_pending and registered with AudioSender only once
    // approval flips Approved (handled in poll()).
    //
    // CLI mode (no gate) or VIVORA_AUTO_ACCEPT=1 dev override → mark
    // Approved immediately and register audio right here, matching
    // pre-VIV-53 behaviour.  The override needs an explicitly truthy
    // value: this bypasses the approval prompt, so VIVORA_AUTO_ACCEPT=0
    // must leave the prompt in place rather than silently disable it.
    client.audio_port_pending = client_audio_port;
    const bool dev_auto = util::env_flag("VIVORA_AUTO_ACCEPT");
    // prior_approved: same viewer re-handshaking an already-approved session —
    // keep it approved and skip the popup (VIV-92).
    // via_password: the viewer proved the unattended-access password inside
    // the handshake (VIV-151), so nobody needs to be at the host to click.
    if (!approval_gate_ || dev_auto || prior_approved || via_password) {
        client.approved = true;
        if (prior_approved) {
            client.grant = prior_grant;   // VIV-97/107
            if (client.view_only_requested) {   // VIV-153: still only narrows
                client.grant.input         = false;
                client.grant.clipboard     = false;
                client.grant.file_transfer = false;
            }
        }
        if (client.files) client.files->set_allow_receive(client.grant.file_transfer);
        // VIV-65: honour the audio grant here too.  For a CLI/dev host with
        // no gate the grant defaults to audio=true; on a prior_approved
        // re-handshake client.grant carries the previously chosen value, so
        // a viewer approved with audio OFF stays muted across reconnects.
        if (audio_sender_ && client.grant.audio && client_audio_port != 0) {
            client.audio_dest.ip   = sender.ip;
            client.audio_dest.port = client_audio_port;
            audio_sender_->add_destination(client.audio_dest, &client.audio_send_cs);
            client.audio_registered = true;
            log::info("HostSession", "Audio destination registered: %u.%u.%u.%u:%u",
                      (client.audio_dest.ip >> 0) & 0xFF, (client.audio_dest.ip >> 8) & 0xFF,
                      (client.audio_dest.ip >> 16) & 0xFF, (client.audio_dest.ip >> 24) & 0xFF,
                      client_audio_port);
        }
        const uint64_t gate_key = host::HostApprovalGate::make_key(sender.ip, sender.port);
        if (approval_gate_ && via_password && !prior_approved) {
            std::string peer_code, pubkey_hex;
            if (have_client_pubkey) {
                pubkey_hex = crypto::hex_encode(client_pubkey, 32);
                peer_code  = peer_code::encode(client_pubkey);
            }
            char ip[32];
            std::snprintf(ip, sizeof(ip), "%u.%u.%u.%u:%u",
                (sender.ip >> 0) & 0xFF, (sender.ip >> 8) & 0xFF,
                (sender.ip >> 16) & 0xFF, (sender.ip >> 24) & 0xFF, sender.port);
            approval_gate_->notify_password_login(gate_key, peer_code, pubkey_hex,
                                                  ip, client_name);
        } else if (approval_gate_) {
            approval_gate_->preapprove(gate_key);
        }
        if (via_password)
            log::info("HostSession", "Viewer let in with the access password");
        send_grant(client);   // VIV-153
    } else {
        // Pending — fire the popup.  The viewer's peer code + pubkey
        // fingerprint come from the static key the IK handshake just
        // authenticated (VIV-61); empty only if the key was unavailable.
        std::string peer_code, pubkey_hex;
        if (have_client_pubkey) {
            pubkey_hex = crypto::hex_encode(client_pubkey, 32);
            peer_code  = peer_code::encode(client_pubkey);
        }
        char ip[32];
        std::snprintf(ip, sizeof(ip), "%u.%u.%u.%u:%u",
            (sender.ip >> 0) & 0xFF, (sender.ip >> 8) & 0xFF,
            (sender.ip >> 16) & 0xFF, (sender.ip >> 24) & 0xFF, sender.port);
        approval_gate_->notify_pending(
            host::HostApprovalGate::make_key(sender.ip, sender.port),
            peer_code, pubkey_hex, ip, client_name, client.view_only_requested);
        log::info("HostSession", "Client %s awaiting approval%s", ip,
                  client.view_only_requested ? " (asks to view only)" : "");
    }

    // BW probe is delayed by ~250ms (see poll()).  Sending it here would
    // blast 1000×1200B at the WiFi radio immediately after HELLO_ACK,
    // which on busy 2.4GHz channels has been observed to fully drown
    // out the HELLO_ACK itself — Linux client never receives msg2,
    // assumes timeout and falls over to relay even when direct LAN
    // would have worked perfectly fine for the actual stream.

    log::info("HostSession", "Client connected from %u.%u.%u.%u:%u (%zu total)",
        (sender.ip >> 0) & 0xFF, (sender.ip >> 8) & 0xFF,
        (sender.ip >> 16) & 0xFF, (sender.ip >> 24) & 0xFF, sender.port,
        clients_.size());
}

void HostSession::recompute_negotiated_codec() {
    // AND the decode caps of every handshaked client — the shared encoder must
    // produce a codec they can all decode.  No clients → assume full caps.
    uint8_t common = CODEC_CAP_ALL_KNOWN;
    bool any = false;
    for (const auto& kv : clients_) {
        if (kv.second.handshake_complete) { common &= kv.second.decode_caps; any = true; }
    }
    if (!any) return;
    const VideoCodec negotiated = choose_codec(common, host_encode_caps_, configured_codec_);
    negotiated_codec_ = negotiated;
    if (negotiated != codec_) {
        codec_change_pending_ = true;
        log::info("HostSession", "Renegotiated codec to %s (common caps 0x%02X)",
                  negotiated == VideoCodec::HEVC ? "HEVC" : "H.264", common);
    }
}

void HostSession::handle_pong(const uint8_t* payload, size_t len,
                              const net::SocketAddr& sender) {
    if (len < 4) return;
    auto* client = find_client(sender);
    if (!client) return;

    uint32_t seq = payload[0] | (payload[1] << 8) | (payload[2] << 16) | (payload[3] << 24);
    if (seq == client->ping_seq) {
        auto now = Clock::now();
        client->rtt_ms = std::chrono::duration<double, std::milli>(now - client->ping_sent_time).count();
    }
}

void HostSession::send_ping(ClientInfo& client) {
    client.ping_seq++;
    client.ping_sent_time = Clock::now();

    protocol::Packet ping;
    ping.header.type = protocol::PacketType::Ping;
    ping.header.seq_no = 0;
    ping.header.timestamp = 0;
    ping.header.flags = 0;
    // Payload: seq(4) | rtt_us(4 LE). Client uses rtt_us to tune NACK timing.
    uint32_t rtt_us = static_cast<uint32_t>(client.rtt_ms * 1000.0);
    ping.payload.resize(8);
    ping.payload[0] = static_cast<uint8_t>(client.ping_seq & 0xFF);
    ping.payload[1] = static_cast<uint8_t>((client.ping_seq >> 8) & 0xFF);
    ping.payload[2] = static_cast<uint8_t>((client.ping_seq >> 16) & 0xFF);
    ping.payload[3] = static_cast<uint8_t>((client.ping_seq >> 24) & 0xFF);
    ping.payload[4] = static_cast<uint8_t>(rtt_us & 0xFF);
    ping.payload[5] = static_cast<uint8_t>((rtt_us >> 8) & 0xFF);
    ping.payload[6] = static_cast<uint8_t>((rtt_us >> 16) & 0xFF);
    ping.payload[7] = static_cast<uint8_t>((rtt_us >> 24) & 0xFF);
    ping.header.payload_len = 8;

    auto wire = ping.serialize();
    send_sealed(client, wire);
}

void HostSession::send_disconnect(ClientInfo& client,
                                  protocol::DisconnectReason reason) {
    // The client already holds recv_cs (the Noise handshake completes before
    // the approval gate), so this rides the same sealed transport as every
    // other host→client control packet.  Best-effort: a single UDP datagram,
    // not retried — the viewer also tears down on the recv timeout as a
    // backstop, this just makes the common case instant (VIV-52).
    protocol::Packet pkt;
    pkt.header.type        = protocol::PacketType::Disconnect;
    pkt.header.seq_no      = 0;
    pkt.header.timestamp   = 0;
    pkt.header.flags       = 0;
    pkt.payload.resize(1);
    pkt.payload[0]         = static_cast<uint8_t>(reason);
    pkt.header.payload_len = 1;
    auto wire = pkt.serialize();
    send_sealed(client, wire);
}

void HostSession::send_codec(ClientInfo& client) {
    protocol::Packet pkt;
    pkt.header.type        = protocol::PacketType::CodecRenegotiate;
    pkt.header.seq_no      = 0;
    pkt.header.timestamp   = 0;
    pkt.header.flags       = 0;
    pkt.payload.assign(1, static_cast<uint8_t>(codec_));
    pkt.header.payload_len = 1;
    auto wire = pkt.serialize();
    send_sealed(client, wire);
}

void HostSession::send_chat_payload(ClientInfo& client,
                                    const std::vector<uint8_t>& payload) {
    protocol::Packet pkt;
    pkt.header.type        = protocol::PacketType::Chat;
    pkt.header.seq_no      = 0;
    pkt.header.timestamp   = 0;
    pkt.header.flags       = 0;
    pkt.payload            = payload;
    pkt.header.payload_len = static_cast<uint16_t>(payload.size());
    auto wire = pkt.serialize();
    send_sealed(client, wire);
}

void HostSession::send_chat(const std::string& text) {
    const int64_t now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        Clock::now().time_since_epoch()).count();
    size_t n = 0;
    for (auto& [addr, client] : clients_) {
        if (!client.handshake_complete || !client.approved) continue;
        const auto payload = client.chat.send(text, now_ms);
        if (payload.empty()) continue;
        send_chat_payload(client, payload);
        ++n;
    }
    log::info("HostSession", "Chat sent to %zu viewer(s) (%zu bytes)", n, text.size());
}

std::vector<IncomingChat> HostSession::take_chat() {
    std::vector<IncomingChat> out;
    out.swap(chat_inbox_);
    return out;
}

void HostSession::send_grant(ClientInfo& client) {
    uint8_t bits = 0;
    if (client.grant.input)         bits |= protocol::GRANT_BIT_INPUT;
    if (client.grant.clipboard)     bits |= protocol::GRANT_BIT_CLIPBOARD;
    if (client.grant.audio)         bits |= protocol::GRANT_BIT_AUDIO;
    if (client.grant.file_transfer) bits |= protocol::GRANT_BIT_FILE;
    protocol::Packet pkt;
    pkt.header.type        = protocol::PacketType::SessionGrant;
    pkt.header.seq_no      = 0;
    pkt.header.timestamp   = 0;
    pkt.header.flags       = 0;
    pkt.payload.assign(1, bits);
    pkt.header.payload_len = 1;
    auto wire = pkt.serialize();
    send_sealed(client, wire);
}

void HostSession::announce_codec() {
    if (!socket_ || clients_.empty()) return;
    for (auto& [addr, client] : clients_) {
        if (!client.handshake_complete) continue;
        send_codec(client);
    }
    log::info("HostSession", "Announced live codec %s to %zu client(s)",
              codec_ == VideoCodec::HEVC ? "HEVC" : "H.264", clients_.size());
}

void HostSession::send_cursor_position(const protocol::CursorPositionMessage& msg) {
    if (!socket_ || clients_.empty()) return;
    protocol::Packet pkt;
    pkt.header.type        = protocol::PacketType::CursorPosition;
    pkt.header.seq_no      = 0;
    pkt.header.timestamp   = 0;
    pkt.header.flags       = 0;
    pkt.payload            = msg.serialize();
    pkt.header.payload_len = static_cast<uint16_t>(pkt.payload.size());
    auto wire = pkt.serialize();
    for (auto& [addr, client] : clients_) {
        // Not before approval: where the mouse is says what the person at
        // the machine is doing (VIV-216).
        if (!client.handshake_complete || !client.approved) continue;
        send_sealed(client, wire);
    }
}

void HostSession::send_stream_info(uint16_t width, uint16_t height,
                                   uint16_t target_fps) {
    if (!socket_ || clients_.empty()) return;
    protocol::StreamInfoMessage msg;
    msg.width      = width;
    msg.height     = height;
    msg.target_fps = target_fps;

    protocol::Packet pkt;
    pkt.header.type        = protocol::PacketType::StreamInfo;
    pkt.header.seq_no      = 0;
    pkt.header.timestamp   = 0;
    pkt.header.flags       = 0;
    pkt.payload            = msg.serialize();
    pkt.header.payload_len = static_cast<uint16_t>(pkt.payload.size());
    auto wire = pkt.serialize();
    for (auto& [addr, client] : clients_) {
        if (!client.handshake_complete) continue;
        send_sealed(client, wire);
    }
    log::info("HostSession", "Sent StreamInfo %ux%u @%u fps to %zu client(s)",
              width, height, target_fps, clients_.size());
}

void HostSession::send_monitor_list(const std::vector<protocol::MonitorDesc>& monitors) {
    if (!socket_ || clients_.empty()) return;
    protocol::MonitorListMessage msg;
    msg.monitors = monitors;

    protocol::Packet pkt;
    pkt.header.type        = protocol::PacketType::MonitorList;
    pkt.header.seq_no      = 0;
    pkt.header.timestamp   = 0;
    pkt.header.flags       = 0;
    pkt.payload            = msg.serialize();
    pkt.header.payload_len = static_cast<uint16_t>(pkt.payload.size());
    auto wire = pkt.serialize();
    for (auto& [addr, client] : clients_) {
        if (!client.handshake_complete) continue;
        send_sealed(client, wire);
    }
    log::info("HostSession", "Sent MonitorList (%zu display(s)) to %zu client(s)",
              monitors.size(), clients_.size());
}

void HostSession::send_encoder_bitrate(uint32_t kbps) {
    if (!socket_ || clients_.empty()) return;
    protocol::Packet pkt;
    pkt.header.type        = protocol::PacketType::HostStats;
    pkt.header.seq_no      = 0;
    pkt.header.timestamp   = 0;
    pkt.header.flags       = 0;
    pkt.payload.resize(4);
    pkt.payload[0] = static_cast<uint8_t>(kbps & 0xFF);
    pkt.payload[1] = static_cast<uint8_t>((kbps >> 8) & 0xFF);
    pkt.payload[2] = static_cast<uint8_t>((kbps >> 16) & 0xFF);
    pkt.payload[3] = static_cast<uint8_t>((kbps >> 24) & 0xFF);
    pkt.header.payload_len = 4;
    auto wire = pkt.serialize();
    for (auto& [addr, client] : clients_) {
        if (!client.handshake_complete) continue;
        send_sealed(client, wire);
    }
}

void HostSession::send_cursor_shape(const protocol::CursorShapeMessage& msg) {
    if (!socket_ || clients_.empty()) return;

    // A typical 32x32 BGRA cursor is 4KB; large high-DPI shapes can hit
    // tens of KB. A single UDP packet gets IP-fragmented by the kernel,
    // and home WiFi gear commonly drops fragmented UDP — so we fragment
    // at the application layer and let the client reassemble.
    //
    // Per-fragment payload layout:
    //   [shape_id:4B LE][frag_idx:1B][frag_count:1B][chunk bytes...]
    // Each chunk carries a slice of the serialized CursorShapeMessage.
    const std::vector<uint8_t> body = msg.serialize();
    constexpr size_t CHUNK_SIZE = 1200;       // safely under typical MTU
    constexpr size_t FRAG_HEADER = 6;         // shape_id(4) + idx(1) + count(1)

    size_t total_chunks = (body.size() + CHUNK_SIZE - 1) / CHUNK_SIZE;
    if (total_chunks == 0) total_chunks = 1;
    if (total_chunks > 255) {
        // Shouldn't happen for sane cursors (<=256x256 caps at ~256KB).
        log::warn("HOST", "Cursor shape too large to fragment: %zu bytes", body.size());
        return;
    }

    for (size_t i = 0; i < total_chunks; ++i) {
        const size_t off = i * CHUNK_SIZE;
        const size_t len = std::min(CHUNK_SIZE, body.size() - off);

        protocol::Packet pkt;
        pkt.header.type      = protocol::PacketType::CursorShape;
        pkt.header.seq_no    = 0;
        pkt.header.timestamp = 0;
        pkt.header.flags     = 0;
        pkt.payload.resize(FRAG_HEADER + len);
        uint8_t* p = pkt.payload.data();
        std::memcpy(p, &msg.shape_id, 4);
        p[4] = static_cast<uint8_t>(i);
        p[5] = static_cast<uint8_t>(total_chunks);
        if (len > 0) std::memcpy(p + FRAG_HEADER, body.data() + off, len);
        pkt.header.payload_len = static_cast<uint16_t>(pkt.payload.size());

        auto wire = pkt.serialize();
        for (auto& [addr, client] : clients_) {
            if (!client.handshake_complete) continue;
            send_sealed(client, wire);
        }
    }
}

void HostSession::broadcast_clipboard_wires() {
    if (!socket_ || clip_tx_wires_.empty()) return;
    for (auto& [addr, client] : clients_) {
        if (!client.handshake_complete) continue;
        if (!client.approved || !client.grant.clipboard) continue;  // VIV-60
        for (const auto& wire : clip_tx_wires_) send_sealed(client, wire);
    }
}

void HostSession::send_clipboard(const protocol::ClipboardMessage& msg) {
    if (!socket_ || clients_.empty()) return;
    const auto frags = protocol::fragment_clipboard(msg, ++clip_tx_id_);
    if (frags.empty()) {
        log::warn("HostSession", "Clipboard message rejected by fragmenter (%zu bytes)",
                  msg.data.size());
        return;
    }
    clip_tx_wires_.clear();
    clip_tx_wires_.reserve(frags.size());
    for (const auto& f : frags) {
        protocol::Packet pkt;
        pkt.header.type        = protocol::PacketType::Clipboard;
        pkt.header.seq_no      = 0;
        pkt.header.timestamp   = 0;
        pkt.header.flags       = 0;
        pkt.payload            = f;
        pkt.header.payload_len = static_cast<uint16_t>(pkt.payload.size());
        clip_tx_wires_.push_back(pkt.serialize());
    }
    broadcast_clipboard_wires();
    clip_last_send_      = Clock::now();
    clip_resend_pending_ = true;
    log::info("HostSession", "Clipboard sent to viewers (%zu bytes, %zu fragment(s))",
              msg.data.size(), frags.size());
}

bool HostSession::take_new_clipboard(protocol::ClipboardMessage& out) {
    if (!pending_clipboard_valid_) return false;
    out = std::move(pending_clipboard_);
    pending_clipboard_       = protocol::ClipboardMessage{};
    pending_clipboard_valid_ = false;
    return true;
}

void HostSession::send_bw_probe(ClientInfo& client) {
    client.probe_id++;
    client.probe_pending = true;
    client.probe_bw_bps = 0;
    client.probe_sent_time = Clock::now();

    for (uint16_t i = 0; i < BW_PROBE_COUNT; ++i) {
        protocol::Packet pkt;
        pkt.header.type = protocol::PacketType::BwProbe;
        pkt.header.seq_no = 0;
        pkt.header.timestamp = 0;
        pkt.header.flags = 0;
        // Payload: probe_id(2B LE) + index(2B LE) + count(2B LE) + padding
        pkt.payload.resize(BW_PROBE_SIZE, 0);
        pkt.payload[0] = static_cast<uint8_t>(client.probe_id & 0xFF);
        pkt.payload[1] = static_cast<uint8_t>((client.probe_id >> 8) & 0xFF);
        pkt.payload[2] = static_cast<uint8_t>(i & 0xFF);
        pkt.payload[3] = static_cast<uint8_t>((i >> 8) & 0xFF);
        pkt.payload[4] = static_cast<uint8_t>(BW_PROBE_COUNT & 0xFF);
        pkt.payload[5] = static_cast<uint8_t>((BW_PROBE_COUNT >> 8) & 0xFF);
        pkt.header.payload_len = BW_PROBE_SIZE;

        auto wire = pkt.serialize();
        send_sealed(client, wire);
    }
    log::info("HostSession", "Sent BW probe (%d x %dB), id=%u",
              BW_PROBE_COUNT, BW_PROBE_SIZE, client.probe_id);
}

void HostSession::handle_bw_probe_ack(const uint8_t* payload, size_t len,
                                      const net::SocketAddr& sender) {
    if (len < 8) return;
    auto* client = find_client(sender);
    if (!client) return;

    uint16_t ack_id = payload[0] | (static_cast<uint16_t>(payload[1]) << 8);
    if (ack_id != client->probe_id) return;

    uint32_t bw_bps = payload[4]
                    | (static_cast<uint32_t>(payload[5]) << 8)
                    | (static_cast<uint32_t>(payload[6]) << 16)
                    | (static_cast<uint32_t>(payload[7]) << 24);
    uint16_t received = payload[2] | (static_cast<uint16_t>(payload[3]) << 8);
    // The receiver reports how fast the train drained through the bottleneck
    // queue, which is the link rate even when the queue overflowed.  If part
    // of the train was lost, that rate was not sustainable: scale it by the
    // share that arrived (VIV-106: "99966 kbps (507/1000)" was half fiction).
    uint32_t usable = bw_bps;
    if (received > 0 && received < BW_PROBE_COUNT)
        usable = static_cast<uint32_t>(static_cast<uint64_t>(bw_bps) * received / BW_PROBE_COUNT);
    client->probe_bw_bps = usable;
    client->probe_pending = false;
    log::info("HostSession", "BW probe result: %u kbps (%u/%u received) -> %u kbps usable",
              bw_bps / 1000, received, BW_PROBE_COUNT, usable / 1000);
}

void HostSession::release_held_input(ClientInfo& client, const char* why) {
    if (client.keys_down.empty() && client.buttons_down == 0) return;
    log::info("HostSession", "Releasing %zu key(s) and button mask 0x%02X held by a viewer (%s)",
              client.keys_down.size(), client.buttons_down, why);
    if (input_injector_) {
        for (const auto& [id, sv] : client.keys_down) {
            protocol::InputEvent up;
            up.type = protocol::InputEventType::KeyUp;
            up.scan_code = sv.first;
            up.vk_code = sv.second;
            input_injector_->inject(up);
        }
        for (int i = 0; i < 8; ++i) {
            if (!(client.buttons_down & (1u << i))) continue;
            protocol::InputEvent up;
            up.type = protocol::InputEventType::MouseButton;
            up.button = static_cast<protocol::MouseButton>(i + 1);
            up.pressed = false;
            input_injector_->inject(up);
        }
    }
    client.keys_down.clear();
    client.buttons_down = 0;
}

void HostSession::handle_input(ClientInfo& client, const uint8_t* payload, size_t len) {
    protocol::InputEvent event;
    if (protocol::InputEvent::deserialize(payload, len, event)) {
        // VIV-97: track what this viewer holds, and reconcile its reports.
        switch (event.type) {
        case protocol::InputEventType::KeyDown:
            client.keys_down[protocol::input_key_id(event)] = {event.scan_code, event.vk_code};
            break;
        case protocol::InputEventType::KeyUp:
            client.keys_down.erase(protocol::input_key_id(event));
            break;
        case protocol::InputEventType::MouseButton:
            if (event.pressed) client.buttons_down |= protocol::mouse_button_bit(event.button);
            else client.buttons_down &= static_cast<uint8_t>(~protocol::mouse_button_bit(event.button));
            break;
        case protocol::InputEventType::State: {
            // Release what we hold that the viewer no longer does.  Never
            // press anything: a late State must not resurrect a key.
            std::vector<std::pair<uint16_t, uint16_t>> release;
            for (auto it = client.keys_down.begin(); it != client.keys_down.end();) {
                if (std::find(event.keys_held.begin(), event.keys_held.end(), it->first)
                    == event.keys_held.end()) {
                    release.push_back(it->second);
                    it = client.keys_down.erase(it);
                } else {
                    ++it;
                }
            }
            const uint8_t stale_buttons = client.buttons_down & static_cast<uint8_t>(~event.buttons_held);
            client.buttons_down &= event.buttons_held;
            if (!release.empty() || stale_buttons)
                log::warn("HostSession",
                          "Input resync: releasing %zu key(s), button mask 0x%02X (a key-up was lost)",
                          release.size(), stale_buttons);
            if (input_injector_) {
                for (const auto& [scan, vk] : release) {
                    protocol::InputEvent up;
                    up.type = protocol::InputEventType::KeyUp;
                    up.scan_code = scan;
                    up.vk_code = vk;
                    input_injector_->inject(up);
                }
                for (int i = 0; i < 8; ++i) {
                    if (!(stale_buttons & (1u << i))) continue;
                    protocol::InputEvent up;
                    up.type = protocol::InputEventType::MouseButton;
                    up.button = static_cast<protocol::MouseButton>(i + 1);
                    up.pressed = false;
                    input_injector_->inject(up);
                }
            }
            return;   // bookkeeping only; not user activity
        }
        default:
            break;
        }
        if (input_injector_) input_injector_->inject(event);
        // Touch last-input for the idle-timeout feature.  Updated for
        // every event, not just successful injection, because client
        // intent is what matters — we'd otherwise mistake an injection
        // failure for an idle session.
        last_input_time_ = Clock::now();
    }
}

int64_t HostSession::seconds_since_last_input() const {
    if (last_input_time_.time_since_epoch().count() == 0) return 0;
    return std::chrono::duration_cast<std::chrono::seconds>(
        Clock::now() - last_input_time_).count();
}

// ── VIV-39 file transfer ──────────────────────────────────────────────────────

std::string HostSession::client_label(const ClientInfo& client) {
    if (!client.device_name.empty()) return client.device_name;
    char ip[32];
    std::snprintf(ip, sizeof(ip), "%u.%u.%u.%u",
        (client.addr.ip >> 0) & 0xFF, (client.addr.ip >> 8) & 0xFF,
        (client.addr.ip >> 16) & 0xFF, (client.addr.ip >> 24) & 0xFF);
    return ip;
}

void HostSession::setup_files(ClientInfo& client, const net::SocketAddr& addr) {
    // The engine's send callback looks the client up by address on every
    // call: ClientInfo lives in a std::map, but a later erase must not leave
    // a dangling pointer behind in a callback.
    client.files = std::make_unique<protocol::FileTransferEngine>(
        [this, addr](const std::vector<uint8_t>& payload) {
            ClientInfo* c = find_client(addr);
            if (!c || !c->handshake_complete) return;
            protocol::Packet pkt;
            pkt.header.type        = protocol::PacketType::FileTransfer;
            pkt.header.seq_no      = 0;
            pkt.header.timestamp   = 0;
            pkt.header.flags       = 0;
            pkt.payload            = payload;
            pkt.header.payload_len = static_cast<uint16_t>(payload.size());
            auto wire = pkt.serialize();
            send_sealed(*c, wire);
        });
    client.files->set_receive_dir(file_receive_dir_.empty() && !file_receive_dir_set_
        ? protocol::FileTransferEngine::default_download_dir() : file_receive_dir_);
    client.files->set_allow_receive(false);   // until approved with the grant
}

void HostSession::drain_files(ClientInfo& client, const char* end_reason) {
    if (!client.files) return;
    client.files->cancel_all(end_reason);
    const uint64_t key = host::HostApprovalGate::make_key(client.addr.ip, client.addr.port);
    for (auto& ev : client.files->take_events()) {
        HostFileEvent he;
        he.client_key = key;
        he.from       = client_label(client);
        he.ev         = std::move(ev);
        file_events_.push_back(std::move(he));
    }
}

void HostSession::set_file_receive_dir(const std::string& dir) {
    file_receive_dir_ = dir;
    file_receive_dir_set_ = true;
    for (auto& kv : clients_)
        if (kv.second.files) kv.second.files->set_receive_dir(dir);
}

int HostSession::send_file(const std::string& utf8_path) {
    const int64_t now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        Clock::now().time_since_epoch()).count();
    int n = 0;
    for (auto& [addr, client] : clients_) {
        if (!client.handshake_complete || !client.approved || !client.files) continue;
        std::string err;
        if (client.files->send_file(utf8_path, now_ms, &err) != 0) {
            ++n;
        } else {
            log::warn("HostSession", "Can't send %s: %s", utf8_path.c_str(), err.c_str());
            for (auto& ev : client.files->take_events()) {
                HostFileEvent he{host::HostApprovalGate::make_key(addr.ip, addr.port),
                                 client_label(client), std::move(ev)};
                file_events_.push_back(std::move(he));
            }
            break;   // the same file fails the same way for everyone
        }
    }
    log::info("HostSession", "Offered a file to %d viewer(s)", n);
    return n;
}

void HostSession::cancel_file(uint64_t client_key, uint32_t id, bool incoming) {
    for (auto& [addr, client] : clients_) {
        if (host::HostApprovalGate::make_key(addr.ip, addr.port) != client_key) continue;
        if (client.files) client.files->cancel(id, incoming);
        return;
    }
}

std::vector<HostFileEvent> HostSession::take_file_events() {
    std::vector<HostFileEvent> out;
    out.swap(file_events_);
    return out;
}

void HostSession::disconnect_all_clients(protocol::DisconnectReason reason) {
    if (clients_.empty()) return;
    log::info("HostSession", "Force-disconnecting %zu client(s), reason %u",
              clients_.size(), static_cast<unsigned>(reason));
    // Tell each viewer why while its cipher state is still live.  Without
    // this they only notice on the recv timeout, report nothing useful, and
    // then reconnect straight back into the same condition.
    for (auto& kv : clients_) {
        send_disconnect(kv.second, reason);
        drain_files(kv.second, "The session ended");
        release_held_input(kv.second, "disconnected");
    }
    clients_.clear();
    state_ = SessionState::Disconnected;
    // Socket stays open — new HELLOs from fresh clients will land in
    // handle_hello and reconnect normally.
}

void HostSession::disconnect_client_by_pubkey(const std::string& pubkey_hex) {
    // Decode the wanted key once and compare raw bytes — inherently
    // case-insensitive and immune to any hex-formatting drift.
    uint8_t want[32];
    if (!crypto::hex_decode_32(pubkey_hex, want)) {
        log::warn("HostSession", "Kick: bad pubkey hex, ignoring");
        return;
    }
    for (auto it = clients_.begin(); it != clients_.end(); ++it) {
        ClientInfo& client = it->second;
        if (!client.has_static_pubkey) continue;
        if (std::memcmp(client.static_pubkey, want, 32) != 0) continue;

        const net::SocketAddr addr = it->first;
        log::info("HostSession",
            "Kicking client %u.%u.%u.%u:%u — removed by the owner or the account",
            (addr.ip >> 0) & 0xFF, (addr.ip >> 8) & 0xFF,
            (addr.ip >> 16) & 0xFF, (addr.ip >> 24) & 0xFF, addr.port);

        // Same teardown as a timed-out client: evict the AudioSender
        // destination (its pointer aliases this client's CipherState) and
        // drop the approval-gate entry so a later reconnect starts fresh
        // (as a non-member it will hit the normal prompt/TOFU path).  The
        // viewer stops receiving frames immediately; it tears its own
        // window down on the next recv timeout, exactly as a rejected
        // client does today.
        // Tell the viewer it was removed so it tears down instantly (and does
        // not auto-reconnect) instead of waiting ~5s for the recv timeout —
        // sent while the cipher is still live (VIV-52).
        send_disconnect(client, protocol::DisconnectReason::Kicked);
        release_held_input(client, "kicked");
        if (audio_sender_) audio_sender_->remove_destination(client.audio_dest);
        if (approval_gate_)
            approval_gate_->forget(host::HostApprovalGate::make_key(addr.ip, addr.port));
        drain_files(client, "The viewer was removed");
        clients_.erase(it);

        if (clients_.empty() && state_ == SessionState::Connected)
            state_ = SessionState::Disconnected;
        return;   // static keys are unique per client
    }
}

size_t HostSession::viewer_count() const {
    size_t n = 0;
    for (auto it = clients_.begin(); it != clients_.end(); ++it) {
        bool seen = false;
        if (it->second.has_static_pubkey) {
            for (auto jt = clients_.begin(); jt != it; ++jt) {
                if (jt->second.has_static_pubkey
                    && std::memcmp(jt->second.static_pubkey, it->second.static_pubkey, 32) == 0) {
                    seen = true;
                    break;
                }
            }
        }
        if (!seen) ++n;
    }
    return n;
}

void HostSession::drop_stale_sessions(const net::SocketAddr& keep) {
    auto kit = clients_.find(keep);
    if (kit == clients_.end() || !kit->second.has_static_pubkey) return;
    const ClientInfo& kept = kit->second;
    std::vector<net::SocketAddr> stale;
    for (const auto& [addr, c] : clients_) {
        if (addr.ip == keep.ip && addr.port == keep.port) continue;
        if (c.has_static_pubkey && std::memcmp(c.static_pubkey, kept.static_pubkey, 32) == 0)
            stale.push_back(addr);
    }
    for (const auto& addr : stale) {
        log::info("HostSession",
                  "Dropping stale session %u.%u.%u.%u:%u — same viewer now on %u.%u.%u.%u:%u",
                  (addr.ip >> 0) & 0xFF, (addr.ip >> 8) & 0xFF, (addr.ip >> 16) & 0xFF,
                  (addr.ip >> 24) & 0xFF, addr.port, (keep.ip >> 0) & 0xFF, (keep.ip >> 8) & 0xFF,
                  (keep.ip >> 16) & 0xFF, (keep.ip >> 24) & 0xFF, keep.port);
        auto it = clients_.find(addr);
        if (it == clients_.end()) continue;
        release_held_input(it->second, "stale session");
        // Same teardown as a timeout: the AudioSender entry aliases this
        // session's cipher, and the gate entry would leave a prompt behind.
        if (audio_sender_ && it->second.audio_registered)
            audio_sender_->remove_destination(it->second.audio_dest);
        if (approval_gate_)
            approval_gate_->forget(host::HostApprovalGate::make_key(addr.ip, addr.port));
        clients_.erase(it);
    }
}

std::string HostSession::host_public_key_hex() const {
    return crypto::hex_encode(host_identity_.public_key, 32);
}

void HostSession::set_relay(const net::SocketAddr& addr, const uint8_t session_id[32]) {
    relay_addr_ = addr;
    std::memcpy(relay_session_id_, session_id, 32);
    relay_session_set_ = true;
}

void HostSession::set_relay_license(const uint8_t token[95]) {
    std::memcpy(relay_license_, token, 95);
    relay_license_set_ = true;
}

int HostSession::transport_send(const uint8_t* data, size_t len, const net::SocketAddr& peer) {
    if (!socket_) return -1;
    // Wrap in DBRL DATA only when the peer is the relay endpoint itself
    // (i.e. this client reached us through the relay so the relay's
    // ip:port is the only path back to it).  Direct-LAN clients have a
    // real ip:port stored in client.addr; we send them straight via
    // the wire even when relay_active_ is true (host BIND'd at startup
    // for OTHER potential clients).  Without this check transport_send
    // funnelled every direct client through the relay too, silently
    // breaking the entire direct-LAN path.
    if (relay_active_ && peer == relay_addr_) {
        namespace rly = net::relay;
        uint8_t buf[rly::MAX_DATA_PACKET];
        const size_t n = rly::encode_data(buf, sizeof(buf), relay_alloc_id_, data, len);
        if (n == 0) return -1;
        return paced_sender_ ? paced_sender_->send_to(buf, n, relay_addr_)
                             : socket_->send_to(buf, n, relay_addr_);
    }
    return paced_sender_ ? paced_sender_->send_to(data, len, peer)
                         : socket_->send_to(data, len, peer);
}

void HostSession::relay_send_keepalive() {
    if (!relay_active_ || !socket_) return;
    namespace rly = net::relay;
    rly::KeepalivePayload k{};
    std::memcpy(k.alloc_id, relay_alloc_id_, 8);
    uint8_t buf[rly::MAX_CONTROL_PACKET];
    const size_t n = rly::encode_keepalive(buf, sizeof(buf), k);
    if (n == 0) return;
    socket_->send_to(buf, n, relay_addr_);
    last_relay_keepalive_ = Clock::now();
}

bool HostSession::relay_bind_blocking() {
    if (!socket_ || !relay_session_set_ || relay_addr_.ip == 0) return false;
    namespace rly = net::relay;
    rly::BindPayload b{};
    std::memcpy(b.session_id, relay_session_id_, 32);
    if (relay_license_set_) {
        b.has_license = true;
        std::memcpy(b.license, relay_license_, 95);
    }
    uint8_t txbuf[rly::MAX_CONTROL_PACKET];
    const size_t txlen = rly::encode_bind(txbuf, sizeof(txbuf), b);
    if (txlen == 0) return false;

    log::info("HostSession", "Relay BIND at %u.%u.%u.%u:%u%s",
              (relay_addr_.ip >>  0) & 0xff, (relay_addr_.ip >>  8) & 0xff,
              (relay_addr_.ip >> 16) & 0xff, (relay_addr_.ip >> 24) & 0xff,
              relay_addr_.port,
              relay_license_set_ ? " [with license]" : "");

    const auto start = std::chrono::steady_clock::now();
    auto next_send = start;
    uint8_t rxbuf[rly::MAX_DATA_PACKET];
    while (true) {
        const auto now = std::chrono::steady_clock::now();
        if (now - start > std::chrono::seconds(3)) break;
        if (now >= next_send) {
            socket_->send_to(txbuf, txlen, relay_addr_);
            next_send = now + std::chrono::milliseconds(200);
        }
        net::SocketAddr sender;
        const int n = socket_->recv_from(rxbuf, sizeof(rxbuf), sender);
        if (n > 0 && n >= 4 && rxbuf[0] == 'D' && rxbuf[1] == 'B'
            && rxbuf[2] == 'R' && rxbuf[3] == 'L') {
            rly::MsgType t; size_t poff = 0, plen = 0;
            if (!rly::parse_header(rxbuf, static_cast<size_t>(n), t, poff, plen)) continue;
            if (t != rly::MsgType::BindAck) continue;
            rly::BindAckPayload ack{};
            if (!rly::decode_bind_ack(rxbuf + poff, plen, ack)) continue;
            // ttl 0 is the relay's refusal (no / expired / non-Pro license,
            // or a full session), not an allocation (VIV-143).
            if (ack.ttl_seconds == 0) {
                log::error("HostSession", "Relay refused the BIND (%s)",
                           relay_license_set_
                               ? "license expired or not Pro, or session already in use"
                               : "no license attached");
                return false;
            }
            std::memcpy(relay_alloc_id_, ack.alloc_id, 8);
            relay_active_         = true;
            last_relay_keepalive_ = std::chrono::steady_clock::now();
            if (sender_) sender_->set_relay_active(relay_addr_, relay_alloc_id_);
            log::info("HostSession",
                "Relay bound: alloc=%02x%02x%02x%02x%02x%02x%02x%02x paired=%d ttl=%us",
                ack.alloc_id[0], ack.alloc_id[1], ack.alloc_id[2], ack.alloc_id[3],
                ack.alloc_id[4], ack.alloc_id[5], ack.alloc_id[6], ack.alloc_id[7],
                ack.paired, ack.ttl_seconds);
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    log::error("HostSession", "Relay BIND timed out");
    return false;
}

void HostSession::send_rendezvous_register() {
    if (!socket_ || rendezvous_addr_.ip == 0) return;
    namespace rdv = net::rdv;
    rdv::RegisterPayload reg{};
    std::memcpy(reg.pubkey, host_identity_.public_key, 32);

    // Advertise LAN candidates so peers behind the same NAT can connect
    // directly without the (usually broken) hairpin path through the
    // public router.  The candidate port is whatever the host bound the
    // main video socket to; the rendezvous gets it from socket_->local_port.
    const uint16_t local_port = socket_->local_port();
    const auto lans = net::enumerate_local_ipv4(rdv::MAX_LAN_CANDIDATES);
    reg.lan_count = static_cast<uint8_t>(std::min(lans.size(), rdv::MAX_LAN_CANDIDATES));
    for (uint8_t i = 0; i < reg.lan_count; ++i) {
        reg.lan[i].ip   = lans[i];
        reg.lan[i].port = local_port;
    }

    uint8_t buf[rdv::MAX_PACKET];
    const size_t n = rdv::encode_register(buf, sizeof(buf), reg);
    if (n == 0) return;
    socket_->send_to(buf, n, rendezvous_addr_);
}

void HostSession::handle_rendezvous_packet(const uint8_t* data, size_t len,
                                           const net::SocketAddr& sender) {
    namespace rdv = net::rdv;
    // Only the rendezvous server may drive this path.  Without this check any
    // remote peer that can reach our UDP port could forge a PunchHint (turning
    // us into a traffic reflector via punch_to()) or a RegisterAck that latches
    // relay_session_set_ onto an attacker-chosen session_id and blocks the
    // host loop inside relay_bind_blocking().  Mirrors the sender==relay_addr_
    // guard on the relay-forwarded path in handle_packet().
    if (rendezvous_addr_.ip == 0 || sender != rendezvous_addr_) return;

    rdv::MsgType type;
    size_t poff = 0, plen = 0;
    if (!rdv::parse_header(data, len, type, poff, plen)) return;

    switch (type) {
    case rdv::MsgType::RegisterAck: {
        rdv::RegisterAckPayload p;
        if (!rdv::decode_register_ack(data + poff, plen, p)) break;
        log::info("HostSession",
                  "Rendezvous OK: reflexive %u.%u.%u.%u:%u (TTL %us)",
                  (p.reflexive_ip >>  0) & 0xff, (p.reflexive_ip >>  8) & 0xff,
                  (p.reflexive_ip >> 16) & 0xff, (p.reflexive_ip >> 24) & 0xff,
                  p.reflexive_port, p.ttl_seconds);
        // Keep the cached reflexive address current (VIV-57).  Every
        // RegisterAck carries the source endpoint the rendezvous just
        // observed on this very socket — a strictly fresher observation
        // than the startup STUN exchange, and free: re-running
        // StunClient::discover() here would block the host loop up to 1 s
        // and swallow inbound session packets while it waits.  After a
        // network change (new local IP / NAT binding) the forced
        // re-register both updates the server's mapping and, via this
        // ack, our own notion of the reflexive address.
        const net::SocketAddr fresh{ p.reflexive_ip, p.reflexive_port };
        if (fresh.ip != 0 && fresh != reflexive_addr_) {
            if (reflexive_addr_.ip != 0) {
                log::info("HostSession",
                          "Reflexive address changed: %u.%u.%u.%u:%u -> %u.%u.%u.%u:%u",
                          (reflexive_addr_.ip >>  0) & 0xff, (reflexive_addr_.ip >>  8) & 0xff,
                          (reflexive_addr_.ip >> 16) & 0xff, (reflexive_addr_.ip >> 24) & 0xff,
                          reflexive_addr_.port,
                          (fresh.ip >>  0) & 0xff, (fresh.ip >>  8) & 0xff,
                          (fresh.ip >> 16) & 0xff, (fresh.ip >> 24) & 0xff,
                          fresh.port);
            }
            reflexive_addr_ = fresh;
        }
        // If the user enabled relay mode (--relay) without manually
        // pinning a session_id, fill the session_id from this RegisterAck
        // and BIND now — this is the path that makes --relay-session
        // HEX64 unnecessary in normal Pro flows.  Self-host setups
        // without --relay are unaffected: we never auto-route media
        // through an unrelated relay just because rdv mentioned one.
        if (p.relay_ip != 0
            && relay_addr_.ip != 0 && !relay_session_set_
            && !relay_active_) {
            std::memcpy(relay_session_id_, p.session_id, 32);
            relay_session_set_ = true;
            log::info("HostSession",
                "Using rendezvous-minted relay session_id (no manual --relay-session needed)");
            relay_bind_blocking();
        }
        break;
    }
    case rdv::MsgType::PunchHint: {
        rdv::PunchHintPayload p;
        if (!rdv::decode_punch_hint(data + poff, plen, p)) break;
        net::SocketAddr client_ep{ p.client_ip, p.client_port };
        log::info("HostSession",
                  "PunchHint: client at %u.%u.%u.%u:%u — opening pinhole",
                  (p.client_ip >>  0) & 0xff, (p.client_ip >>  8) & 0xff,
                  (p.client_ip >> 16) & 0xff, (p.client_ip >> 24) & 0xff,
                  p.client_port);
        punch_to(client_ep);
        break;
    }
    default:
        // Server shouldn't be sending us Register/Lookup; ignore quietly.
        (void)sender;
        break;
    }
}

void HostSession::punch_to(const net::SocketAddr& client) {
    if (!socket_) return;
    // Send 3 small one-byte UDP packets to the client.  The client side will
    // ignore them (length < PacketHeader::WIRE_SIZE → handle_packet bails
    // immediately) but the NAT in front of us now has an outbound binding
    // toward client_addr, so its return HELLOs will land on this socket.
    // Three packets gives us margin against a single drop.
    const uint8_t pad = 0x00;
    for (int i = 0; i < 3; ++i) socket_->send_to(&pad, 1, client);
}

} // namespace vivora::host
