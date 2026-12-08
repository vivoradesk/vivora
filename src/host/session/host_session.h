// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#pragma once

#include "common/codec/video_codec.h"
#include "common/crypto/access_throttle.h"
#include "common/crypto/noise_nk.h"
#include "common/protocol/packet.h"
#include "common/net/socket.h"
#include "common/protocol/chat_channel.h"
#include "common/protocol/clipboard_message.h"
#include "common/protocol/file_transfer.h"
#include "common/protocol/cursor_message.h"
#include "common/protocol/monitor_info.h"
#include "common/protocol/stream_info.h"
#include "host/session/host_approval_gate.h"
#include "host/session/video_sender.h"
#include "host/session/paced_sender.h"
#include "host/audio/audio_sender.h"
#include "host/input/input_injector.h"
#include "common/utils/types.h"
#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <functional>
#include <string>

namespace vivora::host {

enum class SessionState { WaitingForClient, Connected, Disconnected };

// Per-client state tracked by the host.
struct ClientInfo {
    net::SocketAddr addr{};
    TimePoint connected_time;
    TimePoint last_recv_time;
    TimePoint last_ping_time;
    TimePoint ping_sent_time;
    uint32_t  ping_seq      = 0;
    double    rtt_ms         = 0.0;
    double    last_rtt_sent  = -1.0;
    bool      idr_needed     = true;
    float     loss_rate      = 0.0f;

    // Bandwidth probe state (per-client).
    uint16_t  probe_id       = 0;
    uint32_t  probe_bw_bps   = 0;
    bool      probe_pending  = false;
    bool      probe_scheduled = false;   // true once probe is queued; cleared after first run
    TimePoint probe_sent_time;

    // Adaptive framerate feedback from this client (Phase A/B: stored
    // and logged; Phase C will feed it into the encoder).
    uint16_t  perf_target_fps = 60;
    uint8_t   perf_reject_pct = 0;
    uint8_t   perf_drop_pct   = 0;
    // Client's user-configured bitrate cap (kbps, 0 = none) from
    // PerfReport bytes [4..8).
    uint32_t  bitrate_cap_kbps = 0;

    // Noise_NK handshake state.  `handshake` is created on msg1 arrival and
    // destroyed once finalize() has populated `send_cs` / `recv_cs`.
    // `handshake_complete` gates any transport-level decrypt/encrypt.
    // `audio_send_cs` / `audio_recv_cs` are derived in the same finalize()
    // call from two extra HKDF outputs — used exclusively on the audio
    // socket so the nonce counters stay independent from video.
    std::unique_ptr<crypto::HandshakeStateNK> handshake;
    crypto::CipherState send_cs;
    crypto::CipherState recv_cs;
    crypto::CipherState audio_send_cs;
    crypto::CipherState audio_recv_cs;
    bool handshake_complete = false;

    // Viewer's authenticated long-term static key (VIV-61) and the time of
    // the last accepted HELLO.  Used to damp HELLO replays (VIV-92): a
    // re-handshake from the SAME static key preserves an existing approval
    // instead of re-prompting, and HELLOs arriving faster than the client's
    // own retry cadence are dropped.
    uint8_t   static_pubkey[32] = {};
    bool      has_static_pubkey = false;
    TimePoint last_hello_time{};
    // A sealed packet from this address has decrypted: the viewer is really
    // talking to us here (VIV-107).  Other sessions with the same static key
    // are then stale -- a reconnect from a new port, or the losers of a
    // same-NAT candidate race -- and are dropped at once instead of lingering
    // until the 5 s timeout, halving the bitrate meanwhile.
    bool      confirmed = false;

    // What this viewer's input has pressed on the host and not yet released
    // (VIV-97): key id -> (scan, vk) to replay the release, and a mouse
    // button bitmask.  Reconciled against the viewer's State reports, and
    // released in full when the session ends.
    std::map<uint16_t, std::pair<uint16_t, uint16_t>> keys_down;
    uint8_t buttons_down = 0;

    // Where audio packets are sent for this client (client IP + the
    // audio_port the client advertised in its HELLO).  Mirrored into
    // AudioSender's destination list at handshake completion; we keep
    // a copy here so we can evict the AudioSender entry when this
    // client is removed (its CipherState would otherwise be freed
    // while AudioSender still holds a pointer to it).
    net::SocketAddr audio_dest{};

