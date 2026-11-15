// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#include "app/gui/crash_reporter.h"

#include "common/utils/log.h"

#ifdef VIVORA_HAVE_SENTRY
#include "app/gui/crash_uploader.h"
#include "common/utils/crash_tags.h"

#include <QByteArray>
#include <QDir>
#include <QFile>

#include <sentry.h>

#include <memory>
#endif

#include <cstdlib>

namespace vivora::gui::crash_reporter {

#ifdef VIVORA_HAVE_SENTRY

namespace {
constexpr const char* TAG = "CRASH";
std::unique_ptr<CrashUploader> g_uploader;
bool g_running = false;

void transport_send(sentry_envelope_t* envelope, void* state) {
    size_t len = 0;
    char* buf = sentry_envelope_serialize(envelope, &len);
    sentry_envelope_free(envelope);
    if (!buf) return;
    QByteArray body(buf, static_cast<qsizetype>(len));
    sentry_free(buf);
    static_cast<CrashUploader*>(state)->enqueue(std::move(body));
}

int transport_wait(uint64_t timeout_ms, void* state) {
    return static_cast<CrashUploader*>(state)->wait_idle(static_cast<int>(timeout_ms)) ? 0 : 1;
}

void tag_sink(const char* key, const char* value) {
    sentry_set_tag(key, value);
}

// Last look at every event before it is written out.  For a crash this runs
// inside the crash handler, after sentry has filled in the scope, so it is the
// one place that sees the final event.
//
//  - "user": sentry fills user.id with a random per-install id.  Not
//    identifying by itself, but it links every report from one machine, and
//    the promise to users is simpler without it.
//  - debug_meta.images[].code_file: the full path of every loaded module.  For
//    a per-user install that is C:\Users\<name>\AppData\..., which is the
//    Windows account name.  Symbolication matches on debug_id, so the file
//    name alone is enough.  (The minidump has its own copy of the module
//    list; the endpoint's scrubbing rules handle that one, see
//    docs/crash-reports.md.)
const char* base_name(const char* path) {
    const char* base = path;
    for (const char* c = path; *c; ++c)
        if (*c == '\\' || *c == '/') base = c + 1;
    return base;
}

sentry_value_t scrub_event(sentry_value_t event, sentry_hint_t* /*hint*/, void* /*closure*/) {
    sentry_value_remove_by_key(event, "user");

    // sentry hands out one cached, frozen module list, so the images cannot be
    // edited in place: build a copy with the paths cut down to file names.
    sentry_value_t debug_meta = sentry_value_get_by_key(event, "debug_meta");
    sentry_value_t images     = sentry_value_get_by_key(debug_meta, "images");
    const size_t n = sentry_value_get_length(images);
    if (n == 0) return event;
    static const char* const kKeys[] = {"type", "arch", "image_addr", "image_size",
                                        "image_vmaddr", "code_id", "debug_id"};
    sentry_value_t clean = sentry_value_new_list();
    for (size_t i = 0; i < n; ++i) {
        sentry_value_t img = sentry_value_get_by_index(images, i);
        sentry_value_t out = sentry_value_new_object();
        for (const char* k : kKeys) {
            sentry_value_t v = sentry_value_get_by_key(img, k);
            if (sentry_value_is_null(v)) continue;
            sentry_value_incref(v);
            sentry_value_set_by_key(out, k, v);
        }
        for (const char* k : {"code_file", "debug_file"}) {
            const char* p = sentry_value_as_string(sentry_value_get_by_key(img, k));
            if (p && *p) sentry_value_set_by_key(out, k, sentry_value_new_string(base_name(p)));
        }
        sentry_value_append(clean, out);
    }
    sentry_value_t meta = sentry_value_new_object();
    sentry_value_set_by_key(meta, "images", clean);
    sentry_value_set_by_key(event, "debug_meta", meta);
    return event;
}
} // namespace

bool compiled_in() { return true; }
bool running()     { return g_running; }

bool start(const StartOptions& o, QString* error) {
    if (g_running) return true;
    QDir().mkpath(o.database_dir);

    g_uploader = CrashUploader::create(o.dsn, QDir(o.database_dir).filePath("outbox"), error);
    if (!g_uploader) return false;

    sentry_options_t* opts = sentry_options_new();
    sentry_options_set_dsn(opts, o.dsn.toUtf8().constData());
#ifdef _WIN32
    sentry_options_set_database_pathw(
        opts, reinterpret_cast<const wchar_t*>(QDir::toNativeSeparators(o.database_dir).utf16()));
#else
    sentry_options_set_database_path(opts, QFile::encodeName(o.database_dir).constData());
#endif
    sentry_options_set_release(opts, "vivora@" VIVORA_VERSION);
    sentry_options_set_environment(opts, o.environment.toUtf8().constData());

    // What a report may contain is the stack, the version, the OS and the
    // tags in crash_tags (GPU, encoder).  Everything below keeps the rest out.
    //
    // No user is ever set (sentry_set_user is not called anywhere), so the
    // event carries no user id and no IP-address placeholder for the server
    // to fill in.
    //
    // No breadcrumbs: we add none ourselves, and none should ride along from
    // anywhere else.
    sentry_options_set_max_breadcrumbs(opts, 0);
    // No release-health sessions.  They are a ping on every launch, i.e. usage
    // statistics, and the user agreed to crash reports, not to that.
    sentry_options_set_auto_session_tracking(opts, 0);
    sentry_options_set_before_send(opts, scrub_event, nullptr);
    if (qEnvironmentVariableIntValue("VIVORA_CRASH_DEBUG") != 0)
        sentry_options_set_debug(opts, 1);

    sentry_transport_t* tr = sentry_transport_new(transport_send);
    sentry_transport_set_state(tr, g_uploader.get());
    sentry_transport_set_flush_func(tr, transport_wait);
    sentry_transport_set_shutdown_func(tr, transport_wait);
    sentry_options_set_transport(opts, tr);
    sentry_options_set_shutdown_timeout(opts, 3000);

    // sentry_init takes ownership of opts whatever it returns.
    if (sentry_init(opts) != 0) {
        g_uploader.reset();
        if (error) *error = "the crash handler could not be installed";
        return false;
    }
    g_running = true;
    crash_tags::set_sink(tag_sink);
    g_uploader->retry_outbox();
    log::info(TAG, "crash reporting on, reports go to %s",
              g_uploader->endpoint().host().toUtf8().constData());
    return true;
}

void stop() {
    if (!g_running) return;
    crash_tags::set_sink(nullptr);
    sentry_close();          // runs transport_wait with the shutdown timeout
    g_uploader.reset();
    g_running = false;
    log::info(TAG, "crash reporting off");
}

#else  // !VIVORA_HAVE_SENTRY

bool compiled_in() { return false; }
bool running()     { return false; }
bool start(const StartOptions&, QString* error) {
    if (error) *error = "this build has no crash reporting";
    return false;
}
void stop() {}

#endif

void crash_now() {
    log::warn("CRASH", "deliberate test crash");
    volatile int* p = nullptr;
    *p = 0x56495600;
    std::abort();
}

} // namespace vivora::gui::crash_reporter
