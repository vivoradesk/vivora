// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

// Touch viewer input (VIV-37/38): finger position -> host coordinates through
// the letterbox and the zoom, two-finger scroll -> wheel units, and typed
// text -> the key presses that type it.

#include "check.h"
#include "client/input/touch_input.h"

#include <cmath>

using namespace vivora;
using protocol::InputEventType;

namespace {

bool near(float a, double b) { return std::fabs(a - b) < 1e-4; }

void test_letterbox() {
    float x, y;
    // 16:9 host in a 4:3 view 800x600: picture 800x450, bars of 75 top/bottom.
    client::touch_to_normalized(400, 300, 800, 600, 1920, 1080, &x, &y);
    CHECK(near(x, 0.5) && near(y, 0.5));
    client::touch_to_normalized(0, 75, 800, 600, 1920, 1080, &x, &y);
    CHECK(near(x, 0.0) && near(y, 0.0));
    client::touch_to_normalized(800, 525, 800, 600, 1920, 1080, &x, &y);
    CHECK(near(x, 1.0) && near(y, 1.0));
    client::touch_to_normalized(400, 10, 800, 600, 1920, 1080, &x, &y);   // on the bar
    CHECK(near(y, 0.0));
    // Ultrawide host on a portrait phone: bars top and bottom.
    client::touch_to_normalized(195, 422, 390, 844, 3440, 1440, &x, &y);
    CHECK(near(x, 0.5) && near(y, 0.5));
    // Pillarbox: 4:3 host in a 16:9 view 1600x900 -> picture 1200x900.
    client::touch_to_normalized(200, 0, 1600, 900, 1024, 768, &x, &y);
    CHECK(near(x, 0.0) && near(y, 0.0));
    // Host size unknown: the whole view.
    client::touch_to_normalized(200, 150, 800, 600, 0, 0, &x, &y);
    CHECK(near(x, 0.25) && near(y, 0.25));
    // Degenerate view.
    client::touch_to_normalized(1, 1, 0, 0, 1920, 1080, &x, &y);
    CHECK(x == 0.0f && y == 0.0f);
}

void test_zoom() {
    float x, y;
    // 2x zoom, no pan: the view shows the top-left quarter.
    client::touch_to_normalized_zoomed(800, 450, 1600, 900, 1600, 900, 2.0, 0, 0, &x, &y);
    CHECK(near(x, 0.25) && near(y, 0.25));
    // Panned so the centre of the picture is in the middle of the view.
    client::touch_to_normalized_zoomed(800, 450, 1600, 900, 1600, 900, 2.0, -800, -450, &x, &y);
    CHECK(near(x, 0.5) && near(y, 0.5));
    // The picture rect is the inverse: its centre maps back to 0.5, 0.5.
    const auto r = client::picture_rect(800, 600, 1920, 1080, 2.0, -100, -50);
    CHECK(std::fabs(r.w - 1600) < 1e-6 && std::fabs(r.h - 900) < 1e-6);
    CHECK(std::fabs(r.x + 100) < 1e-6 && std::fabs(r.y - 100) < 1e-6);   // 75*2 - 50
    client::touch_to_normalized_zoomed(r.x + r.w / 2, r.y + r.h / 2, 800, 600, 1920, 1080,
                                       2.0, -100, -50, &x, &y);
    CHECK(near(x, 0.5) && near(y, 0.5));
    // Zoom below 1 is treated as 1.
    client::touch_to_normalized_zoomed(800, 450, 1600, 900, 1600, 900, 0.5, 0, 0, &x, &y);
    CHECK(near(x, 0.5) && near(y, 0.5));
}

void test_scroll() {
    client::ScrollAccumulator s;
    CHECK(s.add(30.0) == 120);                // one notch, up (natural)
    CHECK(s.add(-30.0) == -120);
    // Slow travel accumulates instead of being lost.
    int total = 0;
    for (int i = 0; i < 30; ++i) total += s.add(0.5);
    CHECK(total == 60);
    s.reset();
    CHECK(s.add(0.1) == 0);
    CHECK(s.add(1e9) == 32000);               // clamped
}

void test_text() {
    int skipped = -1;
    auto ev = client::text_to_key_events("aB", &skipped);
    CHECK(skipped == 0);
    CHECK(ev.size() == 6);                    // a down/up, shift down, b down/up, shift up
    CHECK(ev[0].type == InputEventType::KeyDown && ev[0].scan_code == 0x1E && ev[0].vk_code == 'A');
    CHECK(ev[1].type == InputEventType::KeyUp && ev[1].scan_code == 0x1E);
    CHECK(ev[2].type == InputEventType::KeyDown && ev[2].scan_code == 0x2A);
    CHECK(ev[3].scan_code == 0x30 && ev[3].vk_code == 'B');
    CHECK(ev[5].type == InputEventType::KeyUp && ev[5].scan_code == 0x2A);

    // Cyrillic and an emoji are skipped whole, the ASCII around them kept.
    ev = client::text_to_key_events("1\xD0\xBF\xF0\x9F\x98\x80!", &skipped);
    CHECK(skipped == 2);
    CHECK(ev.size() == 2 + 4);
    CHECK(ev[0].scan_code == 0x02);           // 1
    CHECK(ev[3].scan_code == 0x02);           // ! is Shift+1

    ev = client::text_to_key_events("\n");
    CHECK(ev.size() == 2 && ev[0].scan_code == 0x1C);

    auto tap = client::key_tap(0x0E);         // Backspace
    CHECK(tap.size() == 2 && tap[0].type == InputEventType::KeyDown
          && tap[1].type == InputEventType::KeyUp && tap[1].scan_code == 0x0E);
}

} // namespace

int main() {
    test_letterbox();
    test_zoom();
    test_scroll();
    test_text();
    return check_report("touch_input_test");
}
