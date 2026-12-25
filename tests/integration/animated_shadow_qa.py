"""Capture the animated Party Mode house and fruit tree in the real mode selector.

Launch once per lighting profile. Compare frames by tick relative to mdseldll
entry, and keep the presentation sequence when diagnosing Unlocked FPS replays.
"""
import argparse
import csv
import json
import os
from pathlib import Path
import re
import subprocess
import sys

from PIL import Image

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT))
from tests.integration.background_qa import background_process_flags, isolate_background
from tests.integration.render_frame_contact_sheet import frame
from tests.integration.twila_shadow_qa import FAIL_MARKERS, diagnostic_counts, stage_runtime
from tools.host_cpus import apply_cpu_exclusion

OVERLAY = "mdseldll"
ENTRY_TIMEOUT = 1600
SCRIPT = (
    f"period:20;timeout:{ENTRY_TIMEOUT};pressuntil:start/ovl.start/mdseldll;"
    # Dismiss both pages of the welcome prompt and watch the selected house.
    "wait:120;press:a;wait:90;press:a;wait:200;"
    # Move from the Party Mode house to the fruit tree to play its animation.
    "stick:right;wait:100000"
)
PROFILES = {"off": (0, 0), "shadows": (1, 0), "ao": (0, 1), "both": (1, 1)}
POSES = tuple(range(226, 623, 12))


def capture(exe, args, profile):
    directory = args.out / profile
    directory.mkdir()
    prefs = directory / "prefs"
    prefs.mkdir()
    shadows, ao = PROFILES[profile]
    env = {key: value for key, value in os.environ.items() if not key.startswith("MP6_")}
    isolate_background(env, exe)
    env.update(
        MP6_QA_USER_PATH=str(prefs),
        MP6_GPU_CACHE_PATH=str(args.out / "cache"),
        MP6_BOOT_TO="mdsel",
        MP6_DISC_ROOT=str(args.disc_root),
        MP6_LAUNCHER="0",
        MP6_WINDOW_SIZE=f"{args.size[0]}x{args.size[1]}",
        MP6_TICK_HZ=str(args.tick_hz),
        MP6_VSYNC=str(int(args.vsync)),
        MP6_UNLOCKED_FPS=str(int(args.unlocked)),
        MP6_FI_DIAG="3" if args.unlocked else "0",
        MP6_ENH_WIDESCREEN=str(int(args.size[0] * 3 > args.size[1] * 4)),
        MP6_ENH_AA=str({"off": 0, "msaa": 1, "dlaa": 8}[args.aa]),
        MP6_ENH_AMBIENT_OCCLUSION="0",
        MP6_PER_PIXEL_LIGHTING="1",
        MP6_RT_SHADOWS=str(shadows),
        MP6_RT_AO=str(ao),
        MP6_RT_DIAG="1",
        MP6_FRAME_DUMP=str(directory / "frames"),
        MP6_FRAME_DUMP_TRIGGER=f"ovl.start={OVERLAY}",
    )
    if args.presented:
        env["MP6_FRAME_DUMP_PRESENTED"] = "1"
    if args.replay_verbatim:
        env["MP6_FI_NO_INTERP"] = "1"
    if args.burst:
        first_tick, count = args.burst
        env.update(MP6_FRAME_DUMP_FROM_TICK=str(first_tick), MP6_FRAME_DUMP_COUNT=str(count))
    else:
        env["MP6_FRAME_DUMP_TICKS"] = ",".join(map(str, args.poses))
    if args.crop:
        env["MP6_FRAME_DUMP_RECT"] = ",".join(map(str, args.crop))
    if args.geometry_tick is not None and (shadows or ao):
        env.update(
            MP6_RT_DUMP_GEOMETRY=str(directory / "geometry.txt"),
            MP6_RT_DUMP_TICK=str(args.geometry_tick),
            MP6_RT_DUMP_OVERLAY=OVERLAY,
        )
    # The frame list starts at selector entry, while the process budget
    # starts at boot. Allow the full scripted wait before counting poses.
    budget = ENTRY_TIMEOUT + max(args.poses) + 1
    if args.burst:
        start, count = args.burst
        budget = max(budget, max(ENTRY_TIMEOUT, start) + count + 1)
    if args.geometry_tick is not None:
        budget = max(budget, args.geometry_tick + 1)
    logfile = directory / "game.log"
    print(f"Capturing {profile} in {directory}", flush=True)
    with logfile.open("wb") as log:
        subprocess.run(
            [str(exe), str(budget), "--input-script", SCRIPT], cwd=directory, env=env,
            stdout=log, stderr=subprocess.STDOUT, creationflags=background_process_flags(),
            timeout=180, check=True,
        )
    return save_frames(directory, logfile, args, shadows, ao)


