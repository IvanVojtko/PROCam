// SPDX-FileCopyrightText: 2026 ProCam Contributors
// SPDX-License-Identifier: BSD-3-Clause
#ifndef PROCAM_PANORAMASTITCHER_H
#define PROCAM_PANORAMASTITCHER_H

#include <QFutureWatcher>
#include <QHash>
#include <QJsonObject>
#include <QList>
#include <QObject>
#include <QStringList>
#include <QVariantList>

// Panorama sessions for QML (CaptureView's panorama mode): a hidden folder
// beside the photos for the session's photos, and the background stitch
// (panoramastitch.h) that turns them into one photo once the session is
// complete. Stitches queue and run one at a time; the session's photos are
// removed once their panorama is saved.
class PanoramaStitcher : public QObject
{
    Q_OBJECT
    // Panoramas queued or being stitched.
    Q_PROPERTY(int pending READ pending NOTIFY pendingChanged)
    // Of the one being stitched, 0 to 1.
    Q_PROPERTY(qreal progress READ progress NOTIFY progressChanged)

public:
    explicit PanoramaStitcher(QObject *parent = nullptr);
    ~PanoramaStitcher() override;

    int pending() const { return m_queue.size() + (m_running ? 1 : 0); }
    qreal progress() const { return m_progress; }

    // A new, empty session folder in photoDirectory (hidden: media scanners
    // and the gallery skip it); empty when it cannot be made.
    Q_INVOKABLE QString createSession(const QString &photoDirectory);
    // Notes in the session folder what its photos are (frames as for
    // stitch(), the one about to be taken included), so that recoverSessions()
    // can finish the panorama if ProCam ends before it is complete.
    Q_INVOKABLE bool recordSession(const QString &sessionDirectory, const QVariantList &frames,
                                   qreal fallbackFieldOfView);
    // Finishes the panoramas an earlier run left in photoDirectory: stitched
    // as far as they were taken (stitched() follows), or with one photo, or
    // where stitching already ended ProCam, their photos are saved as photos
    // (recovered()). Sessions in use, here or in the lock screen camera, and
    // photos kept on purpose are left alone.
    Q_INVOKABLE void recoverSessions(const QString &photoDirectory, int jpegQuality, bool keepFrames);
    // Removes a session folder and everything in it (a cancelled session).
    Q_INVOKABLE void discardSession(const QString &sessionDirectory);
    // Queues a stitch. frames: one map per photo, { path, index, yaw, pitch,
    // roll } (angles in degrees; yaw right, pitch up, roll clockwise
    // positive); fallbackFieldOfView: the angle the photos' long side
    // spans (degrees), for photos whose lens profile cannot be found.
    // stitched() follows. False (nothing queued) without two photos.
    Q_INVOKABLE bool stitch(const QVariantList &frames, const QString &sessionDirectory,
                            const QString &targetPath, int jpegQuality, qreal fallbackFieldOfView,
                            bool keepFrames);

    // Moves a session's photo (and its JSON) to targetPath, for a panorama
    // of one photo; the path, or empty if it could not be moved.
    Q_INVOKABLE QString keepPhoto(const QString &framePath, const QString &targetPath);

    // The exposure a session's photo was taken with, from its JSON: { iso,
    // timeNs }, or empty when it does not say.
    Q_INVOKABLE QVariantMap photoExposure(const QString &framePath) const;

    // When a session's photo was taken, the middle of its exposure (from
    // its JSON's sensor time stamp), on the clock of a gyroscope reading's
    // stamp `readingUs` (QtSensors microseconds, of a reading made in the
    // last minute): the turn at that moment, not at the shutter press, is
    // the photo's. 0 when the photo has no time stamp or the clocks cannot
    // be matched.
    Q_INVOKABLE double exposureStamp(const QString &framePath, double readingUs) const;
    // The same from the stamps themselves (nanoseconds, the clocks read
    // now): exposureStamp() without the files and the clocks, for tests.
    static double exposureStamp(double sensorTimestampNs, double exposureNs, double readingUs,
                                qint64 bootNowNs, qint64 monoNowNs);

    // The focal length in pixels of a photo (upright, `size`) ProCam saved
    // with the JSON sidecar `sidecar`, from the camera's lens profile; 0 if
    // there is none. Corrected photos have the corrected focal length.
    static double focalFromSidecar(const QJsonObject &sidecar, const QSize &size);

signals:
    void pendingChanged();
    void progressChanged();
    // The panorama is saved at path; or error says why not (path empty),
    // and its photos were saved one by one at `rescued` instead.
    void stitched(const QString &path, const QString &error, const QStringList &rescued);
    // Photos of an unfinished panorama, saved as photos of their own.
    void recovered(const QStringList &photos);

private:
    struct Job {
        QVariantList frames;
        QString sessionDirectory;
        QString targetPath;
        int jpegQuality = 92;
        double fallbackFieldOfView = 0;
        bool keepFrames = false;
        // Stitches of it begun before.
        int attempts = 0;
    };
    struct Outcome {
        QString path;
        QString error;
        QStringList rescued;
    };

    void startNext();
    static Outcome run(const Job &job, PanoramaStitcher *progressTarget);
    static Outcome failed(const Job &job, const QString &error);
    static QStringList rescue(const Job &job);
    static bool record(const Job &job);
    void enqueue(const Job &job);
    void unlockSession(const QString &sessionDirectory);
    static bool movePhoto(const QString &from, const QString &to);
    Q_INVOKABLE void setProgress(qreal progress);

    QList<Job> m_queue;
    // The session being stitched, and the locks on those in use.
    QString m_runningSession;
    QHash<QString, int> m_locks;
    bool m_running = false;
    qreal m_progress = 0;
    QFutureWatcher<Outcome> m_watcher;
};

#endif
