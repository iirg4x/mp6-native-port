"""Replay Party's board selector and Towering Treetop for matched Windows DXR captures.

Use the debug profile for an initial sweep, then capture all profiles at a
selected pose and request the matching geometry tick. The game log records
Twila's model-load tick, and the manifest records the overlay-start tick.
Pass on/geometry.txt to twila_shadow_oracle.py with --include-scene and
--save, then pass that NPZ to this tool's compare command. These captures
pin Sharp shadows for the single-ray geometry oracle.

The shadow-styles suite captures Sharp and Soft, each with and without the
wand. compare-shadow-styles compares the paired captures on visible robe
surfaces using the matching camera and geometry dump.

The all suite reuses its Per-pixel and Ray Traced lighting profiles across
the wand, replacement and ambient-occlusion tests. compare-lighting verifies
that deliberately changing the ordinary GX color does not leak into the
ray-traced light result where that result replaced the original material.
"""
import argparse
import csv
from dataclasses import dataclass
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys

import numpy as np
from PIL import Image, ImageDraw, ImageFont

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT))
from tests.integration.background_qa import background_process_flags, isolate_background
from tests.integration.render_frame_contact_sheet import frame
from tests.integration.twila_shadow_oracle import read_camera, world_samples
from tests.integration.twila_shadow_oracle import read_capture as read_geometry
from tools.host_cpus import apply_cpu_exclusion

# Advance the two welcome lines, decline the tutorial, dismiss the setup
# explanation, then leave the board selector idle. The logo preceding the
# Party overlay uses wall-clock waits, so all pose timing is overlay-relative.
REPLAY = (
    "wait:300;press:start;period:25;timeout:2000;pressuntil:start/ovl.start/mdpartydll;"
    "wait:180;press:a;wait:100;press:a;wait:100;stick:down;wait:15;press:a;"
    "wait:100;press:a;wait:100;press:a;wait:100;press:a;wait:100;press:a;"
    "wait:100000"
)
POSES = (740, 750, 764, 778, 792, 805, 818, 835, 855, 890, 925, 955, 990, 1025, 1060, 1100)
BOARD_REPLAY = (
    "wait:300;press:start;period:25;timeout:2000;pressuntil:start/ovl.start/w01dll;"
    "wait:100000"
)
BOARD_POSES = (180, 340, 420)
BOARD_EXCLUDED_CASTERS = ("mizu3", "guide", "no")
BOARD_AO_BACKGROUNDS = ("sora1", "sora2", "sora3", "cloud")
BOARD_GROUNDED_CASTERS = ("obj34", "kirikabu", "obj37", "b01_m240", "r_ashi", "l_ashi")


@dataclass(frozen=True)
class Profile:
    shadows: bool = False
    ao: bool = False
    omit_staff: bool = False
    debug: int = 0
    screen_ao: int = 0
    per_pixel: bool = True
    raster_tint: bool = False
    ao_no_composite: bool = False
    soft_shadows: bool = False

    @property
    def lighting(self):
        return "Ray Traced" if self.shadows else "Per-pixel" if self.per_pixel else "Original"

    @property
    def ambient_occlusion(self):
        return "Ray Traced" if self.ao else ("Off", "Subtle", "Strong")[self.screen_ao]

    @property
    def shadow_edges(self):
        return "Soft" if self.soft_shadows else "Sharp"


PROFILES = {
    "off": Profile(),
    "on": Profile(shadows=True),
    "omit": Profile(shadows=True, omit_staff=True),
    "debug": Profile(shadows=True, debug=1),
    "debug-omit": Profile(shadows=True, omit_staff=True, debug=1),
}
SHADOW_STYLE_PROFILES = {
    "on": PROFILES["on"],
    "omit": PROFILES["omit"],
    "soft": Profile(shadows=True, soft_shadows=True),
    "soft-omit": Profile(shadows=True, soft_shadows=True, omit_staff=True),
}
AO_PROFILES = {
    "off": Profile(),
    "on": Profile(shadows=True),
    "ssao": Profile(screen_ao=2),
    "ssao-and-lighting": Profile(shadows=True, screen_ao=2),
    "ao": Profile(ao=True),
    "both": Profile(shadows=True, ao=True),
    "ao-repeat": Profile(ao=True),
    "ao-with-screen-setting": Profile(ao=True, screen_ao=2),
}
LIGHTING_PROFILES = {
    "original": Profile(per_pixel=False),
    "off": Profile(),
    "raster-tint": Profile(raster_tint=True),
    "on": Profile(shadows=True),
    "ray-raster-tint": Profile(shadows=True, raster_tint=True),
    "coverage": Profile(shadows=True, debug=2),
}
BOARD_PROFILES = {
    "off": Profile(),
    "ssao": Profile(screen_ao=2),
    "grounding-only": Profile(screen_ao=2, ao_no_composite=True),
    "ao": Profile(ao=True),
    "on": Profile(shadows=True),
    "coverage": Profile(shadows=True, debug=2),
    "ssao-and-lighting": Profile(shadows=True, screen_ao=2),
    "both": Profile(shadows=True, ao=True),
}
SUITES = {
    "shadow": PROFILES,
    "shadow-styles": SHADOW_STYLE_PROFILES,
    "lighting": LIGHTING_PROFILES,
    "ao": AO_PROFILES,
    "treetop": BOARD_PROFILES,
    "all": PROFILES | LIGHTING_PROFILES | AO_PROFILES,
}
FAIL_MARKERS = ("[FATAL]", "[MP6-CRASH]", "script.timeout=", "Validation Error", "[AURORA ERROR")


