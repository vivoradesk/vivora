// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#pragma once

namespace vivora {

// Short "new message" sound for the chat (VIV-153), using the system's own
// sound so it matches the rest of the desktop:
//   Windows  the "Instant Message Notification" sound event
//   macOS    /System/Library/Sounds/Pop.aiff
//   Linux    the freedesktop "message-new-instant" sound (canberra, then
//            paplay/pw-play), else the bell
// Asynchronous; never blocks the caller.  Calls closer together than a
// second are dropped, so a burst of messages makes one sound.
//
// with_tray_balloon: the caller is also showing a tray notification.  The
// Windows tray balloon already plays the notification sound, so the chat
// sound is skipped there to avoid two.
void play_chat_sound(bool with_tray_balloon = false);

} // namespace vivora
