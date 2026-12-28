// SPDX-FileCopyrightText: 2026 RAWfish Contributors
// SPDX-License-Identifier: BSD-3-Clause
//
// Multi-frame RAW pipeline: burst alignment, frequency-domain robust merge and
// finishing (demosaic, colour, local tone mapping, sharpening). The approach
// follows the published HDR+ description (Hasinoff et al. 2016, "Burst
// photography for high dynamic range and low-light imaging on mobile cameras")
// and Mertens et al. 2007 exposure fusion. No code or data from any vendor
// camera application is used. Pure C++ so it can be unit tested on the host.
#pragma once
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <memory>
#include <thread>
#include <vector>

namespace Raisr { struct Filters; }

namespace RawPipeline {

// Runs f(i) for i in [begin, end) on all cores. Work items are rows or tile
// rows, so a shared counter is cheap enough.
template <typename F>
void parallelFor(int begin, int end, F f)
{
    const int count = end - begin;
    if (count <= 0) return;
    const unsigned hardware = std::max(1u, std::thread::hardware_concurrency());
    const int threads = int(std::min<unsigned>(std::min(hardware, 16u), unsigned(count)));
    if (threads <= 1) {
        for (int i = begin; i < end; ++i) f(i);
        return;
    }
    std::atomic<int> next(begin);
    auto worker = [&]() {
        for (int i = next.fetch_add(1); i < end; i = next.fetch_add(1)) f(i);
    };
    std::vector<std::thread> pool;
    pool.reserve(threads - 1);
    for (int t = 1; t < threads; ++t) pool.emplace_back(worker);
    worker();
    for (std::thread &thread : pool) thread.join();
}

// A mosaiced sensor frame as delivered by the HAL.
struct BayerFrame {
    int width = 0, height = 0;
    int cfa = 0; // 0 RGGB, 1 GRBG, 2 GBRG, 3 BGGR
    double white = 0;
    std::array<double, 4> black{{0, 0, 0, 0}}; // per CFA phase, raster order
    std::vector<uint16_t> pixels;
};

// Hot pixels: single photosites that read too bright in every frame, most
// of all in long or high-gain exposures. Merging frames cannot average them
// out, and in a lifted night sky they show as coloured dots. Finds those
// that stand out alone, in the same place and by about the same amount in
// all frames (detail moves with the hand; a point of light, even on a
// tripod, also reaches the pixels next to it) and replaces them in each
// frame by the median of their neighbours of the same colour. Returns how
// many; none with fewer than HotPixelMinFrames frames.
constexpr int HotPixelMinFrames = 4;
int repairHotPixels(const std::vector<BayerFrame *> &frames);

// The four CFA phases of a mosaic (raster order of the 2x2 quad) as separate
// half-resolution planes, black-subtracted and scaled so the white level is
// `clip`. Values below black stay negative so averaging remains unbiased.
struct Planes {
    int width = 0, height = 0;
    float clip = 1.0f;
    std::array<std::vector<float>, 4> phase;
};

// Per-phase noise variance: variance(x) = scale * x + offset, x in the same
// normalised units as Planes (Android SENSOR_NOISE_PROFILE / DNG NoiseProfile).
struct NoiseModel {
    std::array<double, 4> scale{{0, 0, 0, 0}};
    std::array<double, 4> offset{{0, 0, 0, 0}};
    double variance(int phase, double signal) const;
    double meanVariance(double signal) const;
};

// The noise of one frame as a burst shows it: what differs between frames
// where the scene holds still. Per brightness and per spatial frequency,
// both of which a camera's own processing shapes: in YUV frames the noise is
// strongest in the tones the tone curve lifts and blotchy in chroma, where a
// model of white noise measured between neighbouring pixels sees a third of
// it.
struct NoiseSpectrum {
    static constexpr int Levels = 8;
    static constexpr int Bands = 12;
    // [phase][level][band]: the variance per plane pixel that white noise
    // of this band's power would have. Levels: the brightness of the tile
    // over [0, 1] in equal steps. Bands: the distance from DC in a merge
    // tile's spectrum, rounded (1, 2, ... 11, and everything beyond).
    float power[4][Levels][Bands] = {};
    bool valid = false;
    // Between the levels' centres.
    float at(int phase, float level, int band) const;
    // Per pixel, all bands together; the mean of the phases.
    double variance(double level) const;
};

struct TileOffset {
    int dx = 0, dy = 0;
    // Sub-pixel refinement in plane pixels, within (-1, 1); the merge uses
    // the whole-pixel part, super-resolution the sum.
    float fx = 0, fy = 0;
    // How well the tile constrains a sub-pixel shift (smaller structure
    // tensor eigenvalue); 0 when it was not refined.
    float confidence = 0;
};

// One offset (in plane pixels) per merge tile: 16x16 tiles, stride 8, the
// first tile starting at -8 so the raised-cosine windows cover every pixel.
struct Alignment {
    int tilesX = 0, tilesY = 0;
    std::vector<TileOffset> offsets;
    // Affine fit of the sub-pixel offsets (plane pixels) over the frame:
    // offset = a[0] + a[1] x + a[2] y, likewise b for y. Hand shake is smooth,
    // so the fit is far more precise than single tiles.
    bool hasModel = false;
    double a[3] = {0, 0, 0}, b[3] = {0, 0, 0};
    const TileOffset &at(int tx, int ty) const { return offsets[std::size_t(ty) * tilesX + tx]; }
};

const int MergeTileSize = 16;
const int MergeTileStride = 8;
int mergeTileCount(int planeSize);

// Colour channel (0 R, 1 G, 2 B) of a CFA phase.
int phaseChannel(int cfa, int phase);

Planes toPlanes(const BayerFrame &frame, double exposureGain);
std::vector<float> grayImage(const Planes &planes);
std::vector<float> grayImage(const BayerFrame &frame, double exposureGain);
// Mean of the two green samples per quad (plane size): a single colour, so
// sub-pixel shifts translate it cleanly, unlike the mixed-colour gray image.
std::vector<float> greenImage(const BayerFrame &frame, double exposureGain);
// Gradient energy of a quarter-resolution copy; used to pick the sharpest
// reference frame.
double sharpness(const std::vector<float> &gray, int width, int height);
// Coarse-to-fine tile alignment of `alternate` onto `reference` (both gray
// images of plane size).
Alignment align(const std::vector<float> &reference, const std::vector<float> &alternate,
                int width, int height);
// The same for a whole burst: what the search needs of the reference is
// prepared once. `image` must outlive it.
class AlignmentReference {
public:
    AlignmentReference(const std::vector<float> &image, int width, int height);
    Alignment align(const std::vector<float> &alternate) const;
private:
    struct Levels;
    std::shared_ptr<const Levels> m_levels;
};

// What steadyAlignment() found in a frame.
struct AlignmentSupport {
    int structured = 0; // tiles with clear structure
    int fitted = 0;     // of those, the ones the affine fit rests on
    int replaced = 0;   // tiles whose offset was replaced
    // The frame's largest shift over the picture by that fit (plane
    // pixels); < 0 without a fit.
    double shift = -1.0;
};
// The noise variance of the green image (greenImage()) per merge tile, for
// steadyAlignment(): greenLevels are tileLevels() of the reference's.
std::vector<float> greenTileVariance(const std::vector<float> &greenLevels, const NoiseModel &noise, int cfa);
// Replaces the offsets of tiles that have no structure to align by.
//
// align() gives every tile the offset that matches the reference best, at
// every pyramid level. Where a tile holds little but noise that is the
// offset that best matches the reference's noise: on tripod bursts at ISO
// 5373 the offsets average 5 plane pixels in a lit room and 20 in a dark
// one, the affine motion model fitted to them is nonsense in the dark, and
// the merge loses 15 % of the finest low-contrast detail in the lit room
// and 40 % in the dark one, since the Wiener weights only protect detail
// that stands clear of the noise.
//
// Structure is judged by the smaller eigenvalue of the reference's gradient
// tensor (TileOffset::confidence) against what noise alone gives it, a
// quarter of the green image's noise variance (greenVariance, per tile). The
// tiles with structure give the frame's motion: an affine fit (hand shake;
// from their median, dropping what disagrees) and, around every tile, the
// weighted median of their offsets within four tiles (shake is not quite
// affine, and a near object moves by its own amount), refined by the mean
// of those within 1.5 pixels of it. A tile without clear structure of its
// own takes that local motion, or the fit where no tile with structure is
// near, as whole pixels plus the sub-pixel rest; the others keep theirs. The
// fit replaces the alignment's motion model. With fewer than 12 tiles of
// clear structure nothing is known about the frame and it is left as it
// was.
void steadyAlignment(Alignment *alignment, const std::vector<float> &greenVariance,
                     AlignmentSupport *support = nullptr);
// MergeOptions::steadyStrength for frames aligned by steadyAlignment(): up
// to SteadyBoost for a frame that sits within 0.1 plane pixels of the
// reference all over the picture (a tripod), 1 from 0.3 pixels and for
// frames without a fit.
constexpr float SteadyBoost = 8.0f;
std::vector<float> steadyStrength(const std::vector<AlignmentSupport> &support);

// `level`: the signal (geometric mean) of the blocks the estimate rests on,
// -1 without any. Away from it the model is extrapolated.
NoiseModel estimateNoise(const Planes &planes, double *level = nullptr);
// Accepts 2 (shared) or 8 (per phase) values; returns false if unusable.
bool noiseFromProfile(const std::vector<double> &profile, NoiseModel *model);

// A camera's noise by ISO and exposure time, from pairs of frames
// (tools/calibration/generate_noise_profile.py). estimateNoise() sees one
// frame and takes fine texture for noise: 1.3 to 9 times the variance in a
// tenth of the photos, those with foliage, gravel or fabric all over.
struct NoiseCalibration {
    int width = 0, height = 0; // of the RAW frames it was made from
    // With e = min(gain * ISO, maxIso): variance(x) = scalePerIso * e * x
    // + offset[0] + offset[1] * e + offset[2] * e^2.
    double scalePerIso = 0, maxIso = 0;
    std::array<double, 3> offset{{0, 0, 0}};
    // The sensor's modes: the first one that covers the frame counts.
    struct Mode {
        double gain = 1, minIso = 0, maxIso = 0, minMs = 0, maxMs = 0;
    };
    std::vector<Mode> modes;

