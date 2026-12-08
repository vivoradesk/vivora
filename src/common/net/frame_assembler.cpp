// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#include "common/net/frame_assembler.h"
#include "common/net/frame_fragmenter.h"
#include <cstring>
#include <chrono>

namespace vivora::net {

void FrameAssembler::finalize_frame(uint16_t /*seq*/, PendingFrame& pf) {
    // All fragments except the last carry exactly `slot` bytes; the last
    // fragment's real length was recorded on arrival.  The buffer was
    // overallocated to frag_count * slot — just resize down to the true
    // total.  shrink_to_fit() is intentionally skipped: it would reallocate
    // and copy, defeating the whole zero-copy point.
    if (pf.frag_count > 1) {
        size_t total = static_cast<size_t>(pf.frag_count - 1) * pf.slot
                       + pf.last_frag_len;
        pf.assembled.resize(total);
    } else if (pf.frag_count == 1) {
        pf.assembled.resize(pf.last_frag_len);
    }
    pf.arrived.clear();
    pf.arrived.shrink_to_fit();
    pf.complete = true;
}

bool FrameAssembler::feed(const protocol::Packet& packet) {
    if (packet.header.type != protocol::PacketType::Video)
        return false;

    expire_stale();

    uint16_t seq = packet.header.seq_no;
    bool is_fragment = (packet.header.flags & protocol::FLAG_FRAGMENT) != 0;

    // Drop late-arriving fragments for seqs we've already delivered past.
    if (has_deliver_seq_) {
        int16_t delta = static_cast<int16_t>(seq - next_deliver_seq_);
        if (delta < 0) return false;
    }

    // Track newest seen sequence (wraparound-aware).
    if (!has_seq_) {
        newest_seq_ = seq;
        has_seq_ = true;
    } else {
        int16_t delta = static_cast<int16_t>(seq - newest_seq_);
        if (delta > 0) newest_seq_ = seq;
    }

    // Initialize delivery cursor on the very first frame we ever see.
    if (!has_deliver_seq_) {
        next_deliver_seq_ = seq;
        has_deliver_seq_ = true;
    }

    if (!is_fragment) {
        // Non-fragmented frame — create a synthetic complete PendingFrame
        // so it goes through in-order delivery.
        auto& pf = pending_[seq];
        if (pf.frag_count == 0) {
            pf.frag_count = 1;
            pf.timestamp = packet.header.timestamp;
            pf.first_arrival = Clock::now();
        }
        pf.keyframe = (packet.header.flags & protocol::FLAG_KEYFRAME) != 0;
        pf.heartbeat = (packet.header.flags & protocol::FLAG_HEARTBEAT) != 0;
        pf.assembled = packet.payload;
        pf.complete = true;
        try_deliver();
        return true;
    }

    // Parse fragment header
    if (packet.payload.size() < FrameFragmenter::FRAG_HEADER_SIZE)
        return false;

    uint16_t frag_index = packet.payload[0] | (packet.payload[1] << 8);
    uint16_t frag_count = packet.payload[2] | (packet.payload[3] << 8);

    if (frag_count == 0 || frag_index >= frag_count)
        return false;

    auto& pf = pending_[seq];
    if (pf.frag_count == 0) {
        // New frame.  The buffer is reserved once the slot size is known
        // (below), so fragments can be written straight into their final
        // place.
        pf.frag_count = frag_count;
        pf.timestamp = packet.header.timestamp;
        pf.arrived.assign(frag_count, false);
        pf.nack_sent_at.assign(frag_count, TimePoint{});
        pf.first_arrival = Clock::now();
    } else if (frag_count != pf.frag_count) {
        // A later fragment for the same seq claims a different frag_count
        // than the first one we saw.  This used to crash with a NULL deref
        // when frag_index was inside the new declared range but past the
        // already-sized pf.arrived (vector<bool> backed by uint32 array,
        // NULL base × indexed write).  Triggered under heavy loss when
        // FEC reassembled a packet whose payload didn't decode cleanly —
        // it'd present as a "fragment" with garbage frag_index/frag_count.
        // Drop the offending packet; the rest of the frame still has a
        // chance via FEC recovery on the remaining shards.
        return false;
    }

    // Belt-and-braces — even with matching frag_count, FEC garbage could
    // theoretically produce a frag_index that's somehow past the bound.
    if (frag_index >= pf.arrived.size()) {
        return false;
    }

    if (packet.header.flags & protocol::FLAG_KEYFRAME)
        pf.keyframe = true;
    if (packet.header.flags & protocol::FLAG_HEARTBEAT)
        pf.heartbeat = true;

    // Store fragment data (skip 4-byte frag header).  Write once, directly
    // at the fragment's slot in the pre-allocated buffer — no intermediate
    // per-fragment vector.
    if (!pf.arrived[frag_index]) {
        const uint8_t* src = packet.payload.data() + FrameFragmenter::FRAG_HEADER_SIZE;
        size_t frag_len = packet.payload.size() - FrameFragmenter::FRAG_HEADER_SIZE;
        const bool last = frag_index == pf.frag_count - 1;

        if (!last || pf.frag_count == 1) {
            // A full fragment: its length IS the slot size (VIV-118).  The
            // first one fixes it for the frame; one that disagrees is
            // malformed (or FEC garbage) and is dropped, as is a size no
            // host ever sends.
            if (frag_len == 0 || frag_len > FrameFragmenter::DATA_PER_FRAGMENT)
                return false;
            if (pf.slot == 0) {
                pf.slot = frag_len;
                pf.assembled.assign(static_cast<size_t>(pf.frag_count) * pf.slot, 0);
                if (!pf.early_tail.empty()) {
                    const size_t n = std::min(pf.early_tail.size(), pf.slot);
                    std::memcpy(pf.assembled.data()
                                    + static_cast<size_t>(pf.frag_count - 1) * pf.slot,
                                pf.early_tail.data(), n);
                    pf.last_frag_len = n;
                    pf.early_tail.clear();
                    pf.early_tail.shrink_to_fit();
                }
            } else if (frag_len != pf.slot && !last) {
                return false;
            }
        }

        if (last && pf.frag_count > 1) {
            if (pf.slot == 0) {
                // The tail came first: hold it until a full fragment tells
                // us where it goes.
                if (frag_len > FrameFragmenter::DATA_PER_FRAGMENT)
                    frag_len = FrameFragmenter::DATA_PER_FRAGMENT;
                pf.early_tail.assign(src, src + frag_len);
            } else {
                // Defensive clamp: a malformed sender can't overrun the slot.
                if (frag_len > pf.slot) frag_len = pf.slot;
                std::memcpy(pf.assembled.data()
                                + static_cast<size_t>(frag_index) * pf.slot,
                            src, frag_len);
                pf.last_frag_len = frag_len;
            }
        } else {
            std::memcpy(pf.assembled.data() + static_cast<size_t>(frag_index) * pf.slot,
                        src, frag_len);
            if (last) pf.last_frag_len = frag_len;   // frag_count == 1
        }

        pf.arrived[frag_index] = true;
        pf.received++;
    }

    // Check if complete
    if (pf.received == pf.frag_count && !pf.complete) {
        finalize_frame(seq, pf);
        try_deliver();
        return true;
    }

    return false;
}

void FrameAssembler::try_deliver() {
    if (!has_deliver_seq_) return;

    while (true) {
        auto it = pending_.find(next_deliver_seq_);
        if (it == pending_.end()) {
            // Frame not in pending. Either never received or was expired.
            // Skip only if we know newer frames exist — otherwise wait.
            int16_t ahead = static_cast<int16_t>(newest_seq_ - next_deliver_seq_);
            if (ahead <= 0) return;
            // Missing frame — count it as a drop so the view layer can
            // trigger an IDR request. Without this, totally-lost frames
            // stay invisible to drop detection and the decoder keeps
            // consuming P-frames whose reference chain is broken.
            frames_dropped_++;
            pending_discontinuity_ = true;  // VIV-82: next frame's refs are broken
            next_deliver_seq_++;
            continue;
        }
        auto& pf = it->second;
        if (!pf.complete) return; // wait for this frame to finish

        AssembledFrame frame;
        frame.seq_no = next_deliver_seq_;
        frame.timestamp = pf.timestamp;
        frame.keyframe = pf.keyframe;
        frame.heartbeat = pf.heartbeat;
        frame.discontinuity = pending_discontinuity_;
        pending_discontinuity_ = false;
        frame.data = std::move(pf.assembled);
        completed_.push(std::move(frame));
        frames_completed_++;
        pending_.erase(it);
        next_deliver_seq_++;
    }
}

bool FrameAssembler::pop_frame(AssembledFrame& frame) {
    if (completed_.empty()) return false;
    frame = std::move(completed_.front());
    completed_.pop();
    return true;
}

std::vector<NackBatch> FrameAssembler::collect_nacks(int64_t gap_ms, int64_t rate_limit_ms) {
    std::vector<NackBatch> out;
    if (pending_.empty()) return out;

    size_t total_nacked = 0;
    auto now = Clock::now();
    for (auto& kv : pending_) {
        if (total_nacked >= MAX_NACK_PER_CYCLE) break;

        uint16_t seq = kv.first;
        auto& pf = kv.second;
        if (pf.complete) continue;
        if (pf.received >= pf.frag_count) continue;

        // Eligibility: the frame must be at least gap_ms old.  "A newer
        // frame has started" is deliberately NOT a trigger: FEC
        // interleaving (VIV-82, D=6) and send pacing intentionally lace a
        // frame's tail packets between the next frame's head, so a newer
        // seq arriving proves nothing about loss — keying off it produced
        // a steady stream of spurious NACKs for packets still in flight
        // (observed on clean wired LAN: retx counter climbing with FEC
        // loss at 0.0%).  age_ms is measured from the frame's FIRST
        // packet, so callers must pass a gap of at least one frame
        // interval to cover the paced spread of the frame itself.
        auto age_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            now - pf.first_arrival).count();
        if (age_ms < gap_ms) continue;

        NackBatch batch;
        batch.seq_no = seq;
        for (uint16_t i = 0; i < pf.frag_count; ++i) {
            if (total_nacked >= MAX_NACK_PER_CYCLE) break;
            if (pf.arrived[i]) continue; // already have it

            // Rate-limit: skip if we requested recently
            auto last_nack = pf.nack_sent_at[i];
            if (last_nack != TimePoint{}) {
                auto since_nack = std::chrono::duration_cast<std::chrono::milliseconds>(
                    now - last_nack).count();
                if (since_nack < rate_limit_ms) continue;
            }
            batch.frag_indices.push_back(i);
            pf.nack_sent_at[i] = now;
            total_nacked++;

            // Protocol limits: 1 byte count field → max 255 per batch
            if (batch.frag_indices.size() >= 255) break;
        }
        if (!batch.frag_indices.empty()) {
            out.push_back(std::move(batch));
        }
    }
    return out;
}

