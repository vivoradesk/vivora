// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#pragma once
#ifdef VIVORA_WINDOWS

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include "app/view_platform.h"
#include "app/windows_video_pipeline.h"
#include "client/decode/video_decoder.h"
#include "client/render/stream_window.h"
#include <QApplication>
#include <memory>

class WindowsViewPlatform : public vivora::ViewPlatform {
public:
    bool init(int argc, char* argv[], const char* host_ip, uint16_t port);

    void set_input_callback(InputCallback cb) override;
    bool pump_events() override;
    bool init_decoder(vivora::VideoCodec codec) override;
    bool decode(const uint8_t* data, size_t len,
                uint32_t timestamp, bool keyframe,
                uint16_t seq_no) override;
    int  render() override;
    void flush_decoder() override;
    void upload_cursor_shape(const vivora::protocol::CursorShapeMessage& shape) override;
    void update_cursor_position(const vivora::protocol::CursorPositionMessage& pos) override;
    void set_stream_size(uint32_t width, uint32_t height) override;
    void update_stats(const vivora::StatsView& stats) override;
    void set_status(const char* text) override;
    void set_menu_actions(const vivora::MenuActions& actions) override;
    QWidget* overlay_anchor() override;
    void set_file_drop_callback(FileDropCallback cb) override;
    vivora::IVideoPipeline* video_pipeline() override;
    void set_monitor_list(const std::vector<vivora::protocol::MonitorDesc>& monitors) override;
    void shutdown() override;

private:
    std::unique_ptr<QApplication> app_;
    std::unique_ptr<vivora::StreamWindow> window_;
    std::unique_ptr<vivora::IVideoDecoder> decoder_;
    vivora::VideoCodec                     codec_ = vivora::VideoCodec::HEVC;
    // Threaded pipeline (VIV-84) — created lazily by video_pipeline() when
    // VIVORA_PIPELINE=threaded; the serial decoder_ above stays unused then.
    std::unique_ptr<vivora::WindowsVideoPipeline> pipeline_;
    bool renderer_ready_ = false;
    // Geometry the renderer was built for — a monitor switch (VIV-50) changes
    // the decoded size mid-session and forces a renderer rebuild.
    uint32_t renderer_w_ = 0;
    uint32_t renderer_h_ = 0;
    // Latest crop dims from the host — applied to the window whenever the
    // renderer becomes ready (StreamInfo may arrive before the first frame).
    uint32_t pending_stream_w_ = 0;
    uint32_t pending_stream_h_ = 0;
};

#endif // VIVORA_WINDOWS
