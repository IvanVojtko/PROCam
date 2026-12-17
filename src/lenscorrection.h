// SPDX-FileCopyrightText: 2026 ProCam Contributors
// SPDX-License-Identifier: BSD-3-Clause
#pragma once

#include "lensdist.h"

#include <QJsonObject>
#include <QRectF>
#include <QSize>
#include <QStringList>

class QImage;

// Lens distortion correction (tools/calibration/lens-distortion/README.md):
// straight lines kept straight with the camera's measured lens profile, in
// the viewfinder (Camera2Preview, drawn by the GPU) and in every photo
// (corrected here, before rotation, on the CPU). The model and its
// remapping are RAWfish-ir's (lensdist.h).
namespace LensCorrection {

// The capture sidecar key the setting travels in (CaptureView.qml):
// true, or absent / false for an uncorrected photo.
extern const char *const SidecarKey;

// The profile key of the crop video stabilization adds (loadProfile).
extern const char *const StabilizationCropKey;

// lens_distortion_<model-slug>_camera<ID>.json, the model slug as for the
// lens shading files (DngLensShading::slugify).
QString profileFileName(const QString &deviceModel, const QString &cameraId);

// Where profiles are looked up, in order: the user's own
// (device-profiles/lens-distortion/ in the app's data, created so it can be
// found; no rebuild needed), then the ones installed with the app
// (calibration/ of the QML module).
QStringList profileDirs();

// The profile of camera `cameraId` of this phone (deviceModel: DeviceInfo's
// pretty name), the first of `dirs` that has it: under its exact name, else
// under the longest model slug that the phone's starts with at a '-' (one
// file for "sony-xperia-xa2" serves "sony-xperia-xa2-dual"). Parsed, not
// bound (ld_bind). False with the reason in *error (may be null).
// *stabilizationCrop (may be null): the profile's video_stabilization_crop,
// how much more the camera crops its video frames with stabilization on,
// or 0 if the profile does not say.
bool loadProfile(const QStringList &dirs, const QString &deviceModel, const QString &cameraId,
                 ld_model_t *model, QString *path = nullptr, QString *error = nullptr,
                 double *stabilizationCrop = nullptr);

// What a frame of frameSize pixels shows of the active array (aw x ah):
// its whole band (the largest centred rectangle of its shape), of which it
// shows `crop` (frame pixels; empty: all of it). out: x, y, w, h in
// active-array pixels.
void frameField(int aw, int ah, const QSize &frameSize, const QRectF &crop, double out[4]);

// Corrects image (RGB888, RGB32 or ARGB32) in place, on every core: its
// pixels show `field` of the active array of `model` (bound); null: the
// whole band. False, image untouched, when the model cannot correct it
// (ld_view_init) or memory runs out.
bool correctImage(QImage *image, const ld_model_t &model, const double *field);

// A photo as the renderer made it (sensor orientation, not yet rotated)
// from the frame described by `sidecar` (camera_id, active_array, the
// setting): its pixels show `crop` of a frame of frameSize (empty crop:
// all of it; empty frameSize: the image is the whole frame). Corrected
// when the sidecar asks for it and the phone has a profile for the
// camera; *info (may be null) then describes it for the output sidecar
// ("lens_correction"). True if the image was corrected.
bool correctCapture(QImage *image, const QJsonObject &sidecar, const QStringList &dirs,
                    const QString &deviceModel, const QSize &frameSize, const QRectF &crop,
                    QJsonObject *info);

}
