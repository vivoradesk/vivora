// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#pragma once

#include <QObject>
#include <QSystemTrayIcon>

#include <functional>

class QMenu;
class QAction;

namespace vivora::gui {

// Thin wrapper around QSystemTrayIcon: status-driven icon (idle vs
// sharing), small context menu with Show / Stop sharing / Settings / Quit.
// Actions emit signals the AppController can wire up.

class Tray : public QObject {
    Q_OBJECT
public:
    explicit Tray(QObject* parent = nullptr);
    ~Tray() override;

    // Update the tray icon/tooltip to reflect current state.  Cheap —
    // safe to call on every state change.
    void setSharing(bool sharing, int clientCount);

    // VIV-29: reflect Pro-license status in the tooltip (" · Pro").
    void setPro(bool isPro);

    // VIV-152: the Vivora service hosts this machine.  Hides Pause/Resume
    // (the app has nothing to pause) and says so in the tooltip.
    void setMachineMode();

    // Toast-style notification (Windows balloon / macOS Notification
    // Center / Linux libnotify, all driven by the same Qt API).  A click on
    // it runs onClick, or shows the main window when there is none.  Only
    // the latest notification is clickable: Qt does not say which one was
    // clicked, and a newer one replaces the older on screen anyway.
    void notify(const QString& title, const QString& body,
                std::function<void()> onClick = {});

signals:
    void showRequested();        // double-click on icon, or "Show" menu entry
    void pauseRequested();       // user clicked "Pause sharing" in the menu
    void resumeRequested();      // user clicked "Resume sharing" in the menu
    void settingsRequested();
    void quitRequested();

private:
    QSystemTrayIcon* tray_ = nullptr;
    QMenu*           menu_ = nullptr;
    QAction*         showAct_         = nullptr;
    QAction*         pauseResumeAct_  = nullptr;
    QAction*         settingsAct_     = nullptr;
    QAction*         quitAct_         = nullptr;
    std::function<void()> onMessageClick_;   // for the latest notify()

    // Cached state so setPro() / setSharing() can rebuild the tooltip
    // without the caller re-supplying everything.
    bool             pro_         = false;
    bool             machine_     = false;
    bool             lastSharing_ = false;
    int              lastClients_ = 0;
};

} // namespace vivora::gui
