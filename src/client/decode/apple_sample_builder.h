// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#pragma once

#if defined(__APPLE__)

#include "common/codec/video_codec.h"

#include <CoreMedia/CoreMedia.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace vivora::client {

// Turns the Annex-B frames Vivora puts on the wire into CMSampleBuffers that
// an AVSampleBufferDisplayLayer can decode and show.  Shared by the macOS
// viewer and the iOS viewer (VIV-37): both hand compressed samples to the
// layer and let it run VideoToolbox, so the only codec work on our side is
// this repackaging.
//
//   * keyframes carry VPS/SPS/PPS (HEVC) or SPS/PPS (H.264); the format
//     description is built from them, and rebuilt when a keyframe brings
//     different ones (the host switched displays or resolution);
//   * every other NAL unit is re-framed from start codes to 4-byte
//     big-endian lengths (AVCC/HVCC), which is what CoreMedia wants.
//
// Not thread-safe: owned by whichever thread feeds the layer.  is_hdr() and
// the stream size may be read from any thread.
class AppleSampleBuilder {
public:
    AppleSampleBuilder() = default;
    ~AppleSampleBuilder();

    AppleSampleBuilder(const AppleSampleBuilder&) = delete;
    AppleSampleBuilder& operator=(const AppleSampleBuilder&) = delete;

    // Codec of the frames that follow.  A change drops the parameter sets.
    void set_codec(VideoCodec codec);
    VideoCodec codec() const { return codec_; }

    // Forget the parameter sets and format description: the next keyframe
    // starts over.  Called on every decoder flush.
    void reset();

    // What happened to the format while building the last sample.
    struct Events {
        bool format_built    = false;  // a new format description was made
        bool params_replaced = false;  // ...because a keyframe brought new
                                       // parameter sets mid-stream: whatever
                                       // the layer still queues is stale
    };

    // Repackage one frame.  Returns a +1 CMSampleBufferRef the caller
    // releases, or nullptr when the frame cannot be shown: no format yet
    // (a non-keyframe before the first keyframe), or a CoreMedia failure.
    CMSampleBufferRef build(const uint8_t* data, size_t len, uint64_t pts_us,
                            bool keyframe, Events* events = nullptr);

    bool have_format() const { return format_ != nullptr; }
    CMVideoFormatDescriptionRef format() const { return format_; }

    // PQ or HLG transfer function in the current format.
    bool is_hdr() const { return is_hdr_.load(std::memory_order_relaxed); }

    // Coded size of the current format (0 until the first keyframe).
    uint32_t width()  const { return width_.load(std::memory_order_relaxed); }
    uint32_t height() const { return height_.load(std::memory_order_relaxed); }

private:
    bool build_format();

    VideoCodec codec_ = VideoCodec::HEVC;
    std::vector<uint8_t> vps_, sps_, pps_;
    CMVideoFormatDescriptionRef format_ = nullptr;
    std::atomic<bool>     is_hdr_{false};
    std::atomic<uint32_t> width_{0};
    std::atomic<uint32_t> height_{0};
    std::vector<uint8_t>  scratch_;
};

} // namespace vivora::client

#endif // __APPLE__
