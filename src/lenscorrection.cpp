// SPDX-FileCopyrightText: 2026 ProCam Contributors
// SPDX-License-Identifier: BSD-3-Clause

#include "lenscorrection.h"
#include "lensremap.h"

#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QImage>
#include <QJsonArray>
#include <QJsonDocument>
#include <QRegularExpression>
#include <QStandardPaths>

#include <algorithm>
#include <thread>
#include <vector>

namespace LensCorrection {

const char *const SidecarKey = "lens_correction";
const char *const StabilizationCropKey = "video_stabilization_crop";

namespace {

// As DngLensShading's (and generate_lens_shading.py's): lowercase, every run
// of characters other than a-z0-9 one '-', none at either end.
QString slugify(const QString &text)
{
    QString slug = text.toLower();
    static const QRegularExpression nonAlnum(QStringLiteral("[^a-z0-9]+"));
    slug.replace(nonAlnum, QStringLiteral("-"));
    while (slug.startsWith(QLatin1Char('-'))) slug.remove(0, 1);
    while (slug.endsWith(QLatin1Char('-'))) slug.chop(1);
    return slug;
}

bool parseFile(const QString &path, ld_model_t *model, double *stabilizationCrop, QString *error)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) return false;
    const QByteArray text = file.read(1 << 20);
    char reason[160] = "";
    if (ld_parse(text.constData(), model, reason, sizeof reason) != 0) {
        if (error) *error = QStringLiteral("%1: %2").arg(path, QString::fromUtf8(reason));
        return false;
    }
    if (stabilizationCrop) {
        *stabilizationCrop = 0.0;
        const QJsonValue crop = QJsonDocument::fromJson(text).object().value(QLatin1String(StabilizationCropKey));
        if (!crop.isUndefined()) {
            const double value = crop.toDouble();
            if (!crop.isDouble() || value < 1.0 || value > 2.0) {
                if (error) *error = QStringLiteral("%1: %2 is not a number from 1 to 2")
                                        .arg(path, QLatin1String(StabilizationCropKey));
                return false;
            }
            *stabilizationCrop = value;
        }
    }
    return true;
}

}

QString profileFileName(const QString &deviceModel, const QString &cameraId)
{
    return QStringLiteral("lens_distortion_%1_camera%2.json").arg(slugify(deviceModel), cameraId);
}

QStringList profileDirs()
{
    QStringList dirs;
    const QString data = QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation);
    if (!data.isEmpty()) {
        const QString user = QDir(data).filePath(QStringLiteral("device-profiles/lens-distortion"));
        QDir().mkpath(user);
        dirs.append(user);
    }
#ifdef DEPLOYMENT_PATH
    dirs.append(QStringLiteral(DEPLOYMENT_PATH "calibration"));
#endif
    return dirs;
}

bool loadProfile(const QStringList &dirs, const QString &deviceModel, const QString &cameraId,
                 ld_model_t *model, QString *path, QString *error, double *stabilizationCrop)
{
    const QString slug = slugify(deviceModel);
    if (slug.isEmpty() || cameraId.isEmpty()) {
        if (error) *error = QStringLiteral("No device model or camera id");
        return false;
    }
    // The phone's slug, then its shorter forms at each '-', longest first.
    QStringList slugs{slug};
    for (int at = slug.lastIndexOf(QLatin1Char('-')); at > 0; at = slug.lastIndexOf(QLatin1Char('-'), at - 1))
        slugs.append(slug.left(at));
    for (const QString &candidate : slugs) {
        const QString name = QStringLiteral("lens_distortion_%1_camera%2.json").arg(candidate, cameraId);
        for (const QString &dir : dirs) {
            const QString file = QDir(dir).filePath(name);
            if (!QFileInfo::exists(file)) continue;
            if (parseFile(file, model, stabilizationCrop, error)) {
                if (path) *path = file;
                return true;
            }
            return false;   // present but broken: said, not skipped silently
        }
    }
    if (error) *error = QStringLiteral("No lens profile %1").arg(profileFileName(deviceModel, cameraId));
    return false;
}

void frameField(int aw, int ah, const QSize &frameSize, const QRectF &crop, double out[4])
{
    const vf_rect_t active = { 0, 0, double(aw), double(ah) };
    const vf_rect_t band = vf_field(active, frameSize.width(), frameSize.height());
    if (crop.isEmpty() || frameSize.isEmpty()) {
        out[0] = band.x; out[1] = band.y; out[2] = band.w; out[3] = band.h;
        return;
    }
    const double sx = band.w / frameSize.width(), sy = band.h / frameSize.height();
    out[0] = band.x + crop.x() * sx;
    out[1] = band.y + crop.y() * sy;
    out[2] = crop.width() * sx;
    out[3] = crop.height() * sy;
}

