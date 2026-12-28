#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 RAWfish Contributors
# SPDX-License-Identifier: BSD-3-Clause
"""Focus sweep, run ON THE PHONE (standard library only, ProCam closed).

Shows whether autofocus finds the sharpest lens position for a scene, using
the app's own camera helper and RAW frames:

  af      autofocus from a near lens position, several times, one RAW each
  hold    a tap's autofocus, then focus-hold as the app does before a photo:
          is the lens still where autofocus put it?
  sweep   manual focus in steps through the far range, one RAW each
  af      autofocus again, for drift during the run

Point the phone at something far away with detail in the middle, in daylight,
and hold it as still as you can. It waits until the view is bright, then
vibrates ONCE: it has started, keep still for about a minute. TWICE: done.
A long row of vibrations: it stopped, the view was dark or turned away. The
analysis lines hand-held frames up. Only the middle quarter of each frame is
kept (6 MB each).

--check tests the helper's focus-check command the same way; a helper library
that is not installed yet: SFOS_CAMERA2_BRIDGE=/path/libprocamcamera2.so.

  scp tools/focus-sweep/sweep.py PHONE:/tmp/
  ssh PHONE python3 /tmp/sweep.py /home/defaultuser/focus-sweep/level
  scp -r PHONE:focus-sweep .   then tools/focus-sweep/analyse.py focus-sweep/level
"""
import argparse, json, os, struct, subprocess, sys, threading, time

p = argparse.ArgumentParser(description="ProCam focus sweep (on the phone)")
p.add_argument("out", help="new folder for the frames")
p.add_argument("--helper", default="/usr/libexec/procam/sfos-camera2-probe")
p.add_argument("--start", type=float, default=0.0)
p.add_argument("--end", type=float, default=3.4)
p.add_argument("--step", type=float, default=0.1)
p.add_argument("--af-runs", type=int, default=3, help="before the sweep, and again in its middle and at its end")
p.add_argument("--wait", type=float, default=120, help="seconds to wait for a bright view")
p.add_argument("--near", type=float, default=6.0, help="position the lens is sent to before each AF run")
p.add_argument("--dark", action="store_true", help="run in poor light too")
p.add_argument("--buzz-test", action="store_true", help="only vibrate, once and then twice")
p.add_argument("--check", action="store_true",
               help="test the helper's focus-check instead: repeated checks, photos with and without it, a coarse sweep")
p.add_argument("--full", action="store_true", help="keep whole frames (25 MB each), not only the middle quarter")
a = p.parse_args()
W, H = 4096, 3072
CW, CH = (W, H) if a.full else (2048, 1536)  # kept: the middle, on even offsets so the CFA stays

feedback = None


def buzz(times):
    """Vibrates through the phone's feedback service, as a wrong unlock code does."""
    global feedback
    try:
        if feedback is None:
            import dbus
            # introspect: the service describes Play wrongly (interface and arguments).
            feedback = dbus.Interface(
                dbus.SystemBus().get_object("com.nokia.NonGraphicFeedback1.Backend",
                                            "/com/nokia/NonGraphicFeedback1", introspect=False),
                "com.nokia.NonGraphicFeedback1")
        for i in range(times):
            if i:
                time.sleep(0.5)
            feedback.Play("unlock_failed", {}, signature="sa{sv}")
    except Exception as e:  # no vibration is no reason to lose the sweep
        print("no vibration:", e)


if a.buzz_test:
    buzz(1)
    time.sleep(2)
    buzz(2)
    time.sleep(1)
    sys.exit()

if os.path.exists(a.out) and os.listdir(a.out):
    sys.exit("%s is not empty" % a.out)
os.makedirs(a.out, exist_ok=True)

errors = open(os.path.join(a.out, "helper.log"), "wb")
proc = subprocess.Popen(
    [a.helper, "--preview", "--camera", "0", "--size", "1280x960", "--frames", "10000",
     "--timeout", "600", "--zoom", "1.0", "--preview-format", "yuv",
     "--raw-size", "%dx%d" % (W, H), "--raw-format", "raw16"],
    stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=errors)

state, results, checks, changed = {}, [], [], threading.Condition()


