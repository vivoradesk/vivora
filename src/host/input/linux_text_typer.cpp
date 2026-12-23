// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#ifdef VIVORA_LINUX

#include "host/input/linux_text_typer.h"

#include "common/utils/log.h"
#include "host/capture/wayland_outputs.h"

#include <linux/input-event-codes.h>

#include <cstdio>
#include <cstdlib>
#include <algorithm>

namespace vivora::host {

namespace {

constexpr const char* TAG = "INJECT";

using Clock = std::chrono::steady_clock;
using std::chrono::milliseconds;

// GNOME settings are re-read at most this often, and only while text comes.
constexpr auto LAYOUTS_TTL = std::chrono::seconds(2);
// A layout switched for text is switched back after this much quiet.  A
// phone sends a letter at a time; a short wait put the layout back between
// words and flashed GNOME's switcher on every one.  Long enough to cover
// someone thinking about the next sentence; the host's own user, if they
// type meanwhile, switches back themselves (restore_layout leaves that be).
constexpr auto RESTORE_AFTER = std::chrono::seconds(30);
// What the letters proved about the language is forgotten after this much
// quiet: switching keyboards on a phone takes a moment, and an Android
// keyboard (Gboard) never says it did.  The next ambiguous letters then go
// back to the keyboard's language, and the next "і" or "ы" corrects it.
constexpr auto EVIDENCE_PAUSE = milliseconds(2000);
// Gap between the keys of the switch shortcut.  GNOME reads the modifier
// state when the shortcut fires; back-to-back events are fine, this only
// keeps the shortcut from looking like a burst.
constexpr auto SHORTCUT_GAP = milliseconds(5);
// How long GNOME may take to show the new layout after the shortcut.
constexpr auto SWITCH_TIMEOUT = milliseconds(400);
// After the indicator shows the new layout, Mutter still applies it on its
// input thread; a key sent in between would use the old one.
constexpr auto SWITCH_SETTLE = milliseconds(25);

// `gsettings get <schema> <key>`, trimmed; empty when it fails.  A child
// process, so only ever called on the typer's thread and rate-limited.
std::string gsettings_get(const char* schema, const char* key) {
    std::string cmd = std::string("gsettings get ") + schema + " " + key + " 2>/dev/null";
    FILE* p = ::popen(cmd.c_str(), "r");
    if (!p) return {};
    std::string out;
    char buf[512];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof buf, p)) > 0) out.append(buf, n);
    const int rc = ::pclose(p);
    if (rc != 0) return {};
    while (!out.empty() && (out.back() == '\n' || out.back() == ' ')) out.pop_back();
    return out;
}

uint16_t modifier_key(char which) {
    switch (which) {
        case 's': return KEY_LEFTMETA;
        case 'S': return KEY_LEFTSHIFT;
        case 'c': return KEY_LEFTCTRL;
        case 'a': return KEY_LEFTALT;
        default:  return 0;
    }
}

}  // namespace

LinuxTextTyper::LinuxTextTyper(KeyFn emit) : emit_(std::move(emit)) {
    thread_ = std::thread([this] { run(); });
}

LinuxTextTyper::~LinuxTextTyper() {
    {
        std::lock_guard<std::mutex> lk(mu_);
        stop_ = true;
    }
    cv_.notify_all();
    if (thread_.joinable()) thread_.join();
}

void LinuxTextTyper::type(const std::string& utf8, const std::string& lang) {
    if (utf8.empty()) return;
    {
        std::lock_guard<std::mutex> lk(mu_);
        Item it;
        it.is_text = true;
        it.text = utf8;
        it.lang = lang;
        queue_.push_back(std::move(it));
    }
    cv_.notify_one();
}

void LinuxTextTyper::key(uint16_t key, bool down) {
    std::unique_lock<std::mutex> lk(mu_);
    if (!busy_ && queue_.empty()) {
        // Under the lock, so the thread cannot start typing in between.
        emit_(key, down);
        return;
    }
    Item it;
    it.key = key;
    it.down = down;
    queue_.push_back(it);
    lk.unlock();
    cv_.notify_one();
}

