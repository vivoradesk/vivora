// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#pragma once

#include <QObject>
#include <QString>

namespace vivora::gui {

// Opt-in crash reporting as the UI sees it (VIV-155): the user's choice, the
// administrator's policy, and starting or stopping the reporter to match.
//
// Off means nothing is sent, and nothing is even installed: no crash handler,
// no state on disk.  Turning it off deletes reports still waiting to go out.
//
// Machine policy can force it either way and can point reports somewhere else
// (or nowhere).  It is read from, in order:
//   Windows  HKLM\SOFTWARE\Policies\Vivora  (Group Policy), then
//            %ProgramData%\Vivora\policy.ini
//   macOS    /Library/Application Support/Vivora/policy.ini
//   Linux    /etc/vivora/policy.ini
// Keys: CrashReports (0 or 1) and CrashReportsDsn (an empty value switches
// reporting off for good).  VIVORA_POLICY_FILE names a different ini, for
// testing.
class CrashReporting : public QObject {
    Q_OBJECT
    // A build with reporting compiled in and an endpoint to send to.  When
    // false the UI shows the switch disabled and never asks.
    Q_PROPERTY(bool    available    READ available    NOTIFY changed)
    Q_PROPERTY(bool    enabled      READ enabled      NOTIFY changed)
    // Policy decides; the switch is shown locked.
    Q_PROPERTY(bool    policyLocked READ policyLocked NOTIFY changed)
    // Available, not locked, and the user was never asked.
    Q_PROPERTY(bool    needsConsent READ needsConsent NOTIFY changed)
    // Host the reports go to, shown so an admin can see who receives them.
    Q_PROPERTY(QString endpointHost READ endpointHost NOTIFY changed)

public:
    explicit CrashReporting(QObject* parent = nullptr);
    ~CrashReporting() override;

    bool    available()    const { return !dsn_.isEmpty(); }
    bool    enabled()      const;
    bool    policyLocked() const { return policy_has_enabled_; }
    bool    needsConsent() const;
    QString endpointHost() const;

    // The user's answer, from the first-run prompt or the Settings switch.
    Q_INVOKABLE void setEnabled(bool on);

    // Starts or stops the reporter to match the current state.  Called once
    // at startup; setEnabled() calls it too.
    void apply();

    // VIVORA_TEST_CRASH=<seconds>: crash on purpose that long after startup.
    void armTestCrashFromEnv();

signals:
    void changed();

private:
    void read_policy();
    QString database_dir() const;

    int     user_choice_ = -1;      // -1 never asked, 0 off, 1 on
    bool    policy_has_enabled_ = false;
    bool    policy_enabled_     = false;
    QString dsn_;                   // effective endpoint; empty = unavailable
};

} // namespace vivora::gui
