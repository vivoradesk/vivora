// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#if defined(__APPLE__)

#include "client/decode/apple_sample_builder.h"

#include "common/utils/log.h"

#include <cstdlib>
#include <cstring>

namespace vivora::client {

namespace {

const char* TAG = "APPLE_DEC";

constexpr int HEVC_NAL_VPS = 32;
constexpr int HEVC_NAL_SPS = 33;
constexpr int HEVC_NAL_PPS = 34;
constexpr int H264_NAL_SPS = 7;
constexpr int H264_NAL_PPS = 8;

int hevc_nal_type(const uint8_t* nal, size_t len) { return len ? (nal[0] >> 1) & 0x3F : -1; }
int h264_nal_type(const uint8_t* nal, size_t len) { return len ? nal[0] & 0x1F : -1; }

struct NalUnit {
    const uint8_t* data;
    size_t size;
};

// Split an Annex-B buffer into NAL units, start codes (3 or 4 bytes) removed.
std::vector<NalUnit> split_annexb(const uint8_t* data, size_t total) {
    std::vector<NalUnit> out;
    auto find_sc = [&](size_t from) -> size_t {
        for (size_t j = from; j + 2 < total; ++j) {
            if (data[j] == 0 && data[j + 1] == 0) {
                if (data[j + 2] == 1) return j;
                if (j + 3 < total && data[j + 2] == 0 && data[j + 3] == 1) return j;
            }
        }
        return total;
    };
    size_t i = find_sc(0);
    while (i < total) {
        const size_t sc_len = (i + 3 < total && data[i + 2] == 0) ? 4 : 3;
        const size_t start = i + sc_len;
        const size_t next = find_sc(start);
        if (start < next) out.push_back({data + start, next - start});
        i = next;
    }
    return out;
}

} // namespace

AppleSampleBuilder::~AppleSampleBuilder() {
    if (format_) CFRelease(format_);
}

void AppleSampleBuilder::set_codec(VideoCodec codec) {
    if (codec_ == codec) return;
    codec_ = codec;
    reset();
}

void AppleSampleBuilder::reset() {
    if (format_) {
        CFRelease(format_);
        format_ = nullptr;
    }
    vps_.clear();
    sps_.clear();
    pps_.clear();
}

bool AppleSampleBuilder::build_format() {
    const bool hevc = codec_ == VideoCodec::HEVC;
    OSStatus st;
    CMVideoFormatDescriptionRef desc = nullptr;
    if (hevc) {
        const uint8_t* params[3] = {vps_.data(), sps_.data(), pps_.data()};
        const size_t sizes[3]    = {vps_.size(), sps_.size(), pps_.size()};
        st = CMVideoFormatDescriptionCreateFromHEVCParameterSets(
            kCFAllocatorDefault, 3, params, sizes, 4, nullptr, &desc);
    } else {
        const uint8_t* params[2] = {sps_.data(), pps_.data()};
        const size_t sizes[2]    = {sps_.size(), pps_.size()};
        st = CMVideoFormatDescriptionCreateFromH264ParameterSets(
            kCFAllocatorDefault, 2, params, sizes, 4, &desc);
    }
    if (st != noErr || !desc) {
        log::error(TAG, "Format description from parameter sets failed: %d (%s)",
                   (int)st, hevc ? "HEVC" : "H264");
        return false;
    }
    format_ = desc;

    const CMVideoDimensions dims = CMVideoFormatDescriptionGetDimensions(desc);
    width_.store(static_cast<uint32_t>(dims.width), std::memory_order_relaxed);
    height_.store(static_cast<uint32_t>(dims.height), std::memory_order_relaxed);

    bool hdr = false;
    auto tfn = static_cast<CFStringRef>(CMFormatDescriptionGetExtension(
        desc, kCMFormatDescriptionExtension_TransferFunction));
    if (tfn && (CFEqual(tfn, kCMFormatDescriptionTransferFunction_SMPTE_ST_2084_PQ)
                || CFEqual(tfn, kCMFormatDescriptionTransferFunction_ITU_R_2100_HLG)))
        hdr = true;
    is_hdr_.store(hdr, std::memory_order_relaxed);

    // Colour diagnostics (VIV-84): the host encodes SDR as full range; if
    // that flag does not survive into the format, the layer decodes as video
    // range and the picture comes out crushed.
    auto fr  = static_cast<CFBooleanRef>(CMFormatDescriptionGetExtension(
        desc, kCMFormatDescriptionExtension_FullRangeVideo));
    auto pri = static_cast<CFStringRef>(CMFormatDescriptionGetExtension(
        desc, kCMFormatDescriptionExtension_ColorPrimaries));
    auto mat = static_cast<CFStringRef>(CMFormatDescriptionGetExtension(
        desc, kCMFormatDescriptionExtension_YCbCrMatrix));
    char pri_s[64] = "unset", mat_s[64] = "unset";
    if (pri) CFStringGetCString(pri, pri_s, sizeof(pri_s), kCFStringEncodingUTF8);
    if (mat) CFStringGetCString(mat, mat_s, sizeof(mat_s), kCFStringEncodingUTF8);
    log::info(TAG, "%s format ready: %dx%d%s, full_range=%s primaries=%s matrix=%s",
              hevc ? "HEVC" : "H264", dims.width, dims.height, hdr ? " HDR" : "",
              fr ? (CFBooleanGetValue(fr) ? "yes" : "no") : "unset", pri_s, mat_s);
    return true;
}

CMSampleBufferRef AppleSampleBuilder::build(const uint8_t* data, size_t len,
                                            uint64_t pts_us, bool keyframe,
                                            Events* events) {
    if (events) *events = Events{};
    const auto nals = split_annexb(data, len);
    if (nals.empty()) return nullptr;
    const bool hevc = codec_ == VideoCodec::HEVC;

    if (keyframe) {
        std::vector<uint8_t> nvps, nsps, npps;
        for (const auto& n : nals) {
            const int t = hevc ? hevc_nal_type(n.data, n.size) : h264_nal_type(n.data, n.size);
            if (hevc && t == HEVC_NAL_VPS) nvps.assign(n.data, n.data + n.size);
            else if (t == (hevc ? HEVC_NAL_SPS : H264_NAL_SPS)) nsps.assign(n.data, n.data + n.size);
            else if (t == (hevc ? HEVC_NAL_PPS : H264_NAL_PPS)) npps.assign(n.data, n.data + n.size);
        }
        bool changed = false;
        auto adopt = [&changed](std::vector<uint8_t>& cur, std::vector<uint8_t>& fresh) {
            if (!fresh.empty() && fresh != cur) {
                cur = std::move(fresh);
                changed = true;
            }
        };
        adopt(vps_, nvps);
        adopt(sps_, nsps);
        adopt(pps_, npps);
        if (changed && format_) {
            // New geometry or colour (host switched displays, VIV-50): samples
            // under the old description would freeze the layer.
            log::info(TAG, "Parameter sets changed mid-stream — rebuilding the format");
            CFRelease(format_);
            format_ = nullptr;
            if (events) events->params_replaced = true;
        }
        const bool have_all = hevc ? (!vps_.empty() && !sps_.empty() && !pps_.empty())
                                   : (!sps_.empty() && !pps_.empty());
        if (have_all && !format_) {
            if (!build_format()) return nullptr;
            if (events) events->format_built = true;
        }
    }
    if (!format_) return nullptr;

    // Length-prefixed payload, parameter sets left out (they live in the
    // format description).
    scratch_.clear();
    scratch_.reserve(len);
    for (const auto& n : nals) {
        const int t = hevc ? hevc_nal_type(n.data, n.size) : h264_nal_type(n.data, n.size);
        if (hevc ? (t == HEVC_NAL_VPS || t == HEVC_NAL_SPS || t == HEVC_NAL_PPS)
                 : (t == H264_NAL_SPS || t == H264_NAL_PPS))
            continue;
        const auto sz = static_cast<uint32_t>(n.size);
        const uint8_t be[4] = {uint8_t(sz >> 24), uint8_t(sz >> 16), uint8_t(sz >> 8), uint8_t(sz)};
        scratch_.insert(scratch_.end(), be, be + 4);
        scratch_.insert(scratch_.end(), n.data, n.data + n.size);
    }
    if (scratch_.empty()) return nullptr;

    // CoreMedia takes ownership of a malloc'd block and free()s it.
    void* mem = std::malloc(scratch_.size());
    if (!mem) return nullptr;
    std::memcpy(mem, scratch_.data(), scratch_.size());
    CMBlockBufferRef block = nullptr;
    OSStatus st = CMBlockBufferCreateWithMemoryBlock(
        kCFAllocatorDefault, mem, scratch_.size(), kCFAllocatorMalloc, nullptr,
        0, scratch_.size(), 0, &block);
    if (st != noErr || !block) {
        log::error(TAG, "CMBlockBufferCreateWithMemoryBlock failed: %d", (int)st);
        std::free(mem);
        return nullptr;
    }

    CMSampleTimingInfo timing = {};
    timing.duration              = kCMTimeInvalid;
    timing.presentationTimeStamp = CMTimeMake(static_cast<int64_t>(pts_us), 1'000'000);
    timing.decodeTimeStamp       = kCMTimeInvalid;
    const size_t sample_size = scratch_.size();
    CMSampleBufferRef sample = nullptr;
    st = CMSampleBufferCreateReady(kCFAllocatorDefault, block, format_, 1, 1, &timing,
                                   1, &sample_size, &sample);
    CFRelease(block);
    if (st != noErr || !sample) {
        log::error(TAG, "CMSampleBufferCreateReady failed: %d", (int)st);
        return nullptr;
    }

    // Show as soon as decoded; non-keyframes depend on earlier pictures.
    CFArrayRef att = CMSampleBufferGetSampleAttachmentsArray(sample, true);
    if (att && CFArrayGetCount(att) > 0) {
        auto dict = (CFMutableDictionaryRef)CFArrayGetValueAtIndex(att, 0);
        CFDictionarySetValue(dict, kCMSampleAttachmentKey_DisplayImmediately, kCFBooleanTrue);
        if (!keyframe) CFDictionarySetValue(dict, kCMSampleAttachmentKey_NotSync, kCFBooleanTrue);
    }
    return sample;
}

} // namespace vivora::client

#endif // __APPLE__
