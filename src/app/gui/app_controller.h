// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#pragma once

#include "app/chat_bridge.h"
#include "app/clipboard_bridge.h"
#include "app/file_bridge.h"
#include "app/gui/address_book.h"
#include "app/gui/announcements_client.h"
#include "app/gui/cloud_client.h"
#include "app/gui/device_mesh_model.h"
#include "app/gui/machine_install.h"
#include "app/gui/polls_client.h"
#include "app/gui/settings.h"
#include "app/gui/crash_reporting.h"
#include "app/gui/update_checker.h"
#include "app/gui/wake_readiness.h"
#include "host/session/host_approval_gate.h"

#include <QHash>
#include <QObject>
#include <QPair>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QTimer>
#include <QVariantList>
#include <chrono>
#include <memory>
#include <vector>

namespace vivora::gui {

class Tray;
class HostWorker;
class NetworkChangeWatcher;
class ViewSession;
class ClipboardSync;
class ServiceLink;

// Top-level QML bridge.  Owns the Settings, AddressBook, Tray and (in
// Phase A.1) the actual host / view session workers.  Exposed to QML as
// the singleton `App`.
//
// Phase A scope: state machine + identity load + tray wiring.  startSharing
// / connectToPeer just flip a bool for UI smoke testing — they do not yet
// spin up host_loop or view_loop.  Wiring comes in Phase A.1.
class AppController : public QObject {
    Q_OBJECT

