// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

// Long-term-reference recovery bookkeeping (VIV-119): the host's choice of
// slot to mark and to recover from, the viewer's record of what its decoder
// holds, and the RefInfo wire message.  The rule under test throughout: a
// recovery picture is only ever sent from, and only ever accepted against,
// a reference the viewer really decoded.

#include "check.h"
#include "client/net/ltr_receiver.h"
#include "common/codec/hevc_sps.h"
#include "common/protocol/ltr_message.h"
#include "host/session/ltr_scheduler.h"

#include <chrono>
#include <cstdlib>
#include <set>

using namespace vivora;
using protocol::RefInfoMessage;

namespace {

TimePoint t0 = Clock::now();
TimePoint at(int ms) { return t0 + std::chrono::milliseconds(ms); }

void test_wire() {
    RefInfoMessage m;
    m.frame_ts = 0xA1B2C3D4u;
    m.flags    = RefInfoMessage::MARK | RefInfoMessage::RECOVERY;
    m.ref_ts   = 0x01020304u;
    uint8_t buf[RefInfoMessage::WIRE_SIZE];
    m.serialize(buf);
    RefInfoMessage r;
    CHECK(RefInfoMessage::parse(buf, sizeof(buf), r));
    CHECK(r.frame_ts == m.frame_ts && r.flags == m.flags && r.ref_ts == m.ref_ts);
    CHECK(!RefInfoMessage::parse(buf, sizeof(buf) - 1, r));   // short
    buf[4] = 0;
    CHECK(!RefInfoMessage::parse(buf, sizeof(buf), r));       // says nothing
}

void test_no_slots_never_marks() {
    host::LtrScheduler s;
    CHECK(s.mark_due(at(0)) == -1);
    CHECK(s.pick_recovery([](uint32_t) { return true; }) == -1);
}

void test_marks_alternate_and_respect_interval() {
    host::LtrScheduler s;
    s.set_slots(2);
    const int a = s.mark_due(at(0));
    CHECK(a == 0);
    CHECK(s.mark_due(at(100)) == -1);   // too soon
    s.on_picture(1000, false, a, 0);
    const int b = s.mark_due(at(600));
    CHECK(b == 1);                      // the empty slot first
    s.on_picture(2000, false, b, 0);
    // Both full: the older one (slot 0) is replaced, the newer kept.
    CHECK(s.mark_due(at(1200)) == 0);
    CHECK(!s.valid(0));
    CHECK(s.valid(1) && s.slot_ts(1) == 2000);
}

void test_recovery_picks_newest_confirmed() {
    host::LtrScheduler s;
    s.set_slots(2);
    s.on_picture(1000, false, s.mark_due(at(0)), 0);
    s.on_picture(2000, false, s.mark_due(at(600)), 0);
    std::set<uint32_t> acked = {1000, 2000};
    auto confirmed = [&](uint32_t ts) { return acked.count(ts) > 0; };
    CHECK(s.pick_recovery(confirmed) == 1);
    acked = {1000};                     // the newer one is unconfirmed
    CHECK(s.pick_recovery(confirmed) == 0);
    acked = {};
    CHECK(s.pick_recovery(confirmed) == -1);
}

void test_keyframe_and_recovery_empty_slots() {
    host::LtrScheduler s;
    s.set_slots(2);
    s.on_picture(1000, false, s.mark_due(at(0)), 0);
    s.on_picture(2000, false, s.mark_due(at(600)), 0);
    // A recovery from slot 0 drops slot 1 (RESET_UNUSED).
    s.on_picture(3000, false, -1, 1u << 0);
    CHECK(s.valid(0) && !s.valid(1));
    // An IDR drops everything, but may itself be marked.
    s.on_picture(4000, true, 1, 0);
    CHECK(!s.valid(0) && s.valid(1) && s.slot_ts(1) == 4000);
    // A rebuilt encoder starts empty and may mark straight away.
    s.set_slots(2);
    CHECK(!s.valid(0) && !s.valid(1));
    CHECK(s.mark_due(at(700)) == 0);
}

void test_unhonoured_mark_leaves_slot_empty() {
    host::LtrScheduler s;
    s.set_slots(2);
    s.on_picture(1000, false, s.mark_due(at(0)), 0);
    CHECK(s.valid(0));
    // Asked to mark slot 1, encoder reported nothing: slot 1 stays empty.
    CHECK(s.mark_due(at(600)) == 1);
    s.on_picture(2000, false, -1, 0);
    CHECK(!s.valid(1));
    CHECK(s.pick_recovery([](uint32_t) { return true; }) == 0);
}

RefInfoMessage mark(uint32_t ts) { return {ts, RefInfoMessage::MARK, 0}; }
RefInfoMessage recovery(uint32_t ts, uint32_t ref) { return {ts, RefInfoMessage::RECOVERY, ref}; }

void test_receiver_holds_and_confirms() {
    client::LtrReceiver r;
    CHECK(!r.can_recover());
    auto m1 = mark(1000);
    CHECK(r.on_decoded(1000, false, &m1));       // confirm it
    CHECK(!r.on_decoded(1016, false, nullptr));  // ordinary picture
    CHECK(r.can_recover());
    auto rec = recovery(5000, 1000);
    CHECK(r.accepts(&rec));
    auto other = recovery(5000, 2000);
    CHECK(!r.accepts(&other));                   // never decoded 2000
    CHECK(!r.accepts(nullptr));
    CHECK(!r.accepts(&m1));                      // a mark is not a resync point
}

void test_receiver_follows_encoder_rules() {
    client::LtrReceiver r;
    auto m1 = mark(1000), m2 = mark(2000);
    r.on_decoded(1000, false, &m1);
    r.on_decoded(2000, false, &m2);
    // Recovery from 1000: only 1000 survives.
    auto rec = recovery(3000, 1000);
    r.on_decoded(3000, false, &rec);
    CHECK(r.held().size() == 1 && r.held()[0] == 1000);
    // A keyframe empties the set; a marked keyframe is then held.
    auto mk = mark(4000);
    CHECK(r.on_decoded(4000, true, &mk));
    CHECK(r.held().size() == 1 && r.held()[0] == 4000);
    r.reset();
    CHECK(!r.can_recover());
    // Bounded.
    for (uint32_t ts = 10; ts < 20; ++ts) { auto m = mark(ts); r.on_decoded(ts, false, &m); }
    CHECK(r.held().size() <= 4 && r.held().back() == 19);
}

void test_sps_poc_bits() {
    // VPS + SPS + PPS exactly as AMF (HEVC Main, 3440x1440) emitted them on
    // the VIV-119 rig: 4 POC LSB bits, the reason recovery has a window.
    const uint8_t au[] = {
        0,0,0,1, 0x40,0x01,0x0c,0x01,0xff,0xff,0x01,0x60,0x00,0x00,0x03,0x00,0xb0,0x00,
        0x00,0x03,0x00,0x00,0x03,0x00,0x9c,0x13,0x02,0x40,
        0,0,0,1, 0x42,0x01,0x01,0x01,0x60,0x00,0x00,0x03,0x00,0xb0,0x00,0x00,0x03,0x00,
        0x00,0x03,0x00,0x9c,0xa0,0x01,0xb0,0x20,0x05,0xa1,0xc4,0xfc,0x4e,0x49,0x0a,0x56,
        0x4b,0xe7,0xfe,0x00,0x02,0x00,0x02,0xd4,0x04,0x04,0x04,0x10,0x00,0x00,0x03,0x00,
        0x10,0x00,0x00,0x03,0x03,0xcc,0x40,
        0,0,0,1, 0x44,0x01,0xe0,0xf7,0xc0,0x4c,0x90,
    };
    CHECK(codec::hevc_log2_max_poc_lsb(au, sizeof(au)) == 4);
    const uint8_t no_sps[] = { 0,0,0,1, 0x44,0x01,0xe0,0xf7,0xc0,0x4c,0x90 };
    CHECK(codec::hevc_log2_max_poc_lsb(no_sps, sizeof(no_sps)) == -1);
    CHECK(codec::hevc_log2_max_poc_lsb(au, 30) == -1);   // truncated SPS
}

} // namespace

int main() {
    // The viewer side is on by default only on Windows; the bookkeeping is
    // the same everywhere, so test it everywhere.
#if defined(_WIN32)
    _putenv_s("VIVORA_LTR_CLIENT", "1");
#else
    setenv("VIVORA_LTR_CLIENT", "1", 1);
#endif
    test_sps_poc_bits();
    test_wire();
    test_no_slots_never_marks();
    test_marks_alternate_and_respect_interval();
    test_recovery_picks_newest_confirmed();
    test_keyframe_and_recovery_empty_slots();
    test_unhonoured_mark_leaves_slot_empty();
    test_receiver_holds_and_confirms();
    test_receiver_follows_encoder_rules();
    return check_report("ltr_test");
}
