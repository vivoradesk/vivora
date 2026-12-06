// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#pragma once
#ifdef VIVORA_LINUX

#include "app/host_platform.h"
#include "host/capture/pipewire_capture.h"
#include "host/capture/x11_cursor.h"
#include "host/encode/linux_encoder.h"
#include "host/encode/video_encoder.h"  // EncoderKind

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <queue>
#include <string>

class LinuxHostPlatform : public vivora::HostPlatform {
public:
    // `stream_fps` is the VIV-67 framerate cap — it becomes the encoder's
    // declared rate (NVENC intra-refresh period keys off it: one full
    // refresh per second).  Defaulted so the legacy CLI keeps compiling.
    bool init(uint32_t manual_bitrate_bps, vivora::VideoCodec codec,
              vivora::EncoderKind encoder_kind, uint16_t stream_fps = 60);

    uint32_t capture_width()  const override;
    uint32_t capture_height() const override;

    void set_bitrate(uint32_t bps) override;
    void request_idr() override;
    vivora::VideoCodec actual_codec() const override { return codec_; }

    // VIV-112: client-driven live codec switch.  Rebuilds the encoder session
    // for the new codec (NVENC-CUDA and VAAPI both do H.264 + HEVC), reusing
    // the same teardown/rebuild path as the lazy-encoder lifecycle; PipeWire
    // capture is untouched.  Returns true if the encoder now produces `codec`.
    bool set_codec(vivora::VideoCodec codec) override;

    // Phase B+ lazy encoder (VIV-12).  start_encoder() builds the VAAPI /
    // NVENC session from the cached capture geometry when the first viewer
    // attaches; stop_encoder() destroys it when the last viewer drops.
    // PipeWire capture keeps running across the gap — stopping it would
    // force a portal re-negotiation (user-facing picker dialog) on the
    // next connect.  The capture callback drops frames cheaply while the
    // encoder is down (single mutex-guarded null check per frame).
    bool start_encoder() override;
    void stop_encoder() override;

    // Framerate pacing (VIV-67).  PipeWire pushes frames at the compositor
    // rate, bypassing host_loop's pull-side capture gate — on_pw_frame
    // drops frames arriving sooner than this interval (with 1/8 tolerance
    // against vsync jitter).  host_loop re-arms it on adaptive changes.
    void set_min_frame_interval_us(int64_t us) override;

    // Monitor list (VIV-50).  xdg-desktop-portal does NOT expose the displays
    // programmatically, so the list comes from wl_output; the captured source
    // is whatever the portal picker chose, so `viewing` is best-effort (the
    // output whose logical size matches the capture).  select_monitor is
    // deliberately not overridden yet — a portal re-pick (system dialog) is
    // the only way to change the source and is tracked as a follow-up.
    std::vector<vivora::protocol::MonitorDesc> list_monitors() override;

    // VIV-147 display hot-plug.  There is no cheap notification here: the only
    // enumeration we have opens its own wl_display and round-trips it twice,
    // which is far too heavy for the capture loop at 1 Hz.  So this throttles
    // itself down to one enumeration every few seconds and compares the
    // result.  refresh_capture() is deliberately NOT overridden — the portal
    // owns the capture source, and PipeWire renegotiates the stream format on
    // its own when the picked output changes mode.
    bool poll_display_change() override;

    // VIV-192: the screencast stream stopped and is not coming back (seen
    // after suspend/resume).  The portal session has to be redone, which
    // only a fresh platform does, so host_loop exits and the GUI restarts.
    bool capture_lost() override { return cap_.stream_lost(); }

    // PipeWire is event-driven — capture happens on its own thread and
    // encoded packets land in queued_pkts_.  capture_and_encode() returns
    // true if any new packets accumulated since the last call (so the
    // host_loop knows to drain).  re_encode_last() re-encodes the most
    // recent capture buffer for static-screen heartbeat.
    bool capture_and_encode(uint64_t& pts_us, bool& content_changed, bool force) override;
    double last_encode_ms() const override { return last_encode_ms_; }
    bool re_encode_last(uint64_t pts_us) override;
    bool get_encoded_packet(EncodedPacketView& out) override;

    bool get_cursor_state(CursorState& out) override;
    bool take_cursor_shape(CursorShapeView& out) override;

