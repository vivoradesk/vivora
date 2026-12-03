// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#include "common/codec/h264_sps.h"

namespace vivora::codec {

namespace {

class BitReader {
public:
    explicit BitReader(const std::vector<uint8_t>& b) : b_(b) {}
    bool ok() const { return !overrun_; }
    void fail() { overrun_ = true; }
    size_t pos() const { return pos_; }
    uint32_t u(int n) {
        uint32_t v = 0;
        for (int i = 0; i < n; ++i) {
            if ((pos_ >> 3) >= b_.size()) { overrun_ = true; return 0; }
            v = (v << 1) | ((b_[pos_ >> 3] >> (7 - (pos_ & 7))) & 1u);
            ++pos_;
        }
        return v;
    }
    uint32_t ue() {
        int zeros = 0;
        while (u(1) == 0) {
            if (overrun_ || ++zeros > 31) { overrun_ = true; return 0; }
        }
        return ((1u << zeros) - 1) + u(zeros);
    }
    int32_t se() {
        const uint32_t v = ue();
        return (v & 1) ? static_cast<int32_t>((v + 1) / 2) : -static_cast<int32_t>(v / 2);
    }
private:
    const std::vector<uint8_t>& b_;
    size_t pos_ = 0;
    bool overrun_ = false;
};

class BitWriter {
public:
    void u(uint32_t v, int n) {
        for (int i = n - 1; i >= 0; --i) bit((v >> i) & 1u);
    }
    void ue(uint32_t v) {
        const uint64_t x = static_cast<uint64_t>(v) + 1;
        int len = 0;
        while ((x >> len) > 1) ++len;
        u(0, len);
        for (int i = len; i >= 0; --i) bit(static_cast<uint32_t>((x >> i) & 1u));
    }
    void trailing() {           // rbsp_stop_one_bit + alignment zeros
        bit(1);
        while (nbits_ & 7) bit(0);
    }
    std::vector<uint8_t>& bytes() { return b_; }
private:
    void bit(uint32_t v) {
        if ((nbits_ & 7) == 0) b_.push_back(0);
        if (v) b_.back() |= static_cast<uint8_t>(0x80u >> (nbits_ & 7));
        ++nbits_;
    }
    std::vector<uint8_t> b_;
    size_t nbits_ = 0;
};

std::vector<uint8_t> unescape(const uint8_t* p, size_t n) {
    std::vector<uint8_t> out;
    out.reserve(n);
    int zeros = 0;
    for (size_t i = 0; i < n; ++i) {
        if (zeros >= 2 && p[i] == 3) { zeros = 0; continue; }
        out.push_back(p[i]);
        zeros = p[i] == 0 ? zeros + 1 : 0;
    }
    return out;
}

void escape_into(const std::vector<uint8_t>& rbsp, std::vector<uint8_t>& out) {
    int zeros = 0;
    for (uint8_t b : rbsp) {
        if (zeros >= 2 && b <= 3) { out.push_back(3); zeros = 0; }
        out.push_back(b);
        zeros = b == 0 ? zeros + 1 : 0;
    }
}

void skip_scaling_list(BitReader& r, int size) {
    int last = 8, next = 8;
    for (int j = 0; j < size; ++j) {
        if (next != 0) next = (last + r.se() + 256) % 256;
        last = next == 0 ? last : next;
        if (!r.ok()) return;
    }
}

void skip_hrd(BitReader& r) {
    const uint32_t cpb_cnt = r.ue() + 1;
    if (cpb_cnt > 32) { r.fail(); return; }      // spec max is 32
    r.u(4); r.u(4);
    for (uint32_t i = 0; i < cpb_cnt && r.ok(); ++i) { r.ue(); r.ue(); r.u(1); }
    r.u(5); r.u(5); r.u(5); r.u(5);
}

// `rbsp` is the SPS payload after the one-byte NAL header.  Writes the
// rewritten payload (still unescaped) to `out`; false when nothing to do.
bool rewrite_sps(const std::vector<uint8_t>& rbsp, std::vector<uint8_t>& out) {
    BitReader r(rbsp);
    const uint32_t profile = r.u(8);
    r.u(8); r.u(8);                              // constraint flags, level
    r.ue();                                      // seq_parameter_set_id
    switch (profile) {
        case 100: case 110: case 122: case 244: case 44: case 83:
        case 86: case 118: case 128: case 138: case 139: case 134: case 135: {
            const uint32_t chroma = r.ue();
            if (chroma == 3) r.u(1);             // separate_colour_plane
            r.ue(); r.ue();                      // bit depths
            r.u(1);                              // qpprime_y_zero_transform_bypass
            if (r.u(1)) {                        // seq_scaling_matrix_present
                const int n = chroma != 3 ? 8 : 12;
                for (int i = 0; i < n && r.ok(); ++i)
                    if (r.u(1)) skip_scaling_list(r, i < 6 ? 16 : 64);
            }
            break;
        }
        default: break;
    }
    r.ue();                                      // log2_max_frame_num_minus4
    const uint32_t poc_type = r.ue();
    if (poc_type == 0) {
        r.ue();
    } else if (poc_type == 1) {
        r.u(1); r.se(); r.se();
        const uint32_t n = r.ue();
        if (n > 255) return false;
        for (uint32_t i = 0; i < n && r.ok(); ++i) r.se();
    }
    const uint32_t max_ref = r.ue();
    r.u(1);                                      // gaps_in_frame_num_allowed
    r.ue(); r.ue();                              // width / height in MBs
    if (!r.u(1)) r.u(1);                         // frame_mbs_only, mb_adaptive
    r.u(1);                                      // direct_8x8_inference
    if (r.u(1)) { r.ue(); r.ue(); r.ue(); r.ue(); }   // frame cropping
    if (!r.ok() || max_ref > 16) return false;

    const size_t vui_flag_pos = r.pos();
    const bool has_vui = r.u(1) != 0;
    size_t keep_bits = vui_flag_pos;             // bits copied verbatim
    if (has_vui) {
        if (r.u(1)) { if (r.u(8) == 255) { r.u(16); r.u(16); } }   // aspect ratio
        if (r.u(1)) r.u(1);                                       // overscan
        if (r.u(1)) { r.u(3); r.u(1); if (r.u(1)) { r.u(8); r.u(8); r.u(8); } }
        if (r.u(1)) { r.ue(); r.ue(); }                           // chroma loc
        if (r.u(1)) { r.u(32); r.u(32); r.u(1); }                 // timing
        const bool nal_hrd = r.u(1) != 0;
        if (nal_hrd) skip_hrd(r);
        const bool vcl_hrd = r.u(1) != 0;
        if (vcl_hrd) skip_hrd(r);
        if (nal_hrd || vcl_hrd) r.u(1);                           // low_delay_hrd
        r.u(1);                                                   // pic_struct_present
        keep_bits = r.pos();
        const bool restricted = r.u(1) != 0;
        if (!r.ok() || restricted) return false;
    }

    BitWriter w;
    BitReader copy(rbsp);
    for (size_t i = 0; i < keep_bits; ++i) w.u(copy.u(1), 1);
    if (!has_vui) {
        w.u(1, 1);          // vui_parameters_present_flag
        w.u(0, 8);          // aspect, overscan, signal type, chroma loc,
                            // timing, nal hrd, vcl hrd, pic_struct -- all absent
    }
    w.u(1, 1);              // bitstream_restriction_flag
    w.u(1, 1);              // motion_vectors_over_pic_boundaries_flag
    w.ue(2);                // max_bytes_per_pic_denom (spec default)
    w.ue(1);                // max_bits_per_mb_denom (spec default)
    w.ue(15);               // log2_max_mv_length_horizontal (spec default)
    w.ue(15);               // log2_max_mv_length_vertical (spec default)
    w.ue(0);                // max_num_reorder_frames -- the point of all this
    w.ue(max_ref > 0 ? max_ref : 1);   // max_dec_frame_buffering
    w.trailing();
    out = std::move(w.bytes());
    return true;
}

// Start of the next start code at or after `i`, or len.
size_t next_start_code(const uint8_t* p, size_t len, size_t i) {
    for (; i + 2 < len; ++i)
        if (p[i] == 0 && p[i + 1] == 0 && p[i + 2] == 1) return i;
    return len;
}

} // namespace

bool h264_force_no_reorder(const uint8_t* au, size_t len, std::vector<uint8_t>& out) {
    if (!au || len < 5) return false;
    std::vector<uint8_t> result;
    bool changed = false;
    size_t copied = 0;                           // au[0..copied) already in result
    size_t sc = next_start_code(au, len, 0);
    while (sc < len) {
        const size_t start = sc + 3;             // NAL header byte
        size_t end = next_start_code(au, len, start);
        const size_t next = end;
        while (end > start && au[end - 1] == 0) --end;   // zero_byte / trailing zeros
        if (start < end && (au[start] & 0x1F) == 7) {
            std::vector<uint8_t> payload;
            if (rewrite_sps(unescape(au + start + 1, end - start - 1), payload)) {
                if (!changed) result.reserve(len + 16);
                result.insert(result.end(), au + copied, au + start + 1);
                escape_into(payload, result);
                copied = end;
                changed = true;
            }
        }
        sc = next;
    }
    if (!changed) return false;
    result.insert(result.end(), au + copied, au + len);
    out = std::move(result);
    return true;
}

} // namespace vivora::codec
