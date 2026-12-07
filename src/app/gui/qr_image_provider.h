// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#pragma once

#include <QQuickImageProvider>

namespace vivora::gui {

// "image://qr/<percent-encoded text>" in QML draws that text as a QR code
// (VIV-169): black modules on white with the 4-module quiet zone scanners
// need, at whole-pixel module size so the edges stay hard.  The side comes
// from the Image's sourceSize.
class QrImageProvider : public QQuickImageProvider {
public:
    QrImageProvider();
    QImage requestImage(const QString& id, QSize* size, const QSize& requestedSize) override;
};

} // namespace vivora::gui
