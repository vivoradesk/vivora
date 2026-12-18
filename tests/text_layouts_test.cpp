// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

// What the Linux host reads about keyboard layouts before typing text from a
// phone (VIV-202): GNOME's settings as `gsettings get` prints them, the
// layout indicator's labels, and the UTF-8 it is asked to type.

#include "check.h"
#include "host/input/text_layouts.h"

using namespace vivora::host;

namespace {

void test_sources() {
    auto s = parse_input_sources("[('xkb', 'us'), ('xkb', 'ua'), ('xkb', 'ru')]");
    CHECK(s.size() == 3);
    CHECK(s[0].layout == "us" && s[0].variant.empty());
    CHECK(s[2].type == "xkb" && s[2].id == "ru" && s[2].layout == "ru");

    s = parse_input_sources("[('xkb', 'de+nodeadkeys'), ('ibus', 'mozc-jp')]");
    CHECK(s.size() == 2);
    CHECK(s[0].layout == "de" && s[0].variant == "nodeadkeys");
    CHECK(s[1].type == "ibus" && s[1].layout == "us");   // an engine types as US

    CHECK(parse_input_sources("@a(ss) []").empty());
    CHECK(parse_input_sources("").empty());
    CHECK(parse_input_sources("[('xkb', 'us'), ('xkb'").empty());   // truncated
}

void test_string_list() {
    auto l = parse_string_list("['<Super>space', 'XF86Keyboard']");
    CHECK(l.size() == 2 && l[0] == "<Super>space" && l[1] == "XF86Keyboard");
    CHECK(parse_string_list("@as []").empty());
    l = parse_string_list("['grp:alt_shift_toggle', \"it's\"]");
    CHECK(l.size() == 2 && l[1] == "it's");
    l = parse_string_list("['a\\'b']");
    CHECK(l.size() == 1 && l[0] == "a'b");
}

void test_accelerator() {
    Accelerator a;
    CHECK(parse_accelerator("<Super>space", &a));
    CHECK(a.super && !a.shift && !a.ctrl && !a.alt && a.key == "space");
    CHECK(parse_accelerator("<Shift><Alt>Shift_L", &a));
    CHECK(a.shift && a.alt && !a.super && a.key == "Shift_L");
    CHECK(parse_accelerator("<Primary>F12", &a) && a.ctrl && a.key == "F12");
    CHECK(parse_accelerator("XF86Keyboard", &a) && !a.super && a.key == "XF86Keyboard");
    CHECK(!parse_accelerator("", &a));
    CHECK(!parse_accelerator("<Super>", &a));
    CHECK(!parse_accelerator("<Super", &a));
    CHECK(!parse_accelerator("<Hyper>space", &a));
}

void test_utf8() {
    auto u = utf8_to_utf32("aЖ€😀");
    CHECK(u.size() == 4);
    CHECK(u[0] == U'a' && u[1] == 0x416 && u[2] == 0x20AC && u[3] == 0x1F600);
    CHECK(utf8_to_utf32("\xC0\xAF").empty());          // overlong '/'
    CHECK(utf8_to_utf32("\xED\xA0\x80").empty());      // a surrogate
    u = utf8_to_utf32("a\x80" "b");
    CHECK(u.size() == 2 && u[1] == U'b');               // stray byte dropped
    u = utf8_to_utf32("a\xD0");
    CHECK(u.size() == 1);                               // truncated tail
}

void test_indicator() {
    CHECK(showing_index({false, false, true}) == 2);
    CHECK(showing_index({true, false}) == 0);
    CHECK(showing_index({false, false}) == -1);
    CHECK(showing_index({true, true}) == -1);   // mid-transition: ask again
    CHECK(showing_index({}) == -1);

    CHECK(looks_like_layout_labels({"en", "uk", "ru"}, 3));
    CHECK(looks_like_layout_labels({"en\xE2\x82\x81", "en\xE2\x82\x82"}, 2));   // en₁ en₂
    CHECK(!looks_like_layout_labels({"en", "ru"}, 3));
    CHECK(!looks_like_layout_labels({"en"}, 1));
    CHECK(!looks_like_layout_labels({"100 %", "en"}, 2));
    CHECK(!looks_like_layout_labels({"Activities", "en"}, 2));
    CHECK(!looks_like_layout_labels({"", "en"}, 2));
}

void test_language() {
    CHECK(xkb_layout_for_language("ru-RU") == "ru");
    CHECK(xkb_layout_for_language("ru") == "ru");
    CHECK(xkb_layout_for_language("uk-UA") == "ua");
    CHECK(xkb_layout_for_language("uk") == "ua");
    CHECK(xkb_layout_for_language("en-US") == "us");
    CHECK(xkb_layout_for_language("en") == "us");
    CHECK(xkb_layout_for_language("en-GB") == "gb");
    CHECK(xkb_layout_for_language("en_GB") == "gb");          // Android's old form
    CHECK(xkb_layout_for_language("de-DE") == "de");
    CHECK(xkb_layout_for_language("sr-Latn-RS") == "rs");     // script skipped
    CHECK(xkb_layout_for_language("pt-BR") == "br");
    CHECK(xkb_layout_for_language("").empty());
    CHECK(xkb_layout_for_language("x").empty());
    CHECK(xkb_layout_for_language("emoji").empty());

    const auto src = parse_input_sources("[('xkb', 'us'), ('xkb', 'ua'), ('xkb', 'ru')]");
    CHECK(source_for_language(src, "ru-RU") == 2);   // not ua, which comes first
    CHECK(source_for_language(src, "uk-UA") == 1);
    CHECK(source_for_language(src, "en-US") == 0);
    CHECK(source_for_language(src, "en-GB") == 0);   // us stands in for gb
    CHECK(source_for_language(src, "de-DE") == -1);
    CHECK(source_for_language(src, "") == -1);
    const auto gb = parse_input_sources("[('xkb', 'gb'), ('xkb', 'ru')]");
    CHECK(source_for_language(gb, "en-US") == 0);    // and gb for us
}

}  // namespace

int main() {
    test_sources();
    test_string_list();
    test_accelerator();
    test_utf8();
    test_indicator();
    test_language();
    return check_report("text_layouts_test");
}
