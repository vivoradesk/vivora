// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#pragma once

// Portable helpers behind the Linux host's text typing (VIV-202): parsing what
// GNOME stores about keyboard layouts, and decoding the text to type.  Kept
// free of xkbcommon and D-Bus so the unit tests run on every platform.

#include <cstdint>
#include <string>
#include <vector>

namespace vivora::host {

// One entry of org.gnome.desktop.input-sources `sources`, e.g. ('xkb', 'us')
// or ('xkb', 'de+nodeadkeys').  For an xkb source the id is layout[+variant];
// an IBus engine has no layout we can read here, so it types as US.
struct InputSourceId {
    std::string type;      // "xkb" or "ibus"
    std::string id;        // as stored
    std::string layout;    // xkb layout ("us" for an IBus engine)
    std::string variant;   // xkb variant, may be empty
};

// Parses GVariant text of type a(ss), as `gsettings get` prints it:
//   [('xkb', 'us'), ('xkb', 'ru')]      @a(ss) []
// Anything it cannot read yields an empty list.
std::vector<InputSourceId> parse_input_sources(const std::string& gvariant_text);

// Parses GVariant text of type as:  ['<Super>space', 'XF86Keyboard']   @as []
std::vector<std::string> parse_string_list(const std::string& gvariant_text);

// A GTK accelerator such as "<Super>space" or "<Shift><Alt>Shift_L".
struct Accelerator {
    bool super = false;
    bool shift = false;
    bool ctrl = false;
    bool alt = false;
    std::string key;       // keysym name, e.g. "space"
};

// False for an empty or malformed accelerator.
bool parse_accelerator(const std::string& text, Accelerator* out);

// UTF-8 to code points.  Malformed bytes are skipped, never guessed at.
std::vector<char32_t> utf8_to_utf32(const std::string& utf8);

// The xkb layout a keyboard language types with, from a BCP 47 tag:
// "ru-RU" -> "ru", "uk" -> "ua", "en-GB" -> "gb", "en" -> "us".  Most xkb
// layouts are named after a country, most tags start with a language; the
// table covers where the two differ.  Empty for an empty or odd tag.
std::string xkb_layout_for_language(const std::string& bcp47);

// Index in `sources` of the layout for the keyboard language `bcp47`, or -1.
// For English, a "us" source stands in for a missing "gb" and the other way
// round: either types English.
int source_for_language(const std::vector<InputSourceId>& sources, const std::string& bcp47);

// Index of the one layout the GNOME panel indicator is showing, given whether
// each of its labels is showing.  -1 unless exactly one is.
int showing_index(const std::vector<bool>& showing);

// Accepts the label texts of the GNOME layout indicator as such: the panel
// keeps one short label per input source ("en", "ru", "de₁"), so a run of
// `n_sources` short labels is what we look for.
bool looks_like_layout_labels(const std::vector<std::string>& labels, size_t n_sources);

}  // namespace vivora::host
