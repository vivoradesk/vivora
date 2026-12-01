// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#include "host/session/ltr_scheduler.h"

#include <chrono>
#include <cstdlib>

namespace vivora::host {

int64_t LtrScheduler::mark_interval_ms() {
    // VIVORA_LTR_MARK_MS overrides the interval for experiments.
    static const int64_t v = [] {
        const char* e = std::getenv("VIVORA_LTR_MARK_MS");
        const long long x = e ? std::atoll(e) : MARK_INTERVAL_MS;
        return static_cast<int64_t>(x < 50 ? 50 : x);
    }();
    return v;
}

void LtrScheduler::set_slots(int n) {
    slots_.assign(n > 0 ? static_cast<size_t>(n) : 0u, Slot{});
    marked_once_ = false;
}

int LtrScheduler::mark_due(TimePoint now) {
    if (slots_.empty()) return -1;
    if (marked_once_ &&
        std::chrono::duration_cast<std::chrono::milliseconds>(now - last_mark_).count()
            < mark_interval_ms())
        return -1;
    // Replace an empty slot first, else the oldest.  With two slots that
    // leaves the newer picture in place, which by now (one interval later)
    // the viewers have had time to confirm.
    int pick = 0;
    for (int i = 0; i < static_cast<int>(slots_.size()); ++i) {
        if (!slots_[i].valid) { pick = i; break; }
        if (slots_[i].order < slots_[pick].order) pick = i;
    }
    slots_[pick].valid = false;
    last_mark_   = now;
    marked_once_ = true;
    return pick;
}

int LtrScheduler::mark_for_recovery(int recover_slot, TimePoint now) {
    int pick = -1;
    for (int i = 0; i < static_cast<int>(slots_.size()); ++i) {
        if (i == recover_slot) continue;
        if (pick < 0 || !slots_[i].valid
            || (slots_[pick].valid && slots_[i].order < slots_[pick].order))
            pick = i;
    }
    if (pick >= 0) {
        slots_[pick].valid = false;
        last_mark_   = now;
        marked_once_ = true;
    }
    return pick;
}

void LtrScheduler::on_picture(uint32_t ts, bool keyframe, int marked, uint32_t refs) {
    if (keyframe) {
        for (auto& s : slots_) s.valid = false;
    } else if (refs != 0) {
        for (int i = 0; i < static_cast<int>(slots_.size()); ++i)
            if (!(refs & (1u << i))) slots_[i].valid = false;
    }
    if (in_range(marked)) {
        slots_[marked].valid = true;
        slots_[marked].ts    = ts;
        slots_[marked].order = next_order_++;
    }
}

int LtrScheduler::pick_recovery(const std::function<bool(uint32_t)>& confirmed) const {
    int best = -1;
    for (int i = 0; i < static_cast<int>(slots_.size()); ++i) {
        const Slot& s = slots_[i];
        if (!s.valid || !confirmed(s.ts)) continue;
        if (best < 0 || s.order > slots_[best].order) best = i;
    }
    return best;
}

} // namespace vivora::host
