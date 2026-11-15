// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#pragma once

namespace vivora::crash_tags {

// Facts a crash report should carry (VIV-155): which GPU and which encoder or
// decoder were in use.  Host and client code records them here without knowing
// whether crash reporting exists, is switched on, or is even compiled in; the
// app installs a sink when reporting starts and every value recorded so far is
// replayed into it.
//
// Only ever pass hardware and backend names here.  Never a peer code, an
// address, a key, a file name or anything a user typed: whatever goes in here
// leaves the machine in a crash report.
void set(const char* key, const char* value);

using Sink = void (*)(const char* key, const char* value);
// nullptr detaches the sink; recorded values are kept for the next one.
void set_sink(Sink sink);

} // namespace vivora::crash_tags
