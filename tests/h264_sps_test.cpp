// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

// H.264 SPS rewrite that tells decoders the stream never reorders (VIV-190).

#include "common/codec/h264_sps.h"
#include "check.h"

#include <cstdint>
#include <vector>

using vivora::codec::h264_force_no_reorder;

namespace {

// Independent reader for the fields the test asserts on.
struct Bits {
    std::vector<uint8_t> b; size_t p = 0; bool bad = false;
    uint32_t u(int n) {
        uint32_t v = 0;
        for (int i = 0; i < n; ++i) {
            if (p / 8 >= b.size()) { bad = true; return 0; }
            v = (v << 1) | ((b[p / 8] >> (7 - p % 8)) & 1); ++p;
        }
        return v;
    }
    uint32_t ue() { int z = 0; while (!u(1)) { if (bad || ++z > 31) { bad = true; return 0; } }
                    return (1u << z) - 1 + u(z); }
};

std::vector<uint8_t> rbsp_of_first_sps(const std::vector<uint8_t>& au) {
    for (size_t i = 0; i + 3 < au.size(); ++i) {
        if (au[i] == 0 && au[i + 1] == 0 && au[i + 2] == 1 && (au[i + 3] & 0x1F) == 7) {
            std::vector<uint8_t> out; int z = 0;
            for (size_t j = i + 4; j < au.size(); ++j) {
                if (j + 2 < au.size() && au[j] == 0 && au[j + 1] == 0 && au[j + 2] <= 1) break;
                if (z >= 2 && au[j] == 3) { z = 0; continue; }
                out.push_back(au[j]); z = au[j] == 0 ? z + 1 : 0;
            }
            return out;
        }
    }
    return {};
}

struct Parsed {
    uint32_t profile = 0, level = 0, max_ref = 0, w = 0, h = 0;
    bool vui = false, colour = false, restricted = false;
    uint32_t primaries = 0, reorder = 99, dec_buf = 99;
    bool trailing_ok = false;
};

// Covers what both test SPSs use: High (no scaling matrix) or Baseline,
// poc type 0/2, optional cropping, VUI with only video_signal_type.
Parsed parse(const std::vector<uint8_t>& rbsp) {
    Bits r{rbsp};
    Parsed s;
    s.profile = r.u(8); r.u(8); s.level = r.u(8); r.ue();
    if (s.profile == 100) { r.ue(); r.ue(); r.ue(); r.u(1); r.u(1); }
    r.ue();
    if (r.ue() == 0) r.ue();
    s.max_ref = r.ue(); r.u(1);
    s.w = r.ue() + 1; s.h = r.ue() + 1;
    if (!r.u(1)) r.u(1);
    r.u(1);
    if (r.u(1)) { r.ue(); r.ue(); r.ue(); r.ue(); }
    s.vui = r.u(1);
    if (s.vui) {
        if (r.u(1)) { if (r.u(8) == 255) { r.u(16); r.u(16); } }
        if (r.u(1)) r.u(1);
        if (r.u(1)) { r.u(3); r.u(1); if ((s.colour = r.u(1))) { s.primaries = r.u(8); r.u(8); r.u(8); } }
        if (r.u(1)) { r.ue(); r.ue(); }
        if (r.u(1)) { r.u(32); r.u(32); r.u(1); }
        const bool nal = r.u(1); const bool vcl = r.u(1);
        if (nal || vcl) return s;   // not used by these fixtures
        r.u(1);
        s.restricted = r.u(1);
        if (s.restricted) {
            r.u(1); r.ue(); r.ue(); r.ue(); r.ue();
            s.reorder = r.ue(); s.dec_buf = r.ue();
        }
    }
    // rbsp_stop_one_bit, then zeros to the end.
    s.trailing_ok = !r.bad && r.u(1) == 1;
    while (s.trailing_ok && r.p < rbsp.size() * 8) s.trailing_ok = r.u(1) == 0;
    return s;
}

// Minimal writer to build a VUI-less SPS fixture.
struct W {
    std::vector<uint8_t> b; size_t n = 0;
    void bit(int v) { if (n % 8 == 0) b.push_back(0); if (v) b.back() |= 0x80 >> (n % 8); ++n; }
    void u(uint32_t v, int k) { for (int i = k - 1; i >= 0; --i) bit((v >> i) & 1); }
    void ue(uint32_t v) { uint64_t x = v + 1ull; int l = 0; while ((x >> l) > 1) ++l;
                          u(0, l); for (int i = l; i >= 0; --i) bit((x >> i) & 1); }
};

} // namespace

