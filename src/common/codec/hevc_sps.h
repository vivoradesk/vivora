// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#pragma once

#include <cstddef>
#include <cstdint>

namespace vivora::codec {

// log2_max_pic_order_cnt_lsb_minus4 + 4 from the first HEVC SPS NAL in an
// Annex-B access unit, or -1 if there is none (or it does not parse).
//
// Why the host needs it (VIV-119): a decoder works out a picture's full POC
// from its few LSBs and the previous picture it decoded.  A viewer that
// skipped more than half the LSB range between its last decoded picture
// and a long-term-reference recovery picture derives the wrong POC, the
// recovery's reference no longer matches, and the Media Foundation HEVC
// decoder stops outputting altogether.  AMF writes only 4 bits (POC range
// 16), so the window is 8 pictures -- about 130 ms at 60 fps.
int hevc_log2_max_poc_lsb(const uint8_t* au, size_t len);

} // namespace vivora::codec
