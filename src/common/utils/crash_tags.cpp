// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#include "common/utils/crash_tags.h"

#include <map>
#include <mutex>
#include <string>

namespace vivora::crash_tags {

namespace {
std::mutex                         g_mu;
std::map<std::string, std::string> g_tags;
Sink                               g_sink = nullptr;
} // namespace

void set(const char* key, const char* value) {
    if (!key || !value) return;
    std::lock_guard<std::mutex> lk(g_mu);
    auto& slot = g_tags[key];
    if (slot == value) return;
    slot = value;
    if (g_sink) g_sink(key, value);
}

void set_sink(Sink sink) {
    std::lock_guard<std::mutex> lk(g_mu);
    g_sink = sink;
    if (!g_sink) return;
    for (const auto& [k, v] : g_tags) g_sink(k.c_str(), v.c_str());
}

} // namespace vivora::crash_tags
