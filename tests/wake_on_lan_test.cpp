// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

// Wake-on-LAN magic packet + MAC parsing (VIV-153).

#include "common/net/wake_on_lan.h"

#include <cstdio>

using namespace vivora::net;

static int g_fail = 0;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #c); ++g_fail; } } while (0)

int main() {
    uint8_t mac[6];
    CHECK(parse_mac("aa:bb:cc:dd:ee:0f", mac));
    CHECK(mac[0] == 0xAA && mac[5] == 0x0F);
    CHECK(parse_mac("AA-BB-CC-DD-EE-0F", mac));
    CHECK(mac[4] == 0xEE);
    CHECK(!parse_mac("aa:bb-cc:dd:ee:0f", mac));     // mixed separators
    CHECK(!parse_mac("aa:bb:cc:dd:ee", mac));        // short
    CHECK(!parse_mac("aa:bb:cc:dd:ee:0g", mac));     // bad hex
    CHECK(!parse_mac("00:00:00:00:00:00", mac));
    CHECK(!parse_mac("ff:ff:ff:ff:ff:ff", mac));

    CHECK(parse_mac("01:23:45:67:89:ab", mac));
    const auto p = wol_magic_packet(mac);
    CHECK(p.size() == WOL_PACKET_SIZE);
    for (int i = 0; i < 6; ++i) CHECK(p[i] == 0xFF);
    for (int rep = 0; rep < 16; ++rep)
        for (int i = 0; i < 6; ++i) CHECK(p[6 + rep * 6 + i] == mac[i]);

    if (g_fail) { std::printf("%d check(s) failed\n", g_fail); return 1; }
    std::printf("wake_on_lan_test: all passed\n");
    return 0;
}