def reader():
    def take(n):
        data = proc.stdout.read(n)
        if len(data) < n:
            raise EOFError
        return data
    try:
        while True:
            magic = take(4)
            if magic == b"SF2M":
                text = take(struct.unpack("<I", take(4))[0]).decode("utf-8", "replace")
                words = dict(w.split("=", 1) for w in text.split() if "=" in w)
                with changed:
                    if "capture-status" in words:
                        results.append(words)
                    elif "focus-check" in words:
                        checks.append(words)
                    elif "focus_distance" in words:
                        state.update(words)
                    changed.notify_all()
            elif magic in (b"SF2Y", b"SF2P"):
                take(struct.unpack("<III", take(12))[2])
                with changed:
                    state["frames"] = state.get("frames", 0) + 1
                    changed.notify_all()
            else:
                print("unexpected data from the helper:", magic, file=sys.stderr)
                break
    except EOFError:
        pass
    with changed:
        state["ended"] = True
        changed.notify_all()


threading.Thread(target=reader, daemon=True).start()


def wait(test, timeout):
    with changed:
        ok = changed.wait_for(lambda: state.get("ended") or test(), timeout)
        if state.get("ended"):
            sys.exit("The camera helper ended; see %s/helper.log (is ProCam closed?)" % a.out)
        return ok


def send(line):
    proc.stdin.write((line + "\n").encode())
    proc.stdin.flush()


def settings(mode, distance=0.0, iso=0, shutter=0):
    send("settings %s %.4f 0 none 0 0 %d %d 0 1 1.0" % (mode, distance, iso, shutter))


def distance():
    return float(state.get("focus_distance", -1))


def frames(n):
    first = state.get("frames", 0)
    wait(lambda: state.get("frames", 0) >= first + n, 5)


def lens_to(target, iso, shutter):
    settings("manual", target, iso, shutter)
    arrived = wait(lambda: abs(distance() - target) < 0.05, 2)
    frames(6)  # the lens rings for a moment after it reports the position
    return arrived


def autofocus_settle(timeout=4):
    """Continuous autofocus: until it reports focus and the lens rests."""
    settings("continuous", 0, *exposure)
    frames(6)
    end = time.time() + timeout
    while time.time() < end:
        before = distance()
        frames(8)
        if state.get("af_state") == "2" and abs(distance() - before) < 0.03:
            return True
    return False


index = []


def capture(kind, **extra):
    name = "%03d_%s" % (len(index), kind)
    raw, meta = (os.path.join(a.out, name + e) for e in (".full", ".json"))
    count = len(results)
    send("capture-raw %s %s" % (raw, meta))
    if not wait(lambda: len(results) > count, 10) or results[-1]["capture-status"] != "ok":
        print("  %s: capture failed" % name, results[count:])
        return
    with open(meta) as f:
        record = json.load(f)
    stride = record.get("row_stride", W * 2)
    x, y = (W - CW) // 2, (H - CH) // 2
    with open(raw, "rb") as f, open(raw[:-5] + ".crop", "wb") as crop:
        for row in range(y, y + CH):
            f.seek(row * stride + x * 2)
            crop.write(f.read(CW * 2))
    os.remove(raw)
    # The exposure is fixed at the start: a phone turned to something else
    # afterwards gives white or black frames that say nothing about focus.
    with open(raw[:-5] + ".crop", "rb") as f:
        values = memoryview(f.read()).cast("H")[::1009]
    white = sum(v >= 1000 for v in values) / len(values)
    level = sum(values) / len(values)
    if white > 0.4 or level < 80:
        sys.exit("%s: %d %% white, mean level %d: the view changed after the start, aim again and "
                 "keep the phone still." % (name, 100 * white, level))
    entry = dict(name=name, kind=kind, reported=record.get("lens_focus_distance"),
                 af_mode=record.get("af_mode"), af_state=record.get("af_state"),
                 iso=record.get("iso"), exposure_ns=record.get("exposure_time_ns"),
                 noise_profile=record.get("noise_profile"), cfa=record.get("cfa"), **extra)
    index.append(entry)
    print("  %-14s lens %.3f  %s" % (name, -1 if entry["reported"] is None else entry["reported"],
                                     " ".join("%s=%s" % i for i in extra.items())))