void LinuxTextTyper::run() {
    std::unique_lock<std::mutex> lk(mu_);
    for (;;) {
        if (queue_.empty()) {
            if (stop_) break;
            if (switched_to_ >= 0) {
                const auto due = last_text_ + RESTORE_AFTER;
                if (Clock::now() >= due) {
                    busy_ = true;
                    lk.unlock();
                    restore_layout();
                    lk.lock();
                    busy_ = false;
                    continue;
                }
                cv_.wait_until(lk, due);
            } else {
                cv_.wait(lk);
            }
            continue;
        }
        Item it = std::move(queue_.front());
        queue_.pop_front();
        busy_ = true;
        lk.unlock();
        if (it.is_text) {
            type_now(it.text, it.lang);
            last_text_ = Clock::now();
        } else {
            emit_(it.key, it.down);
        }
        lk.lock();
        busy_ = false;
    }
    lk.unlock();
    // Leave the host on the layout its user chose.
    if (switched_to_ >= 0) restore_layout();
}

void LinuxTextTyper::refresh_layouts() {
    if (settle_.count() == 0) measure_settle();
    const auto now = Clock::now();
    if (!sources_.empty() && now - layouts_read_ < LAYOUTS_TTL) return;
    layouts_read_ = now;

    const std::string raw = gsettings_get("org.gnome.desktop.input-sources", "sources");
    const std::string opts = gsettings_get("org.gnome.desktop.input-sources", "xkb-options");
    const std::string accel = gsettings_get("org.gnome.desktop.wm.keybindings", "switch-input-source");
    if (!sources_.empty() && raw == sources_raw_ && opts == options_raw_ && accel == accel_raw_)
        return;
    sources_raw_ = raw;
    options_raw_ = opts;
    accel_raw_ = accel;

    std::string options;
    for (const auto& o : parse_string_list(opts)) {
        if (!options.empty()) options += ",";
        options += o;
    }
    auto ids = parse_input_sources(raw);
    if (ids.empty()) {
        // Not GNOME, or no sources set: libxkbcommon's default, which honours
        // XKB_DEFAULT_LAYOUT and falls back to US.
        ids.push_back(InputSourceId{"xkb", "", "", ""});
    }
    std::vector<Source> fresh;
    std::string names;
    for (const auto& id : ids) {
        Source s;
        s.id = id;
        s.map = XkbTextMap::create(id.layout, id.variant, options);
        if (!s.map) log::warn(TAG, "text input: cannot compile layout '%s'", id.id.c_str());
        names += (names.empty() ? "" : ", ") + (id.id.empty() ? std::string("default") : id.id);
        fresh.push_back(std::move(s));
    }
    sources_ = std::move(fresh);

    have_accel_ = false;
    for (const auto& a : parse_string_list(accel)) {
        Accelerator parsed;
        if (parse_accelerator(a, &parsed) && XkbTextMap::keysym_from_name(parsed.key)) {
            switch_accel_ = parsed;
            have_accel_ = true;
            break;
        }
    }
    // Indices into the old list mean nothing now.
    switched_to_ = restore_to_ = -1;
    log::info(TAG, "text input: layouts [%s]%s", names.c_str(),
              have_accel_ ? "" : ", no layout-switch shortcut");
}

int LinuxTextTyper::active_index() {
    if (sources_.size() < 2) return 0;
    const int idx = indicator_.current(sources_.size());
    if (idx < 0 && !warned_unknown_layout_) {
        log::warn(TAG, "text input: active layout unknown, typing with the first one");
        warned_unknown_layout_ = true;
    }
    return idx;
}

