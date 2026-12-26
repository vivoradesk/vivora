// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#include "app/view_loop.h"
#if VIVORA_VIEW_QT_PANELS
#include "app/chat_sound.h"
#include "client/render/chat_panel.h"
#include "client/render/file_transfer_panel.h"
#include <QApplication>
#include <QFileDialog>
#include <QStandardPaths>
#endif
#include <algorithm>
#include "common/crypto/host_identity.h"
#include "common/net/socket.h"
#include "common/protocol/cursor_message.h"
#include "common/protocol/stream_info.h"
#include "common/utils/log.h"
#include "common/utils/peer_code.h"
#include "common/utils/thread_priority.h"
#include "common/utils/types.h"
#include "client/net/client_session.h"
#include "client/decode/codec_caps.h"
#include "client/input/touch_input.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>

#include <chrono>
#include <thread>

namespace vivora {

ViewLoopState::ViewLoopState() = default;

ViewLoopState::~ViewLoopState() {
    teardown();
}

double ViewLoopState::rtt_ms() const { return session_.rtt_ms(); }

client::SessionState ViewLoopState::state() const { return session_.state(); }

void ViewLoopState::update_status(const char* text) {
    // Dedup by CONTENT (not literal pointer) so the overlay isn't re-shown /
    // raised every ~16ms tick.  Pointer comparison was fragile — distinct
    // literals can theoretically share storage and, more importantly, it made
    // the dedup state hard to reason about across reconnects.
    if (!text) text = "";
    if (status_shown_ == text) return;   // std::string vs const char* — content compare
    status_shown_ = text;
    log::info("VIEW", "status overlay -> \"%s\"", text);
    if (platform_) platform_->set_status(text);
}

bool ViewLoopState::handle_reconnect_ui() {
    const auto st = session_.state();

    // Resume edge: the reconnect just succeeded.  The host restarted its stream
    // with a fresh keyframe, so the decoder's reference chain is stale — drop it
    // and pull a clean IDR so rendering resumes without artefacts (VIV-54).
    if (prev_state_ == client::SessionState::Reconnecting
        && st == client::SessionState::Connected) {
        log::info("VIEW", "Reconnected — dropping stale refs, requesting IDR");
        got_keyframe_ = false;                                    // legacy path
        decode_needs_idr_.store(true, std::memory_order_release); // threaded path
        session_.reset_video_stream();
        session_.request_idr();
        last_idr_request_ = Clock::now();
        if (platform_) platform_->flush_decoder();
        ltr_.reset();
        ltr_reset_req_.store(true, std::memory_order_release);   // threaded path
        ltr_can_recover_.store(false, std::memory_order_release);
    }
    prev_state_ = st;

    if (st != client::SessionState::Reconnecting) return false;

    // Banner: reuse the VIV-62 status overlay (set_status) rather than invent a
    // new widget.  Cancel affordances already exist — closing the window
    // (pump_events → clean teardown) or the in-stream menu's Disconnect both end
    // the loop, so the banner just points the user at the window control.
    // VIV-118: not a dropout but the switch to small packets; say so, since
    // it is the one hint that this network needs them.
    if (session_.small_packets_switching()) {
        update_status("This network drops large packets (a VPN?). Switching to smaller ones…");
        return true;
    }

    char buf[192];
    const char* who = peer_label_.empty() ? "the host" : peer_label_.c_str();
    std::snprintf(buf, sizeof(buf),
                  "Reconnecting to %s — attempt %d (%ds)…   Close the window to cancel",
                  who, session_.reconnect_attempt(),
                  static_cast<int>(session_.reconnect_seconds()));
    update_status(buf);
    return true;
}

void ViewLoopState::teardown() {
    if (torn_down_) return;
    torn_down_ = true;
#if VIVORA_VIEW_QT_PANELS
    chat_panel_.reset();   // a Qt window: drop it before the platform goes
    file_panel_.reset();   // a Qt window: drop it before the platform goes
    delete file_dialog_;   // its callbacks capture this; parented to the window
    file_dialog_ = nullptr;
#endif
    // Stop the decode thread before the session/platform (and the pipeline it
    // drives) are torn down (VIV-81).
    if (decode_running_.exchange(false)) {
        if (decode_thread_.joinable()) decode_thread_.join();
    }
    session_.stop();
    if (platform_) platform_->shutdown();
}

// Per-frame lifecycle tracing (VIV-82): VIVORA_FTRACE=1 logs recv→submit→
// decode/drop/reject→render + every IDR request, each with the frame seq, to
// pinpoint where frames are lost under loss.  Off by default (very chatty).
#if VIVORA_VIEW_QT_PANELS
void ViewLoopState::open_chat(bool activate) {
    if (!chat_panel_) {
        chat_panel_ = std::make_unique<ChatPanel>();
        chat_panel_->set_peer(QString::fromStdString(peer_label_));
        QObject::connect(chat_panel_.get(), &ChatPanel::sendRequested,
                         [this](const QString& text) {
            if (session_.send_chat(text.toStdString()))
                chat_panel_->add_message(QString(), true, text);
            else
                chat_panel_->add_note("Not connected. The message was not sent.");
        });
    }
    chat_panel_->show_near(platform_ ? platform_->overlay_anchor() : nullptr, activate);
}

void ViewLoopState::pump_chat(client::ClientSession& session) {
    auto msgs = session.take_chat();
    if (msgs.empty()) return;
    // Pop the panel up without taking the keyboard from the stream: the
    // viewer may be mid-typing on the remote machine.
    open_chat(/*activate=*/false);
    for (const auto& m : msgs)
        chat_panel_->add_message(QString::fromStdString(m.from), false,
                                 QString::fromStdString(m.text));
    play_chat_sound();
}

#else
// The phone apps draw their own chat (VIV-153 on mobile): the host's lines go
// to ViewLoopConfig::chat for the UI, and what the phone typed comes back
// through it.  Without a bridge, log so nothing is silently lost.
void ViewLoopState::open_chat(bool) {}

void ViewLoopState::pump_chat(client::ClientSession& session) {
    const auto& chat = cfg_ ? cfg_->chat : nullptr;
    for (auto& m : session.take_chat()) {
        if (chat) chat->push_inbound({std::move(m.from), std::move(m.text)});
        else log::info("VIEW", "Chat from %s (no chat window here): %zu bytes", m.from.c_str(),
                       m.text.size());
    }
    if (chat)
        for (const auto& text : chat->take_outbound())
            if (!session.send_chat(text)) log::warn("VIEW", "chat: not connected, message dropped");
}
#endif

uint8_t ViewLoopState::view_only_state(const client::ClientSession& session) const {
    if (session.view_only_requested()) return VIEW_ONLY_REQUESTED;
    if (!session.host_allows_input())  return VIEW_ONLY_BY_HOST;
    return view_only_.load(std::memory_order_relaxed) ? VIEW_ONLY_LOCAL : VIEW_ONLY_OFF;
}

#if VIVORA_VIEW_QT_PANELS
void ViewLoopState::open_file_panel(bool activate) {
    if (!file_panel_) {
        file_panel_ = std::make_unique<FileTransferPanel>();
        QObject::connect(file_panel_.get(), &FileTransferPanel::cancelRequested,
                         [this](uint32_t id, bool incoming) { session_.cancel_file(id, incoming); });
        QObject::connect(file_panel_.get(), &FileTransferPanel::sendFilesRequested,
                         [this]() { pick_and_send_files(); });
    }
    file_panel_->show_near(platform_ ? platform_->overlay_anchor() : nullptr, activate);
}

#else
void ViewLoopState::open_file_panel(bool) {}
#endif

void ViewLoopState::send_files(const std::vector<std::string>& paths) {
    for (const auto& p : paths) {
        std::string err;
        if (session_.send_file(p, &err) == 0)
            log::warn("VIEW", "Can't send %s: %s", p.c_str(), err.c_str());
        else
            log::info("VIEW", "Sending %s", p.c_str());
    }
    pump_files(session_);   // show the rows right away
}

#if VIVORA_VIEW_QT_PANELS
void ViewLoopState::pick_and_send_files() {
    if (file_dialog_) {   // already open: bring it forward instead of a second one
        file_dialog_->raise();
        file_dialog_->activateWindow();
        return;
    }
    // Non-modal on purpose (see file_dialog_).  On Windows Qt runs a
    // non-modal native dialog on its own thread, so the tick keeps going.
    file_dialog_ = new QFileDialog(platform_ ? platform_->overlay_anchor() : nullptr,
                                   "Send files to the host",
                                   QStandardPaths::writableLocation(
                                       QStandardPaths::DocumentsLocation));
    file_dialog_->setFileMode(QFileDialog::ExistingFiles);
    file_dialog_->setAcceptMode(QFileDialog::AcceptOpen);
    file_dialog_->setWindowModality(Qt::NonModal);
    QObject::connect(file_dialog_, &QFileDialog::filesSelected, file_dialog_,
                     [this](const QStringList& picked) {
        std::vector<std::string> paths;
        for (const QString& f : picked) paths.push_back(f.toStdString());
        if (!paths.empty()) send_files(paths);
    });
    QObject::connect(file_dialog_, &QFileDialog::finished, file_dialog_, [this](int) {
        if (file_dialog_) file_dialog_->deleteLater();
        file_dialog_ = nullptr;
    });
    file_dialog_->show();
}

#else
void ViewLoopState::pick_and_send_files() {}
#endif

void ViewLoopState::pump_files(client::ClientSession& session) {
    // CLI --send-file: queue once the session is up.
    if (!cli_files_sent_ && cfg_ && !cfg_->send_files.empty()
        && session.state() == client::SessionState::Connected) {
        cli_files_sent_ = true;
        send_files(cfg_->send_files);
        return;
    }
    auto events = session.take_file_events();
    if (events.empty()) return;
    for (const auto& e : events) {
        using E = protocol::FileTransferEngine::Event;
        if (e.type == E::Completed || e.type == E::Failed || e.type == E::Cancelled
            || e.type == E::Started) {
            log::info("VIEW", "File %s %s: %s%s%s", e.incoming ? "from host" : "to host",
                      e.name.c_str(),
                      e.type == E::Completed ? "done" : e.type == E::Started ? "started"
                      : e.type == E::Failed ? "failed" : "cancelled",
                      e.path.empty() && e.error.empty() ? "" : " - ",
                      !e.path.empty() ? e.path.c_str() : e.error.c_str());
        }
    }
#if VIVORA_VIEW_QT_PANELS
    // Only the GUI gets a panel; a headless CLI session just logs.
    if (!platform_ || (!platform_->overlay_anchor() && !QApplication::instance())) return;
    if (!file_panel_ || !file_panel_->isVisible()) open_file_panel(/*activate=*/false);
    for (const auto& e : events) file_panel_->on_event(e);
#endif
}

static bool ftrace() {
    static const bool on = [] {
        const char* e = std::getenv("VIVORA_FTRACE");
        return e && e[0] == '1';
    }();
    return on;
}

void ViewLoopState::track_input(const protocol::InputEvent& ev) {
    using protocol::InputEventType;
    if (ev.type == InputEventType::KeyDown) {
        const uint16_t id = protocol::input_key_id(ev);
        if (std::find(held_keys_.begin(), held_keys_.end(), id) == held_keys_.end()
            && held_keys_.size() < protocol::InputEvent::MAX_HELD_KEYS)
            held_keys_.push_back(id);
    } else if (ev.type == InputEventType::KeyUp) {
        const uint16_t id = protocol::input_key_id(ev);
        held_keys_.erase(std::remove(held_keys_.begin(), held_keys_.end(), id), held_keys_.end());
        if (held_keys_.empty() && held_buttons_ == 0) state_tail_ = INPUT_STATE_TAIL;
    } else if (ev.type == InputEventType::MouseButton) {
        const uint8_t bit = protocol::mouse_button_bit(ev.button);
        if (ev.pressed) held_buttons_ |= bit;
        else held_buttons_ &= static_cast<uint8_t>(~bit);
        if (held_keys_.empty() && held_buttons_ == 0) state_tail_ = INPUT_STATE_TAIL;
    }
}

void ViewLoopState::maybe_send_input_state() {
    if (session_.state() != client::SessionState::Connected) return;
    const bool holding = !held_keys_.empty() || held_buttons_ != 0;
    if (!holding && state_tail_ == 0) return;
    const auto now = Clock::now();
    if (std::chrono::duration_cast<std::chrono::milliseconds>(now - last_state_sent_).count()
        < INPUT_STATE_MS)
        return;
    last_state_sent_ = now;
    if (!holding) --state_tail_;
    protocol::InputEvent st;
    st.type = protocol::InputEventType::State;
    st.buttons_held = held_buttons_;
    st.keys_held = held_keys_;
    session_.send_input(st);
}

// Test hook (VIV-97): VIVORA_TEST_LOST_KEYUP=1 presses F24 (a key nothing
// listens to) and "loses" its release: the viewer forgets it holds it but
// never sends the KeyUp.  The host must release it from the next State.
void ViewLoopState::maybe_test_lost_keyup() {
    // "1": lose the key-up.  "2": never release at all (kill the viewer to
    // check the host releases on timeout).
    static const char mode = [] {
        const char* e = std::getenv("VIVORA_TEST_LOST_KEYUP");
        return e ? e[0] : '0';
    }();
    if ((mode != '1' && mode != '2') || test_keyup_stage_ >= 2 || frames_decoded_ == 0) return;
    if (mode == '2' && test_keyup_stage_ == 1) return;
    if (session_.state() != client::SessionState::Connected) return;
    protocol::InputEvent k;
    k.scan_code = 0x76;   // F24, set 1
    k.vk_code = 0x87;     // VK_F24
    const auto now = Clock::now();
    if (test_keyup_stage_ == 0) {
        k.type = protocol::InputEventType::KeyDown;
        track_input(k);
        session_.send_input(k);
        test_keyup_at_ = now;
        test_keyup_stage_ = 1;
        log::info("VIEW", "VIVORA_TEST_LOST_KEYUP: F24 down sent");
    } else if (std::chrono::duration_cast<std::chrono::milliseconds>(now - test_keyup_at_).count() > 1500) {
        k.type = protocol::InputEventType::KeyUp;
        track_input(k);   // released here, but the KeyUp is "lost"
        test_keyup_stage_ = 2;
        log::info("VIEW", "VIVORA_TEST_LOST_KEYUP: F24 up NOT sent (simulated loss)");
    }
}

void ViewLoopState::send_user_input(const protocol::InputEvent& ev) {
    if (view_only_.load(std::memory_order_relaxed)) return;
    if (ev.type == protocol::InputEventType::Text) {
        // VIV-161: characters go as characters to a host that can type
        // them; an older host (or a Linux one) gets the US-layout key
        // presses that type them, which is the best it can do.
        if (session_.host_features() & protocol::HOST_FEATURE_TEXT_INPUT) {
            for (const auto& piece : protocol::split_text(ev.text)) {
                protocol::InputEvent t;
                t.type = protocol::InputEventType::Text;
                t.text = piece;
                t.text_lang = ev.text_lang;   // VIV-202: picks the Linux host's layout
                session_.send_input(t);
            }
        } else {
            for (const auto& k : client::text_to_key_events(ev.text)) {
                track_input(k);   // VIV-97: a lost key-up here must not stick either
                session_.send_input(k);
            }
        }
        return;
    }
    track_input(ev);   // VIV-97
    session_.send_input(ev);
}

// Test hook (VIV-161): VIVORA_TEST_TEXT="..." types that text on the host
// once the stream is up, through the same path a phone keyboard uses.
void ViewLoopState::maybe_send_test_text() {
    static const char* text = std::getenv("VIVORA_TEST_TEXT");
    if (!text || !*text || test_text_sent_ || frames_decoded_ == 0) return;
    if (session_.state() != client::SessionState::Connected) return;
    test_text_sent_ = true;
    log::info("VIEW", "VIVORA_TEST_TEXT: sending %zu bytes as %s", std::strlen(text),
              (session_.host_features() & protocol::HOST_FEATURE_TEXT_INPUT) ? "text"
                                                                            : "key presses");
    protocol::InputEvent ev;
    ev.type = protocol::InputEventType::Text;
    ev.text = text;
    send_user_input(ev);
}

void ViewLoopState::maybe_force_monitor(client::ClientSession& session) {
    if (forced_monitor_ < 0 || forced_monitor_sent_) return;
    if (session.state() != client::SessionState::Connected) return;
    if (frames_decoded_ == 0) return;   // wait for a real stream first
    auto since = std::chrono::duration_cast<std::chrono::milliseconds>(
        Clock::now() - session_start_).count();
    if (since < forced_monitor_ms_) return;
    forced_monitor_sent_ = true;
    log::info("VIEW", "VIVORA_SELECT_MONITOR: switching host to display %d",
              forced_monitor_);
    session.select_monitor(static_cast<uint8_t>(forced_monitor_));
}

int ViewLoopState::min_idr_interval_ms() {
    // Read once.  Lower = faster recovery retries under loss (shorter freezes)
    // at the cost of more IDRs on the wire; clamp to a sane range (VIV-82).
    static const int v = [] {
        const char* e = std::getenv("VIVORA_IDR_INTERVAL_MS");
        int x = e ? std::atoi(e) : 250;
        return x < 50 ? 50 : (x > 2000 ? 2000 : x);
    }();
    return v;
}

void ViewLoopState::decode_thread_proc() {
    pipeline_->on_decode_thread_start();
    bool got_kf = false;
    client::LtrReceiver ltr;   // VIV-119, see LtrReceiver
    int watch = -1;            // see RECOVERY_WATCH_FRAMES
    ltr_can_recover_.store(false, std::memory_order_release);
    CompressedFrame cf;
    // Per-second decode counters — logged only under VIVORA_FTRACE (VIV-82).
    uint64_t d_pop=0, d_sub=0, d_prod=0, d_dropf=0, d_flag=0, d_rej=0, d_poolfull=0;
    auto d_last = std::chrono::steady_clock::now();
    while (decode_running_.load(std::memory_order_acquire)) {
        auto d_now = std::chrono::steady_clock::now();
        if (std::chrono::duration_cast<std::chrono::milliseconds>(
                d_now - d_last).count() >= 1000) {
            if (ftrace())
                log::info("DEC", "got_kf=%d pop=%llu sub=%llu prod=%llu dropP=%llu "
                      "flag=%llu rej=%llu poolfull=%llu",
                      got_kf?1:0, (unsigned long long)d_pop, (unsigned long long)d_sub,
                      (unsigned long long)d_prod, (unsigned long long)d_dropf,
                      (unsigned long long)d_flag, (unsigned long long)d_rej,
                      (unsigned long long)d_poolfull);
            d_pop=d_sub=d_prod=d_dropf=d_flag=d_rej=d_poolfull=0;
            d_last = d_now;
        }
        if (!q1_->try_pop(cf)) {
            std::this_thread::sleep_for(std::chrono::microseconds(200));
            continue;
        }
        ++d_pop;
        if (ltr_reset_req_.exchange(false, std::memory_order_acq_rel)) {
            ltr.reset();   // the main thread flushed the decoder (reconnect)
            got_kf = false;
        }
        // Network loss: a frame delivered right after a dropped one has a broken
        // reference chain — decoding it (and its successors) greys/tears the
        // picture.  The assembler tags it discontinuity; drop from here until the
        // next keyframe (VIV-82 no-artifact).  Per-frame so there's no lag/race
        // like the old global flag had.  A keyframe is self-contained → keep it.
        if (cf.discontinuity && !cf.keyframe) {
            got_kf = false; ++d_flag;
            if (ftrace()) log::info("FTRACE", "disc  seq=%u -> drop-to-kf", cf.seq);
        }
        // Flush policy on keyframes (VIV-82/VIV-84):
        //  * RECOVERY keyframes (first after a gap / reject / startup) are
        //    always flushed — drops the stale DPB + any pre-loss output still
        //    buffered in the decoder, matching the serial path's flush on the
        //    got_keyframe transition.
        //  * EVERY keyframe additionally, only where reinit_on_keyframe()
        //    says so (Linux/libav 4.4): HEVC leaks POC tracking across IDRs,
        //    so a SECOND keyframe decoded in the same context — common under
        //    IDR churn — throws "Duplicate POC" / "Could not find ref" →
        //    reject → IDR → a self-sustaining churn.  A fresh context per
        //    keyframe breaks the cycle.  MF/VTB don't have the leak, and for
        //    them a per-keyframe flush would pointlessly drop in-flight frames.
        const protocol::RefInfoMessage* info = cf.ref.flags ? &cf.ref : nullptr;
        if (cf.keyframe) {
            const bool recovery = !got_kf;
            got_kf = true;
            if (recovery || pipeline_->reinit_on_keyframe()) {
                pipeline_->flush_decoder();
                if (ftrace()) log::info("FTRACE", "KEYFRAME seq=%u -> got_kf + flush%s",
                                        cf.seq, recovery ? " (recovery)" : "");
            } else if (ftrace()) {
                log::info("FTRACE", "KEYFRAME seq=%u (no flush)", cf.seq);
            }
        } else if (!got_kf && ltr.accepts(info)) {
            // VIV-119: predicted only from a long-term reference this decoder
            // holds -- a clean resync point.  No flush: that would throw the
            // reference away.
            got_kf = true;
            watch = 0;
            log::info("VIEW", "Recovered from long-term reference (seq=%u, %zu bytes)",
                      cf.seq, cf.data.size());
        } else if (!got_kf) {
            // Keyframe gating: drop P-frames until the first keyframe of a GOP.
            // Keep asking for an IDR while starved — otherwise, after a loss-
            // triggered got_kf=false, the next keyframe is only the periodic GOP
            // one (~30s away).  decode_needs_idr_ is throttled in iter_threaded.
            if (ftrace()) log::info("FTRACE", "dropP seq=%u (no kf yet)", cf.seq);
            decode_needs_idr_.store(true, std::memory_order_release);
            ++d_dropf; continue;
        }
        ++d_sub;
        if (ftrace()) log::info("FTRACE", "submit seq=%u kf=%d", cf.seq, cf.keyframe ? 1 : 0);
        const auto dec_start = std::chrono::steady_clock::now();
        SubmitStatus st = pipeline_->submit(cf.data.data(), cf.data.size(),
                                            cf.timestamp, cf.keyframe, cf.seq);
        if (st == SubmitStatus::Rejected) {
            // A heartbeat is a real P-frame that later frames predict from,
            // so a rejected one breaks the chain like any other (see iter()).
            // Only the reject count leaves it out.
            ++d_rej;
            if (ftrace()) log::info("FTRACE", "REJECT seq=%u hb=%d (decode error) -> reinit + IDR",
                                    cf.seq, cf.heartbeat ? 1 : 0);
            if (!cf.heartbeat) session_.note_decoder_rejected();
            got_kf = false;
            pipeline_->reinit_decoder();
            ltr.reset();   // a rebuilt decoder holds no references: real IDR
            ltr_can_recover_.store(false, std::memory_order_release);
            decode_needs_idr_.store(true, std::memory_order_release);
            continue;
        }
        ltr_last_fed_ts_.store(cf.timestamp, std::memory_order_release);
        if (ltr.on_decoded(cf.timestamp, cf.keyframe, info)) {
            std::lock_guard<std::mutex> lk(ltr_ack_mu_);
            ltr_acks_.push_back(cf.timestamp);
        }
        if (cf.keyframe) watch = -1;
        else if (watch >= 0) ++watch;
        ltr_can_recover_.store(ltr.can_recover(), std::memory_order_release);
        // An accepted keyframe SATISFIES any pending keyframe request — clear
        // the sticky flag.  Leaving it set let the main loop fire a stale
        // IDR request whose reset_video_stream() marked a discontinuity →
        // drop-to-keyframe → the dropP branch re-armed the flag → a
        // self-sustaining IDR/reset cycle at the throttle cadence that cost
        // ~20% fps and permanent keyframe churn (VIV-84, seen on the Windows
        // loopback rig; the same loop ran on Linux).  A genuinely new error
        // after this point simply sets the flag again.
        if (cf.keyframe) decode_needs_idr_.store(false, std::memory_order_release);
        // Pull every decoded frame this submit produced into Q2.
        for (;;) {
            FrameHandle h;
            PollStatus ps = pipeline_->poll_frame(h);
            if (ps == PollStatus::PoolFull) { ++d_poolfull; break; }
            if (ps != PollStatus::Produced) break;     // Empty
            ++d_prod;
            watch = -1;   // the decoder is producing again
            if (ftrace()) log::info("FTRACE", "decoded seq=%u", h.seq);
            session_.note_decoder_accepted();
            // Q2 full: re-reserve the slot (NOT recycle — recycle would make the
            // decode thread a second SPSC free-list producer and deadlock, VIV-82).
            if (!q2_->try_push(h)) {
                if (ftrace()) log::info("FTRACE", "Q2FULL drop decoded seq=%u", h.seq);
                pipeline_->unreserve(h);
            }
        }
        if (watch >= RECOVERY_WATCH_FRAMES) {
            // VIV-119 safety net, see RECOVERY_WATCH_FRAMES.
            log::warn("VIEW", "No picture after a long-term-reference recovery "
                              "(%d fed) — reinit + IDR", watch);
            watch  = -1;
            got_kf = false;
            pipeline_->reinit_decoder();
            ltr.reset();
            ltr_can_recover_.store(false, std::memory_order_release);
            decode_needs_idr_.store(true, std::memory_order_release);
            continue;
        }
        {
            const double ms = std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - dec_start).count();
            std::lock_guard<std::mutex> lk(stage_mu_);
            decode_sum_ms_ += ms;
            if (ms > decode_max_ms_) decode_max_ms_ = ms;
            ++decode_count_;
        }
    }
    pipeline_->on_decode_thread_stop();
}