def run_check(settle, around=None):
    """The helper's own check, from autofocus's position or a given one."""
    count, began = len(checks), time.time()
    send("focus-check %d%s" % (settle, "" if around is None else " %.2f" % around))
    wait(lambda: len(checks) > count, 5)
    words = checks[-1] if len(checks) > count else {"focus-check": "none"}
    print("  settle %d from %s: %s  (%.2f s)" % (
        settle, "autofocus" if around is None else "%.2f" % around,
        " ".join("%s=%s" % i for i in words.items()), time.time() - began), flush=True)
    return dict(words, settle=settle, asked=around)


def check_test():
    """focus-check as the app uses it (automatic exposure and focus)."""
    global exposure
    fixed, exposure = exposure, (0, 0)
    out = []
    print("focus checks")
    for around in (None, 1.9, 1.1):
        for settle in (1, 2, 4):
            autofocus_settle()
            out.append(run_check(settle, around))
    print("photos: autofocus alone, then after a check")
    for i in range(2):
        send("focus-check-clear")
        autofocus_settle()
        capture("af")
        out.append(run_check(2, 1.8))
        autofocus_settle()
        capture("checked", best=out[-1].get("best"))
    exposure = fixed
    print("coarse sweep")
    for i in range(7):
        target = 0.2 + 0.3 * i
        lens_to(target, *exposure)
        capture("sweep", requested=round(target, 4), part=0)
    return out


exposure = (0, 0)
complete = False
outcome = []
try:
    if not wait(lambda: state.get("frames", 0) > 45 and int(state.get("shutter", 0)) > 0, 15):
        sys.exit("No viewfinder frames")
    # Aimed: bright enough for a far scene in daylight, for 3 s on end.
    # "light": the exposure as ISO at 1/125 s.
    def light():
        return int(state["iso"]) * int(state["shutter"]) / 8e6

    print("waiting for a bright view", flush=True)
    began = steady = time.time()
    while time.time() - steady < 3:
        frames(3)
        if light() > 800 and not a.dark:
            steady = time.time()
            if steady - began > a.wait:
                sys.exit("Too dark for a far scene in daylight (ISO %d at 1/125 s)" % light())
    buzz(1)
    time.sleep(1.2)  # the vibration itself shakes the picture
    # One exposure for every frame, so only the lens differs between them.
    # Short, for the hand: 1/500 s, longer only when that takes over ISO 400.
    total = int(state["iso"]) * int(state["shutter"])
    iso = min(400, max(100, total // 2000000))
    shutter = total // iso
    if shutter > 8000000:
        iso, shutter = total // 8000000, 8000000
    exposure = (iso, shutter)
    print("started: ISO %d, 1/%d s" % (iso, 1e9 / shutter))

    if a.check:
        outcome = check_test()
    else:
        print("autofocus, from near")
        for i in range(a.af_runs):
            lens_to(a.near, *exposure)
            capture("af", settled=autofocus_settle())

        print("tap in the middle, then focus-hold")
        for i in range(2):
            lens_to(a.near, *exposure)
            settings("continuous", 0, *exposure)
            send("focus 0.5 0.5")
            frames(6)
            locked = wait(lambda: state.get("af_state") in ("4", "5"), 4)
            frames(4)
            capture("tap", settled=locked)
            send("focus-hold")
            frames(8)
            capture("hold")
            send("focus-hold-release")
            send("focus-reset")

        # Two passes, the second between the steps of the first: a hand that
        # moved or a scene that changed shows as passes that disagree.
        steps = int(round((a.end - a.start) / a.step)) + 1
        for part in (0, 1):
            print("sweep, pass %d" % (part + 1))
            lens_to(a.start, *exposure)
            for i in range(part, steps, 2):
                target = a.start + i * a.step
                capture("sweep", requested=round(target, 4), arrived=lens_to(target, *exposure), part=part)
            print("autofocus again")
            for i in range(2 if part == 0 else 1):
                lens_to(a.near, *exposure)
                capture("af", settled=autofocus_settle())
    complete = True
finally:
    buzz(2 if complete else 5)
    with open(os.path.join(a.out, "index.json"), "w") as f:
        json.dump(dict(width=CW, height=CH, frames=index, checks=outcome), f, indent=1)
    if proc.poll() is None:
        try:
            send("quit")
            proc.wait(5)
        except (OSError, subprocess.TimeoutExpired):
            proc.terminate()
print("done: %d frames in %s" % (len(index), a.out))