def stage_runtime(source, scratch, required_levers=()):
    exe_bytes = source.read_bytes()
    if b"MP6_QA_USER_PATH\0" not in exe_bytes:
        raise ValueError("executable lacks background QA user-path isolation")
    for lever in required_levers:
        if lever.encode("ascii") + b"\0" not in exe_bytes:
            raise ValueError(f"executable lacks the required {lever} diagnostic")
    runtime = scratch / "runtime"
    runtime.mkdir()
    shutil.copy2(source, runtime / source.name)
    for library in source.parent.glob("*.dll"):
        shutil.copy2(library, runtime / library.name)
    shutil.copytree(source.parent / "res", runtime / "res")
    return runtime / source.name, hashlib.sha256(exe_bytes).hexdigest()


def capture(exe, directory, cache, suite, size, poses, geometry_tick, tick_hz):
    directory.mkdir()
    prefs = directory / "prefs"
    prefs.mkdir()
    profile = directory.name
    requested = SUITES[suite][profile]
    board = suite == "treetop"
    overlay = "w01dll" if board else "mdpartydll"
    env = {key: value for key, value in os.environ.items() if not key.startswith("MP6_")}
    isolate_background(env, exe)
    env.update(
        MP6_QA_USER_PATH=str(prefs),
        MP6_GPU_CACHE_PATH=str(cache),
        MP6_LAUNCHER="0",
        MP6_BOOT_TO="mdsel" if board else "mdparty",
        MP6_WINDOW_SIZE=f"{size[0]}x{size[1]}",
        MP6_TICK_HZ=str(tick_hz),
        MP6_VSYNC="0",
        MP6_UNLOCKED_FPS="0",
        MP6_ENH_WIDESCREEN="0",
        MP6_ENH_AA="0",
        MP6_ENH_AMBIENT_OCCLUSION=str(requested.screen_ao),
        MP6_AO_DIAG="1",
        MP6_PER_PIXEL_LIGHTING=str(int(requested.per_pixel)),
        MP6_RT_SHADOWS=str(int(requested.shadows)),
        MP6_SHADOW_SOFT=str(int(requested.soft_shadows)),
        MP6_RT_AO=str(int(requested.ao)),
        MP6_RT_DIAG="1",
        MP6_RT_OMIT_TWILA_STAFF=str(int(requested.omit_staff)),
        MP6_RT_DEBUG=str(requested.debug),
        MP6_RT_QA_RASTER_TINT=str(int(requested.raster_tint)),
        MP6_FRAME_DUMP=str(directory / "frames"),
        MP6_FRAME_DUMP_TRIGGER=f"ovl.start={overlay}",
        MP6_FRAME_DUMP_TICKS=",".join(map(str, poses)),
    )
    if board:
        env.update(MP6_TEST_LOAD_DLL=overlay, MP6_TEST_LOAD_DLL_HOLD="1",
                   MP6_TEST_BOARD_HUMAN="1", MP6_TEST_FRAND_SEED="1")
        # Keep AO's scenery corrections for the unshaded receiver reference.
        if requested.ao_no_composite:
            env.update(MP6_AO_AB="2", MP6_AO_AB_PARTS="1", MP6_AO_AB_CYCLE="no-composite",
                       MP6_TICK_RATE_LOG="1")
        if requested.shadows or requested.ao:
            env["MP6_RT_DUMP_GEOMETRY"] = str(directory / "geometry.txt")
            env["MP6_RT_DUMP_OVERLAY"] = overlay
    elif profile == "debug" or (geometry_tick is not None and profile == "on"):
        env["MP6_RT_DUMP_GEOMETRY"] = str(directory / "geometry.txt")
        if profile == "on":
            env["MP6_RT_DUMP_TWILA_TICK"] = str(geometry_tick)
    budget = (750 if board else 525) + 12 * tick_hz + max(poses)
    log_path = directory / "game.log"
    print(f"Capturing {profile} in {directory}", flush=True)
    with log_path.open("wb") as log:
        subprocess.run(
            [str(exe), str(budget), "--input-script", BOARD_REPLAY if board else REPLAY],
            cwd=directory,
            env=env,
            stdout=log,
            stderr=subprocess.STDOUT,
            creationflags=background_process_flags(),
            timeout=180,
            check=True,
        )
    log = log_path.read_text(encoding="utf-8", errors="replace")
    if "[BACKGROUND-QA] verified hidden=1 input-subsystems=0" not in log:
        raise ValueError(f"background isolation was not verified in {log_path}")
    if "API: D3D12" not in log:
        raise ValueError(f"D3D12 was not selected in {log_path}")
    errors = [line for line in log.splitlines() if any(marker in line for marker in FAIL_MARKERS)]
    if errors:
        raise ValueError("\n".join(errors))
    counters = diagnostic_counts(log, "MP6-RT")
    dxr = requested.shadows or requested.ao
    if bool(counters.get("composited", 0)) != dxr:
        raise ValueError(f"DXR activity disagrees with the requested profile in {log_path}")
    if bool(counters.get("soft_shadow_dispatches", 0)) != requested.soft_shadows:
        raise ValueError(f"Shadow edge style disagrees with the requested profile in {log_path}")
    screen_counts = diagnostic_counts(log, "MP6-AO")
    if "composited" not in screen_counts:
        raise ValueError(f"missing screen-space AO diagnostics in {log_path}")
    if not requested.screen_ao and screen_counts["composited"] != 0:
        raise ValueError(f"screen-space AO unexpectedly composited in {log_path}")
    if requested.screen_ao and not requested.ao and not requested.ao_no_composite and screen_counts["composited"] == 0:
        raise ValueError(f"requested screen-space AO never composited in {log_path}")
    if dxr:
        for key, enabled in (("ao_composited", requested.ao), ("shadows_composited", requested.shadows)):
            if key not in counters or bool(counters[key]) != enabled:
                raise ValueError(f"DXR {key} disagrees with the requested profile in {log_path}")
        if counters.get("unavailable", 0):
            raise ValueError(f"at least one DXR request was unavailable in {log_path}")
    if "lighting_replaced" in counters:
        if bool(counters["lighting_replaced"]) != (requested.shadows and requested.debug == 0):
            raise ValueError(f"direct lighting replacement disagrees with the requested profile in {log_path}")
    anchor = re.search(rf"^\[EVENT\] ovl.start={overlay} .*?tick=(\d+)\b", log, re.MULTILINE)
    if anchor is None:
        raise ValueError(f"{overlay} was not entered in {log_path}")
    if requested.ao_no_composite and "[MP6-AO-AB] next ao=2 variant=no-composite" not in log[:anchor.start()]:
        raise ValueError(f"grounding-only control was not active before the board entered in {log_path}")
    start_tick = int(anchor[1])
    with (directory / "frames/index.csv").open(newline="", encoding="utf-8") as stream:
        rows = list(csv.DictReader(stream))
    if [int(row["tick"]) - start_tick for row in rows] != list(poses):
        raise ValueError(f"capture timeline did not match the requested pose ticks: {directory}")
    for pose, row in zip(poses, rows):
        tick, pixels = frame(directory / "frames" / f"f{int(row['seq']):06}.mfd")
        if tick != start_tick + pose or row["replay"] != "0" or pixels.shape[:2] != size[::-1]:
            raise ValueError(f"unexpected dimensions, replay flag or game tick at pose {pose}")
        Image.fromarray(pixels).save(directory / f"{pose}.png")
    if not board and geometry_tick is not None and profile == "on":
        with (directory / "geometry.txt").open(encoding="utf-8") as stream:
            geometry_frame = int(stream.readline().split()[1]) - start_tick
        if geometry_frame not in poses:
            raise ValueError(f"geometry was captured at overlay-relative tick {geometry_frame}, not a requested pose")
    return start_tick, counters, screen_counts


