// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#ifdef VIVORA_LINUX

#include "host/encode/vaapi_encoder.h"
#include "host/encode/egl_nv12_converter.h"
#include "common/utils/log.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_vaapi.h>
#include <libavutil/imgutils.h>
#include <libavutil/opt.h>
#include <libswscale/swscale.h>
}

#include <va/va.h>
#include <va/va_drmcommon.h>
#include <va/va_vpp.h>

#include <cstdlib>
#include <cstring>
#include <sys/types.h>
#include <unistd.h>

namespace vivora::host {

namespace {
constexpr const char* TAG = "VAENC";

// DRM fourccs of the single-plane RGB layouts PipeWire hands out, spelled
// out so this file doesn't need libdrm's headers.
constexpr uint32_t drm_fourcc(char a, char b, char c, char d) {
    return uint32_t(uint8_t(a)) | (uint32_t(uint8_t(b)) << 8)
         | (uint32_t(uint8_t(c)) << 16) | (uint32_t(uint8_t(d)) << 24);
}
constexpr uint32_t kDrmXRGB8888 = drm_fourcc('X', 'R', '2', '4');
constexpr uint32_t kDrmARGB8888 = drm_fourcc('A', 'R', '2', '4');
constexpr uint32_t kDrmXBGR8888 = drm_fourcc('X', 'B', '2', '4');
constexpr uint32_t kDrmABGR8888 = drm_fourcc('A', 'B', '2', '4');

// DRM names the packed pixel by its 32-bit value, VA by byte order in
// memory: XRGB8888 (little-endian) is bytes B,G,R,X = VA's BGRX.
uint32_t va_fourcc_for_drm(uint32_t drm) {
    switch (drm) {
    case kDrmXRGB8888: return VA_FOURCC_BGRX;
    case kDrmARGB8888: return VA_FOURCC_BGRA;
    case kDrmXBGR8888: return VA_FOURCC_RGBX;
    case kDrmABGR8888: return VA_FOURCC_RGBA;
    default:           return 0;
    }
}

// Imports are cached per PipeWire buffer; the compositor cycles through a
// handful.  Anything past this means the cache isn't being invalidated and
// is better flushed than grown.
constexpr size_t kMaxImports = 16;

constexpr uint64_t kDrmModInvalid = 0x00ffffffffffffffULL;
} // namespace

VaapiEncoder::VaapiEncoder() = default;

VaapiEncoder::~VaapiEncoder() {
    shutdown();
}

void VaapiEncoder::shutdown() {
    if (last_hw_)          { av_frame_free(&last_hw_); }
    egl_.reset();
    egl_tried_ = false;
    zero_copy_ = ZeroCopy::Unknown;
    drop_imports();
    if (va_dpy_) {
        VADisplay dpy = static_cast<VADisplay>(va_dpy_);
        if (vpp_context_ != VA_INVALID_ID) vaDestroyContext(dpy, vpp_context_);
        if (vpp_config_  != VA_INVALID_ID) vaDestroyConfig(dpy, vpp_config_);
        vpp_context_ = VA_INVALID_ID;
        vpp_config_  = VA_INVALID_ID;
        va_dpy_ = nullptr;
    }
    if (sws_bgrx_to_nv12_) { sws_freeContext(sws_bgrx_to_nv12_); sws_bgrx_to_nv12_ = nullptr; }
    if (pkt_)              { av_packet_free(&pkt_); }
    if (hw_frame_)         { av_frame_free(&hw_frame_); }
    if (sw_frame_)         { av_frame_free(&sw_frame_); }
    if (ctx_)              { avcodec_free_context(&ctx_); }
    if (hw_frames_ctx_)    { av_buffer_unref(&hw_frames_ctx_); }
    if (hw_device_ctx_)    { av_buffer_unref(&hw_device_ctx_); }
}

bool VaapiEncoder::init(const Config& cfg) {
    cfg_ = cfg;
    if (cfg_.width <= 0 || cfg_.height <= 0) {
        log::error(TAG, "init: bad dims %dx%d", cfg_.width, cfg_.height);
        return false;
    }
    if (cfg_.bitrate_bps <= 0) {
        // Sensible default if caller didn't set: ~bpp 0.1 at 60fps.
        cfg_.bitrate_bps = static_cast<int>(
            static_cast<int64_t>(cfg_.width) * cfg_.height * 60 / 10);
    }

    // 1. Open the VAAPI device.
    int rc = av_hwdevice_ctx_create(&hw_device_ctx_, AV_HWDEVICE_TYPE_VAAPI,
                                    cfg_.drm_node, nullptr, 0);
    if (rc < 0) {
        log::error(TAG, "av_hwdevice_ctx_create(%s) failed: %d", cfg_.drm_node, rc);
        return false;
    }
    va_dpy_ = reinterpret_cast<AVVAAPIDeviceContext*>(
        reinterpret_cast<AVHWDeviceContext*>(hw_device_ctx_->data)->hwctx)->display;
    log::info(TAG, "VAAPI device opened: %s (codec=%s, %dx%d @ %dfps)",
              cfg_.drm_node,
              cfg_.codec == VideoCodec::HEVC ? "hevc" : "h264",
              cfg_.width, cfg_.height, cfg_.fps);

    // 2. Build a hwframes pool — NV12 surfaces sized for the encoder.
    hw_frames_ctx_ = av_hwframe_ctx_alloc(hw_device_ctx_);
    if (!hw_frames_ctx_) { log::error(TAG, "hwframe_ctx_alloc failed"); return false; }
    auto* frames_ctx = reinterpret_cast<AVHWFramesContext*>(hw_frames_ctx_->data);
    frames_ctx->format    = AV_PIX_FMT_VAAPI;       // hw surface
    frames_ctx->sw_format = AV_PIX_FMT_NV12;        // backing pixel layout
    frames_ctx->width     = cfg_.width;
    frames_ctx->height    = cfg_.height;
    // The DMA-BUF path takes a fresh surface per frame while the encoder
    // still holds the previous ones (plus the heartbeat's copy), so the
    // pool needs some slack over the encoder's own async depth.
    frames_ctx->initial_pool_size = 8;
    rc = av_hwframe_ctx_init(hw_frames_ctx_);
    if (rc < 0) { log::error(TAG, "hwframe_ctx_init failed: %d", rc); return false; }

    // 3. Pick the codec.
    const AVCodec* codec = nullptr;
    if (cfg_.codec == VideoCodec::HEVC) {
        codec = avcodec_find_encoder_by_name("hevc_vaapi");
    } else {
        codec = avcodec_find_encoder_by_name("h264_vaapi");
    }
    if (!codec) {
        log::error(TAG, "VAAPI %s encoder not found in this libavcodec build",
                   cfg_.codec == VideoCodec::HEVC ? "hevc" : "h264");
        return false;
    }

    // 4. Build the encoder context.
    ctx_ = avcodec_alloc_context3(codec);
    if (!ctx_) { log::error(TAG, "alloc_context3 failed"); return false; }
    ctx_->width        = cfg_.width;
    ctx_->height       = cfg_.height;
    ctx_->pix_fmt      = AV_PIX_FMT_VAAPI;
    ctx_->time_base    = AVRational{1, 1'000'000};   // microseconds
    ctx_->framerate    = AVRational{cfg_.fps, 1};
    ctx_->bit_rate     = cfg_.bitrate_bps;
    ctx_->rc_max_rate  = cfg_.bitrate_bps;
    ctx_->rc_min_rate  = cfg_.bitrate_bps;
    ctx_->rc_buffer_size = cfg_.bitrate_bps;          // 1s VBV — same shape as NVENC/QSV/AMF
    ctx_->gop_size     = cfg_.fps * 30;               // ~30s GOP, on-demand IDR via request_idr()
    ctx_->max_b_frames = 0;                           // no B-frames — kills latency
    ctx_->hw_frames_ctx = av_buffer_ref(hw_frames_ctx_);
    if (!ctx_->hw_frames_ctx) { log::error(TAG, "buffer_ref failed"); return false; }

    // VAAPI driver-specific tuning.  These keys are recognised by both
    // hevc_vaapi and h264_vaapi.
    av_opt_set(ctx_->priv_data, "rc_mode", "CBR", 0);

    // low_power=1 is REQUIRED on Intel Gen11+ iGPUs (UHD Xe, Iris Xe,
    // Arc) for H.264 — the full-quality VAEntrypointEncSlice was
    // dropped, leaving only VAEntrypointEncSliceLP.  Without this
    // flag ffmpeg silently falls back to software encode and we get
    // 100-300ms per frame instead of 5-10.  Verify with
    //   vainfo --device /dev/dri/renderD128 | grep H264
    // — if you only see ":  VAEntrypointEncSliceLP" then LP is mandatory.
    //
    // HEVC LP on Intel iHD used to crash on some resolutions but appears
    // stable on driver >= 22.3 (vainfo shows VAProfileHEVCMain EncSliceLP).
    // If we see regressions we'll need a driver-version gate.
    av_opt_set_int(ctx_->priv_data, "low_power", 1, 0);

    rc = avcodec_open2(ctx_, codec, nullptr);
    if (rc < 0) {
        char err[128]{}; av_strerror(rc, err, sizeof(err));
        log::error(TAG, "avcodec_open2 failed: %s", err);
        return false;
    }

    // 5. Allocate persistent sw / hw / pkt frames.
    sw_frame_ = av_frame_alloc();
    sw_frame_->format = AV_PIX_FMT_NV12;
    sw_frame_->width  = cfg_.width;
    sw_frame_->height = cfg_.height;
    if (av_frame_get_buffer(sw_frame_, 32) < 0) {
        log::error(TAG, "sw_frame buffer alloc failed");
        return false;
    }

    hw_frame_ = av_frame_alloc();
    if (av_hwframe_get_buffer(hw_frames_ctx_, hw_frame_, 0) < 0) {
        log::error(TAG, "hwframe_get_buffer failed");
        return false;
    }

    pkt_ = av_packet_alloc();

    log::info(TAG, "VAAPI %s encoder ready: %dx%d @ %d fps, %d kbps, node=%s",
              cfg_.codec == VideoCodec::HEVC ? "HEVC" : "H.264",
              cfg_.width, cfg_.height, cfg_.fps, cfg_.bitrate_bps / 1000,
              cfg_.drm_node);
    return true;
}

bool VaapiEncoder::encode_nv12(const uint8_t* y_data, int y_stride,
                               const uint8_t* uv_data, int uv_stride,
                               uint64_t pts_us)
{
    if (!ctx_) return false;
    if (last_hw_) av_frame_free(&last_hw_);   // the SHM path owns the heartbeat now

    // Copy Y plane row-by-row (source stride may differ from sw_frame's
    // linesize, especially when capture stride == width*1).
    const int W = cfg_.width;
    const int H = cfg_.height;
    for (int row = 0; row < H; ++row) {
        std::memcpy(sw_frame_->data[0] + row * sw_frame_->linesize[0],
                    y_data + row * y_stride, W);
    }
    for (int row = 0; row < H / 2; ++row) {
        std::memcpy(sw_frame_->data[1] + row * sw_frame_->linesize[1],
                    uv_data + row * uv_stride, W);
    }

    // Upload sw → hw (vaCopyImage under the hood).
    int rc = av_hwframe_transfer_data(hw_frame_, sw_frame_, 0);
    if (rc < 0) { log::error(TAG, "hwframe_transfer_data failed: %d", rc); return false; }

    // VAAPI's vaapi_encode core asserts display_order == encode_order
    // which only holds when the user-supplied PTS strictly increases
    // monotonically.  Wall-clock-derived microsecond PTS sometimes goes
    // backwards by tiny amounts under heartbeat re-encode timing — use
    // a simple frame counter at time_base 1/1_000_000 as the PTS the
    // encoder sees, and remember the real pts to put on the output pkt.
    (void)pts_us;
    hw_frame_->pts = ++frame_idx_;
    if (idr_requested_) {
        hw_frame_->pict_type = AV_PICTURE_TYPE_I;
        idr_requested_ = false;
    } else {
        hw_frame_->pict_type = AV_PICTURE_TYPE_NONE;
    }

    rc = avcodec_send_frame(ctx_, hw_frame_);
    if (rc < 0 && rc != AVERROR(EAGAIN)) {
        char err[128]{}; av_strerror(rc, err, sizeof(err));
        log::warn(TAG, "send_frame: %s", err);
        return false;
    }
    sw_frame_has_data_ = true;
    return true;
}

bool VaapiEncoder::encode_bgrx(const uint8_t* bgrx_data, int stride, uint64_t pts_us) {
    if (!ctx_) return false;
    if (last_hw_) av_frame_free(&last_hw_);   // the SHM path owns the heartbeat now
    if (!sws_bgrx_to_nv12_) {
        // SWS_POINT (nearest neighbour) is the cheapest scaler and is
        // visually indistinguishable for screen content vs SWS_BILINEAR
        // on a no-resize colour-format conversion. SWS_BILINEAR cost
        // BGRx→NV12 1920x1200 ~25ms on iGPU which capped wire to ~40fps.
        sws_bgrx_to_nv12_ = sws_getContext(
            cfg_.width, cfg_.height, AV_PIX_FMT_BGR0,
            cfg_.width, cfg_.height, AV_PIX_FMT_NV12,
            SWS_POINT, nullptr, nullptr, nullptr);
        if (!sws_bgrx_to_nv12_) {
            log::error(TAG, "sws_getContext BGRx→NV12 failed");
            return false;
        }
    }
    const uint8_t* src_planes[4]   = { bgrx_data, nullptr, nullptr, nullptr };
    int            src_strides[4]  = { stride,    0,       0,       0       };
    sws_scale(sws_bgrx_to_nv12_, src_planes, src_strides,
              0, cfg_.height,
              sw_frame_->data, sw_frame_->linesize);

    int rc = av_hwframe_transfer_data(hw_frame_, sw_frame_, 0);
    if (rc < 0) { log::error(TAG, "hwframe_transfer_data failed: %d", rc); return false; }

    (void)pts_us;
    hw_frame_->pts = ++frame_idx_;
    if (idr_requested_) {
        hw_frame_->pict_type = AV_PICTURE_TYPE_I;
        idr_requested_ = false;
    } else {
        hw_frame_->pict_type = AV_PICTURE_TYPE_NONE;
    }
    rc = avcodec_send_frame(ctx_, hw_frame_);
    if (rc < 0 && rc != AVERROR(EAGAIN)) {
        char err[128]{}; av_strerror(rc, err, sizeof(err));
        log::warn(TAG, "send_frame (bgrx): %s", err);
        return false;
    }
    sw_frame_has_data_ = true;
    return true;
}

bool VaapiEncoder::reencode_last(uint64_t pts_us) {
    (void)pts_us;
    if (!ctx_) return false;
    // DMA-BUF path: the last converted NV12 surface is still in hand, so the
    // heartbeat costs one encode and nothing else.
    if (last_hw_) return send_hw(last_hw_);
    if (!sw_frame_has_data_) return false;
    // sw_frame_ still holds the last NV12 from encode_nv12 / encode_bgrx —
    // re-upload it as a fresh hw frame and feed the encoder again. ~1.5
    // bpp upload (no sws_scale, no per-row memcpy beyond the upload),
    // cheap enough to fire every min_frame_interval on a static screen.
    int rc = av_hwframe_transfer_data(hw_frame_, sw_frame_, 0);
    if (rc < 0) { log::warn(TAG, "hwframe_transfer_data (heartbeat) failed: %d", rc); return false; }

    (void)pts_us;
    hw_frame_->pts = ++frame_idx_;
    if (idr_requested_) {
        hw_frame_->pict_type = AV_PICTURE_TYPE_I;
        idr_requested_ = false;
    } else {
        hw_frame_->pict_type = AV_PICTURE_TYPE_NONE;
    }
    rc = avcodec_send_frame(ctx_, hw_frame_);
    if (rc < 0 && rc != AVERROR(EAGAIN)) {
        char err[128]{}; av_strerror(rc, err, sizeof(err));
        log::warn(TAG, "send_frame (heartbeat): %s", err);
        return false;
    }
    return true;
}

bool VaapiEncoder::get_packet(Packet& out) {
    if (!ctx_ || !pkt_) return false;
    int rc = avcodec_receive_packet(ctx_, pkt_);
    if (rc == AVERROR(EAGAIN) || rc == AVERROR_EOF) return false;
    if (rc < 0) {
        char err[128]{}; av_strerror(rc, err, sizeof(err));
        log::warn(TAG, "receive_packet: %s", err);
        return false;
    }
    out.data.assign(pkt_->data, pkt_->data + pkt_->size);
    out.pts_us   = static_cast<uint64_t>(pkt_->pts);
    out.keyframe = (pkt_->flags & AV_PKT_FLAG_KEY) != 0;
    av_packet_unref(pkt_);
    return true;
}

bool VaapiEncoder::send_hw(AVFrame* frame) {
    // See encode_nv12 for why the encoder sees a frame counter as pts.
    frame->pts = ++frame_idx_;
    if (idr_requested_) {
        frame->pict_type = AV_PICTURE_TYPE_I;
        idr_requested_ = false;
    } else {
        frame->pict_type = AV_PICTURE_TYPE_NONE;
    }
    int rc = avcodec_send_frame(ctx_, frame);
    if (rc < 0 && rc != AVERROR(EAGAIN)) {
        char err[128]{}; av_strerror(rc, err, sizeof(err));
        log::warn(TAG, "send_frame (hw): %s", err);
        return false;
    }
    return true;
}

bool VaapiEncoder::ensure_vpp() {
    if (vpp_context_ != VA_INVALID_ID) return true;
    if (!va_dpy_) return false;
    VADisplay dpy = static_cast<VADisplay>(va_dpy_);
    VAStatus st = vaCreateConfig(dpy, VAProfileNone, VAEntrypointVideoProc,
                                 nullptr, 0, &vpp_config_);
    if (st != VA_STATUS_SUCCESS) {
        log::warn(TAG, "VPP config unavailable: %s", vaErrorStr(st));
        vpp_config_ = VA_INVALID_ID;
        return false;
    }
    st = vaCreateContext(dpy, vpp_config_, cfg_.width, cfg_.height,
                         VA_PROGRESSIVE, nullptr, 0, &vpp_context_);
    if (st != VA_STATUS_SUCCESS) {
        log::warn(TAG, "VPP context failed: %s", vaErrorStr(st));
        vpp_context_ = VA_INVALID_ID;
        return false;
    }
    return true;
}

bool VaapiEncoder::ensure_converter() {
    if (zero_copy_ != ZeroCopy::Unknown) return zero_copy_ != ZeroCopy::None;
    const char* force = std::getenv("VIVORA_ZC_CONVERT");
    const bool want_vpp = !force || std::strcmp(force, "egl") != 0;
    const bool want_egl = !force || std::strcmp(force, "vpp") != 0;
    zero_copy_ = ZeroCopy::None;
    egl_tried_ = !want_egl;   // forced to VPP: no shader fallback either
    if (want_vpp && ensure_vpp()) {
        zero_copy_ = ZeroCopy::Vpp;
    } else if (want_egl) {
        egl_tried_ = true;
        egl_ = std::make_unique<EglNv12Converter>();
        if (egl_->init(cfg_.drm_node, va_dpy_)) zero_copy_ = ZeroCopy::Egl;
        else egl_.reset();
    }
    if (zero_copy_ == ZeroCopy::None) return false;
    log::info(TAG, "Zero-copy capture: DMA-BUF import + GPU colour conversion (%s)",
              zero_copy_ == ZeroCopy::Vpp ? "VAAPI VPP" : "GLES shader");
    return true;
}

void VaapiEncoder::drop_imports() {
    if (va_dpy_) {
        VADisplay dpy = static_cast<VADisplay>(va_dpy_);
        for (auto& im : imports_) {
            VASurfaceID s = im.surface;
            if (s != VA_INVALID_SURFACE) vaDestroySurfaces(dpy, &s, 1);
        }
    }
    imports_.clear();
}

uint32_t VaapiEncoder::import_dmabuf(const DmaBufFrame& f) {
    if (f.generation != imports_generation_ || imports_.size() >= kMaxImports) {
        drop_imports();
        imports_generation_ = f.generation;
    }
    for (const auto& im : imports_) {
        if (im.fd == f.fd && im.offset == f.offset && im.stride == f.stride
            && im.drm_format == f.drm_format && im.modifier == f.modifier)
            return im.surface;
    }

    const uint32_t va_fourcc = va_fourcc_for_drm(f.drm_format);
    if (!va_fourcc) {
        log::warn(TAG, "DMA-BUF format 0x%08x has no VA equivalent", f.drm_format);
        return VA_INVALID_SURFACE;
    }
    // The object size VA wants is the whole dma-buf; seeking to its end is
    // the documented way to learn it.
    off_t obj_size = ::lseek(f.fd, 0, SEEK_END);
    if (obj_size <= 0) obj_size = off_t(f.offset) + off_t(f.stride) * f.height;

    // An implicit layout (DRM_FORMAT_MOD_INVALID -- all mutter 42 offers)
    // can't be described to DRM_PRIME_2, iHD rejects it.  The older
    // DRM_PRIME import takes no modifier: the driver asks the kernel for
    // the buffer's tiling, which is exactly what "implicit" means.
    if (f.modifier == kDrmModInvalid) {
        uintptr_t handle = static_cast<uintptr_t>(f.fd);
        VASurfaceAttribExternalBuffers ext{};
        ext.pixel_format = va_fourcc;
        ext.width        = f.width;
        ext.height       = f.height;
        ext.data_size    = static_cast<uint32_t>(obj_size);
        ext.num_planes   = 1;
        ext.pitches[0]   = f.stride;
        ext.offsets[0]   = f.offset;
        ext.buffers      = &handle;
        ext.num_buffers  = 1;
        VASurfaceAttrib a[2]{};
        a[0].type  = VASurfaceAttribMemoryType;
        a[0].flags = VA_SURFACE_ATTRIB_SETTABLE;
        a[0].value.type    = VAGenericValueTypeInteger;
        a[0].value.value.i = VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME;
        a[1].type  = VASurfaceAttribExternalBufferDescriptor;
        a[1].flags = VA_SURFACE_ATTRIB_SETTABLE;
        a[1].value.type    = VAGenericValueTypePointer;
        a[1].value.value.p = &ext;
        VASurfaceID surf = VA_INVALID_SURFACE;
        VAStatus st = vaCreateSurfaces(static_cast<VADisplay>(va_dpy_), VA_RT_FORMAT_RGB32,
                                       f.width, f.height, &surf, 1, a, 2);
        if (st != VA_STATUS_SUCCESS) {
            log::warn(TAG, "DMA-BUF import failed (%ux%u fmt=0x%08x, implicit layout): %s",
                      f.width, f.height, f.drm_format, vaErrorStr(st));
            return VA_INVALID_SURFACE;
        }
        imports_.push_back({f.fd, f.offset, f.stride, f.drm_format, f.modifier, surf});
        return surf;
    }

    VADRMPRIMESurfaceDescriptor desc{};
    desc.fourcc      = va_fourcc;
    desc.width       = f.width;
    desc.height      = f.height;
    desc.num_objects = 1;
    desc.objects[0].fd   = f.fd;
    desc.objects[0].size = static_cast<uint32_t>(obj_size);
    desc.objects[0].drm_format_modifier = f.modifier;
    desc.num_layers  = 1;
    desc.layers[0].drm_format      = f.drm_format;
    desc.layers[0].num_planes      = 1;
    desc.layers[0].object_index[0] = 0;
    desc.layers[0].offset[0]       = f.offset;
    desc.layers[0].pitch[0]        = f.stride;

    VASurfaceAttrib attrs[2]{};
    attrs[0].type  = VASurfaceAttribMemoryType;
    attrs[0].flags = VA_SURFACE_ATTRIB_SETTABLE;
    attrs[0].value.type    = VAGenericValueTypeInteger;
    attrs[0].value.value.i = VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2;
    attrs[1].type  = VASurfaceAttribExternalBufferDescriptor;
    attrs[1].flags = VA_SURFACE_ATTRIB_SETTABLE;
    attrs[1].value.type    = VAGenericValueTypePointer;
    attrs[1].value.value.p = &desc;

    VASurfaceID surf = VA_INVALID_SURFACE;
    VAStatus st = vaCreateSurfaces(static_cast<VADisplay>(va_dpy_), VA_RT_FORMAT_RGB32,
                                   f.width, f.height, &surf, 1, attrs, 2);
    if (st != VA_STATUS_SUCCESS) {
        log::warn(TAG, "DMA-BUF import failed (%ux%u fmt=0x%08x mod=0x%016llx): %s",
                  f.width, f.height, f.drm_format,
                  static_cast<unsigned long long>(f.modifier), vaErrorStr(st));
        return VA_INVALID_SURFACE;
    }
    imports_.push_back({f.fd, f.offset, f.stride, f.drm_format, f.modifier, surf});
    return surf;
}

bool VaapiEncoder::encode_dmabuf(const DmaBufFrame& f, uint64_t pts_us) {
    (void)pts_us;
    if (!ctx_ || f.fd < 0) return false;
    if (static_cast<int>(f.width) != cfg_.width || static_cast<int>(f.height) != cfg_.height) {
        log::warn(TAG, "DMA-BUF %ux%u doesn't match the encoder's %dx%d",
                  f.width, f.height, cfg_.width, cfg_.height);
        return false;
    }
    if (!ensure_converter()) return false;

    AVFrame* out = av_frame_alloc();
    if (!out) return false;
    if (av_hwframe_get_buffer(hw_frames_ctx_, out, 0) < 0) {
        log::warn(TAG, "no free NV12 surface for the GPU conversion");
        av_frame_free(&out);
        return false;
    }
    const VASurfaceID dst = static_cast<VASurfaceID>(reinterpret_cast<uintptr_t>(out->data[3]));
    bool converted = zero_copy_ == ZeroCopy::Vpp ? vpp_convert(f, dst)
                                                 : egl_->convert(f, dst);
    if (!converted && zero_copy_ == ZeroCopy::Vpp && !egl_tried_) {
        // VPP came up but can't take these buffers (layout, format):
        // the shader path imports through EGL, which may well can.
        egl_tried_ = true;
        egl_ = std::make_unique<EglNv12Converter>();
        if (egl_->init(cfg_.drm_node, va_dpy_)) {
            log::info(TAG, "Zero-copy capture: VPP refused the frame, switching to the GLES shader");
            zero_copy_ = ZeroCopy::Egl;
            drop_imports();
            converted = egl_->convert(f, dst);
        } else {
            egl_.reset();
        }
    }
    if (!converted || !send_hw(out)) {
        av_frame_free(&out);
        return false;
    }
    if (last_hw_) av_frame_free(&last_hw_);
    last_hw_ = out;   // kept for the static-screen heartbeat
    return true;
}

bool VaapiEncoder::vpp_convert(const DmaBufFrame& f, uint32_t dst) {
    const VASurfaceID src = import_dmabuf(f);
    if (src == VA_INVALID_SURFACE) return false;

    // Same conversion swscale does on the SHM path -- BT.601, limited range --
    // so switching paths doesn't shift colours on the viewer.
    VAProcPipelineParameterBuffer pp{};
    pp.surface                 = src;
    pp.surface_color_standard  = VAProcColorStandardSRGB;
    pp.output_color_standard   = VAProcColorStandardBT601;
    pp.output_background_color = 0xff000000;
    pp.filter_flags            = VA_FILTER_SCALING_FAST;
    pp.input_color_properties.color_range  = VA_SOURCE_RANGE_FULL;
    pp.output_color_properties.color_range = VA_SOURCE_RANGE_REDUCED;

    VADisplay dpy = static_cast<VADisplay>(va_dpy_);
    VABufferID buf = VA_INVALID_ID;
    VAStatus st = vaCreateBuffer(dpy, vpp_context_, VAProcPipelineParameterBufferType,
                                 sizeof(pp), 1, &pp, &buf);
    if (st == VA_STATUS_SUCCESS) st = vaBeginPicture(dpy, vpp_context_, dst);
    if (st == VA_STATUS_SUCCESS) st = vaRenderPicture(dpy, vpp_context_, &buf, 1);
    if (st == VA_STATUS_SUCCESS) st = vaEndPicture(dpy, vpp_context_);
    // The compositor gets its buffer back as soon as this returns, so the
    // GPU must be done reading it.  Only the conversion is waited for, not
    // the encode.
    if (st == VA_STATUS_SUCCESS) st = vaSyncSurface(dpy, dst);
    if (buf != VA_INVALID_ID) vaDestroyBuffer(dpy, buf);
    if (st != VA_STATUS_SUCCESS) {
        log::warn(TAG, "VPP conversion failed: %s", vaErrorStr(st));
        return false;
    }
    return true;
}

void VaapiEncoder::set_bitrate(int bps) {
    if (!ctx_) return;
    ctx_->bit_rate    = bps;
    ctx_->rc_max_rate = bps;
    ctx_->rc_min_rate = bps;
    cfg_.bitrate_bps  = bps;
    // Note: many VAAPI encoders ignore mid-stream bit_rate changes; you
    // may need a full reinit to honour aggressive bitrate ramps.
}

} // namespace vivora::host

#endif // VIVORA_LINUX
