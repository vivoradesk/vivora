// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

// ChatChannel (VIV-153): ack, resend, dedup, give-up and UTF-8 truncation.

#include "common/protocol/chat_channel.h"

#include <cstdio>
#include <string>

using vivora::protocol::ChatChannel;

static int g_fail = 0;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #c); ++g_fail; } } while (0)

static void test_delivery_and_ack() {
    ChatChannel a, b;
    auto p = a.send("hello", 0);
    CHECK(!p.empty());
    CHECK(a.pending() == 1);

    std::vector<uint8_t> ack;
    std::string text;
    CHECK(b.receive(p.data(), p.size(), ack, text));
    CHECK(text == "hello");
    CHECK(!ack.empty());

    std::vector<uint8_t> none;
    std::string t2;
    CHECK(!a.receive(ack.data(), ack.size(), none, t2));
    CHECK(none.empty());
    CHECK(a.pending() == 0);
    CHECK(a.due(10'000).empty());
}

static void test_lost_ack_is_not_shown_twice() {
    ChatChannel a, b;
    auto p = a.send("once", 0);
    std::vector<uint8_t> ack;
    std::string text;
    CHECK(b.receive(p.data(), p.size(), ack, text));   // ack "lost"

    CHECK(a.due(100).empty());                          // too early
    auto again = a.due(ChatChannel::RESEND_MS);
    CHECK(again.size() == 1);

    std::string t2;
    CHECK(!b.receive(again[0].data(), again[0].size(), ack, t2));  // repeat
    CHECK(!ack.empty());                                // but acked again
    std::vector<uint8_t> none;
    a.receive(ack.data(), ack.size(), none, t2);
    CHECK(a.pending() == 0);
}

static void test_gives_up() {
    ChatChannel a;
    a.send("nobody home", 0);
    int64_t t = 0;
    for (int i = 0; i < ChatChannel::MAX_SENDS + 2; ++i) {
        t += ChatChannel::RESEND_MS;
        a.due(t);
    }
    CHECK(a.pending() == 0);
    CHECK(a.dropped() == 1);
}

static void test_truncation() {
    // 3-byte UTF-8 character straddling the limit is dropped whole.
    std::string s(ChatChannel::MAX_TEXT - 1, 'x');
    s += "\xE2\x82\xAC";   // EURO SIGN
    const std::string t = ChatChannel::truncate_utf8(s, ChatChannel::MAX_TEXT);
    CHECK(t.size() == ChatChannel::MAX_TEXT - 1);

    ChatChannel a, b;
    auto p = a.send(s, 0);
    std::vector<uint8_t> ack;
    std::string text;
    CHECK(b.receive(p.data(), p.size(), ack, text));
    CHECK(text.size() == ChatChannel::MAX_TEXT - 1);

    CHECK(a.send("", 0).empty());
}

static void test_garbage() {
    ChatChannel b;
    std::vector<uint8_t> ack;
    std::string text;
    const uint8_t short_buf[3] = {1, 2, 3};
    CHECK(!b.receive(short_buf, sizeof(short_buf), ack, text));
    const uint8_t bad_kind[6] = {9, 0, 0, 0, 0, 'x'};
    CHECK(!b.receive(bad_kind, sizeof(bad_kind), ack, text));
    CHECK(ack.empty());
    const uint8_t empty_msg[6] = {ChatChannel::KIND_MESSAGE, 1, 0, 0, 0, 0};
    CHECK(!b.receive(empty_msg, sizeof(empty_msg), ack, text));
    // from_len pointing past the end of the packet.
    const uint8_t long_from[8] = {ChatChannel::KIND_MESSAGE, 2, 0, 0, 0, 9, 'a', 'b'};
    CHECK(!b.receive(long_from, sizeof(long_from), ack, text));
    CHECK(ack.empty());
}

static void test_from_label() {
    ChatChannel host, viewer;
    std::vector<uint8_t> ack;
    std::string text, from = "stale";

    // The host's own words: no label.
    auto p = host.send("hi all", 0);
    CHECK(viewer.receive(p.data(), p.size(), ack, text, &from));
    CHECK(text == "hi all");
    CHECK(from.empty());

    // Relayed from another viewer: labelled, and the text is intact.
    p = host.send("on it", 0, "office-pc");
    CHECK(viewer.receive(p.data(), p.size(), ack, text, &from));
    CHECK(from == "office-pc");
    CHECK(text == "on it");

    // An over-long label is cut to MAX_FROM on a UTF-8 boundary.
    std::string big(ChatChannel::MAX_FROM - 1, 'n');
    big += "\xD0\x96";   // 2-byte letter straddling the limit
    p = host.send("x", 0, big);
    CHECK(viewer.receive(p.data(), p.size(), ack, text, &from));
    CHECK(from.size() == ChatChannel::MAX_FROM - 1);
    CHECK(text == "x");
}

int main() {
    test_delivery_and_ack();
    test_lost_ack_is_not_shown_twice();
    test_gives_up();
    test_truncation();
    test_garbage();
    test_from_label();
    if (g_fail) { std::printf("%d check(s) failed\n", g_fail); return 1; }
    std::printf("chat_channel_test: all passed\n");
    return 0;
}
