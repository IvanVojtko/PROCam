// SPDX-FileCopyrightText: 2026 ProCam Contributors
// SPDX-License-Identifier: BSD-3-Clause
#include "panoramastitcher.h"

#include "exifutils.h"
#include "gyrotrace.h"
#include "lenscorrection.h"
#include "panoramastitch.h"
#include "panoramastore.h"
#include "photostage.h"

#include <QDebug>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QImageReader>
#include <QImageWriter>
#include <QJsonArray>
#include <QJsonDocument>
#include <QSaveFile>
#include <QtConcurrent>

#include <algorithm>
#include <cmath>

namespace {

using PanoramaStore::sidecarPath;

QJsonObject readJson(const QString &path)
{
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? QJsonDocument::fromJson(file.readAll()).object() : QJsonObject();
}

// The size a reader delivers once it has turned the picture upright.
QSize uprightSize(QImageReader &reader)
{
    const QSize size = reader.size();
    return reader.transformation() & QImageIOHandler::TransformationRotate90 ? size.transposed() : size;
}

double radians(const QVariant &degrees)
{
    return degrees.toDouble() * M_PI / 180.0;
}

}

PanoramaStitcher::PanoramaStitcher(QObject *parent)
    : QObject(parent)
{
    connect(&m_watcher, &QFutureWatcher<Outcome>::finished, this, [this] {
        const Outcome outcome = m_watcher.result();
        m_running = false;
        m_progress = 0;
        unlockSession(m_runningSession);
        m_runningSession.clear();
        emit progressChanged();
        emit pendingChanged();
        emit stitched(outcome.path, outcome.error, outcome.rescued);
        startNext();
    });
}

PanoramaStitcher::~PanoramaStitcher()
{
    // The worker reports progress to this object.
    m_watcher.waitForFinished();
    // Panoramas still queued stay recorded, for the next start.
    for (int handle : m_locks) PanoramaStore::unlock(handle);
}

QString PanoramaStitcher::createSession(const QString &photoDirectory)
{
    const QString path = PanoramaStore::create(photoDirectory);
    if (!path.isEmpty()) m_locks.insert(path, PanoramaStore::lock(path));
    return path;
}

void PanoramaStitcher::unlockSession(const QString &sessionDirectory)
{
    if (m_locks.contains(sessionDirectory)) PanoramaStore::unlock(m_locks.take(sessionDirectory));
}

void PanoramaStitcher::discardSession(const QString &sessionDirectory)
{
    PanoramaStore::remove(sessionDirectory);
    unlockSession(sessionDirectory);
}

bool PanoramaStitcher::recordSession(const QString &sessionDirectory, const QVariantList &frames,
                                     qreal fallbackFieldOfView)
{
    PanoramaStore::Record record;
    record.frames = frames;
    record.fieldOfView = fallbackFieldOfView;
    return PanoramaStore::write(sessionDirectory, record);
}

void PanoramaStitcher::recoverSessions(const QString &photoDirectory, int jpegQuality, bool keepFrames)
{
    for (const QString &session : PanoramaStore::sessions(photoDirectory)) {
        const int handle = PanoramaStore::lock(session);
        if (handle < 0) continue; // in use
        const PanoramaStore::Plan plan = PanoramaStore::plan(session);
        const PanoramaStore::Record &record = plan.record;
        Job job;
        job.frames = record.frames;
        job.sessionDirectory = session;
        job.fallbackFieldOfView = record.fieldOfView;
        // Not complete yet when it was left: as the settings are now.
        const bool queued = !record.target.isEmpty();
        job.targetPath = queued ? record.target : PanoramaStore::targetFor(session, QStringLiteral("_pano"));
        job.jpegQuality = queued && record.jpegQuality > 0 ? record.jpegQuality : jpegQuality;
        job.keepFrames = queued ? record.keepFrames : keepFrames;
        job.attempts = record.attempts;
        switch (plan.action) {
        case PanoramaStore::Plan::Skip:
            break;
        case PanoramaStore::Plan::Remove:
            PanoramaStore::remove(session);
            break;
        case PanoramaStore::Plan::Forget:
            PanoramaStore::forget(session);
            break;
        case PanoramaStore::Plan::Photos: {
            QStringList photos;
            if (job.frames.size() == 1) {
                const QString path = keepPhoto(job.frames.first().toMap().value(QStringLiteral("path")).toString(),
                                               PanoramaStore::targetFor(session, QString()));
                if (!path.isEmpty()) photos.append(path);
            } else {
                photos = rescue(job);
            }
            // Only once every photo is out of it.
            if (photos.size() == job.frames.size()) PanoramaStore::remove(session);
            qWarning() << "Panorama: recovered" << photos.size() << "photos of" << session;
            if (!photos.isEmpty()) emit recovered(photos);
            break;
        }
        case PanoramaStore::Plan::Stitch:
            qWarning() << "Panorama: finishing" << session << "with" << job.frames.size() << "photos";
            m_locks.insert(session, handle);
            enqueue(job);
            continue; // stays locked
        }
        PanoramaStore::unlock(handle);
    }
}

