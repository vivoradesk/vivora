// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#pragma once

// Which keyboard layout GNOME has active right now (VIV-202).
//
// On a Wayland session nothing else will say.  The active layout group is
// sent only to the window that has keyboard focus (wl_keyboard.modifiers),
// XWayland's XkbGetState is stale until one of its windows gets focus, and
// GNOME Shell 42 writes `mru-sources` to dconf only now and then, so it can
// name the wrong layout for hours.  What is always current is the layout
// indicator in the top bar: it holds one label per input source and shows
// only the active one.  GNOME Shell exports it over AT-SPI (even with the
// accessibility switch off), so we read which label is showing.
//
// Reading is a handful of D-Bus calls on a private connection, about a
// millisecond.  The labels are located once and kept; a failed read finds them
// again.

#include <chrono>
#include <cstddef>
#include <string>
#include <vector>

struct DBusConnection;

namespace vivora::host {

class GnomeLayoutIndicator {
public:
    GnomeLayoutIndicator() = default;
    ~GnomeLayoutIndicator();
    GnomeLayoutIndicator(const GnomeLayoutIndicator&) = delete;
    GnomeLayoutIndicator& operator=(const GnomeLayoutIndicator&) = delete;

    // Index into the input-sources list of the active source, or -1 when the
    // indicator cannot be read (not GNOME, no AT-SPI bus, a shell version laid
    // out differently).  With one source GNOME hides the indicator: callers
    // treat that case as index 0 without asking.
    int current(size_t n_sources);

private:
    bool connect();
    bool locate(size_t n_sources);
    void disconnect();

    DBusConnection* bus_ = nullptr;
    std::string shell_name_;                 // gnome-shell's unique name on the a11y bus
    std::vector<std::string> label_paths_;   // one per input source, in order
    bool gave_up_ = false;                   // the last locate found nothing
    std::chrono::steady_clock::time_point last_miss_{};
};

}  // namespace vivora::host