void FrameAssembler::reset(bool preserve_position) {
    pending_.clear();
    std::queue<AssembledFrame> empty;
    std::swap(completed_, empty);
    if (preserve_position) {
        // Keep the delivery cursor so try_deliver() SKIPS (never re-delivers)
        // frames it already handed out; it just resyncs forward from
        // next_deliver_seq_ to newest_seq_.  Everything delivered after a loss-
        // recovery reset is discontinuous vs the decoder's state, so FORCE the
        // next delivered frame to carry the flag → the decode thread drops to the
        // next keyframe.  (Clearing it here — as the full reset does — wiped the
        // gap's discontinuity signal that the skip had just set, so the post-gap
        // P-frame decoded against lost refs and got rejected: VIV-82.)
        pending_discontinuity_ = true;
        return;
    }
    pending_discontinuity_ = false;
    has_seq_ = false;
    has_deliver_seq_ = false;
    newest_seq_ = 0;
    next_deliver_seq_ = 0;
}

void FrameAssembler::expire_stale() {
    // NOTE: counting happens exclusively in try_deliver()'s skip-forward path.
    // Erasing here just removes the stale pending entry; try_deliver will
    // then see the gap, bump frames_dropped_ once, and advance the cursor.
    auto now = Clock::now();
    bool any_dropped = false;
    auto it = pending_.begin();
    while (it != pending_.end()) {
        auto age_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            now - it->second.first_arrival).count();
        if (!it->second.complete && age_ms > FRAME_TIMEOUT_MS) {
            any_dropped = true;
            it = pending_.erase(it);
        } else {
            ++it;
        }
    }
    if (any_dropped) try_deliver();
}

} // namespace vivora::net
