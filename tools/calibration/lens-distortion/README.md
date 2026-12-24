<!--
SPDX-FileCopyrightText: 2026 Ric9k and the RAWfish-ir contributors
SPDX-FileCopyrightText: 2026 ProCam Contributors
SPDX-License-Identifier: BSD-3-Clause
-->

# Lens distortion correction

Phone lenses bend straight lines, the wide ones most: the edges bow out and
the corners are pulled in. ProCam corrects this with a measured *lens
profile* of each camera, so straight lines stay straight in the viewfinder
and in the photos.

The correction comes from [RAWfish-ir](https://github.com/Logic-gate/RAWfish)
(its "Lens fix", branch `indraw`): the same model, the same profiles and the
same calibration script, fitted into ProCam's viewfinder and RAW pipeline.

## Using it

**Lens fix** in the ⋯ menu, on by default. It is offered for every
camera this phone has a lens profile for (the Jolla Phone 2's three cameras);
elsewhere it is not shown and nothing is corrected.

- The picture is cropped by 1 to 3 % so that no corner is left empty; the
  viewfinder shows exactly what the photo will.
- A tap focuses where the finger is, and the QR code chip and the document
  outline sit on the corrected picture.
- Videos are corrected too, except at 60 and 120 fps and in slow motion
  (the camera's slow-motion pipeline, which does not stabilize either). With
  video stabilization on, only on cameras whose profile has the
  stabilization crop (step 6 below; the Jolla Phone 2's three have). If the
  correction cannot run, the video is recorded uncorrected and the
  viewfinder shows it so.
- RAW and DNG files are never corrected: a raw developer gets the sensor's
  data as it is.

## How it works

### The profiles

One JSON file per phone model and camera:
`lens_distortion_<model-slug>_camera<ID>.json`. The model slug is the phone's
name as ProCam writes it into the photos (DeviceInfo's pretty name, e.g.
"Jolla Phone 2026"), lowercased, every other character run as `-`, exactly
as for the lens shading files (`src/calibration/README.md`).

ProCam looks for it, in this order:

1. `~/.local/share/com.procam/procam/device-profiles/lens-distortion/` on
   the phone, for trying a new profile without rebuilding (the folder is
   created by the app);
2. `src/calibration/`, installed with the app.

In each, the phone's exact slug first, then its shorter forms at each `-`
(a file named `phone-model` also serves a phone named
`phone-model-dual-sim`).

The file holds OpenCV's camera matrix and distortion coefficients for one
frame of the camera (`width` x `height`, its full 4:3 frame) in OpenCV's
rational model `[k1, k2, p1, p2, k3, k4, k5, k6]`; everything else in it
(the fit's error, the samples) is for people. The format is RAWfish-ir's
(`"format": "rawfish-ir lens distortion 1"`): the files are the same in
both apps.

One optional value is ProCam's own: `video_stabilization_crop`, how much
more the camera crops its video frames with stabilization (EIS) on, e.g.
`1.162`. The stabilizer keeps a margin of the sensor free to move the
picture against shake, so a stabilized frame shows a smaller middle part of
the lens. The camera does not report it (its results give the whole frame),
so it is measured once per camera (step 6). Without it, videos with
stabilization on are not corrected: corrected as if they showed the whole
frame, their corners would be stretched.

### One model for every frame

The profile is bound to the camera's active array (the bridge reports its
size), and every frame the camera makes (the viewfinder at any zoom, a RAW
or YUV burst, a 16:9 photo, the 2x zoom's crop) shows a known rectangle of
that array. So one profile corrects all of them, with one corrected
geometry: a distortion-free camera with square pixels, the same optical
centre, and the narrowest focal length at which no corner of the frame is
left empty.

### Where the correction runs

| What | Where | How |
|---|---|---|
| The viewfinder | GPU (`src/previewnode.cpp`) | The frame is drawn as a grid of 32 x 24 cells whose texture coordinates are where the lens drew each point; YUV and RGB frames alike, no CPU copy. |
| Taps, QR code, document outline | `Camera2Preview::mapToSensor`, `mapFromFrame` | A point of the corrected picture is mapped back to where the lens drew it, and the other way round. |
| Photos (HDR, night, YUV bursts, single RAW frames) | `RawPipeline::renderImage` | On the rendered frame, after ProCam's finishing and before the crop to the photo's shape and the rotation; Catmull-Rom resampling on every core. |
| RAW brackets, the other render engines, the camera's JPEG | `src/rawbracket.cpp`, `src/declarativecameraextensions.cpp`, `src/camera2preview.cpp` | The same, before the rotation. A camera JPEG whose pixels the driver turned upright is left uncorrected. |
| The instant thumbnail, a photo saved from the viewfinder | `Camera2Preview::correctedRgbFrame` | The viewfinder frame, corrected on the CPU. |
| Document scans | `Camera2Preview::documentPhotoCorners` | The outline is mapped onto the corrected photo before the page is flattened. |
| Videos | GPU, in the camera bridge (`sfos-camera2-bridge/android/video_lens.c`) | The camera renders into an image reader instead of the encoder; a thread of the bridge draws each frame through the same grid into the encoder's surface, with Catmull-Rom sampling and the frame's own time stamp. The app sends the profile (`--video-lens`); the bridge says whether it runs (`video-stream ... lens=1`), and only then is the Video viewfinder corrected. With stabilization on, the profile's `video_stabilization_crop` is added to the zoom (the app sends it as the 15th number of `--video-lens`; 0: not measured, then nothing is corrected), for the Video viewfinder too, whose frames the camera stabilizes alike. Not at 60 or 120 fps or in slow motion (the camera's slow-motion sessions take only the encoder's surface). |
| RAW, DNG | none | |

The setting travels with each photo (`"lens_correction": true` in its
capture details), so a photo rendered in the background is corrected as the
viewfinder was at the shot; the photo's details then record the profile
used (`raw_pipeline.lens_correction`).

The model and its remapping are plain C (`src/lensdist.h` and
`src/viewfield.h`, taken from RAWfish-ir, `lensdist.h` with a locale-independent number parser; `src/lensremap.h` for
ProCam's RGB images), `src/lenscorrection.cpp` finds the profiles and runs
the correction.

Measured on the Jolla Phone 2's wide camera, 1080p at 30 fps (December
2026): every frame corrected at the full frame rate; points of the
corrected video where the model puts them within 0.5 px (median, 1500
features matched between a corrected and an uncorrected recording); about
three quarters of the uncorrected video's fine detail (the resampling). Two
things found on the way, in `video_lens.c`: the reader's buffers must also
be marked for an encoder, or the camera processes them as viewfinder frames
(a third of the detail); and the GPU reads their limited-range YUV as full
range, which the shader expands back (`SFOS_LENS_RANGE=full` turns that off
for a driver that does it itself).

Video stabilization, measured on the same phone (December 2026; clips of a
still scene, the phone on a table, EIS on against off): the stabilized frame
is the plain one enlarged around its centre, nothing else (they agree within
0.3 to 0.9 px after a plain scaling, as far out as features matched; no
turn, no warp), by
1.173 (main camera), 1.188 (selfie) and 1.162 (wide), the same at 720p and
1080p within 0.01, and for the viewfinder's frames. Measured again on 18
December 2026: the selfie and wide cameras gave 1.184 and 1.162 (three runs
at 1080p and one at 1440p each, within 0.003; the profiles have these). The
main camera gave 1.176 in daylight (the same four runs, within 0.005) but
1.200 in a dim room (1080p, ISO 1600), for the recording and the viewfinder
alike: the profile has 1.200. Why the two differ is not known (the light,
or the stabilizer's margin changing between sessions). The camera's results
report the whole frame all the while. Corrected as if it showed the whole
frame, a stabilized wide video is off, by the model, by under 1 px in its
middle, about 8 px (1080p) at 70 to 90 % of the way to the corners, and
about 50 px in the corners: the stretching seen before the crop was known. The stabilizer's own shifts against shake are
not known either; the crop is taken as centred.

`tests/lensdist_test.c` tests the model and the remapping on a PC with
every shipped profile (CI: "Lens distortion correction").

## Calibrating a camera

For maintainers adding a phone or a camera, on a PC. The result is one
profile file, committed and shipped with the app: users never calibrate
anything. The method is OpenCV's camera calibration; a good introduction:
<https://automaticaddison.com/how-to-perform-camera-calibration-using-opencv/>.

### 1. Print the chessboard

[lens-calibration-pattern.png](lens-calibration-pattern.png): 10 x 7
squares (9 x 6 inner corners) on A4, what the script expects by default
(`--board 7x10`). Glue it to something flat: a sheet that wrinkles or lifts
spoils the calibration. Measure one square's side (give it with
`--square-mm`; 23 mm by default). It sets only the scale, not the
distortion, but give the real value.

### 2. Take the photos

With ProCam, of the board on a flat surface, from different angles and
distances: 15 to 30 photos per camera (at least 10 usable).

- **Lens fix off** in the ⋯ menu, zoom **1x**, aspect ratio **4:3**.
  The script skips photos taken with Lens fix on or zoomed.
- **Cover the corners and the edges of the frame**: the distortion is
  strongest there. Photos where the board fills the frame, and photos with
  the board in each corner and along each edge.
- Vary the angle (up to 30-45 degrees) and the distance. The whole board
  need not be in the frame, but all 9 x 6 inner corners must be.
- **Sharp photos**: good light (ISO 400 or less), the phone held still or
  resting on something, no reflections on the paper. HDR may stay on (its
  merge keeps the reference frame's geometry); night mode off.
- Portrait or landscape: either. ProCam turns the pixels upright and notes
  how in each photo's capture details; the script turns them back.

Examples, the Jolla Phone 2's wide camera (shrunk):

| | | |
|---|---|---|
| ![fills the frame](examples/wide-sample-1-fills-frame.jpg) | ![off centre](examples/wide-sample-2-off-centre.jpg) | ![along an edge](examples/wide-sample-3-edge.jpg) |
| the board fills the frame: the corners are covered | off centre, close to the edges | along one edge |
| ![bottom half](examples/wide-sample-4-bottom.jpg) | ![tilted, landscape](examples/wide-sample-5-tilted.jpg) | ![strong angle](examples/wide-sample-6-angle.jpg) |
| in the bottom half | tilted, landscape | a strong angle |

### 3. Copy them to the PC

One folder per camera:

```sh
mkdir -p samples/wide
scp 'defaultuser@<phone-ip>:Pictures/ProCam/2026*.jpg' samples/wide/
```

Python 3 with OpenCV and NumPy is needed on the PC (never on the phone):

```sh
python3 -m venv venv
venv/bin/pip install opencv-python numpy
```

### 4. Run the script

From the repository's root:

```sh
venv/bin/python tools/calibration/generate_lens_distortion.py --name wide samples/wide
```

The phone's name comes from the photos' Exif Model and the camera id from
their capture details (`--model` and `--camera-id` when the photos have
neither, e.g. photos from another app). It finds the board in every photo (a
few minutes for 30 photos), fits the model and writes
`src/calibration/lens_distortion_<model-slug>_camera<ID>.json`. The output
for the Jolla Phone 2's wide camera (the shipped profile; 18 photos taken
with ProCam, the profile written to a scratch folder, `<out>`, given with
`--out`):

```sh
venv/bin/python tools/calibration/generate_lens_distortion.py --name wide --out <out> samples/wide
```

```
[Jolla Phone (2026), camera 2 (wide)]
    no chessboard found in 20261217_162916.jpg
    no chessboard found in 20261217_162944.jpg
    no chessboard found in 20261217_162953.jpg
    samples/wide: 15/18 photos usable, size 4096x3072
    reference frame: 4096x3072
    dropping outlier samples/wide/20261217_163052.jpg (7.26 px, median 2.09 px of the reference)
    dropping outlier samples/wide/20261217_163105.jpg (8.63 px, median 2.09 px of the reference)
    model: rational k1,k2,k4,k5
    fx 1762.0  fy 1760.2  cx 2043.3  cy 1522.9
    dist [-0.65677  0.19601 -0.00011  0.00042  0.      -0.68701  0.21884  0.     ]
    RMS reprojection error: 2.396 px of 4096x3072
    corner precision (each corner against its neighbours, no model): median 1.02 px
    WARNING: the corners are found imprecisely (over 1 px): the photos are blurred or noisy. Retake them in good light (ISO 400 or less), the phone still (a fast shutter, or a support)
    samples/wide: 13 photos, RMS 2.39 px of its own 4096x3072, reaches 94% of the centre-to-corner distance
    all together reach 94% of the centre-to-corner distance
    written: <out>/lens_distortion_jolla-phone-2026_camera2.json
    to try it on the phone: copy it to ~/.local/share/com.procam/procam/device-profiles/lens-distortion/ and open the camera again
```

How to read it:

- **no chessboard found**: the board was not found whole in that photo
  (cut off, blurred, a reflection); the photo is left out. A few are normal.
- **dropping outlier**: a photo that fits more than twice as badly as the
  median (a lifted sheet, a blurred photo) is left out. One or two are
  normal; many mean the board is not flat.
- **RMS reprojection error**: how far the model puts the corners from where
  they were found. With sharp photos expect about 1 px or less. It is only
  as good as the corners themselves: read it with the next line.
- **corner precision**: how precisely the corners were found, with no lens
  model (each corner against where its 8 neighbours put it). Well under
  1 px for sharp photos; above 1 px the script warns, and names the photos
  over 2 px: retake them. The example's photos were taken hand-held in dim
  light (ISO 4000 to 6500, 1/20 to 1/17 s), which is why its RMS is over
  2 px; the correction is still good to the eye, but a retake in good light
  gives a fit of about a pixel.
- **reaches N %**: how far into the corners the photos go. Aim at 90 % or
  more; below 85 % the script warns.
- **every model folds back inside the frame**: the corners are not covered
  well enough; take more photos there.

`--debug DIR` writes every photo with the corners found drawn on it (green
the inner corners, blue the outer corners of the border squares, which matter
most on a wide lens):

![corners found](examples/wide-sample-1-corners.jpg)

`--out FILE.json` writes elsewhere, `--reference WxH` sets the camera's full
frame when no photo is of the largest 4:3 size, `--help` lists the rest.

### 5. Check it

Copy the file to the phone's user folder, which wins over the installed one,
open the camera again, and take a photo with Lens fix on of a scene with
straight lines near the edges:

```sh
scp src/calibration/lens_distortion_jolla-phone-2026_camera2.json \
    'defaultuser@<phone-ip>:.local/share/com.procam/procam/device-profiles/lens-distortion/'
```

Straight lines must come out straight into the corners, with no empty
corners:

| Before | After |
|---|---|
| ![before](examples/wide-before.jpg) | ![after](examples/wide-after.jpg) |

Delete the copy afterwards, or it keeps overriding the installed profile.

### 6. Measure the video stabilization crop

Only for cameras that record video with stabilization (EIS). With Lens fix
**off** and the phone on something steady, facing a still scene with detail
everywhere (not a blank wall), record two short videos with the same camera
and video size, a few seconds each: one with stabilization on, one with it
off. Then:

```sh
tools/calibration/generate_lens_distortion.py --stabilization-crop \
    eis-on.mp4 eis-off.mp4 src/calibration/lens_distortion_jolla-phone-2026_camera2.json
```

It matches five frames of the stabilized clip against the plain one and
writes their median crop into the profile (`video_stabilization_crop`).
The output for the Jolla Phone 2's wide camera (the clips named
`eis-on.mp4` and `eis-off.mp4`, 1080p). Each frame's line shows the crop,
the matches, how well a plain scaling fits them (residual: under 1 px),
and whether the picture turned or moved:

```
[stabilization crop: eis-on.mp4 (EIS on) against eis-off.mp4 (EIS off)]
    frame 1: crop 1.1619, 127 matches, residual 0.40 px, turned -0.02 deg, centre moved +0.6,-0.5 px
    frame 2: crop 1.1621, 134 matches, residual 0.41 px, turned -0.00 deg, centre moved +0.6,-0.5 px
    frame 3: crop 1.1622, 146 matches, residual 0.36 px, turned -0.00 deg, centre moved +0.6,-0.5 px
    frame 4: crop 1.1621, 131 matches, residual 0.37 px, turned -0.00 deg, centre moved +0.6,-0.5 px
    frame 5: crop 1.1622, 145 matches, residual 0.41 px, turned -0.01 deg, centre moved +0.6,-0.5 px
    video_stabilization_crop: 1.162
    written: src/calibration/lens_distortion_jolla-phone-2026_camera2.json
```

The frames must agree within 0.005, or it stops: the phone moved, or the
scene did. A new run of step 4 keeps the value measured before.

### 7. Commit

Commit the new or updated `src/calibration/lens_distortion_*.json`. The
package installs every file of that folder, and CI checks each profile (it
must parse and correct the full frame, 16:9 and the viewfinder without
empty corners). The sample photos are not committed.

## Troubleshooting

| Symptom | Cause, remedy |
|---|---|
| `no chessboard found` in most photos | blurred or dark photos, inner corners outside the frame, or another board: give `--board` |
| `skipping ...: taken with Lens fix on` / `zoomed` | retake with Lens fix off at 1x |
| `skipping ...: its pixels are turned against the frame` | photos from another app, or edited: their capture details do not say how they were turned |
| `the photos do not say one camera id` | photos of several cameras in one folder, or photos from another app: one folder per camera, or `--camera-id` |
| `no Make / Model in the photos' Exif` | photos from another app: give `--model` as ProCam names the phone (the `model` of a ProCam photo's capture details) |
| `too few frames matched` / `the frames disagree` (step 6) | a blank or moving scene, or the phone moved: a still scene with detail, the phone on something steady |
| `crop ... is not from 1 to 2` (step 6) | the clips swapped (stabilized first), or of different cameras |
| Videos with stabilization on are not corrected | the profile has no `video_stabilization_crop` (step 6); the log says `video-lens off stage=stabilization-crop-unknown` |
| Lens fix is not in the menu | no profile for this camera: check the file's name (`lens_distortion_<model-slug>_camera<ID>.json`) and the log line `lens-correction camera ...` |
