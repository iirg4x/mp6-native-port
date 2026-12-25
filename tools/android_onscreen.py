#!/usr/bin/env python3
"""What the Android display really showed, from SurfaceFlinger's own records.

On Android the game presents without waiting (the compositor takes the newest
frame each refresh), so the time a present call RETURNS is not when the frame
reached the screen: a capture's "1% low" (tools/perf.py) counts queue jitter
the display never shows. Measured on a Galaxy S22+ (2026-12-10, file select):
perf.py said 1% low 62 fps and 428 late frames a minute while SurfaceFlinger
showed 694 frames in a row, each exactly one refresh apart.

SurfaceFlinger keeps, per layer, the last 128 frames' desired present time,
actual present time (on screen) and ready time (GPU done):
`dumpsys SurfaceFlinger --latency <layer>`. `record` polls that while the game
runs; `report` turns it into on-screen frame times.

    python tools/android_onscreen.py record out.lat [--seconds 40]
    python tools/android_onscreen.py report out.lat [--capture run.mp6perf]

With --capture, only frames inside the capture's window count (captures carry
`I t0_monotonic_ns=`, the same clock SurfaceFlinger uses), and frames the game
presented but the display never showed are counted.
"""
import argparse
import os
import subprocess
import sys
import time

PACKAGE = "com.mp6.game"
ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DEFAULT_ADB = os.path.join(ROOT, "build", "android-sdk", "platform-tools", "adb.exe" if os.name == "nt" else "adb")

# One shell loop on the device: no adb round trip per sample, and it ends
# with the game.
RECORD_LOOP = (
    'end=$(( $(date +%s) + {seconds} )); '
    'while [ $(date +%s) -lt $end ]; do '
    '  pidof ' + PACKAGE + ' >/dev/null || {{ [ -n "$seen" ] && break; sleep 0.5; continue; }}; seen=1; '
    '  L=$(dumpsys SurfaceFlinger --list | grep "SurfaceView\\[' + PACKAGE + '.*(BLAST)" | head -1 '
    '     | sed "s/^RequestedLayerState{{//; s/ parentId.*//"); '
    '  [ -n "$L" ] && dumpsys SurfaceFlinger --latency "$L"; '
    '  sleep 0.9; '
    'done'
)


def read_latency(path):
    """Unique (desired, on screen, ready) rows, by time on screen."""
    rows = set()
    with open(path, errors="ignore") as f:
        for line in f:
            p = line.split()
            if len(p) != 3 or not all(x.isdigit() for x in p):
                continue
            desired, shown, ready = map(int, p)
            if 0 < shown < (1 << 62):  # INT64_MAX: not presented (yet)
                rows.add((desired, shown, ready))
    refresh = None
    with open(path, errors="ignore") as f:
        for line in f:
            s = line.strip()
            if s.isdigit() and 1000000 < int(s) < 100000000:
                refresh = int(s)
                break
    return sorted(rows, key=lambda r: r[1]), refresh


def read_capture(path):
    """t0 on the monotonic clock and the present-call times (absolute ns)."""
    t0, calls = None, []
    with open(path, errors="ignore") as f:
        for line in f:
            p = line.split()
            if not p:
                continue
            if p[0] == "I":
                for kv in p[1:]:
                    if kv.startswith("t0_monotonic_ns="):
                        t0 = int(kv.split("=", 1)[1])
            elif p[0] == "Z" and len(p) >= 5 and int(p[4]) > 0:
                calls.append(int(p[4]))
    if t0 is None:
        return None, []
    return t0, sorted(c + t0 for c in calls)


def percentile(sorted_values, q):
    if not sorted_values:
        return 0.0
    return sorted_values[min(len(sorted_values) - 1, int(q * len(sorted_values)))]


def report(args):
    rows, refresh = read_latency(args.latency)
    if not rows:
        print("no presented frames in", args.latency)
        return 1
    refresh = refresh or 8333333
    window = None
    calls = []
    if args.capture:
        t0, calls = read_capture(args.capture)
        if t0 is None or not calls:
            print(f"{args.capture}: no t0_monotonic_ns or no present records (older capture?)")
            return 1
        window = (calls[0], calls[-1])
        rows = [r for r in rows if window[0] <= r[0] <= window[1]]
        if len(rows) < 2:
            print("no SurfaceFlinger frames inside the capture's window")
            return 1
    shown = [r[1] for r in rows]
    # Gaps over 8 refreshes are holes between samples or a pause, not frames.
    steps = []
    for a, b in zip(shown, shown[1:]):
        n = round((b - a) / refresh)
        if 1 <= n <= 8:
            steps.append(n)
    if not steps:
        print("no consecutive frames")
        return 1
    times = sorted(n * refresh / 1e6 for n in steps)
    refreshes = sum(steps)
    repeated = refreshes - len(steps)
    seconds = refreshes * refresh / 1e9
    print(f"{len(rows)} frames on screen over {seconds:.1f} s at {1e9 / refresh:.2f} Hz")
    print(f"  {len(steps) / seconds:.1f} fps on screen, 1% low {1000 / percentile(times, 0.99):.1f} fps, "
          f"0.1% low {1000 / percentile(times, 0.999):.1f} fps")
    print(f"  repeated refreshes {repeated} of {refreshes} ({100.0 * repeated / refreshes:.2f}%); "
          f"frame on screen for: " + ", ".join(f"{n} refresh{'es' if n > 1 else ''} x{steps.count(n)}"
                                               for n in sorted(set(steps))))
    latency = sorted((r[1] - r[2]) / 1e6 for r in rows)
    print(f"  GPU done -> on screen p50 {percentile(latency, 0.5):.1f} ms, p95 {percentile(latency, 0.95):.1f} ms")
    if window:
        inside = [c for c in calls if rows[0][0] <= c <= rows[-1][0]]
        print(f"  presented by the game in that span {len(inside)}, shown {len(rows)} "
              f"({len(inside) - len(rows)} never reached the screen)")
    return 0


def record(args):
    loop = RECORD_LOOP.format(seconds=int(args.seconds))
    env = dict(os.environ, MSYS_NO_PATHCONV="1")
    with open(args.out, "w") as out:
        proc = subprocess.run([args.adb, "shell", loop], stdout=out, stderr=subprocess.PIPE, env=env, text=True)
    if proc.returncode != 0:
        print(proc.stderr.strip(), file=sys.stderr)
    return proc.returncode


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    sub = ap.add_subparsers(dest="cmd", required=True)
    r = sub.add_parser("record", help="poll SurfaceFlinger's frame records while the game runs")
    r.add_argument("out")
    r.add_argument("--seconds", type=float, default=60, help="longest to record (stops when the game exits)")
    r.add_argument("--adb", default=DEFAULT_ADB)
    p = sub.add_parser("report", help="on-screen frame times from a recording")
    p.add_argument("latency")
    p.add_argument("--capture", help="an MP6_PERF capture of the same run: count only its window")
    args = ap.parse_args()
    return record(args) if args.cmd == "record" else report(args)


if __name__ == "__main__":
    sys.exit(main())
