#include "../src/storagefolders.h"
#undef NDEBUG
#include <cassert>

int main()
{
    const QStringList roots = procamFolderRoots(
                QStringLiteral("/home/defaultuser/Pictures"),
                QStringLiteral("/home/defaultuser/Videos/"),
                QStringLiteral("defaultuser"));
    assert(roots.size() == 3);
    assert(roots.at(1) == QStringLiteral("/home/defaultuser/Videos"));

    // The roots themselves and anything below them.
    assert(procamFolderAllowed(QStringLiteral("/home/defaultuser/Pictures"), roots));
    assert(procamFolderAllowed(QStringLiteral("/home/defaultuser/Pictures/Trips/2026"), roots));
    assert(procamFolderAllowed(QStringLiteral("/home/defaultuser/Videos/ProCam/"), roots));
    assert(procamFolderAllowed(QStringLiteral("/run/media/defaultuser/sdcard/DCIM"), roots));

    // Outside the sandbox, or only looking like a root.
    assert(!procamFolderAllowed(QStringLiteral("/home/defaultuser/Documents"), roots));
    assert(!procamFolderAllowed(QStringLiteral("/home/defaultuser/PicturesOld"), roots));
    assert(!procamFolderAllowed(QStringLiteral("/home/defaultuser/Pictures/../Documents"), roots));
    assert(!procamFolderAllowed(QStringLiteral("/run/media/otheruser/sdcard"), roots));
    assert(!procamFolderAllowed(QStringLiteral("/run/media"), roots));
    assert(!procamFolderAllowed(QStringLiteral("Pictures/ProCam"), roots));
    assert(!procamFolderAllowed(QString(), roots));

    // No user known: no memory cards, the home folders still work.
    const QStringList noUser = procamFolderRoots(QStringLiteral("/home/u/Pictures"),
                                                 QStringLiteral("/home/u/Videos"), QString());
    assert(noUser.size() == 2);
    assert(!procamFolderAllowed(QStringLiteral("/run/media/u/card"), noUser));

    // Recording limits: device memory keeps its reserve, a card may be
    // filled, a FAT file ends at 4 GB.
    const qint64 mb = 1 << 20, gb = 1 << 30;
    assert(!procamFolderOnCard(QStringLiteral("/home/defaultuser/Videos/Camera")));
    assert(procamFolderOnCard(QStringLiteral("/run/media/defaultuser/sdcard/Videos/ProCam")));
    assert(procamRecordingLimit(180 * gb, QStringLiteral("ext4"), false, 100 * mb) == 180 * gb - 100 * mb);
    assert(procamRecordingLimit(50 * mb, QStringLiteral("ext4"), false, 100 * mb) == 0);
    assert(procamRecordingLimit(50 * mb, QStringLiteral("exfat"), true, 100 * mb) == 50 * mb);
    assert(procamRecordingLimit(64 * gb, QStringLiteral("exfat"), true, 100 * mb) == 64 * gb);
    assert(procamRecordingLimit(64 * gb, QStringLiteral("vfat"), true, 100 * mb) == 0xffffffffLL);
    assert(procamRecordingLimit(2 * gb, QStringLiteral("vfat"), true, 100 * mb) == 2 * gb);
    return 0;
}
