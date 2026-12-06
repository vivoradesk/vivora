// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#include "common/net/wake_on_lan.h"

namespace vivora::net {

namespace {
int hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}
} // namespace

bool parse_mac(const std::string& text, uint8_t out[6]) {
    if (text.size() != 17) return false;
    const char sep = text[2];
    if (sep != ':' && sep != '-') return false;
    bool all_zero = true, all_ff = true;
    for (int i = 0; i < 6; ++i) {
        const size_t p = static_cast<size_t>(i) * 3;
        if (i > 0 && text[p - 1] != sep) return false;
        const int hi = hex_val(text[p]), lo = hex_val(text[p + 1]);
        if (hi < 0 || lo < 0) return false;
        out[i] = static_cast<uint8_t>(hi * 16 + lo);
        all_zero = all_zero && out[i] == 0x00;
        all_ff   = all_ff   && out[i] == 0xFF;
    }
    return !all_zero && !all_ff;
}

std::vector<uint8_t> wol_magic_packet(const uint8_t mac[6]) {
    std::vector<uint8_t> p(WOL_PACKET_SIZE, 0xFF);
    for (size_t rep = 0; rep < 16; ++rep)
        for (size_t i = 0; i < 6; ++i) p[6 + rep * 6 + i] = mac[i];
    return p;
}

} // namespace vivora::net
