// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#pragma once

#include "common/codec/video_codec.h"
#include "common/protocol/cursor_message.h"
#include "common/protocol/input_event.h"
#include "common/protocol/monitor_info.h"
#include "common/protocol/stream_info.h"
#include <cstdint>
#include <cstddef>
#include <functional>
#include <vector>

class QWidget;

namespace vivora {

class IVideoPipeline;  // app/video_pipeline.h (threaded pipeline, VIV-81)

// Platform-specific view (client) operations: windowing, decode, render.
// One implementation per platform.
// The common view loop (run_view_loop) drives session/IDR-recovery/keyframe
// gating and calls into this interface for platform work.
// Live diagnostics surfaced to the user through an optional HUD overlay.
// Populated by the view loop once per second from session + decoder stats
// and pushed to the platform via `update_stats`.  Toggled with F9; default
// hidden so the typical user never sees it.
struct StatsView {
    float    fps        = 0.0f;   // decoded frames per second
    float    arrived_fps= 0.0f;   // network-assembled frames per second
    float    rtt_ms     = 0.0f;   // round-trip time to host
    uint32_t bitrate_kbps = 0;    // inbound (actual wire) bitrate from main socket
    uint32_t encoding_kbps = 0;   // host's encoder target bitrate (HostStats)
    float    reject_pct = 0.0f;   // decoder reject rate over last 1s
    float    drop_pct   = 0.0f;   // network frame drop rate over last 1s
    uint16_t target_fps = 60;     // current adaptive framerate target
    uint32_t plc_pct    = 0;      // audio PLC rate over last 1s (×100)
    uint32_t audio_pps  = 0;      // audio packets per second
    uint64_t total_rejected = 0;  // cumulative decoder rejections
    uint64_t total_dropped  = 0;  // cumulative network drops
    uint64_t fec_recovered  = 0;  // cumulative FEC-recovered packets
    uint64_t fec_groups_failed = 0;  // FEC groups that exceeded M parity
    uint32_t width      = 0;      // decoded frame width
    uint32_t height     = 0;      // decoded frame height
    bool     hdr        = false;  // BT.2020 + PQ if true
    char     decoder[16] = {0};   // backend name: "SW HEVC", "VAAPI HEVC", etc.
    // Extra fields for the in-stream menu header (VIV-74).
    char     codec[8]    = {0};   // negotiated codec: "HEVC", "H.264"
    char     transport[8]= {0};   // "P2P" or "Relay"
    uint32_t session_seconds = 0; // elapsed since the session connected
    // View-only state for the in-stream menu (VIV-153): see ViewOnlyState.
    uint8_t  view_only = 0;
};

// Why input is not being sent, as the in-stream menu shows it (VIV-153).
// Only Off and Local can be toggled from the menu; the other two are fixed
// for the session.
enum ViewOnlyState : uint8_t {
    VIEW_ONLY_OFF       = 0,  // input flows
    VIEW_ONLY_LOCAL     = 1,  // the viewer ticked "View only" in the menu
    VIEW_ONLY_REQUESTED = 2,  // the viewer connected view-only
    VIEW_ONLY_BY_HOST   = 3,  // the host did not grant control
};

// Callbacks the in-stream overlay menu (VIV-74) invokes when the user
// changes a setting.  Wired by the view loop (which owns the session) and
// handed to the platform, which passes them to its menu widget.  Any field
// may be empty; the menu guards before calling.
struct MenuActions {
    std::function<void(float)> set_volume;     // linear gain 0..1
    std::function<void(bool)>  set_muted;
    std::function<void(bool)>  set_view_only;  // true = stop forwarding input
    std::function<void()>      disconnect;     // end the session
    // VIV-50 monitor selection.  request_monitors asks the host for its
    // display list (delivered back asynchronously via
    // ViewPlatform::set_monitor_list); select_monitor switches the host's
    // captured display by index.
    std::function<void()>          request_monitors;
    std::function<void(uint32_t)>  select_monitor;
    // Live viewing caps (VIV-67): 0 = auto.  Applied to the running
    // session immediately (the host picks the change up with the next
    // PerfReport, ~1s) — no stream restart needed.
    std::function<void(uint16_t)>  set_fps_cap;
    std::function<void(uint32_t)>  set_bitrate_cap_kbps;
    // VIV-153: "Chat with host…" — the view loop opens its chat panel.
    std::function<void()>          open_chat;
    // VIV-39: "Send files…" — the view loop opens a file picker.
    std::function<void()>          send_files;
    // VIV-171: the phone's network changed; reconnect without waiting for
    // the host to go silent.
    std::function<void()>          network_changed;
    // Initial control state for the menu combos: the persisted Settings
    // values the session was started with.
    uint16_t initial_fps_cap          = 0;
    uint32_t initial_bitrate_cap_kbps = 0;
};

struct ViewPlatform {
    virtual ~ViewPlatform() = default;

