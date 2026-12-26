// SPDX-FileCopyrightText: 2026 RAWfish Contributors
// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include <QJsonObject>
#include <QStringList>

class QImage;

// Enhanced RAW renderer: single frames get noise-model driven denoising and
// local tone mapping, bursts are aligned and merged first (rawpipelinemath.h).
namespace RawPipeline {

struct BayerFrame;

struct RenderSettings {
    // Lens shading calibration lookup (see DngLensShading), tried in order.
    QStringList calibrationDirs;
    QString deviceModel;
    // Where lens distortion profiles are looked up (LensCorrection), in
    // order. The photo is corrected when its sidecar asks for it
    // ("lens_correction", the viewfinder's setting at the shot).
    QStringList lensProfileDirs;
    // Gain that restores the metered exposure; bursts are captured
    // underexposed by this factor (1 for ordinary captures).
    double targetGain = 1.0;
    // User exposure multiplier (rawCaptureExposure).
    double exposure = 1.0;
    // Multiplies the post-merge spatial denoise strength.
    double spatialDenoise = 1.0;
    double spatialFloor = -1.0; // < 0: automatic
    double spatialPilot = -1.0; // < 0: automatic
    // Learned denoise on the GPU (mldenoise.h, model denoise.bin in
    // calibrationDirs) in place of the spatial shrinkage for noisy merges.
    bool learnedDenoise = false;
    // Severity from which the learned denoiser replaces the shrinkage; < 0:
    // the default (to compare).
    double learnedMinSeverity = -1.0;
    // Tiles without structure follow the tiles around them and frames that
    // did not move are averaged in further (steadyAlignment(),
    // MergeOptions::steadyStrength); false only to compare.
    bool steadyMerge = true;
    // Hot pixels are replaced before the merge (repairHotPixels()); false
    // only to compare.
    bool hotPixelRepair = true;
    // Share of the fine brightness grain the learned denoiser removed that
    // is given back (restoreFineGrain); < 0: the default.
    double learnedGrain = -1.0;
    // Multi-frame super-resolution of fine detail for bursts of 3+ frames.
    bool superResolution = true;
    // Viewfinder zoom: the centre 1/zoom of the frame is rendered, up to 2x
    // finer than the sensor (Super Res Zoom), so the output stays near the
    // full frame size. Learned upscaling filters (raisr-2x.bin) are looked up
    // in calibrationDirs. <= 0: the reference frame's zoom_ratio.
    double zoom = 0.0;
    // Tone refinements: black point, white point, clarity and 5% more
    // saturation (FinishOptions / YuvOptions).
    bool toneRefinements = true;
    // Highlights up to the camera's own metered rendering where the lens
    // shading table darkens the frame (FinishOptions::highlightRoom), and
    // the pull of a cool cast towards neutral at dusk (FinishOptions::
    // coolCast). RAW photos only.
    // Frames that shook during their exposure (gyro_blur_px in the frames'
    // metadata) count less in the merge and are not the reference.
    bool shakeWeights = true;
    // Extra sharpening where the lens is soft (lens_sharpness_*.json).
    bool lensSharpness = true;
    // The camera's calibrated noise (noise_profile_*.json) instead of the
    // one measured in the reference frame; false only to compare.
    bool noiseCalibration = true;
    bool exposureCorrection = true;
    bool castCorrection = true;
};

// Every RAW frame of a render was only partly written by the HAL
// (rawframecheck.h): the camera's RAW output cannot be used. The error text
// of renderImage() and renderBurst() then starts with this.
QString rawFramesDamagedError(const QString &detail);
bool isRawFramesDamagedError(const QString &error);

// Reads one RAW frame (RAW16 or RAW10) described by a JSON sidecar with
// raw_path, as the renderer does; returns the sidecar. Throws
// std::runtime_error on unusable metadata or a missing frame.
QJsonObject loadRawFrame(const QString &path, BayerFrame *frame);

// Renders RAW frames described by JSON sidecars (with raw_path) to an RGB
// image. More than one frame is merged as a burst of equal exposures.
// *info receives pipeline details for the output sidecar.
bool renderImage(const QStringList &metadataPaths, const RenderSettings &settings, QImage *image,
                 QJsonObject *info, QString *error);

// Burst render to a JPEG + JSON sidecar, like RawBracket::render(): rotates by
// the frames' bracket_rotation and applies the requested colour adjustments.
bool renderBurst(const QString &target, const QStringList &metadataPaths, int quality,
                 const RenderSettings &settings, QString *error);

}