    bool valid() const;
    // False for a frame outside every mode.
    bool model(double iso, double exposureMs, NoiseModel *noise) const;
};
// Whether the calibration can hold for a frame that measured `measured` at
// `level` (estimateNoise): texture makes the measurement far too high, but
// hardly anything makes it too low.
bool noiseCalibrationFits(const NoiseModel &calibrated, const NoiseModel &measured, double level);

struct MergeOptions {
    // c in Hasinoff eq. 6. Larger merges more (less robust to motion).
    double temporalStrength = 8.0;
    // Post-merge frequency-domain shrinkage; 0 disables.
    double spatialStrength = 1.0;
    // Share of the shrinkage applied at the lowest frequencies (the rest
    // grows with frequency); higher removes coarser grain.
    double spatialFloor = 0.0;
    // Two-step (empirical) Wiener: a first shrinkage gives a pilot estimate
    // whose power sets the final filter, which suppresses noise-only
    // frequencies far more than Hasinoff's ratio without musical noise.
    // 0 disables; otherwise the pilot's strength.
    double spatialPilot = 0.0;
    // Optional factor on the expected noise variance per tile
    // (mergeTileCount(width) x mergeTileCount(height), row major), e.g.
    // relativeTileNoise() of an earlier merge; null or a wrong size for 1.
    const std::vector<float> *tileNoise = nullptr;
    // Optional measured noise in place of the model's: per brightness, taken
    // from tileLevel (one value per tile, as tileNoise), and per frequency.
    // Both or neither.
    const NoiseSpectrum *spectrum = nullptr;
    const std::vector<float> *tileLevel = nullptr;
    // Optional motion blur of each alternate frame beyond the reference's,
    // in plane pixels (one per alternate; e.g. from the gyroscope during
    // the exposure, shakeBlurExcess()). A shaken frame then counts less
    // the finer the detail: its weight at a frequency is what such a blur
    // leaves of it there (squared), so it still helps against coarse noise
    // and no longer softens the picture. Only where there is detail to
    // soften: a coefficient whose power in the plain average is below one
    // frame's noise holds mostly noise, which every frame reduces equally
    // (MergeBlurDetail: the power, in units of that noise, at which the
    // weights apply by half). Null, a wrong size, or no frame beyond
    // MergeBlurFloor: all frames count equally.
    const std::vector<float> *frameBlur = nullptr;
    // Optional factor on temporalStrength per alternate frame, at least 1
    // (steadyStrength()), for frames that did not move against the
    // reference. The Wiener weights pull every coefficient of an alternate
    // towards the reference by how far it differs, noise included, so in a
    // 15 frame burst of a still scene the reference keeps 40 % of the
    // weight and the merge is worth 5.4 frames. A frame that did not move
    // needs no protection against misplaced detail; what is left to guard
    // against is the scene changing. So per tile the frame's difference to
    // the reference is pooled over three frequency bands and the four
    // planes: where its power is what noise alone gives, the factor applies
    // in that band (strength 64 with SteadyBoost: 14 frames' worth of 15);
    // where something differs clearly, in that band and the finer ones the
    // weights stay as they are. Null or a wrong size: 1 for all.
    const std::vector<float> *steadyStrength = nullptr;
};
constexpr float MergeBlurFloor = 0.25f;
constexpr float MergeBlurDetail = 0.3f;
// The weight of a frame blurred by blur plane pixels at a frequency in
// cycles per plane pixel (a box blur's response, as a Gaussian, squared).
inline float mergeBlurWeight(float blur, float frequency)
{
    const float x = 3.14159265f * blur * frequency;
    return std::exp(-x * x / 3.0f);
}
// Motion blur per frame in sensor pixels (GyroTrace::Shake::blurPx; the
// reference first) as MergeOptions::frameBlur: what each alternate has
// beyond the reference, in plane pixels (half the sensor's). Empty when any
// frame has none (negative).
std::vector<float> shakeBlurExcess(const std::vector<double> &blurPx);
// Whether a frame with this blur may be the burst's reference: within half
// a pixel (or a quarter more) of the steadiest frame.
inline bool shakeAllowsReference(double blurPx, double steadiestPx)
{
    return blurPx <= steadiestPx + std::max(0.5, 0.25 * steadiestPx);
}
struct MergeStats {
    // Average Wiener weight pulling alternates towards the reference: 0 when
    // every alternate merged fully, 1 when all were rejected as motion.
    double rejection = 0;
    // Per tile (tilesX x tilesY, row major): how many frames the merge
    // effectively averaged there, from the alternates' mean Wiener weights.
    // The frame count where every alternate merged, 1 where all were
    // rejected (motion, a flickering light).
    int tilesX = 0, tilesY = 0;
    std::vector<float> tileFrames;
    // How many frames the weights (MergeOptions::frameBlur) left on
    // average, by the noise they let through; the frame count without
    // weights.
    double weightedFrames = 0;
};
// Noise variance of each tile of a merge relative to its typical tile (the
// median), at least 1: tiles that averaged fewer frames kept more noise.
std::vector<float> relativeTileNoise(const MergeStats &stats);
// A per-tile map (as relativeTileNoise) per plane pixel, blended with the
// merge's tile windows.
std::vector<float> tileMapToPixels(const std::vector<float> &tiles, int width, int height);
// Mean of a plane-sized image per merge tile (row major), e.g. the
// brightness NoiseSpectrum goes by.
std::vector<float> tileLevels(const std::vector<float> &image, int width, int height);
// The noise spectrum of a burst (frames[0] is the reference, levels as
// tileLevels gives them); not valid when too little of the scene held still.
NoiseSpectrum measureNoiseSpectrum(const std::vector<const Planes *> &frames,
                                   const std::vector<Alignment> &alignments, const std::vector<float> &levels);
// frames[0] is the reference; alignments has one entry per other frame.
Planes merge(const std::vector<const Planes *> &frames, const std::vector<Alignment> &alignments,
             const NoiseModel &noise, const MergeOptions &options, MergeStats *stats);
// Same, reading tiles straight from the mosaics (half the memory of Planes);
// exposureGains normalises each frame to the reference exposure.
Planes merge(const std::vector<const BayerFrame *> &frames, const std::vector<double> &exposureGains,
             const std::vector<Alignment> &alignments, const NoiseModel &noise,
             const MergeOptions &options, MergeStats *stats);

// Second, light frequency-domain shrinkage of already denoised planes
// (the merge's spatial step on them alone, noise as in `residual`),
// blended in by local brightness: fully below `fullBelow`, fading out by
// `noneAbove` (plane units). For lifted night shadows, where grain the
// learned denoiser leaves shows; brighter areas keep their texture.
// tileNoise optionally scales `residual` per tile (MergeOptions::tileNoise).
void shadowCleanup(Planes *planes, const NoiseModel &residual, double strength, double fullBelow,
                   double noneAbove, const std::vector<float> *tileNoise = nullptr);

// Gives a denoised picture back `amount` of the fine brightness grain the
// denoiser took out of `before`, which makes it look crisper without the
// colour speckle and blotches that keeping a share of all the noise brings
// back. Of what was removed (before - denoised) only the part the four
// colour planes of a quad share once white balanced (phaseGains: the white
// balance gain of each CFA phase), so it stays neutral, and of that only
// what a Gaussian of GrainScale plane pixels leaves out, so nothing coarser
// than grain returns. It also returns that share of any fine detail the
// denoiser removed. With noneAbove > fullBelow (plane units) it fades in by
// local brightness, none below fullBelow and all from noneAbove: for the
// lifted night shadows that shadowCleanup() clears.
constexpr double GrainScale = 1.0;
void restoreFineGrain(Planes *denoised, const Planes &before, const std::array<double, 4> &phaseGains,
                      double amount, double fullBelow = 0.0, double noneAbove = 0.0);

// Multi-frame super-resolution of green at the full mosaic resolution
// (Wronski et al. 2019, simplified): every green sample of every frame is
// placed at its sub-pixel aligned position on the reference grid, and its
// difference from the merge at that position spread over its 3x3 neighbours
// (and added to the demosaicked merge), weighted by distance and by how well that frame
// agrees with `guide` (the robust merge) locally, so moving objects do not
// ghost. Clipped samples are skipped. Planes units; NaN where nothing landed.
// With `region`, only that crop is produced, on a grid `scale` times finer
// (Super Res Zoom: more frames give real detail between the sensor pixels).
struct ZoomRegion {
    int x = 0, y = 0, width = 0, height = 0; // sensor pixels, even origin and size
    double scale = 1.0;
    bool active() const { return width > 0 && height > 0; }
    int outputWidth() const { return int(width * scale + 0.5); }
    int outputHeight() const { return int(height * scale + 0.5); }
};
// coverage (optional): per 2x2 output cell, how many alternate frames'
// worth of samples landed there (0 where only the reference contributed);
// FinishOptions::detailCoverage.
// alignedMeans (optional): alignedGreenMeans() of the same frames, computed
// ahead (it does not need the merge); emptied.
std::vector<float> superResolveGreen(const std::vector<const BayerFrame *> &frames,
                                     const std::vector<double> &exposureGains,
                                     const std::vector<Alignment> &alignments, const Planes &guide,
                                     const NoiseModel &noise, const ZoomRegion *region = nullptr,
                                     std::vector<float> *coverage = nullptr,
                                     std::vector<std::vector<float>> *alignedMeans = nullptr);
// Each alternate frame's green moved onto the reference, averaged over 3x3.
std::vector<std::vector<float>> alignedGreenMeans(const std::vector<const BayerFrame *> &frames,
                                                  const std::vector<double> &exposureGains,
                                                  const std::vector<Alignment> &alignments);

// Lens shading gains per CFA phase (raster order), grid points spanning the
// full mosaic from the first to the last pixel.
struct ShadingGrid {
    int rows = 0, cols = 0;
    std::array<std::vector<float>, 4> phase;
    bool valid() const;
    float gain(int phase, double x, double y) const; // x, y in [0, 1]
};

// Detected faces as (left, top, right, bottom), normalised on the full
// sensor frame. The tone mapping keeps the largest in a natural brightness
// range: not blown by the shadow lift, not left dark against a bright sky.
using FaceRects = std::vector<std::array<float, 4>>;

// Extra final sharpening over the sensor frame, for a lens that is softer
// away from its best part (lens_sharpness_*.json); bilinear, rows from the top.
struct SharpnessGrid {
    int rows = 0, cols = 0;
    std::vector<float> extra;
    bool valid() const;
    float at(double x, double y) const; // x, y in [0, 1]
};

// How far a colour's strongest channel may reach above its brightness, as a
// share of the room there is up to white: unchanged up to `knee`, then ever
// less, never quite 1. A blue sky keeps its shades up to white this way,
// where a hard limit made its blue channel one flat 255.
inline float softHeadroom(float share, float knee)
{
    // Real skies and lamps ask for 2 to 4 times the room: the curve has to
    // still rise there (an exponential one is flat by then).
    const float over = std::max(0.0f, share - knee) / (1.0f - knee);
    return share <= knee ? share : knee + (1.0f - knee) * over / (1.0f + over);
}

struct FinishOptions {
    int cfa = 0;
    std::array<double, 4> wbGains{{1, 1, 1, 1}}; // Android order: R, G_even, G_odd, B
    std::array<double, 9> colorMatrix{{1, 0, 0, 0, 1, 0, 0, 0, 1}}; // camera RGB to linear sRGB
    const ShadingGrid *shading = nullptr;
    // Gain that restores the metered exposure (2^underexposure for bursts).
    double targetGain = 1.0;
    // Noise / signal at metered mid grey after merging (drives denoise and
    // sharpening strength).
    double relativeNoise = 0.0;
    // Noise standard deviation at black after merging (normalised units);
    // colour is faded out in shadows within a few times this level.
    double blackNoise = 0.0;
    double localToneMapping = 1.0; // 0 disables exposure fusion
    // Night mode: dark scenes are lifted up to 8x the metered exposure (3x
    // otherwise), towards a dusk-like key rather than daylight.
    bool night = false;
    // How far the highlight exposure may rise above targetGain. A lens
    // shading table that darkens the centre instead of only brightening the
    // corners (the bundled Jolla Phone 2 one: centre 0.45, corners 2) leaves
    // the whole frame that much darker than the camera's own rendering of
    // the metered exposure. The scene key lifts shadows and mid-tones
    // anyway, but highlights stayed down there: snow, fog and paper came out
    // grey. 1 / the table's centre gain; 1 = highlights stop at targetGain.
    double highlightRoom = 1.0;
    // Cool cast: strength (0..1) of the pull towards neutral when the
    // near-neutral part of the scene is bluish as a whole (snow and concrete
    // at dusk, beyond the camera's white balance range). 0 = off.
    double coolCast = 0.0;
    // Noise of the merged planes (variance = scale * signal + offset at the
    // captured exposure, normalised units); all zero when unknown. In night
    // mode it limits the lift for scenes with little light (nightLiftCap).
    NoiseModel mergedNoise;
    FaceRects faces;
    // Super-resolved green (superResolveGreen); its fine detail replaces the
    // demosaicked detail, scaled by detailStrength. Modified in place.
    std::vector<float> *detailGreen = nullptr;
    double detailStrength = 1.0;
    // Its coverage (superResolveGreen): the swap fades out where fewer than
    // two alternate frames contributed, since the reference alone has no
    // detail beyond the demosaic, only a different (checkered) sampling.
    const std::vector<float> *detailCoverage = nullptr;
    // Zoomed output: only this sensor crop, upscaled by its scale with the
    // learned RAISR filters (bilinear without them). detailGreen then has
    // the output size (superResolveGreen with the same region).
    ZoomRegion zoom;
    const Raisr::Filters *upscaleFilters = nullptr;
    double sharpening = 1.0;
    // Added to the sharpening where the lens is soft, less with noise.
    const SharpnessGrid *lensSharpness = nullptr;
    double chromaDenoise = 1.0;
    // Boost of medium colours; weak ones get more of it, strong ones and
    // skin less. Below 1 it applies evenly.
    double saturation = 1.125;
    double contrast = 0.3;
    // Tone refinements (off by default while being evaluated):
    // blackPoint maps the darkest 0.2% down to about 5/255 when the image has
    // no real blacks (lifted shadows look hazy otherwise); whitePoint lets
    // the brightest 0.5% reach about 230/255 when they stop short (indoors),
    // stretching only the upper tones; clarity adds local contrast at a
    // medium scale (5 px) in the mid-tones, noise-aware, for texture without
    // sharpening pixel noise.
    bool blackPoint = false;
    bool whitePoint = false;
    double clarity = 0.0;
    // Share of the short side the photo keeps (16:9 crop of a 4:3 frame:
    // 0.75), centred; the black and white points are measured there.
    double keptShortSide = 1.0;
};
struct FinishStats {
    double shortGain = 1, longGain = 1;
    double highlightLevel = 0, keyLevel = 0;
    // Night mode: signal-to-noise of the key after merging (-1 unknown) and
    // the largest lift it allowed.
    double keySnr = -1, nightLiftCap = 0;
    double faceLevel = -1; // linear, at the captured exposure; -1 without a face
    double faceBright = -1; // its 90th percentile, the lit side
    double faceOutput = -1; // the face's lit side after tone mapping (gamma)
    // Tone refinements applied: display black point (0 = none), white
    // stretch (1 = none), and the measured output extremes.
    double blackPoint = 0, whiteScale = 1, lowLevel = 0, highLevel = 0;
    // Cool cast correction: gains applied to red and blue (1 = none).
    // What decided it: the share of the bright half that is already
    // neutral, the share that has the common cast, and that cast (half the
    // log blue/red ratio, positive = bluish).
    double castRed = 1, castBlue = 1;
    double castNeutralShare = 0, castClusterShare = 0, castCool = 0;
    // Milliseconds per stage: mosaic, demosaic, chroma, tone, apply, sharpen.
    std::array<double, 6> stageMs{{0, 0, 0, 0, 0, 0}};
};
struct RgbImage {
    int width = 0, height = 0;
    std::vector<uint8_t> rgb;
};
RgbImage finish(const Planes &merged, const FinishOptions &options, FinishStats *stats);

// Night mode's largest shadow lift for a scene whose key (log-mean
// brightness) has signal-to-noise `keySnr` after merging: 8x from 4 up,
// below that 8x times the square root of keySnr / 4 (about 4x at 1), at
// least 1.25x. A scene with almost no light then stays dark instead of
// turning into lifted grain; < 0 (unknown) gives 8x.
double nightLiftCap(double keySnr);

// Cameras without RAW output (front, ultra-wide) deliver 8-bit YUV 4:2:0
// frames, captured with the ISP's noise reduction and sharpening off. They
// are display-referred (the ISP's tone curve applied), so the burst is merged
// as it is: luma as four 2x2 polyphase planes, chroma at half resolution, with
// the same tile alignment and Wiener merge as RAW bursts.
struct YuvFrame {
    int width = 0, height = 0; // even
    std::vector<uint8_t> data; // I420: Y plane, then U, then V
};
struct YuvOptions {
    double spatialDenoise = 1.0;
    // Brightness gain when the burst could not reach the metered exposure.
    double brightness = 1.0;
    double sharpening = 1.0;
    ZoomRegion zoom;
    const Raisr::Filters *upscaleFilters = nullptr;
    // Night mode: dark scenes are lifted up to 3x even when the frames
    // reached the metered exposure.
    bool night = false;
    FaceRects faces;
    // Tone refinements as in FinishOptions; saturation is a multiplier.
    bool blackPoint = false;
    bool whitePoint = false;
    double clarity = 0.0;
    double saturation = 1.0;
    double keptShortSide = 1.0;
    // The camera's own brightening (measureCameraCurve()), when the burst
    // had a frame at the metered exposure: replaces the sRGB model of the
    // frames for the brightness gain. Empty: sRGB, as for every camera that
    // applies burst exposures at once.
    std::vector<float> cameraCurve;
};
struct YuvStats {
    double rejection = 0, lumaNoise = 0, chromaNoise = 0, severity = 0;
    double faceLevel = -1;
    double blackPoint = 0, whiteScale = 1;
    // Share of the measured camera brightening applied (cameraCurve), -1 if none.
    double cameraLift = -1;
    // Milliseconds: align, merge, finish.
    std::array<double, 3> stageMs{{0, 0, 0}};
};
// How a camera brightens its own (tone-mapped) output: from the luma of a
// frame at the burst's exposure and one the camera took at a higher
// (metered) exposure of the same scene, a curve of 257 values over [0, 1]
// mapping the first to the second. Medians of 16x16 cell means, so small
// shake and noise do not matter. Empty if the frames do not cover enough of
// the range or the result is implausible.
std::vector<float> measureCameraCurve(const YuvFrame &captured, const YuvFrame &metered);
// frames[0] is the reference.
RgbImage renderYuvBurst(const std::vector<const YuvFrame *> &frames, const YuvOptions &options,
                        YuvStats *stats);

// Burst exposure plan from the metered (preview AE) exposure. Frames are
// captured underexposed so highlights survive; the tone mapper restores the
// metered brightness with targetGain = metered / captured exposure.
struct BurstPlan {
    int frames = 0;
    int64_t exposureNs = 0;
    int iso = 0;
    double targetGain = 1.0;
    double underexposureEv = 0.0;
    // Night mode on a tripod or a table (BurstScene::stillSeconds): long
    // frames, fewer of them.
    bool tripod = false;
    // The frames are to be taken with the camera's own exposure control,
    // locked (BurstScene::autoExposure); exposureNs and iso are the metered
    // ones.
    bool autoExposure = false;
};
// clippedFraction: share of preview pixels in the top histogram bin; only
// used where the scene has no RAW measurement (BurstScene::rawPeak).
// equalExposure: frames at the metered exposure (YUV bursts, whose tone
// curve is already applied, gain nothing from underexposure).
// night: night mode, for scenes too dark for the preview's auto exposure:
// all maxFrames frames (16 from the app), long (up to 1/3 s when held
// still), collecting up to 2 EV more light than metered; the renderer
// brightens further (FinishOptions::night). Still on a tripod or a table
// (gyroscope), frames of up to 1 s, about 10 s in all.
// Night mode on a tripod or a table: still this long by the gyroscope,
// frames of up to TripodMaxFrameSeconds, about TripodTotalSeconds of
// light in all (Night Sight uses frames of about a second there too).
// maxExposureNs still applies: 0.66 s on the Jolla Phone 2 main camera,
// whose driver takes no longer exposures (camera2DriverMaxShutterNs), so
// 15 frames there.
constexpr double TripodStillSeconds = 1.0;
constexpr double TripodMaxFrameSeconds = 1.0;
constexpr double TripodTotalSeconds = 10.0;
// What the viewfinder saw just before the shot; negative = unknown.
struct BurstScene {
    // Image motion (hand shake) in frame widths per second, and the share of
    // the frame moving on its own (subjects).
    double motion = -1.0;
    double subjectMotion = 0.0;
    // The same hand shake from the gyroscope (frame widths per second), and
    // how long the phone has been still (GyroMeter); negative = no
    // gyroscope. Night mode prefers it: in the dark the viewfinder's shift
    // estimate also measures noise.
    double gyroMotion = -1.0;
    double stillSeconds = 0.0;
    // Brightest detected face: mean luma (0..1) and clipped share in the
    // viewfinder.
    double faceLuma = -1.0;
    double faceClipped = 0.0;
    // The sensor's headroom, from a RAW frame measured in the viewfinder
    // (the bridge's capture-raw-meter) and scaled to the metered exposure:
    // the brightest 0.1% of the frame by its strongest channel, as a share
    // of the sensor's range (1 = clipped), and the share of clipped pixels.
    // Negative rawPeak = not measured: the viewfinder's clipped share
    // decides, as for YUV bursts.
    double rawPeak = -1.0;
    double rawClipped = 0.0;
    // The brightest 1%, same measure (negative = not measured): a lit wall
    // or a window, where the peak already follows a lamp. Night mode
    // exposes for it.
    double rawBright = -1.0;
    // How far (EV) above the metered exposure the reading was taken. Night
    // mode counts its headroom for a clipped reading from that exposure.
    double rawAboveMeteredEv = 0.0;
    // The metered exposure is the camera's own (no manual ISO or shutter
    // set), so its exposure control may take the frames (BurstPlan::
    // autoExposure). Some cameras' control reaches further than the manual
    // range they declare: the Jolla Phone's ultra-wide declares ISO 100-2400
    // and 100 ms at most and clamps manual requests to that, but meters a
    // dark room at ISO 15537, so its night bursts came out 2 EV dark.
    bool autoExposure = false;
};
// With a RAW measurement, where the brightest 0.1% of the frame is exposed
// to (share of the sensor's range), and how far above the metered exposure
// a burst may go for that (EV).
constexpr double RawPeakTarget = 0.7;
constexpr double RawOverMeteredEv = 0.5;
// A RAW meter reading from this share of the sensor's range on is clipped
// (the bridge's raw_meter.h counts clipped pixels from the same level).
constexpr double RawClipLevel = 0.97;
// A RAW meter reading (BurstScene::rawPeak, rawBright) taken at one
// exposure, for an exposure `ratio` times that. A clipped reading says only
// "at least this much" and stays clipped: a street at dusk measured clipped
// (2.5% of the pixels) and scaled by 0.89 read as 0.89, got 0.35 EV of
// headroom instead of 1.7, and its sky came out blown.
inline double scaledRawLevel(double level, double ratio)
{
    return level >= RawClipLevel ? std::max(1.0, level * ratio) : level * ratio;
}
// Puts a RAW meter reading into the scene, for a metered exposure `ratio`
// times the one it was taken at. More than half a stop apart it is ignored
// (the light changed since), but in night mode a clipped one still counts
// where the camera has since metered down to StaleClippedRatio of it: the
// view is the same (the caller checks that) and has something bright in it.
// Without it night mode went by the viewfinder and took 0.3 EV more than
// metered (real shots with a lamp in view, metered at 0.54 and 0.57 of the
// reading's exposure, came out blown).
constexpr double StaleClippedRatio = 0.35;
void applyRawReading(BurstScene *scene, double peak, double bright, double clipped, double ratio, bool night);
// Night mode collects up to 2 EV more than metered, but only as far as the
// brightest 1% of the frame stays below this share of the sensor's range:
// lamps may clip, a lit wall may not (real shots in a lit room clipped 3-5%
// of the frame, which rendered as grey and coloured patches).
constexpr double NightBrightTarget = 0.85;
// Night mode where even the highest ISO does not reach that exposure (the
// sensor's own noise is then as strong as the picture: a cellar at ISO
// 19200 had 6 levels of signal under 6 of noise per pixel): frames get
// longer instead, up to this many times what the blur budget allows for
// the hand speed measured at the shutter press. That reading is about the
// fastest the hand moves during the burst (11 real bursts: the typical
// frame moved a third as fast), the frames that did shake are weighted
// down in the merge (MergeOptions::frameBlur), and the denoising such a
// scene needs hides more blur than this adds. Twice the frame time doubles
// the signal over that noise; twice the frames only gains 1.4x. About
// NightHandheldSeconds of light in all then, in at least
// NightMinLongFrames frames, so the phone is not held for much longer.
constexpr double NightDarkBudgetFactor = 3.0;
constexpr double NightHandheldSeconds = 2.0;
constexpr int NightMinLongFrames = 8;
// RAW frames in normal photos, held by hand: no longer than this while the
// gain stays at or below HandheldGainIso, however steady the viewfinder
// looks. 16 of 56 real photos took 40-67 ms at ISO 200-800, where the hand
// blurred each frame by 2 pixels (gyroscope); merging removes the noise of a
// higher gain, not the blur within a frame. In dimmer light the gain stays
// at HandheldGainIso and the frames get longer, up to the blur budget.
constexpr double HandheldFrameSeconds = 1.0 / 30;
constexpr double HandheldGainIso = 1600.0;
// With motion known, each frame is as long as keeps the blur within about
// 1.5 pixels (2.5 in night mode, which has strong denoising): longer when
// the phone is held still, shorter when it moves, instead of the fixed
// ISO-based steps (HandheldFrameSeconds limits it for RAW frames by day). A
// bright or clipped face gets highlight headroom.
BurstPlan planBurst(int64_t meteredExposureNs, int meteredIso, double clippedFraction,
                    int64_t minExposureNs, int64_t maxExposureNs, int minIso, int maxIso,
                    int maxFrames, bool equalExposure = false, bool night = false,
                    const BurstScene &scene = BurstScene());

// Exposed for tests.
void fft16x16(float *re, float *im, bool inverse);
// As the merge runs it: four rows or columns at a time.
void fft16x16Forward(float *re, float *im);
std::vector<float> demosaic(const std::vector<float> &mosaic, int width, int height, int cfa);
std::vector<float> fuseExposures(const std::vector<float> &luma, int width, int height,
                                 double shortGain, double longGain);
// The same for an image a camera has already tone mapped (gamma-encoded
// luma): the long exposure is longCurve (luma at the captured exposure ->
// the camera's luma at the metered one, sampled evenly over [0, 1]).
std::vector<float> fuseCameraExposures(const std::vector<float> &luma, int width, int height,
                                       const std::vector<float> &longCurve);
double srgbEncode(double linear);
double srgbDecode(double encoded);

}
