// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#pragma once

#ifdef VIVORA_LINUX

#include "common/codec/video_codec.h"
#include "host/encode/linux_encoder.h"
#include <cstdint>
#include <memory>
#include <vector>

struct AVBufferRef;
struct AVCodecContext;
struct AVFrame;
struct AVPacket;
struct SwsContext;

namespace vivora::host {

class EglNv12Converter;

// VAAPI hardware H.264/HEVC encoder driven through libavcodec's
// h264_vaapi / hevc_vaapi wrappers.
//
// Two ways in:
//   DMA-BUF (VIV-197, zero-copy): the compositor's RGB buffer is converted
//     on the GPU into an NV12 surface from the encoder's pool, and that
//     surface is encoded.  The pixels never touch the CPU.  The conversion
//     runs on VAAPI's video-processing engine (VPP) where the driver has
//     one, otherwise in a GLES shader (EglNv12Converter).
//   SHM (fallback): CPU BGRx → swscale NV12 → av_hwframe_transfer_data
//     upload → encode.  Used when the compositor won't hand out DMA-BUFs
//     or this driver can't import them.
class VaapiEncoder : public ILinuxEncoder {
public:
    // Config / Packet are shared across the Linux backends — see
    // ILinuxEncoder.  Aliased here so the existing .cpp keeps referring to
    // VaapiEncoder::Config / ::Packet unchanged.
    using Config = ILinuxEncoder::Config;
    using Packet = ILinuxEncoder::Packet;

    VaapiEncoder();
    ~VaapiEncoder() override;

    VaapiEncoder(const VaapiEncoder&) = delete;
    VaapiEncoder& operator=(const VaapiEncoder&) = delete;

    bool init(const Config& cfg) override;
    void shutdown() override;

    // Push a CPU-side NV12 frame (Y plane + interleaved UV).  Strides may
    // be larger than width / (width) respectively; rows are read at the
    // given pitch.  pts_us is the display-time timestamp.
    bool encode_nv12(const uint8_t* y_data, int y_stride,
                     const uint8_t* uv_data, int uv_stride,
                     uint64_t pts_us);

    // Push a CPU-side BGRx/BGRA frame; the encoder performs the
    // BGR→NV12 colour conversion internally via swscale before upload.
    // Convenience for the PipeWire SHM path which delivers BGRx.
    bool encode_bgrx(const uint8_t* bgrx_data, int stride, uint64_t pts_us) override;

    // Zero-copy path: import + VPP colour conversion on the GPU.
    bool supports_dmabuf() const override { return true; }
    bool encode_dmabuf(const DmaBufFrame& frame, uint64_t pts_us) override;

    // Re-encode the last frame previously fed via encode_nv12/encode_bgrx.
    // The cached NV12 staging frame is re-uploaded to the VAAPI surface
    // and sent through the encoder again with a fresh PTS — used by the
    // host_loop static-screen heartbeat to keep the wire cadence steady
    // when capture is silent.  Cheap: ~1.5 bpp upload, no sws_scale, no
    // BGRx snapshot.  Returns false until the first real frame arrives.
    bool reencode_last(uint64_t pts_us) override;

    // Pull next encoded packet (one NAL unit access-unit at a time).
    // Returns false when the encoder has no output ready right now.
    bool get_packet(Packet& out) override;

    // Force an IDR on the next encoded frame.
    void request_idr() override { idr_requested_ = true; }

    void set_bitrate(int bps) override;

    int width()  const override { return cfg_.width; }
    int height() const override { return cfg_.height; }

    const char* backend_name() const override { return "VAAPI"; }

private:
    Config         cfg_{};
    AVBufferRef*   hw_device_ctx_ = nullptr;
    AVBufferRef*   hw_frames_ctx_ = nullptr;
    AVCodecContext* ctx_ = nullptr;
    AVFrame*       sw_frame_ = nullptr;   // NV12 staging
    AVFrame*       hw_frame_ = nullptr;   // VAAPI surface bound to ctx_
    AVPacket*      pkt_ = nullptr;
    SwsContext*    sws_bgrx_to_nv12_ = nullptr;
    bool           idr_requested_ = false;
    int64_t        frame_idx_ = 0;
    // True once a real frame has been written into sw_frame_ — guards
    // reencode_last() from sending an uninitialised surface.
    bool           sw_frame_has_data_ = false;

    // ---- DMA-BUF path (VIV-197) ----
    // VA handles are plain unsigned ints / void*; kept as such so this
    // header doesn't pull in <va/va.h>.
    bool send_hw(AVFrame* frame);
    // Pick the GPU converter on first use: VPP, then the GLES shader.
    // VIVORA_ZC_CONVERT=vpp|egl forces one.  False when neither works.
    bool ensure_converter();
    bool ensure_vpp();
    bool vpp_convert(const DmaBufFrame& f, uint32_t dst_surface);
    uint32_t import_dmabuf(const DmaBufFrame& f);   // VA_INVALID_SURFACE on failure
    void drop_imports();

    void*    va_dpy_ = nullptr;          // borrowed from hw_device_ctx_
    uint32_t vpp_config_ = 0xffffffff;   // VA_INVALID_ID
    uint32_t vpp_context_ = 0xffffffff;
    struct Import {
        int      fd = -1;
        uint32_t offset = 0, stride = 0, drm_format = 0;
        uint64_t modifier = 0;
        uint32_t surface = 0xffffffff;   // VA_INVALID_SURFACE
    };
    std::vector<Import> imports_;
    enum class ZeroCopy { Unknown, Vpp, Egl, None };
    ZeroCopy zero_copy_ = ZeroCopy::Unknown;
    std::unique_ptr<EglNv12Converter> egl_;
    bool egl_tried_ = false;   // the shader converter gets one chance per session
    uint32_t imports_generation_ = 0;
    // The NV12 surface last produced by VPP; the heartbeat re-sends it.
    // Null while frames come in through the SHM path.
    AVFrame* last_hw_ = nullptr;
};

} // namespace vivora::host

#endif // VIVORA_LINUX
