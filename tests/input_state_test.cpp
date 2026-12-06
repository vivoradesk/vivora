// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

// Input State report (VIV-97): wire format, key ids and button bits.

#include "check.h"
#include "common/protocol/input_event.h"

using namespace vivora::protocol;

int main() {
    InputEvent s;
    s.type = InputEventType::State;
    s.buttons_held = mouse_button_bit(MouseButton::Left) | mouse_button_bit(MouseButton::Middle);
    s.keys_held = {0x1D, 0xE05B, 0x8000 | 0x41};
    const auto wire = s.serialize();
    CHECK(wire.size() == 3 + 2 * 3);
    InputEvent r;
    CHECK(InputEvent::deserialize(wire.data(), wire.size(), r));
    CHECK(r.type == InputEventType::State && r.buttons_held == 0x05);
    CHECK(r.keys_held == s.keys_held);
    CHECK(!InputEvent::deserialize(wire.data(), wire.size() - 1, r));   // truncated
    const uint8_t empty[] = {0x08, 0x00, 0x00};                         // all released
    CHECK(InputEvent::deserialize(empty, sizeof(empty), r) && r.keys_held.empty() && r.buttons_held == 0);
    const uint8_t too_many[] = {0x08, 0x00, 0xFF};
    CHECK(!InputEvent::deserialize(too_many, sizeof(too_many), r));

    // Capped at MAX_HELD_KEYS on the way out.
    s.keys_held.assign(100, 0x1E);
    CHECK(s.serialize().size() == 3 + 2 * InputEvent::MAX_HELD_KEYS);

    // Key ids: scancode when present, else the vk with the top bit set.
    InputEvent k;
    k.scan_code = 0x2A;
    k.vk_code = 0xA0;
    CHECK(input_key_id(k) == 0x2A);
    k.scan_code = 0;
    CHECK(input_key_id(k) == (0x8000 | 0xA0));
    CHECK(mouse_button_bit(MouseButton::Left) == 0x01);
    CHECK(mouse_button_bit(MouseButton::X2) == 0x10);
    return check_report("input_state_test");
}
