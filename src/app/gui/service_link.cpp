// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#include "app/gui/service_link.h"

#include "common/utils/log.h"

#include <QDir>

#if defined(VIVORA_WINDOWS)
#  include <windows.h>
#  include <aclapi.h>
#endif

namespace vivora::gui {

namespace {
constexpr const char* TAG = "ServiceLink";
constexpr int kRetryMs = 2000;

QString pipe_name() {
#if defined(VIVORA_WINDOWS)
    DWORD session = 0;
    ProcessIdToSessionId(GetCurrentProcessId(), &session);
    // Must match win::AgentLink::pipe_name().
    return QStringLiteral("vivora-agent-%1").arg(session);
#else
    return {};
#endif
}
} // namespace

ServiceLink::ServiceLink(QObject* parent) : QObject(parent) {
    retry_.setInterval(kRetryMs);
    connect(&retry_, &QTimer::timeout, this, &ServiceLink::tryConnect);
    connect(&sock_, &QLocalSocket::connected, this, &ServiceLink::onConnected);
    connect(&sock_, &QLocalSocket::readyRead, this, &ServiceLink::onReadyRead);
    connect(&sock_, &QLocalSocket::disconnected, this, &ServiceLink::onDisconnected);
    connect(&sock_, &QLocalSocket::errorOccurred, this, [this](QLocalSocket::LocalSocketError) {
        if (sock_.state() == QLocalSocket::UnconnectedState) onDisconnected();
    });
}

void ServiceLink::start() {
#if defined(VIVORA_WINDOWS)
    retry_.start();
    tryConnect();
#endif
}

void ServiceLink::tryConnect() {
    if (sock_.state() != QLocalSocket::UnconnectedState) return;
    sock_.connectToServer(pipe_name());
}

bool ServiceLink::serverIsService() const {
#if defined(VIVORA_WINDOWS)
    // The pipe's owner says who created it.  Only SYSTEM (or an elevated
    // administrator, who could replace the service anyway) can create an
    // object owned by SYSTEM or Administrators; a program the user runs
    // cannot.  The server's image path would say more, but a user cannot
    // query a SYSTEM process -- the first try at this refused the real
    // service every time.
    PSID owner = nullptr;
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (GetSecurityInfo(reinterpret_cast<HANDLE>(sock_.socketDescriptor()), SE_KERNEL_OBJECT,
                        OWNER_SECURITY_INFORMATION, &owner, nullptr, nullptr, nullptr,
                        &sd) != ERROR_SUCCESS)
        return false;
    const bool ok = owner && (IsWellKnownSid(owner, WinLocalSystemSid)
                              || IsWellKnownSid(owner, WinBuiltinAdministratorsSid));
    LocalFree(sd);
    return ok;
#else
    return false;
#endif
}

void ServiceLink::onConnected() {
    if (!serverIsService()) {
        if (!warned_) {
            log::warn(TAG, "The service pipe is held by another program; not using it");
            warned_ = true;
        }
        sock_.abort();
        return;
    }
    warned_   = false;
    verified_ = true;
    dec_      = svclink::Decoder();
    log::info(TAG, "Connected to the Vivora service");
    emit connectedChanged();
}

void ServiceLink::onDisconnected() {
    if (!verified_) return;
    verified_ = false;
    log::info(TAG, "Disconnected from the Vivora service");
    emit connectedChanged();
    if (viewers_ != 0) {
        viewers_ = 0;
        emit viewersChanged();
    }
}

void ServiceLink::onReadyRead() {
    const QByteArray data = sock_.readAll();
    if (!verified_) return;
    dec_.feed(reinterpret_cast<const uint8_t*>(data.constData()), static_cast<size_t>(data.size()));
    svclink::Msg m;
    while (dec_.next(m)) {
        switch (m.type) {
        case svclink::MsgType::ChatIn:
            if (onChat) onChat(QString::fromStdString(m.from), QString::fromStdString(m.text));
            break;
        case svclink::MsgType::FileEvent: {
            if (!onFileEvent || m.ev_type > protocol::FileTransferEngine::Event::Cancelled) break;
            host::HostFileEvent he;
            he.client_key  = m.client_key;
            he.from        = std::move(m.from);
            he.ev.type     = static_cast<protocol::FileTransferEngine::Event::Type>(m.ev_type);
            he.ev.id       = m.id;
            he.ev.incoming = m.incoming != 0;
            he.ev.name     = std::move(m.name);
            he.ev.size     = m.size;
            he.ev.done     = m.done;
            he.ev.path     = std::move(m.path);
            he.ev.error    = std::move(m.error);
            onFileEvent(he);
            break;
        }
        case svclink::MsgType::ApprovalAsk:
            if (onApprovalAsk) onApprovalAsk(m);
            break;
        case svclink::MsgType::ApprovalWithdrawn:
            if (onApprovalWithdrawn) onApprovalWithdrawn(m.client_key);
            break;
        case svclink::MsgType::Viewers:
            if (static_cast<int>(m.count) != viewers_) {
                viewers_ = static_cast<int>(m.count);
                emit viewersChanged();
            }
            break;
        default:
            break;
        }
    }
    if (dec_.bad()) {
        log::warn(TAG, "Malformed message from the service; reconnecting");
        sock_.abort();
    }
}

bool ServiceLink::send(const svclink::Msg& m) {
    if (!verified_) return false;
    const auto frame = svclink::encode(m);
    return sock_.write(reinterpret_cast<const char*>(frame.data()),
                       static_cast<qint64>(frame.size())) == static_cast<qint64>(frame.size());
}

bool ServiceLink::sendChat(const QString& text) {
    svclink::Msg m;
    m.type = svclink::MsgType::ChatOut;
    m.text = text.toStdString();
    return send(m);
}

bool ServiceLink::sendFile(const QString& path) {
    svclink::Msg m;
    m.type = svclink::MsgType::FileSend;
    m.path = QDir::toNativeSeparators(path).toStdString();
    return send(m);
}

bool ServiceLink::sendApprovalReply(uint64_t client_key, bool accept, uint32_t grants) {
    svclink::Msg m;
    m.type       = svclink::MsgType::ApprovalReply;
    m.client_key = client_key;
    m.incoming   = accept ? 1 : 0;
    m.count      = grants;
    return send(m);
}

bool ServiceLink::cancelFile(uint64_t client_key, uint32_t id, bool incoming) {
    svclink::Msg m;
    m.type       = svclink::MsgType::FileCancel;
    m.client_key = client_key;
    m.id         = id;
    m.incoming   = incoming ? 1 : 0;
    return send(m);
}

} // namespace vivora::gui
