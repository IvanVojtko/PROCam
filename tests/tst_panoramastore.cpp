// SPDX-FileCopyrightText: 2026 ProCam Contributors
// SPDX-License-Identifier: BSD-3-Clause
//
// What becomes of a panorama ProCam was ended in: its session folder, as it
// is found at the next start.
#include "../src/panoramastore.h"
#undef NDEBUG
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QTemporaryDir>
#include <cassert>
#include <csignal>
#include <cstdio>
#include <sys/wait.h>
#include <unistd.h>

using namespace PanoramaStore;

static void put(const QString &path, const QByteArray &data = "photo")
{
    QFile file(path);
    assert(file.open(QIODevice::WriteOnly));
    file.write(data);
}

static QVariantMap frame(const QString &session, int index, double yaw)
{
    return {{QStringLiteral("path"), session + QStringLiteral("/frame_%1.jpg").arg(index)},
            {QStringLiteral("index"), index}, {QStringLiteral("yaw"), yaw},
            {QStringLiteral("pitch"), -0.5}, {QStringLiteral("roll"), 1.25}};
}

int main()
{
    QTemporaryDir temporary;
    const QString photos = temporary.path();
    const QString session = photos + QStringLiteral("/.panorama-20261222_101112_345");
    assert(QDir().mkpath(session));
    put(photos + QStringLiteral("/20261222_101112.jpg"));
    assert(QDir().mkpath(photos + QStringLiteral("/.other")));
    assert(sessions(photos) == QStringList{session});
    assert(!isSession(photos) && !isSession(QString()));

    // Made, never used.
    assert(plan(session).action == Plan::Remove);
    // Photos without a record: kept on purpose.
    put(session + QStringLiteral("/frame_0.jpg"));
    assert(plan(session).action == Plan::Skip);

    // One photo saved, the second only begun.
    Record record;
    record.frames = {frame(session, 0, 0), frame(session, 1, 33.25)};
    record.fieldOfView = 65;
    assert(write(session, record));
    Plan p = plan(session);
    assert(p.action == Plan::Photos && p.record.frames.size() == 1);
    // Both saved: stitched, from where they were taken.
    put(session + QStringLiteral("/frame_1.jpg"));
    p = plan(session);
    assert(p.action == Plan::Stitch && p.record.frames.size() == 2 && p.record.fieldOfView == 65);
    const QVariantMap second = p.record.frames.at(1).toMap();
    assert(second.value(QStringLiteral("path")).toString() == session + QStringLiteral("/frame_1.jpg"));
    assert(second.value(QStringLiteral("yaw")).toDouble() == 33.25 && second.value(QStringLiteral("index")).toInt() == 1);
    assert(second.value(QStringLiteral("roll")).toDouble() == 1.25);

    // Names: the session's time, not one that is taken.
    assert(targetFor(session, QStringLiteral("_pano")) == photos + QStringLiteral("/20261222_101112_pano.jpg"));
    assert(targetFor(session, QString()) == photos + QStringLiteral("/20261222_101112_001.jpg"));

    // Queued: its target and settings, and a second try, but no third.
    record.target = photos + QStringLiteral("/20261222_101130_pano.jpg");
    record.jpegQuality = 88;
    record.attempts = 1;
    assert(write(session, record));
    p = plan(session);
    assert(p.action == Plan::Stitch && p.record.target == record.target && p.record.jpegQuality == 88);
    record.attempts = 2;
    assert(write(session, record));
    assert(plan(session).action == Plan::Photos);
    // Saved, but the folder still there.
    put(record.target);
    assert(plan(session).action == Plan::Remove);
    record.keepFrames = true;
    assert(write(session, record));
    assert(plan(session).action == Plan::Forget);
    forget(session);
    assert(plan(session).action == Plan::Skip && QFileInfo::exists(session + QStringLiteral("/frame_0.jpg")));

    // A damaged record does not cost the photos, nor names a file elsewhere.
    put(session + QStringLiteral("/session.json"), "{ \"frames\": [");
    assert(plan(session).action == Plan::Skip);
    put(session + QStringLiteral("/session.json"),
        "{ \"frames\": [ { \"file\": \"../20261222_101112.jpg\", \"index\": 0 } ] }");
    assert(plan(session).action == Plan::Remove && plan(session).record.frames.isEmpty());

    // In use: not by a second holder, here or in another process, until
    // that lets go or is killed.
    int handle = lock(session);
    assert(handle >= 0 && lock(session) == -1);
    unlock(handle);
    int ready[2];
    assert(pipe(ready) == 0);
    const pid_t child = fork();
    if (child == 0) {
        const char held = lock(session) >= 0 ? 'y' : 'n';
        if (::write(ready[1], &held, 1) != 1) _exit(1);
        for (;;) pause();
    }
    char held = 0;
    assert(::read(ready[0], &held, 1) == 1 && held == 'y');
    assert(lock(session) == -1);
    kill(child, SIGKILL);
    waitpid(child, nullptr, 0);
    handle = lock(session);
    assert(handle >= 0);
    unlock(handle);

    // Only session folders are ever removed.
    remove(photos);
    remove(photos + QStringLiteral("/.other"));
    assert(QFileInfo::exists(photos + QStringLiteral("/.other")));
    remove(session);
    assert(!QFileInfo::exists(session) && QFileInfo::exists(photos + QStringLiteral("/20261222_101112.jpg")));
    const QString made = create(photos);
    assert(isSession(made) && sessions(photos) == QStringList{made});

    std::printf("panoramastore: all tests passed\n");
    return 0;
}
