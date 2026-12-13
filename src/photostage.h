// SPDX-FileCopyrightText: 2026 RAWfish Contributors
// SPDX-License-Identifier: BSD-3-Clause

#ifndef PHOTOSTAGE_H
#define PHOTOSTAGE_H

#include <QFile>
#include <QFileInfo>
#include <QString>

#include <cerrno>
#include <cstdio>
#include <cstring>

// A photo appears under its name once, whole, with its EXIF block in it.
//
// A photo is made in steps: the picture is encoded, then written again with
// its EXIF block (tens of kilobytes more). Done under the photo's own name,
// other programs see each step: a media scanner or an uploader that notes
// the first version keeps its size, and a copy taken later by that size is
// cut short by the EXIF block: the last rows of the picture are missing.
// (Seen with an Android photo backup app: Android caches a file's size and
// does not expect the file to change behind it.)
//
// So the steps work on a staged file beside it: hidden, which media scanners
// skip, and on the same file system, so that moving it into place is one
// atomic rename.
namespace PhotoStage {

// "<folder>/.<name>.part.<suffix>". The suffix stays: image writers and
// readers choose the format by it. Its sidecar (the same name with .json)
// is hidden with it.
inline QString stagedPath(const QString &target)
{
    const QFileInfo info(target);
    return info.absolutePath() + QStringLiteral("/.") + info.completeBaseName()
            + QStringLiteral(".part.") + info.suffix();
}

// Moves a finished staged file into place, over an older file of that name.
inline bool publish(const QString &staged, const QString &target, QString *error)
{
    if (::rename(QFile::encodeName(staged).constData(), QFile::encodeName(target).constData()) == 0)
        return true;
    if (error)
        *error = QStringLiteral("Could not move the photo into place: %1")
                .arg(QString::fromLocal8Bit(std::strerror(errno)));
    return false;
}

// A failed or cancelled photo leaves nothing behind.
inline void discard(const QString &staged)
{
    const QFileInfo info(staged);
    QFile::remove(staged);
    QFile::remove(info.absolutePath() + QLatin1Char('/') + info.completeBaseName()
                  + QStringLiteral(".json"));
}

}

#endif
