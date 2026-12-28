# Denoiser ideas from Google's Pecan

Ideas for ProCam's learned denoiser and its surroundings, taken from Google's
Pixel Camera 11.3 (its "Pecan" denoiser and Night Sight). Each idea is labelled
with how strong the evidence for it is:

- **Observed**: read directly in Google's app code or model files.
- **Inferred**: a reading of names and code.
- **ProCam idea**: not taken from Google.

The analysis lives outside git in `gcam-research/GCAM-ML-MODELS.md`. Its section 6
has the full list of the facts behind these ideas.

## Done (2026-12-18)

Scores are on the 15 held-out bursts, as the model's weighted error against
the renderer's spatial denoise (geometric mean; negative is better). "k≥4"
means inputs merged from 4 or more frames, the closest to the app's real
5–16 frame merges.

1. **Residual scale 0.95** (Observed: Pecan multiplies its predicted noise
   residual by 0.95 by default before the inverse curve).
   - `train.py --residual-scale`; `--eval` scores it as an extra column.
   - Stored in `denoise.bin` (version 2) and applied in
     `MlDenoise::denoisePlanes`.
   - w8r, same weights: k≥4 improves from −8.2% to −10.2%; over all rows it
     goes from −1.5% to +1.1%, because the 1–2 frame inputs get worse.
   - **Shipped**: `src/calibration/denoise.bin` = w8r with scale 0.95, md5
     1a7fe6b1…. Not device-tested.
2. **sRGB-domain input** (Observed constants; Inferred formula, strong): the
   planes go through the sRGB curve before the network, and the noise std is
   multiplied by the curve's slope.
   - `train.py --transfer srgb`; the loss stays linear.
   - Stored in `denoise.bin` (version 2); `networkNorm` and `networkInput` in
     `src/mldenoise.cpp`.
   - Trained like w8r (width 8, 20k steps, `--by-frames --augment 0.25`), seeds
     2 and 1. Both are worse than w8r:

     | model | k≥4 | all rows | night k≥4 |
     |---|---|---|---|
     | w8r (identity) | −8.2% | −1.5% | −10.0% |
     | srgb seed 2 | −7.8% | +0.1% | −8.9% |
     | srgb seed 1 | −7.4% | +0.4% | −8.5% |

   - **Not shipped.** Models and logs are in `ProCam-data/models/pecan/`.
   - Possible reasons:
     - The w8 network already gets the per-pixel noise plane and is
       normalised per image, so it gains little from a curve.
     - The loss is weighted for the shadows.
   - Still worth trying with a wider network (w16) or a sqrt/Anscombe curve.

