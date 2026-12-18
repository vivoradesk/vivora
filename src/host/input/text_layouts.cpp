// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#include "host/input/text_layouts.h"

namespace vivora::host {

namespace {

// Every quoted string in GVariant text, in order.  GVariant prints strings in
// single quotes, or double quotes when the string holds a single quote, with
// backslash escapes inside.  Structure is not checked: callers only need the
// strings and pair them up themselves.
std::vector<std::string> quoted_strings(const std::string& s) {
    std::vector<std::string> out;
    size_t i = 0;
    while (i < s.size()) {
        const char q = s[i];
        if (q != '\'' && q != '"') {
            ++i;
            continue;
        }
        std::string cur;
        size_t j = i + 1;
        bool closed = false;
        while (j < s.size()) {
            const char c = s[j];
            if (c == '\\' && j + 1 < s.size()) {
                cur += s[j + 1];
                j += 2;
                continue;
            }
            if (c == q) {
                closed = true;
                break;
            }
            cur += c;
            ++j;
        }
        if (!closed) return {};   // truncated output: trust none of it
        out.push_back(cur);
        i = j + 1;
    }
    return out;
}

}  // namespace

std::vector<InputSourceId> parse_input_sources(const std::string& text) {
    const auto strs = quoted_strings(text);
    std::vector<InputSourceId> out;
    if (strs.size() % 2 != 0) return out;
    for (size_t i = 0; i + 1 < strs.size(); i += 2) {
        InputSourceId src;
        src.type = strs[i];
        src.id = strs[i + 1];
        if (src.type == "xkb") {
            const size_t plus = src.id.find('+');
            src.layout = src.id.substr(0, plus);
            if (plus != std::string::npos) src.variant = src.id.substr(plus + 1);
        } else {
            src.layout = "us";
        }
        if (src.layout.empty()) continue;
        out.push_back(src);
    }
    return out;
}

std::vector<std::string> parse_string_list(const std::string& text) {
    return quoted_strings(text);
}

bool parse_accelerator(const std::string& text, Accelerator* out) {
    Accelerator a;
    size_t i = 0;
    while (i < text.size() && text[i] == '<') {
        const size_t end = text.find('>', i);
        if (end == std::string::npos) return false;
        std::string mod = text.substr(i + 1, end - i - 1);
        for (auto& c : mod) c = static_cast<char>(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c);
        if (mod == "super") a.super = true;
        else if (mod == "shift") a.shift = true;
        else if (mod == "control" || mod == "ctrl" || mod == "primary") a.ctrl = true;
        else if (mod == "alt" || mod == "mod1") a.alt = true;
        else return false;   // <Hyper>, <Meta>, ...: not something we can press
        i = end + 1;
    }
    a.key = text.substr(i);
    if (a.key.empty()) return false;
    *out = a;
    return true;
}

std::vector<char32_t> utf8_to_utf32(const std::string& s) {
    std::vector<char32_t> out;
    size_t i = 0;
    while (i < s.size()) {
        const auto b = static_cast<unsigned char>(s[i]);
        size_t len = 0;
        char32_t cp = 0;
        if (b < 0x80) { cp = b; len = 1; }
        else if ((b & 0xE0) == 0xC0) { cp = b & 0x1F; len = 2; }
        else if ((b & 0xF0) == 0xE0) { cp = b & 0x0F; len = 3; }
        else if ((b & 0xF8) == 0xF0) { cp = b & 0x07; len = 4; }
        else { ++i; continue; }                       // stray continuation byte
        if (i + len > s.size()) break;                // truncated tail
        bool ok = true;
        for (size_t k = 1; k < len; ++k) {
            const auto c = static_cast<unsigned char>(s[i + k]);
            if ((c & 0xC0) != 0x80) { ok = false; break; }
            cp = (cp << 6) | (c & 0x3F);
        }
        if (!ok) { ++i; continue; }
        // Overlong forms and surrogates are not characters.
        static const char32_t min_for_len[5] = {0, 0, 0x80, 0x800, 0x10000};
        if (cp >= min_for_len[len] && cp <= 0x10FFFF && !(cp >= 0xD800 && cp <= 0xDFFF))
            out.push_back(cp);
        i += len;
    }
    return out;
}

std::string xkb_layout_for_language(const std::string& tag) {
    // Primary language and region subtags, lower-cased: "pt-BR" -> pt, br.
    std::string lang, region;
    size_t i = 0;
    for (; i < tag.size() && tag[i] != '-' && tag[i] != '_'; ++i) {
        char c = tag[i];
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        if (c < 'a' || c > 'z') return {};
        lang += c;
    }
    if (lang.size() < 2 || lang.size() > 3) return {};
    // The region, when it is the next subtag (skipping a script like "Latn").
    while (i < tag.size()) {
        ++i;
        std::string sub;
        for (; i < tag.size() && tag[i] != '-' && tag[i] != '_'; ++i) {
            char c = tag[i];
            if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
            sub += c;
        }
        if (sub.size() == 2) { region = sub; break; }
        if (sub.size() != 4) break;   // not a script: no region to find
    }
    if (lang == "en") return region == "gb" ? "gb" : "us";
    if (lang == "pt") return region == "br" ? "br" : "pt";
    struct Pair { const char* lang; const char* layout; };
    static const Pair kDiffer[] = {
        {"uk", "ua"}, {"be", "by"}, {"kk", "kz"}, {"cs", "cz"}, {"da", "dk"},
        {"el", "gr"}, {"et", "ee"}, {"ja", "jp"}, {"ko", "kr"}, {"sv", "se"},
        {"sl", "si"}, {"sr", "rs"}, {"he", "il"}, {"hy", "am"}, {"ka", "ge"},
        {"vi", "vn"}, {"zh", "cn"}, {"sq", "al"}, {"nb", "no"}, {"nn", "no"},
        {"fa", "ir"}, {"ar", "ara"}, {"bs", "ba"}, {"ky", "kg"}, {"tg", "tj"},
        {"hi", "in"}, {"ur", "pk"}, {"ga", "ie"}, {"ms", "my"}, {"km", "kh"},
        {"lo", "la"}, {"bn", "bd"}, {"ne", "np"}, {"si", "lk"},
    };
    for (const auto& p : kDiffer)
        if (lang == p.lang) return p.layout;
    return lang;   // ru, de, fr, it, es, pl, tr, lt, lv, hu, ro, fi, ...
}

int source_for_language(const std::vector<InputSourceId>& sources, const std::string& tag) {
    const std::string want = xkb_layout_for_language(tag);
    if (want.empty()) return -1;
    for (size_t i = 0; i < sources.size(); ++i)
        if (sources[i].type == "xkb" && sources[i].layout == want) return static_cast<int>(i);
    if (want == "us" || want == "gb") {
        const std::string other = want == "us" ? "gb" : "us";
        for (size_t i = 0; i < sources.size(); ++i)
            if (sources[i].type == "xkb" && sources[i].layout == other) return static_cast<int>(i);
    }
    return -1;
}

int showing_index(const std::vector<bool>& showing) {
    int found = -1;
    for (size_t i = 0; i < showing.size(); ++i) {
        if (!showing[i]) continue;
        if (found >= 0) return -1;
        found = static_cast<int>(i);
    }
    return found;
}

bool looks_like_layout_labels(const std::vector<std::string>& labels, size_t n_sources) {
    if (n_sources < 2 || labels.size() != n_sources) return false;
    for (const auto& l : labels) {
        const auto cps = utf8_to_utf32(l);
        // Short names are two or three letters, plus a subscript digit
        // (U+2081..) when two sources share one.
        if (cps.empty() || cps.size() > 5) return false;
        for (char32_t c : cps)
            if (c == U' ' || c < 0x20) return false;
    }
    return true;
}

}  // namespace vivora::host