def diagnostic_counts(log, marker):
    match = re.search(rf"^\[{marker}\] (?:dispatched|encoded)=.*$", log, re.MULTILINE)
    return {name: int(value) for name, value in re.findall(r"(\w+)=(\d+)", match[0])} if match else {}


def capture_main(args):
    profiles = args.profile or SUITES[args.suite]
    if not set(profiles) <= SUITES[args.suite].keys() or len(set(profiles)) != len(profiles):
        raise ValueError("provide a unique list of profiles in the selected suite")
    default_poses = BOARD_POSES if args.suite == "treetop" else POSES if args.suite == "shadow" else (734,)
    poses = tuple(map(int, args.ticks.split(","))) if args.ticks else default_poses
    if len(poses) > 512 or poses != tuple(sorted(set(poses))) or min(poses) < 1:
        raise ValueError("provide ascending positive unique overlay pose ticks (at most 512)")
    size = tuple(map(int, args.size.split("x")))
    if len(size) != 2 or min(size) <= 0 or size[0] * 3 != size[1] * 4:
        raise ValueError("use a positive 4:3 capture size")
    settings = [SUITES[args.suite][profile] for profile in profiles]
    required_levers = []
    if any(profile.raster_tint for profile in settings):
        required_levers.append("MP6_RT_QA_RASTER_TINT")
    if args.suite == "treetop" and any(profile.shadows or profile.ao for profile in settings):
        required_levers.append("MP6_RT_DUMP_OVERLAY")
    apply_cpu_exclusion()
    args.out.mkdir(parents=True)
    exe, exe_hash = stage_runtime(args.exe, args.out, required_levers)
    cache = args.out / "cache"
    cache.mkdir()
    report = {"executable_sha256": exe_hash, "suite": args.suite, "poses": poses, "size": size,
              "tick_hz": args.tick_hz, "overlay_ticks": {}, "dxr_counts": {}, "screen_ao_counts": {},
              "profiles": {}}
    for profile in profiles:
        tick, counters, screen_counts = capture(
            exe, args.out / profile, cache, args.suite, size, poses, args.geometry_tick, args.tick_hz,
        )
        report["overlay_ticks"][profile] = tick
        report["dxr_counts"][profile] = counters
        report["screen_ao_counts"][profile] = screen_counts
        mode = SUITES[args.suite][profile]
        report["profiles"][profile] = {
            "lighting": mode.lighting,
            "ambient_occlusion": mode.ambient_occlusion,
            "shadow_edges": mode.shadow_edges,
        }
        (args.out / "capture.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")