bool ViewLoopState::iter_threaded() {
    auto& session  = session_;
    auto& platform = *platform_;
    const auto& cfg = *cfg_;

    if (cfg.stop_flag && cfg.stop_flag->load(std::memory_order_relaxed)) return false;
    if (user_disconnect_.load(std::memory_order_relaxed)) {
        log::info("VIEW", "Disconnect requested from in-stream menu");
        return false;
    }
    if (!platform.pump_events()) return false;
    session.poll();
    pump_chat(session);   // VIV-153
    pump_files(session);   // VIV-39

    // VIV-54: while reconnecting, show the banner and hold the window open,
    // skipping normal frame handling.  Also fires the resume IDR on success.
    if (handle_reconnect_ui()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        return true;
    }

    // VIV-147: the host now encodes a different codec than our decoder was
    // built for.  Stop the decode thread (the pipeline's decoder belongs to
    // it), drop the compressed frames still queued in the old codec, and let
    // the lazy init below rebuild the decoder and restart the thread.  The
    // host forces a keyframe with every codec switch, and the restarted
    // thread gates on it.
    if (decoder_ready_ && session.host_codec() != decoder_codec_) {
        log::info("VIEW", "Host codec changed %s -> %s — rebuilding decoder",
                  decoder_codec_ == VideoCodec::HEVC ? "HEVC" : "H.264",
                  session.host_codec() == VideoCodec::HEVC ? "HEVC" : "H.264");
        if (decode_running_.exchange(false) && decode_thread_.joinable())
            decode_thread_.join();
        CompressedFrame stale;
        while (q1_->try_pop(stale)) {}
        decoder_ready_ = false;
        decode_needs_idr_.store(false, std::memory_order_release);
        session.request_idr();
        last_idr_request_ = Clock::now();
    }

    // Lazy init once Connected: pipeline decoder + decode thread, audio, clock.
    if (!decoder_ready_ && session.state() == client::SessionState::Connected) {
        // Test hook (VIV-112): VIVORA_FORCE_DECODE_FAIL fails the first
        // decoder-init for a non-H.264 negotiated codec, exercising the runtime
        // renegotiation fallback below without needing a genuinely broken decoder.
        const bool force_fail_ = std::getenv("VIVORA_FORCE_DECODE_FAIL")
                                 && !codec_downgrade_tried_
                                 && session.host_codec() != VideoCodec::H264;
        bool ok = force_fail_ ? false : pipeline_->init_decoder(session.host_codec());
        // VIV-112 runtime fallback: the negotiated codec won't init on this
        // client's decoder — ask the host to renegotiate down to H.264 and
        // retry once with it.  (Belt-and-suspenders behind the HELLO caps
        // probe, which should already have prevented an unplayable codec.)
        if (!ok && !codec_downgrade_tried_
            && session.host_codec() != VideoCodec::H264) {
            codec_downgrade_tried_ = true;
            const VideoCodec fb = session.request_codec_downgrade();
            ok = pipeline_->init_decoder(fb);
        }
        if (ok) {
            decoder_ready_ = true;
            decoder_codec_ = session.host_codec();
            decode_running_.store(true, std::memory_order_release);
            decode_thread_ = std::thread(&ViewLoopState::decode_thread_proc, this);
            log::info("VIEW", "Decode thread started");
        }
    }
    if (!audio_started_ && session.state() == client::SessionState::Connected) {
        if (session.start_audio()) log::info("VIEW", "Audio playback started");
        audio_started_ = true;
    }
    if (!session_started_ && session.state() == client::SessionState::Connected) {
        session_start_ = Clock::now();
        session_started_ = true;
        // Pre-fetch the host display list (VIV-50) so the monitor panel's
        // first open renders full-sized immediately instead of growing when
        // the async reply lands (a visible translucent-window resize ghosts
        // on Windows).  The panel still re-requests on open for freshness.
        session.request_monitor_list();
    }
    maybe_force_monitor(session);
    maybe_send_input_state();
    maybe_test_lost_keyup();
    maybe_send_test_text();

    // Status overlay before the first frame (VIV-62).
    if (frames_decoded_ == 0) {
        const auto st = session.state();
        if (st == client::SessionState::Connecting) update_status("Connecting…");
        else if (st == client::SessionState::Connected) update_status("Waiting for host to accept…");
    } else {
        update_status("");
    }

    // Disconnect teardown / linger.
    if (session.state() == client::SessionState::Disconnected) {
        // VIV-52: the host ended the session on purpose (declined approval or
        // removed this device).  Show the terminal reason and linger briefly,
        // whether or not frames were flowing — never a reconnect banner.
        if (session.host_disconnected()) return linger_host_disconnect(session);
        if (frames_decoded_ > 0) {
            log::info("VIEW", "Disconnected from host");
            return false;
        }
        if (!disconnecting_) {
            disconnecting_ = true;
            disconnect_at_ = Clock::now();
            update_status("Host didn't accept the connection, or is unreachable");
            // The session started and never produced a frame, with no explicit
            // disconnect from the host: the rendezvous found the peer and the
            // two ends could not reach each other.  That is the failure a
            // relay exists to fix, so record it for the GUI (see
            // AppController::connectToPeer).
            init_error_      = "Found the host, but couldn't reach it. Something "
                               "between the two networks is blocking the "
                               "connection.";
            connect_failure_ = ConnectFailure::HostUnreachable;
            if (session.relay_refused()) {
                // Not the network: the relay was there and said no, which
                // almost always means the Pro license has run out.
                update_status("The relay refused this connection");
                init_error_      = "The relay turned this connection down. Your "
                                   "Pro license may have expired: use Refresh "
                                   "license under Settings → Account.";
                connect_failure_ = ConnectFailure::RelayRefused;
            }
        }
        const auto waited = std::chrono::duration_cast<std::chrono::milliseconds>(
            Clock::now() - disconnect_at_).count();
        if (waited > DISCONNECT_LINGER_MS) return false;
        return true;
    }

    // Network-loss → IDR (only once a frame is flowing; the decode thread owns
    // decode-error recovery separately via decode_needs_idr_).
    const uint64_t drops = session.frames_dropped();
    if (drops > last_drops_) {
        // Per-frame discontinuity (set on the frame right after the gap) now
        // handles dropping the broken-ref frames — no global flag needed (VIV-82).
        auto now = Clock::now();
        auto since = std::chrono::duration_cast<std::chrono::milliseconds>(
            now - last_idr_request_).count();
        if (frames_decoded_ > 0 && since > min_idr_interval_ms()) {
            if (ftrace()) log::info("FTRACE", "IDR-REQ reason=frame-loss dropped=%llu "
                                    "(reset_video_stream + request_idr)",
                                    (unsigned long long)(drops - last_drops_));
            session.reset_video_stream();
            const bool ltr_ok = ltr_can_recover_.load(std::memory_order_acquire);
            session.request_idr(ltr_ok, ltr_last_fed_ts_.load(std::memory_order_acquire));
            last_idr_request_ = now;
            log::warn("VIEW", "Frame loss (%llu dropped) — requested %s",
                      (unsigned long long)(drops - last_drops_),
                      ltr_ok ? "recovery" : "IDR");
        } else if (ftrace()) {
            log::info("FTRACE", "loss dropped=%llu but IDR THROTTLED (%lldms<%d) "
                      "— decode thread keeps dropping meanwhile",
                      (unsigned long long)(drops - last_drops_),
                      (long long)since, min_idr_interval_ms());
        }
        last_drops_ = drops;
    }
    // No frame yet → keep asking for an IDR (lost first keyframe).
    if (frames_decoded_ == 0 && session.state() == client::SessionState::Connected) {
        auto now = Clock::now();
        auto since = std::chrono::duration_cast<std::chrono::milliseconds>(
            now - last_idr_request_).count();
        if (since > min_idr_interval_ms()) {
            session.request_idr();
            last_idr_request_ = now;
        }
    }

    // Hand newly assembled compressed frames to the decode thread.
    net::AssembledFrame nf;
    while (session.pop_frame(nf)) {
        if (ftrace()) log::info("FTRACE", "recv  seq=%u kf=%d disc=%d hb=%d len=%zu",
                                nf.seq_no, nf.keyframe ? 1 : 0, nf.discontinuity ? 1 : 0,
                                nf.heartbeat ? 1 : 0, nf.data.size());
        CompressedFrame cf;
        cf.data      = std::move(nf.data);   // ring slot keeps capacity
        cf.timestamp = nf.timestamp;
        cf.seq       = nf.seq_no;
        cf.keyframe  = nf.keyframe;
        cf.heartbeat = nf.heartbeat;
        cf.discontinuity = nf.discontinuity;  // VIV-82: broken refs → drop, no grey
        if (!session.ref_info(nf.timestamp, cf.ref)) cf.ref = {};
        if (!q1_->try_push(cf)) {
            // Q1 full — decode thread far behind; force a clean resync.
            if (ftrace()) log::info("FTRACE", "Q1FULL drop recv seq=%u -> IDR", cf.seq);
            decode_needs_idr_.store(true, std::memory_order_release);
        }
    }

    // Decode thread reported a decode error → no-artifact IDR recovery.
    // STICKY: only clear the flag once we actually send the IDR.  Clearing it
    // unconditionally (exchange) would drop the request whenever the throttle
    // blocked it, leaving the decode thread waiting for a keyframe nobody asks
    // for — a multi-second startup stall until the host's periodic IDR.
    if (decode_needs_idr_.load(std::memory_order_acquire)) {
        auto now = Clock::now();
        auto since = std::chrono::duration_cast<std::chrono::milliseconds>(
            now - last_idr_request_).count();
        if (since > min_idr_interval_ms()) {
            if (ftrace()) log::info("FTRACE", "IDR-REQ reason=decode-error "
                                    "(reset_video_stream + request_idr)");
            decode_needs_idr_.store(false, std::memory_order_release);
            session.reset_video_stream();
            // Starved of a resync point (not a decode error): a recovery
            // picture will do if the decoder still holds references.
            const bool ltr_ok = ltr_can_recover_.load(std::memory_order_acquire);
            session.request_idr(ltr_ok, ltr_last_fed_ts_.load(std::memory_order_acquire));
            last_idr_request_ = now;
            log::warn("VIEW", ltr_ok ? "resync requested, recovery acceptable (threaded)"
                                     : "decode-error IDR requested (threaded)");
        }
    }
    // VIV-119: confirm long-term references the decode thread decoded.
    {
        std::vector<uint32_t> acks;
        {
            std::lock_guard<std::mutex> lk(ltr_ack_mu_);
            acks.swap(ltr_acks_);
        }
        for (uint32_t ts : acks) session.send_frame_ack(ts);
    }

    // Cursor + stream-size sync (same as legacy).
    if (session.state() == client::SessionState::Connected) {
        protocol::StreamInfoMessage info;
        if (session.take_new_stream_info(info)) {
            platform.set_stream_size(info.width, info.height);
        }
        protocol::CursorShapeMessage new_shape;
        if (session.take_new_cursor_shape(new_shape)) {
            platform.upload_cursor_shape(new_shape);
        }
        if (session.has_cursor_position()) {
            platform.update_cursor_position(session.cursor_position());
        }
        // VIV-50: host display list → monitor panel.  The original wiring
        // only covered the legacy iter(); without this the panel silently
        // never populates on the threaded path.
        std::vector<protocol::MonitorDesc> monitors;
        if (session.take_new_monitor_list(monitors)) {
            platform.set_monitor_list(monitors);
        }
        // VIV-22 clipboard: GUI thread <-> session handoff via the bridge.
        if (cfg_->clipboard) {
            protocol::ClipboardMessage clip;
            if (cfg_->clipboard->take_outbound(clip)) {
                session.send_clipboard(clip);
            }
            if (session.take_new_clipboard(clip)) {
                cfg_->clipboard->push_inbound(std::move(clip));
            }
        }
    }

    // Drain Q2 with the render-penultimate policy: drop stale, render the
    // second-newest (1-frame cushion), keep the newest for next tick.
    int rendered = 0;
    if (q2_) {
        while (q2_->size() > 2) {
            FrameHandle d;
            if (q2_->try_pop(d)) {
                if (ftrace()) log::info("FTRACE", "RENDER-DROP stale seq=%u (penultimate)", d.seq);
                pipeline_->recycle(d);
            }
        }
        FrameHandle h;
        if (q2_->try_pop(h)) {
            if (ftrace()) log::info("FTRACE", "render seq=%u", h.seq);
            const auto pres_start = std::chrono::steady_clock::now();
            pipeline_->present(h);   // copies into the view + schedules paint
            {
                const double ms = std::chrono::duration<double, std::milli>(
                    std::chrono::steady_clock::now() - pres_start).count();
                std::lock_guard<std::mutex> lk(stage_mu_);
                render_sum_ms_ += ms;
                if (ms > render_max_ms_) render_max_ms_ = ms;
                ++render_count_;
            }
            pipeline_->recycle(h);
            rendered = 1;
        }
    }
    frames_decoded_ += rendered;

    // Stats / HUD once per second (mirrors legacy iter()).
    auto now_check = Clock::now();
    if (std::chrono::duration_cast<std::chrono::milliseconds>(
            now_check - last_log_time_).count() >= 1000) {
        double window_sec = std::chrono::duration<double>(now_check - last_log_time_).count();
        double inst_fps = window_sec > 0
            ? (frames_decoded_ - last_log_frames_) / window_sec : 0.0;
        last_log_time_ = now_check;
        last_log_frames_ = frames_decoded_;
        // Network-assembled frames/sec (arrived) — VIV-82: the threaded stats
        // block never computed this, so the HUD's "arrived" read 0.
        uint64_t arrived_now = session.receiver()
                               ? session.receiver()->frames_completed() : 0;
        last_arrived_fps_ = window_sec > 0
            ? static_cast<float>((arrived_now - last_arrived_count_) / window_sec)
            : 0.0f;
        last_arrived_count_ = arrived_now;
        double dec_avg = 0.0, dec_max = 0.0, ren_avg = 0.0, ren_max = 0.0;
        {
            std::lock_guard<std::mutex> lk(stage_mu_);
            if (decode_count_) dec_avg = decode_sum_ms_ / double(decode_count_);
            if (render_count_) ren_avg = render_sum_ms_ / double(render_count_);
            dec_max = decode_max_ms_;
            ren_max = render_max_ms_;
            decode_sum_ms_ = decode_max_ms_ = 0.0; decode_count_ = 0;
            render_sum_ms_ = render_max_ms_ = 0.0; render_count_ = 0;
        }
        // "arrived" is frames the NETWORK layer finished assembling.  Without
        // it a stalled picture is ambiguous — decoder wedged, or nothing
        // reaching the decoder at all — and that is the first question every
        // freeze report asks.
        log::info("VIEW", "Decoded: %llu, FPS: %.1f (arrived %.1f), RTT: %.1fms, bitrate: %u kbps, "
                  "decode: %.2f/%.2f ms, render: %.2f/%.2f ms (avg/max) (threaded)",
                  (unsigned long long)frames_decoded_, inst_fps, last_arrived_fps_,
                  session.rtt_ms(), session.last_bitrate_bps() / 1000,
                  dec_avg, dec_max, ren_avg, ren_max);

        StatsView v{};
        v.fps          = static_cast<float>(inst_fps);
        v.arrived_fps  = last_arrived_fps_;
        v.rtt_ms       = static_cast<float>(session.rtt_ms());
        v.bitrate_kbps = session.last_bitrate_bps() / 1000;
        v.encoding_kbps = session.encoding_kbps();  // VIV-82: HostStats target
        v.width        = session.stream_width();
        v.height       = session.stream_height();
        v.total_rejected = session.total_rejected();
        v.total_dropped  = session.total_dropped();
        if (auto* r = session.receiver()) {
            v.fec_recovered     = r->fec_recovered();
            v.fec_groups_failed = r->fec_failed();
        }
        v.target_fps = session.effective_target_fps();
        v.reject_pct = session.last_reject_pct();
        v.drop_pct   = session.last_drop_pct();
        v.audio_pps  = session.last_audio_pps();
        v.plc_pct    = session.last_plc_pct();
        std::snprintf(v.codec, sizeof(v.codec), "%s",
                      session.host_codec() == VideoCodec::H264 ? "H.264" : "HEVC");
        std::snprintf(v.transport, sizeof(v.transport), "%s", session.transport_label());
        v.session_seconds = session_started_
            ? static_cast<uint32_t>(std::chrono::duration_cast<std::chrono::seconds>(
                  now_check - session_start_).count())
            : 0;
        v.view_only = view_only_state(session);
        std::snprintf(v.decoder, sizeof(v.decoder), "%s",
#if defined(VIVORA_LINUX)
                      "SW HEVC"
#elif defined(VIVORA_WINDOWS)
                      "MF HW"
#elif defined(VIVORA_MACOS) || defined(VIVORA_IOS)
                      "VTB HW"
#elif defined(VIVORA_ANDROID)
                      "MediaCodec"
#else
                      "?"
#endif
        );
        platform.update_stats(v);
    }

    if (rendered == 0) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    return true;
}

