// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#include "app/gui/crash_uploader.h"

#include "common/utils/log.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QObject>
#include <QUuid>

#include <chrono>

namespace vivora::gui {

namespace {
constexpr const char* TAG = "CRASH";
// A run that keeps crashing while offline must not fill the disk.
constexpr int kMaxParked = 5;
constexpr int kTransferTimeoutMs = 30000;
} // namespace

std::unique_ptr<CrashUploader> CrashUploader::create(const QString& dsn,
                                                     const QString& outbox_dir,
                                                     QString* error) {
    const QUrl u(dsn.trimmed(), QUrl::StrictMode);
    const QString scheme = u.scheme().toLower();
    QString path = u.path();
    while (path.endsWith('/')) path.chop(1);
    const int slash = path.lastIndexOf('/');
    const QString project = slash >= 0 ? path.mid(slash + 1) : QString();
    const QString prefix  = slash >= 0 ? path.left(slash) : QString();
    if (!u.isValid() || (scheme != "https" && scheme != "http") || u.host().isEmpty()
        || u.userName().isEmpty() || project.isEmpty()) {
        if (error) *error = "not a valid crash-report DSN";
        return nullptr;
    }

    std::unique_ptr<CrashUploader> up(new CrashUploader());
    QUrl ep;
    ep.setScheme(scheme);
    ep.setHost(u.host());
    if (u.port() > 0) ep.setPort(u.port());
    ep.setPath(prefix + "/api/" + project + "/envelope/");
    up->endpoint_ = ep;
    up->auth_header_ = QByteArray("Sentry sentry_version=7, sentry_client=vivora/")
                     + VIVORA_VERSION + ", sentry_key=" + u.userName().toUtf8();
    up->outbox_dir_ = outbox_dir;

    up->worker_ = new QObject();
    up->worker_->moveToThread(&up->thread_);
    QObject::connect(&up->thread_, &QThread::finished, up->worker_, &QObject::deleteLater);
    up->thread_.setObjectName("CrashUploader");
    up->thread_.start();
    return up;
}

CrashUploader::~CrashUploader() {
    thread_.quit();
    thread_.wait();
}

void CrashUploader::enqueue(QByteArray envelope) {
    {
        std::lock_guard<std::mutex> lk(mu_);
        ++in_flight_;
    }
    QMetaObject::invokeMethod(worker_, [this, env = std::move(envelope)]() mutable {
        post(std::move(env));
    }, Qt::QueuedConnection);
}

void CrashUploader::post(QByteArray envelope) {
    // The QNAM has to be created on this thread; it lives as long as worker_.
    auto* nam = worker_->findChild<QNetworkAccessManager*>();
    if (!nam) {
        nam = new QNetworkAccessManager(worker_);
        // A crash report is never worth a cookie jar or a cache entry.
        nam->setCookieJar(nullptr);
    }
    QNetworkRequest req(endpoint_);
    req.setHeader(QNetworkRequest::ContentTypeHeader, "application/x-sentry-envelope");
    req.setHeader(QNetworkRequest::UserAgentHeader, QByteArray("vivora/") + VIVORA_VERSION);
    req.setRawHeader("X-Sentry-Auth", auth_header_);
    // Qt would otherwise send the system locale (Accept-Language: ru-UA,
    // en, ...), which says something about the user and nothing about the
    // crash.
    req.setRawHeader("Accept-Language", "en");
    req.setTransferTimeout(kTransferTimeoutMs);
    req.setAttribute(QNetworkRequest::CookieSaveControlAttribute, QNetworkRequest::Manual);
    req.setAttribute(QNetworkRequest::CookieLoadControlAttribute, QNetworkRequest::Manual);

    QNetworkReply* reply = nam->post(req, envelope);
    QObject::connect(reply, &QNetworkReply::finished, worker_,
                     [this, reply, env = std::move(envelope)] {
        const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        if (reply->error() == QNetworkReply::NoError && status >= 200 && status < 300) {
            log::info(TAG, "crash report sent (%lld bytes)", static_cast<long long>(env.size()));
        } else if (status == 0 || status == 429 || status >= 500) {
            // Offline, timed out, rate limited or a server fault: try again
            // next launch.
            log::warn(TAG, "crash report upload failed (HTTP %d, %s); kept for the next start",
                      status, reply->errorString().toUtf8().constData());
            park(env);
        } else {
            // 4xx: the endpoint refused this report (bad key, too large).
            // Retrying would only get the same answer.
            log::warn(TAG, "crash report rejected (HTTP %d); dropped", status);
        }
        reply->deleteLater();
        finished_one();
    });
}

void CrashUploader::park(const QByteArray& envelope) {
    if (outbox_dir_.isEmpty() || !QDir().mkpath(outbox_dir_)) return;
    QDir dir(outbox_dir_);
    QFileInfoList parked = dir.entryInfoList({"*.envelope"}, QDir::Files, QDir::Time);
    while (parked.size() >= kMaxParked) {          // newest first: drop the oldest
        QFile::remove(parked.takeLast().absoluteFilePath());
    }
    QFile f(dir.filePath(QUuid::createUuid().toString(QUuid::WithoutBraces) + ".envelope"));
    if (f.open(QIODevice::WriteOnly)) f.write(envelope);
}

void CrashUploader::retry_outbox() {
    if (outbox_dir_.isEmpty()) return;
    QDir dir(outbox_dir_);
    for (const QFileInfo& fi : dir.entryInfoList({"*.envelope"}, QDir::Files)) {
        QFile f(fi.absoluteFilePath());
        if (!f.open(QIODevice::ReadOnly)) continue;
        QByteArray env = f.readAll();
        f.close();
        // Removed before sending: a failure parks it again under a new name.
        QFile::remove(fi.absoluteFilePath());
        if (!env.isEmpty()) enqueue(std::move(env));
    }
}

void CrashUploader::finished_one() {
    std::lock_guard<std::mutex> lk(mu_);
    if (--in_flight_ <= 0) {
        in_flight_ = 0;
        idle_cv_.notify_all();
    }
}

bool CrashUploader::wait_idle(int timeout_ms) {
    std::unique_lock<std::mutex> lk(mu_);
    return idle_cv_.wait_for(lk, std::chrono::milliseconds(timeout_ms),
                             [this] { return in_flight_ == 0; });
}

} // namespace vivora::gui
