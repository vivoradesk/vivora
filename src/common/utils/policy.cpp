// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#include "common/utils/policy.h"

#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#if defined(VIVORA_WINDOWS)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#endif

namespace vivora::policy {

namespace {

std::string trim(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return s.substr(a, b - a);
}

bool iequals(const std::string& a, const char* b) {
    const size_t n = std::strlen(b);
    if (a.size() != n) return false;
    for (size_t i = 0; i < n; ++i)
        if (std::tolower(static_cast<unsigned char>(a[i]))
            != std::tolower(static_cast<unsigned char>(b[i]))) return false;
    return true;
}

std::optional<int> parse_int(const std::string& s) {
    const std::string t = trim(s);
    if (t.empty()) return std::nullopt;
    char* end = nullptr;
    const long v = std::strtol(t.c_str(), &end, 10);
    if (!end || *end != '\0') return std::nullopt;
    return static_cast<int>(v);
}

// One key from the ini file.  The file is tiny and read rarely (startup,
// Settings), so it is parsed afresh each time rather than cached: an admin's
// edit then applies on the next read without anyone restarting anything.
std::optional<std::string> file_value(const char* key) {
    const std::string path = file_path();
    if (path.empty()) return std::nullopt;
    FILE* fp = std::fopen(path.c_str(), "rb");
    if (!fp) return std::nullopt;

    std::optional<std::string> found;
    bool in_general = true;   // keys before any section header count as General
    char line[4096];
    while (std::fgets(line, sizeof(line), fp)) {
        std::string l = trim(line);
        if (l.size() >= 3 && static_cast<unsigned char>(l[0]) == 0xEF
            && static_cast<unsigned char>(l[1]) == 0xBB
            && static_cast<unsigned char>(l[2]) == 0xBF)
            l = trim(l.substr(3));   // UTF-8 BOM, as Notepad writes it
        if (l.empty() || l[0] == ';' || l[0] == '#') continue;
        if (l.front() == '[' && l.back() == ']') {
            in_general = iequals(trim(l.substr(1, l.size() - 2)), "General");
            continue;
        }
        if (!in_general) continue;
        const size_t eq = l.find('=');
        if (eq == std::string::npos) continue;
        if (!iequals(trim(l.substr(0, eq)), key)) continue;
        std::string v = trim(l.substr(eq + 1));
        if (v.size() >= 2 && v.front() == '"' && v.back() == '"') v = v.substr(1, v.size() - 2);
        found = v;   // last one wins, as in QSettings
    }
    std::fclose(fp);
    return found;
}

#if defined(VIVORA_WINDOWS)
constexpr const wchar_t* kPolicyKey = L"SOFTWARE\\Policies\\Vivora";

std::wstring widen(const char* s) {
    const int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, nullptr, 0);
    std::wstring w(n > 0 ? n - 1 : 0, L'\0');
    if (n > 1) MultiByteToWideChar(CP_UTF8, 0, s, -1, w.data(), n);
    return w;
}

std::string narrow(const wchar_t* s) {
    const int n = WideCharToMultiByte(CP_UTF8, 0, s, -1, nullptr, 0, nullptr, nullptr);
    std::string out(n > 0 ? n - 1 : 0, '\0');
    if (n > 1) WideCharToMultiByte(CP_UTF8, 0, s, -1, out.data(), n, nullptr, nullptr);
    return out;
}

// A REG_SZ comes back as text, a REG_DWORD as its decimal form, so callers
// see one shape whichever type the admin (or an ADMX template) picked.
std::optional<std::string> registry_value(const char* key) {
    const std::wstring name = widen(key);
    DWORD type = 0, size = 0;
    // The 64-bit view: that is where Group Policy and a 64-bit MSI write.
    constexpr DWORD flags = RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ | RRF_RT_REG_DWORD
                          | RRF_SUBKEY_WOW6464KEY;
    if (RegGetValueW(HKEY_LOCAL_MACHINE, kPolicyKey, name.c_str(), flags,
                     &type, nullptr, &size) != ERROR_SUCCESS)
        return std::nullopt;
    if (type == REG_DWORD) {
        DWORD v = 0;
        size = sizeof(v);
        if (RegGetValueW(HKEY_LOCAL_MACHINE, kPolicyKey, name.c_str(), flags,
                         &type, &v, &size) != ERROR_SUCCESS)
            return std::nullopt;
        return std::to_string(static_cast<int>(v));
    }
    std::wstring buf(size / sizeof(wchar_t) + 1, L'\0');
    size = static_cast<DWORD>(buf.size() * sizeof(wchar_t));
    if (RegGetValueW(HKEY_LOCAL_MACHINE, kPolicyKey, name.c_str(), flags,
                     &type, buf.data(), &size) != ERROR_SUCCESS)
        return std::nullopt;
    return trim(narrow(buf.c_str()));
}
#endif

} // namespace

std::string file_path() {
    if (const char* over = std::getenv("VIVORA_POLICY_FILE"); over && *over) return over;
#if defined(VIVORA_WINDOWS)
    const char* pd = std::getenv("ProgramData");
    return pd && *pd ? std::string(pd) + "\\Vivora\\policy.ini" : std::string();
#elif defined(VIVORA_MACOS)
    return "/Library/Application Support/Vivora/policy.ini";
#else
    return "/etc/vivora/policy.ini";
#endif
}

std::optional<std::string> get_string(const char* key) {
#if defined(VIVORA_WINDOWS)
    if (auto v = registry_value(key)) return v;
#endif
    return file_value(key);
}

std::optional<int> get_int(const char* key) {
    const auto s = get_string(key);
    return s ? parse_int(*s) : std::nullopt;
}

bool get_bool(const char* key, bool fallback) {
    const auto v = get_int(key);
    return v ? *v != 0 : fallback;
}

std::string source_of(const char* key) {
#if defined(VIVORA_WINDOWS)
    if (registry_value(key)) return "Group Policy";
#endif
    if (file_value(key)) return file_path();
    return {};
}

} // namespace vivora::policy
