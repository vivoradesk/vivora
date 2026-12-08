// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#pragma once

#include "common/protocol/packet.h"
#include <cstdint>
#include <vector>

namespace vivora::net {

class FrameFragmenter {
public:
    // Plaintext payload budget per UDP packet.  Transport AEAD adds 24 bytes
    // (8B nonce + 16B Poly1305 tag) of overhead on top, so the wire form is
    // up to 10B header + MAX_PAYLOAD + 24B crypto = 1360B — unchanged from
    // the pre-encryption budget and still safely under a typical MTU.
    static constexpr size_t MAX_PAYLOAD = 1326;
    static constexpr size_t FRAG_HEADER_SIZE = 4;  // FragIndex(2B) + FragCount(2B)
    static constexpr size_t DATA_PER_FRAGMENT = MAX_PAYLOAD - FRAG_HEADER_SIZE;

    // Small-packet budget (VIV-118) for paths below ~1400 bytes: VPNs, IPv6
    // tunnels, some cellular networks.  Sized so the worst case still fits
    // IPv6's 1280-byte minimum MTU: 1180 + 34 (header + AEAD) + 16 (relay
    // DATA header) = 1230 bytes of UDP payload, + 48 (IPv6 + UDP) = 1278.
    // Only used for viewers that announce they assemble any fragment size
    // (HELLO_FLAG_FLEX_FRAGMENTS); an older viewer places fragments at fixed
    // DATA_PER_FRAGMENT offsets.
    static constexpr size_t SMALL_MAX_PAYLOAD = 1180;

    // Plaintext budget for the next fragment() calls; clamped to
    // [SMALL_MAX_PAYLOAD, MAX_PAYLOAD].
    void set_max_payload(size_t n) {
        max_payload_ = n < SMALL_MAX_PAYLOAD ? SMALL_MAX_PAYLOAD
                     : n > MAX_PAYLOAD       ? MAX_PAYLOAD : n;
    }
    size_t max_payload() const { return max_payload_; }

    // Fragment encoded frame data into packets ready for sending.
    // All fragments share the same seq_no (frame sequence number).
    // heartbeat=true tags every fragment with FLAG_HEARTBEAT so the client
    // can skip adaptive-framerate accounting for these frames.
    std::vector<protocol::Packet> fragment(
        const uint8_t* data, size_t data_len,
        uint16_t frame_seq_no, uint32_t timestamp,
        bool keyframe, bool heartbeat = false);

private:
    size_t max_payload_ = MAX_PAYLOAD;
};

} // namespace vivora::net
