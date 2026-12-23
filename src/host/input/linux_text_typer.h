// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#pragma once

// Types characters on a Linux host through uinput key presses (VIV-202).
//
// A phone sends what was typed, not which keys.  uinput has only keys, and
// the compositor decides what a key types from the layout active right now,
// so this:
//   1. reads the user's layouts (GNOME input sources) and inverts each into a
//      character -> key table (XkbTextMap), rebuilt when they change;
//   2. asks GNOME which one is active (GnomeLayoutIndicator);
//   3. types a character with that layout's key, Shift and AltGr included;
//   4. for a character only another layout has -- English while the host is
//      on Russian, or the other way round -- switches to that layout with
//      the user's own switch shortcut (Super+Space by default), types, and
//      switches back once the text has stopped coming.
//
// A layout switch takes tens of milliseconds and the compositor applies it
// asynchronously, so typing runs on its own thread.  Plain key events from
// the viewer queue behind text that is still being typed, and go straight to
// the device otherwise, so a shortcut costs nothing extra.

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "host/input/gnome_layout_indicator.h"
#include "host/input/text_layouts.h"
#include "host/input/xkb_text_map.h"

namespace vivora::host {

class LinuxTextTyper {
public:
    // Presses (down=true) or releases one evdev key on the injector's device.
    // Called from the typer's thread and from the caller of key().
    using KeyFn = std::function<void(uint16_t key, bool down)>;

    explicit LinuxTextTyper(KeyFn emit);
    ~LinuxTextTyper();   // puts back a layout it switched, then stops

    LinuxTextTyper(const LinuxTextTyper&) = delete;
    LinuxTextTyper& operator=(const LinuxTextTyper&) = delete;

    // Queues text to type.  Returns at once.  `lang` is the viewer's keyboard
    // language (BCP 47, may be empty): its layout is used for letters that
    // several of the host's layouts have.
    void type(const std::string& utf8, const std::string& lang = {});

    // A key event from the viewer: pressed now when nothing is being typed,
    // otherwise queued behind the text so the order is kept.
    void key(uint16_t key, bool down);

private:
    struct Item {
        bool is_text = false;
        std::string text;
        std::string lang;
        uint16_t key = 0;
        bool down = false;
    };
    struct Source {
        InputSourceId id;
        std::unique_ptr<XkbTextMap> map;
    };

    void run();
    void type_now(const std::string& utf8, const std::string& lang);
    void refresh_layouts();
    int active_index();
    std::vector<int> layouts_for(const std::vector<char32_t>& chars, size_t from, int cur,
                                 int preferred) const;
    bool switch_to(int target, int* cur);
    void restore_layout();
    void stroke(const XkbTextMap::Stroke& s, const XkbTextMap& map);
    void tap(uint16_t key);
    void set_modifiers(bool shift, bool level3, const XkbTextMap* map);
    void settle();   // releases the modifiers and waits until typed keys are through
    std::chrono::milliseconds modifier_settle() const;
    void measure_settle();

    KeyFn emit_;

    std::mutex mu_;
    std::condition_variable cv_;
    std::deque<Item> queue_;
    bool busy_ = false;   // the thread is typing or switching layouts
    bool stop_ = false;

    // Only touched on the typer's thread.
    std::vector<Source> sources_;
    std::string sources_raw_, options_raw_, accel_raw_;
    Accelerator switch_accel_;
    bool have_accel_ = false;
    std::chrono::steady_clock::time_point layouts_read_{};
    GnomeLayoutIndicator indicator_;
    bool warned_unknown_layout_ = false;
    // A layout this class switched to, to switch back from when idle.
    int restore_to_ = -1;
    int switched_to_ = -1;
    // The layout the text itself last proved: one a letter had to switch to
    // because neither the viewer's keyboard layout nor this one had it
    // ("і" while the hint says Russian).  It keeps the text there until a
    // letter it lacks comes, so a hint never flips Ukrainian words back to
    // Russian letter by letter.  Forgotten with the hint, after a pause
    // (EVIDENCE_PAUSE) or when idle.
    int evidence_ = -1;
    std::string lang_;   // the viewer's keyboard language last seen
    std::chrono::steady_clock::time_point last_text_{};
    // Modifiers held across a run of strokes that need the same ones.
    bool held_shift_ = false, held_level3_ = false;
    uint16_t held_shift_key_ = 0, held_level3_key_ = 0;
    bool keys_since_mods_ = false;   // keys sent since the modifiers last changed
    std::chrono::milliseconds settle_{0};   // see measure_settle()

    std::thread thread_;
};

}  // namespace vivora::host
