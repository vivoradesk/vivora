// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#pragma once

#include "common/protocol/input_event.h"

#include <cstdint>
#include <string>
#include <vector>

namespace vivora::client {

// Platform-neutral pieces of the touch viewers (VIV-37 iOS, VIV-38 Android):
// the arithmetic that turns finger positions and typed text into the same
// InputEvents a desktop viewer sends.  The gesture recognisers themselves are
// per platform; everything here is plain C++ so it is tested on the desktop.

// Where a point on the view lands on the host screen, 0..1 on each axis,
// for a picture shown aspect-fit (letterboxed) in a view of vw x vh.
// Points over the bars clamp to the nearest edge.  With the host size not
// known yet, the whole view is the picture.
void touch_to_normalized(double px, double py, double vw, double vh,
                         uint32_t host_w, uint32_t host_h,
                         float* out_x, float* out_y);

// The same mapping when the picture is zoomed: `zoom` >= 1 scales the
// aspect-fit picture about the view's top-left, then (`pan_x`, `pan_y`) in
// view points shifts it.  zoom 1, pan 0 is touch_to_normalized().
void touch_to_normalized_zoomed(double px, double py, double vw, double vh,
                                uint32_t host_w, uint32_t host_h,
                                double zoom, double pan_x, double pan_y,
                                float* out_x, float* out_y);

// Where the picture sits in the view, in view points, for the same zoom and
// pan: the rect the video layer draws into and the host cursor is placed in.
struct PictureRect {
    double x = 0, y = 0, w = 0, h = 0;
};
PictureRect picture_rect(double vw, double vh, uint32_t host_w, uint32_t host_h,
                         double zoom = 1.0, double pan_x = 0.0, double pan_y = 0.0);

// Two-finger scrolling: finger travel in points in, wheel units out.
// Windows counts 120 per notch; one notch per ~`POINTS_PER_NOTCH` of travel
// feels like a trackpad.  Fractions carry over between calls, so slow
// scrolling still moves.  Natural direction: fingers moving down scroll up.
class ScrollAccumulator {
public:
    static constexpr double POINTS_PER_NOTCH = 30.0;

    // Returns the wheel delta to send now (0 = nothing yet).
    int16_t add(double finger_dy_points);
    void reset() { carry_ = 0.0; }

private:
    double carry_ = 0.0;
};

// Text from an on-screen keyboard as key presses (scancode set 1), Shift
// wrapped around the characters that need it.  The host's own layout decides
// what each key produces, so this types exactly only into a US-English
// layout; characters with no US key are skipped and counted in `skipped`.
std::vector<protocol::InputEvent> text_to_key_events(const std::string& utf8,
                                                     int* skipped = nullptr);

// One key press and release, for the keyboard's Backspace and the toolbar's
// special keys.  `set1` is a scancode-set-1 code (0xE0nn for extended keys).
std::vector<protocol::InputEvent> key_tap(uint16_t set1);

// A single key going down or up (hardware keyboards report both edges).
protocol::InputEvent key_event(uint16_t set1, bool down);

} // namespace vivora::client