def save_frames(directory, logfile, args, shadows, ao):
    log = logfile.read_text(encoding="utf-8", errors="replace")
    if "[BACKGROUND-QA] verified hidden=1 input-subsystems=0" not in log or "API: D3D12" not in log:
        raise ValueError(f"missing isolated D3D12 runtime in {logfile}")
    if args.aa == "dlaa" and "Upscaler: DLSS" not in log:
        raise ValueError(f"DLAA was not active in {logfile}")
    if args.presented and "Frame dump: capturing upscaler output" not in log:
        raise ValueError(f"missing post-DLAA capture in {logfile}")
    errors = [line for line in log.splitlines() if any(marker in line for marker in FAIL_MARKERS)]
    if errors:
        raise ValueError("\n".join(errors))
    counts = diagnostic_counts(log, "MP6-RT")
    if (bool(counts.get("shadows_composited")) != bool(shadows)
            or bool(counts.get("ao_composited")) != bool(ao) or counts.get("unavailable")):
        raise ValueError(f"unexpected ray tracing activity in {logfile}: {counts}")
    entry = re.search(rf"^\[EVENT\] ovl.start={OVERLAY} .*?tick=(\d+)\b", log, re.MULTILINE)
    if entry is None:
        raise ValueError(f"mode selector was not entered in {logfile}")
    start = int(entry[1])
    with (directory / "frames/index.csv").open(newline="", encoding="utf-8") as stream:
        rows = list(csv.DictReader(stream))
    phases = [int(row["tick"]) - start for row in rows]
    replays = sum(row["replay"] == "1" for row in rows)
    if not args.burst and phases != list(args.poses):
        raise ValueError(f"capture did not match the requested animation ticks in {directory}")
    if args.burst and len(rows) != args.burst[1]:
        raise ValueError(f"incomplete capture burst in {directory}")
    if (replays and not args.unlocked) or (args.unlocked and args.burst and not replays):
        raise ValueError(f"unexpected replay count in {directory}: {replays}")
    replay_ticks = {row["tick"] for row in rows if row["replay"] == "1"}
    interpolated = set()
    if replay_ticks:
        replay_poses = re.findall(
            r"^\[MP6-FI\] replay vitick=(\d+) tick=\d+ prevTick=\d+ alpha=(-?\d+\.\d+) interp=1",
            log, re.MULTILINE,
        )
        interpolated = {int(tick) - start for tick, alpha in replay_poses if tick in replay_ticks and float(alpha)}
    if args.burst and args.unlocked and args.vsync and not args.replay_verbatim and not interpolated:
        raise ValueError(f"missing fractional replay poses in {logfile}")
    for row, phase in zip(rows, phases):
        path = directory / "frames" / f"f{int(row['seq']):06}.mfd"
        tick, pixels = frame(path)
        if tick != int(row["tick"]):
            raise ValueError(f"frame index disagrees with {path}")
        name = f"{phase}.{int(row['seq']):04}.png" if args.burst else f"{phase}.png"
        Image.fromarray(pixels).save(directory / name)
    if args.geometry_tick is not None and (shadows or ao) and not (directory / "geometry.txt.camera").is_file():
        raise ValueError(f"no camera metadata at requested tick in {directory}")
    return {"overlay_tick": start, "phases": phases, "replays": replays,
            "interpolated_phases": sorted(interpolated), "rt": counts}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--exe", required=True, type=lambda value: Path(value).resolve())
    parser.add_argument("--out", required=True, type=lambda value: Path(value).resolve())
    parser.add_argument("--disc-root", type=Path, default=ROOT / "build/disc-cache/orig/GP6E01")
    parser.add_argument("--profile", choices=PROFILES, action="append", help="defaults to off and shadows")
    parser.add_argument("--size", type=int, nargs=2, default=(640, 480), metavar=("WIDTH", "HEIGHT"))
    parser.add_argument("--tick-hz", type=int, choices=(60, 120), default=60)
    parser.add_argument("--vsync", action="store_true", help="use the display refresh grid for replays")
    parser.add_argument("--unlocked", action="store_true")
    parser.add_argument("--replay-verbatim", action="store_true", help="keep replays without pose interpolation")
    parser.add_argument("--aa", choices=("off", "msaa", "dlaa"), default="off")
    parser.add_argument("--presented", action="store_true", help="read the DLAA output instead of the raw EFB")
    parser.add_argument("--poses", type=int, nargs="+", default=POSES, metavar="OVERLAY_TICK")
    parser.add_argument("--burst", type=int, nargs=2, metavar=("GAME_TICK", "PRESENTS"),
                        help="capture consecutive presents at and after an absolute tick")
    parser.add_argument("--crop", type=int, nargs=4, metavar=("X", "Y", "WIDTH", "HEIGHT"))
    parser.add_argument("--geometry-tick", type=int, metavar="GAME_TICK")
    args = parser.parse_args()
    profiles = args.profile or ("off", "shadows")
    if len(set(profiles)) != len(profiles) or len(args.poses) > 512 or min(args.poses) < 1:
        parser.error("provide unique profiles and at most 512 positive pose ticks")
    if list(args.poses) != sorted(set(args.poses)) or min(args.size) <= 0:
        parser.error("provide ascending unique pose ticks and positive frame dimensions")
    if args.burst and min(args.burst) <= 0:
        parser.error("provide a positive burst start tick and present count")
    if args.crop and (min(args.crop) < 0 or min(args.crop[2:]) == 0):
        parser.error("provide a non-negative crop origin and a positive extent")
    if (args.replay_verbatim and not args.unlocked) or (args.presented and args.aa != "dlaa"):
        parser.error("verbatim replays require --unlocked and presented captures require --aa dlaa")
    args.disc_root = args.disc_root.resolve()
    apply_cpu_exclusion()
    args.out.mkdir(parents=True)
    exe, digest = stage_runtime(args.exe, args.out)
    (args.out / "cache").mkdir()
    manifest = {"executable_sha256": digest, "size": args.size, "crop": args.crop,
                "aa": args.aa, "presented": args.presented, "unlocked": args.unlocked,
                "verbatim": args.replay_verbatim, "vsync": args.vsync, "tick_hz": args.tick_hz,
                "profiles": {}}
    for profile in profiles:
        manifest["profiles"][profile] = capture(exe, args, profile)
        (args.out / "capture.json").write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")


if __name__ == "__main__":
    main()
