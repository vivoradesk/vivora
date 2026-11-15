// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#include "app/gui/crash_reporting.h"

#include "app/gui/crash_reporter.h"
#include "common/utils/log.h"

#include <QDir>
#include <QFileInfo>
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
constexpr const char* P_ENABLED     = "CrashReports";
constexpr const char* P_DSN         = "CrashReportsDsn";

QString policy_file_path() {
    const QString over = qEnvironmentVariable("VIVORA_POLICY_FILE");
    if (!over.isEmpty()) return over;
#if defined(VIVORA_WINDOWS)
    const QString pd = qEnvironmentVariable("ProgramData");
    return pd.isEmpty() ? QString() : pd + "/Vivora/policy.ini";
#elif defined(VIVORA_MACOS)
    return "/Library/Application Support/Vivora/policy.ini";
#else
    return "/etc/vivora/policy.ini";
#endif
}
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
    bool    has_dsn = false;
    QString dsn;
    auto take = [&](QSettings& s, const QString& where) {
        if (s.contains(P_ENABLED)) {
            policy_has_enabled_ = true;
            policy_enabled_     = s.value(P_ENABLED).toInt() != 0;
            log::info(TAG, "policy (%s) turns crash reports %s",
                      where.toUtf8().constData(), policy_enabled_ ? "on" : "off");
        }
        if (s.contains(P_DSN)) {
            has_dsn = true;
            dsn     = s.value(P_DSN).toString().trimmed();
            log::info(TAG, "policy (%s) sets the crash-report endpoint%s",
                      where.toUtf8().constData(), dsn.isEmpty() ? " to none" : "");
        }
    };

    // The file first, so that Group Policy, read second, wins.
    const QString file = policy_file_path();
    if (!file.isEmpty() && QFileInfo::exists(file)) {
        QSettings s(file, QSettings::IniFormat);
        take(s, file);
    }
#if defined(VIVORA_WINDOWS)
    {
        QSettings s("HKEY_LOCAL_MACHINE\\SOFTWARE\\Policies\\Vivora", QSettings::NativeFormat);
        take(s, "Group Policy");
    }
#endif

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
