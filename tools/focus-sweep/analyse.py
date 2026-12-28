#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 RAWfish Contributors
# SPDX-License-Identifier: BSD-3-Clause
"""Reads focus sweeps made by sweep.py (on the PC, needs numpy).

  tools/focus-sweep/analyse.py FOLDER...

Prints fine detail per lens position, the sharpest position, and how far
autofocus and focus-hold were from it. Red minus blue detail changes sign
through focus, so its slope here tells which way an ordinary photo missed.
"""
import json, os, sys
import numpy as np

T = 128
win = np.hanning(T)[:, None] * np.hanning(T)[None]
win /= np.sqrt((win ** 2).mean())
fr = np.hypot(np.fft.fftfreq(T)[:, None], np.fft.rfftfreq(T)[None])
LOW, HIGH = (fr >= .03) & (fr < .08), (fr >= .15) & (fr < .30)
PLANES = {"BGGR": dict(B=(0, 0), G=(0, 1), R=(1, 1)), "RGGB": dict(R=(0, 0), G=(0, 1), B=(1, 1)),
          "GBRG": dict(G=(0, 0), B=(0, 1), R=(1, 0)), "GRBG": dict(G=(0, 0), R=(0, 1), B=(1, 0))}


def load(folder, e, w, h):
    return np.fromfile(os.path.join(folder, e["name"] + ".crop"), "<u2").reshape(h, w).astype(np.float32) - 64


def spectrum(raw):
    """Coarse structure for lining frames up: survives a lens out of focus."""
    g = raw[0::2, 1::2] + raw[1::2, 0::2]
    ny, nx = g.shape
    g = np.log(np.maximum(g, 8))
    f = np.fft.rfft2((g - g.mean()) * np.hanning(ny)[:, None] * np.hanning(nx)[None])
    r = np.hypot(np.fft.fftfreq(ny)[:, None], np.fft.rfftfreq(nx)[None])
    return f * ((r > .004) & (r < .06))


