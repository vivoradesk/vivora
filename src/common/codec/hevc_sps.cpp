// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#include "common/codec/hevc_sps.h"

#include <vector>

namespace vivora::codec {

namespace {

class BitReader {
public:
    BitReader(const std::vector<uint8_t>& b) : b_(b) {}
    bool ok() const { return !overrun_; }
    uint32_t u(int n) {
        uint32_t v = 0;
        for (int i = 0; i < n; ++i) {
            if ((pos_ >> 3) >= b_.size()) { overrun_ = true; return 0; }
            v = (v << 1) | ((b_[pos_ >> 3] >> (7 - (pos_ & 7))) & 1u);
            ++pos_;
        }
        return v;
    }
    void skip(int n) { for (int i = 0; i < n; ++i) u(1); }
    uint32_t ue() {
        int zeros = 0;
        while (u(1) == 0) {
            if (overrun_ || ++zeros > 31) { overrun_ = true; return 0; }
        }
        return ((1u << zeros) - 1) + u(zeros);
    }
private:
    const std::vector<uint8_t>& b_;
    size_t pos_ = 0;
    bool overrun_ = false;
};

// NAL payload without its emulation-prevention bytes.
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

void skip_profile_tier_level(BitReader& r, int max_sub_layers_minus1) {
    r.skip(2 + 1 + 5 + 32 + 4 + 43 + 1 + 8);   // general profile/tier/level
    bool sub_profile[8] = {}, sub_level[8] = {};
    for (int i = 0; i < max_sub_layers_minus1; ++i) {
        sub_profile[i] = r.u(1);
        sub_level[i]   = r.u(1);
    }
    if (max_sub_layers_minus1 > 0)
        for (int i = max_sub_layers_minus1; i < 8; ++i) r.skip(2);
    for (int i = 0; i < max_sub_layers_minus1; ++i) {
        if (sub_profile[i]) r.skip(88);
        if (sub_level[i])   r.skip(8);
    }
}

int parse_sps(const uint8_t* nal, size_t n) {
    if (n < 3) return -1;
    const std::vector<uint8_t> rbsp = unescape(nal + 2, n - 2);   // past the NAL header
    BitReader r(rbsp);
    r.skip(4);                                   // sps_video_parameter_set_id
    const int max_sub = static_cast<int>(r.u(3));
    r.skip(1);                                   // temporal_id_nesting
    skip_profile_tier_level(r, max_sub);
    r.ue();                                      // sps_seq_parameter_set_id
    if (r.ue() == 3) r.skip(1);                  // chroma_format_idc, separate planes
    r.ue(); r.ue();                              // width, height
    if (r.u(1)) { r.ue(); r.ue(); r.ue(); r.ue(); }   // conformance window
    r.ue(); r.ue();                              // bit depths
    const uint32_t lsb = r.ue() + 4;
    if (!r.ok() || lsb > 16) return -1;
    return static_cast<int>(lsb);
}

} // namespace

int hevc_log2_max_poc_lsb(const uint8_t* au, size_t len) {
    size_t i = 0;
    while (i + 3 < len) {
        if (au[i] == 0 && au[i + 1] == 0 && au[i + 2] == 1) {
            const size_t start = i + 3;
            size_t end = start;
            while (end + 2 < len && !(au[end] == 0 && au[end + 1] == 0
                                      && (au[end + 2] == 1 || au[end + 2] == 0)))
                ++end;
            if (end + 2 >= len) end = len;
            if (start < len && ((au[start] >> 1) & 0x3F) == 33)
                return parse_sps(au + start, end - start);
            i = start;
        } else {
            ++i;
        }
    }
    return -1;
}

} // namespace vivora::codec