    // VIV-53 approval gate.  Latches once the HostApprovalGate reports
    // Approved so we don't keep re-querying the mutex per frame.
    // false → client is in Pending state (or gate is null = CLI mode,
    // in which case ::poll initialises to true on first frame).
    bool approved = false;
    // Per-connection capabilities granted at approval (VIV-60).  `input`
    // is enforced (view-only when false); clipboard/file_transfer flags
    // are stored for those features to honour when they ship.
    CapabilityGrant grant{};
    // Audio destination registered with AudioSender?  Cleared until
    // approval lands so a Rejected client never gets audio bytes.
    bool audio_registered = false;
    // Client's advertised audio port from HELLO — held until approval
    // promotes it into AudioSender's destination list.
    uint16_t audio_port_pending = 0;

    // Clipboard fragment reassembly for this viewer (VIV-22).  Fed only when
    // the client is approved AND its grant has clipboard enabled.
    protocol::ClipboardReassembler clipboard_rx;

    // VIV-112: codecs this client advertised it can decode (VideoCodecCaps
    // bitmask, from the HELLO tail or a runtime CodecRenegotiate).  Defaults to
    // "both" so a legacy client that sends no caps is treated as fully capable —
    // preserving the pre-VIV-112 host-dictates behaviour for it.
    uint8_t decode_caps = CODEC_CAP_ALL_KNOWN;

    // The viewer asked to watch only (HELLO_FLAG_VIEW_ONLY, VIV-153).  Caps
    // the grant: whatever the host user ticks, input and clipboard stay off.
    bool view_only_requested = false;

    // VIV-118: the viewer assembles fragments of any size, and whether it
    // asked for small ones (its path drops full-size packets).
    bool flex_fragments = false;
    bool small_packets  = false;

    // VIV-196: when the viewer was last told it is waiting for approval.
    std::chrono::steady_clock::time_point last_pending_note{};

    // VIV-153 text chat with this viewer, and the name it gave in its HELLO
    // (labels its messages for the person at the host).
    protocol::ChatChannel chat;
    std::string           device_name;

    // VIV-39 file transfer with this viewer, created at handshake.  Its
    // transfers are labelled with device_name above.
    std::unique_ptr<protocol::FileTransferEngine> files;

    // VIV-119 long-term-reference recovery.  `ltr_recovery_needed`: this
    // viewer lost a frame and said a recovery picture from a reference it
    // confirmed would do (IdrRequest with IDR_REQ_LTR_OK).  `ltr_acked`:
    // the reference pictures (by wire timestamp) it confirmed decoding,
    // newest last.  An empty IdrRequest means its decoder lost them all.
    bool ltr_recovery_needed = false;
    std::vector<uint32_t> ltr_acked;
    uint32_t ltr_last_decoded_ts = 0;   // from that request: last picture decoded
};

// A chat message from a viewer, handed to the GUI (VIV-153).
struct IncomingChat {
    std::string from;   // the viewer's device name, or its address
    std::string text;
};

// A file-transfer event for the GUI, tagged with which viewer (VIV-39).
struct HostFileEvent {
    uint64_t                              client_key = 0;   // HostApprovalGate::make_key
    std::string                           from;             // viewer device name / address
    protocol::FileTransferEngine::Event   ev;
};

class HostSession {
public:
    static constexpr uint16_t DEFAULT_PORT = 9876;
    static constexpr int64_t DISCONNECT_TIMEOUT_MS = 5000;
    static constexpr int64_t PING_INTERVAL_MS = 1000;
    // Minimum spacing between accepted HELLOs from an already-handshaked
    // address (VIV-92).  Below the client's 500ms HELLO retry cadence so
    // legitimate dropped-msg2 retries still get serviced, but a spoofed /
    // replayed msg1 flood can't rebuild the session on every packet.
    static constexpr int64_t REHANDSHAKE_COOLDOWN_MS = 400;

    bool start(uint16_t port = DEFAULT_PORT);

    // The port actually bound, which is not always the one asked for: a busy
    // port is stepped over rather than being fatal (VIV-19).  0 before start().
    uint16_t port() const { return port_; }
    void stop();

    // Override the host-identity file location. Empty string (default) picks
    // the platform-native path from default_host_key_path().  Must be called
    // before start() — we load the key once at startup.
    void set_host_identity_path(const std::string& path) { host_identity_path_ = path; }