    // Build version, single-sourced from CMake's project(VERSION) via the
    // VIVORA_VERSION compile definition.  Settings -> About used to carry a
    // hardcoded literal, which drifts the moment we ship 0.1.1.
    Q_PROPERTY(QString appVersion    READ appVersion    CONSTANT)
    // The UI's two typefaces, resolved to a family that actually exists on
    // this machine.  QML cannot do this itself: font.family takes ONE name,
    // and the QML font type exposes no `families` list, so the CSS-style
    // stacks the QML used to carry ("JetBrains Mono, Cascadia Mono, ...")
    // were looked up verbatim, matched nothing, and every one of them fell
    // back to the default face.
    Q_PROPERTY(QString monoFont      READ monoFont      CONSTANT)
    Q_PROPERTY(QString sansFont      READ sansFont      CONSTANT)
    // False when the desktop offers no StatusNotifier host -- stock GNOME
    // without the AppIndicator extension, for one.  The app still runs; the
    // window just becomes the only way to reach it, so closing it has to
    // quit rather than hide.
    Q_PROPERTY(bool    trayAvailable READ trayAvailable CONSTANT)
    // Encoder backends this platform actually has, in the order the Settings
    // combo shows them.  The list used to be a hardcoded AMF/NVENC/QSV in QML,
    // which named three Windows backends to a Linux user.
    Q_PROPERTY(QStringList encoderOptions READ encoderOptions CONSTANT)
    Q_PROPERTY(bool    sharing       READ sharing       NOTIFY sharingChanged)
    Q_PROPERTY(int     clientCount   READ clientCount   NOTIFY clientCountChanged)
    Q_PROPERTY(QString myPeerCode    READ myPeerCode    NOTIFY identityChanged)
    // VIV-152: the Vivora service hosts this machine (machine-wide install),
    // so this app does not share on its own; machinePeerCode is the code
    // viewers use to reach it ("" until the service has run once).
    Q_PROPERTY(bool    machineService  READ machineService  CONSTANT)
    Q_PROPERTY(QString machinePeerCode READ machinePeerCode NOTIFY machinePeerCodeChanged)
    Q_PROPERTY(QString machinePubkeyHex READ machinePubkeyHex NOTIFY machinePeerCodeChanged)
    // VIV-195: this window is talking to the service, so chat and files with
    // the service's viewers work from here (clientCount is theirs then).
    Q_PROPERTY(bool    serviceLinked   READ serviceLinked   NOTIFY serviceLinkedChanged)
    Q_PROPERTY(QString myPubkeyHex   READ myPubkeyHex   NOTIFY identityChanged)
    // VIV-23: this device's key fingerprint (canonical short form) —
    // read-only, shown in Settings for out-of-band comparison.
    Q_PROPERTY(QString myFingerprint READ myFingerprint NOTIFY identityChanged)
    // VIV-151 unattended access: a password is set for this host.
    Q_PROPERTY(bool    accessPasswordSet READ accessPasswordSet NOTIFY accessPasswordChanged)
    // True while a new password is being stretched (a few hundred ms).
    Q_PROPERTY(bool    accessPasswordBusy READ accessPasswordBusy NOTIFY accessPasswordChanged)
    // Viewers that came in with the access password, nobody having approved
    // them: [{ key, name, since, until, active }].  Main.qml shows a banner;
    // a live row cannot be dismissed, an ended one can.
    Q_PROPERTY(QVariantList passwordSessions READ passwordSessions NOTIFY passwordSessionsChanged)
    Q_PROPERTY(int     activeViews   READ activeViews   NOTIFY activeViewsChanged)
    Q_PROPERTY(vivora::gui::Settings* settings    READ settings    CONSTANT)
    Q_PROPERTY(vivora::gui::AddressBook* peers    READ peers       CONSTANT)
    // VIV-155 opt-in crash reporting: owned by run_gui, set before QML loads.
    Q_PROPERTY(vivora::gui::CrashReporting* crash READ crash       CONSTANT)
    // License status (VIV-29) — verified offline against the embedded
    // Vivora public key.  licensePro gates the "Pro" badge + commercial use
    // (managed relay); licenseTier / licenseExpiry drive Settings → About.
    Q_PROPERTY(bool    licenseValid  READ licenseValid  NOTIFY licenseChanged)
    Q_PROPERTY(bool    licensePro    READ licensePro    NOTIFY licenseChanged)
    Q_PROPERTY(QString licenseTier   READ licenseTier   NOTIFY licenseChanged)
    Q_PROPERTY(QString licenseExpiry READ licenseExpiry NOTIFY licenseChanged)
    // VIV-31 account: signed-in email + whether we have a session.  License
    // is fetched from the cloud automatically once signed in.
    Q_PROPERTY(QString accountEmail    READ accountEmail    NOTIFY accountChanged)
    Q_PROPERTY(bool    accountLoggedIn READ accountLoggedIn NOTIFY accountChanged)
    // VIV-138: still "logged in" (we keep the email and the offline license),
    // but the cloud has stopped accepting us and only a fresh sign-in fixes it.
    Q_PROPERTY(bool    accountSessionExpired READ accountSessionExpired NOTIFY accountChanged)
    // VIV-52 device mesh.  myDevices is the account's live device list; the
    // "My Devices" UI binds to it when signed in.  deviceMeshTier gates the
    // surface ("pro" when Pro-licensed, else "free"); meshRefreshing drives the
    // cached/UPDATING… state while a /devices/me fetch is in flight.
    Q_PROPERTY(vivora::gui::DeviceMeshModel* myDevices READ myDevices CONSTANT)
    // VIV-207: Settings → Wake-on-LAN.
    Q_PROPERTY(vivora::gui::WakeReadiness* wakeReadiness READ wakeReadiness CONSTANT)
    Q_PROPERTY(QString deviceMeshTier  READ deviceMeshTier  NOTIFY meshChanged)
    Q_PROPERTY(bool    meshRefreshing  READ meshRefreshing  NOTIFY meshRefreshingChanged)
    // VIV-69 update check: a build newer than VIVORA_VERSION is published.
    Q_PROPERTY(bool    updateAvailable READ updateAvailable NOTIFY updateChanged)
    Q_PROPERTY(QString updateVersion   READ updateVersion   NOTIFY updateChanged)
    Q_PROPERTY(QString updateNotes     READ updateNotes     NOTIFY updateChanged)
    // VIV-70 announcement modal (one eligible item shown at launch).
    Q_PROPERTY(bool         announcementVisible  READ announcementVisible  NOTIFY announcementChanged)
    Q_PROPERTY(QString      announcementType     READ announcementType     NOTIFY announcementChanged)
    Q_PROPERTY(QString      announcementTitle    READ announcementTitle    NOTIFY announcementChanged)
    Q_PROPERTY(QString      announcementBody     READ announcementBody     NOTIFY announcementChanged)
    Q_PROPERTY(QString      announcementImageUrl READ announcementImageUrl NOTIFY announcementChanged)
    Q_PROPERTY(QVariantList announcementButtons  READ announcementButtons  NOTIFY announcementChanged)
    // VIV-71 poll modal.
    Q_PROPERTY(bool         pollVisible      READ pollVisible      NOTIFY pollChanged)
    Q_PROPERTY(QString      pollQuestion     READ pollQuestion     NOTIFY pollChanged)
    Q_PROPERTY(QString      pollBody         READ pollBody         NOTIFY pollChanged)
    Q_PROPERTY(QString      pollResponseType READ pollResponseType NOTIFY pollChanged)
    Q_PROPERTY(QVariantList pollOptions      READ pollOptions      NOTIFY pollChanged)
    Q_PROPERTY(bool         pollShowResults  READ pollShowResults  NOTIFY pollChanged)
    Q_PROPERTY(QVariantMap  pollResults      READ pollResults      NOTIFY pollResultsChanged)

public:
    explicit AppController(QObject* parent = nullptr);
    ~AppController() override;

