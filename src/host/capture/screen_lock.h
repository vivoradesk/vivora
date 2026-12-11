// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#pragma once

#ifdef VIVORA_LINUX

namespace vivora::host {

// True while the desktop's lock screen is up.  GNOME refuses to start a
// screencast then ("Session creation inhibited"): the portal falls back to
// its permission dialog, which spends the saved restore token and leaves a
// dialog nobody can answer behind the lock.  So a restart after suspend
// waits until this turns false.  Asks the session's screensaver service
// (GNOME's own, then the freedesktop one); false when neither answers.
bool screen_locked();

}  // namespace vivora::host

#endif  // VIVORA_LINUX
