// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#include "client/net/ltr_receiver.h"

#include <algorithm>
#include <cstdlib>

namespace vivora::client {

using protocol::RefInfoMessage;

bool LtrReceiver::enabled() {
    static const bool on = [] {
        const char* e = std::getenv("VIVORA_LTR_CLIENT");
        if (e) return e[0] == '1';
#if defined(_WIN32)
        return true;
#else
        return false;
#endif
    }();
    return on;
}

bool LtrReceiver::accepts(const RefInfoMessage* info) const {
    if (!enabled() || !info || !(info->flags & RefInfoMessage::RECOVERY)) return false;
    return std::find(held_.begin(), held_.end(), info->ref_ts) != held_.end();
}

bool LtrReceiver::on_decoded(uint32_t ts, bool keyframe, const RefInfoMessage* info) {
    if (keyframe) {
        held_.clear();
    } else if (info && (info->flags & RefInfoMessage::RECOVERY)) {
        // The encoder dropped every other reference when it made this one.
        const bool had = std::find(held_.begin(), held_.end(), info->ref_ts) != held_.end();
        held_.clear();
        if (had) held_.push_back(info->ref_ts);
    }
    if (!info || !(info->flags & RefInfoMessage::MARK)) return false;
    // The host reuses slots, but a picture's timestamp is never reused, so
    // an older entry cannot be confused with this one; keep the last few.
    held_.erase(std::remove(held_.begin(), held_.end(), ts), held_.end());
    held_.push_back(ts);
    if (held_.size() > MAX_HELD) held_.erase(held_.begin());
    return true;
}

} // namespace vivora::client