bool ViewLoopState::linger_host_disconnect(client::ClientSession& session) {
    if (!disconnecting_) {
        disconnecting_ = true;
        disconnect_at_ = Clock::now();
        update_status(session.disconnect_status_text());
        // VIV-151: the GUI reopens its password prompt on these.
        const auto r = session.disconnect_reason();
        if (r == protocol::DisconnectReason::WrongPassword
            || r == protocol::DisconnectReason::PasswordLocked
            || r == protocol::DisconnectReason::NoPassword
            || r == protocol::DisconnectReason::PasswordRequired) {
            init_error_      = session.disconnect_status_text();
            connect_failure_ = r == protocol::DisconnectReason::WrongPassword
                ? ConnectFailure::WrongPassword
                : r == protocol::DisconnectReason::PasswordLocked
                ? ConnectFailure::PasswordLocked
                : r == protocol::DisconnectReason::PasswordRequired
                ? ConnectFailure::PasswordRequired : ConnectFailure::NoPassword;
        }
    }
    const auto waited = std::chrono::duration_cast<std::chrono::milliseconds>(
        Clock::now() - disconnect_at_).count();
    return waited <= DISCONNECT_LINGER_MS;
}

bool ViewLoopState::init(ViewPlatform& platform, const ViewLoopConfig& cfg) {
    platform_ = &platform;
    cfg_      = &cfg;

    // Poll → FEC recover → NACK → decode → render all runs on this loop;
    // preemption here shows up directly as render jitter.
    utils::boost_current_thread_priority();

    // Test hook (VIV-147): drive a monitor switch from a headless viewer, so
    // the host-side switch path can be exercised without a human clicking the
    // in-stream panel.  "index" or "index,delay_ms".
    if (const char* env = std::getenv("VIVORA_SELECT_MONITOR")) {
        forced_monitor_ = std::atoi(env);
        if (const char* comma = std::strchr(env, ',')) {
            int ms = std::atoi(comma + 1);
            if (ms > 0) forced_monitor_ms_ = ms;
        }
        log::info("VIEW", "VIVORA_SELECT_MONITOR=%d (after %d ms)",
                  forced_monitor_, forced_monitor_ms_);
    }

    // The host's static pubkey is mandatory — Noise_NK won't run without it.
    // --host-key is optional when connecting via a rendezvous --peer, in
    // EITHER form (VIV-76): a memorable code is resolved to the host pubkey by
    // the rendezvous LOOKUP, and a hex --peer IS the host's responder static
    // (pinned in the rendezvous block below).  Previously this gate accepted
    // only the code form, so clicking a Recent peer (which dials by hex
    // pubkey) with no --host-key was rejected here, before start() — that was
    // the "recent peer won't connect, pasted code does" bug.
    const bool has_rendezvous_peer = cfg.rendezvous_server && *cfg.rendezvous_server
        && cfg.peer_pubkey_hex && *cfg.peer_pubkey_hex;
    if (cfg.host_key_hex && *cfg.host_key_hex) {
        uint8_t host_pk[32];
        if (!crypto::hex_decode_32(cfg.host_key_hex, host_pk)) {
            log::error("VIEW", "Invalid --host-key — expected 64 lowercase hex chars");
            exit_code_ = 1;
            return false;
        }
        session_.set_host_key(host_pk);
    } else if (!has_rendezvous_peer) {
        log::error("VIEW", "Missing --host-key HEX (64 hex chars), or a --peer "
                           "(pubkey or code) together with a rendezvous server. "
                           "Get either from the host's startup log.");
        exit_code_ = 1;
        return false;
    }

    session_.set_access_password(cfg.access_password);

    if (cfg.stun_server && *cfg.stun_server) {
        net::SocketAddr stun = net::resolve_host_port(cfg.stun_server);
        if (stun.ip == 0) {
            log::warn("VIEW", "Could not resolve STUN server '%s' — skipping discovery",
                      cfg.stun_server);
        } else {
            session_.set_stun_server(stun);
        }
    }
    if (cfg.relay_server && *cfg.relay_server) {
        net::SocketAddr rly = net::resolve_host_port(cfg.relay_server);
        if (rly.ip == 0) {
            log::warn("VIEW", "Could not resolve relay '%s' — disabling", cfg.relay_server);
        } else {
            uint8_t sid[32]{};
            bool have_sid = false;
            if (cfg.relay_session_hex && *cfg.relay_session_hex) {
                if (!crypto::hex_decode_32(cfg.relay_session_hex, sid)) {
                    log::error("VIEW", "Invalid --relay-session — expected 64 lowercase hex chars");
                    exit_code_ = 1;
                    return false;
                }
                have_sid = true;
            }
            if (have_sid) {
                session_.set_relay(rly, sid);
                log::info("VIEW", "Relay: %s (session pinned via --relay-session)", cfg.relay_server);
            } else {
                session_.set_relay_endpoint(rly);
                log::info("VIEW", "Relay: %s (session will come from rendezvous)", cfg.relay_server);
            }
            if (cfg.license_file && *cfg.license_file) {
                std::ifstream lf(cfg.license_file, std::ios::binary);
                uint8_t token[95];
                if (lf && (lf.read(reinterpret_cast<char*>(token), 95),
                           lf.gcount() == 95)) {
                    session_.set_relay_license(token);
                    log::info("VIEW", "License attached (%s)", cfg.license_file);
                } else {
                    log::warn("VIEW", "Could not read 95-byte license from %s",
                              cfg.license_file);
                }
            }
        }
    }
    if (cfg.rendezvous_server && *cfg.rendezvous_server
        && cfg.peer_pubkey_hex && *cfg.peer_pubkey_hex) {
        net::SocketAddr rdv = net::resolve_host_port(cfg.rendezvous_server);
        if (rdv.ip == 0) {
            log::warn("VIEW", "Could not resolve rendezvous '%s' — disabling",
                      cfg.rendezvous_server);
            // Remember it: without rendezvous a peer-code connect cannot
            // work, and "couldn't find that peer" would send the user
            // hunting for a typo that isn't there.
            init_error_ = std::string("Couldn't reach the rendezvous server (")
                        + cfg.rendezvous_server + "). Check your connection, "
                          "or set a different one in Settings.";
            connect_failure_ = ConnectFailure::RendezvousUnreachable;
        } else {
            session_.set_rendezvous(rdv);
            if (peer_code::looks_like_hex_pubkey(cfg.peer_pubkey_hex)) {
                uint8_t peer_pk[32];
                if (!crypto::hex_decode_32(cfg.peer_pubkey_hex, peer_pk)) {
                    log::error("VIEW", "Invalid --peer hex");
                    init_error_ = "That key isn't valid. A host key is 64 "
                                  "hexadecimal characters.";
                    connect_failure_ = ConnectFailure::BadPeerFormat;
                    exit_code_ = 1;
                    return false;
                }
                session_.set_peer_pubkey(peer_pk);
                // The peer's pubkey IS its Noise responder static — pin it as
                // the host key too, otherwise start() refuses (host key unset)
                // and a connect-by-pubkey (e.g. double-clicking an incoming
                // peer in Recent) fails even though the code path works.
                session_.set_host_key(peer_pk);
                log::info("VIEW", "Rendezvous lookup (by pubkey): %s", cfg.rendezvous_server);
            } else if (peer_code::is_well_formed(cfg.peer_pubkey_hex)) {
                session_.set_peer_code(cfg.peer_pubkey_hex);
                log::info("VIEW", "Rendezvous lookup (by code '%s'): %s",
                          cfg.peer_pubkey_hex, cfg.rendezvous_server);
            } else {
                log::error("VIEW",
                    "--peer must be a 64-char hex pubkey OR an 'adjective-noun-NNNN' code");
                init_error_ = "That doesn't look like a peer code. Codes look "
                              "like swift-tiger-4271.";
                connect_failure_ = ConnectFailure::BadPeerFormat;
                exit_code_ = 1;
                return false;
            }
        }
    }
    // VIV-23: GUI mode asks the user before pinning / replacing a peer key.
    session_.set_interactive_trust(cfg.interactive_trust);
    // User-configured viewing caps (Settings → Viewing, 0 = none).
    session_.set_fps_cap(cfg.view_fps_cap);
    session_.set_bitrate_cap_kbps(cfg.view_max_kbps);
    // VIV-178: the name the user gave this device, shown on the host.
    if (cfg.device_name && *cfg.device_name) session_.set_device_name(cfg.device_name);
    // VIV-153: a view-only session is asked for in the HELLO.
    session_.set_view_only_request(cfg.view_only);
    if (cfg.view_only) log::info("VIEW", "Connecting view-only");
    // VIV-54 auto-reconnect budget (0 = disabled, legacy behaviour).
    session_.set_reconnect_timeout_ms(cfg.reconnect_timeout_ms);
    // Human-readable peer label for the reconnect banner: prefer the caller's
    // label, else derive a memorable code from a hex --peer, else the code as
    // given.
    if (cfg.peer_label && *cfg.peer_label) {
        peer_label_ = cfg.peer_label;
    } else if (cfg.peer_pubkey_hex && *cfg.peer_pubkey_hex) {
        if (peer_code::looks_like_hex_pubkey(cfg.peer_pubkey_hex)) {
            uint8_t pk[32];
            if (crypto::hex_decode_32(cfg.peer_pubkey_hex, pk))
                peer_label_ = peer_code::encode(pk);
        } else {
            peer_label_ = cfg.peer_pubkey_hex;  // already an adjective-noun code
        }
    }
    // VIV-112: advertise which codecs this client can actually decode so the
    // host negotiates one we can play (instead of dictating its own).  Probed
    // once; must be set before the first HELLO goes out in start().
    session_.set_decode_caps(client::probe_decode_caps());

    if (!session_.start(cfg.host_ip ? cfg.host_ip : "0.0.0.0", cfg.port)) {
        if (session_.has_trust_pending()) {
            // Not an error — the GUI shows the trust dialog and re-dials.
            log::info("VIEW", "Session paused for TOFU trust decision");
        } else {
            log::error("VIEW", "Failed to start client session");
            // Prefer the session's specific reason; otherwise keep anything
            // an earlier step already recorded (e.g. rendezvous DNS), and
            // only then fall back to something generic.
            if (!session_.last_error().empty()) {
                // ClientSession only records a reason for the two failures it
                // can name: an unusable address, and a peer the rendezvous
                // does not know.  Both mean "we never found anything to talk
                // to", which no relay can help with.
                init_error_ = session_.last_error();
                using LO = client::ClientSession::LookupOutcome;
                const LO lo = session_.lookup_outcome();
                if (lo == LO::NotRegistered) {
                    connect_failure_ = ConnectFailure::PeerOffline;
                    // Name the computer when we know it (VIV-187).
                    if (!peer_label_.empty())
                        init_error_ = peer_label_ + " is offline. Make sure it's on, "
                            "Vivora is running there, and it's connected to the internet.";
                } else if (lo == LO::NoAnswer) {
                    connect_failure_ = ConnectFailure::RendezvousUnreachable;
                } else {
                    connect_failure_ = ConnectFailure::PeerNotFound;
                }
            } else if (!init_error_.empty()) {
                // Something earlier already explained itself (rendezvous DNS).
            } else {
                // The peer resolved and the session still did not come up:
                // hole punching failed, or the path is blocked.  This is the
                // one a relay fixes.
                init_error_ = "Couldn't reach that host.";
                connect_failure_ = ConnectFailure::HostUnreachable;
            }
        }
        exit_code_ = 1;
        return false;
    }

    // Wire input: window events → session → host.  Dropped silently while
    // view-only is engaged from the in-stream menu (VIV-74).
    platform.set_input_callback([this](const protocol::InputEvent& ev) { send_user_input(ev); });

    // Wire the in-stream menu (VIV-74): volume/mute reach the audio receiver
    // through the session (cached until audio starts); view-only and
    // disconnect flip loop-local flags read in iter() / the input callback.
    MenuActions actions;
    actions.set_volume    = [this](float v) { session_.set_audio_volume(v); };
    actions.set_muted     = [this](bool m)  { session_.set_audio_muted(m); };
    actions.set_view_only = [this](bool on) {
        view_only_.store(on, std::memory_order_relaxed);
        log::info("VIEW", "view-only %s", on ? "ON" : "OFF");
    };
    actions.disconnect    = [this]() {
        user_disconnect_.store(true, std::memory_order_relaxed);
    };
    // VIV-67 live quality caps: menu combos → session, picked up by the
    // host with the next PerfReport (~1s), no stream restart.  Menu
    // callbacks fire from Qt's event pump inside pump_events(), i.e. on
    // this loop's thread — same as the audio controls above.
    actions.set_fps_cap = [this](uint16_t fps) {
        session_.set_fps_cap(fps);
        log::info("VIEW", "fps cap -> %u (menu)", fps);
    };
    actions.set_bitrate_cap_kbps = [this](uint32_t kbps) {
        session_.set_bitrate_cap_kbps(kbps);
        log::info("VIEW", "bitrate cap -> %u kbps (menu)", kbps);
    };
    actions.initial_fps_cap          = cfg.view_fps_cap;
    actions.initial_bitrate_cap_kbps = cfg.view_max_kbps;
    // VIV-50 monitor selection: panel open → ask host for its display list;
    // thumbnail/number-key → switch.  Both run on this loop thread (the menu
    // callbacks fire from Qt's event pump inside pump_events()).
    actions.request_monitors = [this]() { session_.request_monitor_list(); };
    actions.open_chat        = [this]() { open_chat(/*activate=*/true); };   // VIV-153
    actions.send_files       = [this]() { pick_and_send_files(); };   // VIV-39
    actions.network_changed  = [this]() { session_.network_changed(); };   // VIV-171
    platform.set_file_drop_callback([this](const std::vector<std::string>& files) {
        open_file_panel(/*activate=*/false);
        send_files(files);
    });
    actions.select_monitor   = [this](uint32_t idx) {
        session_.select_monitor(static_cast<uint8_t>(idx));
    };
    platform.set_menu_actions(actions);

    // Threaded pipeline (VIV-81): OPT-IN via VIVORA_PIPELINE=threaded, only if
    // the platform provides an IVideoPipeline.  Briefly defaulted on (VIV-82) but
    // it showed a stuck/grey picture hidden by the render-present fps counter;
    // back to opt-in until it's visually validated.  Default = legacy serial.
    if (const char* p = std::getenv("VIVORA_PIPELINE")) {
        if (std::strcmp(p, "threaded") == 0) {
            pipeline_ = platform.video_pipeline();
            if (pipeline_) {
                threaded_ = true;
                q1_ = std::make_unique<util::SpscRing<CompressedFrame, 8>>();
                q2_ = std::make_unique<util::SpscRing<FrameHandle, 4>>();
                log::info("VIEW", "Threaded view loop enabled (decode thread + lock-free Q1/Q2)");
            }
        }
    }

    last_log_time_ = Clock::now();
    return true;
}