bool PanoramaStitcher::stitch(const QVariantList &frames, const QString &sessionDirectory,
                              const QString &targetPath, int jpegQuality, qreal fallbackFieldOfView,
                              bool keepFrames)
{
    if (frames.size() < 2 || targetPath.isEmpty()) return false;
    Job job;
    job.frames = frames;
    job.sessionDirectory = sessionDirectory;
    job.targetPath = targetPath;
    job.jpegQuality = jpegQuality;
    job.fallbackFieldOfView = fallbackFieldOfView;
    job.keepFrames = keepFrames;
    enqueue(job);
    return true;
}

bool PanoramaStitcher::record(const Job &job)
{
    PanoramaStore::Record record;
    record.frames = job.frames;
    record.fieldOfView = job.fallbackFieldOfView;
    record.target = job.targetPath;
    record.jpegQuality = job.jpegQuality;
    record.keepFrames = job.keepFrames;
    record.attempts = job.attempts;
    return PanoramaStore::write(job.sessionDirectory, record);
}

void PanoramaStitcher::enqueue(const Job &job)
{
    record(job);
    m_queue.append(job);
    emit pendingChanged();
    startNext();
}

void PanoramaStitcher::startNext()
{
    if (m_running || m_queue.isEmpty()) return;
    Job job = m_queue.takeFirst();
    m_running = true;
    m_runningSession = job.sessionDirectory;
    ++job.attempts;
    record(job);
    m_watcher.setFuture(QtConcurrent::run(&PanoramaStitcher::run, job, this));
}

void PanoramaStitcher::setProgress(qreal progress)
{
    if (!m_running || qFuzzyCompare(progress + 1, m_progress + 1)) return;
    m_progress = progress;
    emit progressChanged();
}

bool PanoramaStitcher::movePhoto(const QString &from, const QString &to)
{
    if (QFileInfo::exists(to) || !QFile::rename(from, to)) return false;
    const QString json = sidecarPath(from);
    if (QFileInfo::exists(json)) QFile::rename(json, sidecarPath(to));
    return true;
}

QString PanoramaStitcher::keepPhoto(const QString &framePath, const QString &targetPath)
{
    return movePhoto(framePath, targetPath) ? targetPath : QString();
}

QVariantMap PanoramaStitcher::photoExposure(const QString &framePath) const
{
    const QJsonObject sidecar = readJson(sidecarPath(framePath));
    const double iso = sidecar.value(QStringLiteral("iso")).toDouble();
    const double time = sidecar.value(QStringLiteral("exposure_time_ns")).toDouble();
    QVariantMap result;
    if (iso > 0 && time > 0) {
        result.insert(QStringLiteral("iso"), iso);
        result.insert(QStringLiteral("timeNs"), time);
    }
    return result;
}

