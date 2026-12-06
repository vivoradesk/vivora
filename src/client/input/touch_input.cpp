// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#include "client/input/touch_input.h"

#include "common/protocol/scancode.h"

#include <algorithm>
#include <cmath>

namespace vivora::client {

using protocol::InputEvent;
using protocol::InputEventType;

namespace {

float clamp01(double v) { return static_cast<float>(std::min(1.0, std::max(0.0, v))); }

// Windows virtual-key for the keys whose VK is their ASCII code; 0 elsewhere.
// The host prefers the scancode; the VK is only a fallback for old hosts.
uint16_t ascii_vk(char c) {
    if (c >= 'a' && c <= 'z') return static_cast<uint16_t>(c - 'a' + 'A');
    if ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) return static_cast<uint16_t>(c);
    if (c == ' ') return 0x20;
    return 0;
}

} // namespace

void touch_to_normalized(double px, double py, double vw, double vh,
                         uint32_t host_w, uint32_t host_h,
                         float* out_x, float* out_y) {
    touch_to_normalized_zoomed(px, py, vw, vh, host_w, host_h, 1.0, 0.0, 0.0, out_x, out_y);
}

void touch_to_normalized_zoomed(double px, double py, double vw, double vh,
                                uint32_t host_w, uint32_t host_h,
                                double zoom, double pan_x, double pan_y,
                                float* out_x, float* out_y) {
    if (vw <= 0 || vh <= 0) {
        *out_x = *out_y = 0.0f;
        return;
    }
    const PictureRect r = picture_rect(vw, vh, host_w, host_h, zoom, pan_x, pan_y);
    *out_x = clamp01((px - r.x) / r.w);
    *out_y = clamp01((py - r.y) / r.h);
}

PictureRect picture_rect(double vw, double vh, uint32_t host_w, uint32_t host_h,
                         double zoom, double pan_x, double pan_y) {
    PictureRect r;
    if (vw <= 0 || vh <= 0) return r;
    if (zoom < 1.0) zoom = 1.0;
    // Aspect-fit in the unzoomed view...
    r.w = vw;
    r.h = vh;
    if (host_w > 0 && host_h > 0) {
        const double host_aspect = static_cast<double>(host_w) / host_h;
        if (vw / vh > host_aspect) {          // bars left and right
            r.w = vh * host_aspect;
            r.x = (vw - r.w) * 0.5;
        } else {                              // bars top and bottom
            r.h = vw / host_aspect;
            r.y = (vh - r.h) * 0.5;
        }
    }
    // ...then scaled about the view's top-left and shifted by the pan.
    r.x = r.x * zoom + pan_x;
    r.y = r.y * zoom + pan_y;
    r.w *= zoom;
    r.h *= zoom;
    return r;
}

int16_t ScrollAccumulator::add(double finger_dy_points) {
    carry_ += finger_dy_points * (120.0 / POINTS_PER_NOTCH);
    const double whole = std::trunc(carry_);
    if (whole == 0.0) return 0;
    carry_ -= whole;
    return static_cast<int16_t>(std::max(-32000.0, std::min(32000.0, whole)));
}

InputEvent key_event(uint16_t set1, bool down) {
    InputEvent ev;
    ev.type = down ? InputEventType::KeyDown : InputEventType::KeyUp;
    ev.scan_code = set1;
    return ev;
}

std::vector<InputEvent> key_tap(uint16_t set1) {
    return {key_event(set1, true), key_event(set1, false)};
}

std::vector<InputEvent> text_to_key_events(const std::string& utf8, int* skipped) {
    std::vector<InputEvent> out;
    int skip = 0;
    constexpr uint16_t LSHIFT = 0x2A;
    for (size_t i = 0; i < utf8.size(); ++i) {
        const auto byte = static_cast<unsigned char>(utf8[i]);
        if (byte >= 0x80) {
            // A multi-byte character: no US key types it.  Skip the whole
            // sequence (continuation bytes are 10xxxxxx).
            ++skip;
            while (i + 1 < utf8.size() && (static_cast<unsigned char>(utf8[i + 1]) & 0xC0) == 0x80)
                ++i;
            continue;
        }
        const char c = static_cast<char>(byte);
        bool shift = false;
        const uint16_t usage = protocol::ascii_to_hid(c, &shift);
        const uint16_t set1 = usage ? protocol::hid_to_set1(usage) : 0;
        if (!set1) {
            ++skip;
            continue;
        }
        if (shift) out.push_back(key_event(LSHIFT, true));
        InputEvent down = key_event(set1, true);
        InputEvent up   = key_event(set1, false);
        down.vk_code = up.vk_code = ascii_vk(c);
        out.push_back(down);
        out.push_back(up);
        if (shift) out.push_back(key_event(LSHIFT, false));
    }
    if (skipped) *skipped = skip;
    return out;
}

} // namespace vivora::client