    // Unattended-access password (VIV-151).  start() loads the derived key
    // from access_psk_path_for(host identity path); no file = no password,
    // and every viewer goes through the approval gate as before.  Call this
    // from any thread after the file changed (set or cleared in Settings):
    // the next poll() re-reads it.
    void request_access_password_reload() { access_reload_pending_ = true; }
    bool access_password_enabled() const { return access_psk_set_; }

    // Host's long-term Curve25519 public key, as a 64-char lowercase hex
    // string.  Use this to print on startup / show in a QR so the client can
    // pin it via --host-key HEX.  Valid after start() succeeds.
    std::string host_public_key_hex() const;

    // Optional STUN server used at start() to discover our reflexive
    // (public) address. ip=0 disables it. The discovered address is only
    // logged today — it becomes the rendezvous point for p2p hole-punching
    // once signaling is in place.
    void set_stun_server(const net::SocketAddr& addr) { stun_server_ = addr; }
    net::SocketAddr reflexive_addr() const { return reflexive_addr_; }

    // Optional rendezvous server.  When set, start() registers the host's
    // long-term pubkey at the rendezvous so clients can locate us by id
    // through --peer.  poll() refreshes the registration every 30s and
    // reacts to PunchHint by opening a NAT pinhole toward the client.
    void set_rendezvous(const net::SocketAddr& addr) { rendezvous_addr_ = addr; }

    // Optional relay endpoint + 32-byte session id agreed with the client
    // out of band.  When set, start() BINDs to the relay and every
    // outbound packet to the (single) connected client goes through
    // relay-wrapped DBRL DATA; inbound DBRL DATA from the relay is
    // unwrapped and dispatched as if from the client's direct endpoint.
    // V1 limitation: only one concurrent client in relay mode (one
    // session_id, one binding); multi-client relay needs per-client
    // session_ids minted by the rendezvous, deferred to a later commit.
    void set_relay(const net::SocketAddr& addr, const uint8_t session_id[32]);
    // Endpoint-only: configure relay, but leave session_id to be filled
    // from the rendezvous RegisterAck.  Used when --relay is passed
    // without --relay-session.
    void set_relay_endpoint(const net::SocketAddr& addr) { relay_addr_ = addr; }
    // Optional 95-byte license token attached to the relay BIND.  Required
    // when the configured relay enforces --require-license; ignored by
    // self-host instances.
    void set_relay_license(const uint8_t token[95]);

    // Advertise which codec the host is encoding in RIGHT NOW.  Sent to the
    // client in HELLO_ACK so it can initialise the matching decoder.  host_loop
    // calls this after a live encoder switch so codec_ tracks the wire codec.
    // It intentionally does NOT touch configured_codec_ — a runtime downgrade
    // must not lower the negotiation ceiling for future clients.
    void set_codec(VideoCodec codec) { codec_ = codec; }
    VideoCodec codec() const { return codec_; }

    // Seed the configured codec PREFERENCE/CEILING (host --codec / GUI setting)
    // once at startup.  choose_codec() is capped at this, never at the live
    // codec_ — otherwise a single H.264-only client would permanently pin the
    // host to H.264 (VIV-112).  Also seeds the live codec_ to the same value.
    void set_configured_codec(VideoCodec codec) { configured_codec_ = codec; codec_ = codec; }

    // VIV-53 per-client approval gate.  When set, every new client
    // that completes handshake lands in Pending state — HostSession
    // skips frame sends + audio registration for it until the GUI
    // calls gate.set_state(key, Approved).  null = CLI mode, every
    // handshake is implicitly approved on completion.
    void set_approval_gate(std::shared_ptr<host::HostApprovalGate> gate) {
        approval_gate_ = std::move(gate);
    }

    // Force an immediate rendezvous re-registration on the next poll
    // iteration, bypassing the RDV_KEEPALIVE_S pacing.  Wired to the
    // GUI Refresh button so the user can "kick" the registration if
    // they suspect the server lost their entry.  Atomic flag — safe
    // to set from any thread.
    void request_rendezvous_refresh() { rendezvous_refresh_pending_ = true; }

    // Process incoming packets (handshake, pong). Call frequently.
    void poll();

    // Drain the next chunk of a keyframe being send-paced (VIV-82 option B).
    // Call every host-loop tick; clock-gated, sends nothing until the chunk
    // interval elapses.  No-op when no keyframe is pacing or pacing is off.
    void drain_kf_pacer();