    QString appVersion() const;
    QString monoFont() const;
    QString sansFont() const;
    QStringList encoderOptions() const;
    bool    trayAvailable() const { return trayAvailable_; }
    void    setTrayAvailable(bool v) { trayAvailable_ = v; }

    bool    sharing() const     { return sharing_; }
    int     clientCount() const { return clientCount_; }
    QString myPeerCode() const  { return myPeerCode_; }
    bool    machineService() const  { return machineService_; }
    QString machinePeerCode() const { return machinePeerCode_; }
    QString machinePubkeyHex() const { return machinePubkeyHex_; }
    bool    serviceLinked() const;
    QString myPubkeyHex() const { return myPubkeyHex_; }
    QString myFingerprint() const { return myFingerprint_; }
    int     activeViews() const { return activeViews_; }
    Settings*    settings() const { return settings_.get(); }
    AddressBook* peers()    const { return peers_.get(); }
    CrashReporting* crash() const { return crash_; }
    void setCrashReporting(CrashReporting* c) { crash_ = c; }

    bool    licenseValid() const  { return licenseValid_; }
    bool    licensePro()   const  { return licensePro_; }
    QString licenseTier()  const  { return licensePro_ ? QStringLiteral("Pro")
                                          : QStringLiteral("Free"); }
    QString licenseExpiry() const { return licenseExpiry_; }

    QString accountEmail()    const { return accountEmail_; }
    bool    accountLoggedIn() const { return !accountEmail_.isEmpty(); }
    bool    accountSessionExpired() const { return sessionExpired_; }

    DeviceMeshModel* myDevices() const { return myDevices_.get(); }
    WakeReadiness* wakeReadiness() const { return wakeReadiness_.get(); }
    // "pro" when Pro-licensed (trial folded into pro until VIV-108), else "free".
    // Not signed in also gates to "free".
    QString deviceMeshTier() const {
        return (accountLoggedIn() && licensePro_) ? QStringLiteral("pro")
                                                  : QStringLiteral("free");
    }
    bool    meshRefreshing()  const { return meshRefreshing_; }

    bool    updateAvailable() const { return updateAvailable_; }
    QString updateVersion()   const { return updateVersion_; }
    QString updateNotes()     const { return updateNotes_; }

    bool         announcementVisible()  const { return annVisible_; }
    QString      announcementType()     const { return annType_; }
    QString      announcementTitle()    const { return annTitle_; }
    QString      announcementBody()     const { return annBody_; }
    QString      announcementImageUrl() const { return annImage_; }
    QVariantList announcementButtons()  const { return annButtons_; }

    bool         pollVisible()      const { return pollVisible_; }
    QString      pollQuestion()     const { return pollQuestion_; }
    QString      pollBody()         const { return pollBody_; }
    QString      pollResponseType() const { return pollType_; }
    QVariantList pollOptions()      const { return pollOptions_; }
    bool         pollShowResults()  const { return pollShowResults_; }
    QVariantMap  pollResults()      const { return pollResults_; }

