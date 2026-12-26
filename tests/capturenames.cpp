// SPDX-FileCopyrightText: 2026 ProCam Contributors
// SPDX-License-Identifier: BSD-3-Clause
#include "../src/capturenames.h"
#undef NDEBUG
#include <cassert>

#include <QTemporaryDir>

static QByteArray content(const QString &path)
{
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
}

static void write(const QString &path, const QByteArray &bytes = "x")
{
    QFile file(path);
    assert(file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size());
}

int main()
{
    const QString stem = QStringLiteral("20261224_120000");
    {
        QTemporaryDir dir;
        const QString folder = dir.path(), base = folder + QLatin1Char('/') + stem;
        CaptureNames names;
        // Two photos in a second, neither of them saved yet.
        assert(names.reserve(folder, stem, "jpg") == base + ".jpg");
        assert(names.reserve(folder, stem, "jpg") == base + "_001.jpg");
        // A video into the same folder, and the folder spelled differently.
        assert(names.reserve(folder, stem, "mp4", ".recording") == folder + "/.recording/" + stem + "_002.mp4");
        assert(names.reserve(folder + "/", stem, "jpg").endsWith("/" + stem + "_003.jpg"));
        // Another folder or second has its own names.
        QTemporaryDir other;
        assert(names.reserve(other.path(), stem, "jpg") == other.path() + "/" + stem + ".jpg");
        assert(names.reserve(folder, "20261224_120001", "jpg") == folder + "/20261224_120001.jpg");
    }
    // A name is taken by any file that goes with a photo, also a half-made one.
    for (const char *file : {"%1.jpg", "%1.heic", "%1.dng", "%1.raw16", "%1.raw10", "%1.yuv", "%1.json",
                             "%1.mp4", ".%1.part.jpg"}) {
        QTemporaryDir dir;
        write(dir.path() + "/" + QString::fromLatin1(file).arg(stem));
        assert(CaptureNames().reserve(dir.path(), stem, "jpg") == dir.path() + "/" + stem + "_001.jpg");
    }

    QTemporaryDir dir;
    const QString folder = dir.path(), recording = folder + "/.recording/";
    assert(QDir().mkpath(recording));
    // A recording left over in .recording takes its name as well.
    write(recording + stem + ".mp4", "first");
    assert(CaptureNames().reserve(folder, stem, "mp4", ".recording") == recording + stem + "_001.mp4");
    assert(CaptureNames::moveRecording(recording + stem + ".mp4") == folder + "/" + stem + ".mp4");
    // The name taken meanwhile: both videos are kept.
    write(recording + stem + ".mp4", "second");
    assert(CaptureNames::moveRecording(recording + stem + ".mp4") == folder + "/" + stem + "_001.mp4");
    write(recording + stem + "_001.mp4", "third");
    assert(CaptureNames::moveRecording(recording + stem + "_001.mp4") == folder + "/" + stem + "_002.mp4");
    assert(content(folder + "/" + stem + ".mp4") == "first");
    assert(content(folder + "/" + stem + "_001.mp4") == "second");
    assert(content(folder + "/" + stem + "_002.mp4") == "third");
    assert(QDir(recording).entryList(QDir::Files).isEmpty());
    // A file that was not recorded there is left alone.
    assert(CaptureNames::moveRecording(folder + "/" + stem + ".mp4") == folder + "/" + stem + ".mp4");
    assert(content(folder + "/" + stem + ".mp4") == "first");
    // A move that fails deletes nothing.
    write(recording + "20261224_130000.mp4", "kept");
    const QFile::Permissions usual = QFile::permissions(folder);
    assert(QFile::setPermissions(folder, QFile::ReadOwner | QFile::ExeOwner));
    if (!QFileInfo(folder).isWritable()) { // not as root
        assert(CaptureNames::moveRecording(recording + "20261224_130000.mp4").isEmpty());
        assert(content(recording + "20261224_130000.mp4") == "kept");
    }
    assert(QFile::setPermissions(folder, usual));
    assert(CaptureNames::moveRecording(recording + "missing.mp4").isEmpty());
    return 0;
}