def offset(ref, own, shape):
    """Shift of a frame against the reference (its G plane's pixels), and how clear the match is."""
    c = ref.conj() * own
    c = np.fft.irfft2(c / (np.abs(c) + 1e-9), s=shape)
    y, x = np.unravel_index(np.argmax(c), shape)
    return (int((y + shape[0] // 2) % shape[0] - shape[0] // 2),
            int((x + shape[1] // 2) % shape[1] - shape[1] // 2), float(c.max() / c.std()))


def detail(raw, e, dy, dx):
    """Per tile, moved by the frame's shift: high and low band energy above the noise, in R, G and B."""
    if (e.get("cfa") or "BGGR") == "GBRG" or e.get("cfa") == "GRBG":
        sys.exit("CFA not handled")
    s, o = e["noise_profile"][:2]
    out = {}
    for c, (y0, x0) in PLANES[e.get("cfa") or "BGGR"].items():
        p = raw[y0::2, x0::2]
        tiles, inside = [], []
        for ty in range(0, p.shape[0] - T + 1, T):
            for tx in range(0, p.shape[1] - T + 1, T):
                y, x = ty + dy, tx + dx
                ok = 0 <= y <= p.shape[0] - T and 0 <= x <= p.shape[1] - T
                inside.append(ok)
                tiles.append(p[y:y + T, x:x + T] if ok else np.zeros((T, T), np.float32))
        t, inside = np.array(tiles), np.array(inside)
        m = t.mean((1, 2), keepdims=True)
        power = np.abs(np.fft.rfft2((t - m) * win)) ** 2 / T ** 2
        noise = (s * m[:, 0, 0] / 959 + o) * 959 ** 2
        out[c] = (power[:, HIGH].mean(1) - noise, power[:, LOW].mean(1) - noise, noise,
                  t.max((1, 2)) < 930, inside)
    return out


def peak(x, y):
    """Top of a bell curve fitted to the points above half of the best."""
    i = int(np.nanargmax(y))
    use = np.isfinite(y) & (y > 0.5 * y[i])
    if use.sum() < 4:
        return x[i], False
    a, b, _ = np.polyfit(x[use], np.log(y[use]), 2)
    top = -b / (2 * a) if a < 0 else x[i]
    return float(top), bool(a < 0 and x[0] + .1 < top < x[-1] - .1)


for folder in sys.argv[1:] or sys.exit(__doc__):
    with open(os.path.join(folder, "index.json")) as f:
        data = json.load(f)
    shots = data["frames"]
    w, h = data["width"], data["height"]
    middle = [e for e in shots if e["kind"] == "sweep"]
    if len(middle) < 5:
        print(folder, ": no sweep"); continue
    ref_spectrum = spectrum(load(folder, middle[len(middle) // 4], w, h))
    for e in shots:
        raw = load(folder, e, w, h)
        e["dy"], e["dx"], e["match"] = offset(ref_spectrum, spectrum(raw), (h // 2, w // 2))
        e["d"] = detail(raw, e, e["dy"], e["dx"])
    print("\n%s: hand moved the picture by up to %d px; weakest match %.0f (under ~8 is doubtful)" % (
        folder, 2 * max(max(abs(e["dy"]), abs(e["dx"])) for e in shots), min(e["match"] for e in shots)))
    sweep = sorted((e for e in shots if e["kind"] == "sweep"), key=lambda e: e["reported"])
    # Tiles with texture well above the noise somewhere in the sweep, unclipped.
    best = np.max([e["d"]["G"][0] / e["d"]["G"][2] for e in sweep], 0)
    good = (best > 4) & np.all([e["d"]["G"][3] for e in shots], 0) & \
        (np.mean([e["d"]["G"][4] for e in shots], 0) > .7)
    print("\n== %s: %d of %d tiles with detail" % (folder, good.sum(), good.size))
    if good.sum() < 8:
        print("too little detail in the middle of the picture"); continue
    ref = np.max([e["d"]["G"][0] for e in sweep], 0)
    x = np.array([e["reported"] for e in sweep])

    def score(e):
        ok = good & e["d"]["G"][4]
        return 100 * float(np.median(np.sqrt(np.maximum(e["d"]["G"][0][ok] / ref[ok], 0)))) if ok.sum() > 5 else float("nan")


    def redblue(e):
        r, b = e["d"]["R"], e["d"]["B"]
        ok = good & r[4] & (r[0] > r[2]) & (b[0] > b[2]) & (r[1] > 0) & (b[1] > 0)
        return float(np.median(.5 * np.log2(r[0][ok] / r[1][ok] * b[1][ok] / b[0][ok]))) if ok.sum() > 7 else float("nan")

    y = np.array([score(e) for e in sweep])
    top, inside = peak(x, y)
    print("requested reported  detail  red-blue  pass")
    for e, v in zip(sweep, y):
        print("  %5.2f    %5.2f    %5.1f  %+.3f  %d %s" % (e["requested"], e["reported"], v, redblue(e),
                                                         e.get("part", 0) + 1, "#" * int(np.nan_to_num(v) / 2.5)))
    for part in (0, 1):
        k = np.array([e.get("part", 0) == part for e in sweep])
        if k.sum() > 4:
            print("pass %d alone: sharpest at %.2f" % (part + 1, peak(x[k], y[k])[0]))
    curves = np.array([np.where(e["d"]["G"][4], np.sqrt(np.maximum(e["d"]["G"][0], 0)), np.nan)[good] for e in sweep])
    tile_peaks = [p for p, ok in (peak(x, c) for c in curves.T) if ok]
    print("sharpest at %.2f%s" % (top, "" if inside else "  AT THE END of the sweep, widen it"))
    if tile_peaks:
        print("per tile: middle half %.2f to %.2f (wide = things at several distances)" %
              tuple(np.percentile(tile_peaks, [25, 75])))
    for kind, title in (("af", "autofocus"), ("tap", "tap"), ("hold", "tap + hold")):
        for e in (e for e in shots if e["kind"] == kind):
            print("  %-10s lens %.2f  off by %+.2f  detail %5.1f  red-blue %+.3f%s" % (
                title, e["reported"], e["reported"] - top, score(e), redblue(e),
                "" if e.get("settled", True) else "  (did not settle)"))
