#ifndef STORAGEFOLDERS_H
#define STORAGEFOLDERS_H

#include <QDir>
#include <QString>
#include <QStringList>

// Folders the user may pick for photos and videos. ProCam runs under
// Sailjail with the Pictures, Videos and RemovableMedia permissions, so it
// can write only below those roots; a folder elsewhere would look fine in the
// settings page (which is not sandboxed) and fail in the camera.
inline QStringList procamFolderRoots(const QString &pictures, const QString &videos,
                                     const QString &user)
{
    QStringList roots;
    if (!pictures.isEmpty())
        roots.append(QDir::cleanPath(pictures));
    if (!videos.isEmpty())
        roots.append(QDir::cleanPath(videos));
    if (!user.isEmpty())
        roots.append(QStringLiteral("/run/media/") + user);
    return roots;
}

// The root itself counts, so ~/Pictures can be chosen. Paths are compared
// after cleanPath, so "~/Pictures/../Documents" is not let through.
inline bool procamFolderAllowed(const QString &path, const QStringList &roots)
{
    if (path.isEmpty() || !QDir::isAbsolutePath(path))
        return false;
    const QString clean = QDir::cleanPath(path);
    for (const QString &root : roots) {
        if (clean == root || clean.startsWith(root + QLatin1Char('/')))
            return true;
    }
    return false;
}

// A folder on a memory card (mounted below /run/media/<user>).
inline bool procamFolderOnCard(const QString &path)
{
    return QDir::cleanPath(path).startsWith(QLatin1String("/run/media/"));
}

// How large a recording may grow in a folder with `available` bytes free:
// a memory card may be filled, device memory keeps `reserve` bytes free;
// a FAT file ends at 4 GB.
inline qint64 procamRecordingLimit(qint64 available, const QString &filesystem, bool onCard, qint64 reserve)
{
    const qint64 fatMaxFileSize = 0xffffffffLL;
    qint64 limit = available;
    if (!onCard)
        limit -= reserve;
    if (filesystem == QLatin1String("vfat") && limit > fatMaxFileSize)
        limit = fatMaxFileSize;
    return limit > 0 ? limit : 0;
}

#endif
