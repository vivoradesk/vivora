// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#pragma once

#include <QObject>

#include <functional>
#include <string>
#include <vector>

class QWidget;

namespace vivora {

// Lets a stream widget take files dropped on it (VIV-39) without touching
// its own event overrides: installed as an event filter, it accepts drags
// that carry local files and hands their UTF-8 paths to the callback.
class FileDropFilter : public QObject {
    Q_OBJECT
public:
    using Callback = std::function<void(const std::vector<std::string>&)>;

    // Installs itself on `target` (and enables drops there); owned by it.
    static void install(QWidget* target, Callback cb);

protected:
    bool eventFilter(QObject* watched, QEvent* event) override;

private:
    FileDropFilter(QObject* parent, Callback cb);
    Callback cb_;
};

} // namespace vivora
