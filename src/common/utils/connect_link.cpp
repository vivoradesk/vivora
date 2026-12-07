// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#include "common/utils/connect_link.h"

#include "common/crypto/host_identity.h"
#include "common/utils/peer_code.h"

#include <algorithm>
#include <cctype>

namespace vivora::connect_link {

namespace {

constexpr const char* kPrefix = "vivora://connect?";

std::string lower_trimmed(const std::string& s) {
    size_t b = 0, e = s.size();
    while (b < e && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
    while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
    std::string out = s.substr(b, e - b);
    std::transform(out.begin(), out.end(), out.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return out;
}

// The value of `name` in an a=1&b=2 query; empty if missing.
std::string query_value(const std::string& query, const std::string& name) {
    size_t pos = 0;
    while (pos <= query.size()) {
        const size_t amp = query.find('&', pos);
        const std::string pair = query.substr(pos, amp == std::string::npos ? std::string::npos : amp - pos);
        const size_t eq = pair.find('=');
        if (eq != std::string::npos && pair.compare(0, eq, name) == 0) return pair.substr(eq + 1);
        if (amp == std::string::npos) break;
        pos = amp + 1;
    }
    return {};
}

} // namespace

bool parse(const std::string& text, Link* out) {
    const std::string t = lower_trimmed(text);
    std::string code, key;
    if (t.rfind(kPrefix, 0) == 0) {
        std::string query = t.substr(std::char_traits<char>::length(kPrefix));
        const size_t hash = query.find('#');
        if (hash != std::string::npos) query.resize(hash);
        code = query_value(query, "code");
        key = query_value(query, "key");
    } else {
        code = t;
    }
    if (code.empty() || code.size() >= peer_code::MAX_CODE_LEN || !peer_code::is_well_formed(code.c_str()))
        return false;
    out->code = code;
    out->key_hex.clear();
    uint8_t pk[32];
    if (peer_code::looks_like_hex_pubkey(key.c_str()) && crypto::hex_decode_32(key, pk)
        && peer_code::encode(pk) == code)
        out->key_hex = key;
    return true;
}

std::string make(const std::string& code, const std::string& key_hex) {
    std::string link = std::string(kPrefix) + "code=" + code;
    if (!key_hex.empty()) link += "&key=" + key_hex;
    return link;
}

} // namespace vivora::connect_link