    using InputCallback = std::function<void(const protocol::InputEvent&)>;

    // Wire input callback (window events → session → host).
    virtual void set_input_callback(InputCallback cb) = 0;

    // Process windowing events.  Returns false if the window was closed.
    virtual bool pump_events() = 0;

    // Lazily initialize the decoder for the negotiated codec (known only
    // after the handshake). Idempotent — subsequent calls with the same
    // codec are no-ops; a different codec rebuilds the decoder (host switched
    // codec mid-session, VIV-147).  Returns true if decoder is ready.
    virtual bool init_decoder(VideoCodec codec) = 0;

    // Decode an assembled frame.  Called only after keyframe gating passes.
    virtual bool decode(const uint8_t* data, size_t len,
                        uint32_t timestamp, bool keyframe,
                        uint16_t seq_no) = 0;

    // Render any decoded output.  Returns number of frames rendered.
    virtual int render() = 0;

    // Called when decoder should discard stale reference frames (after drop).
    virtual void flush_decoder() {}

    // Upload a new cursor shape. Called once per shape_id; the platform caches
    // it keyed by shape_id so subsequent position updates can reference it.
    virtual void upload_cursor_shape(const protocol::CursorShapeMessage& /*shape*/) {}
    // Update the current cursor position / visibility. Called every frame.
    virtual void update_cursor_position(const protocol::CursorPositionMessage& /*pos*/) {}

    // Notify the platform of the real (pre-encoder-padding) stream size.
    // The decoded texture may be larger due to codec alignment (QSV rounds
    // to 16 pixels); these are the authoritative content dims.
    virtual void set_stream_size(uint32_t /*width*/, uint32_t /*height*/) {}

    // Push a diagnostics snapshot to the HUD overlay (no-op if HUD off).
    // Called by the view loop ~once per second.
    virtual void update_stats(const StatsView& /*stats*/) {}

    // Centred status overlay shown before the first frame arrives — e.g.
    // "Connecting…", "Waiting for host to accept…", or a close reason.
    // Empty string hides it.  No-op on platforms without an overlay yet.
    virtual void set_status(const char* /*text*/) {}

    // Provide the callbacks the in-stream menu (VIV-74) invokes.  No-op on
    // platforms that don't implement the overlay menu yet (Linux/macOS).
    virtual void set_menu_actions(const MenuActions& /*actions*/) {}

    // Threaded pipeline (VIV-81): the platform's decode→present split, used
    // only when VIVORA_PIPELINE=threaded.  Returns null on the legacy path
    // and on platforms that don't implement it yet.
    virtual IVideoPipeline* video_pipeline() { return nullptr; }

    // Deliver the host's display list to the in-stream monitor panel (VIV-50).
    // No-op on platforms without the overlay menu.
    virtual void set_monitor_list(const std::vector<protocol::MonitorDesc>& /*monitors*/) {}

    // Cleanup.
    virtual void shutdown() {}

    // The stream's Qt widget, for placing overlay windows such as the chat
    // panel (VIV-153).  nullptr when the stream is not a QWidget (macOS
    // Cocoa view); overlays then centre on the primary screen.
    virtual QWidget* overlay_anchor() { return nullptr; }

    // VIV-39: files dropped on the stream window (UTF-8 paths).  Platforms
    // without drop support ignore it; "Send files…" in the menu still works.
    using FileDropCallback = std::function<void(const std::vector<std::string>&)>;
    virtual void set_file_drop_callback(FileDropCallback /*cb*/) {}
};

} // namespace vivora
