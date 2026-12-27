// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#pragma once

#include "app/chat_bridge.h"
#include "app/clipboard_bridge.h"
#include "app/view_platform.h"
#include "app/video_pipeline.h"
#include "client/net/client_session.h"
#include "client/net/ltr_receiver.h"
#include "common/utils/spsc_ring.h"
#include "common/utils/types.h"
// The phone apps (VIV-37/38) build this loop without Qt; the chat and
// file-transfer windows are desktop-only there.
#if !defined(VIVORA_IOS) && !defined(VIVORA_ANDROID)
#define VIVORA_VIEW_QT_PANELS 1
#include <QPointer>
#endif
#include <atomic>
#include <mutex>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#if VIVORA_VIEW_QT_PANELS
class QFileDialog;
#endif

namespace vivora {

class ChatPanel;
class FileTransferPanel;

struct ViewLoopConfig {
    const char* host_ip = nullptr;
    uint16_t    port    = 9876;
    // STUN server "host:port" for reflexive-address discovery.  Empty string
    // disables STUN (LAN-only). Hostnames are resolved via getaddrinfo.
    const char* stun_server = nullptr;
    // Host's long-term Curve25519 public key, as 64 lowercase hex chars.
    // The host logs its own pubkey on startup — paste that here (or scan QR).
    // Required: Noise_NK refuses to start without this pin.
    const char* host_key_hex = nullptr;
    // Optional rendezvous server "host:port".  When set together with --peer,
    // the client looks up the host's reflexive endpoint at the rendezvous
    // and connects to whatever it returns; --view IP becomes a fallback.
    const char* rendezvous_server = nullptr;
    // Same hex format as --host-key; identifies which host to look up.
    const char* peer_pubkey_hex = nullptr;
    // Optional relay endpoint + agreed session id (64 hex chars).
    const char* relay_server  = nullptr;
    const char* relay_session_hex = nullptr;
    const char* license_file = nullptr;
    // GUI mode hook: when non-null, iter() exits the loop at the next
    // chance.  CLI ignores it (uses Ctrl+C / window-close instead).
    std::atomic<bool>* stop_flag = nullptr;
    // VIV-23 GUI mode hook: interactive TOFU.  When true, an unknown or
    // changed peer pin makes init() fail with a TrustPending (see
    // trust_pending() below) instead of auto-pinning / hard-refusing.
    // CLI leaves this false → legacy behaviour.
    bool interactive_trust = false;
    // VIV-22 clipboard sync (GUI mode only).  When set, each iter() drains
    // the bridge's outbound slot into session.send_clipboard() and pushes
    // any reassembled host clipboard into the inbound slot for the
    // GUI-thread ClipboardSync.  CLI leaves this null → feature off.
    std::shared_ptr<ClipboardBridge> clipboard;
    // Phone apps only (the desktop has its chat window): the host's chat
    // lines arrive as "inbound", what the phone typed leaves as "outbound".
    std::shared_ptr<ChatBridge> chat;
    // User-configured viewing caps (Settings → Viewing; 0 = none).
    // fps cap bounds the client's PerfReport ratchet; the bitrate cap is
    // forwarded to the host inside PerfReport as a hard controller clamp.
    uint16_t view_fps_cap  = 0;
    uint32_t view_max_kbps = 0;
    // VIV-178: name sent to the host in HELLO; null/empty = the OS hostname.
    const char* device_name = nullptr;
    // VIV-153: ask the host for a view-only session (no input, no clipboard).
    bool view_only = false;
    // VIV-39: files to send to the host once connected (CLI --send-file).
    std::vector<std::string> send_files;
    // VIV-54 auto-reconnect budget in milliseconds (client_reconnect_timeout).
    // 0 = disabled (Connected → Disconnected on host timeout, the legacy CLI
    // behaviour).  The GUI populates this from Settings (default 5 min).
    uint32_t reconnect_timeout_ms = 0;
    // Display label for the reconnect banner ("Reconnecting to <peer>…").
    // Empty falls back to a generic wording.
    const char* peer_label = nullptr;
    // Unattended-access password for this host (VIV-151).  Empty = ask the
    // host's user to approve, as before.
    std::string access_password;
};

// Iterable view-loop state machine.  Split out of the legacy
// while(true) so the GUI can drive one iteration per QTimer tick
// from the main thread (where StreamWindow lives), while the CLI
// keeps its own tight while-loop via run_view_loop() below.
//
// Lifecycle:
//   ViewLoopState s;
//   if (!s.init(platform, cfg)) ...   // returns false if setup fails
//   while (s.iter()) {}               // false = clean exit / disconnect
//   int rc = s.exit_code();
class ViewLoopState {
public:
    ViewLoopState();
    ~ViewLoopState();

