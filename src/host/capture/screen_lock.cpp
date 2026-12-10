// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#ifdef VIVORA_LINUX

#include "host/capture/screen_lock.h"

#include <dbus/dbus.h>

namespace vivora::host {

namespace {

// GetActive on one screensaver service.  -1 when it is not there.
int screensaver_active(DBusConnection* bus, const char* name, const char* path,
                       const char* iface)
{
    DBusMessage* msg = dbus_message_new_method_call(name, path, iface, "GetActive");
    if (!msg) return -1;
    DBusError err;
    dbus_error_init(&err);
    DBusMessage* reply = dbus_connection_send_with_reply_and_block(bus, msg, 500, &err);
    dbus_message_unref(msg);
    if (!reply) {
        dbus_error_free(&err);
        return -1;
    }
    dbus_bool_t active = FALSE;
    int result = -1;
    if (dbus_message_get_args(reply, &err, DBUS_TYPE_BOOLEAN, &active, DBUS_TYPE_INVALID))
        result = active ? 1 : 0;
    dbus_error_free(&err);
    dbus_message_unref(reply);
    return result;
}

}  // namespace

bool screen_locked() {
    DBusError err;
    dbus_error_init(&err);
    // A private connection: the capture code owns the shared one and
    // pumps it, so a reply here must not land in its queue or vice versa.
    DBusConnection* bus = dbus_bus_get_private(DBUS_BUS_SESSION, &err);
    if (!bus) {
        dbus_error_free(&err);
        return false;
    }
    dbus_connection_set_exit_on_disconnect(bus, FALSE);
    int active = screensaver_active(bus, "org.gnome.ScreenSaver", "/org/gnome/ScreenSaver",
                                    "org.gnome.ScreenSaver");
    if (active < 0)
        active = screensaver_active(bus, "org.freedesktop.ScreenSaver",
                                    "/org/freedesktop/ScreenSaver", "org.freedesktop.ScreenSaver");
    dbus_connection_close(bus);
    dbus_connection_unref(bus);
    return active == 1;
}

}  // namespace vivora::host

#endif  // VIVORA_LINUX
