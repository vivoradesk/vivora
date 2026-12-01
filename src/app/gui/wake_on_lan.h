// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#pragma once

#include <QStringList>

namespace vivora::gui {

// Wake-on-LAN through the device mesh (VIV-153), the Qt side.

// What this machine can be woken by: the MACs of its physical Ethernet and
// Wi-Fi adapters (lower-case, colon-separated), and the IPv4 broadcast
// addresses of the LANs it is on.  Virtual adapters (Hyper-V, WSL, VMware,
// VirtualBox, Docker, VPN tunnels) are skipped: nothing wakes through them.
struct WakeInfo {
    QStringList macs;
    QStringList broadcasts;
};
WakeInfo collectWakeInfo();

// Broadcast a magic packet for every MAC to every given broadcast address
// and to 255.255.255.255, on UDP port 9, three times.  Returns the number of
// datagrams that left the socket.
int sendWakePackets(const QStringList& macs, const QStringList& broadcasts);

} // namespace vivora::gui
