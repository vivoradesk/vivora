// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#ifdef VIVORA_LINUX

#include "host/input/gnome_layout_indicator.h"

#include "common/utils/log.h"
#include "host/input/text_layouts.h"

#include <dbus/dbus.h>

#include <chrono>
#include <deque>
#include <utility>

namespace vivora::host {

namespace {

constexpr const char* TAG = "INJECT";
constexpr int CALL_TIMEOUT_MS = 300;

constexpr const char* ACCESSIBLE = "org.a11y.atspi.Accessible";

// AtspiRole / AtspiStateType values (at-spi2-core atspi-constants.h).
constexpr uint32_t ROLE_LABEL = 29;
constexpr uint32_t ROLE_MENU = 33;
constexpr uint32_t ROLE_PANEL = 39;
constexpr uint32_t STATE_SHOWING = 25;

// A locate walks GNOME Shell's whole accessible tree; keep it bounded.
constexpr size_t MAX_NODES = 4000;
constexpr int MAX_DEPTH = 12;

DBusMessage* call(DBusConnection* bus, const char* dest, const char* path, const char* iface,
                  const char* method, const char* arg1 = nullptr, const char* arg2 = nullptr) {
    DBusMessage* msg = dbus_message_new_method_call(dest, path, iface, method);
    if (!msg) return nullptr;
    if (arg1 && arg2)
        dbus_message_append_args(msg, DBUS_TYPE_STRING, &arg1, DBUS_TYPE_STRING, &arg2,
                                 DBUS_TYPE_INVALID);
    DBusError err;
    dbus_error_init(&err);
    DBusMessage* reply = dbus_connection_send_with_reply_and_block(bus, msg, CALL_TIMEOUT_MS, &err);
    dbus_message_unref(msg);
    dbus_error_free(&err);
    return reply;
}

bool children(DBusConnection* bus, const std::string& dest, const std::string& path,
              std::vector<std::pair<std::string, std::string>>* out) {
    out->clear();
    DBusMessage* r = call(bus, dest.c_str(), path.c_str(), ACCESSIBLE, "GetChildren");
    if (!r) return false;
    DBusMessageIter it, arr;
    bool ok = dbus_message_iter_init(r, &it) &&
              dbus_message_iter_get_arg_type(&it) == DBUS_TYPE_ARRAY;
    if (ok) {
        dbus_message_iter_recurse(&it, &arr);
        while (dbus_message_iter_get_arg_type(&arr) == DBUS_TYPE_STRUCT) {
            DBusMessageIter st;
            dbus_message_iter_recurse(&arr, &st);
            const char* name = nullptr;
            const char* obj = nullptr;
            if (dbus_message_iter_get_arg_type(&st) == DBUS_TYPE_STRING) {
                dbus_message_iter_get_basic(&st, &name);
                dbus_message_iter_next(&st);
                if (dbus_message_iter_get_arg_type(&st) == DBUS_TYPE_OBJECT_PATH)
                    dbus_message_iter_get_basic(&st, &obj);
            }
            if (name && obj) out->emplace_back(name, obj);
            dbus_message_iter_next(&arr);
        }
    }
    dbus_message_unref(r);
    return ok;
}

bool role(DBusConnection* bus, const std::string& dest, const std::string& path, uint32_t* out) {
    DBusMessage* r = call(bus, dest.c_str(), path.c_str(), ACCESSIBLE, "GetRole");
    if (!r) return false;
    dbus_uint32_t v = 0;
    DBusError err;
    dbus_error_init(&err);
    const bool ok = dbus_message_get_args(r, &err, DBUS_TYPE_UINT32, &v, DBUS_TYPE_INVALID);
    dbus_error_free(&err);
    dbus_message_unref(r);
    if (ok) *out = v;
    return ok;
}

bool name(DBusConnection* bus, const std::string& dest, const std::string& path, std::string* out) {
    DBusMessage* r = call(bus, dest.c_str(), path.c_str(), "org.freedesktop.DBus.Properties",
                          "Get", ACCESSIBLE, "Name");
    if (!r) return false;
    DBusMessageIter it, var;
    bool ok = dbus_message_iter_init(r, &it) &&
              dbus_message_iter_get_arg_type(&it) == DBUS_TYPE_VARIANT;
    if (ok) {
        dbus_message_iter_recurse(&it, &var);
        ok = dbus_message_iter_get_arg_type(&var) == DBUS_TYPE_STRING;
        if (ok) {
            const char* s = nullptr;
            dbus_message_iter_get_basic(&var, &s);
            *out = s ? s : "";
        }
    }
    dbus_message_unref(r);
    return ok;
}

// -1 on failure, else whether STATE_SHOWING is set.
int showing(DBusConnection* bus, const std::string& dest, const std::string& path) {
    DBusMessage* r = call(bus, dest.c_str(), path.c_str(), ACCESSIBLE, "GetState");
    if (!r) return -1;
    int result = -1;
    DBusMessageIter it, arr;
    if (dbus_message_iter_init(r, &it) && dbus_message_iter_get_arg_type(&it) == DBUS_TYPE_ARRAY) {
        dbus_message_iter_recurse(&it, &arr);
        if (dbus_message_iter_get_arg_type(&arr) == DBUS_TYPE_UINT32) {
            dbus_uint32_t word0 = 0;
            dbus_message_iter_get_basic(&arr, &word0);
            result = (word0 >> STATE_SHOWING) & 1u;
        }
    }
    dbus_message_unref(r);
    return result;
}

}  // namespace

GnomeLayoutIndicator::~GnomeLayoutIndicator() { disconnect(); }

void GnomeLayoutIndicator::disconnect() {
    if (bus_) {
        dbus_connection_close(bus_);
        dbus_connection_unref(bus_);
        bus_ = nullptr;
    }
    label_paths_.clear();
    shell_name_.clear();
}

bool GnomeLayoutIndicator::connect() {
    if (bus_) return true;
    DBusError err;
    dbus_error_init(&err);
    // The accessibility bus is its own bus; the session bus only tells us
    // where it is.
    DBusConnection* session = dbus_bus_get_private(DBUS_BUS_SESSION, &err);
    if (!session) {
        dbus_error_free(&err);
        return false;
    }
    dbus_connection_set_exit_on_disconnect(session, FALSE);
    std::string address;
    if (DBusMessage* r = call(session, "org.a11y.Bus", "/org/a11y/bus", "org.a11y.Bus", "GetAddress")) {
        const char* a = nullptr;
        if (dbus_message_get_args(r, &err, DBUS_TYPE_STRING, &a, DBUS_TYPE_INVALID) && a)
            address = a;
        dbus_error_free(&err);
        dbus_message_unref(r);
    }
    dbus_connection_close(session);
    dbus_connection_unref(session);
    if (address.empty()) return false;

    DBusConnection* a11y = dbus_connection_open_private(address.c_str(), &err);
    if (!a11y) {
        dbus_error_free(&err);
        return false;
    }
    dbus_connection_set_exit_on_disconnect(a11y, FALSE);
    if (!dbus_bus_register(a11y, &err)) {
        dbus_error_free(&err);
        dbus_connection_close(a11y);
        dbus_connection_unref(a11y);
        return false;
    }
    bus_ = a11y;
    return true;
}

bool GnomeLayoutIndicator::locate(size_t n_sources) {
    label_paths_.clear();
    std::vector<std::pair<std::string, std::string>> apps;
    if (!children(bus_, "org.a11y.atspi.Registry", "/org/a11y/atspi/accessible/root", &apps))
        return false;
    for (const auto& app : apps) {
        std::string n;
        if (name(bus_, app.first, app.second, &n) && n == "gnome-shell") {
            shell_name_ = app.first;
            break;
        }
    }
    if (shell_name_.empty()) return false;
    std::string root;
    for (const auto& app : apps)
        if (app.first == shell_name_) root = app.second;

    struct Node { std::string path; uint32_t role; int depth; };
    std::deque<Node> queue;
    queue.push_back({root, 0, 0});
    size_t visited = 0;
    std::vector<std::pair<std::string, std::string>> kids;
    while (!queue.empty() && visited < MAX_NODES) {
        const Node node = queue.front();
        queue.pop_front();
        ++visited;
        if (!children(bus_, shell_name_, node.path, &kids)) continue;
        // The indicator: a panel inside the "Keyboard" menu button whose
        // children are exactly one short label per input source.
        if (node.role == ROLE_PANEL && kids.size() == n_sources) {
            std::vector<std::string> names;
            bool labels = true;
            for (const auto& k : kids) {
                uint32_t r = 0;
                std::string nm;
                if (!role(bus_, k.first, k.second, &r) || r != ROLE_LABEL ||
                    !name(bus_, k.first, k.second, &nm)) {
                    labels = false;
                    break;
                }
                names.push_back(nm);
            }
            if (labels && looks_like_layout_labels(names, n_sources)) {
                for (const auto& k : kids) label_paths_.push_back(k.second);
                return true;
            }
        }
        if (node.depth >= MAX_DEPTH) continue;
        for (const auto& k : kids) {
            uint32_t r = 0;
            if (!role(bus_, k.first, k.second, &r)) continue;
            // Only a panel directly under a menu can be the indicator, but
            // the walk has to go through everything above it.
            if (r == ROLE_PANEL && node.role != ROLE_MENU) r = 0;
            queue.push_back({k.second, r, node.depth + 1});
        }
    }
    return false;
}

int GnomeLayoutIndicator::current(size_t n_sources) {
    if (n_sources < 2) return 0;
    for (int attempt = 0; attempt < 2; ++attempt) {
        if (!connect()) break;
        if (label_paths_.size() != n_sources) {
            // A walk of the whole shell is tens of milliseconds; after a miss
            // do not repeat it on every keystroke.
            if (gave_up_ && std::chrono::steady_clock::now() - last_miss_ < std::chrono::seconds(30))
                return -1;
            const auto t0 = std::chrono::steady_clock::now();
            const bool found = locate(n_sources);
            const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - t0).count();
            if (!found) {
                if (!gave_up_)
                    log::warn(TAG, "text input: cannot find GNOME's layout indicator over "
                              "AT-SPI (%lld ms); assuming the first layout is active",
                              static_cast<long long>(ms));
                gave_up_ = true;
                last_miss_ = std::chrono::steady_clock::now();
                disconnect();
                return -1;
            }
            log::info(TAG, "text input: GNOME layout indicator found (%lld ms)",
                      static_cast<long long>(ms));
            gave_up_ = false;
        }
        std::vector<bool> on;
        bool failed = false;
        for (const auto& p : label_paths_) {
            const int s = showing(bus_, shell_name_, p);
            if (s < 0) { failed = true; break; }
            on.push_back(s == 1);
        }
        if (!failed) {
            const int idx = showing_index(on);
            if (idx >= 0) return idx;
        }
        // Stale objects (GNOME Shell restarted, sources edited): find them again.
        disconnect();
    }
    return -1;
}

}  // namespace vivora::host

#endif  // VIVORA_LINUX
