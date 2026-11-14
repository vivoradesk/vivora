// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#pragma once

#include "common/protocol/file_transfer.h"

#include <QMap>
#include <QString>
#include <QWidget>

class QLabel;
class QProgressBar;
class QPushButton;
class QVBoxLayout;

namespace vivora {

// Viewer-side list of file transfers with the host (VIV-39): one row per
// transfer with direction, name, progress and Cancel (or "Show" once a
// received file is saved), plus a "Send files…" button.
//
// A small top-level tool window, like the chat panel, for the same reason:
// the Windows stream window is owned by its D3D11 swap chain, so child
// widgets don't draw over it.  It opens when a transfer starts.
class FileTransferPanel : public QWidget {
    Q_OBJECT
public:
    explicit FileTransferPanel(QWidget* parent = nullptr);

    void on_event(const protocol::FileTransferEngine::Event& e);
    void show_near(QWidget* anchor, bool activate);

signals:
    void cancelRequested(uint32_t id, bool incoming);
    void sendFilesRequested();

private:
    struct Row {
        QWidget*      box      = nullptr;
        QLabel*       title    = nullptr;
        QLabel*       status   = nullptr;
        QProgressBar* bar      = nullptr;
        QPushButton*  action   = nullptr;
        bool          finished = false;
        QString       path;
    };
    Row& row_for(const protocol::FileTransferEngine::Event& e);
    static QString human_size(uint64_t bytes);

    QVBoxLayout*       list_ = nullptr;
    QLabel*            empty_ = nullptr;
    QMap<quint64, Row> rows_;   // key: id | incoming<<32
    bool               placed_ = false;
};

} // namespace vivora
