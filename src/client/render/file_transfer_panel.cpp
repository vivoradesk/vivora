// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#include "client/render/file_transfer_panel.h"

#include <QDesktopServices>
#include <QFileInfo>
#include <QGuiApplication>
#include <QHBoxLayout>
#include <QLabel>
#include <QProgressBar>
#include <QPushButton>
#include <QScreen>
#include <QScrollArea>
#include <QUrl>
#include <QVBoxLayout>

namespace vivora {

using Event = protocol::FileTransferEngine::Event;

FileTransferPanel::FileTransferPanel(QWidget* parent) : QWidget(parent) {
    setWindowFlags(Qt::Tool | Qt::WindowStaysOnTopHint);
    setWindowTitle("File transfers");
    resize(380, 300);
    setMinimumSize(300, 180);

    setStyleSheet(
        "QWidget { background: #1c1e22; color: #e6e8ec;"
        "  font-family: 'Segoe UI','Inter','DejaVu Sans',sans-serif; font-size: 13px; }"
        "QLabel#status { color: #888e98; font-size: 11px; }"
        "QLabel#empty { color: #6f757f; }"
        "QWidget#row { background: #15171a; border-radius: 8px; }"
        "QProgressBar { background: rgba(255,255,255,0.08); border: none; border-radius: 3px;"
        "  max-height: 6px; }"
        "QProgressBar::chunk { background: #4a8cff; border-radius: 3px; }"
        "QPushButton { background: rgba(255,255,255,0.08); border: none; border-radius: 7px;"
        "  padding: 5px 10px; }"
        "QPushButton:hover { background: rgba(255,255,255,0.14); }"
        "QPushButton#send { background: #4a8cff; color: white; font-weight: 600; padding: 8px 14px; }"
        "QPushButton#send:hover { background: #5b98ff; }"
        "QScrollArea { border: none; }");

    auto* root = new QVBoxLayout(this);
    root->setContentsMargins(12, 12, 12, 12);
    root->setSpacing(10);

    auto* scroll = new QScrollArea(this);
    scroll->setWidgetResizable(true);
    auto* holder = new QWidget(scroll);
    list_ = new QVBoxLayout(holder);
    list_->setContentsMargins(0, 0, 0, 0);
    list_->setSpacing(8);
    empty_ = new QLabel("No transfers yet. Drop files on the stream, or:", holder);
    empty_->setObjectName("empty");
    empty_->setWordWrap(true);
    list_->addWidget(empty_);
    list_->addStretch(1);
    scroll->setWidget(holder);
    root->addWidget(scroll, 1);

    auto* send = new QPushButton("Send files…", this);
    send->setObjectName("send");
    send->setCursor(Qt::PointingHandCursor);
    root->addWidget(send);
    connect(send, &QPushButton::clicked, this, &FileTransferPanel::sendFilesRequested);
}

QString FileTransferPanel::human_size(uint64_t b) {
    if (b < 1024) return QString("%1 B").arg(b);
    if (b < 1024ull * 1024) return QString("%1 KB").arg(b / 1024.0, 0, 'f', 0);
    if (b < 1024ull * 1024 * 1024) return QString("%1 MB").arg(b / (1024.0 * 1024), 0, 'f', 1);
    return QString("%1 GB").arg(b / (1024.0 * 1024 * 1024), 0, 'f', 2);
}

FileTransferPanel::Row& FileTransferPanel::row_for(const Event& e) {
    const quint64 key = e.id | (static_cast<quint64>(e.incoming) << 32);
    auto it = rows_.find(key);
    if (it != rows_.end()) return it.value();

    empty_->hide();
    Row r;
    r.box = new QWidget();
    r.box->setObjectName("row");
    auto* v = new QVBoxLayout(r.box);
    v->setContentsMargins(10, 8, 10, 8);
    v->setSpacing(5);
    auto* top = new QHBoxLayout();
    r.title = new QLabel(QString("%1  %2").arg(e.incoming ? "↓" : "↑",
                                              QString::fromStdString(e.name)), r.box);
    r.title->setTextFormat(Qt::PlainText);
    r.title->setMinimumWidth(10);
    r.action = new QPushButton("Cancel", r.box);
    r.action->setCursor(Qt::PointingHandCursor);
    top->addWidget(r.title, 1);
    top->addWidget(r.action);
    v->addLayout(top);
    r.bar = new QProgressBar(r.box);
    r.bar->setTextVisible(false);
    r.bar->setRange(0, 1000);
    v->addWidget(r.bar);
    r.status = new QLabel(r.box);
    r.status->setObjectName("status");
    v->addWidget(r.status);
    list_->insertWidget(list_->count() - 1, r.box);

    const uint32_t id = e.id;
    const bool incoming = e.incoming;
    connect(r.action, &QPushButton::clicked, this, [this, key, id, incoming] {
        auto rit = rows_.find(key);
        if (rit == rows_.end()) return;
        if (!rit->finished) {
            emit cancelRequested(id, incoming);
        } else if (!rit->path.isEmpty()) {
            QDesktopServices::openUrl(QUrl::fromLocalFile(QFileInfo(rit->path).absolutePath()));
        }
    });
    return rows_.insert(key, r).value();
}

void FileTransferPanel::on_event(const Event& e) {
    Row& r = row_for(e);
    const int permille = e.size ? static_cast<int>(e.done * 1000 / e.size) : 1000;
    switch (e.type) {
        case Event::Offered:
            r.status->setText(e.incoming ? "Receiving…" : "Waiting for the host…");
            break;
        case Event::Started:
        case Event::Progress:
            r.bar->setValue(permille);
            r.status->setText(QString("%1 of %2").arg(human_size(e.done), human_size(e.size)));
            break;
        case Event::Completed:
            r.finished = true;
            r.bar->setValue(1000);
            r.path = QString::fromStdString(e.path);
            r.status->setText(e.incoming
                ? QString("Saved to %1").arg(QFileInfo(r.path).absolutePath())
                : QString("Sent · %1").arg(human_size(e.size)));
            if (e.incoming) r.action->setText("Show");
            else r.action->hide();
            break;
        case Event::Failed:
        case Event::Cancelled:
            r.finished = true;
            r.status->setText(QString::fromStdString(e.error.empty() ? "Failed" : e.error));
            r.action->hide();
            break;
    }
}

void FileTransferPanel::show_near(QWidget* anchor, bool activate) {
    if (!placed_) {
        QRect area;
        if (anchor) area = QRect(anchor->mapToGlobal(QPoint(0, 0)), anchor->size());
        else if (auto* scr = QGuiApplication::primaryScreen()) area = scr->availableGeometry();
        if (area.isValid()) {
            // Bottom-left of the stream; the chat panel takes bottom-right.
            move(area.left() + 24, area.bottom() - height() - 48);
            placed_ = true;
        }
    }
    setAttribute(Qt::WA_ShowWithoutActivating, !activate);
    show();
    raise();
    if (activate) activateWindow();
}

} // namespace vivora