3. **Bigger model for night shots** (Observed: Google runs "Light" in
   daylight and "Heavy" at night).
   - Night mode uses `denoise-night.bin` if present and falls back to
     `denoise.bin` (`src/rawpipeline.cpp`; `MlDenoise::modelFrom` takes a
     file name).
   - **Shipped**: `src/calibration/denoise-night.bin` = w16r with scale 0.95
     (seed 2, otherwise w8r's settings; md5 adec8f1e…). Not device-tested in
     the app.
   - Scores with ×0.95 applied:

     | model | night k≥4 | day k=4 | all rows |
     |---|---|---|---|
     | w8r | −11.9% | −7.7% | +1.1% |
     | w16r | −12.5% | −9.6% | −0.1% |
     | w16 srgb | −11.4% | −8.3% | −1.1% |

   - So the night gain is small; the gain in daylight is larger.
   - sRGB on w16 is better on 1–2 frame inputs but worse on what the app
     uses, so it stays unused.
   - Phone GPU, 2048×1536 planes: w16 1.7 s (compute 1.3 s) against w8
     0.65 s. The first shader compile takes 10.4 s once; it is cached
     afterwards.
   - Host render of night burst 20261108_195826: the app picked
     `denoise-night.bin`. The result is slightly cleaner on walls; the
     whole-photo mean difference is 1.5/255.
   - Open:
     - w16 for daylight too (+1 s per photo).
     - Training a night model with night bursts weighted up.
     - Compiling the shaders ahead of time, before the first night shot.

## Not done yet

4. **Put noise back on faces.** After denoising, Pecan uses a skin mask
   ("Walnut") and a `skin_texture_noise_revert_factor`. We could do a fixed
   blend of about 20–30% of the removed noise inside face boxes.
   (Inferred from names; Google's formula wasn't decoded.)
5. **Grain after denoising.** PecanRunner has an `AddNoiseGrain` step after
   inference. A light, brightness-dependent grain could also hide the faint
   2-pixel green checker in mid-tones. (Observed step; strength unknown.)
6. **Gate or switch on merge health.** Pecan's selector counts a burst as bad
   if any of these holds:
   - base-frame SNR-to-HDR ratio < 0.6;
   - average merge factor of the night frames < 0.3;
   - fewer than 2 frames merged.

   A bad burst gets the heavy model, or no ML model at all. We could use
   `MergeStats` (`tileFrames`, rejection) over the whole image the same way,
   not only as the per-pixel noise input. (Observed)
7. **Denoise more in flat areas.** Pecan scales the noise channel by a
   decimated spatial "denoise strength map", and Night Sight has a stronger
   setting for sky. A low-texture mask could scale the correction.
   (Observed that the map exists; how Google builds it wasn't decoded.)
8. **Denoise after the night lift.** Google's newest handheld Night Sight
   (a diffusion model) denoises the final 8-bit image after tone mapping,
   not the raw merge. ProCam lifts night shadows up to 8× after the
   network. A light second pass after `finish()` might replace
   `shadowCleanup`. (Observed placement; using it in ProCam is a ProCam idea.)
9. **Size cut-off.** Pecan skips the daylight model when the image needs more
   than 4 tiles of 2048×1536, i.e. above about 12 MP. Use a similar limit if GPU
   time grows on larger frames. (Observed budget; the 50 MP fallback is
   Inferred.)

## Not worth copying

- The 200 MB night diffusion model needs Google's TPU.
- The 79-pixel tile border exists only because the TPU uses fixed-size
  tensors.
- Google's weights are compiled for the TPU and can't be read.

## Why w16 gains little (2026-12-18)

The analysis script is `ProCam-data/models/pecan/floor.py`.

- **Training loss**: w16 ends only 2% below w8 (0.000172 vs 0.000176), with
  4× the parameters. So the model is not overfitting, and not short of
  capacity on these targets.
- **Target noise**: measured by highpass energy on flat areas. It is 33–39% of
  the k≥4 scores and 8–13% of the k≤2 scores, so the percentages against the
  renderer understate real differences by about 1.5× at k≥4.
- **Corrected comparison**: as error against the clean image, in units of
  the input's noise.

  | | renderer | w8r | w16r |
  |---|---|---|---|
  | night k≥4 | 0.57 | 0.50 | 0.49 |
  | day k≥4 | 0.69 | 0.62 | 0.59 |

  w16 is still only 2% (night) to 5% (day) better.
- **Learning curve (2026-11-20)**: w8 plateaus by 26–52 bursts.
- **Conclusion**: more photos of the same kind won't help. The likely limits
  are:
  - the training targets: a k=8 input has a target from the other 8
    frames, which is as noisy as the input;
  - non-noise differences between the merges (alignment, robustness);
  - scene variety.
- **Next**: much cleaner targets, e.g. long bursts of static scenes on a
  tripod (32–64 frames, or a low-ISO tripod reference), and scenes the set
  lacks (faces, foliage, daylight texture).

## More photos (2026-12-18)

117 bursts from 20 Nov to 16 Dec were exported (`mltrain/export4.log`,
checks in `mltrain/check4.log`). 7 black ones (21 Nov, lens covered) are in
`EXCLUDED`, 11 varied ones joined `HELD_OUT` (now 26 bursts, 88 rows). The
training set grew from 78 to 177 bursts. The runs are in `ProCam-data/models/dec/`
(`summary.py` splits the eval logs into old/new and night/day groups).

Geometric mean against the renderer, 26 held-out bursts, ×0.95 column:

| model | bursts | steps | all | night k≥4 | day k≥4 |
|---|---|---|---|---|---|
| w8r (shipped) | 78 | 20k | −1.2% | −11.5% | −6.5% |
| w8, new data (2 seeds) | 177 | 20k | −1.0 / −1.3% | −10.7 / −10.9% | −5.7 / −6.1% |
| w8, new data | 177 | 40k | −1.3% | −11.5% | −6.5% |
| w16r (shipped, night) | 78 | 20k | −2.0% | −12.2% | −8.4% |
| w16, new data | 177 | 20k | −2.4% | −11.3% | −7.4% |
| w16, new data | 177 | 40k | −6.7% | −12.4% | −9.4% |
| w16, old data | 78 | 40k | −6.7% | −12.6% | −10.0% |

- The new photos did not help: the old 78 bursts trained for 40k steps do as
  well as all 177, even on the 11 new held-out bursts at k≥4 (−10.6% vs
  −10.5%). This confirms the plateau of the learning curve.
- w16 was undertrained at 20k steps; 40k helps mostly at k≤2, a little at
  k≥4 (night −12.2 → −12.6%, within seed noise of a few tenths).
- The bigger held-out set is the lasting gain: 26 bursts make 1-point
  differences readable.
- Not shipped: a 0.4-point night gain is not worth a new model file. The
  open lever is w16 for daylight photos too (day k≥4 −10.0% vs w8r −6.5%),
  at 1.7 s instead of 0.65 s per photo on the phone.

## Training targets carry the input's noise (2026-12-19)

Found with three tripod bursts (20261219_190833, _191002, _191048: night
mode, 15 × 0.66 s, ISO 299 / 5373 / 703). Exports, scripts, logs and the
test model are in `ProCam-data/models/tripod/`. The bursts are kept out of
`mltrain/` on purpose: they are the only ones with an independent truth.

- **The bursts are static**: drift under 0.25 px over 14 s, and the noise
  across frames matches the noise model within 2% (in 190833 about 6% of
  the frame has a changing light and is masked). So the plain mean of the
  frames an input did not use is a target that is independent of the input,
  and its noise is known and can be subtracted from a score.
- **`w` in `index.json` is about half its real value.** `w` is the share of
  the input's noise in the full merge. `build_index` measures it on pixels
  where the *full merge's* highpass is small, which selects on the very
  noise it measures.

  | k of 15–16 | `w` used | real share |
  |---|---|---|
  | 1 | 0.15 | 0.40 |
  | 2 | 0.18 | 0.54 |
  | 4 | 0.26 | 0.74 |
  | 8 | 0.47 | 0.93–0.96 |

  A mask from a blurred copy gives 0.37 / 0.50 / 0.66 / 0.85, and the same
  values on handheld bursts (`tools/west.py`), so every burst is affected.
- **Consequence**: the target `(y − w x) / (1 − w)` still holds about 30%
  (k=1) to 90% (k=8) of the input's noise, so the networks learned to leave
  noise in, and the held-out score rewards leaving it in.
- **Measured against the independent truth** (error left, as a share of the
  input's noise std; `tools/sweep.py`), ISO 5373:

  | k | renderer | w8r ×0.95 (shipped) | w8r ×1.75 | w8 retrained ×0.85 |
  |---|---|---|---|---|
  | 1 | 0.37 | 0.52 | 0.26 | 0.26 |
  | 4 | 0.59 | 0.56 | 0.38 | 0.37 |
  | 8 | 0.73 | 0.59 | 0.43 | 0.43 |

  ISO 703 behaves the same; ISO 299 gains less (k=8: 0.71 → 0.63).
  - The best residual scale for w8r and w16r is 1.5–2 on all 24 rows; 0.95
    is 3–4% worse than 1.0 on all of them. The earlier gain from 0.95 was the
    biased score.
  - "w8 retrained" = same recipe and data as `dec/w8d`, `w` corrected
    (blurred mask × 1.07), levels kept up to `w` < 0.8. It overshoots (best
    at ×0.8–0.9) and is no better than w8r scaled up.
  - No brightness shift and 97–100% of 9-px contrast kept at any setting
    (`tools/bias.py`).
- **So the earlier conclusions need a re-check**: the w8/w16 comparison, the
  plateau with more photos, sRGB input and the 0.95 scale were all judged
  with the biased score.
- **The merge leans on its reference**: 40% of the weight in a 15-frame
  merge of a static scene, which makes 5.4 effective frames of 15; 8 frames
  already give 4.7. A full merge therefore adds almost nothing beyond the
  8-frame level, and no weight can turn it into a clean target for k=8.
- **Next**:
  - Targets that are independent by construction: the aligned mean of the
    frames the input did not use, not the full robust merge.
  - Score every model on tripod bursts.
  - More tripod bursts: other scenes and daylight, and several shots in a
    row of the same scene for 30–60 frames of truth.
  - Open for the app: a merge that averages more when the gyro reports a
    tripod.

## Independent targets (2026-12-19, evening)

Six more tripod bursts (`20261219_221342` … `_221721`) and the first item of
the list above, done: `burstpairs` now writes, for every level below the full
merge, a target made only of the frames the level left out
(`k<N>_target.npy`, `k<N>_target_tiles.npy`), and `train.py` trains on those
(`--targets merge` is the old scheme). Export: `ProCam-data/mltrain-indep/`
(220 bursts, 57 GB; `mltrain/` is the old one). Scripts, logs, models and
crop sheets: `ProCam-data/models/indep/`.

- **The new bursts**: five are static and match the noise model
  (ISO 19200 ×16 at 1/15 s, not night mode; four night bursts at ISO 5373).
  `221649` had a light go out after its first frame: no truth, but a test
  for frame rejection (its targets fall back on the input everywhere).
  `221452`/`221523` and `221622`/`221721` are repeats of one scene; the
  phone moved 0.5 px between the first two and the light changed 3.5%
  between the second two, so a repeat is only a rough truth for the merge of
  all frames (`truth.py --twin`). The first two frames of a dark burst read
  about 0.2 DN lower than the rest.
- **How a target is built** (comments in `burstpairs.cpp`): the frames
  k … N−1 on the reference's grid, tile by tile, sub-pixel shift by a 16-tap
  windowed sinc with the kernel's known loss divided out per frequency; a
  frame that differs from the reference by clearly more than noise in a
  tile and band is left out there; where no frame is left the band is the
  input itself (the target asks for no change) and `train.py` gives it half
  weight.
- **The alignment's tile offsets are noise in flat areas.** On a tripod
  burst at ISO 5373 they average 5 plane pixels in a lit room and 20 in a
  dark one, each tile taking the offset that best matches the reference's
  noise; the affine motion model fitted to them is nonsense in the dark
  (`hasModel` with shifts of tens of pixels). A plain average of tiles
  placed that way carried 3–19% of the reference's noise and lost fine
  detail. The targets therefore use offsets rebuilt from the tiles with
  real structure only (`targetOffsets()`).
- **Checked against held-back frames** (`leak.py`, `transfer.py`, logs in
  `models/indep/logs/`): a target carries 0.5–2% of its level's noise on
  tripod bursts and all of the fine detail; on copies of tripod bursts with
  every frame moved by a known sub-pixel amount (`synth.py`) 1–4%, with
  ≥ 95% of the detail up to 0.9 of the planes' Nyquist frequency (the last
  tenth drops to 0.7–0.8 at ISO 5373).
- **The app's merge softens fine low-contrast detail** (same measurement,
  "the level kept"): an 8-frame merge keeps 83–85% at the planes' Nyquist
  frequency on a lit tripod scene, 60% above 0.4 Nyquist on the dark one,
  and 62–65% on the shifted copies. Causes: the noise-driven offsets above,
  and whole-pixel placement of detail too weak for the Wiener weights to
  protect. Networks trained on the new targets see soft inputs and sharp
  targets, so they also learn to give some of that back.
- **Models trained on the new targets**, scored against the truth on the
  eight static tripod bursts (`truth.py`; error left as a share of the
  input's noise std, geometric mean over the bursts; lower is better):

  | input | renderer | w8r ×0.95 (shipped day) | w16r ×0.95 (shipped night) | w8r ×1.5 | w8i40 | w16i40 |
  |---|---|---|---|---|---|---|
  | 1–2 frames | 0.42 | 0.54 | 0.54 | 0.33 | 0.28 | 0.27 |
  | 4 frames | 0.60 | 0.58 | 0.59 | 0.42 | 0.39 | 0.37 |
  | 8 frames | 0.73 | 0.61 | 0.62 | 0.48 | 0.44 | 0.43 |
  | all rows | 0.53 | 0.57 | 0.57 | 0.39 | 0.34 | 0.33 |

  - Against ProCam 1.5.1, which shipped w8r at scale 1.0 for day and night
    (2026-12-26, same bursts): w8r ×1.0 leaves 0.516 / 0.564 / 0.594 / 0.546
    (rows as above), so w8i40 leaves 45 / 32 / 25 / 37% less and w16i40
    47 / 34 / 27 / 40% less.
  - `w8i40`, `w16i40`: `train.py mltrain-indep --width 8|16 --steps 40000
    --by-frames --augment 0.25 --seed 2` (177 bursts; the nine tripod bursts
    are held out). Both are best at residual scale 1.0 on every row (0.9 and
    1.1 are worse): no correction factor is needed any more.
  - w16i40 is ahead on all eight bursts, most at low ISO (ISO 299, 8 frames:
    0.56 against 0.58; shipped 0.71–0.73). At 20000 steps w16 was behind w8
    (0.354 against 0.344) and darkened the darkest pixels by 3%; at 40000 it
    does not. For w8, 40000 steps equal 20000 (0.342 / 0.344).
  - The loss weight of the fallback parts of a target makes no difference
    (0, 0.5, 1: 0.344 / 0.344 / 0.345).
  - The merge of all 15 frames against the repeat burst (rough, see above):
    shipped 0.70, new 0.59.
  - No brightness shift, 9-px contrast kept (`bias.py`); crop sheets in
    `models/indep/view/final/` show smoother walls and shadows, lettering,
    seams and wood grain kept, no halos. Dark handheld shadows at ISO 18511
    come out very smooth: a matter of taste to judge on the phone; a
    residual scale below 1 brings grain back.
  - Model files: `models/indep/export-w8i40/` and `export-w16i40/`
    (`tst_mldenoise` passes on the host; the GPU's half-precision error on
    the bright ISO 411 test crop is 0.45 noise std at worst for w8i40, 0.22
    for w16i40, 0.15 for w8r).
- **In the app's tree since 2026-12-20** (uncommitted, not tried on the
  phone): `src/calibration/denoise.bin` = w8i40 and `denoise-night.bin` =
  w16i40, both at scale 1.0, and `restoreFineGrain()` after the network
  (`LearnedGrain` 0.15 in `rawpipeline.cpp`): 15% of what the network
  removed comes back, but only the part the four colour planes share once
  white balanced and only what a Gaussian of one plane pixel leaves out, and
  in night mode not in the shadows the cleanup clears. Against the truth
  (8-frame level, `grain.py`) that costs 0.4% (0.439 → 0.441) where applying
  85% of the correction costs 2.3% (0.449) and brings colour speckle back.
  Host renders of eight photos, shipped against new:
  `ProCam-data/models/indep/compare/index.html`.
- **Next**:
  - Try the two model files on the phone (night and day photos).
  - The alignment: do not move tiles that have no structure, and place
    weak detail by sub-pixel (the merge loses 15–40% of fine low-contrast
    detail to this, see above).
  - The 40% weight on the reference frame on a tripod (unchanged).
  - More tripod scenes, daylight too; when repeating a scene, use the timer
    so the phone does not move between shots.

## Merge and threshold changes (2026-12-20)

In the working tree (uncommitted; host-tested, not yet on the phone). New
export `ProCam-data/mltrain-steady/` (the merges changed), logs and the
retrained models in `ProCam-data/models/steady/`.

- **Alignment** (`steadyAlignment()` in `rawpipelinemath`, also used by
  `burstpairs`): tiles without clear structure take the motion of the tiles
  with structure around them (weighted median within four tiles, else an
  affine fit to all of them); tiles with structure keep their own offsets;
  the fit replaces the alignment's motion model. Typically 74% of a burst's
  tiles change offset.
- **Steady frames** (`MergeOptions::steadyStrength`): a frame within 0.1
  plane pixels of the reference all over (0.3: not at all) gets up to 8× the
  temporal strength, per tile and band only where its pooled difference to
  the reference is what noise gives. In the export exactly the eight static
  tripod bursts have steady frames, no handheld one.
- **Measured on tripod bursts** (`mergecmp.py`): an 8-frame merge is worth
  7.3–7.8 frames (was 4.4–4.7) and keeps 97–106% of the detail in the top
  tenth of the planes' frequency range (was 63–84%). A 15-frame tripod merge
  counts 14.4–14.7 frames in its typical tile (its own count; was 9.9, and
  measured 5.4). On shifted copies of tripod bursts (handheld-like, no
  steady frames) the top band rises from 0.62–0.65 to 0.72–0.75; the rest is
  whole-pixel placement, still open.
- **Against the truth, in units of one frame's noise std** (`truth.py
  --absolute`, 8 tripod bursts, 8-frame level): merge 0.456 → 0.364; with
  w16i40 0.197 → 0.182; all rows 0.215 → 0.207.
- **Retraining on the new merges changes nothing**: w8s40/w16s40 against
  w8i40/w16i40 on the new export: truth 0.214/0.207 against 0.214/0.207,
  held-out against the renderer −24.8/−26.7% against −25.0/−26.4%. The
  model files stay w8i40 and w16i40.
- **Open**: on the steady tripod merges both generations are best at
  residual scale 0.9 (8 frames: 0.174 against 0.181); the tripod bursts are
  not in the training set, and a network trained on handheld merges may
  restore softness that is not there. Needs tripod bursts to train on while
  keeping some to judge by.
- **Threshold** (`LearnedMinSeverity` 0.1, was 0.55; single frames at any
  ISO, was ≤ 150): `gate.py`, logs `models/steady/gate-*.log`. Below 0.55
  the networks beat the shrinkage on 30 of 30 held-out levels with a usable
  target (15–26% in weighted error), single frames on 34 of 34. The lowest
  severity with data is 0.09; full bursts in daylight at ISO 100 sit at
  0.19–0.29, so nearly every burst photo now takes the learned path.
- **Ultra-wide night bursts** (`capture-raw-burst-auto` in the bridge,
  `BurstPlan::autoExposure`): the camera clamps manual ISO to 2400 and the
  shutter to 100 ms (checked on the phone by brightness too) while its own
  exposure control goes to ISO 15537. A burst taken with that control left
  on and locked came out at the viewfinder's ISO 6526 / 60 ms in a test
  through the helper (manual: 2400 / 100 ms). The plan uses it when the
  camera meters beyond its manual range, the manual plan falls short and no
  manual ISO or shutter is set. Not yet tried from the app.