    // Send an encoded frame to ALL connected clients.
    // Returns number of packets sent (sum), or -1 if no clients.
    // fec_enabled=false bypasses FEC for this frame (used by heartbeat
    // path on a static screen — losing a heartbeat is harmless and
    // putting it through FEC just inflates the failure counter).
    int send_frame(const uint8_t* data, size_t data_len,
                   uint16_t frame_seq, uint32_t timestamp, bool keyframe,
                   bool fec_enabled = true);

    // Force-emit parity for the in-flight FEC group and broadcast it to
    // every client, for the case where capture stops mid-group on a
    // static screen and the client never gets enough data to recover the
    // last partial frame. Returns total packets sent (0 if no group was
    // pending). See VideoSender::flush_pending_fec.
    int flush_video_fec(uint16_t frame_seq, uint32_t timestamp);

    void set_screen_resolution(uint32_t w, uint32_t h) {
        pending_screen_w_ = w;
        pending_screen_h_ = h;
        if (input_injector_) input_injector_->set_screen_resolution(w, h);
    }

    // Virtual-desktop origin of the captured display (VIV-50) — non-zero when
    // the host streams a non-primary monitor.  Same pending pattern as the
    // resolution: applied when the injector is created.
    void set_screen_origin(int32_t x, int32_t y) {
        pending_origin_x_ = x;
        pending_origin_y_ = y;
        if (input_injector_) input_injector_->set_screen_origin(x, y);
    }

    // Aggregate state across all clients.
    SessionState state() const { return state_; }
    size_t client_count() const { return clients_.size(); }
    // Distinct viewers: sessions sharing a static key count once (VIV-107).
    // What the bitrate split should divide by.
    size_t viewer_count() const;

    // Seconds since the host last received a mouse / keyboard event from
    // ANY client.  0 if no input has ever been received this session.
    // GUI uses this for the idle-timeout warning + auto-disconnect feature.
    int64_t seconds_since_last_input() const;

    // Force-disconnect every currently-attached client.  Socket stays open and
    // new clients can still connect.  The reason goes out as a sealed
    // Disconnect packet so the viewer shows why and, crucially, does NOT
    // auto-reconnect -- dropping clients silently left a viewer retrying for
    // its full five-minute budget into a host that could not serve it.
    void disconnect_all_clients(
        protocol::DisconnectReason reason = protocol::DisconnectReason::HostShutdown);

    // VIV-52: drop the single client whose authenticated static key matches
    // `pubkey_hex` (case-insensitive), if one is attached.  Used to kick a
    // viewer the instant its device loses account membership.  No-op when no
    // attached client matches or the hex fails to decode.  Reuses the same
    // teardown as a timed-out client (audio-destination eviction + approval-
    // gate forget + erase from clients_).
    void disconnect_client_by_pubkey(const std::string& pubkey_hex);

    // True if ANY client needs an IDR (new connect or explicit request).
    bool idr_needed() const;
    void clear_idr_needed();

    // VIV-119: true if a viewer asked for a recovery picture rather than an
    // IDR.  ltr_confirmed_by_recovering(ts): every such viewer confirmed the
    // reference picture `ts`.  Clearing happens when the host answers, with
    // either a recovery picture or an IDR (which satisfies it too).
    bool ltr_recovery_needed() const;
    bool ltr_confirmed_by_recovering(uint32_t ts) const;
    // The last decoded picture of each viewer waiting for a recovery.
    std::vector<uint32_t> ltr_recovering_last_decoded() const;
    void clear_ltr_recovery_needed();

    // VIV-119: tell every viewer what the next picture is (see
    // ltr_message.h).  Sent just before that picture's fragments.
    void send_ref_info(uint32_t frame_ts, uint8_t flags, uint32_t ref_ts);

    // Worst-case RTT across all clients (for bitrate controller).
    double rtt_ms() const;

    // Max loss rate across all clients.
    float last_loss_rate() const;

    // Effective (post-FEC/NACK) loss the client actually suffered — the worst
    // drop/reject % across clients, as a 0..1 ratio.  This is what the bitrate
    // controller should react to: raw channel loss that FEC fully recovers must
    // NOT hold the bitrate down (VIV-82) — only undelivered frames should.
    float last_effective_loss() const;

    // Best probe result (lowest ceiling wins for conservative adaptation).
    uint32_t probe_bw_bps() const;
    bool probe_pending() const;

    // Worst-case target_fps across all connected clients (the host has
    // to throttle to the slowest viewer).  `cap` is the host's configured
    // framerate ceiling (VIV-67): the answer never exceeds it, and it is
    // returned as-is when there are no clients yet.  Floors at 15 to keep
    // interactivity from collapsing.
    uint16_t min_perf_target_fps(uint16_t cap = 60) const;