    // Wired from main.cpp at app init.  AppController borrows the tray
    // pointer; ownership stays with gui_main().
    void setTray(Tray* tray);

public slots:
    void startSharing();
    void stopSharing();
    // viewOnly (VIV-153) asks the host for a session without input or
    // clipboard; QML passes it from the "Connect view-only" menu item.
    void connectToPeer(const QString& peerCodeOrHex,
                       const QString& accountPubkeyHex = QString(),
                       bool viewOnly = false,
                       const QString& accessPassword = QString());
    // VIV-151: dial with the host's unattended-access password.  A wrong or
    // locked-out password comes back as passwordRequired().
    // VIV-196: a session to the same peer still waiting for approval is
    // replaced by the password one.
    Q_INVOKABLE void connectWithPassword(const QString& peerCodeOrHex,
                                         const QString& password,
                                         bool viewOnly = false);
    // VIV-52: connect to one of our own account devices.  Pre-pins the
    // device's known mesh key (when it's a current active member) so the
    // viewer skips the first-connect TOFU dialog, then dials its peer code.
    // Any doubt (empty/warned/undecodable key, pin failure) falls back to
    // connectToPeer — the user just sees the normal TOFU prompt.
    Q_INVOKABLE void connectToAccountDevice(const QString& peerCode,
                                            const QString& pubkeyHex);
    void disconnectView(int viewId);
    void openSettings();
    // Asks for confirmation if there are active sessions, then exits the
    // QApplication.  Hooked to the tray "Quit" entry and to the QML
    // settings dialog Quit button.
    void quit();
    // Brings the main window back from the tray.  Wired from QML.
    void showMainWindow();

    // VIV-53 connection approval — QML calls these from the
    // ConnectionApprovalDialog buttons.  `key` is the per-client
    // identifier the controller surfaced via connectionApprovalRequested.
    // `remember` (VIV-61) pins the viewer as trusted so future connects
    // from the same key auto-accept ("don't ask again").  input/clipboard/
    // audio/fileTransfer (VIV-60/VIV-65) are the per-connection capability
    // grants from the dialog toggles.
    Q_INVOKABLE void approveConnection(const QString& key, bool remember = false,
                                       bool input = true, bool clipboard = true,
                                       bool audio = true,
                                       bool fileTransfer = false);
    Q_INVOKABLE void rejectConnection(const QString& key);

    // VIV-153 text chat with connected viewers.  Goes to every approved
    // viewer; returns false when nobody is connected to receive it.
    Q_INVOKABLE bool sendHostChat(const QString& text);

    // VIV-153 Wake-on-LAN for an offline account device, relayed by another
    // of the account's devices that is online on its network.  The outcome
    // arrives as a toast.
    // The vivora://connect link a phone scans to reach `code` (VIV-169).
    // With the key the phone pins it on first contact and skips the "is this
    // the right computer?" prompt; without it the code alone is shown.
    Q_INVOKABLE QString connectLink(const QString& code, const QString& keyHex) const;
    // VIV-204/205/206: wakeDevice only wakes; wakeAndConnect also connects
    // once the device is online (wakeDeviceOnline tells QML to dial).  A
    // device on this machine's own LAN is woken directly, without the cloud.
    Q_INVOKABLE void wakeDevice(const QString& deviceId, const QString& deviceName);
    Q_INVOKABLE void wakeAndConnect(const QString& deviceId, const QString& deviceName);
    // VIV-39 file transfer with connected viewers.  pickAndSendFiles() opens
    // a file picker and offers the files to every approved viewer;
    // cancelHostFile() stops one transfer; showFileInFolder() opens the
    // folder a received file landed in.  Progress arrives as hostFileEvent.
    Q_INVOKABLE void pickAndSendFiles();
    Q_INVOKABLE void cancelHostFile(const QString& clientKey, int id, bool incoming);
    Q_INVOKABLE void showFileInFolder(const QString& path);
    Q_INVOKABLE QString fileReceiveDir() const;

    // Force an immediate rendezvous re-registration.  QML calls this
    // from the Refresh button in the sharing card.
    Q_INVOKABLE void refreshRendezvous();

    // VIV-151: set (or replace) / remove this host's unattended-access
    // password.  set returns false at once for a too-short password; the
    // rest happens off the GUI thread and ends in accessPasswordChanged
    // plus a toast.
    Q_INVOKABLE bool setAccessPassword(const QString& password);
    Q_INVOKABLE void clearAccessPassword();
    Q_INVOKABLE int  minAccessPasswordLength() const;
    // Drop a viewer that came in with the password (`key` from
    // passwordSessions) and take back its remembered trust.
    Q_INVOKABLE void disconnectPasswordSession(const QString& key);
    // Remove an ended row from passwordSessions.
    Q_INVOKABLE void dismissPasswordSession(const QString& key);
    QVariantList passwordSessions() const;
    bool accessPasswordSet() const  { return accessPasswordSet_; }
    bool accessPasswordBusy() const { return accessPasswordBusy_; }

