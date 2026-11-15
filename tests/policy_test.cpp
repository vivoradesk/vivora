// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

// Machine policy file parsing (VIV-152).  Only the ini source: the registry
// one would need HKLM write access, and is covered by the deployment test in
// docs/deploying.md.  The test keys are made up so a real policy on the
// machine running the suite cannot satisfy or break them.

#include "check.h"
#include "common/utils/policy.h"

#include <cstdio>
#include <cstdlib>
#include <string>

using namespace vivora;

namespace {

std::string g_path;

void set_env(const char* k, const char* v) {
#if defined(_WIN32)
    _putenv_s(k, v);
#else
    setenv(k, v, 1);
#endif
}

void write_file(const char* text) {
    FILE* fp = std::fopen(g_path.c_str(), "wb");
    std::fputs(text, fp);
    std::fclose(fp);
}

void test_basic_values() {
    write_file("\xEF\xBB\xBF; deployed by IT\n"
               "[General]\n"
               "TestServer = rdv.example.com:7000\n"
               "TestQuoted=\"relay.example.com:7100\"\n"
               "TestNumber=1\n"
               "TestEmpty=\n"
               "TestBad=yes\n");
    CHECK(policy::get_string("TestServer").value_or("") == "rdv.example.com:7000");
    CHECK(policy::get_string("TestQuoted").value_or("") == "relay.example.com:7100");
    CHECK(policy::get_int("TestNumber").value_or(-1) == 1);
    CHECK(policy::get_bool("TestNumber", false));
    // Present but empty is a value, not absence: an empty DSN means "off".
    CHECK(policy::get_string("TestEmpty").has_value());
    CHECK(policy::get_string("TestEmpty").value_or("x").empty());
    CHECK(!policy::get_int("TestBad").has_value());
    CHECK(!policy::get_string("TestMissing").has_value());
    CHECK(policy::get_bool("TestMissing", true));
    CHECK(policy::source_of("TestServer") == g_path);
    CHECK(policy::source_of("TestMissing").empty());
}

void test_keys_are_case_insensitive() {
    write_file("testserver=a:1\n");
    CHECK(policy::get_string("TestServer").value_or("") == "a:1");
}

void test_other_sections_ignored() {
    write_file("TestTop=1\n[Other]\nTestServer=wrong:1\n[General]\nTestNumber=7\n");
    CHECK(policy::get_int("TestTop").value_or(0) == 1);
    CHECK(!policy::get_string("TestServer").has_value());
    CHECK(policy::get_int("TestNumber").value_or(0) == 7);
}

void test_last_value_wins_and_edits_apply() {
    write_file("TestNumber=1\nTestNumber=2\n");
    CHECK(policy::get_int("TestNumber").value_or(0) == 2);
    write_file("TestNumber=0\n");
    CHECK(!policy::get_bool("TestNumber", true));
}

void test_missing_file() {
    std::remove(g_path.c_str());
    CHECK(!policy::get_string("TestServer").has_value());
}

} // namespace

int main() {
    const char* tmp = std::getenv("TEMP");
    if (!tmp) tmp = std::getenv("TMPDIR");
    g_path = std::string(tmp ? tmp : ".") + "/vivora_policy_test.ini";
    set_env("VIVORA_POLICY_FILE", g_path.c_str());
    CHECK(policy::file_path() == g_path);

    test_basic_values();
    test_keys_are_case_insensitive();
    test_other_sections_ignored();
    test_last_value_wins_and_edits_apply();
    test_missing_file();
    std::remove(g_path.c_str());
    return check_report("policy_test");
}