double PanoramaStitcher::exposureStamp(double sensorTimestampNs, double exposureNs, double readingUs,
                                       qint64 bootNowNs, qint64 monoNowNs)
{
    // Both on CLOCK_BOOTTIME (each may be on CLOCK_MONOTONIC instead), at
    // most a minute back: the photo is saved seconds after it was exposed.
    const qint64 maxAgeNs = 60000000000LL;
    const qint64 frame = GyroTrace::boottimeFromStamp(qint64(sensorTimestampNs), bootNowNs, monoNowNs, maxAgeNs);
    const qint64 reading = GyroTrace::boottimeFromStamp(qint64(readingUs * 1000.0), bootNowNs, monoNowNs, maxAgeNs);
    if (frame < 0 || reading < 0) return 0;
    // The stamp is where the exposure starts.
    const double middle = double(frame - reading) + std::max(0.0, exposureNs) / 2.0;
    return readingUs + middle / 1000.0;
}

double PanoramaStitcher::exposureStamp(const QString &framePath, double readingUs) const
{
    const QJsonObject sidecar = readJson(sidecarPath(framePath));
    const double stamp = sidecar.value(QStringLiteral("sensor_timestamp_ns")).toDouble();
    if (!(stamp > 0) || !(readingUs > 0)) return 0;
    return exposureStamp(stamp, sidecar.value(QStringLiteral("exposure_time_ns")).toDouble(), readingUs,
                         GyroTrace::clockNs(CLOCK_BOOTTIME), GyroTrace::clockNs(CLOCK_MONOTONIC));
}

// Nothing is lost when the stitch fails: the photos become photos of their
// own, named after the panorama, from left to right.
QStringList PanoramaStitcher::rescue(const Job &job)
{
    QStringList rescued;
    QList<QPair<int, QString>> frames;
    for (const QVariant &value : job.frames) {
        const QVariantMap map = value.toMap();
        frames.append({map.value(QStringLiteral("index")).toInt(), map.value(QStringLiteral("path")).toString()});
    }
    std::sort(frames.begin(), frames.end(), [](const QPair<int, QString> &a, const QPair<int, QString> &b) {
        return a.first < b.first;
    });
    const QFileInfo target(job.targetPath);
    int number = 1;
    for (const auto &frame : frames) {
        QString path;
        do {
            path = target.absolutePath() + QLatin1Char('/') + target.completeBaseName()
                    + QStringLiteral("_%1.").arg(number++) + target.suffix();
        } while (QFileInfo::exists(path));
        if (QFileInfo::exists(frame.second) && movePhoto(frame.second, path)) rescued.append(path);
    }
    return rescued;
}

PanoramaStitcher::Outcome PanoramaStitcher::failed(const Job &job, const QString &error)
{
    Outcome outcome;
    outcome.error = error;
    outcome.rescued = rescue(job);
    if (job.keepFrames) PanoramaStore::forget(job.sessionDirectory);
    else PanoramaStore::remove(job.sessionDirectory);
    qWarning() << "Panorama:" << error << "- saved" << outcome.rescued.size() << "photos instead";
    return outcome;
}

double PanoramaStitcher::focalFromSidecar(const QJsonObject &sidecar, const QSize &size)
{
    if (size.isEmpty()) return 0;
    QString cameraId = sidecar.value(QStringLiteral("camera_id")).toVariant().toString();
    if (cameraId.isEmpty())
        cameraId = sidecar.value(QStringLiteral("capture_path")).toObject().value(QStringLiteral("camera_id")).toString();
    const QString model = sidecar.value(QStringLiteral("model")).toString();
    ld_model_t lens;
    if (cameraId.isEmpty() || !LensCorrection::loadProfile(LensCorrection::profileDirs(), model, cameraId, &lens))
        return 0;
    const QJsonArray active = sidecar.value(QStringLiteral("active_array")).toArray();
    ld_bind(&lens, active.size() == 4 ? active.at(2).toInt() : 0, active.size() == 4 ? active.at(3).toInt() : 0);
    // The sensor's frame is the photo before it was turned upright.
    const bool sensorWide = lens.aw >= lens.ah;
    const QSize sensor = (size.width() >= size.height()) == sensorWide ? size : size.transposed();
    double field[4];
    LensCorrection::frameField(lens.aw, lens.ah, sensor, QRectF(), field);
    // A zoomed photo shows the middle of the field, enlarged.
    const double zoom = std::max(1.0, sidecar.value(QStringLiteral("zoom_ratio")).toDouble(1.0));
    const QJsonValue correction = sidecar.value(QLatin1String(LensCorrection::SidecarKey));
    const bool corrected = correction.isBool() ? correction.toBool()
                                               : correction.toObject().value(QStringLiteral("applied")).toBool();
    if (corrected) {
        ld_view_t view;
        if (ld_view_init(&view, &lens, sensor.width(), sensor.height(), field) == 0)
            return view.fo * sensor.width() / field[2] * zoom;
    }
    return lens.fx * sensor.width() / field[2] * zoom;
}

