// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#include "client/render/chat_panel.h"

#include <QGuiApplication>
#include <QHBoxLayout>
#include <QKeyEvent>
#include <QLineEdit>
#include <QPushButton>
#include <QScreen>
#include <QScrollBar>
#include <QTextBrowser>
#include <QTime>
#include <QVBoxLayout>

namespace vivora {

ChatPanel::ChatPanel(QWidget* parent) : QWidget(parent) {
    setWindowFlags(Qt::Tool | Qt::WindowStaysOnTopHint);
    setWindowTitle("Chat");
    resize(340, 380);
    setMinimumSize(260, 220);

    setStyleSheet(
        "QWidget { background: #1c1e22; color: #e6e8ec;"
        "  font-family: 'Segoe UI','Inter','DejaVu Sans',sans-serif; font-size: 13px; }"
        "QTextBrowser { background: #15171a; border: 1px solid rgba(255,255,255,0.08);"
        "  border-radius: 8px; padding: 6px; }"
        "QLineEdit { background: #15171a; border: 1px solid rgba(255,255,255,0.14);"
        "  border-radius: 8px; padding: 7px 9px; }"
        "QLineEdit:focus { border-color: #4a8cff; }"
        "QPushButton { background: #4a8cff; color: white; border: none;"
        "  border-radius: 8px; padding: 7px 14px; font-weight: 600; }"
        "QPushButton:hover { background: #5b98ff; }"
        "QPushButton:disabled { background: rgba(255,255,255,0.08); color: #6f757f; }");

    auto* root = new QVBoxLayout(this);
    root->setContentsMargins(12, 12, 12, 12);
    root->setSpacing(8);

    history_ = new QTextBrowser(this);
    history_->setOpenLinks(false);
    history_->setFocusPolicy(Qt::NoFocus);
    root->addWidget(history_, 1);

    auto* row = new QHBoxLayout();
    row->setSpacing(8);
    input_ = new QLineEdit(this);
    input_->setPlaceholderText("Message");
    input_->setMaxLength(1000);
    send_ = new QPushButton("Send", this);
    send_->setCursor(Qt::PointingHandCursor);
    send_->setEnabled(false);
    row->addWidget(input_, 1);
    row->addWidget(send_);
    root->addLayout(row);

    connect(input_, &QLineEdit::textChanged, this,
            [this](const QString& t) { send_->setEnabled(!t.trimmed().isEmpty()); });
    connect(input_, &QLineEdit::returnPressed, this, &ChatPanel::submit);
    connect(send_, &QPushButton::clicked, this, &ChatPanel::submit);
}

void ChatPanel::set_peer(const QString& peer) {
    setWindowTitle(peer.isEmpty() ? QStringLiteral("Chat")
                                  : QStringLiteral("Chat with %1").arg(peer));
}

void ChatPanel::submit() {
    const QString text = input_->text().trimmed();
    if (text.isEmpty()) return;
    input_->clear();
    emit sendRequested(text);
}

void ChatPanel::add_message(bool mine, const QString& text) {
    const QString who  = mine ? QStringLiteral("You") : QStringLiteral("Host");
    const QString col  = mine ? QStringLiteral("#7fb0ff") : QStringLiteral("#3ddc84");
    const QString time = QTime::currentTime().toString("HH:mm");
    history_->append(QStringLiteral(
        "<div><span style='color:%1;font-weight:600'>%2</span>"
        " <span style='color:#6f757f;font-size:11px'>%3</span><br>%4</div>")
        .arg(col, who, time, text.toHtmlEscaped().replace('\n', "<br>")));
    history_->verticalScrollBar()->setValue(history_->verticalScrollBar()->maximum());
}

void ChatPanel::add_note(const QString& text) {
    history_->append(QStringLiteral("<div style='color:#6f757f'><i>%1</i></div>")
                         .arg(text.toHtmlEscaped()));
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
        input_->setFocus(Qt::OtherFocusReason);
    }
}

void ChatPanel::keyPressEvent(QKeyEvent* e) {
    if (e->key() == Qt::Key_Escape) { hide(); return; }
    QWidget::keyPressEvent(e);
}

} // namespace vivora
