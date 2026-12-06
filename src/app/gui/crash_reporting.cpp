// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#include "app/gui/crash_reporting.h"

#include "app/gui/crash_reporter.h"
#include "common/utils/log.h"
#include "common/utils/policy.h"

#include <QDir>
#include <QSettings>
#include <QStandardPaths>
#include <QTimer>
#include <QUrl>

#ifndef VIVORA_CRASH_DSN_DEFAULT
#define VIVORA_CRASH_DSN_DEFAULT ""
#endif

namespace vivora::gui {

namespace {
constexpr const char* TAG = "CRASH";
constexpr const char* K_USER_CHOICE = "privacy/crashReports";

} // namespace

CrashReporting::CrashReporting(QObject* parent) : QObject(parent) {
    // The user's own choice lives with the rest of the app's settings.
    user_choice_ = QSettings("Vivora", "Vivora").value(K_USER_CHOICE, -1).toInt();
    if (user_choice_ < -1 || user_choice_ > 1) user_choice_ = -1;
    read_policy();
}

CrashReporting::~CrashReporting() {
    crash_reporter::stop();
}

void CrashReporting::read_policy() {
    // Registry (Group Policy) over the file; see common/utils/policy.h.
    if (const auto on = policy::get_int(policy::kCrashReports)) {
        policy_has_enabled_ = true;
        policy_enabled_     = *on != 0;
        log::info(TAG, "policy (%s) turns crash reports %s",
                  policy::source_of(policy::kCrashReports).c_str(),
                  policy_enabled_ ? "on" : "off");
    }
    const auto policy_dsn = policy::get_string(policy::kCrashReportsDsn);
    const bool has_dsn = policy_dsn.has_value();
    const QString dsn  = QString::fromStdString(policy_dsn.value_or(std::string()));
    if (has_dsn)
        log::info(TAG, "policy (%s) sets the crash-report endpoint%s",
                  policy::source_of(policy::kCrashReportsDsn).c_str(),
                  dsn.isEmpty() ? " to none" : "");

    if (!crash_reporter::compiled_in())
        dsn_.clear();
    else if (has_dsn)
        dsn_ = dsn;
    else if (qEnvironmentVariableIsSet("VIVORA_CRASH_DSN"))
        dsn_ = qEnvironmentVariable("VIVORA_CRASH_DSN").trimmed();
    else
        dsn_ = QString::fromUtf8(VIVORA_CRASH_DSN_DEFAULT);
}

bool CrashReporting::enabled() const {
    if (!available()) return false;
    return policy_has_enabled_ ? policy_enabled_ : user_choice_ == 1;
}

bool CrashReporting::needsConsent() const {
    return available() && !policy_has_enabled_ && user_choice_ == -1;
}

QString CrashReporting::endpointHost() const {
    return QUrl(dsn_).host();
}

QString CrashReporting::database_dir() const {
    return QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation)
         + "/crash-reports";
}

void CrashReporting::setEnabled(bool on) {
    if (policy_has_enabled_) return;     // the switch is locked
    const int v = on ? 1 : 0;
    const bool same = (v == user_choice_);
    user_choice_ = v;
    QSettings("Vivora", "Vivora").setValue(K_USER_CHOICE, v);
    if (same) return;
    apply();
    emit changed();
}

void CrashReporting::apply() {
    if (enabled()) {
        if (crash_reporter::running()) return;
        crash_reporter::StartOptions o;
        o.dsn          = dsn_;
        o.database_dir = database_dir();
        o.environment  = qEnvironmentVariable("VIVORA_CRASH_ENVIRONMENT", "production");
        QString err;
        if (!crash_reporter::start(o, &err))
            log::warn(TAG, "crash reporting not started: %s", err.toUtf8().constData());
        return;
    }
    crash_reporter::stop();
    // Off means nothing goes out later either: drop reports that were
    // waiting for the next start, along with the handler's own state.
    QDir dir(database_dir());
    if (dir.exists()) dir.removeRecursively();
}

void CrashReporting::armTestCrashFromEnv() {
    const int sec = qEnvironmentVariableIntValue("VIVORA_TEST_CRASH");
    if (sec <= 0) return;
    log::warn(TAG, "VIVORA_TEST_CRASH set: crashing in %d s", sec);
    QTimer::singleShot(sec * 1000, this, [] { crash_reporter::crash_now(); });
}

} // namespace vivora::gui
