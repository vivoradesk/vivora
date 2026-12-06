// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace vivora::net {

// Wake-on-LAN magic packet (VIV-153): 6 bytes of 0xFF, then the target MAC
// repeated 16 times.  Sent as a UDP broadcast, conventionally to port 9.
constexpr size_t   WOL_PACKET_SIZE = 102;
constexpr uint16_t WOL_PORT        = 9;

// Parse "aa:bb:cc:dd:ee:ff" or "AA-BB-CC-DD-EE-FF".  Rejects anything else,
// including the all-zero and broadcast addresses.
bool parse_mac(const std::string& text, uint8_t out[6]);

std::vector<uint8_t> wol_magic_packet(const uint8_t mac[6]);

} // namespace vivora::net
