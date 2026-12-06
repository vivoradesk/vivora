// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#pragma once

#include "common/codec/video_codec.h"
#include "common/protocol/monitor_info.h"
#include <cstdint>
#include <cstddef>
#include <vector>

namespace vivora {

// Platform-specific host operations: capture, encode, shutdown.
// One implementation per platform (Windows/DXGI+AMF, macOS/SCK+VTB, Linux/PW+VAAPI).
// The common host loop (run_host_loop) drives the session/bitrate/telemetry logic
// and calls into this interface for platform-specific work.
struct HostPlatform {
    virtual ~HostPlatform() = default;

    // Resolution of the captured display (pixels fed to encoder).
    virtual uint32_t capture_width()  const = 0;
    virtual uint32_t capture_height() const = 0;

    // Resolution in the input coordinate space (may differ from capture,
    // e.g. macOS Retina points vs backing pixels).  Default = capture res.
    virtual uint32_t input_width()  const { return capture_width(); }
    virtual uint32_t input_height() const { return capture_height(); }
    // Virtual-desktop origin of the captured display (VIV-50).  Non-zero on
    // multi-monitor hosts streaming a non-primary display; input injection
    // adds it so absolute mouse coords land on the display being watched.
    virtual int32_t  input_origin_x() const { return 0; }
    virtual int32_t  input_origin_y() const { return 0; }

    // Encoder control.
    virtual void set_bitrate(uint32_t bps) = 0;
    virtual void request_idr() = 0;

    // Long-term-reference loss recovery (VIV-119); see IVideoEncoder.
    // 0 slots = not supported here, every recovery is an IDR.
    virtual int  ltr_slots() const { return 0; }
    virtual void mark_ltr(int /*slot*/) {}
    virtual void recover_from_ltr(int /*slot*/) {}

    // Monitor selection (VIV-50).  list_monitors() enumerates the displays
    // this host can capture (with the currently-streamed one flagged
    // `viewing`); select_monitor() retargets capture to the given index,
    // rebuilding the encoder for the new resolution.  Defaults model a
    // single-display host that can't switch — platforms wire these as the
    // capability lands (Windows/DXGI first).
    virtual std::vector<protocol::MonitorDesc> list_monitors() { return {}; }
    // seed_cursor: move the host pointer onto the new display so it stays
    // visible in the stream.  Pass false for loopback-only sessions — there
    // the pointer IS the user's physical mouse (VIV-50).
    virtual bool select_monitor(uint32_t /*index*/, bool /*seed_cursor*/ = true) { return false; }

    // Whether select_monitor() is implemented at all on this platform.  A host
    // that enumerates displays but cannot retarget capture (Linux today) must
    // say so: host_loop clears the `switchable` bit on every advertised
    // display, and the viewer's panel then shows the list without offering a
    // control that silently does nothing.
    virtual bool supports_monitor_switch() const { return false; }

    // Display hot-plug / mode change (VIV-147).  host_loop polls this about
    // once a second; returning true means the host's display configuration
    // moved under us (a monitor attached, detached, rearranged, or changed
    // mode) and the client's monitor list is now stale.  Implementations must
    // be cheap — this runs on the capture loop.
    virtual bool poll_display_change() { return false; }

    // Called after poll_display_change() reports a change, to rebuild capture
    // and the encoder for the captured display's (possibly new) geometry.
    // Returns true if the capture geometry actually changed, i.e. the caller
    // must refresh capture_width()/capture_height(), re-arm input mapping and
    // push a fresh StreamInfo + keyframe.
    virtual bool refresh_capture() { return false; }

    // True when screen capture has died for good and only a fresh start can
    // bring it back (VIV-192: the Linux screencast stream after a suspend).
    // host_loop polls it about once a second, also with no viewer attached,
    // and exits with kHostLoopCaptureLost so the GUI can restart sharing.
    virtual bool capture_lost() { return false; }

    // The codec the encoder actually produces.  May differ from what the
    // caller requested if the backend had to fall back (e.g. NVENC refusing
    // H.264 and using HEVC instead).  Defaults to HEVC.
    virtual VideoCodec actual_codec() const { return VideoCodec::HEVC; }

    // VIV-112: switch the encoder to `codec` live (client-driven negotiation /
    // runtime fallback).  Rebuilds the encoder session, analogous to
    // select_monitor() rebuilding it for a new resolution.  Returns true if the
    // encoder now produces `codec` (or already did).  Default returns false =
    // "this platform can't switch codec live" — host_loop then keeps streaming
    // its configured codec and the client's runtime fallback handles the gap.
    // Platforms wire this as the capability lands (Windows/DXGI first).
    virtual bool set_codec(VideoCodec /*codec*/) { return false; }

