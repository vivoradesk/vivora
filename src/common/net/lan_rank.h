// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#pragma once

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <string>
#include <vector>

namespace vivora::net {

// Ranking of a machine's IPv4 addresses for the LAN candidates a host
// advertises through the rendezvous (VIV-102).  Only MAX_LAN_CANDIDATES
// travel, and a Windows box with WSL, Hyper-V, VMware and a hotspot has more
// virtual adapters than that: listed in adapter order they crowded the real
// NIC out entirely, and a same-NAT viewer dialled a WSL switch.
//
// An address scores higher when its interface has a default gateway (the
// one that actually reaches the router) and lower when the interface name
// or description looks like a virtual switch, VPN or container bridge.

inline bool looks_virtual_interface(const std::string& name_or_description) {
    std::string s = name_or_description;
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    static const char* const kWords[] = {
        // Windows adapter descriptions / friendly names
        "hyper-v", "vethernet", "wsl", "vmware", "virtualbox", "vbox", "virtual",
        "loopback", "npcap", "tap-windows", "wintun", "wireguard", "tailscale",
        "zerotier", "hamachi", "openvpn", "wi-fi direct", "hosted network",
        "bluetooth",
    };
    for (const char* w : kWords)
        if (s.find(w) != std::string::npos) return true;
    // POSIX interface name prefixes
    static const char* const kPrefixes[] = {
        "docker", "veth", "br-", "virbr", "vmnet", "vboxnet", "tun", "tap", "utun",
        "wg", "zt", "tailscale", "bridge", "awdl", "llw", "anpi", "lxc", "lxd",
        "cni", "flannel", "podman", "ipsec", "ppp",
    };
    for (const char* p : kPrefixes)
        if (s.rfind(p, 0) == 0) return true;
    return false;
}

struct LanAddress {
    uint32_t ip = 0;            // network byte order, as the sockets use
    bool has_gateway = false;
    bool is_virtual = false;
};

// Best first; adapter order breaks ties, so the result is stable.
inline std::vector<uint32_t> rank_lan_addresses(std::vector<LanAddress> in, size_t max_count) {
    auto score = [](const LanAddress& a) {
        return (a.has_gateway ? 2 : 0) + (a.is_virtual ? 0 : 1);
    };
    std::stable_sort(in.begin(), in.end(),
                     [&](const LanAddress& a, const LanAddress& b) { return score(a) > score(b); });
    std::vector<uint32_t> out;
    for (const auto& a : in) {
        if (out.size() >= max_count) break;
        if (std::find(out.begin(), out.end(), a.ip) == out.end()) out.push_back(a.ip);
    }
    return out;
}

} // namespace vivora::net