void LinuxTextTyper::type_now(const std::string& utf8, const std::string& lang) {
    refresh_layouts();
    int cur = active_index();
    const bool known = cur >= 0;
    if (!known) cur = 0;
    const int original = cur;
    // The phone keyboard's layout, when the host has it: "привет" fits a
    // Ukrainian layout as well as a Russian one, and a phone sends a letter
    // at a time, so the characters alone can't tell which was meant.
    int preferred = -1;
    if (!lang.empty()) {
        std::vector<InputSourceId> ids;
        ids.reserve(sources_.size());
        for (const auto& s : sources_) ids.push_back(s.id);
        preferred = source_for_language(ids, lang);
        if (preferred >= 0 && !sources_[preferred].map) preferred = -1;
    }
    if (lang != lang_) {
        lang_ = lang;
        evidence_ = -1;   // a new keyboard: what the old one proved is moot
        if (lang.empty())
            log::info(TAG, "text input: the viewer sends no keyboard language");
        else
            log::info(TAG, "text input: viewer keyboard language '%s' -> %s", lang.c_str(),
                      preferred >= 0 ? sources_[preferred].id.id.c_str() : "(no such layout here)");
    }
    if (evidence_ >= static_cast<int>(sources_.size()) || (evidence_ >= 0 && !sources_[evidence_].map))
        evidence_ = -1;   // the layouts changed under us
    if (evidence_ >= 0 && Clock::now() - last_text_ >= EVIDENCE_PAUSE)
        evidence_ = -1;   // a pause: maybe another keyboard now
    auto has = [this](int idx, char32_t ch) {
        return idx >= 0 && sources_[idx].map && sources_[idx].map->find(ch);
    };

    const auto chars = utf8_to_utf32(utf8);
    int skipped = 0;
    for (size_t i = 0; i < chars.size(); ++i) {
        const char32_t ch = chars[i];
        // A newline from a phone keyboard means Enter; "\r\n" is one Enter.
        if (ch == U'\r' && i + 1 < chars.size() && chars[i + 1] == U'\n') continue;
        if (ch == U'\n' || ch == U'\r') { tap(KEY_ENTER); continue; }
        if (ch == U'\t') { tap(KEY_TAB); continue; }
        if (ch == U'\b') { tap(KEY_BACKSPACE); continue; }

        const XkbTextMap* map = sources_[cur].map.get();
        const XkbTextMap::Stroke* s = map ? map->find(ch) : nullptr;
        // A letter the phone's own layout has goes there even when the
        // current layout has it too.  Spaces, digits and punctuation type
        // fine on any layout that has them, and are no reason to switch.
        const bool letter = (ch >= U'a' && ch <= U'z') || (ch >= U'A' && ch <= U'Z') || ch > 0x7F;
        // Where this letter should go: the layout the text has proved, else
        // the keyboard's, when they have it.  -1: wherever it fits.
        int want = -1;
        if (letter && known) {
            if (has(evidence_, ch)) want = evidence_;
            else if (has(preferred, ch)) want = preferred;
        }
        if (s && want >= 0 && want != cur) s = nullptr;
        if (!s && known) {
            const bool forced = want < 0;   // neither the proof nor the hint has it
            // Another layout has it: switch there, the way the user would.
            for (int j : layouts_for(chars, i, cur, want >= 0 ? want : preferred)) {
                const bool ok = switch_to(j, &cur);
                if (cur < 0) return;   // lost track of the layout: typing on would be guesswork
                // Remember what to put back, even after a miss that left the
                // host on some third layout.
                if (cur != original || restore_to_ >= 0) {
                    if (restore_to_ < 0) restore_to_ = original;
                    switched_to_ = cur;
                    // Back on the user's own layout: nothing to put back.
                    if (cur == restore_to_) restore_to_ = switched_to_ = -1;
                }
                if (ok) {
                    map = sources_[cur].map.get();
                    s = map->find(ch);
                    if (letter) {
                        if (cur == preferred) evidence_ = -1;      // the hint was right after all
                        else if (forced) evidence_ = cur;          // the text says otherwise
                    }
                    break;
                }
            }
        }
        if (!s) {
            // Passed over for the phone's layout, which could not be reached:
            // the layout we are on still types it.
            map = sources_[cur].map.get();
            s = map ? map->find(ch) : nullptr;
        }
        if (!s) {
            ++skipped;
            continue;
        }
        stroke(*s, *map);
    }
    settle();
    if (skipped)
        log::info(TAG, "text input: %d character(s) not on any of the host's layouts, skipped",
                  skipped);
}