    // Tightest user-configured bitrate cap across connected clients, in
    // bps (0 = nobody requested one).  Fed into the bitrate controller as
    // a hard clamp so a viewer can bound the stream it receives.
    uint32_t min_client_bitrate_cap_bps() const;

    // VIV-114: true when at least one attached client is reached THROUGH
    // the relay (its packets arrive via the relay conduit and it is keyed
    // under the synthetic sentinel addr, not a real ip:port).  The host
    // fans one encoded stream to all clients, so any relayed client means
    // the shared stream traverses the free relay box — host_loop uses this
    // to clamp the encoder to the conservative relay profile (wire budget +
    // fps cap), decoupled from the P2P adaptive path.  A purely direct-LAN
    // client returns false even when the host also happens to be relay-bound
    // for other potential peers, so P2P sessions keep the full behaviour.
    bool any_client_relayed() const;

    VideoSender* sender() { return sender_.get(); }
    AudioSender* audio_sender() { return audio_sender_.get(); }

    // Broadcast a cursor position packet to all connected clients (unreliable).
    void send_cursor_position(const protocol::CursorPositionMessage& msg);
    // Broadcast a cursor shape packet to all connected clients. Caller is
    // expected to send 2-3 times (spaced ~100ms apart) to survive UDP loss.
    void send_cursor_shape(const protocol::CursorShapeMessage& msg);

    // Broadcast the real (pre-padding) stream dimensions so the client can
    // trim encoder-alignment padding and scale mouse input correctly.
    // target_fps = currently applied framerate target (user cap after
    // adaptive clamping) so clients can display the effective rate.
    void send_stream_info(uint16_t width, uint16_t height, uint16_t target_fps);

    // Broadcast the current encoder target bitrate (kbps) so the client HUD can
    // show "encoding (actual)" — the gently-climbing target vs the measured
    // wire rate that fills it on content (VIV-82).
    void send_encoder_bitrate(uint32_t kbps);

    // VIV-50 monitor selection.  The session only marshals the wire messages;
    // host_loop owns the capture platform, so it answers a list request by
    // enumerating the platform and applies a switch request to it.
    //
    // consume_monitor_list_request(): true (and reset) if any client asked for
    // the display list since the last check — host_loop replies via
    // send_monitor_list(platform.list_monitors()).
    bool consume_monitor_list_request() {
        bool v = monitor_list_requested_;
        monitor_list_requested_ = false;
        return v;
    }
    // consume_monitor_select(): writes the requested display index and returns
    // true if a switch is pending (reset on read), else false.
    bool consume_monitor_select(uint32_t& index) {
        if (!monitor_select_pending_) return false;
        index = monitor_select_index_;
        monitor_select_pending_ = false;
        return true;
    }
    // Broadcast the capturable-display list to all connected clients.
    void send_monitor_list(const std::vector<protocol::MonitorDesc>& monitors);
    // Tell every connected client which codec the live encoder now produces
    // (host -> client CodecRenegotiate, VIV-147).  A client only learns the
    // codec from HELLO_ACK otherwise, so any mid-session change — negotiation
    // or a monitor switch that promotes H.264 to HEVC — must be announced or
    // the connected viewers keep feeding the new bitstream to the old decoder.
    void announce_codec();

    // VIV-112 codec negotiation.  consume_codec_change(): true (and reset) if a
    // handshake or runtime renegotiation picked a codec different from the one
    // the encoder is currently producing — host_loop applies it via
    // platform.set_codec() + encoder rebuild, then set_codec() here re-syncs
    // codec_ so future HELLO_ACKs advertise the live codec.
    bool consume_codec_change(VideoCodec& out) {
        if (!codec_change_pending_) return false;
        out = negotiated_codec_;
        codec_change_pending_ = false;
        return true;
    }
    // Advertise which codecs the host's encoder backend can produce (defaults
    // to H.264 + HEVC).  Lets a backend that can only do one narrow the
    // negotiation set.
    void set_host_encode_caps(uint8_t caps) { if (caps) host_encode_caps_ = caps; }

    // VIV-22 clipboard sync.  send_clipboard() fragments the message and
    // broadcasts it to every approved client whose grant has clipboard
    // enabled; the prepared wires are re-broadcast once ~150ms later from
    // poll() for UDP-loss resilience (receiver dedups by clip_id).
    void send_clipboard(const protocol::ClipboardMessage& msg);