    // VIV-23 TOFU trust prompt resolution — QML calls this from the
    // TrustPromptDialog buttons.  trust=true pins (or replaces) the peer's
    // key in known_peers.txt and re-dials the connect that was paused;
    // trust=false drops the attempt.
    Q_INVOKABLE void resolveTrustPrompt(bool trust);

    // Small QML helper: put `text` on the system clipboard (used by the
    // copy button next to the fingerprint in Settings, VIV-23).
    Q_INVOKABLE void copyToClipboard(const QString& text);

    // VIV-111 (macOS): open the Screen Recording pane of System Settings so
    // the user can grant the permission.  No-op on other platforms.
    Q_INVOKABLE void openScreenRecordingSettings();

    // VIV-29: import a license token file — copies it next to the config as
    // license.bin, points the setting at it and re-verifies.  Accepts a
    // plain path or a file:// URL (from the QML file dialog).
    Q_INVOKABLE void importLicense(const QString& pathOrUrl);
    // Re-read + verify the configured license file.  Called on startup and
    // whenever the license path changes.
    Q_INVOKABLE void refreshLicense();

    // VIV-31 account actions (call the vivora-cloud API).
    Q_INVOKABLE void signUp(const QString& email, const QString& password);
    Q_INVOKABLE void logIn(const QString& email, const QString& password);
    // leaveAccount: also remove this device from the account, so the other
    // devices stop treating it as their own (and stop skipping the approval
    // prompt for it).  The Sign out button leaves; the automatic sign-outs
    // after this device was removed elsewhere pass false (VIV-182).
    Q_INVOKABLE void logOut(bool leaveAccount = true);
    // Re-pull the license from the cloud for the signed-in account.
    Q_INVOKABLE void refreshLicenseFromCloud();
    // Open the Pro checkout page (website) in the browser, passing the
    // account id so Paddle binds the subscription to it.
    Q_INVOKABLE void openUpgradePage();
    // Open the releases/download page for the available update (VIV-69).
    Q_INVOKABLE void openDownloadPage();
    // VIV-70: open an announcement button's URL / dismiss the current modal.
    Q_INVOKABLE void openAnnouncementUrl(const QString& url);
    Q_INVOKABLE void dismissAnnouncement();
    // VIV-71: submit the current poll's answer / dismiss the poll modal.
    // choice = list of option-id strings; rating = 1-5 (0 if N/A).
    Q_INVOKABLE void submitPollResponse(const QVariantList& choice, int rating,
                                        const QString& comment);
    Q_INVOKABLE void dismissPoll();

signals:
    void machinePeerCodeChanged();
    void serviceLinkedChanged();
    // Transient, in-window message.  main.qml turns this into the same toast
    // the copy/rename actions use.  Anything a user needs to READ has to come
    // through here rather than a tray balloon: on Linux the tray may be absent
    // entirely, and QSystemTrayIcon::supportsMessages() is false on plenty of
    // desktops that do have one, so balloons get silently dropped.
    void toastRequested(const QString& message);
    // VIV-205: a device being woken came online; `connect` = dial it now.
    void wakeDeviceOnline(const QString& deviceId, bool connect);
    void passwordSessionsChanged();
    // VIV-151 unattended-access password state changed.
    void accessPasswordChanged();
    // VIV-151: dialling `peer` needs a (different) password.  `message` says
    // why ("Wrong password", locked out, VIV-196: "needs its access
    // password") and is empty for a first ask.  viewOnly: what the user had
    // asked for, kept for the retry.
    void passwordRequired(const QString& peer, const QString& message, bool viewOnly);
    // VIV-196: a connect to `peer` waits for the person there to accept, and
    // that host also takes its access password: offer to enter it.  Ended
    // once the session was accepted, superseded or gone.
    void passwordOffered(const QString& peer, bool viewOnly);
    void passwordOfferEnded(const QString& peer);
    // A connection failed in the one way the Vivora-operated relay would have
    // fixed -- the peer was found, the direct path did not come up -- and the
    // relay was skipped for want of a Pro licence.  QML turns this into an
    // explanation with an upgrade button, because otherwise the user sees a
    // bare "couldn't reach that host" and never learns a relay exists.
    void proRelayWouldHelp(const QString& peer);
    void sharingChanged();
    void clientCountChanged();
    // VIV-153: a viewer sent a chat message.  `from` is its device name.
    void hostChatReceived(const QString& from, const QString& text);
    // The person clicked the "Message from" notification: show and focus
    // the chat window.
    void hostChatOpenRequested();
    // VIV-39: one transfer changed.  `t` has key (client key), id, incoming,
    // from, name, size, done, state ("offered"|"started"|"progress"|
    // "completed"|"failed"|"cancelled"), path, error.
    void hostFileEvent(const QVariantMap& t);
    void identityChanged();
    void activeViewsChanged();
    // Open the settings dialog.  Connected to QML which loads
    // SettingsDialog.qml on demand.
    void settingsRequested();
    // Bring the window to the foreground.
    void showWindowRequested();
    // License status changed (loaded / imported / expired).
    void licenseChanged();
    // Account state changed (signed in / out).
    void accountChanged();
    // VIV-52: device-mesh tier changed / a refresh started or finished.
    void meshChanged();
    void meshRefreshingChanged();
    // A newer build is available (VIV-69) — QML shows the update banner.
    void updateChanged();
    // An announcement is ready to show / was dismissed (VIV-70).
    void announcementChanged();
    // A poll is ready to show / was answered (VIV-71); results arrived.
    void pollChanged();
    void pollResultsChanged();
    // Account action failed — QML shows the message inline in the form.
    void accountError(const QString& message);
    // VIV-111 (macOS): a share was requested without the Screen Recording
    // grant.  QML shows a dialog with `message` + an "Open System Settings"
    // button (calls openScreenRecordingSettings()).  Sharing stays off.
    void screenRecordingPermissionRequired(const QString& message);
    // VIV-53: new client awaiting approval.  QML shows
    // ConnectionApprovalDialog with these details.  key is a
    // stringified address used to identify the client when the user
    // clicks Accept / Reject.  recognized/seenCount (VIV-61) drive the
    // dialog's "recognized key · seen N times" vs "new key" trust card.
    void connectionApprovalRequested(QString key,
                                     QString peerCode,
                                     QString pubkeyHex,
                                     QString ipPort,
                                     bool    recognized,
                                     int     seenCount,
                                     QString deviceName,
                                     bool    viewOnlyRequested);
    // The viewer behind a pending prompt is gone -- it left, timed out, or
    // came back with the access password (VIV-196).  QML drops the prompt.
    void connectionApprovalWithdrawn(QString key);
    // VIV-23: outgoing connect paused on a TOFU trust question.  QML shows
    // TrustPromptDialog; mismatch=false is the friendly first-connect
    // variant, mismatch=true is the red key-changed (possible MITM) one.
    // Fingerprints are the canonical short form (crypto::key_fingerprint).
    void trustPromptRequested(QString peerCode,
                              QString newFingerprint,
                              QString oldFingerprint,
                              bool    mismatch);

private:
    void loadIdentity();        // populates myPeerCode_ + myPubkeyHex_

