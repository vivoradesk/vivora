// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace vivora::codec {

// Rewrite every H.264 SPS in an Annex-B access unit so its VUI says the
// stream never reorders pictures: bitstream_restriction_flag = 1,
// max_num_reorder_frames = 0, max_dec_frame_buffering = max_num_ref_frames.
//
// Why (VIV-190): without bitstream_restriction a decoder must assume the
// stream may reorder up to MaxDpbFrames pictures, and output that many late.
// VideoToolbox writes no bitstream_restriction; at 2880x1792 level 5.2 the
// Media Foundation H.264 decoder therefore held 9 pictures (~190 ms) before
// showing each one -- MF_LOW_LATENCY does not override it.  Vivora never
// sends B-frames, so the claim is always true for our streams.
//
// Returns true and fills `out` with the whole rewritten access unit when an
// SPS was changed.  Returns false (out untouched) when there is no SPS, it
// already carries bitstream_restriction, or it does not parse -- the caller
// then uses the original bytes.
bool h264_force_no_reorder(const uint8_t* au, size_t len, std::vector<uint8_t>& out);

} // namespace vivora::codec