    // Do one-time setup: parse keys, configure session, STUN, rendezvous,
    // relay, start the UDP socket, wire input callback.  Returns false on
    // any fatal misconfiguration; check exit_code() to map to a process
    // exit status.
    bool init(ViewPlatform& platform, const ViewLoopConfig& cfg);

    // Run one iteration of the view loop body.  Returns false when the
    // user closed the window, the session disconnected, or stop_flag
    // was set.  Cleanup (session.stop, platform.shutdown) is deferred
    // to the destructor so callers can re-query exit_code afterwards.
    bool iter();

    // A file transfer is running; the driver should call iter() more often.
    bool files_active() const { return session_.files_active(); }

    // VIV-196: waiting for the person at the host to accept, and the host
    // said its access password would do as well.  False once frames flow.
    bool password_offered() const {
        return frames_decoded_ == 0 && session_.password_offered();
    }

    int exit_code() const { return exit_code_; }

    // Why init() returned false, phrased for a user, or empty when it
    // succeeded or paused for a TOFU trust decision.  The GUI shows this
    // instead of a single "Could not connect" for every possible cause.
    const std::string& init_error() const { return init_error_; }

    // The same thing, classified, because some callers need to act on it
    // rather than display it.  The GUI only suggests the Pro relay for
    // HostUnreachable: that is the failure a relay actually fixes.  Offering
    // it for a mistyped peer code would be blaming a subscription for a typo.
    enum class ConnectFailure {
        None = 0,
        BadPeerFormat,          // not a peer code and not a 64-hex key
        RendezvousUnreachable,  // could not resolve or reach the rendezvous
        PeerNotFound,           // rendezvous answered, that peer is not there
        HostUnreachable,        // peer found, but the session never came up
        RelayRefused,           // the relay turned our license down (VIV-143)
        WrongPassword,          // the host refused our access password (VIV-151)
        PasswordLocked,         // ...and is refusing more attempts for now
        NoPassword,             // the host has no access password set
        PasswordRequired,       // nobody can accept there; its password would (VIV-196)
        PeerOffline,            // the code is known, but that host isn't online now (VIV-187)
    };
    ConnectFailure connect_failure() const { return connect_failure_; }

    // Live stats for the GUI; updated in iter().
    uint64_t frames_decoded() const { return frames_decoded_; }
    double   rtt_ms() const;
    client::SessionState state() const;

    // VIV-23: after init() returned false, true when the failure was a
    // TOFU trust question (first connect / key changed) rather than a real
    // error.  `out` receives the details for the GUI dialog.
    bool trust_pending(client::TrustPending& out) const {
        if (!session_.has_trust_pending()) return false;
        out = session_.trust_pending();
        return true;
    }

private:
    // Min interval between IDR requests.  Was a fixed 600ms — but under frequent
    // loss that throttle IS the freeze floor: a loss shortly after an IDR can't
    // re-request for 600ms.  Now env-tunable (VIVORA_IDR_INTERVAL_MS), default
    // 250ms, so recovery retries ~2.5x faster (VIV-82).  The recovery keyframe
    // is heavily FEC-boosted (kf_m up to 24) so it survives to make this pay off.
    static int min_idr_interval_ms();

    // Set once in init(); read on every iter().
    ViewPlatform*     platform_ = nullptr;
    const ViewLoopConfig* cfg_  = nullptr;

    // Session is constructed in init(); freed on destruction.
    client::ClientSession session_;