    std::unique_ptr<Settings>    settings_;
    bool    machineService_ = false;   // VIV-152
    QString machinePeerCode_;
    QString machinePubkeyHex_;
    std::unique_ptr<AddressBook> peers_;
    std::unique_ptr<HostWorker>  hostWorker_;
    // VIV-57: OS network-change events (reachability / transport / mac
    // wake) force an immediate rendezvous re-register so the host's
    // reflexive address is never stale for the full 30 s keepalive.
    std::unique_ptr<NetworkChangeWatcher> netWatcher_;
    // Shared with the HostWorker thread.  Holds per-client approval
    // state and the callback we wire to bounce notifications back into
    // the GUI thread (where QML can show the approval dialog).
    // The approval policy and prompt for a waiting viewer (VIV-53, VIV-186).
    void handleIncomingViewer(const QString& k, const QString& code, const QString& pubkey,
                              const QString& ip, const QString& name, bool view_only);
    std::shared_ptr<vivora::host::HostApprovalGate> approvalGate_;
    // VIV-151: live password logins, by approval-gate key.
    struct PasswordSession {
        quint64 id = 0;        // stable handle for QML
        quint64 gateKey = 0;   // HostApprovalGate address key
        QString name, pubkey, since, until;
        bool    active = false;
    };
    QList<PasswordSession> passwordSessions_;
    quint64 passwordSessionSeq_ = 0;
    void trimEndedPasswordSessions();
    // VIV-22 clipboard sync while sharing.  The bridge is shared with the
    // host worker thread (via HostWorkerConfig); the ClipboardSync QObject
    // lives on the GUI thread and owns the QClipboard wiring.  Both exist
    // only while sharing_ is true.
    std::shared_ptr<vivora::ClipboardBridge> hostClipboardBridge_;
    // VIV-153 chat with viewers while sharing; drained by pollTimer_.
    std::shared_ptr<vivora::ChatBridge>      hostChatBridge_;
    // VIV-153: last wake info sent to the cloud, so it is re-sent only on change.
    QString lastWakeInfo_;
    void reportWakeInfo(bool force);
    // VIV-204: wakes waiting for their device to come online.
    struct PendingWake {
        QString name;
        bool    connect = false;
        bool    sentLocally = false;   // the cloud's answer then only adds to it
        qint64  deadlineMs = 0;        // QDateTime::currentMSecsSinceEpoch()
    };
    QHash<QString, PendingWake> waking_;
    QTimer wakeWatch_;                 // polls + deadline checks while waking_ is non-empty
    void startWake(const QString& deviceId, const QString& deviceName, bool connect);
    void checkWaking();
    void finishWake(const QString& deviceId);
    // After sleep, announce presence at once instead of up to a minute later,
    // so a phone waiting on this machine's wake sees it promptly.
    QTimer resumeWatch_;
    qint64 resumeLastTickMs_ = 0;
    void onResumedFromSleep();
    // VIV-39 file transfer while sharing; drained by pollTimer_.
    std::shared_ptr<vivora::FileBridge>      hostFileBridge_;
    std::unique_ptr<ClipboardSync>           hostClipboardSync_;
    // VIV-195: with the service hosting, its viewers' chat and files come
    // through here instead of the two bridges above.
    std::unique_ptr<ServiceLink>             serviceLink_;
    void deliverHostChat(const QString& from, const QString& text);
    void deliverHostFileEvent(const vivora::host::HostFileEvent& he);

