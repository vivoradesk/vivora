// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

// The Windows service agent's clipboard rules (VIV-201): when it may share
// the clipboard at all, CRLF <-> LF, and that writing a viewer's text does
// not send it straight back.

#include "app/win_service/service_clipboard_rules.h"

#include <cstdio>
#include <string>

using namespace vivora::win;

static int g_fail = 0;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #c); ++g_fail; } } while (0)

int main() {
    // Refusal: signed in on Default only.
    CHECK(clipboard_refusal(true, L"Default") == nullptr);
    CHECK(clipboard_refusal(true, L"default") == nullptr);
    CHECK(clipboard_refusal(false, L"Default") != nullptr);
    CHECK(clipboard_refusal(false, L"Winlogon") != nullptr);
    CHECK(clipboard_refusal(true, L"Winlogon") != nullptr);
    CHECK(clipboard_refusal(true, L"Screen-saver") != nullptr);
    CHECK(clipboard_refusal(true, L"") != nullptr);
    CHECK(clipboard_refusal(true, L"Defaults") != nullptr);

    // Newlines.
    CHECK(crlf_to_lf("a\r\nb\r\n") == "a\nb\n");
    CHECK(crlf_to_lf("a\rb") == "a\rb");          // a lone CR is kept
    CHECK(lf_to_crlf("a\nb\n") == "a\r\nb\r\n");
    CHECK(lf_to_crlf("a\r\nb") == "a\r\nb");      // not doubled
    CHECK(lf_to_crlf("\n") == "\r\n");
    CHECK(crlf_to_lf(lf_to_crlf("x\ny\r\nz")) == "x\ny\nz");
    CHECK(crlf_to_lf("") == "" && lf_to_crlf("") == "");

    // Echo: a viewer's text, once written, is not sent back when Windows
    // reports the change (read back with CRLF, normalised to LF).
    ClipboardEchoGuard g;
    const std::string remote = "from the phone\nline 2";
    CHECK(g.should_apply(remote));
    g.applied(remote);
    CHECK(!g.local_changed(crlf_to_lf(lf_to_crlf(remote))));
    CHECK(!g.should_apply(remote));               // a repeat delivery

    // A real local copy goes out once; copying the same again does not.
    CHECK(g.local_changed("copied here"));
    CHECK(!g.local_changed("copied here"));
    // ... and a viewer echoing it back is not written again.
    CHECK(!g.should_apply("copied here"));
    // The viewer's earlier text copied again locally is new again.
    CHECK(g.local_changed(remote));

    // Empty text never crosses.
    CHECK(!g.local_changed(""));
    CHECK(!g.should_apply(""));

    if (g_fail) { std::printf("%d check(s) failed\n", g_fail); return 1; }
    std::printf("service_clipboard_rules_test: all passed\n");
    return 0;
}
