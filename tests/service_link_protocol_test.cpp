// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

// Pipe protocol between the Windows service's agent and the user's window
// (VIV-195): round trip, byte-at-a-time reassembly, and that malformed or
// oversized frames are refused rather than read past.

#include "app/service_link_protocol.h"

#include <cstdio>
#include <string>
#include <vector>

using namespace vivora::svclink;

static int g_fail = 0;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #c); ++g_fail; } } while (0)

int main() {
    Msg a;
    a.type = MsgType::FileEvent;
    a.client_key = 0x1122334455667788ULL;
    a.size = 3000000000ULL; a.done = 12345; a.id = 0xdeadbeef; a.count = 2;
    a.incoming = 1; a.ev_type = 3;
    a.from = "Mac \xD0\x9C\xD0\xB0\xD0\xBA"; a.name = "report.pdf";
    a.path = "C:\\Users\\me\\Downloads\\report.pdf"; a.error = "";
    Msg b;
    b.type = MsgType::ChatIn; b.from = "viewer"; b.text = std::string(100, 'x');

    // Two frames fed one byte at a time.
    std::vector<uint8_t> wire = encode(a);
    const auto wb = encode(b);
    wire.insert(wire.end(), wb.begin(), wb.end());
    Decoder d;
    std::vector<Msg> got;
    for (uint8_t byte : wire) {
        d.feed(&byte, 1);
        Msg m;
        while (d.next(m)) got.push_back(m);
    }
    CHECK(!d.bad());
    CHECK(got.size() == 2);
    if (got.size() == 2) {
        const Msg& x = got[0];
        CHECK(x.type == MsgType::FileEvent && x.client_key == a.client_key && x.size == a.size
              && x.done == a.done && x.id == a.id && x.count == 2 && x.incoming == 1
              && x.ev_type == 3 && x.from == a.from && x.name == a.name && x.path == a.path
              && x.error.empty() && x.text.empty());
        CHECK(got[1].type == MsgType::ChatIn && got[1].text == b.text && got[1].from == "viewer");
    }

    // Long strings are cut to kMaxString on a UTF-8 boundary.
    Msg big;
    big.type = MsgType::ChatOut;
    big.text = "a" + std::string(kMaxString, '\xD0');   // 1 + lots of lead bytes
    for (size_t i = 1; i < big.text.size(); i += 2) big.text[i] = '\x9C';
    {
        Decoder dd;
        const auto w = encode(big);
        dd.feed(w.data(), w.size());
        Msg m;
        CHECK(dd.next(m) && m.text.size() <= kMaxString);
        CHECK(!m.text.empty() && (static_cast<uint8_t>(m.text.back()) & 0xC0) == 0x80);
    }

    // Oversized length: refused, and stays refused.
    {
        Decoder dd;
        const uint8_t hdr[4] = {0xff, 0xff, 0x01, 0x00};
        dd.feed(hdr, 4);
        Msg m;
        CHECK(!dd.next(m) && dd.bad());
        const auto w = encode(b);
        dd.feed(w.data(), w.size());
        CHECK(!dd.next(m));
    }

    // A string length pointing past the frame: refused.
    {
        auto w = encode(b);
        w[4 + 35] = 0xff;   // first string's length, low byte
        w[4 + 36] = 0xff;
        Decoder dd;
        dd.feed(w.data(), w.size());
        Msg m;
        CHECK(!dd.next(m) && dd.bad());
    }

    // Trailing junk inside a frame: refused.
    {
        auto w = encode(b);
        w.push_back(0);
        const uint32_t len = static_cast<uint32_t>(w.size() - 4);
        for (int i = 0; i < 4; ++i) w[i] = static_cast<uint8_t>(len >> (8 * i));
        Decoder dd;
        dd.feed(w.data(), w.size());
        Msg m;
        CHECK(!dd.next(m) && dd.bad());
    }

    // VIV-186: the approval question and its answer survive the trip.
    {
        Msg q;
        q.type = MsgType::ApprovalAsk;
        q.client_key = 0xC0A80127ULL << 16 | 50000;
        q.name = "brave-otter-1234"; q.path = std::string(64, 'a');
        q.text = "192.168.1.39:50000"; q.from = "iPhone"; q.incoming = 1;
        Msg r;
        r.type = MsgType::ApprovalReply; r.client_key = q.client_key; r.incoming = 1;
        r.count = kGrantInput | kGrantFiles;
        std::vector<uint8_t> w = encode(q);
        const auto wr = encode(r);
        w.insert(w.end(), wr.begin(), wr.end());
        Decoder dd;
        dd.feed(w.data(), w.size());
        Msg m1, m2;
        CHECK(dd.next(m1) && dd.next(m2));
        CHECK(m1.type == MsgType::ApprovalAsk && m1.client_key == q.client_key);
        CHECK(m1.name == q.name && m1.path == q.path && m1.text == q.text);
        CHECK(m1.from == "iPhone" && m1.incoming == 1);
        CHECK(m2.type == MsgType::ApprovalReply && m2.incoming == 1);
        CHECK(m2.count == (kGrantInput | kGrantFiles));
    }

    if (g_fail) { std::printf("%d check(s) failed\n", g_fail); return 1; }
    std::printf("service_link_protocol_test: all passed\n");
    return 0;
}
