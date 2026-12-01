// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

// LAN candidate ranking (VIV-102): the real NIC must survive the cap even
// on a machine with more virtual adapters than candidate slots.

#include "check.h"
#include "common/net/lan_rank.h"

using namespace vivora::net;

static uint32_t ip(int a, int b, int c, int d) {
    // octet-per-byte, the order the sockets store addresses in
    return static_cast<uint32_t>(a) | (b << 8) | (c << 16) | (static_cast<uint32_t>(d) << 24);
}

int main() {
    CHECK(looks_virtual_interface("vEthernet (WSL (Hyper-V firewall))"));
    CHECK(looks_virtual_interface("VMware Virtual Ethernet Adapter for VMnet8"));
    CHECK(looks_virtual_interface("Microsoft Wi-Fi Direct Virtual Adapter #2"));
    CHECK(looks_virtual_interface("docker0"));
    CHECK(looks_virtual_interface("utun3"));
    CHECK(looks_virtual_interface("virbr0"));
    CHECK(!looks_virtual_interface("Intel(R) Wi-Fi 6E AX211 160MHz"));
    CHECK(!looks_virtual_interface("Realtek PCIe 2.5GbE Family Controller"));
    CHECK(!looks_virtual_interface("eth0"));
    CHECK(!looks_virtual_interface("wlp3s0"));
    CHECK(!looks_virtual_interface("en0"));

    // The VIV-102 machine: four virtual adapters ahead of the real one.
    std::vector<LanAddress> in = {
        {ip(172, 29, 176, 1), false, true},    // WSL
        {ip(172, 16, 0, 123), false, true},    // Hyper-V
        {ip(192, 168, 14, 1), false, true},    // VMware
        {ip(192, 168, 117, 1), false, true},   // VMware
        {ip(192, 168, 3, 40), true, false},    // the real NIC, with a gateway
    };
    auto out = rank_lan_addresses(in, 4);
    CHECK(out.size() == 4);
    CHECK(out[0] == ip(192, 168, 3, 40));
    CHECK(out[1] == ip(172, 29, 176, 1));      // the rest keep adapter order

    // A physical NIC without a gateway still beats a virtual one.
    out = rank_lan_addresses({{ip(10, 0, 0, 1), false, true}, {ip(10, 0, 1, 1), false, false}}, 4);
    CHECK(out[0] == ip(10, 0, 1, 1));
    // Duplicates collapse; the cap holds.
    out = rank_lan_addresses({{ip(1, 2, 3, 4), true, false}, {ip(1, 2, 3, 4), true, false}}, 4);
    CHECK(out.size() == 1);
    CHECK(rank_lan_addresses(in, 2).size() == 2);
    return check_report("lan_rank_test");
}
