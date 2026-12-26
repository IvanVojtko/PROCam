#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 ProCam Contributors
# SPDX-License-Identifier: BSD-3-Clause
"""Fits src/calibration/noise_profile_<model>_camera<ID>.json from RAW bursts.

    generate_noise_profile.py --out <dir> <folder with *_burstN.json/.raw16>

Any bursts will do (settings: keep all burst frames), the more ISO values the
better; tripod and flat subjects are cleanest. In each burst the noise is half
the variance of the difference of two frames, in the parts of the picture that
two OTHER frames show to be flat, so that neither texture nor the choice of
the flat parts gets into it. All in the renderer's units: (pixel - black) /
(white - black), before lens shading.

    variance(x) = scale * e * x + A + C * e + B * e^2,  e = min(gain * ISO, cap)

`gain` belongs to the sensor's mode (--modes). The Jolla Phone (2026) main
camera has twice the noise variance up to ISO 200 and in frames of 0.66 s and
longer than elsewhere, and does not amplify any further from about ISO 12400.
--modes: gain:min_iso:max_iso:min_ms:max_ms, separated by commas.

Half the bursts are fitted and the other half checked before the final fit
over all of them. Needs numpy.
"""
import argparse, glob, json, math, multiprocessing, os, re, sys
import numpy as np

MODES = "2:0:205:0:340,1:205:1e9:0:340,2:0:1e9:600:1e9"


def frames_by_burst(folder):
    bursts = {}
    for path in glob.glob(os.path.join(folder, "*_burst*.json")):
        if os.path.exists(path[:-5] + ".raw16"):
            bursts.setdefault(re.sub(r"_burst\d+\.json$", "", path), []).append(path)
    return sorted(bursts.items())


def load(path, m):
    stride = m["row_stride"] // 2
    raw = np.fromfile(path[:-5] + ".raw16", dtype="<u2").reshape(-1, stride)[:m["height"], :m["width"]]
    black, white = m["black_level_pattern"], m["white_level"]
    return [(raw[y::2, x::2].astype(np.float32) - black[2 * y + x]) / (white - black[2 * y + x])
            for y in (0, 1) for x in (0, 1)]


def high_pass(x):
    return x[1:-1, 1:-1] - 0.25 * (x[1:-1, :-2] + x[1:-1, 2:] + x[:-2, 1:-1] + x[2:, 1:-1])


