// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#include "client/render/file_drop_filter.h"

#include <QDragEnterEvent>
#include <QDropEvent>
#include <QFileInfo>
#include <QMimeData>
#include <QUrl>
#include <QWidget>

namespace vivora {

namespace {
std::vector<std::string> local_files(const QMimeData* md) {
    std::vector<std::string> out;
    if (!md || !md->hasUrls()) return out;
    for (const QUrl& u : md->urls()) {
        if (!u.isLocalFile()) continue;
        const QString p = u.toLocalFile();
        if (QFileInfo(p).isFile()) out.push_back(p.toStdString());
    }
    return out;
}
} // namespace

FileDropFilter::FileDropFilter(QObject* parent, Callback cb)
    : QObject(parent), cb_(std::move(cb)) {}

void FileDropFilter::install(QWidget* target, Callback cb) {
    if (!target) return;
    target->setAcceptDrops(true);
    target->installEventFilter(new FileDropFilter(target, std::move(cb)));
}

bool FileDropFilter::eventFilter(QObject* watched, QEvent* event) {
    switch (event->type()) {
        case QEvent::DragEnter: {
            auto* e = static_cast<QDragEnterEvent*>(event);
            if (!local_files(e->mimeData()).empty()) {
                e->setDropAction(Qt::CopyAction);
                e->accept();
                return true;
            }
            break;
        }
        case QEvent::DragMove: {
            auto* e = static_cast<QDragMoveEvent*>(event);
            e->setDropAction(Qt::CopyAction);
            e->accept();
            return true;
        }
        case QEvent::Drop: {
            auto* e = static_cast<QDropEvent*>(event);
            const auto files = local_files(e->mimeData());
            if (!files.empty()) {
                e->setDropAction(Qt::CopyAction);
                e->accept();
                if (cb_) cb_(files);
                return true;
            }
            break;
        }
        default:
            break;
    }
    return QObject::eventFilter(watched, event);
}

} // namespace vivora
