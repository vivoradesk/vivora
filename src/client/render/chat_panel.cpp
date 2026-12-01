// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#include "client/render/chat_panel.h"

#include "common/utils/log.h"

#include <QGuiApplication>
#include <QMetaObject>
#include <QQuickItem>
#include <QQuickView>
#include <QScreen>
#include <QUrl>
#include <QVBoxLayout>

namespace vivora {

ChatPanel::ChatPanel(QWidget* parent) : QWidget(parent) {
    setWindowFlags(Qt::Tool | Qt::WindowStaysOnTopHint);
    setWindowTitle("Chat");
    resize(360, 420);
    setMinimumSize(280, 260);
    setStyleSheet("background: #1c1e22;");

    view_ = new QQuickView();
    view_->setResizeMode(QQuickView::SizeRootObjectToView);
    view_->setColor(QColor("#1c1e22"));
    // Lives in the app's QML module (qt_add_qml_module URI Vivora), which
    // also brings in ChatView.qml beside it.
    view_->setSource(QUrl(QStringLiteral("qrc:/qt/qml/Vivora/ViewerChat.qml")));
    if (view_->status() == QQuickView::Error) {
        for (const auto& e : view_->errors())
            log::error("Chat", "ViewerChat.qml: %s", e.toString().toUtf8().constData());
    }

    auto* root = new QVBoxLayout(this);
    root->setContentsMargins(0, 0, 0, 0);
    // The container takes ownership of the view.
    QWidget* box = QWidget::createWindowContainer(view_, this);
    box->setFocusPolicy(Qt::StrongFocus);
    root->addWidget(box);

    if (QQuickItem* item = view_->rootObject()) {
        connect(item, SIGNAL(sendRequested(QString)), this, SLOT(onQmlSend(QString)));
        connect(item, SIGNAL(closeRequested()), this, SLOT(hide()));
    }
}

void ChatPanel::set_peer(const QString& peer) {
    setWindowTitle(peer.isEmpty() ? QStringLiteral("Chat")
                                  : QStringLiteral("Chat with %1").arg(peer));
}

void ChatPanel::onQmlSend(const QString& text) {
    if (text.trimmed().isEmpty()) return;
    if (QQuickItem* item = view_->rootObject())
        QMetaObject::invokeMethod(item, "clearInput");
    emit sendRequested(text.trimmed());
}

void ChatPanel::add_message(const QString& from, bool mine, const QString& text) {
    QQuickItem* item = view_->rootObject();
    if (!item) return;
    const QString who = mine ? QString()
                      : from.isEmpty() ? QStringLiteral("Host") : from;
    QMetaObject::invokeMethod(item, "addMessage",
                              Q_ARG(QVariant, who), Q_ARG(QVariant, mine),
                              Q_ARG(QVariant, text));
}

void ChatPanel::add_note(const QString& text) {
    if (QQuickItem* item = view_->rootObject())
        QMetaObject::invokeMethod(item, "addNote", Q_ARG(QVariant, text));
}

void ChatPanel::show_near(QWidget* anchor, bool activate) {
    if (!placed_) {
        QRect area;
        if (anchor) {
            area = QRect(anchor->mapToGlobal(QPoint(0, 0)), anchor->size());
        } else if (auto* scr = QGuiApplication::primaryScreen()) {
            area = scr->availableGeometry();
        }
        if (area.isValid()) {
            // Bottom-right corner of the stream: out of the way of most work.
            move(area.right() - width() - 24, area.bottom() - height() - 48);
            placed_ = true;
        }
    }
    setAttribute(Qt::WA_ShowWithoutActivating, !activate);
    show();
    raise();
    if (activate) {
        activateWindow();
        view_->requestActivate();
        if (QQuickItem* item = view_->rootObject())
            QMetaObject::invokeMethod(item, "focusInput");
    }
}

} // namespace vivora