    void shutdown() override;

private:
    void on_pw_frame(const vivora::host::PipeWireCapture::Frame& f);

    vivora::host::PipeWireCapture cap_;
    // X11 cursor source (VIV-66): when available, supplies the host cursor
    // position + shape directly, and we tell PipeWire to leave the cursor out
    // of the frame.  Falls back to the portal's embedded cursor if X is absent.
    vivora::host::X11Cursor x11cursor_;
    bool                    x11_cursor_active_ = false;
    vivora::host::X11Cursor::Shape pending_x11_shape_{};
    bool                    have_pending_x11_shape_ = false;
    uint32_t                x11_shape_id_ = 0;
    std::unique_ptr<vivora::host::ILinuxEncoder> enc_;
    vivora::VideoCodec  codec_        = vivora::VideoCodec::H264;
    vivora::EncoderKind encoder_kind_ = vivora::EncoderKind::Auto;
    uint16_t            stream_fps_   = 60;   // VIV-67 framerate cap
    // Set when first PipeWire frame arrives — init() blocks until then
    // so host_loop sees real capture dimensions for bitrate sizing.
    std::condition_variable first_frame_cv_;
    std::mutex first_frame_mu_;
    bool first_frame_seen_ = false;

    // Capture geometry — set on first frame after PipeWire negotiates.
    // geometry_seen_ is touched only on the PipeWire thread (one-shot
    // first-frame latch); cap_w_/cap_h_ publication to the host_loop
    // thread is ordered by the first_frame_mu_/cv handshake in init().
    uint32_t cap_w_ = 0, cap_h_ = 0;

    // VIV-147 hot-plug polling state.  `last_output_poll_` throttles the
    // wl_output round-trip; `last_outputs_` is the signature (count + each
    // output's position/size/name) we compare a fresh enumeration against.
    std::chrono::steady_clock::time_point last_output_poll_{};
    std::string last_outputs_;
    bool     geometry_seen_ = false;
    // Latest requested bitrate — cached even while the encoder is torn
    // down so a stop/start cycle resumes at the adaptive controller's
    // last rate instead of the boot default.
    uint32_t bitrate_bps_ = 0;

    // Framerate pacing state (VIV-67).  Interval is written by host_loop
    // (its thread) and read by the PipeWire callback — atomic, relaxed is
    // fine (a stale interval for one frame is harmless).  The last-accepted
    // pts is only ever touched under enc_mu_.
    std::atomic<int64_t> min_frame_interval_us_{1'000'000 / 60};
    int64_t last_accepted_pts_us_ = 0;
    // Set (under enc_mu_) once the encoder turned a DMA-BUF frame down and
    // capture was asked to switch to shared memory (VIV-197).  One-way for
    // this platform's lifetime, like the renegotiation itself.
    bool dmabuf_rejected_ = false;

    // Encoder + output queue: PipeWire thread (or heartbeat path) feeds
    // the encoder and pushes any drained packets into queued_pkts_; the
    // host_loop pops via get_encoded_packet().  The heartbeat tag rides
    // alongside the packet so the wire layer can switch off FEC for it.
    struct QueuedPacket {
        vivora::host::ILinuxEncoder::Packet pkt;
        bool heartbeat = false;
        double encode_ms = -1.0;   // time inside the encoder for this frame (VIV-136)
    };
    double last_encode_ms_ = -1.0;   // host_loop thread, under enc_mu_
    std::mutex enc_mu_;
    std::queue<QueuedPacket> queued_pkts_;

    // Set by shutdown() before tearing down the encoder.  PipeWire's
    // pw_thread_loop_stop() only signals the loop to exit but doesn't
    // synchronously join in-flight callbacks; an on_pw_frame already
    // dispatched can resume after cap_.stop() returned, race against
    // enc_.shutdown(), and segfault inside sws_scale on a freed
    // sw_frame_.  on_pw_frame checks this flag (under enc_mu_) and
    // bails before touching the encoder.
    std::atomic<bool> shutting_down_{false};

    // Outgoing packet view returned from get_encoded_packet — buffer
    // owned by us so the EncodedPacketView's data ptr stays valid until
    // the next call.
    QueuedPacket pkt_buf_;
};

#endif // VIVORA_LINUX