    // Loop-local state lifted from the original function locals.
    bool      got_keyframe_      = false;
    // VIV-119 long-term references the decoder holds (legacy path; the
    // threaded path keeps its own on the decode thread).
    client::LtrReceiver ltr_;
    uint64_t  ltr_recoveries_    = 0;   // recovery pictures accepted
    uint64_t  keyframes_resynced_ = 0;  // keyframes used to resync
    // Pictures fed since a recovery picture was accepted, while the decoder
    // has not yet shown one (-1 = not watching).  See RECOVERY_WATCH_FRAMES.
    int       recovery_watch_    = -1;
    uint32_t  last_fed_ts_       = 0;    // wire ts of the last picture decoded
public:
    // A decoder that takes a recovery picture without complaint may still
    // never output another frame (the MF HEVC decoder does, when a
    // reference it lacks is listed).  If this many pictures go in after a
    // recovery and nothing comes out, give up on long-term references and
    // resync with an IDR: a frozen picture is never acceptable.
    static constexpr int RECOVERY_WATCH_FRAMES = 6;
private:
    uint64_t  frames_decoded_    = 0;
    // True once platform.render() has reported a frame.  From then on only
    // rendered frames are counted: a frame fed this tick and shown the next
    // would otherwise count twice and the HUD would read ~50% high.
    bool      render_reports_    = false;
    uint64_t  last_drops_        = 0;
    TimePoint last_idr_request_{};
    TimePoint last_log_time_{};
    uint64_t  last_log_frames_   = 0;
    uint64_t  last_arrived_count_ = 0;
    float     last_arrived_fps_  = 0.0f;
    bool      decoder_ready_     = false;
    // The codec the live decoder was built for.  When the host announces a
    // different one mid-session (VIV-147), or a reconnect's HELLO_ACK carries
    // one, the loop tears the decoder down and lets the lazy init rebuild it.
    VideoCodec decoder_codec_    = VideoCodec::HEVC;
    // VIV-112 runtime fallback: set once we've asked the host to downgrade the
    // codec after a decoder-init failure, so we try the downgrade at most once
    // and don't loop if H.264 also fails to init.
    bool      codec_downgrade_tried_ = false;
    bool      audio_started_     = false;
    int       exit_code_         = 0;
    std::string init_error_;
    ConnectFailure connect_failure_ = ConnectFailure::None;
    bool      torn_down_         = false;

    // In-stream menu state (VIV-74).  view_only_ gates the input callback so
    // the user can watch without their mouse/keyboard reaching the host;
    // user_disconnect_ is set by the menu's Disconnect button and ends the
    // loop on the next iter().  Atomic: the input callback may fire from the
    // platform's event pump while the menu toggles from the UI thread.
    std::atomic<bool> view_only_{false};
    // What the menu shows for view-only (ViewOnlyState, VIV-153).
    uint8_t view_only_state(const client::ClientSession& session) const;

    // VIV-153 text chat.  The panel is created on first use, on this (the
    // Qt) thread; pump_chat() hands it what the host sent, once per iter.
#if VIVORA_VIEW_QT_PANELS
    std::unique_ptr<ChatPanel> chat_panel_;
#endif
    void open_chat(bool activate);
    void pump_chat(client::ClientSession& session);

    // VIV-39 file transfer.  The panel is created on first use, on this (the
    // Qt) thread; pump_files() feeds it the session's events once per iter.
    bool cli_files_sent_ = false;
#if VIVORA_VIEW_QT_PANELS
    std::unique_ptr<FileTransferPanel> file_panel_;
    // The "Send files" picker.  Non-modal: a modal one would run its own event
    // loop inside this loop's tick, and the stream would freeze (then time
    // out) for as long as it stays open.  Owned here, deleted in teardown().
    // QPointer: it is parented to the stream window and may die with it.
    QPointer<QFileDialog> file_dialog_;
#endif
    void open_file_panel(bool activate);
    void send_files(const std::vector<std::string>& paths);
    void pick_and_send_files();
    void pump_files(client::ClientSession& session);
    std::atomic<bool> user_disconnect_{false};

    // Session uptime for the menu header pill (VIV-74) — stamped once the
    // session first reaches Connected.
    TimePoint session_start_{};
    bool      session_started_ = false;
    // Test hook (VIV-147): VIVORA_SELECT_MONITOR=<index>[,<delay_ms>] fires one
    // SelectMonitor at the host after the stream has settled, so the monitor
    // switch can be driven from a headless viewer.  -1 = disabled.
    int       forced_monitor_      = -1;
    int       forced_monitor_ms_   = 5000;
    bool      forced_monitor_sent_ = false;
    // Send the forced switch once the delay has elapsed.  No-op when unset.
    // VIV-97: what the user holds down right now, reported to the host every
    // INPUT_STATE_MS while anything is held and INPUT_STATE_TAIL times after
    // everything is released, so a lost key-up cannot stick on the host.
    static constexpr int INPUT_STATE_MS = 250;
    static constexpr int INPUT_STATE_TAIL = 3;
    std::vector<uint16_t> held_keys_;
    uint8_t held_buttons_ = 0;
    int state_tail_ = 0;
    TimePoint last_state_sent_{};
    void track_input(const protocol::InputEvent& ev);
    void maybe_send_input_state();
    void maybe_test_lost_keyup();
    int test_keyup_stage_ = 0;
    TimePoint test_keyup_at_{};
    // Platform input -> session (VIV-161 turns Text into key presses for hosts
    // that cannot type characters).
    void send_user_input(const protocol::InputEvent& ev);
    void maybe_send_test_text();
    bool test_text_sent_ = false;
    void maybe_force_monitor(client::ClientSession& session);

