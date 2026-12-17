// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#pragma once

// Which key types a character on one keyboard layout (VIV-202).
//
// uinput can only press keys, and the compositor turns a key into a character
// through the layout that is active right now.  To type "ж" the host has to
// know that on "ru" it is the ";" key, unshifted.  This compiles the layout
// with libxkbcommon (from the xkeyboard-config data on disk, no display
// needed) and inverts it once into a character -> key table.

#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>

namespace vivora::host {

class XkbTextMap {
public:
    // A key press that types one character: an evdev key code (KEY_*), and
    // the modifiers to hold around it.
    struct Stroke {
        uint16_t key = 0;
        bool shift = false;
        bool level3 = false;   // AltGr
    };

    // nullptr when libxkbcommon cannot compile the layout (unknown name,
    // missing xkeyboard-config).
    static std::unique_ptr<XkbTextMap> create(const std::string& layout,
                                              const std::string& variant,
                                              const std::string& options);

    // The stroke that types `ch`, or nullptr when this layout has no key for
    // it.  Prefers the fewest modifiers.
    const Stroke* find(char32_t ch) const;

    // Evdev codes of the keys that produce these keysyms at the base level, or
    // 0.  Used for the modifiers themselves and for the layout-switch shortcut.
    uint16_t key_for_keysym(uint32_t keysym) const;

    // Keysym for a name such as "space" or "XF86Keyboard", 0 if unknown.
    static uint32_t keysym_from_name(const std::string& name);

    uint16_t shift_key() const { return shift_key_; }
    uint16_t level3_key() const { return level3_key_; }
    size_t size() const { return chars_.size(); }

private:
    XkbTextMap() = default;

    std::unordered_map<char32_t, Stroke> chars_;
    std::unordered_map<uint32_t, uint16_t> base_keysyms_;
    uint16_t shift_key_ = 0;
    uint16_t level3_key_ = 0;
};

}  // namespace vivora::host