std::vector<int> LinuxTextTyper::layouts_for(const std::vector<char32_t>& chars, size_t from,
                                             int cur, int preferred) const {
    // Rank the layouts that have chars[from] by how much of the text after it
    // they can type without another switch: Russian words should not go to the
    // Ukrainian layout just because "привет" happens to fit, only to switch
    // again at the first "ы".  On a tie, the layout the user had wins, since
    // that saves the switch back.  The phone keyboard's layout (`preferred`)
    // goes first whenever it has the character: the run only guesses at
    // what the person is typing, the keyboard knows.
    struct Cand { int idx; size_t run; };
    std::vector<Cand> cands;
    for (size_t j = 0; j < sources_.size(); ++j) {
        const XkbTextMap* m = sources_[j].map.get();
        if (static_cast<int>(j) == cur || !m || !m->find(chars[from])) continue;
        size_t run = 0;
        for (size_t k = from; k < chars.size(); ++k) {
            const char32_t c = chars[k];
            const bool control = c == U'\n' || c == U'\r' || c == U'\t' || c == U'\b';
            if (!control && !m->find(c)) break;
            ++run;
        }
        cands.push_back({static_cast<int>(j), run});
    }
    const int home = restore_to_;
    std::stable_sort(cands.begin(), cands.end(), [home, preferred](const Cand& a, const Cand& b) {
        if ((a.idx == preferred) != (b.idx == preferred)) return a.idx == preferred;
        if (a.run != b.run) return a.run > b.run;
        return a.idx == home && b.idx != home;
    });
    std::vector<int> out;
    for (const auto& c : cands) out.push_back(c.idx);
    return out;
}

bool LinuxTextTyper::switch_to(int target, int* cur) {
    if (!have_accel_ || sources_.size() < 2) return false;
    const XkbTextMap* map = sources_[*cur].map.get();
    if (!map) return false;
    const uint16_t key = map->key_for_keysym(XkbTextMap::keysym_from_name(switch_accel_.key));
    if (!key) return false;
    std::vector<uint16_t> mods;
    if (switch_accel_.super) mods.push_back(modifier_key('s'));
    if (switch_accel_.ctrl)  mods.push_back(modifier_key('c'));
    if (switch_accel_.alt)   mods.push_back(modifier_key('a'));
    if (switch_accel_.shift) mods.push_back(modifier_key('S'));

    const int n = static_cast<int>(sources_.size());
    const int from = *cur;
    const auto t0 = Clock::now();
    // Typed keys must reach the app before the shortcut's Super does, or
    // they arrive as Super+key.
    settle();
    // GNOME's switcher walks the most-recently-used list: one press goes to
    // the previous layout, k presses with the modifier held to the k-th most
    // recent.  We cannot read that list (dconf has a stale copy), so try
    // k = 1, 2, ...: each miss moves the layout we landed on to the front,
    // which leaves the next unvisited one at position k + 1.  Should the
    // shell cycle in plain order instead (it does while a menu is open), the
    // same presses still reach every layout within a few rounds.
    if (target == from) return true;
    for (int attempt = 1; attempt <= 2 * n; ++attempt) {
        const int presses = (attempt - 1) % (n - 1) + 1;
        const int before = *cur;
        for (uint16_t m : mods) { emit_(m, true); std::this_thread::sleep_for(SHORTCUT_GAP); }
        for (int p = 0; p < presses; ++p) {
            emit_(key, true);
            emit_(key, false);
            std::this_thread::sleep_for(SHORTCUT_GAP);
        }
        for (auto it = mods.rbegin(); it != mods.rend(); ++it) emit_(*it, false);

        const auto deadline = Clock::now() + SWITCH_TIMEOUT;
        int now_idx = before;
        while (Clock::now() < deadline) {
            std::this_thread::sleep_for(milliseconds(5));
            now_idx = indicator_.current(sources_.size());
            if (now_idx != before) break;
        }
        *cur = now_idx;
        log::debug(TAG, "text input: switch attempt %d (%d press%s): %d -> %d, want %d", attempt,
                   presses, presses == 1 ? "" : "es", before, now_idx, target);
        if (now_idx < 0) {
            log::warn(TAG, "text input: lost the active layout while switching");
            return false;
        }
        if (now_idx == target) {
            std::this_thread::sleep_for(std::max<milliseconds>(SWITCH_SETTLE, modifier_settle()));
            log::info(TAG, "text input: switched layout %s -> %s in %lld ms",
                      sources_[from].id.id.c_str(), sources_[target].id.id.c_str(),
                      static_cast<long long>(std::chrono::duration_cast<milliseconds>(
                          Clock::now() - t0).count()));
            return true;
        }
        if (now_idx == before) {
            log::warn(TAG, "text input: the layout-switch shortcut did nothing");
            return false;
        }
    }
    return false;
}