    // VIV-39 file transfer.  Files viewers send land in `dir` (UTF-8),
    // provided their grant allows it.  send_file() offers a file to every
    // approved viewer and returns how many it went to.
    void set_file_receive_dir(const std::string& dir);
    int  send_file(const std::string& utf8_path);
    void cancel_file(uint64_t client_key, uint32_t id, bool incoming);
    std::vector<HostFileEvent> take_file_events();
    // Pop the latest fully-reassembled clipboard received from any approved
    // viewer since the last call (latest wins).  Returns false if none.
    bool take_new_clipboard(protocol::ClipboardMessage& out);

    // VIV-153 text chat.  send_chat() goes to every approved viewer;
    // take_chat() pops what viewers sent since the last call.
    void send_chat(const std::string& text);
    std::vector<IncomingChat> take_chat();

    // True when a new client just connected since last check.
    // True when at least one connected client is NOT on this machine.  A
    // loopback-only session must not have its cursor teleported by the
    // monitor-switch seeding — that IS the user's physical mouse (VIV-50).
    bool has_remote_clients() const {
        for (const auto& [addr, info] : clients_)
            if (!addr.is_loopback()) return true;
        return false;
    }

    // Consumed (reset) on read — used by host loop for warmup arming.
    bool consume_new_client_flag() {
        bool v = new_client_flag_;
        new_client_flag_ = false;
        return v;
    }

private:
    void handle_packet(const uint8_t* data, size_t len, const net::SocketAddr& sender);
    void handle_hello(const uint8_t* payload, size_t len, const net::SocketAddr& sender);
    // Rendezvous wire integration — DBRV-magic packets are demuxed off the
    // top of handle_packet and forwarded here.  Same socket as video so any
    // NAT pinhole the rendezvous server opens (via REGISTER round-trip) is
    // exactly the binding the client will reach.
    void send_rendezvous_register();
    void handle_rendezvous_packet(const uint8_t* data, size_t len, const net::SocketAddr& sender);
    // Called from handle_rendezvous_packet on PunchHint — sends a tiny UDP
    // probe toward the inbound client so port-restricted NATs accept the
    // upcoming HELLO.  The client side will be retrying HELLO anyway.
    void punch_to(const net::SocketAddr& client);
    // Seal `wire` with client's send_cs and push it out the main socket.
    // Returns true on success.  Used by every non-handshake send path so the
    // encryption layer lives in exactly one place.
    bool send_sealed(ClientInfo& client, const std::vector<uint8_t>& wire);
    void handle_pong(const uint8_t* payload, size_t len, const net::SocketAddr& sender);
    // VIV-107: drop every other session of the viewer confirmed at `keep`.
    void drop_stale_sessions(const net::SocketAddr& keep);
    void handle_input(ClientInfo& client, const uint8_t* payload, size_t len);
    // Release everything `client` holds down on the host (VIV-97).
    void release_held_input(ClientInfo& client, const char* why);
    void handle_bw_probe_ack(const uint8_t* payload, size_t len, const net::SocketAddr& sender);
    void send_ping(ClientInfo& client);
    // Seal + send a single-reason-byte Disconnect to `client` so the viewer
    // tears down instantly and does NOT auto-reconnect (VIV-52).  Sent on the
    // reject and kick paths only; a plain idle timeout stays silent.
    void send_disconnect(ClientInfo& client, protocol::DisconnectReason reason);
    void send_codec(ClientInfo& client);   // one client's share of announce_codec()
    // Tell the viewer what it was granted (SessionGrant, VIV-153), so it stops
    // sending input the host would drop and shows why.
    void send_grant(ClientInfo& client);
    void send_bw_probe(ClientInfo& client);

    ClientInfo* find_client(const net::SocketAddr& addr);

    // Real listening port; see port().

    uint16_t port_ = 0;

    std::unique_ptr<net::IUdpSocket> socket_;
    std::unique_ptr<net::IUdpSocket> audio_socket_;
    std::unique_ptr<VideoSender> sender_;
    // VIV-118: pick the video packet size for the connected viewers before
    // each frame; logs a viewer that blocks small packets once.
    void apply_video_packet_size();
    bool small_packets_blocked_logged_ = false;
    // Decoupled paced sender (VIV-82): all sealed wire sends route through it
    // so a frame goes out spread, not as a WiFi-dropping micro-burst.  Owns a
    // send thread that uses socket_ — reset before socket_ in stop().
    std::unique_ptr<PacedSender> paced_sender_;
    std::unique_ptr<AudioSender> audio_sender_;