int main() {
    // 1. The SPS VideoToolbox sent on 2026-12-03 (High, level 5.2,
    //    2880x1792, VUI with colour only), followed by its PPS and an AUD-like
    //    filler NAL so we can check the rest of the AU survives untouched.
    const std::vector<uint8_t> vt = {
        0, 0, 0, 1, 0x27, 0x64, 0x00, 0x34, 0xac, 0x56, 0x80, 0x2d, 0x00, 0xe1,
        0xa6, 0xa0, 0x20, 0x20, 0x20, 0x40,
        0, 0, 0, 1, 0x28, 0xee, 0x3c, 0xb0,
        0, 0, 0, 1, 0x25, 0x88, 0x80, 0x40, 0x00, 0x00, 0x03, 0x01,
    };
    {
        const Parsed before = parse(rbsp_of_first_sps(vt));
        CHECK(before.profile == 100 && before.level == 52, "fixture parses");
        CHECK(before.w == 180 && before.h == 112);
        CHECK(before.vui && !before.restricted, "VT writes no bitstream_restriction");
        CHECK(before.trailing_ok);

        std::vector<uint8_t> out;
        CHECK(h264_force_no_reorder(vt.data(), vt.size(), out), "VT SPS rewritten");
        const Parsed after = parse(rbsp_of_first_sps(out));
        CHECK(after.profile == 100 && after.level == 52 && after.w == 180 && after.h == 112,
              "everything before the VUI tail is unchanged");
        CHECK(after.colour == before.colour && after.primaries == before.primaries,
              "existing VUI fields are kept");
        CHECK(after.restricted, "bitstream_restriction added");
        CHECK(after.reorder == 0, "max_num_reorder_frames = 0");
        CHECK(after.dec_buf == before.max_ref, "max_dec_frame_buffering = max_num_ref_frames");
        CHECK(after.trailing_ok, "rbsp trailing bits well formed");

        // The PPS and the slice that followed are byte-identical.
        const std::vector<uint8_t> tail(vt.begin() + 20, vt.end());
        CHECK(out.size() > tail.size() &&
              std::vector<uint8_t>(out.end() - tail.size(), out.end()) == tail,
              "rest of the access unit untouched");

        // A second pass is a no-op: the SPS is already restricted.
        std::vector<uint8_t> again;
        CHECK(!h264_force_no_reorder(out.data(), out.size(), again), "idempotent");
    }

    // 2. A Baseline SPS with no VUI at all, 1920x1080 with cropping, using a
    //    3-byte start code.
    {
        W w;
        w.u(66, 8); w.u(0xC0, 8); w.u(31, 8); w.ue(0);
        w.ue(0);            // log2_max_frame_num_minus4
        w.ue(2);            // poc type 2
        w.ue(1);            // max_num_ref_frames
        w.u(0, 1);
        w.ue(119); w.ue(67);
        w.u(1, 1);          // frame_mbs_only
        w.u(1, 1);          // direct_8x8
        w.u(1, 1); w.ue(0); w.ue(0); w.ue(0); w.ue(4);
        w.u(0, 1);          // no VUI
        w.bit(1); while (w.n % 8) w.bit(0);
        std::vector<uint8_t> au = {0, 0, 1, 0x67};
        au.insert(au.end(), w.b.begin(), w.b.end());
        au.insert(au.end(), {0, 0, 1, 0x68, 0xce, 0x38, 0x80});

        const Parsed before = parse(rbsp_of_first_sps(au));
        CHECK(!before.vui && before.trailing_ok && before.w == 120 && before.h == 68);

        std::vector<uint8_t> out;
        CHECK(h264_force_no_reorder(au.data(), au.size(), out), "VUI-less SPS rewritten");
        const Parsed after = parse(rbsp_of_first_sps(out));
        CHECK(after.vui && after.restricted && after.reorder == 0 && after.dec_buf == 1);
        CHECK(after.w == 120 && after.h == 68 && after.profile == 66);
        CHECK(after.trailing_ok);
        CHECK(std::vector<uint8_t>(out.end() - 7, out.end()) ==
              std::vector<uint8_t>({0, 0, 1, 0x68, 0xce, 0x38, 0x80}), "PPS untouched");
    }

    // 3. Nothing to do / garbage in: never touch the bytes.
    {
        const std::vector<uint8_t> slice = {0, 0, 0, 1, 0x41, 0x9a, 0x00, 0x10};
        std::vector<uint8_t> out = {42};
        CHECK(!h264_force_no_reorder(slice.data(), slice.size(), out), "no SPS -> false");
        CHECK(out.size() == 1 && out[0] == 42, "out untouched");

        const std::vector<uint8_t> cut = {0, 0, 0, 1, 0x67, 0x64, 0x00};
        CHECK(!h264_force_no_reorder(cut.data(), cut.size(), out), "truncated SPS -> false");
        CHECK(!h264_force_no_reorder(nullptr, 0, out));
    }

    return check_report("h264_sps_test: all checks passed");
}
