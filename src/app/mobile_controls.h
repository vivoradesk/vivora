// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#pragma once

#include "app/chat_bridge.h"
#include "app/clipboard_bridge.h"
#include "app/view_platform.h"
#include "common/protocol/monitor_info.h"

#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace vivora {

// The phone apps' in-stream menu (VIV-172), between the UI thread and the
// session thread.  The view loop runs on its own thread there, and the
// MenuActions it hands out touch the session, so they must run on that
// thread: the UI queues a command here, and the platform runs the queue
// from pump_events().  The other way, what the menu shows (connection
// info, the host's screens, the host's clipboard) is kept here for the UI
// to read whenever it likes.
//
// Desktop viewers don't need this: their menu runs inside pump_events().
class MobileControls {
public:
    // Quality presets mapped to the viewing caps (VIV-67).
    enum class Quality { Auto = 0, DataSaver = 1 };
    static constexpr uint16_t kDataSaverFps  = 30;
    static constexpr uint32_t kDataSaverKbps = 2000;
    // In the background (VIV-171): enough to keep the session alive.
    static constexpr uint16_t kBackgroundFps  = 2;
    static constexpr uint32_t kBackgroundKbps = 300;

    MobileControls()
        : clipboard_(std::make_shared<ClipboardBridge>()), chat_(std::make_shared<ChatBridge>()) {}

    // Go into ViewLoopConfig::clipboard and ::chat.
    std::shared_ptr<ClipboardBridge> clipboard() const { return clipboard_; }
    std::shared_ptr<ChatBridge> chat() const { return chat_; }

    // ---- UI thread ----

    void set_view_only(bool on) {
        post([on](const MenuActions& a) { if (a.set_view_only) a.set_view_only(on); });
    }
    void set_muted(bool m) {
        std::lock_guard<std::mutex> lk(mu_);
        muted_ = m;
        commands_.push_back([m](const MenuActions& a) { if (a.set_muted) a.set_muted(m); });
    }
    void set_quality(Quality q) {
        const bool saver = q == Quality::DataSaver;
        {
            std::lock_guard<std::mutex> lk(mu_);
            quality_ = q;
        }
        post([saver](const MenuActions& a) {
            if (a.set_fps_cap) a.set_fps_cap(saver ? kDataSaverFps : 0);
            if (a.set_bitrate_cap_kbps) a.set_bitrate_cap_kbps(saver ? kDataSaverKbps : 0);
        });
    }
    // The app went to the background (true) or came back (VIV-171).  While
    // away nobody sees the picture or hears the sound: the stream drops to
    // a trickle that keeps the session warm, and the sound goes quiet.
    // Coming back restores the chosen quality and mute.
    void set_background(bool away) {
        bool muted;
        Quality q;
        {
            std::lock_guard<std::mutex> lk(mu_);
            muted = muted_;
            q = quality_;
        }
        const bool saver = q == Quality::DataSaver;
        post([away, muted, saver](const MenuActions& a) {
            if (a.set_fps_cap) a.set_fps_cap(away ? kBackgroundFps : saver ? kDataSaverFps : 0);
            if (a.set_bitrate_cap_kbps)
                a.set_bitrate_cap_kbps(away ? kBackgroundKbps : saver ? kDataSaverKbps : 0);
            if (a.set_muted) a.set_muted(away || muted);
        });
    }
    // The phone's network changed (VIV-171).
    void network_changed() {
        post([](const MenuActions& a) { if (a.network_changed) a.network_changed(); });
    }
    void request_monitors() {
        post([](const MenuActions& a) { if (a.request_monitors) a.request_monitors(); });
    }
    void select_monitor(uint32_t index) {
        post([index](const MenuActions& a) { if (a.select_monitor) a.select_monitor(index); });
    }
    // Put text on the host's clipboard.
    void send_clipboard(const std::string& text) {
        protocol::ClipboardMessage m;
        m.mime = protocol::ClipboardMessage::text_mime();
        m.data.assign(text.begin(), text.end());
        if (m.data.size() > protocol::ClipboardMessage::MAX_PAYLOAD)
            m.data.resize(protocol::ClipboardMessage::MAX_PAYLOAD);
        clipboard_->push_outbound(std::move(m));
    }
    // Text the host copied since the last call; false if none.
    bool take_host_clipboard(std::string* text) {
        protocol::ClipboardMessage m;
        if (!clipboard_->take_inbound(m)) return false;
        text->assign(m.data.begin(), m.data.end());
        return true;
    }

    // Chat with the person at the host (VIV-153).
    void send_chat(const std::string& text) { chat_->push_outbound(text); }
    // The host's lines since the last call; `from` empty = the person there.
    std::vector<ChatBridge::Line> take_chat() { return chat_->take_inbound(); }

    StatsView stats() const {
        std::lock_guard<std::mutex> lk(mu_);
        return stats_;
    }
    // Bumped each time a new list arrives, so the UI knows to redraw.
    uint32_t monitors_version() const {
        std::lock_guard<std::mutex> lk(mu_);
        return monitors_version_;
    }
    std::vector<protocol::MonitorDesc> monitors() const {
        std::lock_guard<std::mutex> lk(mu_);
        return monitors_;
    }
    bool muted() const {
        std::lock_guard<std::mutex> lk(mu_);
        return muted_;
    }
    Quality quality() const {
        std::lock_guard<std::mutex> lk(mu_);
        return quality_;
    }

    // Before the session starts: the caps it opens with.
    void set_initial_quality(Quality q) {
        std::lock_guard<std::mutex> lk(mu_);
        quality_ = q;
    }
    uint16_t initial_fps_cap() const { return quality() == Quality::DataSaver ? kDataSaverFps : 0; }
    uint32_t initial_kbps_cap() const { return quality() == Quality::DataSaver ? kDataSaverKbps : 0; }

    // ---- session thread (the platform forwards these) ----

    void set_actions(const MenuActions& a) {
        std::lock_guard<std::mutex> lk(mu_);
        actions_ = a;
    }
    void set_stats(const StatsView& s) {
        std::lock_guard<std::mutex> lk(mu_);
        stats_ = s;
    }
    void set_monitors(const std::vector<protocol::MonitorDesc>& m) {
        std::lock_guard<std::mutex> lk(mu_);
        monitors_ = m;
        ++monitors_version_;
    }
    // From pump_events().
    void run_pending() {
        std::deque<std::function<void(const MenuActions&)>> batch;
        MenuActions a;
        {
            std::lock_guard<std::mutex> lk(mu_);
            batch.swap(commands_);
            a = actions_;
        }
        for (auto& c : batch) c(a);
    }

private:
    void post(std::function<void(const MenuActions&)> c) {
        std::lock_guard<std::mutex> lk(mu_);
        commands_.push_back(std::move(c));
    }

    std::shared_ptr<ClipboardBridge> clipboard_;
    std::shared_ptr<ChatBridge> chat_;
    mutable std::mutex mu_;
    MenuActions actions_;
    std::deque<std::function<void(const MenuActions&)>> commands_;
    StatsView stats_;
    std::vector<protocol::MonitorDesc> monitors_;
    uint32_t monitors_version_ = 0;
    bool muted_ = false;
    Quality quality_ = Quality::Auto;
};

} // namespace vivora