    // Keyframe send-pacer (VIV-82 option B): a big keyframe is drained a chunk
    // at a time across host-loop ticks (clock-gated, no sleep) so it doesn't go
    // out as one ~100-packet burst the WiFi AP drops wholesale.  P-frames send
    // immediately.  Gated by VIVORA_KF_PACE.
    struct KfPacer {
        std::vector<std::vector<uint8_t>> wires;   // copy of prepared keyframe wires
        std::vector<net::SocketAddr>      dests;   // clients at enqueue time
        size_t            pos = 0;
        TimePoint         last_chunk{};
        bool              active = false;
    };
    KfPacer kf_pacer_;
    bool    kf_pace_enabled_ = false;
    // 1 packet per ~100 µs (~88 Mbps) — the rate the BW probe measured as
    // loss-free on this WiFi.  Sending even a small chunk (8) back-to-back
    // still overran the AP; one-at-a-time is what stays clean.  The host loop
    // spins far faster than 100 µs during the inter-capture idle, so this is
    // clock-gated with no sleep.
    static constexpr size_t  KF_PACE_CHUNK  = 1;
    static constexpr int64_t KF_PACE_GAP_US = 100;
    // Pace any frame with more than this many packets — P-frames burst-lose on
    // WiFi too (just smaller), which cut the bitrate to 3-5 Mbps; tiny frames
    // skip pacing to avoid needless latency.  A frame paces in size*100µs, well
    // under a 60fps interval.
    static constexpr size_t  PACE_MIN_PACKETS = 4;
    std::unique_ptr<InputInjector> input_injector_;
    SessionState state_ = SessionState::WaitingForClient;

    // Connected clients keyed by address.
    std::map<net::SocketAddr, ClientInfo> clients_;
    bool new_client_flag_ = false;

    // Last input event (mouse / keyboard) from any client, in
    // monotonic clock domain.  Default-constructed value means "no
    // input yet this session".  Updated in handle_input.
    TimePoint last_input_time_{};
    // The codec the live encoder is CURRENTLY producing (advertised in
    // HELLO_ACK).  Seeded at startup and updated by set_codec() after each
    // live switch.  choose_codec() compares its result against this to decide
    // whether an encoder rebuild is needed — it is NOT the negotiation ceiling.
    VideoCodec codec_ = VideoCodec::HEVC;
    // Configured codec PREFERENCE/CEILING (host --codec / GUI setting), seeded
    // once via set_configured_codec() and never mutated by a runtime downgrade.
    // With VIV-112 this is the ceiling choose_codec() honours: negotiation may
    // downgrade below it for a client that can't decode it, but never upgrades
    // above it — and, crucially, a downgrade for one client does not lower it
    // for the next (which keying the ceiling on the live codec_ would).
    VideoCodec configured_codec_ = VideoCodec::HEVC;
    // Which codecs THIS host can actually encode (VideoCodecCaps).  Our
    // encoders (NVENC/AMF/QSV/VAAPI/VTB) all do H.264 + HEVC, so both by
    // default; the intersection with the client's decode caps drives selection.
    uint8_t host_encode_caps_ = CODEC_CAP_ALL_KNOWN;
    // VIV-112 negotiated-codec change requested by a handshake or a runtime
    // CodecRenegotiate.  host_loop consumes this and rebuilds its encoder for
    // the new codec (mirrors the monitor-select consume pattern).
    bool       codec_change_pending_ = false;
    VideoCodec negotiated_codec_     = VideoCodec::HEVC;

    // Pick the codec to encode for the currently-connected clients: the most
    // preferred codec (<= configured codec_) that BOTH the host can encode and
    // EVERY handshaked client can decode.  Called on each HELLO and on a
    // runtime CodecRenegotiate.  Sets codec_change_pending_ when the result
    // differs from negotiated_codec_.
    void recompute_negotiated_codec();

    uint32_t pending_screen_w_ = 0;
    uint32_t pending_screen_h_ = 0;
    int32_t  pending_origin_x_ = 0;   // captured display origin (VIV-50)
    int32_t  pending_origin_y_ = 0;

    // VIV-50 monitor selection request state (consumed by host_loop).
    bool     monitor_list_requested_ = false;
    bool     monitor_select_pending_ = false;
    uint32_t monitor_select_index_   = 0;

