// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#pragma once

#include "common/protocol/ltr_message.h"

#include <cstdint>
#include <vector>

namespace vivora::client {

// Viewer-side bookkeeping for long-term-reference recovery (VIV-119): which
// long-term references the decoder holds right now, so the viewer can
// (a) confirm them to the host, (b) tell the host after a loss that a
// recovery picture will do, and (c) accept a recovery picture only when it
// is predicted from a reference this decoder really has.
//
// "Holds" means decoded with an unbroken reference chain since the last
// decoder flush or reset.  The rules follow the encoder's: an IDR empties
// the set, a recovery picture keeps only the reference it used.  Anything
// that resets the decoder (flush, reinit, codec change) must call reset().
//
// Owned by whichever thread feeds the decoder.
class LtrReceiver {
public:
    // Whether this viewer takes part at all.  Verified only against the
    // Media Foundation HEVC decoder (Windows); elsewhere off unless
    // VIVORA_LTR_CLIENT=1, so those viewers keep asking for IDRs.  The
    // recovery pictures other viewers trigger are ordinary, valid inter
    // pictures for a viewer that lost nothing, so they need no opt-in.
    static bool enabled();

    // Decoder flushed or rebuilt: its references are gone.
    void reset() { held_.clear(); }

    // True if a loss can be answered with a recovery picture.
    bool can_recover() const { return enabled() && !held_.empty(); }

    // A picture is about to be fed while waiting for a resync point: is it
    // a recovery picture this decoder can decode?
    bool accepts(const protocol::RefInfoMessage* info) const;

    // A picture was decoded with its reference chain intact.  `info` is
    // what the host said about it (nullptr if nothing).  Returns true if
    // the picture is a new long-term reference the host should hear about.
    bool on_decoded(uint32_t ts, bool keyframe, const protocol::RefInfoMessage* info);

    const std::vector<uint32_t>& held() const { return held_; }

private:
    static constexpr size_t MAX_HELD = 4;
    std::vector<uint32_t> held_;
};

} // namespace vivora::client
