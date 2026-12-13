// SPDX-FileCopyrightText: 2026 ProCam Contributors
// SPDX-License-Identifier: BSD-3-Clause
#include "../src/photostage.h"
#undef NDEBUG
#include <cassert>

#include <QDir>
#include <QSaveFile>
#include <QTemporaryDir>

static QByteArray content(const QString &path)
{
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
}

static void write(const QString &path, const QByteArray &bytes)
{
    QSaveFile file(path);
    assert(file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size() && file.commit());
}

int main()
{
    // Hidden, in the photo's folder, the image suffix kept; the sidecar's
    // name follows the staged photo's.
    assert(PhotoStage::stagedPath(QStringLiteral("/home/defaultuser/Pictures/ProCam/20261207_112649.jpg"))
           == QStringLiteral("/home/defaultuser/Pictures/ProCam/.20261207_112649.part.jpg"));
    assert(PhotoStage::stagedPath(QStringLiteral("/p/a.b.jpg")) == QStringLiteral("/p/.a.b.part.jpg"));

    QTemporaryDir folder;
    assert(folder.isValid());
    const QString target = folder.path() + QStringLiteral("/20261207_112649.jpg");
    const QString targetJson = folder.path() + QStringLiteral("/20261207_112649.json");
    const QString staged = PhotoStage::stagedPath(target);
    const QString stagedJson = folder.path() + QStringLiteral("/.20261207_112649.part.json");
    const QDir listing(folder.path());

    // The photo's steps: the picture, then the picture with its EXIF block.
    // Under its own name the photo would be seen at the first size.
    const QByteArray picture(1000, 'p'), withExif = QByteArray(300, 'e') + picture;
    write(staged, picture);
    write(stagedJson, "{}");
    assert(listing.entryList(QDir::Files).isEmpty()); // hidden: nothing to see or scan yet
    write(staged, withExif);
    assert(listing.entryList(QDir::Files).isEmpty());

    QString error;
    assert(PhotoStage::publish(stagedJson, targetJson, &error));
    assert(PhotoStage::publish(staged, target, &error));
    assert(error.isEmpty());
    assert(content(target) == withExif); // the first version under this name is the last one
    assert(content(targetJson) == "{}");
    assert(listing.entryList(QDir::Files | QDir::Hidden).size() == 2); // nothing staged is left

    // Taking the photo again under the same name replaces it.
    write(staged, "new");
    assert(PhotoStage::publish(staged, target, &error) && content(target) == "new");

    // A failed photo leaves neither part, and the published photo alone.
    write(staged, picture);
    write(stagedJson, "{}");
    PhotoStage::discard(staged);
    assert(!QFile::exists(staged) && !QFile::exists(stagedJson));
    assert(content(target) == "new" && QFile::exists(targetJson));

    // Nothing to move: an error, and no file made.
    assert(!PhotoStage::publish(staged, folder.path() + QStringLiteral("/other.jpg"), &error));
    assert(!error.isEmpty() && !QFile::exists(folder.path() + QStringLiteral("/other.jpg")));
    return 0;
}
