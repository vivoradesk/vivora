// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#pragma once

#include "common/utils/types.h"

#include <cstdint>
#include <functional>
#include <vector>

namespace vivora::host {

// Host-side bookkeeping for long-term-reference loss recovery (VIV-119).
//
// Knows which encoder slot holds which picture (by wire timestamp), decides
// when to store a fresh one, and, when a viewer asks to recover, picks the
// newest stored picture that viewer confirmed.  It only believes what the
// encoder reports on its output (on_picture), never what was requested, so
// a driver that ignores a request costs an IDR and nothing worse.
//
// Encoder rules it mirrors: an IDR empties every slot; a recovery picture
// keeps only the slot it was predicted from (AMF LTR_MODE_RESET_UNUSED);
// marking a slot replaces what was in it.
class LtrScheduler {
public:
    // How often a fresh reference is stored.  Shorter = the reference used
    // for recovery is closer to the lost picture (smaller recovery frame),
    // at the cost of marks: each one is a little dearer than a plain P-frame.
    static constexpr int64_t MARK_INTERVAL_MS = 500;
    static int64_t mark_interval_ms();

    // Encoder (re)built, or its capability changed.  Empties every slot.
    void set_slots(int n);
    int  slots() const { return static_cast<int>(slots_.size()); }

    // Called before each real (non-heartbeat) encode.  Returns the slot the
    // next picture should be stored in, or -1.  The slot is treated as empty
    // from now on: whatever the encoder does with the request, the old
    // picture in it is gone.
    int mark_due(TimePoint now);

    // A recovery from `recover_slot` is about to be encoded: the slot to
    // store that same picture in, or -1 (single-slot encoder).  This is not
    // optional bookkeeping.  A slot marked on a picture the viewer lost
    // still sits in the encoder, and AMF keeps listing it among the
    // recovery picture's references; the Media Foundation HEVC decoder,
    // missing it, then accepts every later picture and outputs none
    // (measured on the VIV-119 loopback rig).  Overwriting that slot with
    // the recovery picture itself removes it.
    int mark_for_recovery(int recover_slot, TimePoint now);

    // Every picture the encoder produced, with what it says it did.
    // refs != 0 marks a recovery picture.
    void on_picture(uint32_t ts, bool keyframe, int marked, uint32_t refs);

    // The slot to recover from: the newest valid one whose picture
    // `confirmed(ts)` accepts (every viewer that asked has decoded it).
    // -1 = none, send an IDR.
    int pick_recovery(const std::function<bool(uint32_t)>& confirmed) const;

    bool     valid(int slot) const { return in_range(slot) && slots_[slot].valid; }
    uint32_t slot_ts(int slot) const { return in_range(slot) ? slots_[slot].ts : 0; }

private:
    struct Slot {
        bool     valid = false;
        uint32_t ts    = 0;
        uint64_t order = 0;   // when it was stored; larger = newer
    };
    bool in_range(int s) const { return s >= 0 && s < static_cast<int>(slots_.size()); }

    std::vector<Slot> slots_;
    uint64_t  next_order_ = 1;
    TimePoint last_mark_{};
    bool      marked_once_ = false;
};

} // namespace vivora::host
