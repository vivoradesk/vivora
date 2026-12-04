// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#include "app/gui/host_worker.h"

#include "host/input/input_injector.h"

#include "app/host_loop.h"
#include "common/utils/log.h"

#ifdef VIVORA_WINDOWS
#include "app/windows_host_platform.h"
#endif
#ifdef VIVORA_MACOS
#include "app/mac_host_platform.h"
#endif
#ifdef VIVORA_LINUX
#include "app/linux_host_platform.h"
#include "host/capture/pipewire_capture.h"
#endif

namespace vivora::gui {

HostWorker::HostWorker(QObject* parent) : QObject(parent) {
    // The worker QObject lives on the GUI thread; the platform + loop run
    // on the QThread we manage ourselves.  We don't moveToThread the
    // worker itself because we want signals emitted from the worker
    // thread to cross to the GUI thread via queued connections.
}

HostWorker::~HostWorker() {
    stop();
}

void HostWorker::start(const HostWorkerConfig& cfg) {
    if (running_.exchange(true, std::memory_order_acq_rel)) {
        log::warn("HostWorker", "start() called while already running");
        return;
    }
    cfg_ = cfg;
    stop_flag_.store(false, std::memory_order_relaxed);
    client_count_.store(0, std::memory_order_relaxed);
    state_.store(0, std::memory_order_relaxed);

    // Build a fresh QThread for each session — keeping a long-lived
    // thread that switches between sessions creates ordering hazards
    // around platform_ lifetime.  Cost of thread create/destroy is in
    // single-digit ms which is irrelevant compared to encoder init.
    //
    // A thread that ended on its own (init failure) never went through
    // stop(), so its connections are still here; drop them or the next
    // session would run runOnWorkerThread twice (VIV-189).
    thread_.disconnect();
    QObject::connect(&thread_, &QThread::started, this, [this] {
        runOnWorkerThread();
        // QThread's default run() enters exec() after `started`, so the
        // thread does not end when the host loop does.  A worker whose init
        // failed then sat in that event loop forever: `finished` never fired,
        // running_ stayed true, and every later Start sharing was ignored as
        // "already running" (VIV-189).  quit() before exec() makes exec()
        // return at once.
        thread_.quit();
    }, Qt::DirectConnection);
    QObject::connect(&thread_, &QThread::finished, this, [this] {
        running_.store(false, std::memory_order_release);
        emit stopped();
    });
    thread_.start();
}

void HostWorker::stop() {
    if (!running_.load(std::memory_order_acquire)) return;
    stop_flag_.store(true, std::memory_order_release);
    thread_.quit();        // ends the thread's exec() once the loop returns
    thread_.wait();        // blocks until runOnWorkerThread returns.
    // Drop the QThread::started/finished connections so a subsequent
    // start() can re-bind cleanly.
    thread_.disconnect();
}

void HostWorker::runOnWorkerThread() {
    // Build the platform here so all D3D11/DXGI/encoder objects are
    // created and destroyed on the same thread that drives the loop.
#ifdef VIVORA_WINDOWS
    auto* p = new WindowsHostPlatform();
    if (!p->init(cfg_.manual_bitrate_bps, cfg_.encoder_kind, cfg_.codec,
                 cfg_.host_fps, cfg_.display_index)) {
        delete p;
        emit initFailed("Windows host platform init failed (DXGI/encoder unavailable)");
        return;
    }
    platform_.reset(p);
#endif
#ifdef VIVORA_MACOS
    auto* p = new MacHostPlatform();
    if (!p->init(cfg_.display_index, cfg_.manual_bitrate_bps, cfg_.codec,
                 cfg_.host_fps)) {
        // VIV-111: carry the platform's real reason (e.g. missing Screen
        // Recording grant) instead of a generic string.
        QString reason = QString::fromStdString(p->init_error());
        delete p;
        emit initFailed(reason.isEmpty()
            ? QStringLiteral("macOS host platform init failed")
            : reason);
        return;
    }
    platform_.reset(p);
#endif
#ifdef VIVORA_LINUX
    // libpipewire is resolved at runtime (VIV-126), so a machine without it
    // still runs -- it just cannot capture a screen.  Say which package to
    // install rather than letting the portal flow fail generically below.
    if (const std::string why = vivora::host::PipeWireCapture::unavailable_reason();
        !why.empty()) {
        emit initFailed(QString::fromStdString(why));
        return;
    }
    auto* p = new LinuxHostPlatform();
    if (!p->init(cfg_.manual_bitrate_bps, cfg_.codec, cfg_.encoder_kind,
                 cfg_.host_fps)) {
        delete p;
        emit initFailed("Linux host platform init failed");
        return;
    }
    platform_.reset(p);
#endif

    // Video is about to work; input may not.  Say so before the first viewer
    // connects and reports "the mouse does nothing".
    if (const std::string why = vivora::host::InputInjector::unavailable_reason();
        !why.empty()) {
        emit initWarning(QString::fromStdString(why));
    }

    vivora::HostLoopConfig lcfg;
    lcfg.port               = cfg_.port;
    lcfg.manual_bitrate_bps = cfg_.manual_bitrate_bps;
    lcfg.encoder_kind       = cfg_.encoder_kind;
    lcfg.codec              = cfg_.codec;
    lcfg.stun_server        = cfg_.stun_server.empty()        ? nullptr : cfg_.stun_server.c_str();
    lcfg.rendezvous_server  = cfg_.rendezvous_server.empty()  ? nullptr : cfg_.rendezvous_server.c_str();
    lcfg.relay_server       = cfg_.relay_server.empty()       ? nullptr : cfg_.relay_server.c_str();
    lcfg.relay_session_hex  = cfg_.relay_session_hex.empty()  ? nullptr : cfg_.relay_session_hex.c_str();
    lcfg.license_file       = cfg_.license_file.empty()       ? nullptr : cfg_.license_file.c_str();
    lcfg.stop_flag          = &stop_flag_;
    lcfg.client_count_out   = &client_count_;
    lcfg.state_out          = &state_;
    lcfg.max_fps            = cfg_.host_fps;   // VIV-67 framerate cap
    lcfg.idle_timeout_min   = cfg_.idle_timeout_min;
    lcfg.idle_warning_sec   = cfg_.idle_warning_sec;
    lcfg.approval_gate      = cfg_.approval_gate;
    lcfg.clipboard          = cfg_.clipboard;   // VIV-22
    lcfg.chat               = cfg_.chat;        // VIV-153
    lcfg.file_receive_dir   = cfg_.file_receive_dir;   // VIV-39
    lcfg.files              = cfg_.files;
    lcfg.rendezvous_refresh_flag = &rendezvous_refresh_flag_;
    lcfg.access_password_reload_flag = &access_password_reload_flag_;
    // Bounce the idle warning through a queued connection so the toast
    // is raised on the GUI thread.  Lambda capture is fine — the worker
    // thread outlives the run_host_loop call.
    lcfg.on_idle_warning    = [this](int seconds_until_disconnect) {
        // Marshal onto the GUI thread before emitting the signal so
        // the AppController's slot (which raises a QSystemTrayIcon
        // toast) runs in the right Qt thread context.
        QMetaObject::invokeMethod(this, [this, seconds_until_disconnect] {
            emit idleWarning(seconds_until_disconnect);
        }, Qt::QueuedConnection);
    };

    std::string loop_error;
    lcfg.error_out = &loop_error;
    const int rc = vivora::run_host_loop(*platform_, lcfg);
    if (rc == vivora::kHostLoopCaptureLost) {
        // Not a failure to report: capture died mid-share (VIV-192) and
        // the controller restarts sharing once stopped() arrives.
        emit captureLost();
    } else if (rc != 0 && !loop_error.empty()) {
        // The return code used to be dropped on the floor, so a loop that
        // gave up before it ever ran looked exactly like a normal stop.
        emit initFailed(QString::fromStdString(loop_error));
    }

    // Loop exited (stop requested or unrecoverable error).  Tear down
    // the platform on this thread before signalling stopped().
    platform_.reset();
}

} // namespace vivora::gui
