// SPDX-FileCopyrightText: 2026 ProCam Contributors
// SPDX-License-Identifier: BSD-3-Clause

#ifndef PROCAM_PHOTOASPECT_H
#define PROCAM_PHOTOASPECT_H

#include <QRectF>
#include <QSize>
#include <QString>
#include <QStringList>

#include <algorithm>
#include <cmath>

// The photo's shape, shared by the viewfinder (Camera2Preview) and the
// renderer (RawPipeline): "4:3" (or empty) keeps the sensor's whole frame;
// any other "a:b", either way round ("16:9", "20:9", "9:20"), is a centre crop
// of the frame to that shape, with the long side along the frame's long side.
// The "Full" viewfinder passes its own shape, so the photo is what it shows.
namespace PhotoAspect {

// Long side over short side of `aspect`, or 0 for the whole frame.
inline double ratio(const QString &aspect)
{
    if (aspect.isEmpty() || aspect == QLatin1String("4:3")) return 0;
    const QStringList parts = aspect.split(QLatin1Char(':'));
    if (parts.size() != 2) return 0;
    bool okA = false, okB = false;
    const double a = parts[0].toDouble(&okA), b = parts[1].toDouble(&okB);
    if (!okA || !okB || !(a > 0) || !(b > 0)) return 0;
    return std::max(a, b) / std::min(a, b);
}

// "a:b" for a width x height area, long side first, reduced ("20:9").
inline QString fromSize(double width, double height)
{
    const long longSide = std::lround(std::max(width, height));
    const long shortSide = std::lround(std::min(width, height));
    if (longSide <= 0 || shortSide <= 0) return QString();
    long divisor = longSide, rest = shortSide;
    while (rest) {
        const long next = divisor % rest;
        divisor = rest;
        rest = next;
    }
    return QStringLiteral("%1:%2").arg(longSide / divisor).arg(shortSide / divisor);
}

// The shape as phones name it: "4:3", "16:9", otherwise so many (and a half)
// to 9 ("20:9"), from a width x height area whose own ratio reads "284:129".
inline QString name(double width, double height)
{
    const double longSide = std::max(width, height), shortSide = std::min(width, height);
    if (!(shortSide > 0)) return QString();
    const double value = longSide / shortSide;
    if (std::abs(value - 4.0 / 3.0) < 0.02) return QStringLiteral("4:3");
    return QStringLiteral("%1:9").arg(std::round(value * 18) / 2);
}

// Centre part of a frame of `size` the photo keeps.
inline QRectF rect(const QSizeF &size, const QString &aspect)
{
    QRectF kept(QPointF(0, 0), size);
    const double wanted = ratio(aspect);
    if (wanted <= 0 || size.isEmpty()) return kept;
    const bool landscape = size.width() >= size.height();
    double longSide = landscape ? size.width() : size.height();
    double shortSide = landscape ? size.height() : size.width();
    if (longSide / shortSide < wanted)
        shortSide = longSide / wanted;   // wider than the frame: crop the short side
    else
        longSide = shortSide * wanted;   // narrower: crop the long side
    const QSizeF keptSize = landscape ? QSizeF(longSide, shortSide) : QSizeF(shortSide, longSide);
    kept = QRectF(QPointF((size.width() - keptSize.width()) / 2,
                          (size.height() - keptSize.height()) / 2), keptSize);
    return kept;
}

// rect() in whole pixels, with even offsets and sizes (for YUV and Bayer
// alignment); the whole frame when the crop would be no crop.
inline QRect pixelRect(const QSize &size, const QString &aspect)
{
    const QRectF kept = rect(QSizeF(size), aspect);
    const int width = std::min(size.width(), int(kept.width()) & ~1);
    const int height = std::min(size.height(), int(kept.height()) & ~1);
    if (width <= 0 || height <= 0) return QRect(QPoint(0, 0), size);
    const int x = ((size.width() - width) / 2) & ~1;
    const int y = ((size.height() - height) / 2) & ~1;
    return QRect(x, y, width, height);
}

// Share of the short side a frame of width x height keeps (the renderer
// measures its black and white points there); 1 when only the long side
// is cropped.
inline double keptShortSide(int width, int height, const QString &aspect)
{
    if (width <= 0 || height <= 0) return 1.0;
    const QRectF kept = rect(QSizeF(width, height), aspect);
    const double shortSide = std::min(width, height);
    const double keptShort = width >= height ? kept.height() : kept.width();
    return std::min(1.0, keptShort / shortSide);
}

} // namespace PhotoAspect

#endif
