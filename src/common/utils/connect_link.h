// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#pragma once

#include <string>

namespace vivora::connect_link {

// The link a host shows as a QR code and a phone opens (VIV-169):
//
//   vivora://connect?code=<peer code>&key=<64 hex chars of the host's key>
//
// The key comes from the host's own screen, so a viewer that scanned it can
// pin it and skip the first-connect trust prompt.  It is only believed when
// it matches the code: the code is derived from the key, so a link whose key
// and code disagree is not trusted (the code alone is still used).
struct Link {
    std::string code;      // lower case, well formed
    std::string key_hex;   // lower case; empty when absent or not matching the code
};

// Reads a scanned or opened text: the link above, or just a peer code
// (surrounding whitespace and letter case don't matter).  False when there
// is no well-formed peer code in it.
bool parse(const std::string& text, Link* out);

// The link for a host: `key_hex` may be empty for a code-only link.
std::string make(const std::string& code, const std::string& key_hex);

} // namespace vivora::connect_link