    // VIV-22 clipboard state.  Outbound: prepared plaintext wires kept for
    // one delayed re-broadcast (each send re-seals through the per-client
    // cipher, so storing plaintext is fine).  Inbound: latest reassembled
    // message from any granted viewer, consumed by host_loop.
    uint32_t  clip_tx_id_ = 0;
    std::vector<std::vector<uint8_t>> clip_tx_wires_;
    bool      clip_resend_pending_ = false;
    TimePoint clip_last_send_{};
    static constexpr int64_t CLIPBOARD_RESEND_MS = 150;
    void broadcast_clipboard_wires();

    protocol::ClipboardMessage pending_clipboard_{};
    bool                       pending_clipboard_valid_ = false;

    // VIV-153: chat from viewers, waiting for take_chat().
    std::vector<IncomingChat> chat_inbox_;
    void send_chat_payload(ClientInfo& client, const std::vector<uint8_t>& payload);
    // VIV-39 file transfer.
    std::string                file_receive_dir_;
    // Set once anyone chose the directory; then an empty one means "take no
    // files" rather than "the default Downloads" (VIV-195: the service as
    // SYSTEM must never fall back to the system profile's folder).
    bool                       file_receive_dir_set_ = false;
    std::vector<HostFileEvent> file_events_;
    void setup_files(ClientInfo& client, const net::SocketAddr& addr);
    void drain_files(ClientInfo& client, const char* end_reason);
    static std::string client_label(const ClientInfo& client);

    // STUN discovery: target server (zeroed = disabled) and the result
    // captured at start() for external signaling to pick up.
    net::SocketAddr stun_server_{};
    net::SocketAddr reflexive_addr_{};

    // Rendezvous: when set, register host pubkey at this server post-STUN
    // and refresh every RDV_KEEPALIVE_S.  last_rdv_send_ paces keepalive
    // ticks driven from poll() — no separate timer thread.
    net::SocketAddr rendezvous_addr_{};
    TimePoint       last_rdv_send_{};
    static constexpr int64_t RDV_KEEPALIVE_S = 30;

    // VIV-53 connection-approval gate (optional).  Set by GUI mode.
    std::shared_ptr<host::HostApprovalGate> approval_gate_;
    // Force-refresh flag wired to the GUI Refresh button.  Atomic
    // because the GUI thread writes and the worker thread reads.
    std::atomic<bool> rendezvous_refresh_pending_{false};

    // Relay (v1: single concurrent client, manual session_id from CLI).
    net::SocketAddr relay_addr_{};
    uint8_t         relay_session_id_[32] = {};
    bool            relay_session_set_    = false;
    uint8_t         relay_alloc_id_[8]    = {};
    bool            relay_active_         = false;
    TimePoint       last_relay_keepalive_{};
    uint8_t         relay_license_[95]    = {};
    bool            relay_license_set_    = false;
    static constexpr int64_t RELAY_KEEPALIVE_S = 20;
    bool relay_bind_blocking();
    void relay_send_keepalive();
    // Wrap in DBRL DATA when relay_active_, else direct UDP to `peer`.
    int  transport_send(const uint8_t* data, size_t len, const net::SocketAddr& peer);

    // Long-term host identity.  Loaded once from disk (or generated on
    // first run) in start().  Its public key is shared out-of-band with the
    // client so Noise_NK can authenticate us.
    crypto::KeyPair host_identity_{};
    std::string     host_identity_path_;

    // Unattended-access password key (VIV-151), see access_password.h.
    uint8_t           access_psk_[32] = {};
    bool              access_psk_set_ = false;
    std::atomic<bool> access_reload_pending_{false};
    crypto::AccessThrottle access_throttle_;
    void load_access_password();
    void send_access_reply(const net::SocketAddr& to, protocol::AccessReplyCode code,
                           int64_t retry_after_ms);

    // Bandwidth probe constants.
    // 500 x 1200 B = 600 KB at line rate.  The old 1000-packet train (1.2 MB)
    // overflowed consumer router queues, losing half of itself and the live
    // stream with it, then an IDR storm (VIV-106).  The receiver measures
    // first-to-last dispersion, so the count only sets the burst size.
    static constexpr uint16_t BW_PROBE_COUNT = 500;
    static constexpr uint16_t BW_PROBE_SIZE  = 1200;
    static constexpr int64_t  BW_PROBE_TIMEOUT_MS = 10000;

    static constexpr size_t RECV_BUF_SIZE = 2048;
};

} // namespace vivora::host