    // VIV-192: sharing restarts itself when screen capture dies under it
    // (the Linux screencast after a suspend).  restartPending_ is armed by
    // captureLost (or a failed automatic start) and consumed by stopped();
    // a user Pause/Stop disarms it.  autoRestarts_ caps the attempts per
    // user-started share so a capture that dies every time cannot loop.
    bool restartPending_  = false;
    bool autoRestarting_  = false;
    int  autoRestarts_    = 0;
    int  restartDelayMs_  = 2000;
    std::chrono::steady_clock::time_point lastAutoRestart_{};
    void scheduleSharingRestart();
    // Runs the restart scheduleSharingRestart() armed -- or, on Linux while
    // the screen is locked, re-checks every 2 s without using an attempt.
    void runPendingRestart();
    bool waitingForUnlock_ = false;
    // Pending approval prompts: key -> (pubkeyHex, peerCode).  Lets
    // approveConnection() record/pin the viewer in the address book once
    // the user decides (VIV-61).  Cleared on approve/reject.
    QHash<QString, QPair<QString, QString>> pendingApprovals_;
    // VIV-151 access password state (mirrors the access_psk file).
    bool accessPasswordSet_  = false;
    bool accessPasswordBusy_ = false;
    void refreshAccessPasswordState();
    // VIV-184: end of a service-password change made through the elevated
    // helper: clear the busy flag, re-read the state, toast the outcome.
    void finishMachinePasswordChange(machine_install::ElevatedResult r, bool set);
    // One ViewSession per "Connect to peer" click.  Owned here so the
    // stream window survives even when QML drops its reference.
    std::vector<std::unique_ptr<ViewSession>> viewSessions_;
    // VIV-196: sessions waiting for approval at a host that also takes its
    // password, by the peer they dialled.
    QHash<QString, ViewSession*>              offeredViews_;
    Tray*                        tray_ = nullptr;

    // Polls hostWorker_'s atomic counters into Q_PROPERTYs.  Cheap
    // (~3 atomic loads per tick); 500ms is fast enough that the tray
    // tooltip + UI feel responsive without burning a thread.
    QTimer  pollTimer_;

