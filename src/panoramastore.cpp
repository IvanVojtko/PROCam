// SPDX-FileCopyrightText: 2026 ProCam Contributors
// SPDX-License-Identifier: BSD-3-Clause
#include "panoramastore.h"
#include "capturenames.h"

#include <QDateTime>
#include <QDebug>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocale>
#include <QRegularExpression>
#include <QSaveFile>

#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

namespace PanoramaStore {

namespace {

// Hidden, so the gallery and media scanners skip them, and named so that
// remove() never removes anything else.
const QLatin1String Prefix(".panorama-");
const QLatin1String RecordName("session.json");
// A stitch that ended ProCam twice (out of memory) is not tried again.
const int MaxAttempts = 2;

QString recordPath(const QString &session)
{
    return session + QLatin1Char('/') + RecordName;
}

}

bool isSession(const QString &path)
{
    const QFileInfo info(path);
    return !path.isEmpty() && info.isDir() && info.fileName().startsWith(Prefix);
}

QString sidecarPath(const QString &photoPath)
{
    const QFileInfo info(photoPath);
    return info.absolutePath() + QLatin1Char('/') + info.completeBaseName() + QLatin1String(".json");
}

QString create(const QString &photoDirectory)
{
    if (photoDirectory.isEmpty()) return QString();
    const QString stamp = QLocale::c().toString(QDateTime::currentDateTime(), QStringLiteral("yyyyMMdd_HHmmss_zzz"));
    const QString path = QDir(photoDirectory).filePath(Prefix + stamp);
    if (!QDir().mkpath(path) || !QFileInfo(path).isWritable()) {
        qWarning() << "Panorama: cannot create the session folder" << path;
        return QString();
    }
    return path;
}

QStringList sessions(const QString &photoDirectory)
{
    QStringList result;
    if (photoDirectory.isEmpty()) return result;
    const QDir directory(photoDirectory);
    const QStringList names = directory.entryList({Prefix + QLatin1Char('*')},
                                                  QDir::Dirs | QDir::Hidden | QDir::NoSymLinks, QDir::Name);
    for (const QString &name : names) result.append(directory.filePath(name));
    return result;
}

bool write(const QString &session, const Record &record)
{
    if (!isSession(session)) return false;
    QJsonArray frames;
    for (const QVariant &value : record.frames) {
        const QVariantMap map = value.toMap();
        const QString path = map.value(QStringLiteral("path")).toString();
        QJsonObject frame;
        frame.insert(QStringLiteral("file"), path.isEmpty() ? map.value(QStringLiteral("file")).toString()
                                                             : QFileInfo(path).fileName());
        frame.insert(QStringLiteral("index"), map.value(QStringLiteral("index")).toInt());
        for (const QString &angle : {QStringLiteral("yaw"), QStringLiteral("pitch"), QStringLiteral("roll")})
            frame.insert(angle, map.value(angle).toDouble());
        frames.append(frame);
    }
    QJsonObject object;
    object.insert(QStringLiteral("frames"), frames);
    object.insert(QStringLiteral("field_of_view"), record.fieldOfView);
    // By name: the folder may be found under another mount point.
    object.insert(QStringLiteral("target"), record.target.isEmpty() ? QString() : QFileInfo(record.target).fileName());
    object.insert(QStringLiteral("jpeg_quality"), record.jpegQuality);
    object.insert(QStringLiteral("keep_frames"), record.keepFrames);
    object.insert(QStringLiteral("attempts"), record.attempts);
    QSaveFile file(recordPath(session));
    if (!file.open(QIODevice::WriteOnly)) {
        qWarning() << "Panorama: cannot write" << file.fileName() << file.errorString();
        return false;
    }
    file.write(QJsonDocument(object).toJson());
    return file.commit();
}

bool read(const QString &session, Record *record)
{
    QFile file(recordPath(session));
    if (!isSession(session) || !file.open(QIODevice::ReadOnly)) return false;
    const QJsonObject object = QJsonDocument::fromJson(file.readAll()).object();
    if (!object.value(QStringLiteral("frames")).isArray()) return false;
    Record result;
    for (const QJsonValue &value : object.value(QStringLiteral("frames")).toArray()) {
        QVariantMap map = value.toObject().toVariantMap();
        // The bare name only: never a file outside the folder.
        const QString name = QFileInfo(map.value(QStringLiteral("file")).toString()).fileName();
        if (name.isEmpty()) continue;
        map.insert(QStringLiteral("path"), QDir(session).filePath(name));
        result.frames.append(map);
    }
    result.fieldOfView = object.value(QStringLiteral("field_of_view")).toDouble();
    const QString target = QFileInfo(object.value(QStringLiteral("target")).toString()).fileName();
    if (!target.isEmpty()) result.target = QFileInfo(session).absolutePath() + QLatin1Char('/') + target;
    result.jpegQuality = object.value(QStringLiteral("jpeg_quality")).toInt();
    result.keepFrames = object.value(QStringLiteral("keep_frames")).toBool();
    result.attempts = object.value(QStringLiteral("attempts")).toInt();
    *record = result;
    return true;
}

void forget(const QString &session)
{
    if (isSession(session)) QFile::remove(recordPath(session));
}

void remove(const QString &session)
{
    if (!isSession(session)) return;
    const QDir directory(session);
    const QFileInfoList entries = directory.entryInfoList(QDir::AllEntries | QDir::Hidden | QDir::System
                                                          | QDir::NoDotAndDotDot);
    for (const QFileInfo &entry : entries) {
        if (entry.fileName() == RecordName) continue;
        if (entry.isDir() && !entry.isSymLink()) QDir(entry.filePath()).removeRecursively();
        else QFile::remove(entry.filePath());
    }
    QDir(session).removeRecursively();
}

int lock(const QString &session)
{
    if (!isSession(session)) return -1;
    const int handle = ::open(QFile::encodeName(session).constData(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (handle < 0) return -1;
    if (::flock(handle, LOCK_EX | LOCK_NB) != 0) {
        ::close(handle);
        return -1;
    }
    return handle;
}

void unlock(int handle)
{
    if (handle >= 0) ::close(handle);
}

Plan plan(const QString &session)
{
    Plan result;
    if (!isSession(session)) return result;
    if (!QFileInfo::exists(recordPath(session))) {
        // Kept on purpose, or made and never used.
        const bool empty = QDir(session).entryList(QDir::AllEntries | QDir::Hidden | QDir::System
                                                   | QDir::NoDotAndDotDot).isEmpty();
        if (empty) result.action = Plan::Remove;
        return result;
    }
    // Written whole or not at all: a record that cannot be read is left
    // alone rather than the photos with it removed.
    if (!read(session, &result.record)) return result;
    QVariantList frames;
    for (const QVariant &frame : result.record.frames) {
        if (QFileInfo(frame.toMap().value(QStringLiteral("path")).toString()).size() > 0) frames.append(frame);
    }
    result.record.frames = frames;
    const bool saved = !result.record.target.isEmpty() && QFileInfo::exists(result.record.target);
    if (saved && result.record.keepFrames) result.action = Plan::Forget;
    else if (frames.isEmpty() || saved) result.action = Plan::Remove;
    else if (frames.size() < 2 || result.record.attempts >= MaxAttempts) result.action = Plan::Photos;
    else result.action = Plan::Stitch;
    return result;
}

QString targetFor(const QString &session, const QString &suffix)
{
    const QFileInfo info(session);
    QString stamp = info.fileName().mid(QString(Prefix).size(), 15);
    if (!QRegularExpression(QStringLiteral("\\A\\d{8}_\\d{6}\\z")).match(stamp).hasMatch())
        stamp = QLocale::c().toString(QDateTime::currentDateTime(), QStringLiteral("yyyyMMdd_HHmmss"));
    // Named as other photos are (CaptureNames), of whose files none may have
    // the name.
    const QString folder = info.absolutePath();
    QString name = stamp + suffix;
    for (int number = 1; CaptureNames::taken(folder, name); ++number)
        name = stamp + QStringLiteral("_%1").arg(number, 3, 10, QLatin1Char('0')) + suffix;
    return folder + QLatin1Char('/') + name + QStringLiteral(".jpg");
}

}