def focused_hits(rgb):
    """The renderer replaces a focused hit with magenta in debug mode."""
    return (rgb[:, 0] >= 248) & (rgb[:, 1] <= 7) & (rgb[:, 2] >= 248)


def visibly_darker(bright, dark):
    difference = bright - dark
    return (difference.max(axis=1) >= 4) & (difference.min(axis=1) >= -2)


def equivalent(left, right):
    return np.max(np.abs(left - right), axis=1) <= 2


def replacement_coverage(rgb, ordinary):
    return ((rgb[:, 0] < 8) & (rgb[:, 1] >= 248) & (rgb[:, 2] < 8) & ~equivalent(rgb, ordinary))


def proof_sheet(path, images, rectangle, detail_center, panels=(
        ("off", "Per-pixel Lighting"), ("on", "Ray Traced Lighting"),
        ("omit", "Ray Traced, wand omitted from rays"), ("debug", "Confirmed wand hits on robe"),
)):
    left, top, right, bottom = rectangle
    # Keep the menu context and magnify one independently traced patch.
    cx, cy = detail_center
    detail = (max(left, cx - 10), max(top, cy - 10), min(right, cx + 10), min(bottom, cy + 10))
    inset_size = ((detail[2] - detail[0]) * 8, (detail[3] - detail[1]) * 8)
    context_width, context_height = (right - left) * 2, (bottom - top) * 2
    panel_width, panel_height = context_width + inset_size[0] + 24, context_height + 40
    sheet = Image.new("RGB", (panel_width * 2 + 4, panel_height * 2 + 4), "#191f25")
    labels = ImageDraw.Draw(sheet)
    title_font = ImageFont.load_default(size=19)
    detail_font = ImageFont.load_default(size=15)
    marked = tuple((value - offset) * 2 for value, offset in zip(detail, (left, top, left, top)))
    for i, (profile, title) in enumerate(panels):
        x, y = (i % 2) * (panel_width + 4), (i // 2) * (panel_height + 4)
        image = Image.fromarray(images[profile].astype(np.uint8))
        context = image.crop(rectangle).resize((context_width, context_height), Image.Resampling.NEAREST)
        ImageDraw.Draw(context).rectangle(marked, outline="#ffe58d", width=2)
        inset = image.crop(detail).resize(inset_size, Image.Resampling.NEAREST)
        sheet.paste(context, (x, y + 40))
        sheet.paste(inset, (x + context_width + 12, y + 64))
        labels.text((x + 10, y + 10), title, fill="white", font=title_font)
        labels.text((x + context_width + 12, y + 42), "Robe detail", fill="white", font=detail_font)
    sheet.save(path)


def pose_images(args, profiles, optional=()):
    manifest = json.loads((args.captures / "capture.json").read_text(encoding="utf-8"))
    if args.pose not in manifest["poses"] or not set(profiles) <= manifest["overlay_ticks"].keys():
        raise ValueError("all capture profiles must contain the selected pose")
    width, height = manifest["size"]
    images = {}
    for profile in (*profiles, *(name for name in optional if name in manifest["overlay_ticks"])):
        with Image.open(args.captures / profile / f"{args.pose}.png") as image:
            images[profile] = np.array(image.convert("RGB"), dtype=np.int16)
    if any(image.shape != (height, width, 3) for image in images.values()):
        raise ValueError("capture dimensions do not match")
    return manifest, images


def compare_main(args):
    manifest, images = pose_images(args, PROFILES, optional=("coverage",))
    width, height = manifest["size"]
    profiles = manifest.get("profiles", {})
    counters = manifest.get("dxr_counts", {})
    if any(profiles.get(name, {}).get("shadow_edges", "Sharp") != "Sharp" or
           counters.get(name, {}).get("soft_shadow_dispatches", 0) for name in images):
        raise ValueError("The single-ray oracle requires Sharp shadow captures")
    with np.load(args.oracle) as oracle:
        if int(oracle["tick"]) != manifest["overlay_ticks"]["on"] + args.pose:
            raise ValueError("geometry was traced at a different game tick")
        if tuple(oracle["size"]) != (width, height):
            raise ValueError("geometry was traced at a different resolution")
        if not bool(oracle["include_scene"]):
            raise ValueError("trace all visible scene geometry for the causal proof")
        columns, rows = oracle["pixels"].T
        if not len(columns) or columns.min() < 0 or columns.max() >= width or rows.min() < 0 or rows.max() >= height:
            raise ValueError("oracle pixels are empty or offscreen")
        samples = {profile: image[rows, columns] for profile, image in images.items()}
        off, on, omitted = (samples[name] for name in ("off", "on", "omit"))
        tagged = focused_hits(samples["debug"]) & ~focused_hits(off)
        omitted_tagged = focused_hits(samples["debug-omit"]) & ~focused_hits(off)
        unaffected = ~(tagged | omitted_tagged)
        unmarked_match = (equivalent(samples["debug-omit"], samples["debug"])[unaffected].mean()
                          if unaffected.any() else 0.0)
        # The caster omission changes visibility under the *same* lighting.
        # The Per-pixel reference and the ray-traced result use different illumination.
        evidence = tagged & ~omitted_tagged & visibly_darker(omitted, on)
        if "coverage" in samples:
            evidence &= replacement_coverage(samples["coverage"], off)
        report = {
            "pose": args.pose,
            "visible_robe_pixels": len(columns),
            "tagged_hits_on_robe": int(tagged.sum()),
            "tagged_hits_with_wand_omitted": int(omitted_tagged.sum()),
            "unmarked_baseline_match": float(unmarked_match),
            "lights": [],
        }
        proof = np.zeros(len(columns), dtype=bool)
        for light in sorted(key.removeprefix("cosine_") for key in oracle.files if key.startswith("cosine_")):
            sole_rod_hit = (
                (oracle[f"first_name_{light}"] == "rod")
                & np.isfinite(oracle[f"staff_distance_{light}"])
                & ~np.isfinite(oracle[f"other_distance_{light}"])
                & (oracle[f"cosine_{light}"] >= 0.2)
            )
            confirmed = sole_rod_hit & evidence
            proof |= confirmed
            report["lights"].append({
                "light": int(light),
                "sole_rod_hits_on_robe": int(sole_rod_hit.sum()),
                "confirmed_pixels": int(confirmed.sum()),
            })
        report["confirmed_pixels"] = int(proof.sum())
        report["passed"] = bool(not omitted_tagged.any() and proof.any() and unmarked_match >= 0.995)
        if proof.any():
            report["median_rgb_recovery"] = np.median(omitted[proof] - on[proof], axis=0).tolist()
            report["example_pixels"] = np.stack((columns[proof], rows[proof]), axis=1)[:8].tolist()
            left = max(0, int(columns[proof].min()) - width // 14)
            top = max(0, int(rows[proof].min()) - height // 7)
            right = min(width, int(columns[proof].max()) + width // 14)
            bottom = min(height, int(rows[proof].max()) + height // 16)
            if args.image and report["passed"]:
                center = len(columns[proof]) // 2
                detail_center = int(columns[proof][center]), int(rows[proof][center])
                diagnostic = images["off"].copy()
                diagnostic[rows[proof], columns[proof]] = images["debug"][rows[proof], columns[proof]]
                images["debug"] = diagnostic
                proof_sheet(args.image, images, (left, top, right, bottom), detail_center)
    print(json.dumps(report, indent=2))
    return 0 if report["passed"] else 1


def comparison_sheet(path, images, rectangle, panels, scale=2):
    left, top, right, bottom = rectangle
    width, height = (right - left) * scale, (bottom - top) * scale + 35
    sheet = Image.new("RGB", (2 * width + 4, 2 * height + 4), "#191f25")
    labels = ImageDraw.Draw(sheet)
    font = ImageFont.load_default(size=20)
    for i, (profile, name) in enumerate(panels):
        x, y = (i % 2) * (width + 4), (i // 2) * (height + 4)
        image = Image.fromarray(images[profile].astype(np.uint8)).crop(rectangle)
        sheet.paste(image.resize((width, height - 35), Image.Resampling.NEAREST), (x, y + 35))
        labels.text((x + 10, y + 8), name, fill="white", font=font)
    sheet.save(path)


def compare_shadow_styles(args):
    manifest, images = pose_images(args, SHADOW_STYLE_PROFILES)
    for name, mode in SHADOW_STYLE_PROFILES.items():
        profile = manifest["profiles"][name]
        if profile["shadow_edges"] != mode.shadow_edges:
            raise ValueError(f"Expected {mode.shadow_edges} shadows for {name}")
    geometry_path = args.captures / "on/geometry.txt"
    tick, camera_id, geometry, _ = read_geometry(geometry_path)
    camera = read_camera(geometry_path.with_suffix(".txt.camera"))
    if (tick != manifest["overlay_ticks"]["on"] + args.pose or (tick, camera_id) !=
            (camera.tick, camera.camera_id) or camera.size != tuple(manifest["size"])):
        raise ValueError("Geometry and camera do not match the requested pose")
    # Select visible robe pixels by camera rays only. The paired captures
    # measure the wand's contribution under each light-sampling mode.
    pixels, _, _, _ = world_samples(
        geometry, *camera.size, *camera.projection[:2], camera.viewport,
        "body", (1, 2, 3), camera.rect, camera.sample_delta, camera.projection[2:],
    )
    columns, rows = pixels.T
    samples = {name: image[rows, columns] for name, image in images.items()}
    sharp = visibly_darker(samples["omit"], samples["on"])
    soft = visibly_darker(samples["soft-omit"], samples["soft"])
    strength_sharp = samples["omit"] - samples["on"]
    strength_soft = samples["soft-omit"] - samples["soft"]
    changed = (sharp | soft) & (np.max(np.abs(strength_sharp - strength_soft), axis=1) >= 4)
    confirmed = sharp | soft
    report = {
        "pose": args.pose,
        "visible_robe_pixels": len(pixels),
        "sharp_wand_shadow_pixels": int(sharp.sum()),
        "soft_wand_shadow_pixels": int(soft.sum()),
        "soft_only_wand_shadow_pixels": int((soft & ~sharp).sum()),
        "changed_wand_shadow_pixels": int(changed.sum()),
        "passed": bool(sharp.any() and soft.any() and changed.any()),
    }
    if soft.any():
        report["soft_median_rgb_recovery"] = np.median(strength_soft[soft], axis=0).tolist()
    if args.image and report["passed"]:
        width, height = camera.size
        rectangle = (max(0, int(columns[confirmed].min()) - width // 14),
                     max(0, int(rows[confirmed].min()) - height // 7),
                     min(width, int(columns[confirmed].max()) + width // 14),
                     min(height, int(rows[confirmed].max()) + height // 16))
        detail = np.flatnonzero(soft & changed)
        if not detail.size:
            detail = np.flatnonzero(changed)
        detail_center = tuple(map(int, pixels[detail[len(detail) // 2]]))
        proof_sheet(args.image, images, rectangle, detail_center, (
            ("on", "Sharp"), ("soft", "Soft"),
            ("omit", "Sharp, wand excluded from rays"),
            ("soft-omit", "Soft, wand excluded from rays"),
        ))
    print(json.dumps(report, indent=2))
    return 0 if report["passed"] else 1


def compare_ao(args):
    manifest, images = pose_images(args, AO_PROFILES)
    if manifest.get("suite") not in ("ao", "all"):
        raise ValueError("use an AO suite capture")
    width, height = manifest["size"]
    # Include Twila and scene geometry near her, above the dialogue box.
    rectangle = int(width * 0.69), int(height * 0.47), width, int(height * 0.775)
    left, top, right, bottom = rectangle
    samples = {profile: image[top:bottom, left:right].reshape(-1, 3) for profile, image in images.items()}
    off, shadows, ao, both = (samples[profile] for profile in ("off", "on", "ao", "both"))
    raster_ao_pixels = visibly_darker(off, ao)
    ray_ao_pixels = visibly_darker(shadows, both)
    raster_ssao_pixels = visibly_darker(off, samples["ssao"])
    ray_ssao_pixels = visibly_darker(shadows, samples["ssao-and-lighting"])
    # Compare AO within each lighting path. The ray path may brighten or
    # darken a surface relative to the original GX lighting equation.
    stable = np.array_equal(images["ao"], images["ao-repeat"])
    no_stacking = np.array_equal(images["ao"], images["ao-with-screen-setting"])
    report = {
        "pose": args.pose,
        "scene_pixels": len(off),
        "ray_ao_darker_with_per_pixel_lighting": int(raster_ao_pixels.sum()),
        "ray_ao_darker_with_ray_traced_lighting": int(ray_ao_pixels.sum()),
        "strong_ao_darker_with_per_pixel_lighting": int(raster_ssao_pixels.sum()),
        "strong_ao_darker_with_ray_traced_lighting": int(ray_ssao_pixels.sum()),
        "same_pose_ao_exact_match": stable,
        "screen_space_preference_did_not_stack": no_stacking,
        "dxr_counts": manifest["dxr_counts"],
        "screen_ao_counts": manifest.get("screen_ao_counts", {}),
    }
    report["passed"] = bool(
        min(raster_ao_pixels.sum(), ray_ao_pixels.sum(), raster_ssao_pixels.sum(), ray_ssao_pixels.sum()) >= 25
        and stable and no_stacking
    )
    if args.image and report["passed"]:
        comparison_sheet(args.image, images, rectangle, (
            ("off", "Per-pixel Lighting, AO Off"),
            ("on", "Ray Traced Lighting, AO Off"),
            ("ao", "Per-pixel Lighting, Ray Traced AO"),
            ("both", "Ray Traced Lighting and AO"),
        ))
    print(json.dumps(report, indent=2))
    return 0 if report["passed"] else 1


def compare_lighting(args):
    manifest, images = pose_images(args, LIGHTING_PROFILES)
    values = {name: image.reshape(-1, 3) for name, image in images.items()}
    off, on = values["off"], values["on"]
    tint, ray_tint, coverage = (values[name] for name in ("raster-tint", "ray-raster-tint", "coverage"))
    marked = replacement_coverage(coverage, off)
    raster_perturbation = np.max(np.abs(off - tint), axis=1) >= 16
    eligible_control = marked & raster_perturbation
    equal = equivalent(on, ray_tint)
    changed = np.max(np.abs(on - ray_tint), axis=1)
    replaced = {name: manifest["dxr_counts"][name].get("lighting_replaced", 0)
                for name in ("on", "ray-raster-tint")}
    report = {
        "pose": args.pose,
        "eligible_replacement_pixels": int(marked.sum()),
        "pixels_where_gx_tint_changed_the_original_result": int(raster_perturbation.sum()),
        "tint_control_pixels_with_ray_replacement": int(eligible_control.sum()),
        "unchanged_ray_pixels_with_tinted_raster": int((eligible_control & equal).sum()),
        "maximum_rgb_delta_at_tint_control_pixels": int(changed[eligible_control].max(initial=0)),
        "replacement_composites": replaced,
        "original_vs_per_pixel_changed_pixels": int((~equivalent(values["original"], off)).sum()),
    }
    report["passed"] = bool(eligible_control.sum() >= 25 and equal[eligible_control].all() and all(replaced.values()))
    if args.image and report["passed"]:
        width, height = manifest["size"]
        rectangle = int(width * 0.69), int(height * 0.47), width, int(height * 0.775)
        comparison_sheet(args.image, images, rectangle, (
            ("off", "Per-pixel Lighting"),
            ("on", "Ray Traced Lighting"),
            ("raster-tint", "Per-pixel with test tint"),
            ("ray-raster-tint", "Ray Traced with test tint underneath"),
        ))
    print(json.dumps(report, indent=2))
    return 0 if report["passed"] else 1


def compare_treetop(args):
    manifest, images = pose_images(args, BOARD_PROFILES)
    if manifest.get("suite") != "treetop" or args.pose != 180:
        raise ValueError("the board exclusions are measured at the W01 flyover pose 180")
    width, height = manifest["size"]
    # Interior samples of the visible river and tree trunk, away from their edges.
    unshaded_regions = {"water": (754, 170, 830, 205), "tree": (249, 172, 325, 202)}
    marked = replacement_coverage(images["coverage"].reshape(-1, 3), images["off"].reshape(-1, 3))
    marked = marked.reshape(height, width)
    same = {}
    raw_off_same = {}
    water_replaced = 0
    for name, (x0, y0, x1, y1) in unshaded_regions.items():
        x0, x1 = x0 * width // 960, x1 * width // 960
        y0, y1 = y0 * height // 720, y1 * height // 720
        untouched = images["grounding-only"][y0:y1, x0:x1].reshape(-1, 3)
        same[name] = {mode: float(equivalent(
            untouched, images[mode][y0:y1, x0:x1].reshape(-1, 3)).mean())
            for mode in ("ssao", "ao")}
        raw_off_same[name] = float(equivalent(untouched, images["off"][y0:y1, x0:x1].reshape(-1, 3)).mean())
        if name == "water":
            water_replaced = int(marked[y0:y1, x0:x1].sum())
    geometry_modes = ("on", "ssao-and-lighting", "both")
    snapshots = {}
    offsets = {}
    excluded = {}
    backgrounds = {}
    for mode in geometry_modes:
        tick, camera, geometry, _ = read_geometry(args.captures / mode / "geometry.txt")
        snapshots[mode] = geometry
        offsets[mode] = (tick - manifest["overlay_ticks"][mode], camera)
        excluded[mode] = sorted(set(geometry.names) & set(BOARD_EXCLUDED_CASTERS))
        backgrounds[mode] = sorted(set(geometry.names) & set(BOARD_AO_BACKGROUNDS))
    geometry_poses_match = len(set(offsets.values())) == 1
    moved = {}
    for name in BOARD_GROUNDED_CASTERS:
        off, ssao, ray = (snapshots[mode].triangles[snapshots[mode].names == name] for mode in geometry_modes)
        if not len(off) or off.shape != ssao.shape or off.shape != ray.shape:
            continue
        if np.array_equal(ssao, ray):
            moved[name] = int((np.max(np.abs(off - ssao), axis=2) > 0.05).sum())
    report = {
        "pose": args.pose,
        "real_board_pixels_with_ray_traced_lighting": int(marked.sum()),
        "water_pixels_with_ray_traced_lighting": water_replaced,
        "unshaded_region_match_with_same_grounding": same,
        "off_unshaded_region_match_to_corrected_geometry": raw_off_same,
        "geometry_tick_and_camera": offsets,
        "excluded_mesh_names_found_in_acceleration_structure": excluded,
        "ao_background_names_found_in_acceleration_structure": backgrounds,
        "corrected_triangle_vertices_by_mesh": moved,
    }
    report["passed"] = bool(
        marked.sum() >= 25 and water_replaced == 0
        and geometry_poses_match and not any(excluded.values()) and any(moved.values())
        and not (backgrounds["ssao-and-lighting"] or backgrounds["both"])
        and all(value >= 0.99 for modes in same.values() for value in modes.values())
    )
    if args.image and report["passed"]:
        comparison_sheet(args.image, images, (0, 0, width, height), (
            ("off", "Ambient Occlusion Off"),
            ("ssao", "Ambient Occlusion Strong"),
            ("ao", "Ray Traced Ambient Occlusion"),
            ("both", "Ray Traced Lighting and AO"),
        ), scale=1)
    print(json.dumps(report, indent=2))
    return 0 if report["passed"] else 1


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(required=True)
    runner = commands.add_parser("capture", help="capture the isolated board selector or Towering Treetop")
    runner.add_argument("--exe", required=True, type=lambda value: Path(value).resolve())
    runner.add_argument("--out", required=True, type=lambda value: Path(value).resolve(),
                        help="fresh scratch directory for the isolated game and frame evidence")
    runner.add_argument("--suite", choices=SUITES, default="shadow")
    runner.add_argument("--profile", action="append", choices=sorted({key for suite in SUITES.values() for key in suite}),
                        help="run only the selected profiles (default runs the full suite)")
    runner.add_argument("--ticks", help="comma-separated ticks relative to the fixture overlay start")
    runner.add_argument("--tick-hz", type=int, choices=(60, 120), default=60,
                        help="run at 120 for quick capture, or 60 for normal gameplay pacing")
    runner.add_argument("--size", default="1440x1080")
    runner.add_argument("--geometry-tick", type=int, help="dump on-profile geometry this many ticks after Twila loads")
    runner.set_defaults(run=capture_main)
    compare = commands.add_parser("compare", help="measure rod shadowing at independently traced robe pixels")
    compare.add_argument("--captures", required=True, type=Path)
    compare.add_argument("--pose", required=True, type=int)
    compare.add_argument("--oracle", required=True, type=Path, help="NPZ from twila_shadow_oracle.py")
    compare.add_argument("--image", type=Path, help="optional four-panel PNG evidence")
    compare.set_defaults(run=compare_main)
    styles = commands.add_parser("compare-shadow-styles", help="measure Sharp and Soft wand shadows")
    styles.add_argument("--captures", required=True, type=Path)
    styles.add_argument("--pose", type=int, default=734)
    styles.add_argument("--image", type=Path, help="optional four-panel PNG evidence")
    styles.set_defaults(run=compare_shadow_styles)
    ao = commands.add_parser("compare-ao", help="measure independent ray-traced effects and same-pose stability")
    ao.add_argument("--captures", required=True, type=Path)
    ao.add_argument("--pose", type=int, default=734)
    ao.add_argument("--image", type=Path, help="optional four-panel PNG evidence")
    ao.set_defaults(run=compare_ao)
    lighting = commands.add_parser("compare-lighting", help="verify that ray-traced lighting replaces the original GX light")
    lighting.add_argument("--captures", required=True, type=Path)
    lighting.add_argument("--pose", type=int, default=734)
    lighting.add_argument("--image", type=Path, help="optional four-panel raster tint evidence")
    lighting.set_defaults(run=compare_lighting)
    board = commands.add_parser("compare-treetop", help="verify matching W01 grounding and receiver exclusions")
    board.add_argument("--captures", required=True, type=Path)
    board.add_argument("--pose", type=int, default=180)
    board.add_argument("--image", type=Path, help="optional board pose comparison")
    board.set_defaults(run=compare_treetop)
    args = parser.parse_args()
    return args.run(args)


if __name__ == "__main__":
    raise SystemExit(main())