    // Status-overlay driving (VIV-62): "Connecting…" / "Waiting for host to
    // accept…" before the first frame, and a brief close reason when a
    // session that never produced a frame disconnects.
    std::string status_shown_;               // last text pushed (content dedup)
    bool        disconnecting_  = false;
    TimePoint   disconnect_at_{};
    static constexpr int DISCONNECT_LINGER_MS = 1800;
    void update_status(const char* text);
    // The host ended the session on purpose (declined, kicked, wrong
    // password): show why and linger briefly.  Returns false once the loop
    // should exit.
    bool linger_host_disconnect(client::ClientSession& session);

    // VIV-54 auto-reconnect UI driving.  peer_label_ backs the banner text;
    // prev_state_ lets iter() spot the Reconnecting → Connected edge so it can
    // drop the stale reference chain and request an IDR to resume rendering.
    std::string          peer_label_;
    client::SessionState prev_state_ = client::SessionState::Disconnected;
    // Push the "Reconnecting to <peer> — attempt N (Ns)…" banner and, on the
    // resume edge, request the IDR.  Returns true while the loop should keep
    // the window open and skip normal frame processing (i.e. we're mid-
    // reconnect).  Shared by iter() and iter_threaded().
    bool handle_reconnect_ui();

    // ---- Threaded pipeline (VIV-81; VIVORA_PIPELINE=threaded) -------------
    // When on, a decode thread pulls compressed frames from q1_, runs them
    // through the platform's IVideoPipeline, and parks decoded handles in q2_.
    // The main loop (iter_threaded) hands compressed frames to q1_ and drains
    // q2_ with the render-penultimate policy to present.  Legacy iter() is
    // untouched.  pipeline_ is owned by the platform; null → fall back to
    // legacy even if the flag is set (e.g. platforms without an impl).
    struct CompressedFrame {
        std::vector<uint8_t> data;   // ring slot keeps capacity across pushes
        uint32_t timestamp = 0;
        uint16_t seq       = 0;
        bool     keyframe  = false;
        bool     heartbeat = false;
        bool     discontinuity = false;  // VIV-82: refs broken (frame dropped before)
        // VIV-119: what the host said about this picture (flags 0 = nothing).
        protocol::RefInfoMessage ref{};
    };
    bool                 threaded_ = false;
    IVideoPipeline*      pipeline_ = nullptr;
    std::unique_ptr<util::SpscRing<CompressedFrame, 8>> q1_;  // main → decode
    std::unique_ptr<util::SpscRing<FrameHandle, 4>>     q2_;  // decode → main
    std::thread          decode_thread_;
    std::atomic<bool>    decode_running_{false};
    // Per-stage timings, so the client can say what decode and render cost
    // rather than only what the round trip cost.  Written on the decode and
    // main threads, so they take a lock rather than being eight atomics.
    std::mutex stage_mu_;
    double     decode_sum_ms_ = 0.0, decode_max_ms_ = 0.0;
    double     render_sum_ms_ = 0.0, render_max_ms_ = 0.0;
    uint64_t   decode_count_ = 0, render_count_ = 0;

    std::atomic<bool>    decode_needs_idr_{false};  // decode → main: reject
    // VIV-119, decode → main: the decoder holds confirmed long-term
    // references (so a loss may ask for a recovery picture), and the
    // references to confirm to the host.
    std::atomic<bool>     ltr_can_recover_{false};
    std::atomic<bool>     ltr_reset_req_{false};   // main flushed the decoder
    std::atomic<uint32_t> ltr_last_fed_ts_{0};     // see last_fed_ts_
    std::mutex            ltr_ack_mu_;
    std::vector<uint32_t> ltr_acks_;
    bool                 iter_threaded();
    void                 decode_thread_proc();

    void teardown();
};

// CLI-side thin wrapper.  Blocks until ViewLoopState::iter() returns false.
int run_view_loop(ViewPlatform& platform, const ViewLoopConfig& cfg);

} // namespace vivora
