<p align="center">
  <img src="icons/procam.svg" width="128" alt="ProCam icon">
</p>

<h1 align="center">ProCam</h1>

<p align="center">
  Computational photography for the Jolla Phone 2 on Sailfish OS.<br>
  Every photo is rendered on the phone from merged RAW bursts.
</p>

<p align="center">
  <a href="https://github.com/IvanVojtko/PROCam/actions/workflows/ci.yml"><img src="https://github.com/IvanVojtko/PROCam/actions/workflows/ci.yml/badge.svg" alt="CI"></a>
  <a href="https://github.com/IvanVojtko/PROCam/releases/latest"><img src="https://img.shields.io/github/v/release/IvanVojtko/PROCam?include_prereleases&label=release" alt="Latest release"></a>
  <a href="LICENSES/BSD-3-Clause.txt"><img src="https://img.shields.io/badge/license-BSD--3--Clause-blue" alt="License"></a>
</p>

---

ProCam brings phone-style computational photography to Sailfish OS. Instead
of saving the camera hardware's own processed JPEG, it captures RAW sensor
frames and renders them with its own pipeline, modelled on the published
HDR+ research: bursts are aligned and merged, noise is removed, highlights
are kept, and fine detail is rebuilt from the small shifts of your hand
between frames.

## Features

- **RAW rendering for every photo.** JPEG or RAW, HDR on or off: each shot is
  built from RAW16 sensor data with a noise model, highlight reconstruction,
  local tone mapping, lens shading correction and noise-aware sharpening.
- **Lens fix.** Straight lines stay straight: the lens distortion of each
  camera, measured once per phone model, is corrected in the viewfinder, in
  every photo and in videos (on by default; RAW and DNG files are never
  touched). See
  [tools/calibration/lens-distortion](tools/calibration/lens-distortion/README.md).
- **HDR bursts.** Up to 8 frames, aligned and merged, so skies keep their
  detail and indoor shots stay clean. Frames are kept short (1/60 s where the
  light allows) to avoid hand-shake blur.
- **Night mode.** A moon appears in the top bar when the scene is too dark.
  Tap it and hold still for a second or two: 8 long frames (up to 1/5 s)
  are merged and brightened to a natural, evening-like look.
- **Super-resolution and sharp 2x zoom.** Burst frames fill in real detail
  between the sensor pixels. The 2x zoom is rendered from the burst on a finer
  grid, sharpened with learned RAISR filters.
- **Front and ultra-wide cameras too.** They have no RAW output, so ProCam
  merges bursts of full-resolution YUV frames instead, with the camera's own
  smoothing switched off.
- **Panorama.** The PANORAMA tab: take the first photo with the phone upright
  and level, then turn left or right to the dots and each next photo is
  taken by itself. The overlap between photos (1/3, 1/2 or 2/3) is
  selectable; more overlap stitches small rooms better. Exposure and focus stay as the first photo had them; the
  check mark stitches the photos in the background into one spherical
  panorama, aligned on the photos themselves and evened out in brightness.
- **4:3 or 16:9 photos**, and optional RAW (RAW16 + JSON) and DNG files next
  to each JPEG.
- **A modern viewfinder.** Fullscreen preview, Photo/Video tabs (or swipe),
  tap to focus with a brightness slider, an instant thumbnail, and a capture
  queue so you can keep shooting while earlier photos are processed.
- **Normal and Pro modes.** Pro adds the live histogram, manual ISO, shutter
  and focus, white balance, RAW bracketing and more.
- **QR codes and documents.** A QR code in the viewfinder shows its link in a
  chip to open. A page, receipt or card seen from above is outlined; tap it to
  save a flattened, straightened photo of just the document.

## Where ProCam comes from

