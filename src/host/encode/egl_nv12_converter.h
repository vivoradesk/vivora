// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#pragma once

#ifdef VIVORA_LINUX

#include "host/encode/linux_encoder.h"

#include <cstdint>
#include <memory>

namespace vivora::host {

// GPU colour conversion for the zero-copy capture path (VIV-197) on drivers
// whose VAAPI has no video-processing engine -- Ubuntu's stock (free) Intel
// iHD build is one.  The compositor's RGB DMA-BUF is imported as a GLES
// texture, the encoder's NV12 VA surface is exported as two render targets
// (Y as R8, interleaved UV as GR88), and two shader passes write BT.601
// limited-range NV12 straight into it -- the same conversion swscale does
// on the shared-memory path, so switching paths doesn't shift colours.
//
// libEGL and libgbm are loaded at runtime, like libpipewire: a machine
// without them still starts, it just never gets this path.
//
// Not thread-safe; call init/convert/shutdown from one thread at a time.
// The GL context is only current inside init() and convert(), so the
// owning thread may change between calls.
class EglNv12Converter {
public:
    EglNv12Converter();
    ~EglNv12Converter();

    EglNv12Converter(const EglNv12Converter&) = delete;
    EglNv12Converter& operator=(const EglNv12Converter&) = delete;

    // Bring up a surfaceless GLES 3 context on the render node the VA
    // display belongs to.  va_display is a VADisplay (kept as void* so this
    // header doesn't pull in <va/va.h>).  Logs why and returns false when
    // the driver lacks something the path needs.
    bool init(const char* drm_node, void* va_display);

    // Convert src into the NV12 VA surface dst_surface (a VASurfaceID from
    // the encoder's pool, same size as src).  Returns once the GPU has
    // finished, so the compositor may reuse src and the encoder may read dst.
    bool convert(const ILinuxEncoder::DmaBufFrame& src, uint32_t dst_surface);

    void shutdown();

    struct Impl;

private:
    std::unique_ptr<Impl> impl_;
};

} // namespace vivora::host

#endif // VIVORA_LINUX
