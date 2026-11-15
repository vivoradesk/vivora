// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#pragma once

// Long-term-reference loss recovery (VIV-119).
//
// Today a viewer that loses a frame asks for an IDR, and the IDR (~100 KB at
// 1440p) is the freeze it then sees.  With long-term references the host
// keeps an older picture the viewer has confirmed, and answers the loss with
// a picture predicted only from it: an ordinary inter frame in size.
//
// The conversation, all of it optional and backward compatible:
//
//   host -> viewer  RefInfo, sent just before a picture's fragments, says the
//                   picture was stored as a long-term reference (Mark) and/or
//                   that it is predicted only from the long-term reference
//                   whose picture had timestamp ref_ts (Recovery).  Pictures
//                   are named by their 32-bit wire timestamp, which is unique
//                   per picture and survives multi-slice output.  A viewer
//                   that does not know the type drops it.
//   viewer -> host  FrameAck(ts) once the viewer has decoded a marked picture
//                   with an unbroken reference chain.
//   viewer -> host  IdrRequest with IDR_REQ_LTR_OK in its first payload byte:
//                   "a recovery picture from one of the references I
//                   confirmed will do", followed by the wire timestamp of
//                   the last picture its decoder took (4 bytes LE).  The host
//                   needs that to keep the recovery within the decoder's POC
//                   window (see codec/hevc_sps.h).  An empty IdrRequest (old
//                   viewers, a decoder reset, startup) still means a real IDR.
//
// Every message here is a hint.  Losing a RefInfo means the viewer does not
// confirm that reference, or does not recognise a recovery picture and asks
// again; the host answers the second request with whatever it can, down to
// an IDR.  Nothing is ever decoded on the strength of a guess.

#include "common/protocol/packet.h"

#include <cstddef>
#include <cstdint>

namespace vivora::protocol {

inline constexpr uint8_t IDR_REQ_LTR_OK = 0x01;

struct RefInfoMessage {
    static constexpr size_t WIRE_SIZE = 9;
    static constexpr uint8_t MARK     = 0x01;
    static constexpr uint8_t RECOVERY = 0x02;

    uint32_t frame_ts = 0;   // the picture this describes
    uint8_t  flags    = 0;
    uint32_t ref_ts   = 0;   // RECOVERY: the long-term reference it uses

    void serialize(uint8_t out[WIRE_SIZE]) const {
        put32(out, frame_ts);
        out[4] = flags;
        put32(out + 5, ref_ts);
    }
    static bool parse(const uint8_t* p, size_t len, RefInfoMessage& m) {
        if (len < WIRE_SIZE) return false;
        m.frame_ts = get32(p);
        m.flags    = p[4];
        m.ref_ts   = get32(p + 5);
        return (m.flags & (MARK | RECOVERY)) != 0;
    }

    static void put32(uint8_t* o, uint32_t v) {
        o[0] = static_cast<uint8_t>(v);
        o[1] = static_cast<uint8_t>(v >> 8);
        o[2] = static_cast<uint8_t>(v >> 16);
        o[3] = static_cast<uint8_t>(v >> 24);
    }
    static uint32_t get32(const uint8_t* p) {
        return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8)
             | (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
    }
};

} // namespace vivora::protocol