def blocks(x, size=16):
    h, w = (n - n % size for n in x.shape)
    return x[:h, :w].reshape(h // size, size, w // size, size).swapaxes(1, 2).reshape(h // size, w // size, -1)


def measure(item):
    stem, paths = item
    try:
        shots = sorted(((json.load(open(p)), p) for p in paths), key=lambda s: int(s[0]["sensor_timestamp_ns"]))
        shots = [s for s in shots if s[0].get("format") == "RAW16"][:5][-4:]
        if len(shots) < 4:
            return None
        planes = [load(p, m) for m, p in shots]
    except (ValueError, KeyError, OSError) as error:
        print("skipped", stem, error, file=sys.stderr)
        return None
    signal, variance = [], []
    edges = np.exp(np.linspace(math.log(3e-4), math.log(0.45), 23))
    for a, b, c, d in zip(*planes):
        other = 0.5 * (c + d)
        level = blocks(other[1:-1, 1:-1]).mean(2)
        flatness = blocks(high_pass(other)).var(2)
        noise = (blocks(high_pass(a - b)) ** 2).mean(2) / 2 / 1.25
        usable = np.maximum(blocks(a[1:-1, 1:-1]).max(2), blocks(b[1:-1, 1:-1]).max(2)) < 0.9
        for low, high in zip(edges[:-1], edges[1:]):
            here = usable & (level >= low) & (level < high)
            if here.sum() < 60:
                continue
            here &= flatness <= np.quantile(flatness[here], 0.2)
            signal.append(float(level[here].mean()))
            variance.append(float(noise[here].mean()))
    m = shots[0][0]
    return {"stem": os.path.basename(stem), "iso": m["iso"], "ms": float(m["exposure_time_ns"]) / 1e6,
            "signal": signal, "variance": variance, "size": [m["width"], m["height"]],
            "camera": (m.get("model", ""), str(m.get("camera_id")))} if signal else None


def predicted(q, iso, x):
    scale, a, c, b, cap = np.exp(q)
    e = np.minimum(iso, cap)
    return scale * e * x + a + c * e + b * e * e


def fit(bursts):
    iso = np.concatenate([[b["gain"] * b["iso"]] * len(b["signal"]) for b in bursts])
    x = np.concatenate([b["signal"] for b in bursts])
    y = np.concatenate([b["variance"] for b in bursts])
    w = np.concatenate([[1 / len(b["signal"])] * len(b["signal"]) for b in bursts]) / len(bursts)
    # Absolute log error: bursts where something moved only add variance and
    # must not pull the fit.
    cost = lambda q: float((w * np.abs(np.log(predicted(q, iso, x) / y))).sum())
    q = np.log([3e-7, 2e-7, 3e-10, 2e-13, 12000.0])
    best, step, rng = cost(q), 0.3, np.random.default_rng(1)
    while step > 1e-4:
        improved = False
        for direction in list(np.eye(5)) + [rng.normal(size=5) for _ in range(8)]:
            for sign in (step, -step):
                candidate = q + sign * direction
                value = cost(candidate)
                if value < best - 1e-10:
                    q, best, improved = candidate, value, True
        if not improved:
            step *= 0.6
    return q


def report(name, q, bursts):
    ratio = np.array([np.median(np.log(predicted(q, b["gain"] * b["iso"], np.array(b["signal"])) / b["variance"]))
                      for b in bursts])
    print(f"{name}: {len(bursts)} bursts, fitted / measured variance median {math.exp(np.median(ratio)):.3f}, "
          f"within 10% in {np.mean(np.abs(ratio) < math.log(1.1)):.0%}")


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("folder")
    parser.add_argument("--camera", default="0")
    parser.add_argument("--model", default="Jolla Phone (2026)")
    parser.add_argument("--modes", default=MODES)
    parser.add_argument("--jobs", type=int, default=min(10, os.cpu_count() or 1))
    parser.add_argument("--out", default=".")
    args = parser.parse_args()
    modes = [dict(zip(("gain", "min_iso", "max_iso", "min_ms", "max_ms"), map(float, m.split(":"))))
             for m in args.modes.split(",")]
    with multiprocessing.get_context("fork").Pool(args.jobs) as pool:
        bursts = [b for b in pool.imap_unordered(measure, frames_by_burst(args.folder)) if b]
    bursts = sorted((b for b in bursts if b["camera"] == (args.model, args.camera)), key=lambda b: b["stem"])
    for b in bursts:
        b["gain"] = next((m["gain"] for m in modes if m["min_iso"] <= b["iso"] < m["max_iso"]
                          and m["min_ms"] <= b["ms"] < m["max_ms"]), 0)
    print(f"{len(bursts)} bursts, {sum(not b['gain'] for b in bursts)} outside --modes")
    bursts = [b for b in bursts if b["gain"]]
    if len(bursts) < 8:
        sys.exit("too few bursts")
    size = max(set(tuple(b["size"]) for b in bursts), key=[tuple(b["size"]) for b in bursts].count)
    bursts = [b for b in bursts if tuple(b["size"]) == size]
    order = np.random.default_rng(0).permutation(len(bursts))
    q = fit([bursts[i] for i in order[::2]])
    report("fitted half", q, [bursts[i] for i in order[::2]])
    report("other half ", q, [bursts[i] for i in order[1::2]])
    scale, a, c, b, cap = (float(f"{v:.4g}") for v in np.exp(fit(bursts)))
    slug = re.sub(r"[^a-z0-9]+", "-", args.model.lower()).strip("-")
    path = os.path.join(args.out, f"noise_profile_{slug}_camera{args.camera}.json")
    with open(path, "w") as out:
        json.dump({"width": size[0], "height": size[1], "scale_per_iso": scale, "offset": [a, c, b],
                   "max_effective_iso": cap, "modes": modes, "bursts": len(bursts)}, out, indent=2)
        out.write("\n")
    print("wrote", path)


if __name__ == "__main__":
    main()
