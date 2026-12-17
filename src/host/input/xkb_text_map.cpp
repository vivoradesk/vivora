// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#ifdef VIVORA_LINUX

#include "host/input/xkb_text_map.h"

#include <xkbcommon/xkbcommon.h>

namespace vivora::host {

namespace {

// XKB key codes are evdev codes + 8.
constexpr uint32_t EVDEV_OFFSET = 8;

// The injector's uinput device advertises KEY_ESC..KEY_F12 (1..88) plus a
// few extended keys, none of which type text.  A stroke outside this block
// would be dropped by the kernel.
constexpr uint32_t MAX_TEXT_EVDEV = 88;

constexpr uint32_t KEY_RIGHTALT_EVDEV = 100;   // KEY_RIGHTALT

bool is_keypad_keysym(xkb_keysym_t s) {
    // KP_Space .. KP_9 and KP_Equal: they type digits only with NumLock on,
    // and the main block has every one of those characters anyway.
    return s >= 0xff80 && s <= 0xffbd;
}

int popcount(uint32_t v) {
    int n = 0;
    for (; v; v &= v - 1) ++n;
    return n;
}

struct ContextDeleter { void operator()(xkb_context* c) const { xkb_context_unref(c); } };
struct KeymapDeleter  { void operator()(xkb_keymap* k) const { xkb_keymap_unref(k); } };

}  // namespace

std::unique_ptr<XkbTextMap> XkbTextMap::create(const std::string& layout,
                                               const std::string& variant,
                                               const std::string& options) {
    std::unique_ptr<xkb_context, ContextDeleter> ctx(xkb_context_new(XKB_CONTEXT_NO_FLAGS));
    if (!ctx) return nullptr;
    xkb_rule_names names{};
    names.rules = "evdev";
    names.model = "pc105";
    names.layout = layout.c_str();
    names.variant = variant.empty() ? nullptr : variant.c_str();
    names.options = options.empty() ? nullptr : options.c_str();
    std::unique_ptr<xkb_keymap, KeymapDeleter> km(
        xkb_keymap_new_from_names(ctx.get(), &names, XKB_KEYMAP_COMPILE_NO_FLAGS));
    if (!km) return nullptr;

    const xkb_mod_index_t shift_idx = xkb_keymap_mod_get_index(km.get(), XKB_MOD_NAME_SHIFT);
    const xkb_mod_index_t mod5_idx = xkb_keymap_mod_get_index(km.get(), "Mod5");
    const xkb_mod_index_t lv3_idx = xkb_keymap_mod_get_index(km.get(), "LevelThree");
    xkb_mod_mask_t shift_mask = 0, level3_mask = 0;
    if (shift_idx != XKB_MOD_INVALID) shift_mask = 1u << shift_idx;
    if (mod5_idx != XKB_MOD_INVALID) level3_mask |= 1u << mod5_idx;
    if (lv3_idx != XKB_MOD_INVALID && lv3_idx < 32) level3_mask |= 1u << lv3_idx;
    const xkb_mod_mask_t usable = shift_mask | level3_mask;

    std::unique_ptr<XkbTextMap> map(new XkbTextMap());
    std::unordered_map<char32_t, int> cost;   // modifiers held for the stroke kept so far
    xkb_keysym_t right_alt_sym = XKB_KEY_NoSymbol;

    const xkb_keycode_t lo = xkb_keymap_min_keycode(km.get());
    const xkb_keycode_t hi = xkb_keymap_max_keycode(km.get());
    for (xkb_keycode_t kc = lo; kc <= hi; ++kc) {
        if (kc < EVDEV_OFFSET) continue;
        const uint32_t evdev = kc - EVDEV_OFFSET;
        // One layout per keymap, so group 0 is the whole story.
        const xkb_level_index_t levels = xkb_keymap_num_levels_for_key(km.get(), kc, 0);
        for (xkb_level_index_t level = 0; level < levels; ++level) {
            const xkb_keysym_t* syms = nullptr;
            const int nsyms = xkb_keymap_key_get_syms_by_level(km.get(), kc, 0, level, &syms);
            if (nsyms != 1) continue;
            const xkb_keysym_t sym = syms[0];

            if (level == 0 && evdev <= 0xFFFF && !map->base_keysyms_.count(sym))
                map->base_keysyms_[sym] = static_cast<uint16_t>(evdev);
            if (level == 0 && evdev == KEY_RIGHTALT_EVDEV) right_alt_sym = sym;

            if (evdev == 0 || evdev > MAX_TEXT_EVDEV || is_keypad_keysym(sym)) continue;
            const uint32_t cp = xkb_keysym_to_utf32(sym);
            if (cp < 0x20 || cp == 0x7F) continue;   // control characters and "no character"

            xkb_mod_mask_t masks[8];
            const size_t nmasks = xkb_keymap_key_get_mods_for_level(km.get(), kc, 0, level,
                                                                     masks, 8);
            for (size_t m = 0; m < nmasks; ++m) {
                const xkb_mod_mask_t mask = masks[m];
                if (mask & ~usable) continue;          // needs Ctrl, Lock, NumLock...
                const int c = popcount(mask);
                auto it = cost.find(cp);
                if (it != cost.end() && it->second <= c) continue;
                Stroke s;
                s.key = static_cast<uint16_t>(evdev);
                s.shift = (mask & shift_mask) != 0;
                s.level3 = (mask & level3_mask) != 0;
                map->chars_[cp] = s;
                cost[cp] = c;
            }
        }
    }

    map->shift_key_ = map->key_for_keysym(XKB_KEY_Shift_L);
    // AltGr is Right Alt on every layout that has it.  The keymap also puts
    // ISO_Level3_Shift on virtual keys (<LVL3>, <MDSW>) with lower codes,
    // which no real keyboard has, so prefer the real key.
    map->level3_key_ = right_alt_sym == XKB_KEY_ISO_Level3_Shift
                           ? static_cast<uint16_t>(KEY_RIGHTALT_EVDEV)
                           : map->key_for_keysym(XKB_KEY_ISO_Level3_Shift);
    // A stroke whose modifier key this layout does not have cannot be typed.
    for (auto it = map->chars_.begin(); it != map->chars_.end();) {
        const bool ok = (!it->second.shift || map->shift_key_) &&
                        (!it->second.level3 || map->level3_key_);
        it = ok ? std::next(it) : map->chars_.erase(it);
    }
    return map;
}

const XkbTextMap::Stroke* XkbTextMap::find(char32_t ch) const {
    auto it = chars_.find(ch);
    return it == chars_.end() ? nullptr : &it->second;
}

uint16_t XkbTextMap::key_for_keysym(uint32_t keysym) const {
    auto it = base_keysyms_.find(keysym);
    return it == base_keysyms_.end() ? 0 : it->second;
}

uint32_t XkbTextMap::keysym_from_name(const std::string& name) {
    const xkb_keysym_t s = xkb_keysym_from_name(name.c_str(), XKB_KEYSYM_CASE_INSENSITIVE);
    return s == XKB_KEY_NoSymbol ? 0 : s;
}

}  // namespace vivora::host

#endif  // VIVORA_LINUX
