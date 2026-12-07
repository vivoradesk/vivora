// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#include "app/gui/qr_image_provider.h"

#include "qrcodegen.hpp"

#include <QImage>
#include <QUrl>

#include <algorithm>
#include <optional>

namespace vivora::gui {

QrImageProvider::QrImageProvider() : QQuickImageProvider(QQuickImageProvider::Image) {}

QImage QrImageProvider::requestImage(const QString& id, QSize* size, const QSize& requestedSize) {
    const QByteArray text = QUrl::fromPercentEncoding(id.toUtf8()).toUtf8();
    const int want = std::clamp(requestedSize.width() > 0 ? requestedSize.width() : 256, 64, 2048);

    QImage img(want, want, QImage::Format_RGB32);
    img.fill(Qt::white);
    if (size) *size = img.size();
    if (text.isEmpty()) return img;

    // Medium error correction: a link is ~110 bytes, which stays a small
    // version (41x41) a phone reads off a laptop screen from arm's length.
    std::optional<qrcodegen::QrCode> code;
    try {
        code.emplace(qrcodegen::QrCode::encodeText(text.constData(), qrcodegen::QrCode::Ecc::MEDIUM));
    } catch (const qrcodegen::data_too_long&) {
        return img;   // never for a link; a blank square rather than a wrong code
    }
    const qrcodegen::QrCode& qr = *code;

    constexpr int kQuiet = 4;
    const int modules = qr.getSize() + 2 * kQuiet;
    const int scale = std::max(1, want / modules);
    const int offset = (want - scale * modules) / 2 + kQuiet * scale;
    for (int y = 0; y < qr.getSize(); ++y) {
        for (int x = 0; x < qr.getSize(); ++x) {
            if (!qr.getModule(x, y)) continue;
            for (int dy = 0; dy < scale; ++dy) {
                auto* line = reinterpret_cast<QRgb*>(img.scanLine(offset + y * scale + dy));
                std::fill_n(line + offset + x * scale, scale, qRgb(0, 0, 0));
            }
        }
    }
    return img;
}

} // namespace vivora::gui
