// SPDX-FileCopyrightText: 2026 ProCam Contributors
// SPDX-License-Identifier: BSD-3-Clause

#ifndef CAPTURENAMES_H
#define CAPTURENAMES_H

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QRegularExpression>
#include <QSet>
#include <QString>
#include <QStringList>

// Names of photos and videos: yyyyMMdd_HHmmss, then _001, _002 for more in
// the same second.
//
// A name is given out at the shutter, and up to three photos may still be
// rendering then: their files are not there yet to be seen. So a name once
// given out is never given out again while ProCam runs. And it stands for
// all the files that go with a photo (HEIC, DNG, RAW, details), so each of
// them takes it.
class CaptureNames
{
public:
    // "<folder>/<stem>.<extension>" for the first free variant of `stem`.
    // With `subfolder` the file is made there and moved to `folder` when it
    // is finished; the name is free in both.
    QString reserve(const QString &folder, const QString &stem, const QString &extension,
                    const QString &subfolder = QString())
    {
        for (int counter = 0;; ++counter) {
            const QString name = variant(stem, counter);
            const QString key = QDir::cleanPath(folder) + QLatin1Char('/') + name;
            const QString path = subfolder.isEmpty()
                    ? folder : folder + QLatin1Char('/') + subfolder;
            if (m_reserved.contains(key) || taken(folder, name)
                    || (!subfolder.isEmpty() && taken(path, name)))
                continue;
            m_reserved.insert(key);
            return path + QLatin1Char('/') + name + QLatin1Char('.') + extension;
        }
    }

    // Whether any file of a photo or video called `name` is in `folder`,
    // or is being written there (PhotoStage).
    static bool taken(const QString &folder, const QString &name)
    {
        static const QStringList extensions = {
            QStringLiteral("jpg"), QStringLiteral("heic"), QStringLiteral("mp4"), QStringLiteral("dng"),
            QStringLiteral("raw16"), QStringLiteral("raw10"), QStringLiteral("yuv"), QStringLiteral("json")
        };
        for (const QString &extension : extensions) {
            if (present(folder + QLatin1Char('/') + name + QLatin1Char('.') + extension))
                return true;
        }
        return present(folder + QStringLiteral("/.") + name + QStringLiteral(".part.jpg"));
    }

    // Moves a finished recording from "<folder>/.recording/" to "<folder>/",
    // under the next free name if its own is taken. Returns where it is
    // then; empty when it could not be moved: it stays where it was, and the
    // next start tries again. A file from elsewhere stays there too, and its
    // own path is returned.
    static QString moveRecording(const QString &path)
    {
        const QString marker = QStringLiteral("/.recording/");
        const int index = path.lastIndexOf(marker);
        if (index < 0)
            return path;
        const QString folder = path.left(index);
        const QFileInfo info(path);
        const QString suffix = info.suffix().isEmpty() ? QString() : QLatin1Char('.') + info.suffix();
        // Its own name first, then from the plain time on: a second counter
        // after the first would not be a name ProCam knows.
        QString stem = info.completeBaseName();
        QString target = folder + QLatin1Char('/') + stem + suffix;
        static const QRegularExpression counted(QStringLiteral("^(\\d{8}_\\d{6})_\\d{3,}$"));
        const QRegularExpressionMatch match = counted.match(stem);
        if (match.hasMatch())
            stem = match.captured(1);
        for (int counter = 1; info.exists(); ++counter) {
            // rename() leaves an existing file alone.
            if (QFile::rename(path, target))
                return target;
            if (!present(target))
                break;
            target = folder + QLatin1Char('/') + variant(stem, counter) + suffix;
        }
        return QString();
    }

private:
    static QString variant(const QString &stem, int counter)
    {
        return counter == 0 ? stem
                            : stem + QStringLiteral("_%1").arg(counter, 3, 10, QLatin1Char('0'));
    }
    // A dangling link takes the name as well.
    static bool present(const QString &path)
    {
        const QFileInfo info(path);
        return info.exists() || info.isSymLink();
    }

    QSet<QString> m_reserved;
};

#endif
