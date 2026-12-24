// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

// Character -> key for real layouts (VIV-202), compiled by libxkbcommon from
// the xkeyboard-config data on disk.  No display needed.

#include "check.h"
#include "host/input/xkb_text_map.h"

#include <linux/input-event-codes.h>

#include <cstdio>

using namespace vivora::host;

namespace {

bool is(const XkbTextMap::Stroke* s, uint16_t key, bool shift, bool level3 = false) {
    return s && s->key == key && s->shift == shift && s->level3 == level3;
}

void test_us() {
    auto m = XkbTextMap::create("us", "", "");
    CHECK(m != nullptr);
    if (!m) return;
    CHECK(is(m->find(U'a'), KEY_A, false));
    CHECK(is(m->find(U'A'), KEY_A, true));
    CHECK(is(m->find(U'1'), KEY_1, false));       // the main row, not the keypad
    CHECK(is(m->find(U'!'), KEY_1, true));
    CHECK(is(m->find(U' '), KEY_SPACE, false));
    CHECK(is(m->find(U'@'), KEY_2, true));
    CHECK(is(m->find(U'.'), KEY_DOT, false));      // not KP_Decimal
    CHECK(is(m->find(U'/'), KEY_SLASH, false));    // not KP_Divide
    CHECK(m->find(0x444) == nullptr);              // ф
    CHECK(m->find(U'\n') == nullptr);              // control characters are not keys here
    CHECK(m->shift_key() == KEY_LEFTSHIFT);
    CHECK(m->key_for_keysym(XkbTextMap::keysym_from_name("space")) == KEY_SPACE);
    CHECK(m->key_for_keysym(XkbTextMap::keysym_from_name("SPACE")) == KEY_SPACE);
    CHECK(XkbTextMap::keysym_from_name("no-such-keysym") == 0);
}

void test_ru() {
    auto m = XkbTextMap::create("ru", "", "");
    CHECK(m != nullptr);
    if (!m) return;
    CHECK(is(m->find(0x444), KEY_A, false));           // ф
    CHECK(is(m->find(0x424), KEY_A, true));            // Ф
    CHECK(is(m->find(0x436), KEY_SEMICOLON, false));   // ж
    CHECK(is(m->find(0x451), KEY_GRAVE, false));       // ё
    CHECK(is(m->find(U'.'), KEY_SLASH, false));        // "." is where "/" is on US
    CHECK(is(m->find(U','), KEY_SLASH, true));
    CHECK(is(m->find(U'"'), KEY_2, true));
    CHECK(m->find(U'a') == nullptr);
    CHECK(m->find(U'q') == nullptr);
    CHECK(is(m->find(U' '), KEY_SPACE, false));
}

void test_ua() {
    auto m = XkbTextMap::create("ua", "", "");
    CHECK(m != nullptr);
    if (!m) return;
    CHECK(is(m->find(0x456), KEY_S, false));           // і
    CHECK(is(m->find(0x457), KEY_RIGHTBRACE, false));  // ї
    CHECK(is(m->find(0x491), KEY_BACKSLASH, false) || // ґ: the key moved between
          is(m->find(0x491), KEY_102ND, false) ||      // xkeyboard-config releases
          (m->find(0x491) && m->find(0x491)->level3));
}

void test_level3() {
    // German: "@" is AltGr+Q, "ß" its own key, "€" AltGr+E.
    auto m = XkbTextMap::create("de", "", "");
    CHECK(m != nullptr);
    if (!m) return;
    CHECK(m->level3_key() == KEY_RIGHTALT);
    CHECK(is(m->find(U'@'), KEY_Q, false, true));
    CHECK(is(m->find(0x20AC), KEY_E, false, true));
    CHECK(is(m->find(0xDF), KEY_MINUS, false));
    CHECK(is(m->find(U'z'), KEY_Y, false));
    CHECK(is(m->find(U'y'), KEY_Z, false));
}

void test_bad_layout() {
    CHECK(XkbTextMap::create("no-such-layout-xyz", "", "") == nullptr);
}

}  // namespace

int main() {
    // Without xkeyboard-config nothing compiles; say so rather than fail.
    if (!XkbTextMap::create("us", "", "")) {
        std::printf("xkb_text_map_test: no xkeyboard-config data, skipped\n");
        return 77;
    }
    test_us();
    test_ru();
    test_ua();
    test_level3();
    test_bad_layout();
    return check_report("xkb_text_map_test");
}