PanoramaStitcher::Outcome PanoramaStitcher::run(const Job &job, PanoramaStitcher *progressTarget)
{
    QElapsedTimer timer;
    timer.start();
    Outcome outcome;
    std::vector<PanoramaStitch::Frame> frames;
    QStringList paths;
    QString referencePath;
    QJsonObject referenceSidecar;
    QJsonArray frameReports;
    for (const QVariant &value : job.frames) {
        const QVariantMap map = value.toMap();
        const QString path = map.value(QStringLiteral("path")).toString();
        QImageReader reader(path);
        reader.setAutoTransform(true);
        PanoramaStitch::Frame frame;
        frame.size = uprightSize(reader);
        if (frame.size.isEmpty())
            return failed(job, QStringLiteral("A panorama photo is missing: %1").arg(QFileInfo(path).fileName()));
        const QJsonObject sidecar = readJson(sidecarPath(path));
        frame.focalPx = focalFromSidecar(sidecar, frame.size);
        const bool fromProfile = frame.focalPx > 0;
        if (!fromProfile) {
            // From the angle the long side spans (about 65 degrees for a
            // phone's main camera when not known).
            const double fov = job.fallbackFieldOfView > 10 && job.fallbackFieldOfView < 170
                    ? job.fallbackFieldOfView : 65.0;
            frame.focalPx = 0.5 * std::max(frame.size.width(), frame.size.height()) / std::tan(fov * M_PI / 360.0);
        }
        frame.index = map.value(QStringLiteral("index")).toInt();
        frame.pose.yaw = radians(map.value(QStringLiteral("yaw")));
        frame.pose.pitch = radians(map.value(QStringLiteral("pitch")));
        frame.pose.roll = radians(map.value(QStringLiteral("roll")));
        if (referencePath.isEmpty() || frame.index == 0) {
            referencePath = path;
            referenceSidecar = sidecar;
        }
        QJsonObject report;
        report.insert(QStringLiteral("file"), QFileInfo(path).fileName());
        report.insert(QStringLiteral("index"), frame.index);
        report.insert(QStringLiteral("sensor_yaw"), map.value(QStringLiteral("yaw")).toDouble());
        report.insert(QStringLiteral("sensor_pitch"), map.value(QStringLiteral("pitch")).toDouble());
        report.insert(QStringLiteral("sensor_roll"), map.value(QStringLiteral("roll")).toDouble());
        report.insert(QStringLiteral("focal_px"), frame.focalPx);
        report.insert(QStringLiteral("focal_from_profile"), fromProfile);
        frameReports.append(report);
        frames.push_back(frame);
        paths.append(path);
    }

    PanoramaStitch::Loader loader = [&paths](int i, const QSize &size) {
        QImageReader reader(paths.at(i));
        reader.setAutoTransform(true);
        const QSize full = uprightSize(reader);
        if (size != full) {
            // Scaled while decoding (before the reader turns it upright).
            reader.setScaledSize(reader.transformation() & QImageIOHandler::TransformationRotate90 ? size.transposed()
                                                                                                : size);
        }
        QImage image = reader.read();
        if (!image.isNull() && image.size() != size)
            image = image.scaled(size, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
        return image;
    };
    double lastProgress = -1;
    const PanoramaStitch::Result result = PanoramaStitch::stitch(
                frames, loader, PanoramaStitch::Options(), [&](double progress) {
        if (progress - lastProgress < 0.02 && progress < 1.0) return;
        lastProgress = progress;
        QMetaObject::invokeMethod(progressTarget, "setProgress", Qt::QueuedConnection, Q_ARG(qreal, progress));
    });
    if (!result.error.isEmpty())
        return failed(job, result.error);

    const QString staged = PhotoStage::stagedPath(job.targetPath);
    QImageWriter writer(staged, "jpeg");
    writer.setQuality(job.jpegQuality);
    writer.setOptimizedWrite(true);
    if (!writer.write(result.image)) {
        PhotoStage::discard(staged);
        return failed(job, QStringLiteral("Could not save the panorama: %1").arg(writer.errorString()));
    }
    // The first photo's EXIF (time, place, camera), for the panorama's
    // size and upright.
    QString exifError;
    if (!referencePath.isEmpty()
            && !ExifUtils::copyUprightJpegExif(referencePath, staged, result.image.size(), &exifError))
        qWarning() << "Panorama: no EXIF:" << exifError;
    QString publishError;
    if (!PhotoStage::publish(staged, job.targetPath, &publishError)) {
        PhotoStage::discard(staged);
        return failed(job, publishError);
    }

    // Its photo info: the first photo's, with how the panorama was made.
    QJsonObject info = referenceSidecar;
    info.insert(QStringLiteral("width"), result.image.width());
    info.insert(QStringLiteral("height"), result.image.height());
    QJsonObject panorama;
    for (size_t i = 0; i < result.poses.size() && int(i) < frameReports.size(); ++i) {
        QJsonObject report = frameReports.at(int(i)).toObject();
        report.insert(QStringLiteral("yaw"), result.poses[i].yaw * 180.0 / M_PI);
        report.insert(QStringLiteral("pitch"), result.poses[i].pitch * 180.0 / M_PI);
        report.insert(QStringLiteral("roll"), result.poses[i].roll * 180.0 / M_PI);
        report.insert(QStringLiteral("gains"), QJsonArray{result.gains[i][0], result.gains[i][1], result.gains[i][2]});
        frameReports.replace(int(i), report);
    }
    panorama.insert(QStringLiteral("frames"), frameReports);
    QJsonArray pairs;
    for (const PanoramaStitch::PairReport &pair : result.pairs) {
        QJsonObject p;
        p.insert(QStringLiteral("left"), pair.left);
        p.insert(QStringLiteral("right"), pair.right);
        p.insert(QStringLiteral("correlation"), pair.correlation);
        p.insert(QStringLiteral("matched"), pair.matched);
        p.insert(QStringLiteral("shift_yaw"), pair.shiftYaw * 180.0 / M_PI);
        p.insert(QStringLiteral("shift_pitch"), pair.shiftPitch * 180.0 / M_PI);
        p.insert(QStringLiteral("shift_roll"), pair.shiftRoll * 180.0 / M_PI);
        pairs.append(p);
    }
    panorama.insert(QStringLiteral("pairs"), pairs);
    panorama.insert(QStringLiteral("projection"), QStringLiteral("spherical"));
    panorama.insert(QStringLiteral("field_of_view"), result.fieldOfViewDegrees);
    panorama.insert(QStringLiteral("output_scale"), result.outputScale);
    panorama.insert(QStringLiteral("canvas"), QJsonArray{result.canvas.width(), result.canvas.height()});
    panorama.insert(QStringLiteral("crop"), QJsonArray{result.crop.x(), result.crop.y(), result.crop.width(),
                                                       result.crop.height()});
    panorama.insert(QStringLiteral("stretch_up"), result.stretchUp);
    panorama.insert(QStringLiteral("stretch_down"), result.stretchDown);
    panorama.insert(QStringLiteral("stitch_ms"), double(result.ms));
    panorama.insert(QStringLiteral("total_ms"), double(timer.elapsed()));
    info.insert(QStringLiteral("panorama"), panorama);
    QSaveFile json(sidecarPath(job.targetPath));
    if (json.open(QIODevice::WriteOnly)) {
        json.write(QJsonDocument(info).toJson(QJsonDocument::Indented));
        json.commit();
    }
    if (job.keepFrames) PanoramaStore::forget(job.sessionDirectory);
    else PanoramaStore::remove(job.sessionDirectory);
    qDebug() << "Panorama:" << job.targetPath << result.image.size() << "from" << frames.size() << "photos in"
             << timer.elapsed() << "ms";
    outcome.path = job.targetPath;
    return outcome;
}
