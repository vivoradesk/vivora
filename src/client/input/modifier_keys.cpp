// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#include "client/input/modifier_keys.h"

#include "client/input/touch_input.h"

namespace vivora::client {

using protocol::InputEvent;

uint16_t ModifierKeys::scancode(Mod m) {
    switch (m) {
        case Ctrl:  return 0x1D;
        case Alt:   return 0x38;
        case Shift: return 0x2A;
        case Win:   return 0xE05B;
        default:    return 0;
    }
}

std::vector<InputEvent> ModifierKeys::tap(Mod m) {
    std::vector<InputEvent> out;
    if (m >= Count) return out;
    switch (state_[m]) {
        case State::Off:
            out.push_back(key_event(scancode(m), true));
            state_[m] = State::Once;
            break;
        case State::Once:
            state_[m] = State::Locked;   // already down on the host
            break;
        case State::Locked:
            out.push_back(key_event(scancode(m), false));
            state_[m] = State::Off;
            break;
    }
    return out;
}

bool ModifierKeys::any() const {
    for (State s : state_)
        if (s != State::Off) return true;
    return false;
}

void ModifierKeys::release_once(std::vector<InputEvent>& out) {
    // Reverse order, as a hand lets go.
    for (int i = Count - 1; i >= 0; --i) {
        if (state_[i] != State::Once) continue;
        out.push_back(key_event(scancode(static_cast<Mod>(i)), false));
        state_[i] = State::Off;
    }
}

std::vector<InputEvent> ModifierKeys::key(uint16_t set1) {
    std::vector<InputEvent> out = key_tap(set1);
    release_once(out);
    return out;
}

std::vector<InputEvent> ModifierKeys::text(const std::string& utf8) {
    if (!any()) return {};
    std::vector<InputEvent> out = text_to_key_events(utf8);
    release_once(out);
    return out;
}

std::vector<InputEvent> ModifierKeys::release_all() {
    std::vector<InputEvent> out;
    for (int i = Count - 1; i >= 0; --i) {
        if (state_[i] == State::Off) continue;
        out.push_back(key_event(scancode(static_cast<Mod>(i)), false));
        state_[i] = State::Off;
    }
    return out;
}

std::vector<InputEvent> key_combo(std::initializer_list<uint16_t> set1) {
    std::vector<InputEvent> out;
    for (uint16_t k : set1) out.push_back(key_event(k, true));
    for (auto it = set1.end(); it != set1.begin();) out.push_back(key_event(*--it, false));
    return out;
}

} // namespace vivora::client
