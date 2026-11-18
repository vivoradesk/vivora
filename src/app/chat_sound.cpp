// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#include "app/chat_sound.h"

#include <chrono>

#if defined(_WIN32)
#  include <windows.h>
#  include <mmsystem.h>
#  pragma comment(lib, "winmm.lib")
#elif defined(__APPLE__)
#  include <AudioToolbox/AudioToolbox.h>
#  include <CoreFoundation/CoreFoundation.h>
#else
#  include <QApplication>
#  include <QFile>
#  include <QProcess>
#  include <QStandardPaths>
#  include <QStringList>
#endif

namespace vivora {

namespace {

bool too_soon() {
    using clock = std::chrono::steady_clock;
    static clock::time_point last{};
    const auto now = clock::now();
    if (last != clock::time_point{} && now - last < std::chrono::seconds(1)) return true;
    last = now;
    return false;
}

} // namespace

void play_chat_sound(bool with_tray_balloon) {
#if defined(_WIN32)
    if (with_tray_balloon) return;   // the balloon makes its own sound
    if (too_soon()) return;
    // SND_NODEFAULT: if the user muted this event in Sound settings, stay
    // silent rather than falling back to the default beep.
    PlaySoundW(L"Notification.IM", nullptr,
               SND_ALIAS | SND_ASYNC | SND_NODEFAULT | SND_SYSTEM);
#elif defined(__APPLE__)
    (void)with_tray_balloon;
    if (too_soon()) return;
    // Created once and kept: a SystemSoundID must outlive the async play.
    static SystemSoundID sound = [] {
        SystemSoundID id = 0;
        CFURLRef url = CFURLCreateWithFileSystemPath(
            kCFAllocatorDefault, CFSTR("/System/Library/Sounds/Pop.aiff"),
            kCFURLPOSIXPathStyle, false);
        if (url) {
            if (AudioServicesCreateSystemSoundID(url, &id) != noErr) id = 0;
            CFRelease(url);
        }
        return id;
    }();
    if (sound) AudioServicesPlaySystemSound(sound);
    else       AudioServicesPlayAlertSound(kSystemSoundID_UserPreferredAlert);
#else
    (void)with_tray_balloon;
    if (too_soon()) return;
    // canberra honours the desktop's sound theme and its "alert sounds" off
    // switch.  Without it, play the freedesktop file directly.
    static const QString canberra = QStandardPaths::findExecutable("canberra-gtk-play");
    if (!canberra.isEmpty()
        && QProcess::startDetached(canberra, {"-i", "message-new-instant",
                                              "-d", "Vivora chat"}))
        return;
    static const QString file =
        QStringLiteral("/usr/share/sounds/freedesktop/stereo/message-new-instant.oga");
    if (QFile::exists(file)) {
        for (const char* player : {"paplay", "pw-play"}) {
            const QString exe = QStandardPaths::findExecutable(player);
            if (!exe.isEmpty() && QProcess::startDetached(exe, {file})) return;
        }
    }
    QApplication::beep();
#endif
}

} // namespace vivora
