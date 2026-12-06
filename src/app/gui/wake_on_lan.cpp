// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#include "app/gui/wake_on_lan.h"

#include "common/net/wake_on_lan.h"
#include "common/utils/log.h"

#include <QHostAddress>
#include <QNetworkInterface>
#include <QUdpSocket>

namespace vivora::gui {

namespace {

bool looks_virtual(const QNetworkInterface& nic) {
    static const char* const kMarkers[] = {
        "vethernet", "hyper-v", "virtual", "vmware", "vbox", "virtualbox",
        "wsl", "docker", "veth", "virbr", "br-", "tap", "tun", "wireguard",
        "zerotier", "tailscale", "loopback", "bluetooth",
    };
    const QString name = (nic.name() + ' ' + nic.humanReadableName()).toLower();
    for (const char* m : kMarkers)
        if (name.contains(QLatin1String(m))) return true;
    return false;
}

} // namespace

WakeInfo collectWakeInfo() {
    WakeInfo info;
    for (const QNetworkInterface& nic : QNetworkInterface::allInterfaces()) {
        const auto flags = nic.flags();
        if (flags.testFlag(QNetworkInterface::IsLoopBack)) continue;
        const auto type = nic.type();
        if (type != QNetworkInterface::Ethernet && type != QNetworkInterface::Wifi) continue;
        if (looks_virtual(nic)) continue;

        const QString mac = nic.hardwareAddress().toLower();
        uint8_t raw[6];
        if (!net::parse_mac(mac.toStdString(), raw)) continue;
        // Locally administered MACs (bit 1 of the first octet) are Wi-Fi
        // Direct adapters, randomised Wi-Fi MACs and VM NICs.  Firmware wakes
        // on the burned-in, globally unique address, never on these, but the
        // LAN such an adapter is on still counts for the broadcasts below.
        // A wired NIC that is unplugged right now is still the one the BIOS
        // listens on while the machine sleeps, so keep its MAC.  Broadcast
        // addresses only come from adapters that are up on a LAN.
        if (!(raw[0] & 0x02) && !info.macs.contains(mac)) info.macs << mac;

        if (!flags.testFlag(QNetworkInterface::IsUp)
            || !flags.testFlag(QNetworkInterface::IsRunning)) continue;
        for (const QNetworkAddressEntry& e : nic.addressEntries()) {
            if (e.ip().protocol() != QAbstractSocket::IPv4Protocol) continue;
            const QHostAddress b = e.broadcast();
            if (b.isNull()) continue;
            const QString s = b.toString();
            if (!info.broadcasts.contains(s)) info.broadcasts << s;
        }
    }
    return info;
}

int sendWakePackets(const QStringList& macs, const QStringList& broadcasts) {
    QUdpSocket sock;
    QList<QHostAddress> dests;
    for (const QString& b : broadcasts) {
        const QHostAddress a(b);
        if (!a.isNull() && a.protocol() == QAbstractSocket::IPv4Protocol) dests << a;
    }
    dests << QHostAddress(QHostAddress::Broadcast);

    int sent = 0;
    for (int round = 0; round < 3; ++round) {
        for (const QString& m : macs) {
            uint8_t mac[6];
            if (!net::parse_mac(m.toStdString(), mac)) continue;
            const auto pkt = net::wol_magic_packet(mac);
            const QByteArray bytes(reinterpret_cast<const char*>(pkt.data()),
                                   static_cast<int>(pkt.size()));
            for (const QHostAddress& d : dests)
                if (sock.writeDatagram(bytes, d, net::WOL_PORT) == bytes.size()) ++sent;
        }
    }
    log::info("WakeOnLan", "Sent %d magic packet(s) for %lld MAC(s) to %lld address(es)",
              sent, static_cast<long long>(macs.size()),
              static_cast<long long>(dests.size()));
    return sent;
}

} // namespace vivora::gui
