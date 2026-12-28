// SPDX-FileCopyrightText: 2026 ProCam Contributors
// SPDX-License-Identifier: BSD-3-Clause
#ifndef PROCAM_PANORAMASTORE_H
#define PROCAM_PANORAMASTORE_H

#include <QString>
#include <QStringList>
#include <QVariantList>

// A panorama's session on disk: a hidden folder beside the photos with the
// photos taken so far and session.json, the record of what they are for. The
// record is written before each photo and removed once the panorama is saved,
// so a folder that still has one was left behind (ProCam killed, the battery
// empty) and can be finished at the next start. Folders kept on purpose
// ("Keep every burst frame") have none. QtCore only.
namespace PanoramaStore {

struct Record {
    // { file, index, yaw, pitch, roll } per photo; one being taken when
    // ProCam died may have no file.
    QVariantList frames;
    double fieldOfView = 0;
    // Set once the panorama is complete and queued.
    QString target;
    int jpegQuality = 0;
    bool keepFrames = false;
    // Stitches begun.
    int attempts = 0;
};

// What to do with a session left behind.
struct Plan {
    enum Action {
        Skip,    // not left behind
        Remove,  // nothing in it, or its panorama was saved
        Forget,  // the same, but its photos are to be kept
        Photos,  // its photos become photos of their own
        Stitch
    };
    Action action = Skip;
    // record.frames has "path", and only photos that exist.
    Record record;
};

bool isSession(const QString &path);
// "<folder>/<name>.json" of a photo.
QString sidecarPath(const QString &photoPath);
// A new, empty session folder; empty when it cannot be made.
QString create(const QString &photoDirectory);
// The session folders in photoDirectory, oldest first.
QStringList sessions(const QString &photoDirectory);

bool write(const QString &session, const Record &record);
bool read(const QString &session, Record *record);
// Its photos stay, finished: no longer to be recovered.
void forget(const QString &session);
// The record goes last, so that an interrupted removal is taken up again.
void remove(const QString &session);

// Marks a session as in use by this process until unlock(), or its end,
// however it ends: a kernel lock (flock), as the lock screen camera is
// another process with the same folder and process ids differ between
// sandboxes. -1 when it is in use already (or cannot be locked).
int lock(const QString &session);
void unlock(int handle);

// For a locked session.
Plan plan(const QString &session);
// "<photoDirectory>/<session's date_time><suffix>.jpg", with a counter
// after the time where that exists.
QString targetFor(const QString &session, const QString &suffix);

}

#endif