    // Capture + encode one frame.  Returns true if a frame was captured
    // (even if encoding produced no output yet).  pts_us receives the
    // presentation timestamp in microseconds.
    //
    // content_changed is set to false when the screen image didn't change
    // (e.g. cursor-only DXGI update).  The caller may skip encoding when
    // !content_changed && !force, but the platform decides the semantics.
    // Wall time the last capture_and_encode() spent inside capture alone, in
    // milliseconds; whatever else that call took was encoding.  The two are
    // one call because the frame never leaves the GPU between them, but they
    // are separate stages of the pipeline and the budget is argued about
    // separately, so they are measured separately.  0 if unmeasured.
    virtual double last_capture_ms() const { return 0.0; }

    // Encode time of the frame the last capture_and_encode() returned, in
    // milliseconds, for platforms where that call does not do the encode
    // itself and its wall time would mean something else (VIV-136: on Linux
    // it only waits on the PipeWire thread's mutex).  Negative = not
    // measured here; host_loop then uses the call's wall time as before.
    virtual double last_encode_ms() const { return -1.0; }

    virtual bool capture_and_encode(uint64_t& pts_us,
                                    bool& content_changed,
                                    bool force) = 0;

    // Re-encode the last captured frame to keep wire/FEC alive on idle.
    // Called when one frame interval has passed without a fresh capture
    // (DXGI returns nothing on a truly static screen). The encoder gets
    // the same texture again — should emit a SKIP-type frame (~200 B) so
    // the wire stays warm without burdening FEC with kilobyte intra-refresh
    // payloads on every heartbeat tick.
    // Default no-op for platforms that haven't wired this up yet.
    virtual bool re_encode_last(uint64_t /*pts_us*/) { return false; }

    // Pull the next encoded packet.  Returns false when no more packets
    // are available this iteration.
    struct EncodedPacketView {
        const uint8_t* data = nullptr;
        size_t         len  = 0;
        uint64_t       pts  = 0;
        bool           keyframe = false;
        bool           heartbeat = false;  // skip-frame from re_encode_last
        int8_t         ltr_marked = -1;    // VIV-119, see EncodedPacket
        uint32_t       ltr_refs   = 0;
    };
    virtual bool get_encoded_packet(EncodedPacketView& pkt) = 0;

    // Called when no frame was captured (platform may sleep / yield).
    virtual void on_idle() {}

    // Cleanup.
    virtual void shutdown() {}

    // Encoder lifecycle for the lazy-encoder path (Phase B+).
    //   start_encoder() is called when the first viewer attaches.
    //   stop_encoder()  is called when the last viewer drops.
    // Between these calls the platform should release the encoder
    // session (NVENC slot / AMF context / VAAPI surfaces — the
    // expensive GPU state), so a host that's been "Listening" all
    // day uses near-zero GPU until somebody connects.  Capture
    // handles stay open across the gap so reconnect is fast.
    //
    // Default implementations are no-ops, preserving the always-on
    // behaviour for platforms that haven't been wired up yet.
    // start_encoder() returns false on a fatal init failure (e.g. no
    // GPU encoder slot available); host_loop should disconnect the
    // pending client when that happens.
    virtual bool start_encoder() { return true; }
    virtual void stop_encoder() {}

    // Current framerate pacing interval (VIV-67 cap after adaptive
    // clamping).  host_loop re-arms this whenever the applied target
    // changes.  Pull-model platforms (Windows DXGI, macOS latest-frame
    // slot) can ignore it — host_loop's own capture gate already paces
    // them.  Push-model platforms (Linux PipeWire) MUST honour it by
    // dropping frames that arrive early: their capture callback runs at
    // the compositor rate and never passes through host_loop's gate.
    virtual void set_min_frame_interval_us(int64_t) {}

    // Cursor sync (Windows DXGI for now; default no-op elsewhere).
    struct CursorState {
        float    x_norm   = 0.0f;   // 0..1 relative to host screen
        float    y_norm   = 0.0f;
        bool     visible  = false;
        uint32_t shape_id = 0;      // which shape the client should render
    };
    struct CursorShapeView {
        uint32_t id = 0;
        uint16_t width = 0;
        uint16_t height = 0;
        uint16_t hotspot_x = 0;
        uint16_t hotspot_y = 0;
        std::vector<uint8_t> bgra;  // width*height*4 bytes
    };

    // Poll the current cursor position (cheap, once per frame).
    // Returns false if the platform doesn't expose a cursor.
    virtual bool get_cursor_state(CursorState& /*out*/) { return false; }

    // Take the latest cursor shape if it changed since the last call.
    // Returns true when the platform has a new shape to transmit.
    virtual bool take_cursor_shape(CursorShapeView& /*out*/) { return false; }
};

} // namespace vivora
