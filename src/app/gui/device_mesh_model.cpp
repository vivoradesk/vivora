// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#include "app/gui/device_mesh_model.h"

#include "app/gui/cloud_client.h"
#include "common/utils/log.h"

#include <QDateTime>
#include <QJsonObject>

namespace vivora::gui {

DeviceMeshModel::DeviceMeshModel(QObject* parent) : QAbstractListModel(parent) {}

int DeviceMeshModel::rowCount(const QModelIndex& parent) const {
    if (parent.isValid()) return 0;
    return static_cast<int>(devices_.size());
}

QVariant DeviceMeshModel::data(const QModelIndex& index, int role) const {
    if (index.row() < 0 || index.row() >= devices_.size()) return {};
    const Device& d = devices_[index.row()];
    switch (role) {
        case DevIdRole:    return d.devId;
        case DevNameRole:  return d.name;
        case OsRole:       return d.os;
        case OnlineRole:   return d.online;
        case CurrentRole:  return d.current;
        case WarnedRole:   return d.warned;
        case SeenRole:     return d.seen;
        case PeerCodeRole: return d.peerCode;
        // No backend "host" field — surface the peer code (the Settings table
        // shows this instead of a fake IP).
        case HostRole:     return d.peerCode;
        case PubkeyRole:   return d.pubkey;
        case WakeableRole: return d.wakeable;
        case WakeHintRole: return wakeHint(d);
        case WakingRole:   return waking_.contains(d.devId);
        case RelayOnlyRole: return d.peerCode.isEmpty() && d.pubkey.isEmpty();
        default:           return {};
    }
}

QHash<int, QByteArray> DeviceMeshModel::roleNames() const {
    return {
        {DevIdRole,    "devId"},
        {DevNameRole,  "devName"},
        {OsRole,       "os"},
        {OnlineRole,   "online"},
        {CurrentRole,  "current"},
        {WarnedRole,   "warned"},
        {SeenRole,     "seen"},
        {PeerCodeRole, "peerCode"},
        {HostRole,     "host"},
        {PubkeyRole,   "pubkey"},
        {WakeableRole, "wakeable"},
        {WakeHintRole, "wakeHint"},
        {WakingRole,   "waking"},
        {RelayOnlyRole, "relayOnly"},
    };
}

QVariantMap DeviceMeshModel::get(int row) const {
    QVariantMap m;
    if (row < 0 || row >= devices_.size()) return m;
    const Device& d = devices_[row];
    m["devId"]    = d.devId;
    m["devName"]  = d.name;
    m["os"]       = d.os;
    m["online"]   = d.online;
    m["current"]  = d.current;
    m["warned"]   = d.warned;
    m["seen"]     = d.seen;
    m["peerCode"] = d.peerCode;
    m["host"]     = d.peerCode;
    m["pubkey"]   = d.pubkey;
    m["wakeable"] = d.wakeable;
    m["wakeHint"] = wakeHint(d);
    m["waking"]   = waking_.contains(d.devId);
    m["relayOnly"] = d.peerCode.isEmpty() && d.pubkey.isEmpty();
    return m;
}

bool DeviceMeshModel::containsActivePubkey(const QString& pubkeyHex) const {
    if (pubkeyHex.isEmpty()) return false;
    for (const Device& d : devices_) {
        if (d.warned) continue;                       // key_changed → not trusted
        if (d.pubkey.compare(pubkeyHex, Qt::CaseInsensitive) == 0)
            return true;
    }
    return false;
}

bool DeviceMeshModel::containsCurrent() const {
    for (const Device& d : devices_)
        if (d.current) return true;
    return false;
}

int DeviceMeshModel::indexOfId(const QString& deviceId) const {
    for (int i = 0; i < devices_.size(); ++i)
        if (devices_[i].devId == deviceId) return i;
    return -1;
}

// Humanise last_seen into "now" / "12m ago" / "3h ago" / "2d ago".  Accepts a
// unix-seconds number or an ISO-8601 string; returns "" if neither parses.
QString DeviceMeshModel::humanizeSeen(const QJsonValue& lastSeen) {
    qint64 secs = 0;
    if (lastSeen.isDouble()) {
        secs = static_cast<qint64>(lastSeen.toDouble());
    } else if (lastSeen.isString()) {
        const QString s = lastSeen.toString();
        QDateTime dt = QDateTime::fromString(s, Qt::ISODate);
        if (!dt.isValid()) dt = QDateTime::fromString(s, Qt::ISODateWithMs);
        if (!dt.isValid()) return {};
        secs = dt.toSecsSinceEpoch();
    } else {
        return {};
    }
    const qint64 delta = QDateTime::currentSecsSinceEpoch() - secs;
    if (delta < 0)       return "now";
    if (delta < 60)      return "now";
    if (delta < 3600)    return QString("%1m ago").arg(delta / 60);
    if (delta < 86400)   return QString("%1h ago").arg(delta / 3600);
    return QString("%1d ago").arg(delta / 86400);
}

void DeviceMeshModel::setDevices(const QJsonArray& devices) {
    QVector<Device> fresh;
    fresh.reserve(devices.size());
    for (const QJsonValue& v : devices) {
        const QJsonObject o = v.toObject();
        Device d;
        d.devId    = o.value("device_id").toString();
        d.name     = o.value("name").toString();
        d.os       = o.value("os").toString();
        d.pubkey   = o.value("pubkey").toString();
        d.peerCode = o.value("peer_code").toString();
        d.online   = o.value("online").toBool();
        d.wakeable = o.value("wakeable").toBool();   // VIV-153; absent = false
        for (const QJsonValue& m : o.value("wake_macs").toArray()) d.wakeMacs << m.toString();
        for (const QJsonValue& b : o.value("wake_broadcasts").toArray()) d.wakeBroadcasts << b.toString();
        d.relayOnline = o.value("wake_relay_online").toBool();   // VIV-208
        d.current  = o.value("is_current").toBool();
        d.warned   = o.value("key_changed").toBool();
        d.seen     = d.current ? QStringLiteral("now")
                               : humanizeSeen(o.value("last_seen"));
        fresh.push_back(std::move(d));
    }

    // The list is fetched every heartbeat.  A reset rebuilds every row in
    // QML -- hover, an open menu and a click in progress are lost -- so keep
    // the rows when the same devices come back in the same order and only
    // report the rows that changed.
    bool sameRows = fresh.size() == devices_.size();
    for (int i = 0; sameRows && i < fresh.size(); ++i)
        sameRows = fresh[i].devId == devices_[i].devId;
    if (sameRows) {
        for (int i = 0; i < fresh.size(); ++i) {
            if (fresh[i] == devices_[i]) continue;
            devices_[i] = std::move(fresh[i]);
            emit dataChanged(index(i), index(i));
        }
        return;
    }
    beginResetModel();
    devices_ = std::move(fresh);
    endResetModel();
    emit countChanged();
}

void DeviceMeshModel::clear() {
    if (devices_.isEmpty()) return;
    beginResetModel();
    devices_.clear();
    endResetModel();
    emit countChanged();
}

void DeviceMeshModel::rename(const QString& deviceId, const QString& newName) {
    if (!cloud_) return;
    const int i = indexOfId(deviceId);
    if (i < 0) return;
    const Device& d = devices_[i];
    // Re-register the same identity with the new name — an upsert keyed by
    // device_id.  Passing the row's existing pubkey keeps key_changed false.
    cloud_->registerDevice(deviceId, newName, d.os, d.pubkey, d.peerCode);
    log::info("DeviceMesh", "rename %s -> '%s'",
              deviceId.toUtf8().constData(), newName.toUtf8().constData());
}

void DeviceMeshModel::remove(const QString& deviceId) {
    if (!cloud_) return;
    cloud_->deleteDevice(deviceId);
    log::info("DeviceMesh", "remove %s", deviceId.toUtf8().constData());
}


// ── Wake-on-LAN (VIV-204/206/208) ───────────────────────────────────────────

QStringList DeviceMeshModel::shared(const Device& d) const {
    QStringList out;
    if (d.wakeMacs.isEmpty()) return out;
    for (const QString& b : d.wakeBroadcasts)
        if (localBroadcasts_.contains(b)) out << b;
    return out;
}

QString DeviceMeshModel::wakeHint(const Device& d) const {
    if (d.online || d.current || !d.wakeable) return {};
    if (!shared(d).isEmpty()) return QStringLiteral("Can be woken from this computer.");
    if (d.relayOnline)        return QStringLiteral("Can be woken through another of your devices.");
    return QStringLiteral("Nothing on its network can wake it right now.");
}

DeviceMeshModel::WakeTarget DeviceMeshModel::wakeTarget(const QString& deviceId) const {
    WakeTarget t;
    const int i = indexOfId(deviceId);
    if (i < 0) return t;
    const Device& d = devices_[i];
    t.name = d.name;
    t.macs = d.wakeMacs;
    t.broadcasts = d.wakeBroadcasts;
    t.relayOnline = d.relayOnline;
    t.online = d.online;
    return t;
}

QStringList DeviceMeshModel::sharedNetworks(const QString& deviceId) const {
    const int i = indexOfId(deviceId);
    return i < 0 ? QStringList{} : shared(devices_[i]);
}

void DeviceMeshModel::setLocalBroadcasts(const QStringList& broadcasts) {
    if (broadcasts == localBroadcasts_) return;
    localBroadcasts_ = broadcasts;
    if (!devices_.isEmpty())
        emit dataChanged(index(0), index(static_cast<int>(devices_.size()) - 1), {WakeHintRole});
}

bool DeviceMeshModel::currentRelayOnline() const {
    for (const Device& d : devices_)
        if (d.current) return d.relayOnline;
    return false;
}

void DeviceMeshModel::setWaking(const QString& deviceId, bool waking) {
    if (waking == waking_.contains(deviceId)) return;
    if (waking) waking_.insert(deviceId); else waking_.remove(deviceId);
    const int i = indexOfId(deviceId);
    if (i >= 0) emit dataChanged(index(i), index(i), {WakingRole});
}

} // namespace vivora::gui