bool ViewLoopState::iter() {
    if (threaded_) return iter_threaded();

    auto& session  = session_;
    auto& platform = *platform_;
    const auto& cfg = *cfg_;

    // External stop (GUI Stop button, AppController shutdown).
    if (cfg.stop_flag && cfg.stop_flag->load(std::memory_order_relaxed)) {
        return false;
    }

    // In-stream menu Disconnect button (VIV-74).
    if (user_disconnect_.load(std::memory_order_relaxed)) {
        log::info("VIEW", "Disconnect requested from in-stream menu");
        return false;
    }

    // Platform event pump (Qt processEvents / Cocoa pump / etc.).
    // Returns false when the window is closed.
    if (!platform.pump_events()) return false;

    session.poll();
    pump_chat(session);   // VIV-153
    pump_files(session);   // VIV-39

    // VIV-54: while reconnecting, show the banner and hold the window open,
    // skipping normal frame handling.  Also fires the resume IDR on success.
    if (handle_reconnect_ui()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        return true;
    }

    // VIV-147: the host switched codec mid-session — see iter_threaded().
    // init_decoder() below rebuilds for the new codec; until its first
    // keyframe, the keyframe gate drops what arrives.
    if (decoder_ready_ && session.host_codec() != decoder_codec_) {
        log::info("VIEW", "Host codec changed %s -> %s — rebuilding decoder",
                  decoder_codec_ == VideoCodec::HEVC ? "HEVC" : "H.264",
                  session.host_codec() == VideoCodec::HEVC ? "HEVC" : "H.264");
        decoder_ready_ = false;
        got_keyframe_  = false;
        ltr_.reset();
        session.request_idr();
        last_idr_request_ = Clock::now();
    }

    // Once the handshake completes we know the host codec — spin up
    // the decoder now, and also open the audio output device.  Both
    // idempotent after first success.
    if (!decoder_ready_ && session.state() == client::SessionState::Connected) {
        // Test hook (VIV-112): see iter_threaded() — force the first non-H.264
        // decoder-init to fail so the renegotiation fallback can be exercised.
        const bool force_fail_ = std::getenv("VIVORA_FORCE_DECODE_FAIL")
                                 && !codec_downgrade_tried_
                                 && session.host_codec() != VideoCodec::H264;
        bool ok = force_fail_ ? false : platform.init_decoder(session.host_codec());
        // VIV-112 runtime fallback (see iter_threaded()): renegotiate to H.264
        // once if the negotiated codec won't init here.
        if (!ok && !codec_downgrade_tried_
            && session.host_codec() != VideoCodec::H264) {
            codec_downgrade_tried_ = true;
            const VideoCodec fb = session.request_codec_downgrade();
            ok = platform.init_decoder(fb);
        }
        if (ok) {
            decoder_ready_ = true;
            decoder_codec_ = session.host_codec();
        }
    }
    if (!audio_started_ && session.state() == client::SessionState::Connected) {
        if (session.start_audio()) {
            log::info("VIEW", "Audio playback started");
        }
        audio_started_ = true;
    }
    if (!session_started_ && session.state() == client::SessionState::Connected) {
        session_start_ = Clock::now();
        session_started_ = true;
        // Pre-fetch the host display list for the monitor panel (VIV-50) —
        // see the identical call in iter_threaded().
        session.request_monitor_list();
    }
    maybe_force_monitor(session);
    maybe_send_input_state();
    maybe_test_lost_keyup();
    maybe_send_test_text();

    // Status overlay (VIV-62): before the first frame, tell the user what's
    // happening instead of a blank window.  Cleared once frames flow.
    if (frames_decoded_ == 0) {
        const auto st = session.state();
        if (st == client::SessionState::Connecting)
            update_status("Connecting…");
        else if (st == client::SessionState::Connected)
            update_status("Waiting for host to accept…");
    } else {
        update_status("");
    }

    // Tear the view down on any Disconnected transition.  The state only
    // reaches Disconnected after the connect/silence timeouts in
    // ClientSession, so the initial Connecting phase is unaffected.
    if (session.state() == client::SessionState::Disconnected) {
        // Host ended it on purpose (declined, kicked, wrong password): same
        // terminal handling as iter_threaded(), not the "unreachable" guess.
        if (session.host_disconnected()) return linger_host_disconnect(session);
        if (frames_decoded_ > 0) {
            log::info("VIEW", "Disconnected from host");
            return false;
        }
        // Never received a frame — host ignored/rejected the prompt, or is
        // unreachable.  Linger briefly with a reason so the window doesn't
        // just vanish, then close.
        if (!disconnecting_) {
            disconnecting_ = true;
            disconnect_at_ = Clock::now();
            update_status("Host didn't accept the connection, or is unreachable");
            log::warn("VIEW", "Connection closed before any video — "
                              "host rejected the request or is unreachable");
            // The session started and never produced a frame, with no explicit
            // disconnect from the host: the rendezvous found the peer and the
            // two ends could not reach each other.  That is the failure a
            // relay exists to fix, so record it for the GUI (see
            // AppController::connectToPeer).
            init_error_      = "Found the host, but couldn't reach it. Something "
                               "between the two networks is blocking the "
                               "connection.";
            connect_failure_ = ConnectFailure::HostUnreachable;
            if (session.relay_refused()) {
                // Not the network: the relay was there and said no, which
                // almost always means the Pro license has run out.
                update_status("The relay refused this connection");
                init_error_      = "The relay turned this connection down. Your "
                                   "Pro license may have expired: use Refresh "
                                   "license under Settings → Account.";
                connect_failure_ = ConnectFailure::RelayRefused;
            }
        }
        const auto waited = std::chrono::duration_cast<std::chrono::milliseconds>(
            Clock::now() - disconnect_at_).count();
        if (waited > DISCONNECT_LINGER_MS) return false;
        // Keep the window alive so the message is visible.
        return true;
    }

    // Detect frame drops and request IDR for recovery.  Only act while a
    // keyframe is currently in play (got_keyframe=true); the no-keyframe
    // branch below owns recovery while we're waiting for IDR.
    uint64_t drops = session.frames_dropped();
    if (drops > last_drops_) {
        auto now = Clock::now();
        auto since_idr_req = std::chrono::duration_cast<std::chrono::milliseconds>(
            now - last_idr_request_).count();
        if (got_keyframe_ && since_idr_req > min_idr_interval_ms()) {
            session.reset_video_stream();
            last_idr_request_ = now;
            got_keyframe_ = false;
            if (ltr_.can_recover()) {
                // VIV-119: keep the decoder (and the long-term references in
                // it) and ask for a recovery picture.  Frames are dropped
                // until one arrives, exactly as while waiting for an IDR.
                session.request_idr(/*ltr_ok=*/true, last_fed_ts_);
                log::warn("VIEW", "Frame loss detected (%llu dropped), requested recovery",
                    (unsigned long long)(drops - last_drops_));
            } else {
                session.request_idr();
                platform.flush_decoder();
                log::warn("VIEW", "Frame loss detected (%llu dropped), dropped buffered + requested IDR + flush",
                    (unsigned long long)(drops - last_drops_));
            }
        }
        last_drops_ = drops;
    }

    // No-keyframe-yet retry: a completely lost keyframe (all UDP
    // fragments dropped in one WiFi burst) is invisible to the
    // assembler's gap detection.  Shares last_idr_request_ with the
    // drop block via min_idr_interval_ms().
    if (!got_keyframe_ && session.state() == client::SessionState::Connected) {
        auto now = Clock::now();
        auto since_idr_req = std::chrono::duration_cast<std::chrono::milliseconds>(
            now - last_idr_request_).count();
        if (since_idr_req > min_idr_interval_ms()) {
            session.request_idr(ltr_.can_recover(), last_fed_ts_);
            last_idr_request_ = now;
            log::warn("VIEW", "No keyframe yet, requesting %s",
                      ltr_.can_recover() ? "recovery" : "IDR");
        }
    }

    // Feed received frames to decoder (with keyframe gating).
    int frames_fed = 0;
    net::AssembledFrame net_frame;
    while (session.pop_frame(net_frame)) {
        protocol::RefInfoMessage ref_msg;
        const protocol::RefInfoMessage* info =
            session.ref_info(net_frame.timestamp, ref_msg) ? &ref_msg : nullptr;
        // A frame right after a gap has a broken reference chain.  The loss
        // block above normally catches the gap first, but not when it was
        // throttled; never decode across one (no-artifact rule).
        if (got_keyframe_ && net_frame.discontinuity && !net_frame.keyframe) {
            got_keyframe_ = false;
            log::info("VIEW", "Discontinuity at seq=%u, waiting for a resync point",
                      net_frame.seq_no);
        }
        if (!got_keyframe_) {
            if (net_frame.keyframe) {
                got_keyframe_ = true;
                platform.flush_decoder();
                ltr_.reset();
                ++keyframes_resynced_;
                log::info("VIEW", "Got keyframe seq=%u (%zu bytes), starting decode",
                          net_frame.seq_no, net_frame.data.size());
            } else if (ltr_.accepts(info)) {
                // VIV-119: predicted only from a long-term reference this
                // decoder holds.  No flush -- that would drop the reference.
                got_keyframe_ = true;
                ++ltr_recoveries_;
                recovery_watch_ = 0;
                log::info("VIEW", "Recovered from long-term reference seq=%u (%zu bytes)",
                          net_frame.seq_no, net_frame.data.size());
            } else {
                log::info("VIEW", "Pre-keyframe: dropping P-frame seq=%u", net_frame.seq_no);
                continue;
            }
        }
        const auto dec_start = Clock::now();
        const bool decoded_ok = platform.decode(
            net_frame.data.data(), net_frame.data.size(),
            net_frame.timestamp, net_frame.keyframe, net_frame.seq_no);
        {
            const double ms = std::chrono::duration<double, std::milli>(
                Clock::now() - dec_start).count();
            std::lock_guard<std::mutex> lk(stage_mu_);
            decode_sum_ms_ += ms;
            if (ms > decode_max_ms_) decode_max_ms_ = ms;
            ++decode_count_;
        }
        if (decoded_ok) {
            frames_fed++;
            session.note_decoder_accepted();
            last_fed_ts_ = net_frame.timestamp;
            if (ltr_.on_decoded(net_frame.timestamp, net_frame.keyframe, info))
                session.send_frame_ack(net_frame.timestamp);
            if (net_frame.keyframe) recovery_watch_ = -1;
            else if (recovery_watch_ >= 0) ++recovery_watch_;
        } else {
            // A heartbeat is a real P-frame re-encoded from the last capture,
            // and the frames after it predict from it.  A decoder that did
            // not take it (a full input queue on a phone) leaves the chain
            // broken just like any other frame, so it resyncs the same way.
            // It stays out of the reject count: the adaptive frame rate
            // should not fall because of a static screen.
            if (!net_frame.heartbeat) session.note_decoder_rejected();
            // Decoder rejected → flush DPB + request IDR.  Project rule:
            // any sign of corruption means we drop to clean restart.
            got_keyframe_ = false;
            platform.flush_decoder();
            ltr_.reset();
            auto now = Clock::now();
            auto since_idr_req = std::chrono::duration_cast<std::chrono::milliseconds>(
                now - last_idr_request_).count();
            if (since_idr_req > min_idr_interval_ms()) {
                session.reset_video_stream();
                session.request_idr();
                last_idr_request_ = now;
                log::warn("VIEW", "Decoder rejected frame seq=%u, dropped buffered + requested IDR + flush",
                          net_frame.seq_no);
            }
            break;  // stop feeding this batch — we just trashed state
        }
    }

    // Cursor sync: pull any fresh shape, then push current position every
    // tick so a moving cursor stays responsive even when video is static.
    if (session.state() == client::SessionState::Connected) {
        protocol::StreamInfoMessage info;
        if (session.take_new_stream_info(info)) {
            platform.set_stream_size(info.width, info.height);
            log::info("VIEW", "Stream size: %ux%u (crop)", info.width, info.height);
        }
        // VIV-50: push a freshly-arrived host display list into the monitor panel.
        std::vector<protocol::MonitorDesc> monitors;
        if (session.take_new_monitor_list(monitors)) {
            platform.set_monitor_list(monitors);
        }
        protocol::CursorShapeMessage new_shape;
        if (session.take_new_cursor_shape(new_shape)) {
            platform.upload_cursor_shape(new_shape);
        }
        if (session.has_cursor_position()) {
            platform.update_cursor_position(session.cursor_position());
        }
        // VIV-22 clipboard: GUI thread <-> session handoff via the bridge.
        if (cfg_->clipboard) {
            protocol::ClipboardMessage clip;
            if (cfg_->clipboard->take_outbound(clip)) {
                session.send_clipboard(clip);
            }
            if (session.take_new_clipboard(clip)) {
                cfg_->clipboard->push_inbound(std::move(clip));
            }
        }
    }

    const auto ren_start = Clock::now();
    int rendered = platform.render();
    if (rendered > 0) recovery_watch_ = -1;   // the recovery shows: done watching
    else if (recovery_watch_ >= RECOVERY_WATCH_FRAMES) {
        // VIV-119 safety net, see RECOVERY_WATCH_FRAMES.
        log::warn("VIEW", "No picture after a long-term-reference recovery "
                          "(%d fed) — flushing and requesting IDR", recovery_watch_);
        recovery_watch_ = -1;
        got_keyframe_   = false;
        platform.flush_decoder();
        ltr_.reset();
        session.reset_video_stream();
        session.request_idr();
        last_idr_request_ = Clock::now();
    }
    if (rendered > 0) {
        const double ms = std::chrono::duration<double, std::milli>(
            Clock::now() - ren_start).count();
        std::lock_guard<std::mutex> lk(stage_mu_);
        render_sum_ms_ += ms;
        if (ms > render_max_ms_) render_max_ms_ = ms;
        ++render_count_;
    }
    // Platforms whose render() never reports a count fall back to frames fed.
    if (rendered > 0) render_reports_ = true;
    frames_decoded_ += render_reports_ ? rendered : frames_fed;

    // FPS logging + HUD stats update.  Runs once per second by wall clock.
    auto now_check = Clock::now();
    if (std::chrono::duration_cast<std::chrono::milliseconds>(
            now_check - last_log_time_).count() >= 1000) {
        auto now = now_check;
        double window_sec = std::chrono::duration<double>(now - last_log_time_).count();
        double inst_fps = window_sec > 0
            ? (frames_decoded_ - last_log_frames_) / window_sec
            : 0.0;
        last_log_time_ = now;
        last_log_frames_ = frames_decoded_;
        double dec_avg = 0.0, dec_max = 0.0, ren_avg = 0.0, ren_max = 0.0;
        {
            std::lock_guard<std::mutex> lk(stage_mu_);
            if (decode_count_) dec_avg = decode_sum_ms_ / double(decode_count_);
            if (render_count_) ren_avg = render_sum_ms_ / double(render_count_);
            dec_max = decode_max_ms_;
            ren_max = render_max_ms_;
            decode_sum_ms_ = decode_max_ms_ = 0.0; decode_count_ = 0;
            render_sum_ms_ = render_max_ms_ = 0.0; render_count_ = 0;
        }
        log::info("VIEW", "Decoded: %llu, FPS: %.1f, RTT: %.1fms, bitrate: %u kbps, "
            "decode: %.2f/%.2f ms, render: %.2f/%.2f ms (avg/max)",
            (unsigned long long)frames_decoded_, inst_fps, session.rtt_ms(),
            session.last_bitrate_bps() / 1000,
            dec_avg, dec_max, ren_avg, ren_max);

        uint64_t arrived_now = session.receiver()
                               ? session.receiver()->frames_completed()
                               : 0;
        last_arrived_fps_ = window_sec > 0
            ? static_cast<float>((arrived_now - last_arrived_count_) / window_sec)
            : 0.0f;
        last_arrived_count_ = arrived_now;

        StatsView v{};
        v.fps          = static_cast<float>(inst_fps);
        v.arrived_fps  = last_arrived_fps_;
        v.rtt_ms       = static_cast<float>(session.rtt_ms());
        v.bitrate_kbps   = session.last_bitrate_bps() / 1000;
        v.encoding_kbps  = session.encoding_kbps();
        v.width          = session.stream_width();
        v.height         = session.stream_height();
        v.total_rejected = session.total_rejected();
        v.total_dropped  = session.total_dropped();
        if (auto* r = session.receiver()) {
            v.fec_recovered     = r->fec_recovered();
            v.fec_groups_failed = r->fec_failed();
        }
        v.target_fps = session.effective_target_fps();
        v.reject_pct = session.last_reject_pct();
        v.drop_pct   = session.last_drop_pct();
        v.audio_pps  = session.last_audio_pps();
        v.plc_pct    = session.last_plc_pct();
        // Menu header fields (VIV-74).
        std::snprintf(v.codec, sizeof(v.codec), "%s",
                      session.host_codec() == VideoCodec::H264 ? "H.264" : "HEVC");
        std::snprintf(v.transport, sizeof(v.transport), "%s", session.transport_label());
        v.session_seconds = session_started_
            ? static_cast<uint32_t>(std::chrono::duration_cast<std::chrono::seconds>(
                  now - session_start_).count())
            : 0;
        v.view_only = view_only_state(session);
        std::snprintf(v.decoder, sizeof(v.decoder), "%s",
#if defined(VIVORA_LINUX)
                      "SW HEVC"
#elif defined(VIVORA_WINDOWS)
                      "MF HW"
#elif defined(VIVORA_MACOS) || defined(VIVORA_IOS)
                      "VTB HW"
#elif defined(VIVORA_ANDROID)
                      "MediaCodec"
#else
                      "?"
#endif
        );
        platform.update_stats(v);
    }

    // Adaptive sleep: if we did real work, skip the 1ms nap and loop
    // immediately — shaves up to 1ms of jitter off render cadence at
    // 60fps.  Only sleep when the loop is genuinely idle.  In GUI mode
    // the QTimer paces us, so this sleep is harmless (timer interval
    // dominates).  Keep it for CLI parity.
    const bool did_work = frames_fed > 0 || rendered > 0;
    if (!did_work) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    return true;
}

int run_view_loop(ViewPlatform& platform, const ViewLoopConfig& cfg) {
    ViewLoopState state;
    if (!state.init(platform, cfg)) return state.exit_code();
    while (state.iter()) {}
    return state.exit_code();
}

} // namespace vivora