    bool    trayAvailable_ = true;

    CrashReporting* crash_ = nullptr;   // not owned
    bool    sharing_     = false;
    int     clientCount_ = 0;
    int     activeViews_ = 0;
    QString myPeerCode_;
    QString myPubkeyHex_;
    QString myFingerprint_;

    // VIV-23: the connect attempt paused on a trust question.  dial is the
    // exact string the user dialled (re-fed to connectToPeer on consent);
    // code + newHex identify what to pin.
    QString trustDial_;
    QString trustCode_;
    QString trustNewHex_;
    bool    trustViewOnly_ = false;   // VIV-153: re-dial view-only too

    // VIV-29 license status (verified offline).
    bool    licenseValid_ = false;
    bool    licensePro_   = false;
    QString licenseExpiry_;
    // VIV-143: expiry of the license file on disk, kept even once it has
    // lapsed (0 = no genuine token).  Drives the hourly re-check below.
    qint64  licenseExpUnix_ = 0;
    QTimer  licenseTimer_;
    void    checkLicenseLapse();

    // VIV-31 account/cloud.
    CloudClient cloud_;
    QString     accountEmail_;
    bool        sessionExpired_ = false;   // VIV-138: cloud rejected our session
    QString     accountUserId_;
    void        wireCloud();

    // VIV-52 device mesh.  The model is owned here and exposed as App.myDevices;
    // the heartbeat timer keeps this install marked online; the SSE stream (in
    // CloudClient) pushes devicesChanged, which triggers a debounced re-fetch.
    std::unique_ptr<DeviceMeshModel> myDevices_;
    std::unique_ptr<WakeReadiness>   wakeReadiness_;
    void updateWakeReadiness();
    QTimer  meshHeartbeatTimer_;   // 60s presence ping while signed in
    QTimer  meshRefreshDebounce_;  // coalesce SSE/register/delete → one fetch
    bool    meshRefreshing_ = false;
    // VIV-52: snapshot of the account's active (non-warned) device pubkeys,
    // lowercased, from the last /devices/me fetch.  Diffed on each refresh so
    // a pubkey that leaves the set → an immediate kick request on the gate.
    QSet<QString> meshActivePubkeys_;
    // VIV-52: armed only after this install's first successful device register
    // this session.  The self-logout-on-absence check is gated on it so the
    // initial pre-register /devices/me fetch (which cannot yet contain our own
    // row) does not mistake a normal login for a removal.  Reset on logOut().
    bool    meshRegistered_ = false;
    // VIV-178: startDeviceMesh deferred registering until the device list
    // arrives, so the hostname cannot overwrite a name the account holds.
    bool    meshRegisterAfterFetch_ = false;
    void    wireDeviceMesh();
    void    startDeviceMesh();     // register + heartbeat + stream + first fetch
    void    stopDeviceMesh();      // on sign-out
    void    refreshDevices();      // GET /devices/me (sets meshRefreshing_)
    // VIV-138: the cloud session is gone for good — stop presence and the
    // device stream, and flip the UI into an explicit "sign in again" state.
    void    handleSessionExpired();
    QString meshDeviceName() const;
    QString meshDeviceOs() const;

    // VIV-69 update check (notify-only).
    UpdateChecker update_;
    bool          updateAvailable_ = false;
    QString       updateVersion_;
    QString       updateUrl_;
    QString       updateNotes_;
    void          wireUpdate();

    // VIV-70 announcements.  annQueue_ holds the remaining eligible items; we
    // show them one at a time, advancing on dismiss.
    AnnouncementsClient announcements_;
    bool         annVisible_ = false;
    QString      annId_, annType_, annTitle_, annBody_, annImage_;
    QVariantList annButtons_;
    QVariantList annQueue_;
    void         wireAnnouncements();
    void         showNextAnnouncement();

    // VIV-71 polls.  One poll shown at launch (highest priority eligible).
    PollsClient  polls_;
    bool         pollVisible_ = false;
    bool         pollShowResults_ = false;
    QString      pollId_, pollQuestion_, pollBody_, pollType_;
    QVariantList pollOptions_;
    QVariantMap  pollResults_;
    void         wirePolls();
};

} // namespace vivora::gui
