// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#pragma once

#include "common/protocol/input_event.h"

#include <cstdint>
#include <initializer_list>
#include <string>
#include <vector>

namespace vivora::client {

// The phone viewers' special-keys bar (VIV-168).  A phone keyboard has no
// Ctrl, Alt, Shift or Win, so the bar has them as sticky toggles: one tap
// holds the key down on the host for the next key only, a second tap locks
// it until a third releases it.  Locking Alt and tapping Tab is how a phone
// walks the Alt+Tab switcher.
//
// Everything here only builds InputEvents (scancode set 1); the platform
// sends them and draws the buttons from state().
class ModifierKeys {
public:
    enum Mod : uint8_t { Ctrl, Alt, Shift, Win, Count };
    enum class State : uint8_t { Off, Once, Locked };

    // Left-hand keys: what a desktop keyboard's plain Ctrl, Alt, Shift and
    // Win send.
    static uint16_t scancode(Mod m);

    // A tap on a modifier: Off -> Once (pressed on the host), Once -> Locked,
    // Locked -> Off (released).
    std::vector<protocol::InputEvent> tap(Mod m);

    State state(Mod m) const { return state_[m]; }
    bool any() const;

    // A key from the bar (Esc, Tab, F5, an arrow...): pressed and released,
    // then every Once modifier is released.
    std::vector<protocol::InputEvent> key(uint16_t set1);

    // Text from the on-screen keyboard while a modifier is down: typed as key
    // presses, so Ctrl and a typed "c" reach the host as Ctrl+C rather than
    // a "c" character, then Once modifiers are released.  With no modifier
    // down this returns nothing and the caller sends the text as text.
    std::vector<protocol::InputEvent> text(const std::string& utf8);

    // Lets go of everything (the bar closed, the session ending).
    std::vector<protocol::InputEvent> release_all();

private:
    void release_once(std::vector<protocol::InputEvent>& out);

    State state_[Count] = {State::Off, State::Off, State::Off, State::Off};
};

// A fixed shortcut from the bar (Alt+Tab, Ctrl+Shift+Esc, Win+R): the keys
// pressed in order and released in reverse.
std::vector<protocol::InputEvent> key_combo(std::initializer_list<uint16_t> set1);

} // namespace vivora::client