void LinuxTextTyper::restore_layout() {
    evidence_ = -1;   // after a long pause the next words may be another language
    const int target = restore_to_;
    const int ours = switched_to_;
    restore_to_ = switched_to_ = -1;
    if (target < 0 || target >= static_cast<int>(sources_.size())) return;
    int cur = active_index();
    // The user switched layouts since: theirs wins.
    if (cur != ours || cur == target) return;
    switch_to(target, &cur);
}

void LinuxTextTyper::stroke(const XkbTextMap::Stroke& s, const XkbTextMap& map) {
    set_modifiers(s.shift, s.level3, &map);
    emit_(s.key, true);
    emit_(s.key, false);
    keys_since_mods_ = true;
}

void LinuxTextTyper::set_modifiers(bool shift, bool level3, const XkbTextMap* map) {
    if (shift == held_shift_ && level3 == held_level3_) return;
    // Mutter hands a client the modifier state its input thread has reached,
    // which can be ahead of the key events still queued for that client: a
    // Shift pressed and released around one key in a single burst reaches
    // the app as an unshifted key.  So a modifier changes only once the keys
    // before it are through, and stays put until the next key is.
    if (keys_since_mods_) std::this_thread::sleep_for(modifier_settle());
    if (held_level3_ && !level3) emit_(held_level3_key_, false);
    if (held_shift_ && !shift) emit_(held_shift_key_, false);
    if (shift && !held_shift_ && map) { held_shift_key_ = map->shift_key(); emit_(held_shift_key_, true); }
    if (level3 && !held_level3_ && map) { held_level3_key_ = map->level3_key(); emit_(held_level3_key_, true); }
    held_shift_ = shift;
    held_level3_ = level3;
    keys_since_mods_ = false;
    std::this_thread::sleep_for(modifier_settle());
}

void LinuxTextTyper::tap(uint16_t key) {
    set_modifiers(false, false, nullptr);
    emit_(key, true);
    emit_(key, false);
    keys_since_mods_ = true;
}

void LinuxTextTyper::settle() {
    set_modifiers(false, false, nullptr);
    if (keys_since_mods_) std::this_thread::sleep_for(modifier_settle());
    keys_since_mods_ = false;
}

std::chrono::milliseconds LinuxTextTyper::modifier_settle() const {
    return settle_;
}

void LinuxTextTyper::measure_settle() {
    // Mutter hands input to clients once per frame, so the wait is counted in
    // frames of the slowest display: two frames plus a little.  Measured on a
    // 180 Hz panel: 6 ms (one frame) loses Shift, 12 ms is clean.  An X11
    // session delivers keys and modifiers in order, so the floor will do;
    // a Wayland one we cannot ask gets the 60 Hz figure.
    int32_t slowest_mhz = 0;
    const char* session = std::getenv("XDG_SESSION_TYPE");
    const bool x11 = session && std::string(session) == "x11";
    if (!x11) {
        for (const auto& o : enumerate_wayland_outputs())
            if (o.refresh_mhz > 0 && (slowest_mhz == 0 || o.refresh_mhz < slowest_mhz))
                slowest_mhz = o.refresh_mhz;
    }
    int ms = slowest_mhz > 0 ? static_cast<int>(2 * 1000000LL / slowest_mhz) + 4 : (x11 ? 12 : 38);
    if (ms < 12) ms = 12;
    if (ms > 70) ms = 70;
    if (const char* e = std::getenv("VIVORA_TEXT_SETTLE_MS")) {   // diagnostics only
        const int v = std::atoi(e);
        if (v > 0) ms = v;
    }
    settle_ = milliseconds(ms);
    log::info(TAG, "text input: modifier settle %d ms (display %.1f Hz)", ms,
              slowest_mhz / 1000.0);
}

}  // namespace vivora::host

#endif  // VIVORA_LINUX
