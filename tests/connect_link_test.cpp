// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

// The vivora://connect link a host shows as a QR code (VIV-169): codes and
// keys read back, and a key only believed when it matches the code.

#include "check.h"
#include "common/utils/connect_link.h"
#include "common/utils/peer_code.h"

#include <cctype>
#include <cstdio>
#include <string>

using namespace vivora;

namespace {

std::string hex(const uint8_t* b, size_t n) {
    std::string s;
    char buf[3];
    for (size_t i = 0; i < n; ++i) {
        std::snprintf(buf, sizeof buf, "%02x", b[i]);
        s += buf;
    }
    return s;
}

void test_round_trip() {
    uint8_t pk[32];
    for (int i = 0; i < 32; ++i) pk[i] = static_cast<uint8_t>(i * 7 + 3);
    const std::string code = peer_code::encode(pk);
    const std::string key = hex(pk, 32);

    connect_link::Link l;
    CHECK(connect_link::parse(connect_link::make(code, key), &l));
    CHECK(l.code == code && l.key_hex == key);

    // Case, whitespace and a fragment don't matter.
    std::string upper = "  VIVORA://CONNECT?CODE=" + code + "&KEY=" + key + "#x \n";
    for (auto& c : upper) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    CHECK(connect_link::parse(upper, &l));
    CHECK(l.code == code && l.key_hex == key);

    // Parameters in either order, extras ignored.
    CHECK(connect_link::parse("vivora://connect?v=1&key=" + key + "&code=" + code, &l));
    CHECK(l.code == code && l.key_hex == key);

    // A key that is not the code's is dropped; the code still stands.
    uint8_t other[32];
    for (int i = 0; i < 32; ++i) other[i] = static_cast<uint8_t>(255 - i);
    CHECK(connect_link::parse(connect_link::make(code, hex(other, 32)), &l));
    CHECK(l.code == code && l.key_hex.empty());

    // A key that is not hex at all, likewise.
    CHECK(connect_link::parse(connect_link::make(code, "zz"), &l));
    CHECK(l.code == code && l.key_hex.empty());

    // A bare code, as typed or as an old code-only QR.
    CHECK(connect_link::parse(" " + code + " ", &l));
    CHECK(l.code == code && l.key_hex.empty());
    CHECK(connect_link::make(code, "") == "vivora://connect?code=" + code);
}

void test_rejects() {
    connect_link::Link l;
    CHECK(!connect_link::parse("", &l));
    CHECK(!connect_link::parse("hello world", &l));
    CHECK(!connect_link::parse("vivora://connect?key=00", &l));             // no code
    CHECK(!connect_link::parse("vivora://connect?code=not-a-code", &l));
    CHECK(!connect_link::parse("https://example.com/?code=swift-tiger-4271", &l));   // other links
    CHECK(!connect_link::parse("vivora://connect?code=" + std::string(40, 'a'), &l));
}

} // namespace

int main() {
    test_round_trip();
    test_rejects();
    return check_report("connect_link_test");
}
