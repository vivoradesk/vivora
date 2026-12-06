// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#pragma once

#ifdef VIVORA_WINDOWS

#include "client/decode/video_decoder.h"
#include <wrl/client.h>
#include <d3d11.h>
#include <queue>
#include <vector>
#include <chrono>
#include <deque>
#include <utility>

struct IMFTransform;
struct IMFDXGIDeviceManager;
struct IMFSample;
struct IMFMediaBuffer;

namespace vivora {

using Microsoft::WRL::ComPtr;

class MfDecoder : public IVideoDecoder {
public:
    MfDecoder() = default;
    ~MfDecoder() override;

    bool init(VideoCodec codec, ID3D11Device* device = nullptr) override;
    bool decode(const uint8_t* data, size_t len, uint64_t pts) override;
    bool get_frame(DecodedFrame& frame) override;
    void flush() override;
    ID3D11Device* get_device() override { return device_.Get(); }

private:
    bool create_device();
    bool create_decoder();
    bool configure_output();
    void drain_output();

    ComPtr<ID3D11Device> device_;
    ComPtr<ID3D11DeviceContext> context_;
    IMFTransform* transform_ = nullptr;
    IMFDXGIDeviceManager* device_manager_ = nullptr;
    UINT reset_token_ = 0;
    bool started_ = false;
    bool failed_ = false;  // set after any SEH crash; decoder becomes inert
    bool mf_started_ = false;  // true once MFStartup succeeded; gates MFShutdown

    // VIV-99: init() takes a COM reference on its thread; the destructor gives
    // it back -- but only on that same thread, which is where CoUninitialize
    // must run.  The threaded pipeline recreates the decoder on its decode
    // thread for every hard recovery, and each one used to leak a reference.
    bool  com_inited_ = false;
    unsigned long com_thread_ = 0;

    // VIV-99: input samples are reused instead of an IMFSample + memory
    // buffer + its allocation per frame.  A sample is only reused once the
    // MFT has let go of it (our reference is the only one left).
    struct InputSlot {
        IMFSample*      sample = nullptr;
        IMFMediaBuffer* buffer = nullptr;
        DWORD           capacity = 0;
    };
    static constexpr int kInputSlots = 4;
    InputSlot input_slots_[kInputSlots];
    int next_input_slot_ = 0;
    IMFSample* acquire_input_sample(const uint8_t* data, size_t len);
    VideoCodec codec_ = VideoCodec::HEVC;
    std::vector<uint8_t> sps_fix_buf_;   // keyframe with a rewritten SPS (VIV-190)
    bool sps_fix_logged_ = false;

    std::queue<DecodedFrame> output_frames_;

    // Decoder hold-back diagnostics: how long (and how many inputs) a
    // picture sits inside the MFT between ProcessInput and its output.
    void note_fed(uint64_t pts);
    void note_out(uint64_t pts);
    std::deque<std::pair<uint64_t, std::chrono::steady_clock::time_point>> fed_;
    double   hold_sum_ms_ = 0, hold_max_ms_ = 0;
    uint32_t hold_n_ = 0, hold_depth_max_ = 0;
    std::chrono::steady_clock::time_point hold_window_{};
};

} // namespace vivora

#endif // VIVORA_WINDOWS