ProCam is a fork of **[RAWfish](https://github.com/Logic-gate/RAWfish)** by
Logic-gate and contributors. RAWfish is itself a fork of Jolla Camera that
did the hard groundwork: an Android Camera2 bridge running through libhybris,
RAW16 and DNG capture, metadata handling and manual controls. ProCam would not
exist without it.

### Why a new name

ProCam started as a set of improvements meant for RAWfish. Over time the
changes grew well beyond what fits in a pull request:

- a new RAW rendering pipeline that every photo goes through,
- burst capture with HDR, night mode, super-resolution and zoom,
- a redesigned camera interface,
- and a shift in focus from a RAW capture tool to a point-and-shoot camera
  that does the processing for you.

Rather than push a different direction onto the original project, it is
released as its own app with its own name, app ID (`com.procam`), settings
(`/apps/procam`), QML module (`com.procam.camera`) and Camera2 bridge library
(`libprocamcamera2.so`), so it installs side by side with RAWfish. RAWfish remains the place for its own goals; ProCam is the
computational photography branch of that family.

## Device support

| | |
|---|---|
| Phone | Jolla Phone 2 (2026) |
| System | Sailfish OS 5.1, aarch64 |
| Main camera | RAW16 bursts: HDR, night mode, super-resolution, 2x zoom |
| Front and ultra-wide | YUV bursts: HDR and night mode |

ProCam talks to the camera through Android's Camera2 API, so it depends on
what the phone's camera HAL exposes. Other Sailfish devices may need porting:
camera IDs, RAW support, preview orientation and metadata quality all vary by
device.

## Installation

1. Download the latest `procam-*.aarch64.rpm` from
   [Releases](https://github.com/IvanVojtko/PROCam/releases).
2. Install the package, either by opening it in the file manager or from a
   terminal:

   ```sh
   devel-su pkcon install-local procam-*.aarch64.rpm
   ```

Settings live in the app's menu and under **Settings → Apps → ProCam**.

## Using ProCam

| Control | What it does |
|---|---|
| **Photo / Video** | Tabs above the shutter; swiping the viewfinder switches too |
| **Normal / Pro** | Simple shooting, or full manual controls with a histogram |
| **HDR** | Merged burst for every photo (on by default) |
| **Moon** | Shown in dark scenes; turns night mode on for the next shots |
| **1x / 2x** | Zoom presets; 2x is a super-resolved crop, not a blurry upscale |
| **⋯ menu** | Timer, aspect ratio (4:3 / 16:9), RAW files, grid, Lens fix, advanced options |
| **Tap** | Focus and brightness at that point; drag the sun to adjust |
| **QR chip** | Shown under a QR code; opens its link (or shows its text) |
| **Document outline** | Shown around a page with the camera pointing down; a tap saves just the page, straightened |

## How the photo pipeline works

1. **Plan.** From the preview's exposure and how much of it is clipped,
   ProCam picks the number of frames, their exposure time and their gain.
   Frames are slightly underexposed so that highlights survive.
2. **Capture.** The frames are captured as RAW16 (or full-size YUV) with focus
   held still, while the preview keeps running.
3. **Align.** The sharpest early frame becomes the reference. The others are
   aligned to it with a coarse-to-fine tile search, sub-pixel refinement and
   a robust fit of the hand shake.
4. **Merge.** A frequency-domain Wiener merge on 16x16 tiles averages away
   noise and rejects moving objects, so they don't leave ghosts.
5. **Super-resolve.** Every green sample is placed at its true sub-pixel
   position, which recovers detail beyond the demosaic. The same step renders
   the 2x zoom.
6. **Finish.** Highlight reconstruction, lens shading, demosaic, colour,
   exposure fusion and sharpening produce the final JPEG. Night mode lifts the
   shadows further. With Lens fix on, the lens distortion is corrected last,
   before the crop to the photo's shape.

Rendering runs in the background at low priority, up to three photos queued.
Methods follow Hasinoff et al. 2016 (HDR+), Wronski et al. 2019
(super-resolution), Mertens et al. 2007 (exposure fusion) and Romano et al.
2016 (RAISR). No code or models from other camera apps are used.

The core is plain C++ in
[`src/rawpipelinemath.cpp`](src/rawpipelinemath.cpp), with file handling in
[`src/rawpipeline.cpp`](src/rawpipeline.cpp), and it runs on a desktop too:
see [Tests](#tests).

## How panorama works

Panorama mode is point and shoot: the user takes the first photo straight
ahead, then turns to dots on the horizon and each further photo is taken
automatically. A panorama can grow either way from where it started (centre,
then left, then right, in any order), so every photo can be framed and held
still on its own. Stitching runs afterwards in the background, on the photos
themselves; the sensors only have to be good to a few degrees.

The code is in [`src/capture/PanoramaSession.qml`](src/capture/PanoramaSession.qml)
(the session: sensors, photos, targets),
[`src/capture/PanoramaMath.js`](src/capture/PanoramaMath.js) (its arithmetic),
[`src/capture/PanoramaOverlay.qml`](src/capture/PanoramaOverlay.qml) (ring, dots
and hints), [`src/panoramastitcher.cpp`](src/panoramastitcher.cpp) (session
folders, the background job, files) and
[`src/panoramastitch.cpp`](src/panoramastitch.cpp) (the stitcher: plain C++ on
`QImage`, no OpenCV).

### Taking the photos

1. **Camera.** The PANORAMA tab uses the main camera at 1x, in portrait, 4:3,
   which gives the most picture above and below the horizon. HDR bursts,
   night mode, flash, RAW files, the focus check on RAW frames and the QR and
   document scanners are off:
   each photo is a single RAW frame rendered by the normal pipeline, so a
   photo is ready about 3 s after it is taken.
2. **First photo.** The shutter only works with the phone level: roll within
   ±5° and pitch within ±2.5°. Pitch is stricter because a first photo
   tilted down forces the user to raise the phone a long way to reach the
   dots. Level and not level have 30 % hysteresis so the hint doesn't flicker
   at the edge. The rotate/tilt icon in the ring shows which way to correct.
   The first photo fixes the exposure (ISO and shutter time) and focus for
   the whole panorama, so the photos match. With automatic exposure, the pair
   it was taken with is read from its JSON and set as a manual exposure for
   the others; a camera without manual exposure stays automatic. Zoom and
   camera switching are off.
3. **Targets.** The next photos are one step left of the leftmost photo and
   one step right of the rightmost. A step is the photo's width angle (the
   sensor's short side) times one minus the overlap. The overlap button (where
   the ultra-wide button is in photo mode) chooses 1/3, 1/2 or 2/3 before the
   first photo. 1/3 is enough for landscapes; in rooms, near objects shift
   between photos (parallax), and 1/2 or 2/3 leave the stitcher more to match
   and narrower seams. No more targets are offered once a further photo
   would complete a full turn. If the end photos still pass it (aimed a
   little outwards, or tilted), both ends show the same and the stitcher
   trims them to one turn.
4. **Auto capture.** A dot is taken when the phone is level, turning slower
   than 4°/s and the dot is within 3° of the ring's centre, held for 300 ms.
   "Hold still, capturing..." stays up until the frame is exposed.
5. **Done or cancel.** The check mark is disabled until two photos are taken,
   then always enabled, however the phone is held. The cross throws the
   photos away. Leaving the mode, the camera or the app ends the panorama
   (stitched with two photos or more, else discarded), because the turn can
   no longer be followed. The screen stays on while a panorama is begun.

The photos are kept in a hidden session folder next to the photos
(`.panorama-<time>/frame_0.jpg`, `frame_l1.jpg`, `frame_r1.jpg`...: 0 is the
first, `l`/`r` and the number count steps left and right of it), so they don't
appear in the gallery.

### Where the phone points

- **Pitch and roll** come from the accelerometer (gravity), as in
  RAWfish-ir's level.
- **Yaw** (the turn) comes from the gyroscope, integrated at 100 Hz. Each
  reading is projected on the accelerometer's "up", so the turn about the
  vertical is counted correctly even with the phone a little tilted. The
  accelerometer alone cannot measure a turn about the vertical.
- **Yaw at the exposure, not at the press.** A photo is exposed about
  250-300 ms after the shutter command, and the hand moves in between. In
  real tests that was up to 0.9° for the first photo, which the shutter tap
  moves most. The session
  keeps the last 12 s of yaw readings. When a photo is saved, its sensor
  timestamp (in its JSON sidecar, on the same boot-time clock as the gyroscope)
  gives the middle of its exposure, and the yaw there is the photo's. The
  first photo's exposure becomes yaw 0, and the dots are placed from it.
  Without a timestamp the yaw at the shutter is used.

### Stitching

[`PanoramaStitcher`](src/panoramastitcher.h) queues the panoramas and stitches
one at a time on a worker thread, with progress in the top bar ("Saving
panorama… 40%"). Each photo's focal length in pixels comes from the
camera's lens profile ([Lens fix](tools/calibration/lens-distortion/README.md),
the corrected focal length when the photo was corrected). Without a profile it
comes from the camera's reported field of view. The panorama is a spherical
(equirectangular) projection: longitude across, latitude up. This works for
wide sweeps and keeps the horizon straight.

1. **Align.** Every photo is projected onto the sphere at a small scale, and
   each neighbour pair is matched by normalised cross-correlation (NCC) of
   the high-passed brightness, searching around where the sensors put it:
   ±8° in yaw and ±4° in pitch at about 320 px tall, then refined at about
   720 px to a fraction of a pixel. Pairs are matched outwards from the first
   photo, which stays where the sensors put it: its pitch and roll are the
   accelerometer's horizon.
2. **Tilt (roll).** A shift cannot fix a tilt. A photo turned a degree about
   its lens is off by a few pixels sideways at the top and bottom of the tall
   overlap, in opposite directions, and leaves a slant or ghosting at the
   seam. A phone stopping after a turn was measured 3.6° off on the
   accelerometer. At the fine scale each photo's tilt is therefore searched
   within ±5° of the accelerometer's against its inner neighbour: 0.5° steps,
   then a least-squares parabola through 11 tilts 0.1° apart. A three-point
   parabola was too noisy (0.2-0.3° off). Each candidate only re-projects the
   overlap's columns, to keep it fast. A fine pass then settles yaw and
   pitch again.
3. **Even out brightness and colour.** One gain per photo and channel, from
   the mean colour of the overlaps (least squares kept near 1; Brown & Lowe
   2007 gain compensation). Exposure is already locked; this takes up
   what remains, such as vignetting and white balance.
4. **Draw.** The full-size panorama is drawn in strips of 256 columns, with
   only the photos under the strip in memory. Neighbours meet halfway
   between their centres and blend over a narrow band (at most 6 % of a
   photo's width) rather than across the whole overlap, so moving people
   and near objects are not doubled over a wide area.
5. **Stretch and crop.** The top and bottom of a spherical panorama are wavy
   (each photo bows towards the horizon at its sides). Each column is
   stretched vertically about the horizon by at most 5 %, smoothly along the
   panorama, to fill part of the waves, and the result is cropped to the
   largest rectangle with picture everywhere.

The result is saved as `<time>_pano.jpg` with the first photo's EXIF, and its
JSON sidecar gets a `panorama` report:

- per photo: the sensor and the solved yaw, pitch and roll, focal length and
  gains;
- per pair: correlation, whether it matched, and the yaw, pitch and roll it
  corrected;
- canvas, crop, stretch and timing.

The session folder is then removed, unless **Keep every burst frame** is on,
which keeps the photos for analysis. If stitching fails, nothing is lost: the
photos are saved as `<time>_pano_1.jpg`, `_pano_2.jpg`... from left to right.
On the Jolla Phone 2 a 3-photo panorama took about 2.4 s to stitch and a
5-photo one about 4.9 s.

A panorama survives ProCam being ended. Before each photo, `session.json` in
the session folder records the photos, their directions and (once complete)
the target name; it goes when the panorama is saved. At the next start a
folder that still has one is stitched as far as it was taken. A single photo
is saved as a photo, and so are the photos of a panorama whose stitching has
ended ProCam twice. A session in use, also by the lock screen camera, is
locked (`flock`) and left alone. This is in
[`src/panoramastore.cpp`](src/panoramastore.cpp), tested by
`tests/panoramastore.pro`.

### Decisions and their reasons

| Decision | Why |
|---|---|
| Point and shoot, centre first | Each photo is framed and held still, the panorama can grow either way, and it reuses the photo capture path |
| Gyroscope for yaw, accelerometer for pitch and roll | Gravity says nothing about a turn about the vertical; the accelerometer gives an absolute horizon the gyroscope would drift from |
| Exposure and focus locked at the first photo | Photos that match in brightness and sharpness; gain compensation only has to take up small differences |
| Single RAW frame per photo, no HDR or night mode | A merged burst takes longer, and moving hands between burst frames would blur the overlaps |
| Spherical projection | Handles wide and up to full-turn sweeps without stretching the ends; straight horizon |
| Alignment on the photos, sensors only as a starting point | The sensors are a few degrees off; seams need a fraction of a pixel |
| Minimum match correlation 0.15 | Rooms match right at low correlations (changing TV pictures, parallax); at 0.25, a correct match rejected at the coarse scale could not be found again at the fine one and the seam was doubled. A pair with nothing to match (sky, white wall) stays well below and keeps the sensors' place |
| Shift turned into a rotation about the overlap's middle | Turning yaw and pitch about the photo's own centre also tilts the picture at the overlap; chaining corrections as whole rotations showed false roll in outer photos |
| Narrow seam band | A wide blend doubles moving things and near objects across the whole overlap |
| At most 5 % stretch | Fills part of the wavy edges without visible distortion; the rest is cropped |
| Three overlaps, chosen by the user | Real tests: 1/3 stitches landscapes well, rooms showed seams that 1/2 and 2/3 fix |

**Limits.** Objects close to the camera shift between photos (parallax),
because the phone turns about the hand and not about the lens. They can stay
soft or slightly doubled at a seam at any overlap. Things that move between
photos can be cut at a seam. A pair with nothing to match keeps the sensors'
place, good to a degree or two.

**Debugging.** `~/Pictures/ProCam/procam-capture.log` logs every panorama
photo, e.g. `panorama photo index=1 yaw=36.43 shutter_yaw=36.10 pitch=0.17
roll=1.04`, and each stitch with its overlap. The `panorama` report in the
result's JSON shows what alignment corrected. With **Keep every burst frame**
on, the session folder with all photos and their sidecars stays for
re-stitching on a desktop. `tests/tst_panoramastitch.cpp` stitches synthetic
scenes with known sensor errors (see [Tests](#tests); build it like the
others, from `tests/panoramastitch.pro`), and `tests/panorama.js` covers the
session's arithmetic.

## Building

You need the [Sailfish SDK](https://docs.sailfishos.org/Tools/Sailfish_SDK/)
with the `SailfishOS-5.1.0.11-aarch64` target, and Android NDK r27 for the
Camera2 bridge.

```sh
# 1. The Android Camera2 bridge (libprocamcamera2.so)
ANDROID_NDK_HOME=~/Android/Sdk/ndk/27.2.12479018 sh sfos-camera2-bridge/scripts/build-android.sh

# 2. The RPM, as a shadow build so the source tree stays clean
mkdir -p build/sfos && cd build/sfos
ln -sfn ../../LICENSES LICENSES && ln -sfn ../../licenses licenses
sfdk -c target=SailfishOS-5.1.0.11-aarch64 build ../..
```

The package lands in `build/sfos/RPMS/`. The version comes from git: a
commit tagged `v1.4.0` builds `procam-1.4.0`, and any other commit gets the
latest tag plus branch, date and hash.

### Tests

The host tests need only Qt 5 (`qtbase5-dev`, `qtdeclarative5-dev-tools`) and
Node.js:

```sh
for t in tests/*.js; do node "$t"; done          # settings and capture flow
mkdir -p build/host-rawpipeline && cd build/host-rawpipeline
qmake ../../tests/rawpipeline.pro && make -j"$(nproc)"
QT_QPA_PLATFORM=offscreen ./tst_rawpipeline       # RAW pipeline on synthetic bursts
```

`tests/rawbracket.pro`, `tests/previewaids.pro`, `tests/previewsize.pro`,
`tests/panoramastitch.pro` and `tests/panoramastore.pro` build the same way.
The pipeline tests take a few environment variables:

| Variable | Effect |
|---|---|
| `RAWPIPELINE_DUMP_DIR=<dir>` | Saves the test images |
| `RAWPIPELINE_RENDER=<sidecar.json>` | Renders a capture from the phone on the desktop |
| `RAWPIPELINE_BENCH=<frames>` | Times a full-size burst |

## Continuous integration and releases

| Workflow | When | What |
|---|---|---|
| [CI](.github/workflows/ci.yml) | Every push and pull request | Host tests, then a test RPM attached to the run |
| [Release](.github/workflows/release.yml) | Manually, or on a `v*` tag | Tests, tag, RPM build and a GitHub release with checksums |

To publish a release, open **Actions → Release → Run workflow** and enter a
version such as `1.4.0`. The workflow tests the selected branch, creates the
tag `v1.4.0` only if the tests pass, builds the RPM and publishes the release
with generated notes. Pushing a tag yourself works too:

```sh
git tag -a v1.4.0 -m "ProCam 1.4.0" && git push origin v1.4.0
```

Versions with a suffix, such as `1.4.0-beta.1`, are published as
pre-releases.

## Project layout

| Path | Contents |
|---|---|
| `src/` | QML plugin: camera UI, settings, capture logic and the RAW pipeline |
| `src/capture/`, `src/settings/` | Viewfinder, controls and menus (QML) |
| `src/calibration/` | Lens shading profiles and the RAISR zoom filters |
| `sfos-camera2-bridge/` | Android Camera2 bridge (libhybris) and the Sailfish helper tools |
| `settings/` | Page under Settings → Apps → ProCam |
| `tests/` | Host tests (C++ and Node.js) |
| `tools/` | Lens shading and lens distortion calibration, RAISR training, icon generator |
| `rpm/procam.spec` | Package definition |

## Credits

- [RAWfish](https://github.com/Logic-gate/RAWfish) and its contributors, for
  the Camera2 bridge, RAW/DNG capture and everything ProCam builds on.
- [ric9k](https://forum.sailfishos.org/u/ric9k/summary), for smoothing out
  RAWfish's rough edges, valuable feedback and the lens shading calibration.
- Tadi, for RAW bracketing
  ([licenses/RawBracket-MIT.txt](licenses/RawBracket-MIT.txt)).
- Daniel Beer, for [quirc](https://github.com/dlbeer/quirc), which reads QR
  codes in the viewfinder ([licenses/quirc-ISC.txt](licenses/quirc-ISC.txt)).
- [mjun](https://forum.sailfishos.org/u/mjun/summary) for lens distortion correction
  and panorama mode.
- Jolla, for Jolla Camera.

## AI usage

Like RAWfish, ProCam is developed with substantial AI assistance (research,
debugging, code generation and review). Changes are checked with the host
tests and on the phone before release. Contributions, AI-assisted or not, are
welcome under the [AI Usage Policy](AI_USAGE_POLICY.md).

## License

BSD-3-Clause, inherited from Jolla Camera and RAWfish; the original copyright
notices are kept in every file. RAW bracketing is MIT-licensed
([licenses/RawBracket-MIT.txt](licenses/RawBracket-MIT.txt)), quirc
(`src/3rdparty/quirc`) ISC-licensed
([licenses/quirc-ISC.txt](licenses/quirc-ISC.txt)). Full texts are
in [LICENSES/](LICENSES) and [licenses/](licenses).
