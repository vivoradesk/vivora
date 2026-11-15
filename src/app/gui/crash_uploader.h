// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#pragma once

#include <QByteArray>
#include <QString>
#include <QThread>
#include <QUrl>

#include <condition_variable>
#include <memory>
#include <mutex>

class QObject;

namespace vivora::gui {

// Sends crash-report envelopes to a Sentry-compatible endpoint over Qt Network
// (VIV-155).  This is the transport sentry-native is given instead of its own
// WinHTTP/libcurl ones: one code path on every OS, Qt's TLS and proxy
// settings, and no libcurl for the Linux AppImage to carry.
//
// Uploads run on a private thread, so enqueue() is safe from any thread and
// never blocks.  An upload that fails for a reason worth retrying (no network,
// a 5xx, rate limiting) is parked in `outbox_dir` and retried on the next
// start; anything else is dropped.  A QCoreApplication must exist.
class CrashUploader {
public:
    // Parses a Sentry DSN (scheme://public_key@host[:port][/prefix]/project).
    // Returns nullptr and sets *error when it is not one.
    static std::unique_ptr<CrashUploader> create(const QString& dsn,
                                                 const QString& outbox_dir,
                                                 QString* error);
    ~CrashUploader();

    CrashUploader(const CrashUploader&) = delete;
    CrashUploader& operator=(const CrashUploader&) = delete;

    void enqueue(QByteArray envelope);
    // Re-sends whatever an earlier run parked in the outbox.
    void retry_outbox();
    // Blocks until nothing is in flight or `timeout_ms` passes; true if idle.
    bool wait_idle(int timeout_ms);

    QUrl endpoint() const { return endpoint_; }

private:
    CrashUploader() = default;
    void post(QByteArray envelope);   // runs on thread_
    void park(const QByteArray& envelope);
    void finished_one();

    QUrl       endpoint_;
    QByteArray auth_header_;
    QString    outbox_dir_;
    QThread    thread_;
    QObject*   worker_ = nullptr;     // lives on thread_, owns the QNAM

    std::mutex              mu_;
    std::condition_variable idle_cv_;
    int                     in_flight_ = 0;
};

} // namespace vivora::gui
