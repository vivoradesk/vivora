// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

// The phone viewers' special-keys bar (VIV-168): sticky modifiers, keys and
// shortcuts as the scancode events the host receives.

#include "check.h"
#include "client/input/modifier_keys.h"

using namespace vivora;
using client::ModifierKeys;
using protocol::InputEvent;
using protocol::InputEventType;

namespace {

bool is(const InputEvent& e, uint16_t code, bool down) {
    return e.scan_code == code && e.type == (down ? InputEventType::KeyDown : InputEventType::KeyUp);
}

void test_once() {
    ModifierKeys m;
    CHECK(!m.any());
    auto ev = m.tap(ModifierKeys::Ctrl);
    CHECK(ev.size() == 1 && is(ev[0], 0x1D, true));
    CHECK(m.state(ModifierKeys::Ctrl) == ModifierKeys::State::Once && m.any());
    // The next key takes it: Esc down/up, then Ctrl up.
    ev = m.key(0x01);
    CHECK(ev.size() == 3 && is(ev[0], 0x01, true) && is(ev[1], 0x01, false) && is(ev[2], 0x1D, false));
    CHECK(!m.any());
    // And the one after goes alone.
    ev = m.key(0x01);
    CHECK(ev.size() == 2);
}

void test_locked() {
    ModifierKeys m;
    m.tap(ModifierKeys::Alt);
    CHECK(m.tap(ModifierKeys::Alt).empty());          // second tap locks, nothing sent
    CHECK(m.state(ModifierKeys::Alt) == ModifierKeys::State::Locked);
    // Alt stays down across Tabs: the switcher walk.
    CHECK(m.key(0x0F).size() == 2);
    CHECK(m.key(0x0F).size() == 2);
    auto ev = m.tap(ModifierKeys::Alt);               // third tap lets go
    CHECK(ev.size() == 1 && is(ev[0], 0x38, false));
    CHECK(!m.any());
}

void test_text_and_mixed() {
    ModifierKeys m;
    CHECK(m.text("c").empty());                       // no modifier: caller sends text
    m.tap(ModifierKeys::Win);
    m.tap(ModifierKeys::Win);                         // Win locked
    m.tap(ModifierKeys::Ctrl);                        // Ctrl once
    auto ev = m.text("c");
    CHECK(ev.size() == 3 && is(ev[0], 0x2E, true) && is(ev[1], 0x2E, false) && is(ev[2], 0x1D, false));
    CHECK(m.state(ModifierKeys::Win) == ModifierKeys::State::Locked);
    CHECK(m.state(ModifierKeys::Ctrl) == ModifierKeys::State::Off);
    // Shift and Ctrl both once: released in reverse, Shift first.
    m.tap(ModifierKeys::Ctrl);
    m.tap(ModifierKeys::Shift);
    ev = m.key(0x01);
    CHECK(ev.size() == 4 && is(ev[2], 0x2A, false) && is(ev[3], 0x1D, false));
    // release_all lets go of the locked one too.
    ev = m.release_all();
    CHECK(ev.size() == 1 && is(ev[0], 0xE05B, false));
    CHECK(!m.any() && m.release_all().empty());
}

void test_combo() {
    auto ev = client::key_combo({0x1D, 0x2A, 0x01});  // Ctrl+Shift+Esc
    CHECK(ev.size() == 6);
    CHECK(is(ev[0], 0x1D, true) && is(ev[1], 0x2A, true) && is(ev[2], 0x01, true));
    CHECK(is(ev[3], 0x01, false) && is(ev[4], 0x2A, false) && is(ev[5], 0x1D, false));
}

} // namespace

int main() {
    test_once();
    test_locked();
    test_text_and_mixed();
    test_combo();
    return check_report("modifier_keys_test");
}