bool correctImage(QImage *image, const ld_model_t &model, const double *field)
{
    if (!image || image->isNull()) return false;
    int bpp;
    switch (image->format()) {
    case QImage::Format_RGB888: bpp = 3; break;
    case QImage::Format_RGB32:
    case QImage::Format_ARGB32: bpp = 4; break;
    default: return false;
    }
    ld_view_t view;
    if (ld_view_init(&view, &model, image->width(), image->height(), field) != 0) return false;
    ld_grid_t grid;
    if (ld_grid_build(&view, 16, &grid) != 0) return false;
    QImage out(image->size(), image->format());
    if (out.isNull()) {
        ld_grid_free(&grid);
        return false;
    }
    const uint8_t *src = image->constBits();
    uint8_t *dst = out.bits();
    const size_t srcStride = size_t(image->bytesPerLine()), dstStride = size_t(out.bytesPerLine());
    const int w = image->width(), h = image->height();
    const int threads = std::max(1, std::min(8, int(std::thread::hardware_concurrency())));
    auto band = [&](int k) {
        std::vector<float> rx(size_t(grid.gw)), ry(size_t(grid.gw));
        const int y0 = int(qint64(h) * k / threads), y1 = int(qint64(h) * (k + 1) / threads);
        ld_remap_interleaved(&grid, src, w, h, srcStride, dst, w, dstStride, bpp, y0, y1, rx.data(), ry.data());
    };
    std::vector<std::thread> pool;
    for (int k = 1; k < threads; ++k) pool.emplace_back(band, k);
    band(0);
    for (std::thread &t : pool) t.join();
    ld_grid_free(&grid);
    *image = out;
    return true;
}

bool correctCapture(QImage *image, const QJsonObject &sidecar, const QStringList &dirs,
                    const QString &deviceModel, const QSize &frameSize, const QRectF &crop,
                    QJsonObject *info)
{
    if (!sidecar.value(QLatin1String(SidecarKey)).toBool() || !image || image->isNull()) return false;
    QElapsedTimer timer;
    timer.start();
    QJsonObject result;
    QString cameraId = sidecar.value(QStringLiteral("camera_id")).toVariant().toString();
    if (cameraId.isEmpty())   // a camera JPEG's: the app's capture details
        cameraId = sidecar.value(QStringLiteral("capture_path")).toObject().value(QStringLiteral("camera_id")).toString();
    const QString model = deviceModel.isEmpty() ? sidecar.value(QStringLiteral("model")).toString() : deviceModel;
    // ACTIVE_ARRAY_SIZE: (left, top, width, height); without it, the
    // profile's own frame stands for the active array.
    const QJsonArray active = sidecar.value(QStringLiteral("active_array")).toArray();
    const int aw = active.size() == 4 ? active.at(2).toInt() : 0, ah = active.size() == 4 ? active.at(3).toInt() : 0;
    ld_model_t lens;
    QString path, error;
    bool done = false;
    if (!loadProfile(dirs, model, cameraId, &lens, &path, &error)) {
        result.insert(QStringLiteral("applied"), false);
        result.insert(QStringLiteral("reason"), error);
    } else if (((aw > 0 ? aw : lens.ref_w) > (ah > 0 ? ah : lens.ref_h)) != (image->width() > image->height())
               && image->width() != image->height()) {
        // A camera JPEG whose pixels the driver turned upright: not the
        // sensor's frame, so the model does not apply as it is.
        result.insert(QStringLiteral("applied"), false);
        result.insert(QStringLiteral("reason"), QStringLiteral("The picture is turned against the sensor"));
    } else {
        ld_bind(&lens, aw, ah);
        double field[4];
        // Without the frame's size the image is taken for the whole frame.
        if (frameSize.isEmpty()) frameField(lens.aw, lens.ah, image->size(), QRectF(), field);
        else frameField(lens.aw, lens.ah, frameSize, crop, field);
        done = correctImage(image, lens, field);
        result.insert(QStringLiteral("applied"), done);
        result.insert(QStringLiteral("profile"), QFileInfo(path).fileName());
        if (!done) result.insert(QStringLiteral("reason"), QStringLiteral("The lens profile cannot correct this frame"));
        result.insert(QStringLiteral("ms"), double(timer.elapsed()));
    }
    if (info) *info = result;
    return done;
}

}
