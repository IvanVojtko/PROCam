// SPDX-FileCopyrightText: 2026 RAWfish Contributors
// SPDX-License-Identifier: BSD-3-Clause
#include "rawpipeline.h"
#include "rawframecheck.h"
#include "rawpipelinemath.h"
#include "raisr.h"
#include "dnglensshading.h"
#include "mldenoise.h"
#include "imageadjustments.h"
#include "photoaspect.h"
#include "lenscorrection.h"

#include <QDebug>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QImage>
#include <QImageWriter>
#include <QJsonArray>
#include <QJsonDocument>
#include <QSaveFile>
#include <QTransform>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <exception>
#include <future>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <thread>

namespace RawPipeline {
namespace {

// Strength of the night shadow cleanup after the learned denoiser
// (shadowCleanup): in 16-frame ISO 19200 night shots 0.5 halved the fine
// grain on dark walls and sky; 1 smoothed them further but left faint
// wavy patterns.
const double NightShadowCleanup = 0.5;

// Share of the fine brightness grain the learned denoiser removed that is
// given back (restoreFineGrain). The networks trained on independent
// targets (tools/mltrain/IDEAS.md, 2026-12-19) leave a third of the noise
// where the earlier ones left 57 %, and dark walls and sky come out very
// smooth; a little grain makes the picture look crisper. Applying 85 % of
// the correction instead would bring colour speckle and blotches back too.
const double LearnedGrain = 0.15;

// The learned denoiser replaces the spatial shrinkage from this severity up
// (single frames too). It was 0.55, and single frames only up to ISO 150,
// while the networks were trained and judged on targets that kept much of
// the input's noise (tools/mltrain/IDEAS.md, 2026-12-19). Against targets
// free of it, the networks trained since beat the shrinkage on every
// held-out level with a usable target, from the lowest severity there is
// one for, 0.09: below 0.55 on 30 of 30, by 15 to 26 % in weighted error
// (understated, as both carry the target's own noise), single frames on 34
// of 34 at every ISO, by a third. Against the truth on tripod bursts at ISO
// 299 to 19200 likewise (8 frames at ISO 299: the shrinkage leaves 83 % of
// the merge's noise, the network 57 %). Below 0.1 there is too little noise
// for it to matter, and the network costs 0.65 s a photo.
const double LearnedMinSeverity = 0.1;

double number(const QJsonObject &m, const char *key)
{
    const QJsonValue v = m.value(QLatin1String(key));
    return v.isString() ? v.toString().toDouble() : v.toDouble();
}

double rational(const QJsonValue &v)
{
    if (v.isDouble()) return v.toDouble();
    const QJsonArray r = v.toArray();
    if (r.size() != 2 || r[1].toDouble() == 0) throw std::runtime_error("Invalid RAW colour transform");
    return r[0].toDouble() / r[1].toDouble();
}

QJsonObject loadFrame(const QString &path, BayerFrame *frame)
{
    QFile metadata(path);
    if (!metadata.open(QIODevice::ReadOnly)) throw std::runtime_error("Cannot read RAW metadata");
    const QJsonObject m = QJsonDocument::fromJson(metadata.readAll()).object();
    frame->width = m.value(QStringLiteral("width")).toInt() & ~1;
    frame->height = m.value(QStringLiteral("height")).toInt() & ~1;
    frame->white = m.value(QStringLiteral("white_level")).toDouble();
    const QStringList cfas{QStringLiteral("RGGB"), QStringLiteral("GRBG"), QStringLiteral("GBRG"), QStringLiteral("BGGR")};
    frame->cfa = cfas.indexOf(m.value(QStringLiteral("cfa")).toString());
    const QJsonArray black = m.value(QStringLiteral("black_level_pattern")).toArray();
    const int bits = m.value(QStringLiteral("bits_per_sample"))
            .toInt(m.value(QStringLiteral("format")).toString() == QLatin1String("RAW10") ? 10 : 16);
    const int width = m.value(QStringLiteral("width")).toInt();
    const int stride = m.value(QStringLiteral("row_stride")).toInt();
    if (frame->width < 32 || frame->height < 32 || frame->cfa < 0 || black.size() != 4
            || (bits != 10 && bits != 16) || !std::isfinite(frame->white) || frame->white <= 0
            || frame->white > 65535
            || qint64(stride) < (bits == 10 ? ((qint64(width) + 3) / 4) * 5 : qint64(width) * 2))
        throw std::runtime_error("RAW metadata is incomplete or unsupported");
    for (int k = 0; k < 4; ++k) {
        frame->black[k] = black[k].toDouble(-1);
        if (!std::isfinite(frame->black[k]) || frame->black[k] < 0 || frame->black[k] >= frame->white)
            throw std::runtime_error("Invalid RAW black levels");
    }
    // The per-frame black level, when the HAL reports a plausible one: in deep
    // shadows a one-count error is a visible colour cast after white balance.
    const QJsonArray dynamicBlack = m.value(QStringLiteral("dynamic_black_level")).toArray();
    if (dynamicBlack.size() == 4) {
        bool plausible = true;
        for (int k = 0; k < 4; ++k) {
            const double v = dynamicBlack[k].toDouble(-1);
            plausible = plausible && std::isfinite(v) && v >= 0 && std::abs(v - frame->black[k]) <= 16;
        }
        if (plausible)
            for (int k = 0; k < 4; ++k) frame->black[k] = dynamicBlack[k].toDouble();
    }
    QFile raw(m.value(QStringLiteral("raw_path")).toString());
    if (!raw.open(QIODevice::ReadOnly) || raw.size() < qint64(stride) * frame->height)
        throw std::runtime_error("Missing or truncated RAW frame");
    frame->pixels.resize(std::size_t(frame->width) * frame->height);
    QByteArray row(stride, Qt::Uninitialized);
    for (int y = 0; y < frame->height; ++y) {
        if (raw.read(row.data(), stride) != stride) throw std::runtime_error("Truncated RAW row");
        const auto *b = reinterpret_cast<const unsigned char *>(row.constData());
        uint16_t *out = &frame->pixels[std::size_t(y) * frame->width];
        if (bits == 10) {
            for (int x = 0; x < frame->width; ++x) {
                const int g = x / 4, o = x % 4;
                out[x] = uint16_t((uint16_t(b[g * 5 + o]) << 2) | ((b[g * 5 + 4] >> (o * 2)) & 3));
            }
        } else {
            for (int x = 0; x < frame->width; ++x) out[x] = uint16_t(b[x * 2] | (uint16_t(b[x * 2 + 1]) << 8));
        }
    }
    return m;
}

bool loadShading(const RenderSettings &settings, const QJsonObject &m, const BayerFrame &frame,
                 ShadingGrid *grid, QString *source)
{
    static const char *cfas[] = {"RGGB", "GRBG", "GBRG", "BGGR"};
    const QString cameraId = m.value(QStringLiteral("camera_id")).toString();
    if (settings.deviceModel.isEmpty() || cameraId.isEmpty()) return false;
    for (const QString &dir : settings.calibrationDirs) {
        DngLensShading::GainGrid gains;
        QString warning;
        if (!DngLensShading::loadGainGrid(dir, settings.deviceModel, cameraId,
                                          QLatin1String(cfas[frame.cfa]),
                                          m.value(QStringLiteral("width")).toInt(),
                                          m.value(QStringLiteral("height")).toInt(), &gains, &warning)) {
            if (!warning.isEmpty()) qWarning() << "rawpipeline lens shading:" << warning;
            continue;
        }
        grid->rows = gains.rows;
        grid->cols = gains.cols;
        for (int p = 0; p < 4; ++p) grid->phase[p].assign(gains.phase[p].cbegin(), gains.phase[p].cend());
        *source = dir;
        return grid->valid();
    }
    return false;
}

// noise_profile_<model>_camera<ID>.json for this camera's frames, from the
// first calibration directory that has it.
bool loadNoiseCalibration(const RenderSettings &settings, const QJsonObject &m, NoiseCalibration *calibration)
{
    const QString cameraId = m.value(QStringLiteral("camera_id")).toString();
    if (settings.deviceModel.isEmpty() || cameraId.isEmpty()) return false;
    const QString name = LensCorrection::profileFileName(settings.deviceModel, cameraId)
            .replace(QLatin1String("lens_distortion_"), QLatin1String("noise_profile_"));
    for (const QString &dir : settings.calibrationDirs) {
        QFile file(QDir(dir).filePath(name));
        if (!file.open(QIODevice::ReadOnly)) continue;
        const QJsonObject o = QJsonDocument::fromJson(file.readAll()).object();
        calibration->width = o.value(QStringLiteral("width")).toInt();
        calibration->height = o.value(QStringLiteral("height")).toInt();
        calibration->scalePerIso = o.value(QStringLiteral("scale_per_iso")).toDouble();
        calibration->maxIso = o.value(QStringLiteral("max_effective_iso")).toDouble();
        const QJsonArray offset = o.value(QStringLiteral("offset")).toArray();
        for (int i = 0; i < 3; ++i) calibration->offset[i] = offset.at(i).toDouble(-1);
        calibration->modes.clear();
        for (const QJsonValue &value : o.value(QStringLiteral("modes")).toArray()) {
            const QJsonObject from = value.toObject();
            NoiseCalibration::Mode mode;
            mode.gain = from.value(QStringLiteral("gain")).toDouble();
            mode.minIso = from.value(QStringLiteral("min_iso")).toDouble();
            mode.maxIso = from.value(QStringLiteral("max_iso")).toDouble();
            mode.minMs = from.value(QStringLiteral("min_ms")).toDouble();
            mode.maxMs = from.value(QStringLiteral("max_ms")).toDouble();
            calibration->modes.push_back(mode);
        }
        if (!calibration->valid()) {
            qWarning() << "rawpipeline noise profile: not usable:" << file.fileName();
            return false;
        }
        // Another RAW size is another readout of the sensor.
        return calibration->width == m.value(QStringLiteral("width")).toInt()
                && calibration->height == m.value(QStringLiteral("height")).toInt();
    }
    return false;
}

// lens_sharpness_<model slug>_camera<ID>.json from the first calibration
// directory that has it.
bool loadLensSharpness(const RenderSettings &settings, const QJsonObject &m, SharpnessGrid *grid)
{
    const QString cameraId = m.value(QStringLiteral("camera_id")).toString();
    if (settings.deviceModel.isEmpty() || cameraId.isEmpty()) return false;
    const QString name = LensCorrection::profileFileName(settings.deviceModel, cameraId)
            .replace(QLatin1String("lens_distortion_"), QLatin1String("lens_sharpness_"));
    for (const QString &dir : settings.calibrationDirs) {
        QFile file(QDir(dir).filePath(name));
        if (!file.open(QIODevice::ReadOnly)) continue;
        const QJsonObject o = QJsonDocument::fromJson(file.readAll()).object();
        grid->rows = o.value(QStringLiteral("rows")).toInt();
        grid->cols = o.value(QStringLiteral("cols")).toInt();
        grid->extra.clear();
        for (const QJsonValue &v : o.value(QStringLiteral("extra_sharpening")).toArray())
            grid->extra.push_back(float(v.toDouble(-1)));
        if (grid->valid()) return true;
        qWarning() << "rawpipeline lens sharpness: not usable:" << file.fileName();
        return false;
    }
    return false;
}

} // namespace

QJsonObject loadRawFrame(const QString &path, BayerFrame *frame)
{
    return loadFrame(path, frame);
}

namespace {

// Upscaling filters from the first calibration directory that has them,
// loaded once.
const Raisr::Filters *upscaleFilters(const QStringList &dirs)
{
    static std::mutex mutex;
    static QString loadedFrom;
    static Raisr::Filters filters;
    std::lock_guard<std::mutex> lock(mutex);
    for (const QString &dir : dirs) {
        const QString path = QDir(dir).filePath(QStringLiteral("raisr-2x.bin"));
        if (!QFileInfo::exists(path)) continue;
        if (path != loadedFrom) {
            std::string error;
            Raisr::Filters loaded;
            if (!Raisr::load(QFile::encodeName(path).toStdString(), &loaded, &error)) {
                qWarning() << "rawpipeline:" << QString::fromStdString(error);
                continue;
            }
            filters = std::move(loaded);
            loadedFrom = path;
        }
        return &filters;
    }
    return nullptr;
}

// Centred crop of 1/zoom, even-aligned for the CFA, rendered at up to 2x.
ZoomRegion zoomRegion(double zoom, int width, int height)
{
    ZoomRegion region;
    if (!(zoom > 1.05) || !std::isfinite(zoom)) return region;
    region.width = std::max(16, int(std::lround(width / zoom / 2)) * 2);
    region.height = std::max(16, int(std::lround(height / zoom / 2)) * 2);
    region.x = ((width - region.width) / 2) & ~1;
    region.y = ((height - region.height) / 2) & ~1;
    region.scale = std::min(2.0, zoom);
    return region;
}

}

namespace {

// "faces": [[left, top, right, bottom], ...] normalised on the sensor frame,
// as the viewfinder detected them before the shot.
FaceRects facesFrom(const QJsonObject &m)
{
    FaceRects faces;
    for (const QJsonValue &value : m.value(QStringLiteral("faces")).toArray()) {
        const QJsonArray box = value.toArray();
        if (box.size() < 4) continue;
        std::array<float, 4> face;
        for (int k = 0; k < 4; ++k) face[k] = float(box[k].toDouble());
        if (face[2] > face[0] && face[3] > face[1]) faces.push_back(face);
    }
    return faces;
}

QJsonObject readMetadata(const QString &path)
{
    QFile metadata(path);
    if (!metadata.open(QIODevice::ReadOnly)) throw std::runtime_error("Cannot read frame metadata");
    return QJsonDocument::fromJson(metadata.readAll()).object();
}

// JPEG burst frames (the bridge's fallback when the HAL refuses a second
// YUV stream), decoded and converted back to I420 (full-range BT.601).
void loadJpegFrame(const QJsonObject &m, YuvFrame *frame)
{
    QImage image(m.value(QStringLiteral("raw_path")).toString(), "JPG");
    if (image.isNull()) throw std::runtime_error("Missing or unreadable JPEG frame");
    image = image.convertToFormat(QImage::Format_RGB888);
    const int width = image.width() & ~1, height = image.height() & ~1;
    if (width < 32 || height < 32) throw std::runtime_error("JPEG frame too small");
    frame->width = width;
    frame->height = height;
    const std::size_t lumaSize = std::size_t(width) * height, chromaSize = lumaSize / 4;
    frame->data.resize(lumaSize + 2 * chromaSize);
    uint8_t *y = frame->data.data(), *u = y + lumaSize, *v = u + chromaSize;
    auto clamp = [](double value) { return uint8_t(std::max(0.0, std::min(255.0, std::round(value)))); };
    for (int row = 0; row < height; row += 2) {
        const uchar *lines[2] = {image.constScanLine(row), image.constScanLine(row + 1)};
        for (int x = 0; x < width; x += 2) {
            double cb = 0, cr = 0;
            for (int j = 0; j < 2; ++j)
                for (int i = 0; i < 2; ++i) {
                    const uchar *p = lines[j] + (x + i) * 3;
                    const double r = p[0], g = p[1], b = p[2];
                    y[std::size_t(row + j) * width + x + i] = clamp(0.299 * r + 0.587 * g + 0.114 * b);
                    cb += -0.168736 * r - 0.331264 * g + 0.5 * b;
                    cr += 0.5 * r - 0.418688 * g - 0.081312 * b;
                }
            u[std::size_t(row / 2) * (width / 2) + x / 2] = clamp(128 + cb / 4);
            v[std::size_t(row / 2) * (width / 2) + x / 2] = clamp(128 + cr / 4);
        }
    }
}

// I420 frames written by the bridge for cameras without RAW output.
void loadYuvFrame(const QJsonObject &m, YuvFrame *frame)
{
    if (m.value(QStringLiteral("format")).toString() == QLatin1String("JPEG")) {
        loadJpegFrame(m, frame);
        return;
    }
    frame->width = m.value(QStringLiteral("width")).toInt();
    frame->height = m.value(QStringLiteral("height")).toInt();
    if (frame->width < 32 || frame->height < 32 || frame->width > 16384 || frame->height > 16384)
        throw std::runtime_error("YUV metadata is incomplete or unsupported");
    const qint64 size = qint64(frame->width) * frame->height
            + 2 * qint64((frame->width + 1) / 2) * ((frame->height + 1) / 2);
    QFile file(m.value(QStringLiteral("raw_path")).toString());
    if (!file.open(QIODevice::ReadOnly) || file.size() < size)
        throw std::runtime_error("Missing or truncated YUV frame");
    frame->data.resize(std::size_t(size));
    if (file.read(reinterpret_cast<char *>(frame->data.data()), size) != size)
        throw std::runtime_error("Truncated YUV frame");
}

bool renderYuvImage(const QStringList &metadataPaths, const RenderSettings &settings, QImage *image,
                    QJsonObject *info)
{
    QElapsedTimer timer;
    timer.start();
    int count = metadataPaths.size();
    std::vector<YuvFrame> frames(count);
    std::vector<QJsonObject> metadata;
    for (int i = 0; i < count; ++i) {
        metadata.push_back(readMetadata(metadataPaths[i]));
        loadYuvFrame(metadata.back(), &frames[i]);
        if (frames[i].width != frames[0].width || frames[i].height != frames[0].height
                || metadata.back().value(QStringLiteral("camera_id")) != metadata.front().value(QStringLiteral("camera_id")))
            throw std::runtime_error("Burst frames differ in camera or geometry");
    }
    const qint64 loadMs = timer.restart();
    const double exposure = settings.exposure > 0 && std::isfinite(settings.exposure) ? settings.exposure : 1.0;
    const double brightness = std::max(0.25, settings.targetGain) * exposure;

    // Frames at another exposure than requested: some cameras (Xperia 10
    // III) apply a new exposure a few frames late, so the first frames still
    // carry the preview's. They are left out of the merge, as for RAW, and
    // one at the metered exposure (the preview's) shows how the camera
    // itself brightens the scene (YuvOptions::cameraCurve). A camera that
    // applies the exposure at once (Jolla Phone 2: every frame of 109 saved
    // bursts exactly as requested) has no such frames and renders as before.
    int exposureOutliers = 0;
    YuvFrame metered;
    double meteredRatio = 0;
    const double requested = number(metadata[0], "exposure_time_requested_ns")
            * number(metadata[0], "sensor_sensitivity_requested");
    if (count > 1 && requested > 0) {
        std::vector<bool> outlier(count, false);
        int kept = 0;
        for (int i = 0; i < count; ++i) {
            const double t = number(metadata[i], "exposure_time_ns"), iso = number(metadata[i], "iso");
            const double ratio = t > 0 && iso > 0 ? t * iso / requested : 1.0;
            outlier[i] = ratio < 0.8 || ratio > 1.25;
            if (!outlier[i]) ++kept;
            // The metered frame: brighter than the burst by about the gain
            // the renderer restores.
            else if (brightness > 1.15 && std::abs(ratio / brightness - 1.0) < 0.25
                     && (metered.data.empty() || std::abs(ratio / brightness - 1.0) < std::abs(meteredRatio / brightness - 1.0))) {
                metered = frames[i];
                meteredRatio = ratio;
            }
        }
        // No frame as requested (a camera that ignores the request): keep
        // them all, as before.
        if (kept > 0 && kept < count) {
            std::vector<YuvFrame> keptFrames;
            std::vector<QJsonObject> keptMetadata;
            for (int i = 0; i < count; ++i)
                if (!outlier[i]) {
                    keptFrames.push_back(std::move(frames[i]));
                    keptMetadata.push_back(metadata[i]);
                }
            frames.swap(keptFrames);
            metadata.swap(keptMetadata);
            exposureOutliers = count - kept;
            count = kept;
        } else {
            metered = YuvFrame();
        }
    }

    // Reference: the sharpest frame (least shake), as for RAW.
    int reference = 0;
    if (count > 1) {
        double best = -1;
        for (int i = 0; i < count; ++i) {
            const YuvFrame &f = frames[i];
            const int hw = f.width / 2, hh = f.height / 2;
            std::vector<float> gray(std::size_t(hw) * hh);
            for (int y = 0; y < hh; ++y)
                for (int x = 0; x < hw; ++x) {
                    const uint8_t *row = &f.data[std::size_t(2 * y) * f.width + 2 * x];
                    gray[std::size_t(y) * hw + x] = (row[0] + row[1] + row[f.width] + row[f.width + 1]) / 1020.0f;
                }
            const double sharp = sharpness(gray, hw, hh);
            if (sharp > best) {
                best = sharp;
                reference = i;
            }
        }
    }
    std::vector<const YuvFrame *> pointers{&frames[reference]};
    for (int i = 0; i < count; ++i)
        if (i != reference) pointers.push_back(&frames[i]);
    const QJsonObject &m = metadata[reference];

    YuvOptions options;
    options.spatialDenoise = std::max(0.0, settings.spatialDenoise);
    options.brightness = brightness;
    if (!metered.data.empty()) {
        options.cameraCurve = measureCameraCurve(frames[reference], metered);
        std::vector<uint8_t>().swap(metered.data);
    }
    options.night = m.value(QStringLiteral("night_mode")).toBool();
    options.faces = facesFrom(m);
    if (settings.toneRefinements) {
        options.blackPoint = true;
        options.whitePoint = true;
        options.clarity = 0.4;
        options.saturation = 1.05;
        options.keptShortSide = PhotoAspect::keptShortSide(
                frames[0].width, frames[0].height, m.value(QStringLiteral("photo_aspect")).toString());
    }
    const double zoomRatio = settings.zoom > 0 ? settings.zoom : number(m, "zoom_ratio");
    options.zoom = zoomRegion(zoomRatio, frames[0].width & ~1, frames[0].height & ~1);
    if (options.zoom.active()) options.upscaleFilters = upscaleFilters(settings.calibrationDirs);
    YuvStats stats;
    const RgbImage rgb = renderYuvBurst(pointers, options, &stats);
    std::vector<YuvFrame>().swap(frames);
    if (rgb.width <= 0) throw std::runtime_error("YUV burst could not be rendered");
    QImage result(rgb.width, rgb.height, QImage::Format_RGB888);
    if (result.isNull()) throw std::runtime_error("Not enough memory for the rendered image");
    for (int y = 0; y < rgb.height; ++y)
        memcpy(result.scanLine(y), &rgb.rgb[std::size_t(y) * rgb.width * 3], std::size_t(rgb.width) * 3);
    *image = result;
    const qint64 renderMs = timer.elapsed();

    if (info) {
        QJsonObject p;
        p.insert(QStringLiteral("input"), m.value(QStringLiteral("format")).toString() == QLatin1String("JPEG")
                 ? QStringLiteral("jpeg") : QStringLiteral("yuv"));
        p.insert(QStringLiteral("frames"), count);
        if (exposureOutliers) {
            p.insert(QStringLiteral("exposure_outliers"), exposureOutliers);
            p.insert(QStringLiteral("camera_curve"), !options.cameraCurve.empty());
            if (stats.cameraLift >= 0) p.insert(QStringLiteral("camera_lift"), stats.cameraLift);
            if (meteredRatio > 0) p.insert(QStringLiteral("metered_frame_ratio"), meteredRatio);
        }
        p.insert(QStringLiteral("reference_frame"), reference);
        p.insert(QStringLiteral("merge_rejection"), stats.rejection);
        p.insert(QStringLiteral("luma_noise"), stats.lumaNoise);
        p.insert(QStringLiteral("chroma_noise"), stats.chromaNoise);
        p.insert(QStringLiteral("denoise_severity"), stats.severity);
        if (stats.faceLevel >= 0) p.insert(QStringLiteral("face_level"), stats.faceLevel);
        if (options.blackPoint || options.whitePoint) {
            p.insert(QStringLiteral("black_point"), stats.blackPoint);
            p.insert(QStringLiteral("white_scale"), stats.whiteScale);
        }
        p.insert(QStringLiteral("brightness"), options.brightness);
        if (options.zoom.active()) {
            QJsonObject z;
            z.insert(QStringLiteral("ratio"), zoomRatio);
            z.insert(QStringLiteral("crop"), QJsonArray{options.zoom.x, options.zoom.y, options.zoom.width, options.zoom.height});
            z.insert(QStringLiteral("scale"), options.zoom.scale);
            z.insert(QStringLiteral("learned_upscale"), options.upscaleFilters != nullptr);
            p.insert(QStringLiteral("zoom"), z);
        }
        QJsonObject timing;
        timing.insert(QStringLiteral("load"), double(loadMs));
        timing.insert(QStringLiteral("align"), std::round(stats.stageMs[0]));
        timing.insert(QStringLiteral("merge"), std::round(stats.stageMs[1]));
        timing.insert(QStringLiteral("finish"), std::round(stats.stageMs[2]));
        timing.insert(QStringLiteral("total"), double(loadMs + renderMs));
        p.insert(QStringLiteral("timing_ms"), timing);
        p.insert(QStringLiteral("threads"), int(std::thread::hardware_concurrency()));
        *info = p;
    }
    qDebug() << "rawpipeline yuv frames" << count << "reference" << reference << "rejection" << stats.rejection
             << "ms load" << loadMs << "render" << renderMs;
    return true;
}

}

namespace {

bool renderFullFrame(const QStringList &metadataPaths, const RenderSettings &settings, QImage *image,
                     QJsonObject *info, QString *error)
{
    try {
        if (metadataPaths.isEmpty()) throw std::runtime_error("No RAW frames to render");
        const QString format = readMetadata(metadataPaths.first()).value(QStringLiteral("format")).toString();
        if (format == QLatin1String("I420") || format == QLatin1String("JPEG"))
            return renderYuvImage(metadataPaths, settings, image, info);
        QElapsedTimer timer;
        timer.start();
        std::vector<std::unique_ptr<BayerFrame>> frames;
        std::vector<QJsonObject> metadata;
        // Partly written frames are left out (rawframecheck.h); if none is
        // left, the camera's RAW output is unusable and the caller is told.
        int damagedFrames = 0;
        QString damage;
        // Read side by side; what goes wrong is reported in frame order.
        const int paths = metadataPaths.size();
        std::vector<std::unique_ptr<BayerFrame>> loaded(paths);
        std::vector<QJsonObject> loadedMetadata(paths);
        std::vector<std::exception_ptr> failed(paths);
        parallelFor(0, paths, [&](int i) {
            try {
                loaded[i].reset(new BayerFrame);
                loadedMetadata[i] = loadFrame(metadataPaths.at(i), loaded[i].get());
            } catch (...) {
                failed[i] = std::current_exception();
            }
        });
        for (int index = 0; index < paths; ++index) {
            if (failed[index]) std::rethrow_exception(failed[index]);
            const QString &path = metadataPaths.at(index);
            frames.push_back(std::move(loaded[index]));
            const QJsonObject &m = loadedMetadata[index];
            const BayerFrame &f = *frames.back();
            const QString why = rawFrameDamage(f.pixels.data(), f.width, f.height, f.black.data());
            if (!why.isEmpty()) {
                qWarning() << "rawpipeline damaged frame" << path << why;
                damage = why;
                ++damagedFrames;
                frames.pop_back();
                continue;
            }
            metadata.push_back(m);
            const BayerFrame &first = *frames.front();
            if (f.width != first.width || f.height != first.height || f.cfa != first.cfa
                    || metadata.back().value(QStringLiteral("camera_id")) != metadata.front().value(QStringLiteral("camera_id")))
                throw std::runtime_error("Burst frames differ in camera or geometry");
        }
        if (frames.empty())
            throw std::runtime_error(rawFramesDamagedError(damage).toStdString());
        int count = int(frames.size());
        const qint64 loadMs = timer.restart();

        // Exposure of each frame (time x gain); bursts are nominally equal.
        std::vector<double> exposures(count, 1.0);
        for (int i = 0; i < count; ++i) {
            const double t = number(metadata[i], "exposure_time_ns"), iso = number(metadata[i], "iso");
            exposures[i] = t > 0 && iso > 0 ? t * iso : 1.0;
        }
        // Burst frames are requested with one exposure, but some cameras
        // (Xperia 10 III) apply it a few frames late: the first frames still
        // carry the preview's exposure, often several times longer, blurrier
        // and clipped. Drop frames more than 25% off the requested exposure
        // (the median if none was recorded). HAL rounding stays far inside
        // that: Jolla Phone 2 bursts are within 0.1% of the request.
        int exposureOutliers = 0;
        if (count > 1) {
            const double requested = number(metadata[0], "exposure_time_requested_ns")
                    * number(metadata[0], "sensor_sensitivity_requested");
            double target = requested;
            if (!(target > 0)) {
                std::vector<double> sorted = exposures;
                std::nth_element(sorted.begin(), sorted.begin() + count / 2, sorted.end());
                target = sorted[count / 2];
            }
            int kept = 0;
            for (int i = 0; i < count; ++i) {
                const double ratio = exposures[i] / target;
                if (ratio < 0.8 || ratio > 1.25) continue;
                frames[kept].swap(frames[i]);
                std::swap(metadata[kept], metadata[i]);
                std::swap(exposures[kept], exposures[i]);
                ++kept;
            }
            // No frame matches (a camera that ignores the request): keep
            // them all, as before.
            if (kept == 0) kept = count;
            exposureOutliers = count - kept;
            count = kept;
            frames.resize(count);
            metadata.resize(count);
            exposures.resize(count);
        }

        // Hot pixels sit in the same place in every frame: out before the
        // frames are aligned and merged.
        int hotPixels = 0;
        if (settings.hotPixelRepair) {
            std::vector<BayerFrame *> raw;
            for (const auto &f : frames) raw.push_back(f.get());
            hotPixels = repairHotPixels(raw);
        }
        const qint64 hotPixelMs = timer.restart();

        // How far the picture moved during each frame's exposure, by the
        // gyroscope (sensor pixels; the app writes gyro_blur_px into the
        // frames' metadata): all frames or none.
        std::vector<double> shake(count, -1.0);
        bool shakeKnown = settings.shakeWeights && count > 1;
        double steadiest = -1;
        for (int i = 0; i < count && shakeKnown; ++i) {
            const QJsonValue blur = metadata[i].value(QStringLiteral("gyro_blur_px"));
            shake[i] = blur.isDouble() ? blur.toDouble() : -1.0;
            shakeKnown = shake[i] >= 0;
            if (shakeKnown && (steadiest < 0 || shake[i] < steadiest)) steadiest = shake[i];
        }
        // Reference: the sharpest frame (least shake). A burst spans half a
        // second at most, and on a real indoor burst at 1/15 s the sharpest
        // frame was the sixth, 10% sharper than the best of the first three.
        // Among the steadiest frames where the gyroscope says which they
        // are: in a dark burst the sharpness measure also sees noise.
        std::vector<std::vector<float>> grays(count);
        int reference = 0;
        if (count > 1) {
            double best = -1;
            for (int i = 0; i < count; ++i) {
                if (shakeKnown && !shakeAllowsReference(shake[i], steadiest)) continue;
                std::vector<float> gray = greenImage(*frames[i], exposures[0] / exposures[i]);
                const double s = sharpness(gray, frames[i]->width / 2, frames[i]->height / 2);
                if (s > best) {
                    best = s;
                    // Only the best is kept (the others are rebuilt for
                    // alignment), not 100 MB of green images at once.
                    std::vector<float>().swap(grays[reference]);
                    reference = i;
                    grays[i] = std::move(gray);
                }
            }
        }
        std::swap(frames[0], frames[reference]);
        std::swap(metadata[0], metadata[reference]);
        std::swap(exposures[0], exposures[reference]);
        std::swap(grays[0], grays[reference]);
        std::swap(shake[0], shake[reference]);
        // Shaken frames count less in the merge, the finer the detail
        // (MergeOptions::frameBlur).
        const std::vector<float> shakeExcess = shakeKnown ? shakeBlurExcess(shake) : std::vector<float>();
        std::vector<double> gains(count);
        for (int i = 0; i < count; ++i) gains[i] = exposures[0] / exposures[i];
        const int planeWidth = frames[0]->width / 2, planeHeight = frames[0]->height / 2;
        // Green alone translates cleanly at sub-pixel shifts (super-resolution).
        if (count > 1 && grays[0].empty()) grays[0] = greenImage(*frames[0], 1.0);

        std::vector<Alignment> alignments;
        if (count > 1) {
            const AlignmentReference alignTo(grays[0], planeWidth, planeHeight);
            for (int i = 1; i < count; ++i) {
                if (grays[i].empty()) grays[i] = greenImage(*frames[i], gains[i]);
                alignments.push_back(alignTo.align(grays[i]));
                std::vector<float>().swap(grays[i]);
            }
        }
        // For steadyAlignment() below, once the noise is known.
        const std::vector<float> greenLevels = count > 1 ? tileLevels(grays[0], planeWidth, planeHeight)
                                                         : std::vector<float>();
        std::vector<float>().swap(grays[0]);
        qint64 alignMs = timer.restart();

        // Noise: the camera's calibration, then the HAL profile if it agrees
        // with the image (the Jolla Phone's is 4 to 30 times too high: it
        // only ever agreed where texture had fooled the measurement), then what the image itself shows.
        const QJsonObject &m = metadata[0];
        NoiseModel measured;
        double measuredLevel = -1;
        {
            const Planes planes = toPlanes(*frames[0], 1.0);
            measured = estimateNoise(planes, &measuredLevel);
        }
        std::vector<double> profileValues;
        for (const QJsonValue &v : m.value(QStringLiteral("noise_profile")).toArray()) profileValues.push_back(v.toDouble());
        NoiseModel profile;
        QString noiseSource = QStringLiteral("measured");
        NoiseModel noise = measured;
        NoiseCalibration calibration;
        NoiseModel calibrated;
        const bool calibrationKnown = settings.noiseCalibration && loadNoiseCalibration(settings, m, &calibration)
                && calibration.model(number(m, "iso"), number(m, "exposure_time_ns") / 1e6, &calibrated);
        if (calibrationKnown && noiseCalibrationFits(calibrated, measured, measuredLevel)) {
            noise = calibrated;
            noiseSource = QStringLiteral("calibrated");
        } else if (noiseFromProfile(profileValues, &profile)) {
            const double ratio = profile.meanVariance(0.1) / measured.meanVariance(0.1);
            if (ratio > 1.0 / 3 && ratio < 3) {
                noise = profile;
                noiseSource = QStringLiteral("profile");
            } else {
                noiseSource = QStringLiteral("measured_profile_rejected");
            }
        }

        // Tiles with nothing to align by take the motion of those around
        // them, and frames that did not move are averaged in further
        // (steadyAlignment, MergeOptions::steadyStrength).
        std::vector<AlignmentSupport> alignmentSupport(alignments.size());
        if (!alignments.empty() && settings.steadyMerge) {
            const std::vector<float> greenVariance = greenTileVariance(greenLevels, noise, frames[0]->cfa);
            parallelFor(0, int(alignments.size()), [&](int i) {
                steadyAlignment(&alignments[std::size_t(i)], greenVariance, &alignmentSupport[std::size_t(i)]);
            });
        }
        const std::vector<float> steady = steadyStrength(alignmentSupport);
        alignMs += timer.restart();

        std::vector<const BayerFrame *> pointers;
        for (const auto &f : frames) pointers.push_back(f.get());
        MergeStats mergeStats;
        // Spatial denoise follows the expected noise at metered mid grey
        // after averaging the frames: light for clean shots (keeps detail),
        // strong two-step filtering for high-ISO single frames.
        const double exposureScale = settings.exposure > 0 && std::isfinite(settings.exposure) ? settings.exposure : 1.0;
        // Night mode lifts dark scenes up to 8x the metered exposure instead
        // of 3x (finish()), so its grain shows in shadows that much darker:
        // noise is judged there (denoise strength, and in finish() chroma
        // denoise, clarity and sharpening).
        const double nightLift = m.value(QStringLiteral("night_mode")).toBool() ? 8.0 / 3.0 : 1.0;
        // Judged in the shadows the tone mapping lifts (up to 3x), where grain shows first.
        const double expectedShadow = 0.06 / (std::max(0.05, settings.targetGain) * exposureScale) / nightLift;
        const double expectedNoise = std::sqrt(noise.meanVariance(expectedShadow) / count) / expectedShadow;
        const double severity = std::max(0.0, std::min(1.0, (expectedNoise - 0.015) / 0.085));
        MergeOptions mergeOptions;
        if (!shakeExcess.empty()) mergeOptions.frameBlur = &shakeExcess;
        if (!steady.empty()) mergeOptions.steadyStrength = &steady;
        mergeOptions.spatialStrength = (1.0 + 1.5 * severity) * std::max(0.0, settings.spatialDenoise);
        mergeOptions.spatialFloor = settings.spatialFloor >= 0 ? settings.spatialFloor : 0.5 * severity;
        mergeOptions.spatialPilot = settings.spatialPilot >= 0 ? settings.spatialPilot : 2.5 * severity;
        // Learned denoise (mldenoise.h) instead of the spatial shrinkage
        // where there is noise to speak of (LearnedMinSeverity).
        // Night mode has a wider network of its own when one is installed
        // (denoise-night.bin): night shots take seconds anyway, and their
        // lifted shadows show what the small one leaves.
        const double learnedFrom = settings.learnedMinSeverity >= 0 ? settings.learnedMinSeverity : LearnedMinSeverity;
        const MlDenoise::Model *learned = nullptr;
        if (settings.learnedDenoise && severity >= learnedFrom) {
            if (nightLift > 1.0)
                learned = MlDenoise::modelFrom(settings.calibrationDirs, QStringLiteral("denoise-night.bin"));
            if (!learned) learned = MlDenoise::modelFrom(settings.calibrationDirs);
        }
        QString learnedError;
        if (learned && !MlDenoise::gpuAvailable(&learnedError)) {
            qWarning() << "rawpipeline learned denoise unavailable:" << learnedError;
            learned = nullptr;
        }
        MergeOptions temporalOnly = mergeOptions;
        temporalOnly.spatialStrength = 0.0;
        Planes merged = merge(pointers, gains, alignments, noise, learned ? temporalOnly : mergeOptions, &mergeStats);
        // Fewer than count where shaken frames were weighted down.
        const double mergedFrames = mergeStats.weightedFrames > 0 ? mergeStats.weightedFrames : double(count);
        // The super-resolved detail (below) fades out with severity. What
        // it needs of the frames alone is prepared while the GPU works.
        const double detailStrength = settings.superResolution && count >= 3 ? 1.0 - severity : 0.0;
        const bool detailWanted = detailStrength > 0.05;
        std::vector<std::vector<float>> greenMeans;
        std::future<std::vector<std::vector<float>>> greenMeansAhead;
        if (learned && detailWanted)
            greenMeansAhead = std::async(std::launch::async, [&]() {
                return alignedGreenMeans(pointers, gains, alignments);
            });
        QJsonObject learnedInfo;
        if (learned) {
            // Planes in units of the white level, as the network was trained.
            MlDenoise::Tensor planes;
            planes.channels = 4;
            planes.width = merged.width;
            planes.height = merged.height;
            planes.data.resize(std::size_t(4) * merged.width * merged.height);
            const float clip = merged.clip > 0 ? merged.clip : 1.0f;
            std::array<double, 4> scale, offset;
            for (int k = 0; k < 4; ++k) {
                float *dst = planes.plane(k);
                const std::vector<float> &src = merged.phase[k];
                for (std::size_t i = 0; i < src.size(); ++i) dst[i] = src[i] / clip;
                // variance(x / clip) = (scale * clip * x + offset) / clip^2
                scale[k] = noise.scale[k] / clip;
                offset[k] = noise.offset[k] / (double(clip) * clip);
            }
            const double gain = std::max(0.05, settings.targetGain) * exposureScale;
            // Where the merge rejected alternates (motion, a flickering
            // light) it averaged fewer frames and kept more noise than the
            // network's image-wide estimate: it is told so per pixel, and the
            // night cleanup below per tile.
            const std::vector<float> tileNoise = relativeTileNoise(mergeStats);
            const std::vector<float> pixelNoise = tileMapToPixels(tileNoise, merged.width, merged.height);
            const double grain = settings.learnedGrain >= 0 ? settings.learnedGrain : LearnedGrain;
            // The merge before the network, to take the grain from.
            Planes noisy;
            if (grain > 0) noisy = merged;
            if (MlDenoise::denoisePlanes(*learned, &planes, scale, offset, gain, &learnedInfo, &learnedError,
                                         &pixelNoise)) {
                int noisier = 0;
                float most = 1;
                for (float v : tileNoise) {
                    noisier += v > 2.0f;
                    most = std::max(most, v);
                }
                learnedInfo.insert(QStringLiteral("noisier_tiles"), tileNoise.empty() ? 0.0
                                   : double(noisier) / double(tileNoise.size()));
                learnedInfo.insert(QStringLiteral("max_tile_noise"), double(most));
                for (int k = 0; k < 4; ++k) {
                    const float *src = planes.plane(k);
                    std::vector<float> &dst = merged.phase[k];
                    for (std::size_t i = 0; i < dst.size(); ++i) dst[i] = src[i] * clip;
                }
                // Night mode lifts the shadows up to 8x, which brings the
                // fine grain the network leaves into view (dark walls, sky).
                // A light second shrinkage removes it there; from about
                // mid grey up it fades out, as road and foliage got softer
                // and showed a faint 2-pixel green checker the grain hid.
                if (nightLift > 1.0) {
                    const double frames = 1.0 + (mergedFrames - 1) * (1.0 - mergeStats.rejection);
                    NoiseModel residual = noise;
                    for (int k = 0; k < 4; ++k) {
                        residual.scale[k] /= frames;
                        residual.offset[k] /= frames;
                    }
                    // Plane units for a displayed linear level at the
                    // night lift (3x nightLift = 8x the metered exposure).
                    const double displayed = clip / (gain * 3.0 * nightLift);
                    shadowCleanup(&merged, residual, NightShadowCleanup, 0.03 * displayed, 0.12 * displayed,
                                  &tileNoise);
                    learnedInfo.insert(QStringLiteral("night_shadow_cleanup"), NightShadowCleanup);
                }
                if (grain > 0) {
                    // White balance gain per CFA phase (Android order: R,
                    // G, G, B).
                    std::array<double, 4> phaseGains{{1, 1, 1, 1}};
                    const QJsonArray wb = m.value(QStringLiteral("color_correction_gains")).toArray();
                    if (wb.size() == 4) {
                        const double channel[3] = {wb[0].toDouble(1.0), 0.5 * (wb[1].toDouble(1.0) + wb[2].toDouble(1.0)),
                                                   wb[3].toDouble(1.0)};
                        for (int k = 0; k < 4; ++k) phaseGains[k] = channel[phaseChannel(frames[0]->cfa, k)];
                    }
                    // Not into the night shadows the cleanup just cleared.
                    const double displayed = clip / (gain * 3.0 * nightLift);
                    const bool night = nightLift > 1.0;
                    restoreFineGrain(&merged, noisy, phaseGains, grain, night ? 0.03 * displayed : 0.0,
                                     night ? 0.12 * displayed : 0.0);
                    learnedInfo.insert(QStringLiteral("grain"), grain);
                }
            } else {
                qWarning() << "rawpipeline learned denoise failed:" << learnedError;
                learnedInfo = QJsonObject{{QStringLiteral("error"), learnedError}};
                merged = merge(pointers, gains, alignments, noise, mergeOptions, &mergeStats);
            }
        }
        const qint64 mergeOnlyMs = timer.restart();
        // Super-resolved fine detail, while the mosaics are still loaded; it
        // carries some noise the merge removed, so it fades with severity.
        std::vector<float> detail, detailCoverage;
        const double zoomRatio = settings.zoom > 0 ? settings.zoom : number(m, "zoom_ratio");
        const ZoomRegion zoom = zoomRegion(zoomRatio, frames[0]->width, frames[0]->height);
        if (detailWanted) {
            if (greenMeansAhead.valid()) greenMeans = greenMeansAhead.get();
            detail = superResolveGreen(pointers, gains, alignments, merged, noise, zoom.active() ? &zoom : nullptr,
                                       &detailCoverage, greenMeans.empty() ? nullptr : &greenMeans);
        }
        const qint64 superResolutionMs = timer.restart();
        pointers.clear();
        const int cfa = frames[0]->cfa;
        // Keep the reference geometry for shading, then free the mosaics.
        BayerFrame shape;
        shape.width = frames[0]->width;
        shape.height = frames[0]->height;
        shape.cfa = cfa;
        frames.clear();
        const qint64 mergeMs = mergeOnlyMs;

        FinishOptions options;
        options.cfa = cfa;
        const QJsonArray wb = m.value(QStringLiteral("color_correction_gains")).toArray();
        if (wb.size() == 4)
            for (int i = 0; i < 4; ++i) options.wbGains[i] = wb[i].toDouble(1.0);
        const QJsonArray matrix = m.value(QStringLiteral("capture_color_transform")).toArray();
        if (matrix.size() == 9)
            for (int i = 0; i < 9; ++i) options.colorMatrix[i] = rational(matrix[i]);
        for (double v : options.colorMatrix)
            if (!std::isfinite(v)) throw std::runtime_error("Invalid colour matrix");
        ShadingGrid shading;
        QString shadingSource;
        if (loadShading(settings, m, shape, &shading, &shadingSource)) options.shading = &shading;
        SharpnessGrid sharpness;
        if (settings.lensSharpness && loadLensSharpness(settings, m, &sharpness)) options.lensSharpness = &sharpness;
        if (zoom.active()) {
            options.zoom = zoom;
            options.upscaleFilters = upscaleFilters(settings.calibrationDirs);
        }
        if (!detail.empty()) {
            options.detailGreen = &detail;
            options.detailStrength = detailStrength;
            options.detailCoverage = &detailCoverage;
        }
        const double exposure = settings.exposure > 0 && std::isfinite(settings.exposure) ? settings.exposure : 1.0;
        options.targetGain = std::max(0.05, settings.targetGain) * exposure;
        options.night = m.value(QStringLiteral("night_mode")).toBool();
        options.faces = facesFrom(m);
        if (settings.toneRefinements) {
            options.blackPoint = true;
            options.whitePoint = true;
            options.clarity = 0.4;
            options.saturation *= 1.05;
            options.keptShortSide = PhotoAspect::keptShortSide(
                    shape.width, shape.height, m.value(QStringLiteral("photo_aspect")).toString());
        }
        // Noise relative to signal at metered mid grey, after merging.
        const double effectiveFrames = 1.0 + (mergedFrames - 1) * (1.0 - mergeStats.rejection);
        const double midGrey = 0.18 / options.targetGain / nightLift;
        options.relativeNoise = std::sqrt(noise.meanVariance(midGrey) / effectiveFrames) / midGrey;
        options.blackNoise = std::sqrt(noise.meanVariance(0.0) / effectiveFrames);
        options.mergedNoise = noise;
        for (int k = 0; k < 4; ++k) {
            options.mergedNoise.scale[k] /= effectiveFrames;
            options.mergedNoise.offset[k] /= effectiveFrames;
        }
        // Highlights up to the camera's own rendering of the metered
        // exposure: the shading table's centre gain is the factor by which
        // the frame is darker than that (FinishOptions::highlightRoom).
        // Night mode too: a lit room came out darker and greyer than the
        // normal photo of it (mid tones 116 against 158 of 255), and with
        // this the two match; scenes that are dark with small lights, where
        // night mode's own lift decides, barely change.
        if (settings.exposureCorrection && options.shading) {
            double centre = 0;
            int greens = 0;
            for (int p = 0; p < 4; ++p) {
                if (phaseChannel(cfa, p) != 1) continue;
                centre += shading.gain(p, 0.5, 0.5);
                ++greens;
            }
            if (greens && centre > 0) options.highlightRoom = std::max(1.0, std::min(4.0, greens / centre));
        }
        // The cast is corrected only where the camera chose the white
        // balance: not with a preset or a colour temperature.
        const bool autoWhiteBalance = m.value(QStringLiteral("color_temperature_requested_kelvin")).toInt() == 0
                && m.value(QStringLiteral("requested_settings")).toObject()
                        .value(QStringLiteral("whiteBalance")).toInt() == 0;
        if (settings.castCorrection && autoWhiteBalance && !options.night && wb.size() == 4) {
            // Cool cast: where the camera's white balance is at its cool end
            // (red gain well above blue: the Jolla Phone 2 stops near 1.5)
            // in dim daylight: dusk, deep shade. In full daylight the white
            // balance is right and blue things are blue; darker than dusk
            // the light is lamps and screens, whose colour belongs to the
            // scene. Metered exposure as ISO x nanoseconds: overcast noon
            // about 1e9, dusk 2e10, a lit room at night from 5e10.
            const double metered = m.value(QStringLiteral("iso")).toDouble()
                    * m.value(QStringLiteral("exposure_time_ns")).toDouble() * std::max(0.05, settings.targetGain);
            auto ramp = [](double v, double from, double to) {
                return std::max(0.0, std::min(1.0, (v - from) / (to - from)));
            };
            const double blue = options.wbGains[3] > 0 ? options.wbGains[0] / options.wbGains[3] : 0.0;
            options.coolCast = 0.6 * ramp(blue, 1.38, 1.46) * ramp(std::log(std::max(metered, 1.0)), std::log(5e9), std::log(1.5e10))
                    * (1.0 - ramp(std::log(std::max(metered, 1.0)), std::log(3.5e10), std::log(6e10)));
        }
        FinishStats finishStats;
        const RgbImage rgb = finish(merged, options, &finishStats);
        Planes().phase.swap(merged.phase);
        QImage result(rgb.width, rgb.height, QImage::Format_RGB888);
        if (result.isNull()) throw std::runtime_error("Not enough memory for the rendered image");
        for (int y = 0; y < rgb.height; ++y)
            memcpy(result.scanLine(y), &rgb.rgb[std::size_t(y) * rgb.width * 3], std::size_t(rgb.width) * 3);
        const qint64 finishMs = timer.elapsed();
        *image = result;

        if (info) {
            QJsonObject p;
            p.insert(QStringLiteral("frames"), count);
            if (shakeKnown) {
                // Per frame as merged (the reference first), sensor pixels.
                QJsonArray blurs;
                for (double blur : shake) blurs.append(std::round(blur * 100) / 100);
                QJsonObject shaken;
                shaken.insert(QStringLiteral("blur_px"), blurs);
                shaken.insert(QStringLiteral("steadiest_px"), steadiest);
                shaken.insert(QStringLiteral("weighted_frames"), mergedFrames);
                p.insert(QStringLiteral("shake"), shaken);
            }
            if (exposureOutliers) p.insert(QStringLiteral("exposure_outliers"), exposureOutliers);
            if (damagedFrames) p.insert(QStringLiteral("damaged_frames"), damagedFrames);
            p.insert(QStringLiteral("reference_frame"), reference);
            p.insert(QStringLiteral("noise_model_source"), noiseSource);
            if (calibrationKnown && measuredLevel > 0)
                p.insert(QStringLiteral("noise_measured_to_calibrated"),
                         measured.meanVariance(measuredLevel) / calibrated.meanVariance(measuredLevel));
            QJsonArray scale, offset;
            for (int i = 0; i < 4; ++i) {
                scale.append(noise.scale[i]);
                offset.append(noise.offset[i]);
            }
            p.insert(QStringLiteral("noise_scale"), scale);
            p.insert(QStringLiteral("noise_offset"), offset);
            p.insert(QStringLiteral("hot_pixels"), hotPixels);
            p.insert(QStringLiteral("merge_rejection"), mergeStats.rejection);
            if (!alignmentSupport.empty()) {
                // Over the alternates: tiles with structure, tiles whose
                // offset the others' motion replaced (shares of all tiles),
                // the largest shift against the reference (plane pixels; -1
                // without a fit), how many frames count as steady, and the
                // frames the merge is worth in its typical tile.
                double structured = 0, replaced = 0, shift = -1;
                int steadyFrames = 0;
                const double tiles = alignments[0].offsets.size();
                for (std::size_t i = 0; i < alignmentSupport.size(); ++i) {
                    structured += alignmentSupport[i].structured / tiles;
                    replaced += alignmentSupport[i].replaced / tiles;
                    shift = std::max(shift, alignmentSupport[i].shift);
                    steadyFrames += steady[i] > 1.0f;
                }
                std::vector<float> tileFrames = mergeStats.tileFrames;
                QJsonObject a;
                a.insert(QStringLiteral("structured"), structured / alignmentSupport.size());
                a.insert(QStringLiteral("replaced"), replaced / alignmentSupport.size());
                a.insert(QStringLiteral("largest_shift"), shift);
                a.insert(QStringLiteral("steady_frames"), steadyFrames);
                if (!tileFrames.empty()) {
                    std::nth_element(tileFrames.begin(), tileFrames.begin() + tileFrames.size() / 2, tileFrames.end());
                    a.insert(QStringLiteral("typical_frames"), double(tileFrames[tileFrames.size() / 2]));
                }
                p.insert(QStringLiteral("alignment"), a);
            }
            p.insert(QStringLiteral("relative_noise"), options.relativeNoise);
            p.insert(QStringLiteral("denoise_severity"), severity);
            if (!learnedInfo.isEmpty()) p.insert(QStringLiteral("learned_denoise"), learnedInfo);
            p.insert(QStringLiteral("super_resolution"), detail.empty() ? 0.0 : detailStrength);
            p.insert(QStringLiteral("lens_sharpness"), options.lensSharpness != nullptr);
            if (zoom.active()) {
                QJsonObject z;
                z.insert(QStringLiteral("ratio"), zoomRatio);
                z.insert(QStringLiteral("crop"), QJsonArray{zoom.x, zoom.y, zoom.width, zoom.height});
                z.insert(QStringLiteral("scale"), zoom.scale);
                z.insert(QStringLiteral("learned_upscale"), options.upscaleFilters != nullptr);
                p.insert(QStringLiteral("zoom"), z);
            }
            p.insert(QStringLiteral("target_gain"), options.targetGain);
            p.insert(QStringLiteral("short_gain"), finishStats.shortGain);
            if (finishStats.faceLevel >= 0) p.insert(QStringLiteral("face_level"), finishStats.faceLevel);
            if (finishStats.faceBright >= 0) p.insert(QStringLiteral("face_bright"), finishStats.faceBright);
            if (finishStats.faceOutput >= 0) p.insert(QStringLiteral("face_output"), finishStats.faceOutput);
            if (options.blackPoint || options.whitePoint) {
                p.insert(QStringLiteral("tone_levels"), QJsonArray{finishStats.lowLevel, finishStats.highLevel});
                p.insert(QStringLiteral("black_point"), finishStats.blackPoint);
                p.insert(QStringLiteral("white_scale"), finishStats.whiteScale);
            }
            p.insert(QStringLiteral("long_gain"), finishStats.longGain);
            p.insert(QStringLiteral("key_level"), finishStats.keyLevel);
            p.insert(QStringLiteral("highlight_level"), finishStats.highlightLevel);
            p.insert(QStringLiteral("highlight_room"), options.highlightRoom);
            if (options.coolCast > 0) {
                QJsonObject cast;
                cast.insert(QStringLiteral("strength"), options.coolCast);
                cast.insert(QStringLiteral("red_gain"), finishStats.castRed);
                cast.insert(QStringLiteral("blue_gain"), finishStats.castBlue);
                cast.insert(QStringLiteral("neutral_share"), finishStats.castNeutralShare);
                cast.insert(QStringLiteral("cluster_share"), finishStats.castClusterShare);
                cast.insert(QStringLiteral("cool"), finishStats.castCool);
                p.insert(QStringLiteral("cool_cast"), cast);
            }
            if (options.night) {
                p.insert(QStringLiteral("key_snr"), finishStats.keySnr);
                p.insert(QStringLiteral("night_lift_cap"), finishStats.nightLiftCap);
            }
            p.insert(QStringLiteral("lens_shading"), shadingSource.isEmpty() ? QJsonValue(false) : QJsonValue(shadingSource));
            QJsonObject timing;
            timing.insert(QStringLiteral("load"), double(loadMs));
            timing.insert(QStringLiteral("hot_pixels"), double(hotPixelMs));
            timing.insert(QStringLiteral("align"), double(alignMs));
            timing.insert(QStringLiteral("merge"), double(mergeMs));
            timing.insert(QStringLiteral("super_resolution"), double(superResolutionMs));
            timing.insert(QStringLiteral("finish"), double(finishMs));
            QJsonArray stages;
            for (double ms : finishStats.stageMs) stages.append(std::round(ms));
            timing.insert(QStringLiteral("finish_stages"), stages);
            p.insert(QStringLiteral("timing_ms"), timing);
            p.insert(QStringLiteral("threads"), int(std::thread::hardware_concurrency()));
            *info = p;
        }
        qDebug() << "rawpipeline frames" << count << "outliers" << exposureOutliers << "damaged" << damagedFrames << "reference" << reference << "noise" << noiseSource
                 << "rejection" << mergeStats.rejection << "gains" << finishStats.shortGain << finishStats.longGain
                 << "ms load" << loadMs << "align" << alignMs << "merge" << mergeMs << "finish" << finishMs;
        return true;
    } catch (const std::bad_alloc &) {
        *error = QStringLiteral("Not enough memory for RAW processing");
        return false;
    } catch (const std::exception &e) {
        *error = QString::fromUtf8(e.what());
        return false;
    }
}

// Centre crop to the photo's shape (PhotoAspect: "16:9", or the "Full"
// viewfinder's own such as "20:9"; "4:3" is the sensor's own), before
// rotation, so portrait photos become 9:16.
void cropToAspect(QImage *image, const QString &aspect)
{
    if (image->isNull()) return;
    const QRect kept = PhotoAspect::pixelRect(image->size(), aspect);
    if (kept.size() != image->size()) *image = image->copy(kept);
}

} // namespace

QString rawFramesDamagedError(const QString &detail)
{
    return QStringLiteral("RAW frames from this camera are damaged (%1)").arg(detail);
}

bool isRawFramesDamagedError(const QString &error)
{
    return error.startsWith(QLatin1String("RAW frames from this camera are damaged"));
}

bool renderImage(const QStringList &metadataPaths, const RenderSettings &settings, QImage *image,
                 QJsonObject *info, QString *error)
{
    if (!renderFullFrame(metadataPaths, settings, image, info, error)) return false;
    const QJsonObject first = readMetadata(metadataPaths.first());
    // The lens distortion corrected on the whole rendered frame, before the
    // crop to the photo's shape (as the viewfinder shows it): the render is
    // the frame's centre 1/zoom when zoomed (the zoom's crop, in frame
    // pixels, is in the pipeline details).
    {
        QRectF crop;
        const QJsonArray zoomCrop = info ? info->value(QStringLiteral("zoom")).toObject()
                                                   .value(QStringLiteral("crop")).toArray()
                                         : QJsonArray();
        if (zoomCrop.size() == 4)
            crop = QRectF(zoomCrop.at(0).toDouble(), zoomCrop.at(1).toDouble(), zoomCrop.at(2).toDouble(),
                          zoomCrop.at(3).toDouble());
        const QSize frameSize(first.value(QStringLiteral("width")).toInt(), first.value(QStringLiteral("height")).toInt());
        QJsonObject lens;
        LensCorrection::correctCapture(image, first, settings.lensProfileDirs, settings.deviceModel,
                                       frameSize, crop, &lens);
        if (info && !lens.isEmpty()) info->insert(QLatin1String(LensCorrection::SidecarKey), lens);
    }
    const QString aspect = first.value(QStringLiteral("photo_aspect")).toString();
    cropToAspect(image, aspect);
    if (info) {
        if (!aspect.isEmpty()) info->insert(QStringLiteral("photo_aspect"), aspect);
        if (readMetadata(metadataPaths.first()).value(QStringLiteral("night_mode")).toBool())
            info->insert(QStringLiteral("night_mode"), true);
    }
    return true;
}

bool renderBurst(const QString &target, const QStringList &metadataPaths, int quality,
                 const RenderSettings &settings, QString *error)
{
    QFile first(metadataPaths.value(0));
    if (!first.open(QIODevice::ReadOnly)) {
        *error = QStringLiteral("Cannot read burst metadata");
        return false;
    }
    QJsonObject m = QJsonDocument::fromJson(first.readAll()).object();
    QImage image;
    QJsonObject info;
    if (!renderImage(metadataPaths, settings, &image, &info, error)) return false;
    const int rotation = m.value(QStringLiteral("bracket_rotation")).toInt();
    if (rotation) image = image.transformed(QTransform().rotate(rotation));
    // A selfie kept as the viewfinder showed it.
    if (m.value(QStringLiteral("bracket_mirror")).toBool()) image = image.mirrored(true, false);
    ImageAdjustments::apply(&image, 1.0, m.value(QStringLiteral("color_temperature_requested_kelvin")).toInt(),
                            m.value(QStringLiteral("color_tint_requested")).toInt());

    QJsonArray frames;
    for (const QString &path : metadataPaths) {
        QFile file(path);
        if (!file.open(QIODevice::ReadOnly)) continue;
        QJsonObject frame = QJsonDocument::fromJson(file.readAll()).object();
        frame.remove(QStringLiteral("raw_path"));
        frame.remove(QStringLiteral("_original_exif"));
        frames.append(frame);
    }
    m.remove(QStringLiteral("raw_path"));
    m.remove(QStringLiteral("_original_exif"));
    m.insert(QStringLiteral("burst_merged"), true);
    m.insert(QStringLiteral("bracket_count"), metadataPaths.size());
    m.insert(QStringLiteral("bracket_frames"), frames);
    m.insert(QStringLiteral("merge_algorithm"), QStringLiteral("tile_align_wiener_merge_exposure_fusion"));
    m.insert(QStringLiteral("raw_pipeline"), info);
    m.insert(QStringLiteral("width"), image.width());
    m.insert(QStringLiteral("height"), image.height());
    m.insert(QStringLiteral("pixels_rotated"), true);
    m.insert(QStringLiteral("render_engine"), QStringLiteral("rawpipeline_burst"));

    QDir().mkpath(QFileInfo(target).absolutePath());
    QSaveFile output(target);
    QImageWriter writer(&output, "JPG");
    writer.setQuality(quality);
    writer.setProgressiveScanWrite(m.value(QStringLiteral("progressive_jpeg")).toBool());
    if (!output.open(QIODevice::WriteOnly) || !writer.write(image) || !output.commit()) {
        *error = QStringLiteral("Cannot save merged burst JPEG");
        return false;
    }
    const QFileInfo targetInfo(target);
    QSaveFile sidecar(targetInfo.absolutePath() + QLatin1Char('/') + targetInfo.completeBaseName()
                      + QStringLiteral(".json"));
    const QByteArray json = QJsonDocument(m).toJson();
    if (!sidecar.open(QIODevice::WriteOnly) || sidecar.write(json) != json.size() || !sidecar.commit()) {
        QFile::remove(target);
        *error = QStringLiteral("Cannot save merged burst metadata");
        return false;
    }
    return true;
}

}
