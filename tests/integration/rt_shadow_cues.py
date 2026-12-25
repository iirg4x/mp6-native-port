"""Check gameplay shadow cues in an isolated Windows D3D12 build.

Run with --exe, --disc-root and a new --out directory. The fixed seed,
players and un-interpolated 896 x 504 window make the cage impact ticks and
image regions reproducible. Keep the original captures for visual review.
"""
import argparse
import csv
import json
import os
from pathlib import Path
import re
import subprocess
import sys

import numpy as np
from PIL import Image

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT))
from tests.integration.background_qa import background_process_flags, isolate_background
from tests.integration.render_frame_contact_sheet import frame
from tests.integration.twila_shadow_qa import FAIL_MARKERS, diagnostic_counts, stage_runtime
from tools.host_cpus import apply_cpu_exclusion

# Tick of impact and the corresponding landing zone, in drop order.
IMPACTS = {
    667: (272, 130, 420, 222),
    743: (227, 255, 405, 385),
    813: (477, 130, 625, 222),
    888: (490, 255, 671, 385),
}
CAGES = sorted(tick + offset for tick in IMPACTS for offset in (-20, -10, -2, -1, 0, 1))
# Sample the cap and two gaps between spokes twenty ticks before each
# impact, while the falling cage and moving Goombas leave them visible.
# Coordinates are in the full capture, not relative to the landing zone.
CAGE_OPENINGS = {
    667: ((355, 176), (293, 185), (395, 163)),
    743: ((290, 323), (255, 332), (376, 337)),
    813: ((549, 169), (594, 186), (497, 189)),
    888: ((552, 319), (632, 332), (510, 337)),
}
MARKERS = [100, 260, 420, 660, 900, 1220, 1560]
# The stock pass draws these contacts on surfaces the traced shadows miss.
# Compare at the same poses and allow for lit feet and soft edge differences.
# overlay, name, ticks, EFB rectangle, maximum brightened pixels per frame
# Stay below the white spike that crosses the shell at tick 815.
SLIDE_CONTACT = ("m623dll", "shell_rim", [660, 815, 1220], (178, 390, 270, 419), 12)
NIGHT_BEACH = (
    ("m623dll", "beach_player", [1790, 1840], (464, 299, 558, 334), 15),
    ("m623dll", "beach_palm", [1790, 1840], (106, 190, 279, 232), 30),
)
# The landing disc is switched off along the moving course. Its first
# and last appearances must survive even away from the dust puffs.
# The upper player's landing must not relight the lower camera.
OPPOSITE_TOWER = ("m643dll", "opposite_tower", [3100], (673, 259, 714, 336), 20)
RUNNER_CONTACTS = (
    ("m643dll", "runner_start", [100], (269, 343, 333, 364), 40),
    ("m643dll", "runner_landing", [3100, 3150], (440, 216, 503, 241), 50),
)
# Check the small discs at the ladder bases separately. At night the
# player's silhouette falls farther forward and misses these positions.
CLEANER_CONTACTS = (
    ("m645dll", "red_ladder", [815], (98, 449, 128, 456), 8),
    ("m645dll", "blue_ladder", [815], (763, 449, 792, 456), 8),
)
# Freeze Frame's moving target has its own contact beneath the feet.
# The nearby tripod uses a different shadow path.
PHOTO_CONTACTS = (
    ("m603dll", "photo_target", [70], (810, 343, 888, 357), 12),
)
# The bone is moving above the course in two different viewports.
# A displaced silhouette does not mark the landing point below it.
BONE_CONTACTS = (
    ("m650dll", "bone_soft_edge", [772, 775], (560, 190, 589, 204), 5),
    ("m650dll", "bone_upper_right", [778], (568, 175, 590, 192), 5),
    ("m650dll", "bone_lower_right", [815], (552, 418, 570, 433), 5),
)
CAR_CONTACTS = (
    ("m644dll", "left_car", [420, 660], (130, 460, 311, 500), 300),
    ("m644dll", "right_car", [420, 660], (567, 460, 757, 500), 300),
)
CONTACTS = (
    SLIDE_CONTACT,
    # A player passes from wood to the small red rug. Losing coverage
    # along its top edge leaves a bright two-pixel seam across the shadow.
    ("m634dll", "dust_rug_border", [778], (562, 364, 568, 368), 4),
    # Small moving hazards paint contacts independently of the arena lights.
    ("m606dll", "circuit_orbs", [1220], (103, 0, 175, 35), 12),
    *RUNNER_CONTACTS,
    *CLEANER_CONTACTS,
    *PHOTO_CONTACTS,
    *BONE_CONTACTS,
    ("m643dll", "runner", [3030, 3040], (442, 216, 501, 240), 100),
    OPPOSITE_TOWER,
    *CAR_CONTACTS,
    ("m645dll", "cleaners", [100, 260], (10, 355, 880, 440), 180),
    ("m675dll", "grass", [660, 900, 1220], (135, 380, 727, 409), 210),
    ("m633dll", "cannon_base", [260], (359, 211, 530, 335), 450),
)


def capture(args, overlay, name, ticks, *, expected_shape=(504, 890), input_script=None, **options):
    dest = args.out / name
    dest.mkdir()
    (dest / "prefs").mkdir()
    env = {k: v for k, v in os.environ.items() if not k.startswith("MP6_")}
    isolate_background(env, args.exe)
    env.update(
        MP6_QA_USER_PATH=str(dest / "prefs"), MP6_GPU_CACHE_PATH=str(args.out / "cache"),
        MP6_LAUNCHER="0", MP6_DISC_ROOT=str(args.disc_root), MP6_BOOT_TO="selmenu",
        MP6_AUTO_START_TICKS="60,150", MP6_TEST_LOAD_DLL=overlay, MP6_TEST_LOAD_DLL_HOLD="1",
        MP6_TEST_ALL_COM="2", MP6_TEST_FRAND_SEED="1", MP6_TEST_CHARS="0,1,2,3",
        MP6_WINDOW_SIZE="896x504", MP6_TICK_HZ="0", MP6_VSYNC="0",
        MP6_ENH_UNLOCKED_FPS="0", MP6_UNLOCKED_FPS="0", MP6_ENH_WIDESCREEN="1",
        MP6_ENH_AA="0", MP6_ENH_BLOOM="0", MP6_ENH_AMBIENT_OCCLUSION="0",
        MP6_ENH_SHADOW_QUALITY="4", MP6_SOFTEN_PACKED="0", MP6_PER_PIXEL_LIGHTING="1",
        MP6_RT_SHADOWS="1", MP6_SHADOW_SOFT="0", MP6_RT_AO="0", MP6_RT_DIAG="1",
        MP6_FRAME_DUMP=str(dest / "frames"), MP6_FRAME_DUMP_TRIGGER=f"ovl.start={overlay}",
        MP6_FRAME_DUMP_TICKS=",".join(map(str, ticks)), MP6_PERF=str(dest / "run.perf"),
        MP6_PERF_SCENE=overlay, MP6_PERF_TICKS=str(max(ticks) + 18), MP6_PERF_GPU="0",
    )
    env.update(options)
    script = input_script or f"timeout:90000;waitev:ovl.start/{overlay};period:30;pressuntil:a/ovl.start"
    print(f"Capturing {name}", flush=True)
    log_file = dest / "game.log"
    with log_file.open("wb") as stream:
        subprocess.run([str(args.exe), str(max(ticks) + 50000), "--input-script", script],
                       cwd=dest, env=env, stdout=stream, stderr=subprocess.STDOUT,
                       creationflags=background_process_flags(), timeout=180, check=True)
    log = log_file.read_text(errors="replace")
    if "[BACKGROUND-QA] verified hidden=1 input-subsystems=0" not in log or "API: D3D12" not in log:
        raise ValueError(f"Missing isolated D3D12 session in {log_file}")
    if options.get("MP6_TEST_MG_NIGHT") and "[DLLSTUB-TEST] night minigame " not in log:
        raise ValueError(f"Night scene did not start in {log_file}")
    if options.get("MP6_TEST_BLOCK_STAR_DUO") and "[DLLSTUB-TEST] two-player Block Star" not in log:
        raise ValueError(f"Two-player layout did not start in {log_file}")
    if any(m in log for m in (*FAIL_MARKERS, "retaining last presented frame", "stock shadows cannot")):
        raise ValueError(f"Rendering or playback failure in {log_file}")
    counts = diagnostic_counts(log, "MP6-RT")
    if env["MP6_RT_SHADOWS"] == "1":
        if not counts.get("shadows_composited") or counts.get("unavailable"):
            raise ValueError(f"Missing ray-traced shadows in {log_file}")
    elif counts.get("shadows_composited"):
        raise ValueError(f"Stock reference unexpectedly traced shadows in {log_file}")
    if env["MP6_SHADOW_SOFT"] == "1" and not counts.get("soft_shadow_dispatches"):
        raise ValueError("Soft shadow profile did not run")
    if env["MP6_RT_AO"] == "1" and not counts.get("ao_composited"):
        raise ValueError("Ray-traced ambient occlusion did not run")
    start = int(re.search(rf"^\[EVENT\] ovl.start={overlay} .*?tick=(\d+)", log, re.M)[1])
    images = {}
    with (dest / "frames/index.csv").open() as index:
        for row in csv.DictReader(index):
            tick, pixels = frame(dest / "frames" / f"f{int(row['seq']):06}.mfd")
            rgb = pixels[:, :, :3]
            if rgb.shape[:2] != expected_shape:
                raise ValueError(f"Unexpected EFB size in {name} at {tick}")
            images[tick - start] = rgb
            Image.fromarray(rgb).save(dest / f"{tick - start}.png")
    if sorted(images) != ticks:
        raise ValueError(f"Missed {name} frames. Captured {sorted(images)}")
    return images


def check_cages(control, images):
    areas = {}
    for impact, (x0, y0, x1, y1) in IMPACTS.items():
        samples = {}
        for tick in CAGES:
            if not impact - 20 <= tick <= impact + 1:
                continue
            # Compare only the projected footprint. World lighting and the
            # descending cage itself are present in the omitted control.
            delta = control[tick][y0:y1, x0:x1].astype(float) - images[tick][y0:y1, x0:x1]
            samples[tick] = int(np.count_nonzero(delta.mean(axis=2) > 20))
            if tick == impact - 20:
                cap, left, right = (
                    delta[y - y0 - 1:y - y0 + 2, x - x0 - 1:x - x0 + 2].mean()
                    for x, y in CAGE_OPENINGS[impact]
                )
                if cap < 25 or max(left, right) > 10:
                    raise ValueError(f"Lost cage outline at {tick}, cap {cap:.1f}, gaps {left:.1f} and {right:.1f}")
        before = min(area for t, area in samples.items() if t < impact)
        after = max(samples[impact], samples[impact + 1])
        if before < 950 or after > 700 or after > before * 0.45:
            raise ValueError(f"Missing or lingering warning near tick {impact}, measured {samples}")
        areas[impact] = samples
    return areas


def check_garden_width(args):
    """At the 13:6 phone ratio, retain all four stations and the open cage cues."""
    options = dict(MP6_WINDOW_SIZE="1092x504", expected_shape=(504, 1092))
    frames = capture(args, "m620dll", "garden_phone", [540, *CAGES], **options)
    control = capture(args, "m620dll", "garden_phone_omitted", CAGES,
                      MP6_RT_SHADOW_QA_OMIT="1", **options)
    r, g, b = np.moveaxis(frames[540].astype(float), 2, 0)
    green = (g > 48) & (r < g * 0.48) & (b < g * 0.75)
    red = (r > 105) & (g < 62) & (b < 75)
    pink = (r - b > 20) & (r - g > 70) & (b > 100)
    road = (r > 210) & (r > g + 12) & (b < 175)
    siding = (r > 95) & (g < 162) & (r - b > 18)
    regions = (
        ("upper left", red[75:114, 361:397], 100),
        ("upper right", green[74:116, 696:736], 100),
        ("lower left", pink[335:399, 245:310], 900),
        ("lower right", green[315:383, 764:823], 900),
        ("left path", road[92:201, 2:104], 3200),
        ("right path", road[340:362, 1013:1056], 800),
        ("pink house", siding[4:16, 919:941], 160),
    )
    counts = {}
    for label, mask, minimum in regions:
        counts[label] = int(mask.sum())
        if counts[label] < minimum:
            raise ValueError(f"Garden clipped at {label}, found {counts[label]} samples")
    if min(r[5:72, 1:104].std(), r[7:134, 1000:1083].std()) < 6:
        raise ValueError("The extra grass at the sides has lost its texture")
    # The 890-pixel reference aperture is centered in the wider frame.
    def center(images):
        return {tick: images[tick][:, 101:991] for tick in CAGES}

    return {"regions": counts, "impacts": check_cages(center(control), center(frames))}


def check_projection_repeatability(args):
    """Replaying the same camera must not move receiver edges between pixels."""
    report = {}
    # Snow Whirled uses two camera views. The top of the arena in Pokey
    # Punch-out also exposes small shifts in the reconstructed ray origin.
    for overlay, ticks in (
        ("m608dll", [180, 260, 420, 540, 815, 1100, 1220, 1790, 1840, 1950]),
        ("m621dll", [1700, 1790, 1840, 1950, 2070]),
    ):
        options = dict(MP6_TEST_MG_NIGHT="1", MP6_GX_UBER="0", MP6_SHADOW_SOFT="1", MP6_RT_AO="1")
        first = capture(args, overlay, overlay + "_edges_a", ticks, **options)
        second = capture(args, overlay, overlay + "_edges_b", ticks, **options)
        report[overlay] = {}
        for tick in ticks:
            delta = np.abs(first[tick].astype(np.int16) - second[tick]).max(axis=2)
            report[overlay][tick] = int(delta.max())
            changed = int(np.count_nonzero(delta > 2))
            if changed:
                raise ValueError(f"{overlay} shifted {changed} pixels by over two levels at tick {tick}")
    return report


def check_static_msaa(args):
    """Compare fixed scenery within each camera angle, including the fallback shader."""
    def ranges(key, frames, ticks, regions):
        peaks = []
        for x0, y0, x1, y1 in regions:
            patches = np.stack([frames[t][y0:y1, x0:x1] for t in ticks])
            peak = int(np.ptp(patches, axis=0).max())
            if peak > 2:
                raise ValueError(f"{key} edge near {(x0, y0)} changed by {peak} levels")
            peaks.append(peak)
        return peaks

    report = {}
    lighting = (("original", {"MP6_RT_SHADOWS": "0"}), ("ambient", {"MP6_RT_AO": "1"}))
    pane = [260, 420, 540, 610, 660, 870, 1060]
    for suffix, options in lighting:
        key = "pane_night_" + suffix
        frames = capture(args, "m635dll", key, pane, MP6_ENH_AA="1", MP6_TEST_MG_NIGHT="1", **options)
        report[key] = ranges(key, frames, pane, ((661, 76, 676, 91),))

    # In Clean Team the camera moves up from the doors to the upper windows.
    # A spike can occur with the fallback shader even with all lighting off.
    doors = ((502, 335, 530, 353), (54, 335, 82, 353), (711, 224, 716, 240), (514, 284, 522, 292))
    trim = ((129, 50, 330, 66), (558, 50, 754, 66))
    opening = [100, 157, 180, 190, 256, 260, 311, 320, 344, 420]
    playing = [610, 712, 815, 1450]
    fallback = (
        ("fallback_original", {"MP6_GX_UBER": "2", "MP6_RT_SHADOWS": "0"}),
        ("fallback_sharp", {"MP6_GX_UBER": "2"}),
        ("fallback_soft", {"MP6_GX_UBER": "2", "MP6_RT_AO": "1", "MP6_SHADOW_SOFT": "1"}),
    )
    for time, scene in (("day", {}), ("night", {"MP6_TEST_MG_NIGHT": "1"})):
        for suffix, options in lighting + fallback:
            key = f"doors_{time}_{suffix}"
            intro, game = opening, playing
            if "MP6_GX_UBER" in options:
                intro = sorted(opening + [158, 343, 355])
                game = sorted(playing + [900, 1030, 1840, 1950, 2660])
            frames = capture(args, "m645dll", key, intro + game, MP6_ENH_AA="1", **scene, **options)
            report[key] = ranges(key, frames, intro, doors) + ranges(key, frames, game, trim)
            for x0, y0, x1, y1 in trim:
                red, green, blue = frames[game[0]][y0:y1, x0:x1].transpose(2, 0, 1)
                if np.count_nonzero((red > 145) & (green > 110) & (blue < 135)) < 30:
                    raise ValueError(f"{key} missing upper window trim near {(x0, y0)}")
    return report


def check_clockwork_edges(args):
    """The star dome fades into the sky. The chain keeps its original width across cameras."""
    options = {"MP6_ENH_AA": "1", "MP6_TEST_BOARD_NIGHT": "1", "MP6_RT_SHADOWS": "0"}
    stock = capture(args, "w06dll", "clockwork_sky", [100, 122], **options)
    shaded = capture(args, "w06dll", "clockwork_chain", [100, 122], MP6_RT_AO="1", **options)
    result = {}
    for name, frames in (("stock", stock), ("ambient", shaded)):
        sky = frames[100].astype(np.int16)
        # At the upper boundary of the star shell, the same clouds span
        # both sides of the edge. A wrapped alpha makes a bright dotted arc.
        strip = sky[51, 282:359]
        adjacent = (sky[49, 282:359] + sky[53, 282:359]) // 2
        gain = int((strip - adjacent).max())
        stars = int(np.count_nonzero(sky[:38, :270].min(axis=2) > 180))
        if gain > 6 or stars < 4:
            raise ValueError(f"Clockwork Castle {name} sky gained {gain} levels with {stars} star pixels")
        result[name] = {"gain": gain, "stars": stars}
    for tick, box in ((100, (90, 162, 107, 210)), (122, (60, 146, 78, 202))):
        x0, y0, x1, y1 = box
        before = stock[tick][y0:y1, x0:x1].astype(np.int16)
        after = shaded[tick][y0:y1, x0:x1].astype(np.int16)
        width = [int(np.count_nonzero(im.min(axis=2) > 185)) for im in (before, after)]
        if min(width) < 30 or abs(width[1] - width[0]) > 2 or (after - before).max() > 2:
            raise ValueError(f"Clockwork Castle chain changed coverage at tick {tick} from {width[0]} to {width[1]}")
        result[str(tick)] = width
    return result


def check_picture_hint(args):
    """Distorting the same image must keep each part of the hint in place."""
    # At this scale a single wrong sample in the normal map can pull a
    # blue piece of the backdrop over a white cloud, or vice versa.
    points = {900: (413, 231), 1220: (415, 235), 1870: (413, 236), 2240: (458, 202)}
    ticks = sorted(points)
    options = {"MP6_ENH_AA": "1"}
    plain = capture(args, "micquizohdedll", "hint_plain", ticks, MP6_RT_SHADOWS="0", **options)
    shaded = capture(args, "micquizohdedll", "hint_lit", ticks, MP6_RT_AO="1", MP6_SHADOW_SOFT="1", **options)
    peaks = {}
    for tick, (x, y) in points.items():
        region = np.s_[y - 2 : y + 3, x - 2 : x + 3]
        original = plain[tick][region]
        difference = np.abs(shaded[tick][region].astype(np.int16) - original)
        peak = int(difference.max())
        if peak > 2:
            raise ValueError(f"Lighting shifted the hint at {tick} by {peak} levels")
        r, g, b = original[2, 2]
        if tick == 900:
            aligned = r < 150 and g >= 170 and b >= 215
        else:
            aligned = min(r, g, b) >= 210
        if not aligned or (tick == 1220 and original[:, :, 0].min() < 180):
            raise ValueError(f"Misplaced hint at {tick} near {(x, y)}")
        peaks[tick] = peak
    return peaks


def check_lift_and_rocket(args):
    """AO may darken a surface. It must not expose the brighter sample behind its edge."""
    report = {}
    for scene, key, areas in (
        ("m608dll", "lift", {60: (554, 115, 630, 191), 1450: (50, 0, 168, 43)}),
        ("m658dll", "rocket", {100: (353, 112, 488, 254), 420: (396, 25, 482, 158),
                                4660: (384, 341, 511, 400)}),
    ):
        ticks = sorted(areas)
        options = {"MP6_ENH_AA": "1", "MP6_RT_SHADOWS": "0"}
        plain = capture(args, scene, key + "_original", ticks, **options)
        shaded = capture(args, scene, key + "_ao", ticks, MP6_RT_AO="1", **options)
        for tick, (x0, y0, x1, y1) in areas.items():
            region = np.s_[y0:y1, x0:x1]
            image = plain[tick][region]
            change = shaded[tick][region].astype(np.int16) - image
            gain = int(change.max())
            if np.ptp(image) < 80 or gain > 8:
                raise ValueError(f"Check the {key} edge at {tick}, peak gain {gain}")
            report[f"{key}_{tick}"] = gain
    return report


def check_highlight_coverage(args):
    """Avoid a second dose of light from one bright MSAA sample."""
    results = {}
    for scene, key, day_night, boxes in (
        ("w02dll", "garage", "MP6_TEST_BOARD_NIGHT", {
            100: ((146, 350, 170, 366),),
            122: ((207, 328, 275, 340),),
        }),
        ("m645dll", "clean", "MP6_TEST_MG_NIGHT", {
            260: ((198, 321, 220, 347), (644, 321, 670, 347)),
        }),
    ):
        for night in (False, True):
            prefix = key + ("_night" if night else "_day")
            options = {"MP6_ENH_AA": "1"}
            if night:
                options[day_night] = "1"
            if key == "garage":
                options["MP6_RT_SHADOWS"] = "0"
            ticks = sorted(boxes)
            before = capture(args, scene, prefix + "_light", ticks, **options)
            after = capture(args, scene, prefix + "_ao", ticks, MP6_RT_AO="1", **options)
            peaks = []
            for tick, regions in boxes.items():
                for x0, y0, x1, y1 in regions:
                    area = np.s_[y0:y1, x0:x1]
                    original = before[tick][area]
                    gain = int((after[tick][area].astype(np.int16) - original).max())
                    if np.ptp(original) < 60 or gain > 8:
                        raise ValueError(f"Check {prefix} at {tick} near {(x0, y0)}, peak gain {gain}")
                    peaks.append(gain)
            results[prefix] = peaks
    return results


def check_boss_coverage(args):
    """The moving boss should cover the same backdrop with AO enabled."""
    points = {100: (435, 188), 712: (715, 109), 1340: (719, 157), 1840: (687, 110)}
    ticks = sorted(points)
    options = {"MP6_ENH_AA": "1", "MP6_SHADOW_SOFT": "1"}
    before = capture(args, "m671dll", "boss_soft", ticks, **options)
    after = capture(args, "m671dll", "boss_contacts", ticks, MP6_RT_AO="1", **options)
    peaks = {}
    for tick, (x, y) in points.items():
        area = np.s_[y - 3 : y + 4, x - 3 : x + 4]
        original = before[tick][area]
        peak = int((after[tick][area].astype(np.int16) - original).max())
        if np.ptp(original) < 50 or peak > 8:
            raise ValueError(f"Check the edge of the boss at {tick} near {(x, y)}, peak gain {peak}")
        peaks[tick] = peak
    return peaks


def check_mode_edges(args):
    """Follow the walkers, text panel, clouds and windmill as the island turns."""
    script = (
        "timeout:90000;waitev:ovl.start/mdseldll;wait:120;press:a;wait:90;press:a;wait:165;"
        "stick:right;wait:130;stick:up;wait:130;stick:left;wait:130;stick:left;wait:130;"
        "stick:down;wait:130;stick:right;wait:130;stick:right;wait:130;stick:left;wait:130;"
        "stick:up;wait:130;stick:right;wait:130;press:a;wait:20000"
    )
    # The two walkers cross in front of the green island. The edge of
    # the window straddles two rows of samples at this scale.
    feet = ((1404, 346, 273), (1462, 338, 313), (1535, 332, 315), (1666, 297, 300))
    window = ((487, 429, 474), (749, 691, 474), (1200, 435, 474),
              (1273, 429, 474), (1535, 692, 474))
    # The pink cloud belongs to the hill. A blade tip passes in front
    # of the sky as the camera turns to the Star Bank.
    island = ((880, 449, 232), (938, 474, 209), (1462, 382, 182))
    reports = {}
    for name, aa, direct, soft in (("single", "0", "0", "0"), ("raster", "1", "0", "0"),
                                   ("sharp", "1", "1", "0"), ("soft", "1", "1", "1")):
        probes = feet + window + island if aa == "1" else feet
        ticks = sorted({p[0] for p in probes})
        frames = [capture(args, "mdseldll", f"mode_{name}_{ao}", ticks, input_script=script,
                          MP6_ENH_AA=aa, MP6_RT_SHADOWS=direct, MP6_SHADOW_SOFT=soft, MP6_RT_AO=ao)
                  for ao in ("0", "1")]
        values = []
        for tick, x, y in probes:
            region = np.s_[y - 2:y + 3, x - 2:x + 3]
            before, after = [images[tick].astype(np.int16) for images in frames]
            gain = int((after[region] - before[region]).max())
            # AO must still shade the scene around the menu.
            shaded = int(np.count_nonzero((before - after).max(axis=2) > 2))
            if gain > 10 or np.ptp(before[region]) < 45 or shaded < 500:
                raise ValueError(f"Mode selection {name} at {(tick, x, y)} gained {gain}, shaded {shaded}")
            values.append((tick, x, y, gain, shaded))
        reports[name] = values
    return reports


def check_scene_edges(args):
    """Keep the original contrast where two surfaces share a 4x pixel."""
    cases = (
        # The diagonal gold strip in the lower right view and the overlapping
        # players behind the winner's platform at night.
        ("m606dll", "circuit_trim", "raster", ((660, 860, 385), (2070, 524, 468)), {}),
        ("m606dll", "circuit_overlap", "raster", ((2230, 583, 368),), {"MP6_TEST_MG_NIGHT": "1"}),
        # The shared piston edge above the winner after the four views merge.
        ("m606dll", "circuit_podium", "raster", ((2230, 423, 209),),
         {"MP6_TEST_MG_NIGHT": "1", "MP6_WINDOW_SIZE": "672x504", "expected_shape": (504, 672),
          "MP6_ENH_WIDESCREEN": "0", "MP6_WIDESCREEN": "0"}),
        # The glove, the conveyor side rail, and the forklift beneath the score.
        ("w02dll", "garage_day", "sharp", ((2240, 237, 398), (2240, 121, 304),
                                           (3850, 19, 378), (3850, 28, 404)), {}),
        ("w02dll", "garage_grille", "raster", ((3250, 26, 400),), {}),
        ("w02dll", "garage_night", "sharp", ((3850, 222, 112), (3850, 28, 404)),
         {"MP6_TEST_BOARD_NIGHT": "1"}),
        ("w02dll", "garage_orb", "raster", ((900, 772, 118), (1800, 772, 117)),
         {"MP6_TEST_BOARD_NIGHT": "1"}),
        # The first cone of light crosses the red and white stripes in 21:9.
        ("w02dll", "garage_spotlight", "raster", ((660, 413, 169), (900, 413, 169)),
         {"MP6_TEST_BOARD_NIGHT": "1", "MP6_WINDOW_SIZE": "1176x504", "expected_shape": (504, 1176)}),
        ("w02dll", "garage_rail_day", "soft", ((660, 394, 64), (900, 394, 64)), {}),
        ("w02dll", "garage_rail_night", "sharp", ((660, 394, 64), (900, 394, 64)),
         {"MP6_TEST_BOARD_NIGHT": "1"}),
        ("m643dll", "tower_windows", "raster", ((1100, 95, 312), (1220, 94, 312), (1220, 95, 312)),
         {"MP6_TEST_MG_NIGHT": "1"}),
        ("m643dll", "runner_glove", "soft", ((2660, 306, 139),), {"MP6_TEST_MG_NIGHT": "1"}),
        ("m643dll", "runner_glove_single", "soft", ((2660, 302, 139),),
         {"MP6_TEST_MG_NIGHT": "1", "MP6_ENH_AA": "0"}),
        ("m627dll", "ball_lane", "sharp", ((2660, 737, 122),), {}),
        ("m627dll", "ball_course", "raster", ((320, 183, 10), (1700, 729, 57), (3030, 615, 342)), {}),
        ("m627dll", "ball_rails", "sharp", ((320, 391, 323), (540, 800, 225), (660, 787, 133)), {}),
        ("m627dll", "ball_wood", "raster", ((1100, 54, 15), (1100, 74, 17), (1450, 36, 56)), {}),
        ("m627dll", "ball_tunnel", "sharp", ((1220, 182, 5), (1450, 37, 58)), {}),
        ("m627dll", "ball_tunnel_lip", "soft", ((1790, 271, 7),), {}),
        ("m627dll", "ball_gate_wide", "sharp", ((1100, 273, 86), (1220, 273, 82)),
         {"MP6_WINDOW_SIZE": "1176x504", "expected_shape": (504, 1176)}),
        ("m608dll", "snow_gate", "raster", ((100, 458, 275),), {}),
        ("m608dll", "snow_rider", "sharp", ((540, 399, 375), (960, 463, 211), (960, 432, 287),
                                             (2020, 377, 215)), {}),
        ("m608dll", "night_lift_wheel", "sharp", ((2660, 504, 188),), {"MP6_TEST_MG_NIGHT": "1"}),
        ("m608dll", "night_lift_rim", "soft", ((2660, 504, 189),), {"MP6_TEST_MG_NIGHT": "1"}),
    )
    results = {}
    for scene, name, lighting, points, options in cases:
        ticks = sorted({tick for tick, _, _ in points})
        options = {"MP6_ENH_AA": "1", **options}
        pair = [capture(args, scene, f"{name}_edge_{ao}", ticks,
                        MP6_RT_SHADOWS="0" if lighting == "raster" else "1",
                        MP6_SHADOW_SOFT="1" if lighting == "soft" else "0",
                        MP6_RT_AO=ao, **options) for ao in ("0", "1")]
        peaks = []
        for tick, x, y in points:
            before, after = [images[tick].astype(np.int16) for images in pair]
            region = np.s_[y - 3:y + 4, x - 3:x + 4]
            gain = int((after[region] - before[region]).max())
            shaded = int(np.count_nonzero((before - after).max(axis=2) > 2))
            if gain > 10 or np.ptp(before[region]) < 45 or shaded < 500:
                raise ValueError(f"{name} at {(tick, x, y)} gained {gain}, shaded {shaded}")
            peaks.append(gain)
        if name.startswith("garage_rail_"):
            # The rear railing stays still while the players roll.
            for frames in pair:
                rail = np.stack([frames[t][61:68, 391:399] for t in ticks])
                if np.ptp(rail, axis=0).max() > 2:
                    raise ValueError(f"The rear railing changed during {name}")
        results[name] = peaks
    return results


def check_moving_edges(args):
    """Check the edges of the caller against the lit doorway and the ball against the course."""
    results = {}
    for scene, tag, points, options in (
        ("m669dll", "caller", {420: (452, 130), 1450: (452, 130), 2020: (452, 130)},
         {"MP6_TEST_MG_NIGHT": "1"}),
        ("m627dll", "ball", {815: (741, 176), 1100: (731, 121), 3170: (737, 53)}, {}),
    ):
        ticks = sorted(points)
        before = capture(args, scene, tag + "_direct", ticks, MP6_ENH_AA="1", **options)
        after = capture(args, scene, tag + "_ao", ticks, MP6_ENH_AA="1", MP6_RT_AO="1", **options)
        peaks = []
        for tick, (x, y) in points.items():
            region = np.s_[y - 2 : y + 3, x - 2 : x + 3]
            original = before[tick][region]
            gain = int((after[tick][region].astype(np.int16) - original).max())
            if np.ptp(original) < 100 or gain > 8:
                raise ValueError(f"Check the {tag} at tick {tick} near {(x, y)}, peak gain {gain}")
            peaks.append(gain)
        results[tag] = peaks
    return results


def check_dust_edges(args):
    """Keep the character color when just one of four samples covers a player."""
    points = {420: (471, 331), 540: (471, 331), 610: (363, 150), 660: (448, 407)}
    ticks = sorted(points)
    results = {}
    for room, night in (("day", {}), ("night", {"MP6_TEST_MG_NIGHT": "1"})):
        frames = {}
        for name, overrides in (("original", {"MP6_RT_SHADOWS": "0"}),
                                ("sharp", {}), ("soft", {"MP6_SHADOW_SOFT": "1"})):
            frames[name] = capture(args, "m634dll", f"dust_edge_{room}_{name}", ticks,
                                   MP6_ENH_AA="1", **night, **overrides)
        errors = []
        for tick, (x, y) in points.items():
            original = frames["original"][tick]
            if np.ptp(original[y - 2 : y + 3, x - 2 : x + 3]) < 100:
                raise ValueError(f"Missing player edge in the {room} room at tick {tick}")
            pixel = original[y, x].astype(np.int16)
            for name in ("sharp", "soft"):
                error = int(np.abs(frames[name][tick][y, x] - pixel).max())
                if error > 2:
                    raise ValueError(f"Player edge in the {room} room at {tick} changed by {error} with {name} shadows")
                errors.append(error)
        results[room] = errors
    return results


def check_pad_edges(args):
    """Preserve the player and the effect together at a lit platform edge."""
    probes = {
        "m658dll": {
            610: [(584, y) for y in range(364, 368)],
            712: [(717, 288), (717, 289), (716, 292), (716, 293), (175, 294)],
        },
        "m677dll": {
            1100: [(579, 394)],
            1130: [(592, 400), (590, 401), (587, 403)],
            1220: [(587, 402)],
            1450: [(589, 403)],
        },
    }
    results = {}
    for scene, poses in probes.items():
        errors = []
        for name, soft in (("sharp", "0"), ("soft", "1")):
            pair = []
            for ao in ("0", "1"):
                pair.append(capture(args, scene, f"pad_{scene}_{name}_{ao}", sorted(poses),
                                    MP6_ENH_AA="1", MP6_SHADOW_SOFT=soft, MP6_RT_AO=ao))
            for tick, points in poses.items():
                for x, y in points:
                    pixels = []
                    for frames in pair:
                        frame = frames[tick]
                        area = frame[y - 14 : y + 14, x - 14 : x + 14].astype(np.int16)
                        red, green, blue = area.transpose(2, 0, 1)
                        light = (green > red + 34) & (green > blue + 34) & (green > 115)
                        if np.count_nonzero(light) < 20:
                            raise ValueError(f"Missing green light in {scene} at tick {tick}")
                        if tick == 712 and np.count_nonzero((blue > red + 65) & (blue > green) & (blue > 180)) < 50:
                            raise ValueError(f"Missing spiral light at ({x}, {y})")
                        if scene == "m677dll" and np.count_nonzero((red > green + 20) & (green > blue + 15)) < 30:
                            raise ValueError(f"Missing shoe at tick {tick}")
                        pixels.append(frame[y, x].astype(np.int16))
                    error = int(np.abs(pixels[0] - pixels[1]).max())
                    if error > 2:
                        raise ValueError(f"{scene} {name} at {tick} ({x}, {y}) changed by {error} with AO")
                    errors.append(error)
        results[scene] = errors
    return results


def check_impact_edges(args):
    """Keep the flash visible behind each player in the four Circuit Maximus views."""
    day = {
        870: [(667, 313)], 900: [(246, 108)], 1220: [(690, 348)],
        1340: [(220, 302)], 1560: [(651, 112)], 1700: [(688, 105)],
        1790: [(668, 361)], 1840: [(242, 319)], 1950: [(708, 339)],
    }
    night = {
        610: [(247, 134), (232, 140), (215, 314), (213, 318)],
        870: [(653, 304), (653, 305), (640, 308)],
        900: [(667, 164)], 1030: [(648, 324)], 1100: [(229, 310)],
        1220: [(664, 102)], 1450: [(683, 356)], 1950: [(670, 375)],
    }
    results = {}
    for time, probes in (("day", day), ("night", night)):
        options = {"MP6_TEST_MG_NIGHT": "1"} if time == "night" else {}
        errors = []
        for name, soft in (("sharp", "0"), ("soft", "1")):
            pair = []
            for ao in ("0", "1"):
                pair.append(capture(args, "m606dll", f"impact_{time}_{name}_{ao}", sorted(probes),
                                    MP6_ENH_AA="1", MP6_SHADOW_SOFT=soft, MP6_RT_AO=ao, **options))
            for tick, points in probes.items():
                for x, y in points:
                    pixels = []
                    for frames in pair:
                        frame = frames[tick]
                        flash = frame[y - 22 : y + 22, x - 22 : x + 22]
                        if np.count_nonzero(flash.min(axis=2) > 176) < 150:
                            raise ValueError(f"Missing {time} flash near ({x}, {y}) at tick {tick}")
                        pixels.append(frame[y, x].astype(np.int16))
                    error = int(np.abs(pixels[0] - pixels[1]).max())
                    if error > 2:
                        raise ValueError(f"{time} {name} at {tick} ({x}, {y}) changed by {error} with AO")
                    errors.append(error)
        results[time] = errors
    return results


def check_pipe_edges(args):
    """Keep the lit pipe rim behind the player in both halves of Mole-It! at night."""
    probes = {
        900: [(405, 198), (413, 198)],
        1030: [(331, 197), (339, 198), (413, 408), (415, 408), (416, 408), (417, 408)],
        1100: [(405, 198), (412, 198)],
        1950: [(406, 408), (408, 408), (409, 408)],
        2020: [(390, 197), (391, 197), (423, 197)],
        2070: [(408, 198), (409, 198)],
        2230: [(380, 197), (375, 407), (376, 407), (377, 407)],
    }
    pair = [capture(args, "m641dll", f"pipe_night_{ao}", sorted(probes), MP6_ENH_AA="1",
                    MP6_TEST_MG_NIGHT="1", MP6_RT_SHADOWS="0", MP6_RT_AO=ao) for ao in ("0", "1")]
    errors = []
    for tick, points in probes.items():
        stock, ambient = (frames[tick].astype(np.int16) for frames in pair)
        if np.count_nonzero((stock - ambient).max(axis=2) > 3) < 1000:
            raise ValueError(f"No ambient contact shading in Mole-It! at tick {tick}")
        for x, y in points:
            for image in (stock, ambient):
                red, green, blue = image[y - 8 : y + 3, x - 38 : x + 39].transpose(2, 0, 1)
                if np.count_nonzero((red > 108) & (green > 99) & (green - blue > 20)) < 15:
                    raise ValueError(f"Missing pipe glow near ({x}, {y}) at tick {tick}")
            error = int(np.abs(stock[y, x] - ambient[y, x]).max())
            if error > 2:
                raise ValueError(f"Pipe glow changed the player at ({x}, {y}) by {error} at tick {tick}")
            errors.append(error)
    return errors


def sample_edges():
    # Score stars and the scanner rim straddle two surfaces inside a
    # single pixel. Check AO alone and over both types of direct light.
    for overlay, name, ticks, box in (
        ("m602dll", "score_stars", [870, 1560, 3170, 4660, 4880], (175, 407, 710, 444)),
        ("m622dll", "scanner_rim", [180, 420, 1560, 1840], (130, 114, 266, 460)),
    ):
        for mode, options in (("ao", {"MP6_RT_SHADOWS": "0"}), ("sharp", {}), ("soft", {"MP6_SHADOW_SOFT": "1"})):
            yield overlay, name + "_" + mode, ticks, (box,), {"MP6_ENH_AA": "1", **options}

    # Follow the skirt and the shoe as each crosses the lit floor.
    yield "m636dll", "tiles_skirt", [610], ((604, 262, 681, 355),), {"MP6_ENH_AA": "1"}
    yield "m636dll", "tiles_shoe", [870], ((541, 280, 634, 407),), {"MP6_ENH_AA": "1", "MP6_SHADOW_SOFT": "1"}
    yield "m637dll", "slots_foot", [1950], ((447, 212, 505, 309),), {"MP6_ENH_AA": "1", "MP6_SHADOW_SOFT": "1"}
    for mode, options in (("sharp", {}), ("soft", {"MP6_SHADOW_SOFT": "1"})):
        yield "m675dll", "mat_edge_" + mode, [870, 960, 1100, 1220], ((160, 300, 460, 440),), {
            "MP6_ENH_AA": "1", **options}

    # The colored shadow on the reel and the translucent seesaw edges
    # must not add light in the AO-only pass.
    ao = {"MP6_ENH_AA": "1", "MP6_RT_SHADOWS": "0"}
    # These surfaces share strip edges with the next draw. An exposed
    # background sample can become a bright seam when AO is enabled.
    yield "micquizohdedll", "quiz_face", [2320], ((376, 150, 508, 300),), ao
    yield "m664dll", "rapids_edge", [712], ((337, 83, 547, 202),), ao
    yield "m648dll", "drivers_edge", [2070], ((600, 240, 815, 440),), {**ao, "MP6_TEST_MG_NIGHT": "1"}
    # Sparks appear behind the bumpers, before the foreground replay.
    yield "m653dll", "collision_sparks", [610, 778, 900], ((400, 245, 580, 400),), ao
    yield "m653dll", "stage_smoke", [260, 540], ((196, 178, 420, 355),), ao
    yield "m675dll", "shore_and_grass", [420, 540, 1030, 1220], ((338, 206, 527, 421),), ao
    yield "m654dll", "lightning_flash", [1450], ((78, 208, 234, 351),), ao
    # A later additive layer must see the original per-sample contrast.
    yield "m658dll", "pad_glow", [180, 260], ((320, 190, 548, 290),), ao
    yield "m658dll", "pad_turn", [320], ((186, 390, 280, 465),), ao
    yield "m636dll", "tiles_glow", [60, 70, 101, 115, 120], ((374, 113, 510, 222),), ao
    yield "m637dll", "reel_paint", [260, 540, 1950, 2070], ((250, 230, 631, 384),), ao
    for phase, options in (("day", {}), ("night", {"MP6_TEST_MG_NIGHT": "1"})):
        yield "m626dll", "lantern_" + phase, [60, 180, 260, 540], ((655, 180, 820, 405),), {**ao, **options}
        yield "m626dll", "snowball_edge_" + phase, [2490, 2660, 3170], ((236, 228, 668, 388),), {
            "MP6_ENH_AA": "1", **options}
        yield "m642dll", "seesaw_" + phase, [1950, 2070, 2230], ((270, 184, 364, 244),), {**ao, **options}
        # All four mower phases must see the same freshly cut lawn.
        yield "m613dll", "mowed_" + phase, [540, 900, 960], ((315, 150, 635, 298),), {**ao, **options}
        # Follow both sides of the ladder as the player descends.
        yield "m645dll", "ladder_" + phase, [870], ((731, 321, 796, 385),), {"MP6_ENH_AA": "1", **options}
        yield "m645dll", "ladder_soft_" + phase, [1030], ((580, 332, 650, 398),), {
            "MP6_ENH_AA": "1", "MP6_SHADOW_SOFT": "1", **options}


def check_ambient_receivers(args):
    """AO must keep painted shade and respect the surface in front of a player."""
    report = {}
    corners = ((25, 436, 80, 450), (810, 436, 865, 450))
    # The room camera in Insectiride shows the striped tunnel and the
    # platform above a hidden racer. In Catch You Letter a letter passes
    # directly in front of a player. All regions also have visible AO.
    for overlay, name, ticks, boxes, options in (
        *sample_edges(),
        ("m601dll", "grass_day", [420, 1030], ((203, 140, 240, 180),), {"MP6_RT_SHADOWS": "0"}),
        ("m601dll", "grass_and_torches", [420, 1030], ((203, 140, 240, 180), (385, 130, 488, 165)),
         {"MP6_TEST_MG_NIGHT": "1", "MP6_RT_SHADOWS": "0"}),
        ("m601dll", "panels_msaa", [100, 260, 2490], ((210, 194, 652, 447),),
         {"MP6_RT_SHADOWS": "0", "MP6_ENH_AA": "1"}),
        ("m601dll", "night_panels_msaa", [900, 1700], ((210, 194, 652, 447), (376, 90, 505, 165)),
         {"MP6_TEST_MG_NIGHT": "1", "MP6_RT_SHADOWS": "0", "MP6_ENH_AA": "1"}),
        ("m601dll", "stone_day", [420, 1030], corners, {}),
        ("m601dll", "stone_night", [420, 1030], corners,
         {"MP6_TEST_MG_NIGHT": "1", "MP6_SHADOW_SOFT": "1"}),
        ("m607dll", "letter_front", [1560], ((453, 251, 474, 265), (464, 301, 496, 318)),
         {"MP6_TEST_MG_NIGHT": "1", "MP6_SHADOW_SOFT": "1"}),
        ("m644dll", "second_team_msaa", [420, 660, 712, 713, 1840], ((500, 284, 810, 352),),
         {"MP6_TEST_MG_NIGHT": "1", "MP6_RT_SHADOWS": "0", "MP6_ENH_AA": "1"}),
        ("m601dll", "moving_shadow_msaa", [420, 1030], ((324, 212, 610, 365),),
         {"MP6_RT_SHADOWS": "0", "MP6_ENH_AA": "1"}),
        ("m607dll", "sparkle_ao_msaa", [778], ((557, 365, 565, 371),),
         {"MP6_TEST_MG_NIGHT": "1", "MP6_RT_SHADOWS": "0", "MP6_ENH_AA": "1"}),
        ("m607dll", "sparkle_msaa", [778], ((557, 365, 565, 371),),
         {"MP6_TEST_MG_NIGHT": "1", "MP6_SHADOW_SOFT": "1", "MP6_ENH_AA": "1"}),
        ("m647dll", "tunnel_ao_msaa", [1840, 1950], ((824, 48, 882, 133), (784, 198, 801, 205)),
         {"MP6_RT_SHADOWS": "0", "MP6_ENH_AA": "1"}),
        ("m647dll", "race_tunnel", [1840, 1950], ((824, 48, 882, 133), (784, 198, 801, 205)),
         {"MP6_SHADOW_SOFT": "1"}),
        ("m647dll", "race_tunnel_msaa", [1840, 1950], ((824, 48, 882, 133), (784, 198, 801, 205)),
         {"MP6_SHADOW_SOFT": "1", "MP6_ENH_AA": "1"}),
    ):
        control = capture(args, overlay, name + "_direct", ticks, **options)
        images = capture(args, overlay, name + "_ambient", ticks, MP6_RT_AO="1", **options)
        if name in ("scanner_rim_sharp", "tiles_skirt", "tiles_shoe"):
            # Composite before the four scanner pictures in Money Belt
            # and before the layer hook clears depth in Pixel Perfect.
            batched = capture(args, overlay, name + "_batch", ticks, MP6_RT_BATCH="1", **options)
            for tick in ticks:
                for x0, y0, x1, y1 in boxes:
                    region = np.s_[y0:y1, x0:x1]
                    if not np.array_equal(control[tick][region], batched[tick][region]):
                        raise ValueError(f"Batching changed {name} at tick {tick}")
        report[name] = []
        for tick in ticks:
            delta = images[tick].astype(np.int16) - control[tick].astype(np.int16)
            for x0, y0, x1, y1 in boxes:
                area = delta[y0:y1, x0:x1]
                brighter = int(np.count_nonzero(area.max(axis=2) > 2))
                darker = int(np.count_nonzero(area.mean(axis=2) < -3))
                # A misplaced quarter-opacity marker takes over 60 levels
                # off the pale platform. Ordinary AO here takes under 20.
                if brighter or darker < 5 or (overlay == "m647dll" and area.min() < -30):
                    raise ValueError(f"{name} at tick {tick} near {(x0, y0)} has {brighter} brighter and "
                                     f"{darker} darker pixels, range {area.min()} to {area.max()}")
                report[name].append(dict(tick=tick, region=[x0, y0, x1, y1], brighter=brighter,
                                         darker=darker, low=int(area.min()), high=int(area.max())))
    return report


def check_material_fallback(args):
    """An in-flight pipeline must still draw cage shadows and per-pixel lighting."""
    # Exercise the real fallback at every draw, independent of shader cache
    # warmth. The first three views used to lose the entire projected cage.
    ticks = [60, 100, 180, 647]
    peaks = {}
    for profile, options in (
        ("stock", dict(MP6_RT_SHADOWS="0")),
        ("sharp", {}),
        ("soft_ao", dict(MP6_SHADOW_SOFT="1", MP6_RT_AO="1")),
    ):
        label = "fallback_" + profile
        ready = capture(args, "m620dll", label + "_ready", ticks, MP6_GX_UBER="0", **options)
        fallback = capture(args, "m620dll", label + "_uber", ticks, MP6_GX_UBER="2", **options)
        peaks[profile] = {}
        for tick in ticks:
            delta = np.abs(ready[tick].astype(np.int16) - fallback[tick])
            peaks[profile][tick] = int(delta.max())
            changed = int(np.count_nonzero(delta.max(axis=2) > 2))
            if changed:
                raise ValueError(f"{label} changed {changed} pixels by over two levels at tick {tick}")
    return peaks


def check_grazing_shadows(args):
    """Look for self-shadow speckles on otherwise smooth surfaces."""
    report = {}
    for overlay, surface, tick, box in (
        ("m602dll", "table", 100, (21, 370, 115, 435)),
        ("m620dll", "cage_rim", 667, (307, 154, 380, 182)),
        ("m626dll", "snowbank", 260, (310, 430, 620, 504)),
        ("m655dll", "platform", 1220, (325, 190, 385, 251)),
    ):
        x, y, right, bottom = box

        def patches(profile, enabled):
            frame = capture(args, overlay, surface + profile, [tick], MP6_RT_SHADOWS=enabled)[tick]
            brightness = frame[y:bottom, x:right].mean(axis=2)
            return np.lib.stride_tricks.sliding_window_view(brightness, (3, 3))

        flat = np.ptp(patches("_stock", "0"), axis=(-2, -1)) < 12
        samples = patches("_sharp", "1").reshape(*flat.shape, 9)
        # Opposite neighbors on at least two axes must both be brighter
        # or both be darker. A straight shadow boundary stays valid.
        first = samples[:, :, :4] - samples[:, :, 4:5]
        opposite = samples[:, :, 8:4:-1] - samples[:, :, 4:5]
        peaks = ((first > 14) & (opposite > 14)) | ((first < -14) & (opposite < -14))
        total = int(flat.sum())
        isolated = int((flat & (peaks.sum(axis=2) >= 2)).sum())
        if total < 500 or isolated > total * 0.015:
            raise ValueError(f"{surface} at tick {tick} has {isolated} isolated pixels in {total} smooth samples")
        report[surface] = {"samples": total, "isolated": isolated}
    return report


def check_lit_regions(args, overlay, label, regions, select, minimum, *, preserve_color=False,
                      tolerance=16, strict=False, **scene):
    """Use the original draw to identify lit pixels. Strict checks allow no outliers."""
    ticks = sorted({t for t, _ in regions})
    stock = capture(args, overlay, label + "_stock", ticks, MP6_RT_SHADOWS="0", **scene)
    report = {}
    for name, options in (("sharp", {}), ("soft_ao", {"MP6_SHADOW_SOFT": "1", "MP6_RT_AO": "1"})):
        traced = capture(args, overlay, label + "_" + name, ticks, **scene, **options)
        report[name] = []
        for i, (tick, (x0, y0, x1, y1)) in enumerate(regions, 1):
            base = stock[tick][y0:y1, x0:x1].astype(np.int16)
            target = select(*base.transpose(2, 0, 1))
            delta = base - traced[tick][y0:y1, x0:x1]
            # A transparent halo can still show the shadow on the wall
            # behind it. Count the large drops from losing its color.
            # An indirect effect can also turn white when the lighting
            # pass replaces it with the bright surface behind it.
            metric = "changed" if preserve_color else "dark"
            error = np.abs(delta) if preserve_color else delta
            count = int(np.count_nonzero(target & (error.mean(axis=2) > tolerance)))
            allowed = 0 if strict or tolerance == 0 else max(20, 0.02 * target.sum())
            if target.sum() < minimum or count > allowed:
                raise ValueError(f"Missing or altered {label} in region {i} at {tick}, {count} {metric} pixels")
            report[name].append({"tick": tick, "selected": int(target.sum()), metric: count})
    return report


def visible_scanner(r, g, b):
    """Follow Money Belt's clear display down to the cap in each column."""
    # The badge can match the scanner tint again below the edge.
    return np.logical_and.accumulate((r == b) & (g >= r + 16), axis=0)


def check_pool_sky(args):
    """The tree silhouettes and the rim of the pool must never appear in the sky."""
    report = {}
    for name, tick, box, options in (
        ("pool_day", 1340, (181, 184, 263, 233), {}),
        ("pool_night", 1450, (600, 94, 737, 171), {"MP6_TEST_MG_NIGHT": "1"}),
    ):
        # The night sky is dark enough that a strong shadow can cost
        # fewer than 16 levels. Both regions contain only painted sky.
        report[name] = check_lit_regions(
            args, "m625dll", name, ((tick, box),), lambda r, g, b: b >= r, 3500,
            preserve_color=True, tolerance=2, **options,
        )
        # The water tints the debug color. Compare with an empty selection
        # after refraction, since an exact magenta test misses underwater hits.
        ticks = [100, 180, 660, 960, 1560]
        empty = capture(args, "m625dll", name + "_empty", ticks, MP6_RT_DEBUG="1",
                        MP6_RT_MASK_QA_OBJECT="__empty__", **options)
        for part, mesh, times in (("fish", "gyoei01", ticks), ("swimmer", "peach_m2", ticks[:3])):
            focus = capture(args, "m625dll", name + "_" + part, times, MP6_RT_DEBUG="1",
                            MP6_RT_MASK_QA_OBJECT=mesh, **options)
            hits = {t: int(np.count_nonzero(np.max(np.abs(focus[t].astype(np.int16) - empty[t]),
                                                   axis=2) > 4)) for t in times}
            if (part == "fish" and any(hits.values())) or (part == "swimmer" and max(hits.values()) < 25):
                raise ValueError(f"Unexpected {name} {part} shadow pixels after refraction, measured {hits}")
            report[name + "_" + part + "_shadow_pixels"] = hits
    return report


def check_painted_line(args):
    """Follow the same stripe from clear ground into the shadow in Throw Me a Bone."""
    report = {}
    for time, scene in (("day", {}), ("night", {"MP6_TEST_MG_NIGHT": "1"})):
        levels = {}
        for name, options in (("stock", {"MP6_RT_SHADOWS": "0"}), ("sharp", {}),
                              ("soft_ao", {"MP6_SHADOW_SOFT": "1", "MP6_RT_AO": "1"})):
            image = capture(args, "m650dll", f"line_{time}_{name}", [100], **scene, **options)[100]
            levels[name] = (float(image[387:395, 389:401].mean()), float(image[376:384, 414:426].mean()))
        lit, shaded = levels["stock"]
        for name in ("sharp", "soft_ao"):
            clear, under = levels[name]
            # The world pass uses 70% opacity. The nighttime line has
            # its own weaker projection and translucent source color.
            if lit - shaded < 15 or abs(clear - lit) > 3 or not 0.4 < (clear - under) / (lit - shaded) < 1.1:
                raise ValueError(f"Missing or altered paint under the {time} shadow, measured {levels}")
        report[time] = levels
    return report


def check_ropes(args):
    """Omit only the deferred rope strips. Characters and stage lights stay on."""
    report = {}
    for game, active, clear, minimum in (
        ("m655", [260, 660, 900, 1130], [1560], 1800),
        ("m677", [420, 660, 900, 1130], [260, 1220, 1560], 3000),
    ):
        ticks = sorted(active + clear)
        for style, soft in (("sharp", "0"), ("soft", "1")):
            name = game + "_rope_" + style
            images = capture(args, game + "dll", name, ticks, MP6_SHADOW_SOFT=soft)
            control = capture(args, game + "dll", name + "_omit", ticks,
                              MP6_RT_MASK_QA_OBJECT=game + "_rope", MP6_RT_SHADOW_QA_OMIT="1",
                              MP6_SHADOW_SOFT=soft)
            areas = {}
            for tick in ticks:
                delta = control[tick].astype(np.int16) - images[tick]
                areas[tick] = int(np.count_nonzero(delta.mean(axis=2) > 4))
            if min(areas[t] for t in active) < minimum or max(areas[t] for t in clear) > 20:
                raise ValueError(f"Missing or lingering shadows for {name}, measured {areas}")
            report[name] = areas
    return report


def check_raft_water(args, night=False):
    """A player can shadow the deck without exposing the submerged wood."""
    name = "river_night" if night else "river"
    mode = dict(MP6_SHADOW_SOFT="1", MP6_RT_AO="1")
    if night:
        mode["MP6_TEST_MG_NIGHT"] = "1"
        boxes = {778: (367, 220, 427, 270), 870: (323, 203, 378, 266)}
        contact, minimum = np.s_[172:216, 330:381], 200
    else:
        boxes = {778: (380, 218, 401, 244), 870: (370, 232, 393, 260)}
        contact, minimum = np.s_[186:230, 354:424], 750
    control = capture(args, "m609dll", name + "_off", list(boxes), MP6_RT_SHADOW_QA_OMIT="1", **mode)
    images = capture(args, "m609dll", name, list(boxes), **mode)
    report = {}
    for tick, (x, y, x1, y1) in boxes.items():
        base = control[tick][y:y1, x:x1].astype(np.int16)
        drawn = images[tick][y:y1, x:x1].astype(np.int16)
        water = base[:, :, 2] - base[:, :, 0] > 25
        wood = drawn[:, :, 0] - drawn[:, :, 2] > 24
        leaked = int(np.count_nonzero(water & wood))
        if water.sum() < 300 or leaked > 3:
            raise ValueError(f"{name} at {tick} has {water.sum()} water pixels and {leaked} leaks")
        report[tick] = {"water": int(water.sum()), "wood": leaked}
    shade = control[870][contact].astype(np.int16) - images[870][contact]
    report["log_contact"] = int(np.count_nonzero(shade.mean(axis=2) > 12))
    if report["log_contact"] < minimum:
        raise ValueError(f"The jumping player lost the shadow on the log in {name}")
    return report


def check_contacts(args, checks=CONTACTS, suffix="", *, traced_options=None, **options):
    report = {}
    for overlay in dict.fromkeys(c[0] for c in checks):
        targets = [c for c in checks if c[0] == overlay]
        ticks = sorted({tick for c in targets for tick in c[2]})
        stock = capture(args, overlay, overlay + suffix + "_stock", ticks, MP6_RT_SHADOWS="0", **options)
        traced = capture(args, overlay, overlay + suffix + "_traced", ticks, **options, **(traced_options or {}))
        for _, name, poses, (x0, y0, x1, y1), limit in targets:
            report[name] = {}
            for tick in poses:
                original = stock[tick][y0:y1, x0:x1].astype(np.int16)
                actual = traced[tick][y0:y1, x0:x1].astype(np.int16)
                if min(original.std(), actual.std()) < 4:
                    raise ValueError(f"Empty reference or traced view for {name} at tick {tick}")
                brightened = int(np.count_nonzero((actual - original).mean(axis=2) > 12))
                if brightened > limit:
                    raise ValueError(f"Missing {name} contact at tick {tick}, {brightened} bright pixels")
                report[name][tick] = brightened
    return report


def check_tower_windows(args):
    """A painted pane and its frame can occupy the same MSAA pixel."""
    checks = (*RUNNER_CONTACTS, OPPOSITE_TOWER)
    return {
        "day": check_contacts(args, checks, "_tower_day", MP6_ENH_AA="1"),
        "night": check_contacts(args, checks, "_tower_night", MP6_ENH_AA="1", MP6_TEST_MG_NIGHT="1"),
    }


def check_masks(args, report, cases, **options):
    """Pair each exclusion with a physical caster in the same scene and layout."""
    for overlay, name, mesh, ticks, casts in cases:
        images = capture(args, overlay, name, ticks,
                         MP6_RT_MASK_QA_OBJECT=mesh, MP6_RT_DEBUG="1", **options)
        hits = {t: int(np.count_nonzero(np.all(im == (255, 0, 255), axis=2)))
                for t, im in images.items()}
        if casts and max(hits.values()) < 25:
            raise ValueError(f"Missing physical control shadow for {overlay}/{mesh}, measured {hits}")
        if not casts and any(hits.values()):
            raise ValueError(f"Unexpected shadow from {overlay}/{mesh}, measured {hits}")
        report[name + "_shadow_pixels"] = hits


def check_astro_shadows(args):
    """Check the ground beside the boots and the dark limb of each globe."""
    report = {}
    for name, mesh, ticks, box, minimum in (
        ("astro_player", "mario_m2", [900, 1560], (464, 300, 521, 342), 300),
        ("astro_earth", "earth", [1560], (429, 368, 589, 468), 0),
        ("astro_saturn", "saturn", [420], (269, 302, 434, 436), 0),
    ):
        images = capture(args, "s02dll", name, ticks, MP6_RT_DEBUG="1", MP6_RT_MASK_QA_OBJECT=mesh)
        x0, y0, x1, y1 = box
        report[name] = {}
        for tick in ticks:
            region = images[tick][y0:y1, x0:x1]
            hits = int(np.count_nonzero(np.all(region == (255, 0, 255), axis=2)))
            if hits < minimum or (minimum == 0 and hits):
                raise ValueError(f"Unexpected {name} shadow at {tick}, measured {hits} pixels")
            report[name][tick] = hits
    return report


def check_tower_shadows(args):
    """The opening shadow belongs beside Mario, clear of the arrow above him."""
    frames = capture(args, "s03dll", "tower_player", [900, 1220, 1800],
                     MP6_RT_DEBUG="1", MP6_RT_MASK_QA_OBJECT="mario_m2")
    report = {}
    for tick, image in frames.items():
        hit = np.all(image == (255, 0, 255), axis=2)
        floor = int(hit[276:313, 468:500].sum())
        wall = int(hit[:205].sum())
        if floor < 80 or wall:
            raise ValueError(f"Unexpected tower shadow at {tick}, floor {floor}, wall {wall}")
        report[tick] = {"floor": floor, "wall": wall}
    return report


def check_garage_shadows(args):
    """The board uses direct light. Check player hits on the route itself."""
    report = {}
    for name, options, checks in (
        ("garage_player", {}, ((1220, (298, 321, 332, 351), 140),
                               (4880, (461, 269, 487, 297), 140))),
        ("garage_player_night", {"MP6_TEST_BOARD_NIGHT": "1"},
         ((1220, (298, 321, 332, 351), 100), (4880, (401, 279, 438, 287), 65))),
    ):
        images = capture(args, "w02dll", name, [t for t, _, _ in checks],
                         MP6_RT_DEBUG="1", MP6_RT_MASK_QA_OBJECT="mario_m2", **options)
        report[name] = {}
        for tick, (x0, y0, x1, y1), minimum in checks:
            region = images[tick][y0:y1, x0:x1]
            hits = int(np.count_nonzero(np.all(region == (255, 0, 255), axis=2)))
            if hits < minimum:
                raise ValueError(f"Missing {name} on the walkway at {tick}, measured {hits} pixels")
            report[name][tick] = hits
    return report


def check_garden_wing(args):
    """A wing crosses the basket and projects onto the path between houses."""
    images = capture(args, "m635dll", "garden_wing", [420, 540, 660],
                     MP6_TEST_MG_NIGHT="1", MP6_RT_MASK_QA_OBJECT="wing_L1", MP6_RT_DEBUG="1")
    hits = {}
    for tick, solid, gap in (
            (420, (238, 185, 261, 215), (267, 209, 275, 216)),
            (540, (340, 206, 364, 217), (329, 206, 340, 214)),
            (660, (465, 204, 482, 216), (512, 207, 519, 215))):
        mask = np.all(images[tick] == (255, 0, 255), axis=2)
        wing, corner = (int(mask[top:bottom, left:right].sum())
                        for left, top, right, bottom in (solid, gap))
        if wing < 90 or corner > 2:
            raise ValueError(f"Garden Grab wing at {tick} has {wing} solid and {corner} corner hits")
        hits[tick] = {"solid": wing, "corner": corner}
    return hits


def check_arena_ironwork(args):
    """Two assets use cube30. Only the elevated grates should cast."""
    images = capture(args, "m628dll", "arena_ironwork", [420, 900, 1340],
                     MP6_RT_MASK_QA_OBJECT="cube30", MP6_RT_DEBUG="1")
    hits = {}
    for tick, image in images.items():
        mask = np.all(image == (255, 0, 255), axis=2)
        floor = int(mask[103:371, 287:601].sum())
        upper = int(mask[50:178, 87:245].sum())
        lower = int(mask[315:445, 583:799].sum())
        if floor or min(upper, lower) < 25:
            raise ValueError(f"Unexpected arena shadows at {tick}, floor={floor}, grates={upper},{lower}")
        hits[tick] = {"floor": floor, "upper": upper, "lower": lower}
    return hits


def check_early_shadows(args):
    """Measure the visible shadow after a camera change, copy or depth-independent projection."""
    snow = ((1450, (329, 352, 464, 412), 85), (3290, (385, 329, 483, 365), 600))
    # A stack on open sand, then a Pokey on the painted ruin shadow.
    # The last two players cross the column's shade and the painted sand.
    dunes = ((815, (586, 323, 625, 334), 120), (1340, (576, 246, 621, 257), 120),
             (1560, (192, 277, 206, 281), 20), (1840, (555, 253, 598, 260), 65))
    # Both decks at the bank, including the outside of the right
    # rider's shadow. The camera returns to a single view at the goal.
    decks = ((1100, (553, 324, 628, 340), 460), (1450, (74, 276, 298, 349), 550),
             (1450, (505, 311, 591, 333), 590), (2070, (327, 251, 559, 343), 580))
    # These two rebounds reach the part of the mural shaded by the side
    # wall. Count only the moving ball's contribution inside that strip.
    rebounds = ((1840, (160, 286, 172, 312), 90), (1950, (160, 205, 172, 244), 125))
    notes = {"MP6_RT_SHADOW_QA_OMIT": "1", "MP6_RT_MASK_QA_OBJECT": "ball"}
    # The two torch lights overlap at the crossing. Check both feet
    # separately, the narrow contact on the rim, and both players
    # on the exposed floor in the result close-up.
    torches = ((540, (416, 252, 456, 283), 145), (618, (530, 288, 538, 296), 2),
               (660, (526, 297, 553, 331), 130),
               (660, (553, 289, 581, 322), 120), (712, (515, 301, 566, 342), 205),
               (1450, (467, 211, 500, 240), 130), (2070, (285, 407, 610, 466), 1800))
    # Small ball on the white star in the left lane, then the player
    # and hammer in the shade of the right rail in the other camera.
    lanes = ((1220, (207, 302, 255, 328), 65), (1450, (751, 288, 787, 328), 115),
             (1700, (740, 167, 770, 203), 65))
    # Follow the hovering platform from the center to the rim. Its
    # projected spikes should remain distinct as the boss moves.
    platform = ((100, (356, 269, 534, 383), 3900), (420, (742, 116, 788, 222), 720),
                (1450, (738, 116, 788, 222), 720))
    # Check Pop Star's solo station under the piston and all three
    # airborne players on their separate pumps in each lighting setup.
    pumps = ((420, (284, 358, 312, 381), 70), (420, (464, 314, 544, 351), 145),
             (420, (566, 332, 661, 374), 485), (420, (686, 314, 761, 352), 145))
    # Crate and Peril projects up through the floor. Check the player
    # drawn after the opening camera update, the box holder, each shell
    # in the other view and the winner on the round stage.
    crate = ((180, (410, 410, 474, 452), 900), (420, (109, 365, 212, 394), 630),
             (420, (672, 239, 720, 263), 225), (420, (560, 326, 611, 353), 145),
             (2360, (373, 336, 486, 417), 500))
    # The heat shimmer crosses the red platform during the first sweep.
    # Mask hits alone cannot detect it copying the floor before shading.
    sweep = ((404, (152, 222, 345, 307), 3000), (410, (155, 221, 347, 293), 4000),
             (1223, (546, 181, 727, 307), 3800))
    checks = (
        # The ending tower receives a projection from above even
        # though the character's fill light comes from below it.
        ("endingdll", "tower_tiles", ((4040, (400, 0, 710, 154), 15000),
                                       (4160, (400, 0, 705, 160), 20000)),
         {"MP6_RT_SHADOW_QA_OMIT": "1"}, {}),
        # In SAF the rear car is visible through the rippling surface.
        # The copy must already contain the contact under its front wheel.
        ("safdll", "water_car", ((50, (517, 282, 611, 312), 300),
                                 (100, (517, 282, 611, 312), 300),
                                 (260, (517, 282, 611, 312), 275)),
         {"MP6_RT_QA_NO_NATIVE_SHADOW": "1"}, {}),
        # Isolate a spectator beneath the balcony and the third player
        # behind a raised answer paddle. Both blockers remain in the control.
        ("m602dll", "lower_seats", ((180, (805, 318, 853, 322), 65),),
         {"MP6_RT_SHADOW_QA_OMIT": "1", "MP6_RT_MASK_QA_OBJECT": "head"}, {}),
        ("m602dll", "third_stand", ((260, (265, 394, 316, 400), 90),),
         {"MP6_RT_SHADOW_QA_OMIT": "1", "MP6_RT_MASK_QA_OBJECT": "peach_m2"}, {}),
        # At night the raised plaza shades the ground just beyond its
        # rim. Isolate each envelope and the player stepping across it.
        ("m607dll", "plaza_mail", ((660, (240, 364, 262, 386), 10),
                                  (1790, (584, 405, 635, 436), 140)),
         {"MP6_RT_SHADOW_QA_OMIT": "1", "MP6_RT_MASK_QA_OBJECT": "letter"}, {"MP6_TEST_MG_NIGHT": "1"}),
        ("m607dll", "plaza_love", ((1790, (459, 454, 481, 470), 95),),
         {"MP6_RT_SHADOW_QA_OMIT": "1", "MP6_RT_MASK_QA_OBJECT": "love_letter"}, {"MP6_TEST_MG_NIGHT": "1"}),
        ("m607dll", "plaza_player", ((2230, (377, 452, 420, 465), 130),),
         {"MP6_RT_SHADOW_QA_OMIT": "1", "MP6_RT_MASK_QA_OBJECT": "c002m1_Env"}, {"MP6_TEST_MG_NIGHT": "1"}),
        ("m608dll", "snow", snow, {"MP6_RT_SHADOW_QA_OMIT": "1",
                                  "MP6_RT_MASK_QA_OBJECT": "luigi_m2"}, {}),
        ("m608dll", "snow_night", snow, {"MP6_RT_SHADOW_QA_OMIT": "1",
                                        "MP6_RT_MASK_QA_OBJECT": "luigi_m2"}, {"MP6_TEST_MG_NIGHT": "1"}),
        ("m611dll", "seabed", ((700, (216, 372, 376, 480), 1800),
                              (1700, (435, 368, 608, 468), 2500)),
         {"MP6_RT_QA_NO_NATIVE_SHADOW": "1"}, {}),
        ("m615dll", "rebounds", rebounds, notes, {}),
        ("m615dll", "rebounds_night", rebounds, notes, {"MP6_TEST_MG_NIGHT": "1"}),
        ("m617dll", "torch_lights", torches, {"MP6_RT_QA_NO_NATIVE_SHADOW": "1"}, {}),
        ("m621dll", "dunes", dunes, {"MP6_RT_SHADOW_QA_OMIT": "1"}, {}),
        ("m621dll", "dunes_night", dunes, {"MP6_RT_SHADOW_QA_OMIT": "1"}, {"MP6_TEST_MG_NIGHT": "1"}),
        ("m627dll", "lanes", lanes, {"MP6_RT_SHADOW_QA_OMIT": "1"}, {}),
        ("m629dll", "pumps", pumps, {"MP6_RT_SHADOW_QA_OMIT": "1"}, {}),
        ("m629dll", "pumps_night", pumps, {"MP6_RT_SHADOW_QA_OMIT": "1"}, {"MP6_TEST_MG_NIGHT": "1"}),
        ("m632dll", "crate", crate, {"MP6_RT_SHADOW_QA_OMIT": "1"}, {}),
        ("m638dll", "decks", decks, {"MP6_RT_QA_NO_NATIVE_SHADOW": "1"}, {}),
        ("m638dll", "decks_night", decks, {"MP6_RT_QA_NO_NATIVE_SHADOW": "1"}, {"MP6_TEST_MG_NIGHT": "1"}),
        # Check the right club after a swing and the left golfer's
        # stance under the two painted spotlights.
        ("m648dll", "night_tees", ((712, (640, 328, 672, 339), 30),
                                   (1100, (219, 320, 258, 337), 100)),
         {"MP6_RT_SHADOW_QA_OMIT": "1"}, {"MP6_TEST_MG_NIGHT": "1"}),
        # Word Herd projects players in both arenas and the rail
        # only in daylight. The herd has separate painted contacts.
        ("m669dll", "herd", ((712, (544, 333, 598, 357), 180),
                             (870, (358, 321, 406, 354), 45),
                             (870, (252, 421, 441, 457), 450)),
         {"MP6_RT_SHADOW_QA_OMIT": "1"}, {}),
        ("m669dll", "herd_night", ((712, (544, 333, 598, 357), 180),
                                   (870, (358, 321, 406, 354), 45)),
         {"MP6_RT_SHADOW_QA_OMIT": "1"}, {"MP6_TEST_MG_NIGHT": "1"}),
        # The host lands on the raft while the players jump between
        # barrels. Keep a visible contact on each surface.
        ("m674dll", "tally_landings", ((778, (649, 115, 726, 147), 115),
                                      (778, (552, 296, 596, 332), 25),
                                      (965, (366, 226, 399, 257), 110)),
         {"MP6_RT_SHADOW_QA_OMIT": "1"}, {}),
        # The left car emerges into the wall's shadow. Check the tires
        # and bumper from the doorway to the turn onto the main floor.
        ("m653dll", "sumo_tires", ((60, (220, 120, 249, 146), 100),
                                  (100, (219, 193, 266, 218), 400),
                                  (180, (215, 323, 293, 352), 260)),
         {"MP6_RT_SHADOW_QA_OMIT": "1"}, {}),
        # Each projectile crosses the shaded right sidewalk. Leave the
        # building in place and remove only the moving warning.
        ("m665dll", "street_bomb", ((1450, (588, 242, 627, 265), 300),),
         {"MP6_RT_SHADOW_QA_OMIT": "1", "MP6_RT_MASK_QA_OBJECT": "bom"}, {"MP6_TEST_MG_NIGHT": "1"}),
        ("m665dll", "street_missile", ((1700, (653, 288, 701, 310), 200),),
         {"MP6_RT_SHADOW_QA_OMIT": "1", "MP6_RT_MASK_QA_OBJECT": "m665_e03"}, {"MP6_TEST_MG_NIGHT": "1"}),
        ("m668dll", "heated_platforms", sweep, {"MP6_RT_SHADOW_QA_OMIT": "1",
                                                "MP6_RT_MASK_QA_OBJECT": "kanabou"}, {}),
        # Split the jumper's landing shadow at the edge of the pillar
        # shade. A strong upper half can otherwise hide a missing lower half.
        ("m670dll", "fruit_tiles", ((494, (440, 310, 480, 320), 200),
                                   (494, (440, 320, 480, 330), 140)),
         {"MP6_RT_SHADOW_QA_OMIT": "1", "MP6_RT_MASK_QA_OBJECT": "yoshi_m2"}, {}),
        ("m671dll", "hovering_platform", platform, {"MP6_RT_SHADOW_QA_OMIT": "1"}, {}),
        # The cage passes above the landing ring and the left spinner.
        ("m672dll", "cage_release", ((180, (374, 386, 411, 413), 240),),
         {"MP6_RT_SHADOW_QA_OMIT": "1", "MP6_RT_MASK_QA_OBJECT": "luigi_m3"}, {}),
        ("m672dll", "spinner", ((60, (274, 329, 292, 341), 80),),
         {"MP6_RT_SHADOW_QA_OMIT": "1", "MP6_RT_MASK_QA_OBJECT": "body"}, {}),
        # Both pointing gloves shade the visible strip below the skirt.
        # Leave their shadows in the control and remove just the player.
        ("m681dll", "yellow_stand", ((180, (474, 331, 521, 335), 16),),
         {"MP6_RT_SHADOW_QA_OMIT": "1", "MP6_RT_MASK_QA_OBJECT": "c002m1_Env"}, {}),
        ("m681dll", "blue_stand", ((320, (345, 360, 411, 372), 180),),
         {"MP6_RT_SHADOW_QA_OMIT": "1", "MP6_RT_MASK_QA_OBJECT": "luigi_m1"}, {}),
        ("m639dll", "paddles", ((180, (379, 410, 493, 480), 950),
                                (700, (277, 312, 399, 389), 470),
                                (1000, (274, 310, 399, 389), 470)),
         {"MP6_RT_QA_NO_NATIVE_SHADOW": "1"}, {}),
    )
    return measure_shadow_regions(args, checks)


def check_layer_shadows(args):
    """Check the light on the snow, the opening warning and both players in each pane."""
    report = {}
    report["lit_snow"] = check_lit_regions(
        args, "m608dll", "lit_snow", ((520, (252, 241, 376, 271)),),
        lambda r, g, b: (r > 100) & (g > 100) & (b > 100), 3200, MP6_TEST_MG_NIGHT="1",
    )
    # The warning lands on a conveyor drawn before the opening camera
    # moves. The day and night layouts use different numbers of clouds.
    warning = ((180, (510, 227, 665, 407), 2300),)
    cloud = {"MP6_RT_SHADOW_QA_OMIT": "1", "MP6_RT_MASK_QA_OBJECT": "obj7"}
    # Only the second player in each pane comes entirely from a later
    # batch. Check that their projection changes the visible floor.
    footprints = ((260, (469, 240, 554, 249), 10), (260, (466, 453, 560, 465), 26),
                  (870, (561, 240, 635, 249), 10), (870, (582, 453, 667, 465), 25))
    report.update(measure_shadow_regions(args, (
        ("m631dll", "conveyor", warning, cloud, {}),
        ("m631dll", "conveyor_night", warning, cloud, {"MP6_TEST_MG_NIGHT": "1"}),
        ("m641dll", "moles", footprints, {"MP6_RT_SHADOW_QA_OMIT": "1"}, {}),
    )))
    # Removing a live player from the projector can let that player cast
    # from a scene light. Identify each actual blocker instead, and reject
    # hits in another player's footprint or in the other pane.
    positions = {
        260: ((337, 240, 423, 249), (469, 240, 554, 249), (330, 453, 424, 465), (466, 453, 560, 465)),
        870: ((229, 240, 316, 249), (561, 240, 635, 249), (155, 453, 262, 465), (582, 453, 667, 465)),
    }
    for index, mesh in enumerate(("body", "luigi_m3", "peach_m3", "yoshi_m3")):
        name = "moles_" + mesh
        images = capture(args, "m641dll", name, sorted(positions),
                         MP6_RT_DEBUG="1", MP6_RT_MASK_QA_OBJECT=mesh)
        report[name] = {}
        for tick, regions in positions.items():
            # Dust drawn over the feet blends white into the magenta hit
            # color. The floor and shoes have no strong magenta component.
            r, green, b = images[tick].astype(np.int16).transpose(2, 0, 1)
            hits = np.minimum(r, b) - green >= 160
            areas = [int(hits[y0:y1, x0:x1].sum()) for x0, y0, x1, y1 in regions]
            if areas[index] < 18 or sum(areas) != areas[index]:
                raise ValueError(f"Misplaced {mesh} shadow at tick {tick}, measured {areas}")
            report[name][tick] = areas
    return report


def check_opening_shadows(args):
    """Catch single missing objects even when another shadow is already visible."""
    # Freeze Frame's camera stands beside the player on the left.
    camera = ((60, (350, 346, 401, 391), 110), (180, (317, 392, 393, 424), 220))
    prop = {"MP6_RT_SHADOW_QA_OMIT": "1", "MP6_RT_MASK_QA_OBJECT": "cam"}
    # The three runners surround the center of Ray of Fright. A long
    # dress covers much of the middle footprint in the second region.
    runners = ((60, (279, 336, 334, 369), 70), (60, (541, 335, 607, 370), 12),
               (60, (541, 189, 597, 223), 70))
    return measure_shadow_regions(args, (
        ("m603dll", "tripod", camera, prop, {}),
        ("m603dll", "tripod_night", camera, prop, {"MP6_TEST_MG_NIGHT": "1"}),
        ("m633dll", "runners", runners, {"MP6_RT_SHADOW_QA_OMIT": "1"}, {}),
        ("m636dll", "tile_player", ((60, (517, 449, 582, 476), 44),),
         {"MP6_RT_SHADOW_QA_OMIT": "1", "MP6_RT_MASK_QA_OBJECT": "peach_m3"}, {}),
    ))


def check_platform_and_monitor(args):
    """Keep the falling parts visible on the star and the racers on the monitor."""
    platform = ((60, (295, 366, 550, 417), 650), (660, (383, 202, 505, 229), 80),
                (1560, (364, 302, 541, 348), 300))
    # The race camera is copied at two resolutions. Check the opening,
    # the smaller live view and the picture behind the winners.
    screen = ((60, (150, 180, 705, 425), 6100), (420, (254, 118, 691, 313), 1700),
              (3970, (353, 95, 652, 261), 6100))
    original_map = {"MP6_RT_QA_NO_NATIVE_SHADOW": "1"}
    return measure_shadow_regions(args, (
        ("m640dll", "star_platform", platform, {"MP6_RT_SHADOW_QA_OMIT": "1"}, {}),
        ("m647dll", "race_monitor", screen, original_map, {}),
        ("m647dll", "race_monitor_night", screen, original_map, {"MP6_TEST_MG_NIGHT": "1"}),
    ))


def measure_shadow_regions(args, checks, *, min_darkening=15):
    report = {}
    for overlay, name, regions, omit, scene in checks:
        ticks = sorted({tick for tick, _, _ in regions})
        for profile, value in (("sharp", "0"), ("soft_ao", "1")):
            mode = dict(scene, MP6_SHADOW_SOFT=value, MP6_RT_AO=value)
            label = name + "_" + profile
            images = capture(args, overlay, label, ticks, **mode)
            control = capture(args, overlay, label + "_off", ticks, **mode, **omit)
            report[label] = []
            for tick, (x0, y0, x1, y1), minimum in regions:
                before = control[tick][y0:y1, x0:x1].astype(np.int16)
                after = images[tick][y0:y1, x0:x1].astype(np.int16)
                changed = int(np.count_nonzero((before - after).sum(axis=2) > min_darkening))
                if changed < minimum:
                    raise ValueError(f"Missing {label} shadow at tick {tick} in {(x0, y0, x1, y1)}, "
                                     f"measured {changed} pixels")
                report[label].append({"tick": tick, "box": (x0, y0, x1, y1), "changed": changed})
    return report


def check_choice_pad(args):
    """Check the shoe crossing the glowing right star in Trick or Tree."""
    # Isolate the projector in each style. The edge of a soft GX map
    # can fall two pixels away from the traced silhouette.
    def contact(name, **mode):
        original = capture(args, "m662dll", "pad_" + name, [1450], **mode)
        control = capture(args, "m662dll", "pad_" + name + "_off", [1450],
                          MP6_RT_QA_NO_NATIVE_SHADOW="1", MP6_RT_SHADOW_QA_OMIT="1", **mode)
        region = np.s_[314:369, 590:691]
        return (control[1450][region].astype(np.int16) - original[1450][region]).sum(axis=2)

    reference = contact("stock", MP6_RT_SHADOWS="0") > 15
    if reference.sum() < 100:
        raise ValueError("Missing original Trick or Tree shoe contact")
    report = {}
    for name, soft in (("sharp", "0"), ("soft_ao", "1")):
        pixels = contact(name, MP6_SHADOW_SOFT=soft, MP6_RT_AO=soft) > 9
        window = np.lib.stride_tricks.sliding_window_view(np.pad(pixels, 2), (5, 5))
        missed = int(np.count_nonzero(reference & ~window.any(axis=(-2, -1))))
        if missed:
            raise ValueError(f"Trick or Tree lost {missed} shoe contact samples in {name}")
        report[name] = int(reference.sum())
    return report


def check_ball_shadows(args):
    """Keep the projected cue under a moving ball and reject a displaced second copy."""
    # A 24x24 window inside the original footprint and a second one where
    # the same ball used to block the world light. Pit Boss is a control
    # with only the projector. The positions are in 890x504 EFB pixels.
    probes = (
        ("m615dll", "notes", "ball", (
            (660, (487, 225), (282, 370)),
            (712, (214, 154), (275, 137)),
            (1560, (428, 209), (236, 105)),
        )),
        ("m627dll", "dozers", "ball350cm", (
            (420, (662, 211), (588, 201)),
            (660, (711, 247), (637, 234)),
            (2020, (738, 102), (667, 106)),
        )),
        ("m671dll", "pit_boss", "spball", (
            (1220, (333, 374), None),
            (1700, (331, 389), None),
        )),
        # The nuts move with the branches. Test two distinct shadows
        # on the deck and the former duplicate spots on the river,
        # clear of the branch that also uses the name obj1.
        ("m664dll", "falling_nuts", "obj1", (
            (2230, (526, 203), (142, 295)),
            (2360, (462, 190), (511, 375)),
        )),
    )
    report = {}
    for overlay, name, mesh, checks in probes:
        images = capture(args, overlay, name, [t for t, _, _ in checks],
                         MP6_RT_MASK_QA_OBJECT=mesh, MP6_RT_DEBUG="1")
        report[name] = {}
        for tick, (x, y), duplicate in checks:
            hits = np.all(images[tick] == (255, 0, 255), axis=2)
            cue = int(hits[y:y + 24, x:x + 24].sum())
            if cue < 240:
                raise ValueError(f"Missing {name} shadow at tick {tick}, measured {cue} pixels")
            entry = {"cue": cue}
            if duplicate is not None:
                x, y = duplicate
                extra = int(hits[y:y + 24, x:x + 24].sum())
                if extra > 60:
                    raise ValueError(f"Second {name} shadow at tick {tick}, measured {extra} pixels")
                entry["duplicate"] = extra
            report[name][tick] = entry
    return report


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--exe", type=Path, required=True)
    parser.add_argument("--disc-root", type=Path, default=ROOT / "build/disc-cache/orig/GP6E01")
    parser.add_argument("--out", type=Path, required=True)
    args = parser.parse_args()
    apply_cpu_exclusion()
    args.out = args.out.resolve()
    args.disc_root = args.disc_root.resolve()
    args.out.mkdir(parents=True)
    (args.out / "cache").mkdir()
    args.exe, digest = stage_runtime(args.exe.resolve(), args.out,
                                     ("MP6_RT_SHADOW_QA_OMIT", "MP6_RT_MASK_QA_OBJECT",
                                      "MP6_RT_QA_NO_NATIVE_SHADOW"))
    report = {"executable_sha256": digest}
    report["material_fallback"] = check_material_fallback(args)
    report["projection_repeatability"] = check_projection_repeatability(args)
    report["static_msaa"] = check_static_msaa(args)
    report["clockwork_msaa"] = check_clockwork_edges(args)
    report["picture_hint"] = check_picture_hint(args)
    report["lift_and_rocket"] = check_lift_and_rocket(args)
    report["white_highlights"] = check_highlight_coverage(args)
    report["boss_coverage"] = check_boss_coverage(args)
    report["mode_edges"] = check_mode_edges(args)
    report["scene_edges"] = check_scene_edges(args)
    report["moving_edges"] = check_moving_edges(args)
    report["dust_edges"] = check_dust_edges(args)
    report["pad_edges"] = check_pad_edges(args)
    report["impact_edges"] = check_impact_edges(args)
    report["pipe_edges"] = check_pipe_edges(args)
    report["ambient_receivers"] = check_ambient_receivers(args)
    report["garden_width"] = check_garden_width(args)
    for profile in ("sharp", "soft"):
        soft = str(int(profile == "soft"))
        control = capture(args, "m620dll", profile + "_no_projection", CAGES,
                          MP6_RT_SHADOW_QA_OMIT="1", MP6_SHADOW_SOFT=soft)
        images = capture(args, "m620dll", profile, CAGES, MP6_SHADOW_SOFT=soft)
        report[profile] = check_cages(control, images)
    # During the results fade the last replayed material can leave the
    # texture swap set to RAAA, turning all four portraits cyan.
    report["score_fade"] = check_lit_regions(args, "m620dll", "score_fade", (
        (1990, (143, 56, 169, 78)), (1990, (665, 56, 691, 78)),
        (1990, (143, 426, 169, 448)), (1990, (665, 426, 691, 448)),
    ), lambda r, g, b: (r > 30) | (g > 30) | (b > 30), 180, preserve_color=True)
    report["ball_shadows"] = check_ball_shadows(args)
    report["choice_pad_contact"] = check_choice_pad(args)
    report["early_shadows"] = check_early_shadows(args)
    report["garage_shadows"] = check_garage_shadows(args)
    report["astro_shadows"] = check_astro_shadows(args)
    report["tower_shadows"] = check_tower_shadows(args)
    # From the top of the drop both landing targets need a distinct
    # core even in soft mode. A diffuse haze also passes a 15-level test.
    report["lunar_landing"] = measure_shadow_regions(args, (
        ("m657dll", "lunar_targets", (
            (100, (202, 430, 243, 457), 150), (100, (646, 430, 688, 457), 145),
            (260, (194, 432, 250, 469), 285), (260, (639, 432, 695, 469), 275),
            (870, (178, 315, 267, 358), 425), (870, (623, 315, 712, 358), 380),
        ), {"MP6_RT_SHADOW_QA_OMIT": "1"}, {}),
    ), min_darkening=75)
    # A second silhouette used to appear above the pads on the moon.
    report["lunar_ground"] = check_lit_regions(args, "m657dll", "lunar_ground", (
        (660, (185, 331, 260, 367)), (660, (621, 333, 711, 373)),
    ), lambda r, g, b: (r > 150) & (g > 110) & (r > b + 45), 900)
    # Peach's contact crosses both the track and the lift tower's shade.
    # Isolate her shadow so the tower alone cannot satisfy the test.
    report["snow_ramp"] = measure_shadow_regions(args, (
        ("m608dll", "lift_shade", ((1840, (428, 249, 459, 274), 40),),
         {"MP6_RT_SHADOW_QA_OMIT": "1", "MP6_RT_MASK_QA_OBJECT": "peach_m2"}, {}),
        # During the fade even the debug mask is dimmed. Measure the
        # visible difference with and without the board's shadow.
        ("m608dll", "landing_track", ((1030, (430, 283, 558, 317), 120),),
         {"MP6_RT_SHADOW_QA_OMIT": "1", "MP6_RT_MASK_QA_OBJECT": "snowboard_txt"},
         {"MP6_TEST_MG_NIGHT": "1"}),
    ))
    report["layer_shadows"] = check_layer_shadows(args)
    report["opening_shadows"] = check_opening_shadows(args)
    report["platform_and_monitor"] = check_platform_and_monitor(args)
    report["grazing_shadows"] = check_grazing_shadows(args)
    check_masks(args, report, (
        ("m604dll", "jump_target", "obj9", [420, 660], True),
        ("m604dll", "up_arrow", "cube3", [520, 1560, 2120], False),
        ("m604dll", "scrolling_cloud", "grid9", [660, 900, 1220], False),
        ("m604dll", "lower_cloud", "grid18", [520, 780, 900], False),
        ("m613dll", "mow_frame", "zen", [100, 815, 1840], True),
        ("m613dll", "mow_basket", "out", [100, 815, 2490], True),
        ("m613dll", "mow_rear_lawn", "bgSiba", [2490, 2660], False),
        ("m614dll", "arena_rings", "cyl6", [100, 260, 420], False),
        ("m614dll", "arena_trunks", "tree", [100, 260, 420], True),
        ("m614dll", "hovercraft", "obj38", [320, 420], True),
        ("m618dll", "lift_shooting_star", "hoshi_chibi00", [3290, 3580], False),
        ("m618dll", "lift_moving_cloud", "4st_lift04", [3170, 3580], True),
        ("m624dll", "cog_room", "bg", [60, 420, 712], False),
        ("m624dll", "cog_block", "bmerge5", [660, 712], True),
        ("m626dll", "snowbank_ridge", "field_b", [180, 260, 900], False),
        ("m626dll", "snowball", "ball", [420, 900, 1700], True),
        ("m605dll", "tunnel_boulder", "iwagoro", [1560, 2020, 3030], True),
        ("m605dll", "tunnel_dust", "para14", [60, 100, 180], False),
        ("m605dll", "tunnel_wall_dust", "tubuRR5", [1450], False),
        ("m605dll", "tunnel_falling_wall", "kabeRR6", [1450], True),
        ("m623dll", "results_parasol", "parasol2", [1790, 1840, 1900], True),
        ("m623dll", "parasol_paint", "parasol_shadow11", [260, 900, 1790, 1840, 1900], False),
        ("m650dll", "starting_line", "line", [100, 260], False),
        ("m650dll", "rolling_chomp", "www", [100, 260], True),
        ("m650dll", "thrown_bone", "hone", [778, 815], False),
        ("m650dll", "bone_marker", "wanwan_shadow", [778, 815], False),
        # At these poses the meteor only intersects its own smooth
        # surface and the painted star field. The racers still shade.
        ("m651dll", "meteor_sky", "astreLL", [180, 540], False),
        ("m651dll", "meteor_on_racer", "astreS", [420], True),
        ("m651dll", "duel_racer", "mario_m0", [180, 540, 1220], True),
        # In Mass Meteor a large rock passes the lower racer and later
        # shades a smaller rock. Isolated medium rocks cast no dark facets.
        ("m656dll", "meteor_faces", "astreM", [1340, 1790], False),
        ("m656dll", "meteor_racers", "astreLL", [900, 960, 1950], True),
        ("m656dll", "meteor_winner", "mario_m2", [3840], True),
        ("m659dll", "distant_planet", "astreL", [260, 660], False),
        ("m659dll", "ship_hull", "Ship", [540, 660, 712], True),
        ("m660dll", "stage_bulbs", "sphere4", [180, 900, 1790], False),
        ("m660dll", "stage_leaves", "obj34", [180, 900, 1790], False),
        ("m660dll", "stage_stones", "sikiri", [540, 815, 900], True),
        ("m660dll", "carried_player", "luigi_m1", [1790, 1840], False),
        ("m660dll", "stage_winner", "mario_m1", [1790, 1840], True),
        ("m661dll", "forest_layers", "poly39", [100, 420, 2230], False),
        ("m661dll", "pen_fence", "obj59", [540, 1700], True),
        ("m675dll", "beach_umbrella", "umbrella", [60, 900], True),
        ("m675dll", "blue_mat", "matl1", [60, 900], False),
        ("m675dll", "green_mat", "matr", [60, 900], False),
        ("m675dll", "host_item_hook", "itemhook-waist", [60, 900], False),
        ("m663dll", "tree_clue", "DeyeR", [100, 260, 660, 1220], False),
        ("m663dll", "tree_trunk", "nop_D_body", [100, 260, 660, 1220], True),
        ("m605dll", "tunnel_pillars", "hasira3", [3030, 3580], True),
        ("m605dll", "tunnel_entry", "ookabe", [1560, 1680], False),
        ("m605dll", "tunnel_roof", "iseki01b", [2020, 2230], False),
        ("m605dll", "tunnel_exit", "iseki3b", [2750, 3030], False),
        ("m616dll", "studio_shell", "stage00C", [100, 260, 900], False),
        ("m616dll", "studio_pipes", "616pipe", [100, 260, 900], True),
        ("m616dll", "studio_housing", "stage00", [100, 260, 900], True),
        ("m616dll", "studio_trim", "vertex", [100, 260, 900], True),
        ("m616dll", "studio_display", "daiBblBoard", [610, 1030], False),
        ("m616dll", "studio_star_field", "spectle", [320, 540], False),
        ("m616dll", "studio_stand", "p1neji", [610, 1030, 3170], True),
        ("m616dll", "studio_confetti", "hubukiAKA6", [3440], False),
        ("m616dll", "studio_streamer", "paperAKA", [3440], False),
        ("m616dll", "studio_winner", "luigi_m2", [3170, 3440], True),
        ("m619dll", "reef_stars", "cyl52", [260, 420, 1790], False),
        ("m619dll", "reef_rock", "cyl48", [260, 420, 1790], True),
        ("m619dll", "ship_hull", "ship01", [60, 180, 260], True),
        ("m606dll", "barrier", "cube1", MARKERS[:3], True),
        ("m606dll", "start_stripe", "start", MARKERS[:3], False),
        ("m606dll", "track_ring", "cyl26", MARKERS[:3], False),
        ("m606dll", "circuit_spark", "ef_spark", [610, 870, 1220], False),
        ("m628dll", "orb_projector", "sphere1", [420, 900, 1340], True),
        ("m628dll", "arena_player", "luigi_m2", [420, 900, 1340], True),
        ("m628dll", "arena_flash", "grid1", [180, 184, 188], False),
        ("m628dll", "arena_chain", "grid7", [420, 900, 1030], True),
        ("m665dll", "vehicle_part", "fire_L", [180, 320], True),
        ("m665dll", "smoke", "smork1", [60, 100, 420], False),
        ("m666dll", "player", "mario_m2", MARKERS, True),
        ("m666dll", "number", "num08", MARKERS, False),
        # Only the launch cloud itself is below this mesh in the opening.
        # The solid seesaw casts onto the floor in the same view.
        ("m642dll", "launch_cloud_folds", "642P2cloud", [100, 260], False),
        ("m642dll", "launch_puffs", "CloudSmall", [660], False),
        ("m642dll", "launch_seesaw", "642seesawG2", [60, 100, 260], True),
        ("m642dll", "distant_clouds", "642BGcloudAll", MARKERS[:4], False),
        ("m642dll", "high_clouds", "Ccloud14m", MARKERS[:4], False),
        ("m640dll", "red_machine", "flame_red", MARKERS[:5], True),
        ("m640dll", "reel_cursor", "terget", [100, 660, 1560], False),
        ("m640dll", "reel_button", "stop02", [100, 660, 1560], True),
        ("m640dll", "ceiling", "wall3", MARKERS[:5], False),
        ("m647dll", "raised_signal", "start_plate", [420, 1700], True),
        ("m647dll", "lane_arrows", "start_lump2", [60, 1790], False),
        ("m647dll", "finish_paint", "goal", [2890, 3170], False),
        ("m647dll", "podium_confetti", "m569_ef2", [3970], False),
        ("m649dll", "held_stamp", "cyl271", [540, 660, 1100], True),
        ("m649dll", "moving_letters", "paper_l", [420, 540, 712], True),
        ("m649dll", "courier_parcel", "cube268", [420, 660, 1790], True),
        ("m608dll", "spin_score", "tokutenEFitaA", [778, 815, 1450, 2230], False),
        ("m608dll", "spin_stars", "star4", [815, 1450], False),
        ("m608dll", "snowboard", "snowboard_txt", [815, 1450, 3290], True),
        ("m640dll", "side_walls", "wall2", MARKERS[:5], False),
        ("m630dll", "stage_flag", "m630_hata", [80, 100, 660], True),
        ("m627dll", "wooden_pegs", "obs_n_kui", [100, 660, 2490], True),
        ("m627dll", "peg_collision", "kui_col", [100, 660, 2490], False),
        ("m627dll", "peg_smoke", "smk_a1", [660, 2490], False),
        ("m630dll", "impact_stars", "m630_ef_hoshi00", [100, 900, 1790], False),
        ("m668dll", "sweeping_bar", "kanabou", [420, 778, 1220], True),
        ("m668dll", "lava_rim", "nami", [420, 778, 1220], False),
        ("m658dll", "dish_support", "658AntennaL", [180, 420], True),
        ("m658dll", "deck_paint", "back6-01", [180, 420], False),
        ("m658dll", "pad_star", "back7-02", [180, 420], False),
        ("m658dll", "rocket_star", "back8", [180, 420], False),
        ("m658dll", "pad_height", "1P-height", [180, 420], False),
        ("m662dll", "tree_eyes", "eyeL", [260, 815], False),
        ("m662dll", "tree_silhouette", "nopA", [260, 815], False),
        ("m662dll", "distant_forest", "poly39", [260, 815], False),
        ("m662dll", "choice_pad", "dai_A", [260, 815], True),
        ("m662dll", "lamp_star", "hosi1", [260, 815], True),
        ("m631dll", "warning_cloud", "obj7", [180, 540, 610, 712], True),
        ("m631dll", "lightning", "obj1", [540, 610, 660, 712], False),
        ("m634dll", "dust_duster", "obj47", [260, 660, 1030], True),
        ("m634dll", "dust_day_light", "ranp_aaa", [260, 1030, 1700], True),
        ("m634dll", "dust_contact", "shadow_all", [260, 1030, 1700], False),
        ("m635dll", "garden_root", "daikon", [815, 1340, 1450], True),
        ("m635dll", "garden_leaves", "L1_leaf", [100, 815, 1340], True),
        ("m639dll", "village_window", "windowlight17", [60, 700, 1100], False),
        ("m639dll", "lighthouse", "toudai2", [60, 700, 1100], True),
        ("m639dll", "opposite_window", "windowlight6", [180, 700, 1100], False),
        ("m639dll", "power_poles", "densen01", [180, 700, 1100], True),
        ("m678dll", "puzzle_block", "pazz_block_green01", [260, 900], True),
        ("m678dll", "puzzle_cursor", "gu", [900], False),
        ("m678dll", "puzzle_banner", "kanban1", [420], False),
        ("m678dll", "puzzle_score", "flame02", [100], False),
        ("m678dll", "puzzle_arrows", "m678", [100], False),
        ("m677dll", "table", "maintable", [660, 900], True),
        ("m677dll", "rope_selector", "yubi", [660, 900], False),
        ("m677dll", "right_lamp", "obj20", [660, 900], False),
        ("m677dll", "left_lamp", "obj23", [660, 900], False),
        # Lids enter in two groups. During the shuffle the two kinds
        # of covered trays must give the player the same visual cue.
        ("m680dll", "waiting_lids", "m680_cover", [60, 100, 180], False),
        ("m680dll", "serving_lids", "m680_cover", [320, 660, 1030], True),
        ("m680dll", "visible_cake", "m680_cake", [60, 180], True),
        ("m680dll", "visible_bomb", "m680_bom", [60, 180], True),
        ("m680dll", "hidden_cake", "m680_cake", [320, 660, 900], False),
        ("m680dll", "hidden_bomb", "m680_bom", [320, 660, 900], False),
        ("m680dll", "dessert_selector", "yubi", [1030, 1220], False),
        ("m681dll", "monitor", "tvwaku", MARKERS[:3], True),
        ("m681dll", "rainbow", "niji", MARKERS[:3], False),
        # The large star behind the balance sits in front of Twila.
        # The transaction stars are separate models from the same file.
        ("mdbankdll", "balance_star", "pstar", [660, 900, 1220], False),
        ("mdbankdll", "bank_hosts", "body", [660, 900, 1220], True),
        ("mdbankdll", "prices", "panel", [660, 900, 1220], False),
        ("mdpresultdll", "results_sky", "cyl1", [3150, 3360, 3820], False),
        ("mdpresultdll", "results_bonus", "hstar", [2240, 2460, 2720], False),
        ("mdpresultdll", "results_podium", "daiza_star", [100, 420, 900], True),
        ("mdpresultdll", "results_winner", "mario_m1", [3150, 3360, 3820], True),
        ("mdsingdll", "solo_host", "body", [660, 900], True),
        ("mdsingdll", "solo_cursor", "yubi", [660, 900], False),
        ("mdsingdll", "solo_card", "panel", [660, 900], False),
        ("micquizdll", "presenter", "body", [420, 660], True),
        ("micquizdll", "studio_mural", "wall", [420, 660, 900], False),
        ("mikeactdll", "race_star", "pstar", [50, 80, 100], True),
        ("mikeactdll", "race_star_glow", "lig_ps", [50, 80, 100], False),
        ("s03dll", "tower_base", "cyl15390", [420, 900, 1220], True),
        ("s03dll", "tower_platform", "start", [660, 900, 1220], True),
        ("s03dll", "lava_plane", "cyl15913", [260, 660, 900], False),
        ("endingdll", "bank_stars", "star_ita", [260, 1920, 2350], False),
        ("endingdll", "bank_group", "luigi_m2", [260, 1920], True),
        ("endingdll", "tower_floor", "tou", [4040, 4200], False),
        ("endingdll", "tower_visitor", "karada", [4040], True),
        ("safdll", "test_car", "body", [50, 100], True),
        ("safdll", "test_dome", "sphere106", [50, 100], False),
        ("safdll", "test_water", "sphere1", [50, 100], False),
        ("s01dll", "gulch_lower_space", "question1", [260, 420], False),
        ("s01dll", "gulch_upper_space", "question2", [260, 420], False),
        ("s01dll", "gulch_ledge", "u_iwa12", [260, 420], True),
        ("w02dll", "garage_wall", "kabeL", [2240, 4880], False),
        ("w02dll", "garage_grating", "p5ami", [2240, 4880], True),
        ("w03dll", "raised_sign", "yajirusi1", MARKERS[:2], True),
        ("w03dll", "ground_arrow", "yaji00", MARKERS[:2], False),
        ("w03dll", "fork_outline", "bunki_r_sita21", [2240, 3250], False),
        ("w04dll", "ice_edge", "col_a", MARKERS[:2], True),
        ("w04dll", "ice_arrow", "yaj_a1", MARKERS[:2], False),
        ("w04dll", "snow_overlay", "y_kasane_b", MARKERS[:3], False),
        ("w04dll", "rink_rim", "y_sasane_a", MARKERS[:3], False),
    ))
    check_masks(args, report, (
        ("m678dll", "duo_gate", "gate", [660, 900], True),
        ("m678dll", "duo_cursor", "gu", [660, 900], False),
    ), MP6_TEST_BLOCK_STAR_DUO="1")
    check_masks(args, report, (
        ("m604dll", "night_jump_target", "obj9", [420, 660], True),
        ("m604dll", "down_arrow", "cube3", [420, 1030, 1310], False),
        ("m604dll", "night_cloud", "grid18", [660, 900, 1560], False),
        ("m613dll", "mow_post", "stand", [100, 815, 2490], True),
        ("m613dll", "mow_glow", "lite", [100, 815, 2490], False),
        ("m613dll", "mow_night_lawn", "bgSiba1", [2490, 2660], False),
        ("m614dll", "night_arena_rings", "obj59", [100, 260, 420], False),
        ("m614dll", "night_arena_trunks", "tree", [100, 260, 420], True),
        ("m614dll", "night_hovercraft", "obj38", [320, 420], True),
        ("m634dll", "dust_night_duster", "obj47", [260, 660, 1030], True),
        ("m634dll", "dust_night_light", "ranp_aaa", [260, 1030, 1700], False),
        ("m634dll", "dust_night_bracket", "ranp_aa", [260, 1030, 1700], True),
        ("m635dll", "garden_night_root", "daikon", [815, 1340, 1450], True),
        ("m635dll", "garden_bulb", "light_n2", [100, 815, 1700], False),
        ("m635dll", "garden_lamp_post", "light_n1", [100, 815, 1700], True),
        ("m635dll", "garden_lit_pane", "obj01_n_window1", [100, 540], False),
        ("m635dll", "garden_window_frame", "obj01_n_windowF", [100, 540], True),
        ("m626dll", "night_snowbank_ridge", "field_b", [180, 260, 900], False),
        ("m626dll", "night_snowball", "ball", [420, 900, 1700], True),
        ("m606dll", "night_barrier", "cube1", MARKERS[:3], True),
        ("m606dll", "night_ring", "circle", MARKERS[:3], False),
        ("m606dll", "circuit_sky", "cyl25", [60, 100], False),
        ("m608dll", "night_spin_score", "tokutenEFitaA", [1450], False),
        ("m608dll", "night_snowboard", "snowboard_txt", [520, 1450, 1840, 2490, 3290], True),
        ("m623dll", "night_results_parasol", "parasol2", [1790, 1840, 1900], True),
        ("m623dll", "night_parasol_paint", "parasol_shadow11", [260, 900, 1790, 1840, 1900], False),
        ("m619dll", "night_reef_stars", "cyl52", [260, 420, 1790], False),
        ("m619dll", "night_reef_rock", "cyl48", [260, 420, 1790], True),
        ("m619dll", "night_ship_hull", "ship01", [60, 180, 260], True),
        ("m631dll", "night_warning_cloud", "obj7", [180, 540, 610, 778], True),
        ("m631dll", "night_lightning", "obj1", [520, 540, 610, 778], False),
        ("m645dll", "outside_ledge", "stage02", [100, 815], True),
        ("m645dll", "ladder_rails", "hasigo_aka", [100, 815], True),
        ("m645dll", "mop_head", "moppu_ao", [100, 815], True),
        ("m645dll", "inside_curtain", "grid_a1", [100, 815], False),
        ("m645dll", "inside_spectator", "karada", [100, 815], False),
        ("m645dll", "ladder_contact", "chara_kage", [100, 815], False),
        ("m647dll", "night_raised_signal", "start_N", [420, 1700], True),
        ("m647dll", "night_lane_arrows", "start_rump2_N", [60, 1790], False),
        ("m647dll", "night_finish_paint", "goal_N", [2890, 3170], False),
    ), MP6_TEST_MG_NIGHT="1")
    # Rider tracks cross the ramp and landing. Each board must still
    # cast at contact, even when the track fills its whole footprint.
    if min(report["night_snowboard_shadow_pixels"].values()) < 25:
        raise ValueError(f"Snow Whirled lost board contact: {report['night_snowboard_shadow_pixels']}")
    # The purple deck beneath each hose and console already contains
    # the contact. Catch both missing paint and a second layer of shade.
    report["arena_contacts"] = check_lit_regions(args, "m633dll", "arena_contacts", (
        (1030, (116, 467, 175, 496)), (1030, (716, 467, 775, 496)),
        (960, (18, 262, 77, 291)), (960, (817, 256, 876, 285)),
    ), lambda r, g, b: (b > r) & (b > g), 1400, preserve_color=True)
    # Snow Brawl places a fading fan below each throw, independent of
    # the scene light. A misplaced hard shadow changes its blue rim.
    report["snowball_marks"] = check_lit_regions(args, "m626dll", "snowball_marks", (
        (420, (454, 200, 472, 213)), (1450, (514, 342, 535, 359)),
        (2490, (386, 337, 407, 352)),
    ), lambda r, g, b: b > r + 6, 200, preserve_color=True, tolerance=4)
    report["night_snowball_marks"] = check_lit_regions(args, "m626dll", "night_snowball_marks", (
        (420, (454, 200, 472, 213)), (1450, (514, 342, 535, 359)),
        (2490, (386, 337, 407, 352)),
    ), lambda r, g, b: b > r + 6, 200, preserve_color=True, tolerance=4, MP6_TEST_MG_NIGHT="1")
    report["snow_over_player"] = check_lit_regions(args, "m626dll", "snow_over_player", (
        (1030, (650, 325, 692, 357)),
    ), lambda r, g, b: (r > 160) & (g > 100) & (b > 145), 32, MP6_TEST_MG_NIGHT="1")
    # The four camera panes show the jump arrow beneath a platform at different times.
    report["up_arrows"] = check_lit_regions(args, "m604dll", "up_arrows", (
        (660, (101, 414, 141, 456)), (700, (324, 412, 364, 450)),
        (740, (546, 408, 586, 448)), (660, (767, 411, 807, 453)),
    ), lambda r, g, b: (r > 170) & (r > b + 60) & (g < 230), 650)
    report["down_arrows"] = check_lit_regions(args, "m604dll", "down_arrows", (
        (1030, (296, 429, 335, 494)),
    ), lambda r, g, b: (r > 75) & (r > b + 38) & (g < 100), 900, MP6_TEST_MG_NIGHT="1")
    # Two exposed folds in the first and third views. Overlapping lobes
    # used to leave dark lines across both sides of the same cloud.
    report["platform_folds"] = check_lit_regions(args, "m604dll", "platform_folds", (
        (900, (78, 72, 168, 111)), (900, (555, 185, 646, 223)),
    ), lambda r, g, b: (r > 90) & (b > 80), 1200, MP6_TEST_MG_NIGHT="1")
    # An electric shock spreads across the floor and up the adjacent wall.
    # Check both surfaces and the other side of the split at night.
    report["circuit_day"] = check_lit_regions(args, "m606dll", "circuit_day", (
        (610, (164, 90, 216, 162)), (1220, (142, 296, 218, 344)),
    ), lambda r, g, b: (r > 207) & (g > 210) & (b > 172), 400)
    report["circuit_night"] = check_lit_regions(args, "m606dll", "circuit_night", (
        (1560, (700, 66, 764, 154)), (1700, (135, 281, 229, 345)),
    ), lambda r, g, b: (r > 120) & (g > 163) & (b > 150), 750, MP6_TEST_MG_NIGHT="1")
    # The close view fills this rectangle with the smooth shell of the orb.
    report["circuit_shell"] = check_lit_regions(args, "m606dll", "circuit_shell", (
        (100, (786, 115, 887, 245)),
    ), lambda r, g, b: (r >= 29) & (r < 75), 13000, tolerance=6)
    # The jumping winner crosses two glowing stars in the last split-screen
    # view. The cloud underneath still has soft ambient shading at the folds.
    report["lift_stars"] = check_lit_regions(args, "m618dll", "lift_stars", (
        (4180, (185, 260, 314, 340)),
    ), lambda r, g, b: (r > 230) & (g > 210) & (b < 225), 4000)
    report["lift_folds"] = check_lit_regions(args, "m618dll", "lift_folds", (
        (4400, (112, 305, 372, 376)),
    ), lambda r, g, b: (r > 180) & (g < 215) & (b < 205) & (r > b + 38), 9500, tolerance=25)
    # Cannonball Fun paints the hovercraft contact on the track and
    # grass. Check both a close view and a split-screen crossing.
    report["hover_floor"] = check_lit_regions(args, "m614dll", "hover_floor", (
        (100, (366, 374, 401, 415)), (420, (632, 463, 716, 500)),
    ), lambda r, g, b: g > 15, 1000, preserve_color=True, tolerance=17)
    report["hover_floor_night"] = check_lit_regions(args, "m614dll", "hover_floor_night", (
        (60, (373, 412, 414, 444)), (420, (662, 463, 714, 490)),
    ), lambda r, g, b: g > 15, 1000, preserve_color=True, tolerance=17, MP6_TEST_MG_NIGHT="1")
    # Pop Star paints the pump contacts on the dotted floor. The second
    # light layer at night formerly left a bright gap next to the bolt.
    report["pump_floor"] = check_lit_regions(args, "m629dll", "pump_floor", (
        (1450, (160, 393, 738, 461)),
    ), lambda r, g, b: (r > b + 45) & (r < 240), 7500, preserve_color=True, tolerance=22)
    report["pump_floor_night"] = check_lit_regions(args, "m629dll", "pump_floor_night", (
        (1450, (110, 341, 187, 400)),
    ), lambda r, g, b: (r > b + 12) & (r < 140), 1500,
        preserve_color=True, tolerance=22, MP6_TEST_MG_NIGHT="1")
    report["cog_door"] = check_lit_regions(args, "m624dll", "cog_door", (
        (60, (355, 176, 470, 244)),
    ), lambda r, g, b: (r > 185) & (g > 100) & (b < 76), 1500, tolerance=18)
    # A second arm shadow darkens this strip. Erasing the painted one
    # when applying AO brightens it. Check both directions as it moves.
    report["cog_beam"] = check_lit_regions(args, "m624dll", "cog_beam", (
        (260, (165, 409, 284, 421)), (540, (189, 411, 281, 420)),
    ), lambda r, g, b: (r > 90) & (r < 160), 700, preserve_color=True, tolerance=18)
    # Removing only the projector turns the block into an ordinary
    # light blocker at almost the same position. Compare the interiors
    # to the original shadows while it rises and before it lands.
    report["cog_warning"] = check_lit_regions(args, "m624dll", "cog_warning", (
        (660, (411, 148, 462, 158)), (712, (411, 148, 462, 158)),
        (1100, (435, 324, 471, 329)),
    ), lambda r, g, b: r > 0, 170, preserve_color=True, tolerance=16)
    report["cog_shell"] = check_lit_regions(args, "m624dll", "cog_shell", (
        (712, (673, 336, 712, 350)),
    ), lambda r, g, b: r > 0, 520, preserve_color=True, tolerance=28)
    # The remembered route glows behind each runner, including the two
    # views where the floor is giving way at the next step.
    report["memory_tiles"] = check_lit_regions(args, "m612dll", "memory_tiles", (
        (960, (188, 223, 401, 249)), (960, (713, 165, 774, 218)),
        (960, (100, 437, 250, 496)), (960, (628, 437, 700, 496)),
    ), lambda r, g, b: (r > 190) & (b > 200) & (b > g + 10), 1000,
        preserve_color=True, tolerance=3, MP6_TEST_MG_NIGHT="1")
    # The tower used to block the course light across the winner. Track
    # the white gloves through the pose change in both lighting setups.
    report["tower_day"] = check_lit_regions(args, "m612dll", "tower_day", (
        (1700, (330, 253, 405, 340)), (1790, (330, 253, 405, 340)),
    ), lambda r, g, b: (r > 212) & (g > 212) & (b > 212), 210)
    report["tower_night"] = check_lit_regions(args, "m612dll", "tower_night", (
        (1700, (330, 253, 405, 340)), (1790, (330, 253, 405, 340)),
    ), lambda r, g, b: (r > 193) & (g > 193) & (b > 193), 210, MP6_TEST_MG_NIGHT="1")
    # The star shares its mesh with the ceiling above it. Preserve its lighting.
    report["finish_star"] = check_lit_regions(args, "m605dll", "finish_star", (
        (3290, (253, 354, 650, 486)),
    ), lambda r, g, b: (r > 50) & (g > 40) & (b < 110), 40000)
    report["pool_sky"] = check_pool_sky(args)
    # The bright lightning bolt extends from the cloud to the belt.
    # It must not receive the cloud's warning shadow on its upper half.
    report["bolt_day"] = check_lit_regions(args, "m631dll", "bolt_day", (
        (712, (353, 276, 396, 314)),
    ), lambda r, g, b: (r > 210) & (g > 169) & (g > b + 60), 350)
    report["bolt_night"] = check_lit_regions(args, "m631dll", "bolt_night", (
        (540, (283, 267, 341, 332)),
    ), lambda r, g, b: (r > 210) & (g > 169) & (g > b + 60), 900, MP6_TEST_MG_NIGHT="1")
    # O-Zone draws the electric column after the struck player. Preserve
    # the bright center over both the actor and the row of switches.
    report["ozone_strike"] = check_lit_regions(args, "m654dll", "ozone_strike", (
        (960, (416, 269, 469, 338)), (1030, (416, 132, 469, 320)),
    ), lambda r, g, b: (r > 218) & (g > 218) & (b > 235), 1200)
    # The glows belong at the pipe openings. Tracing a ray to a point
    # below the set darkens both moles, the players and the plants.
    report["pipe_glow"] = check_lit_regions(args, "m641dll", "pipe_glow", (
        (60, (345, 167, 412, 207)), (60, (480, 164, 535, 204)),
        (60, (540, 127, 611, 199)), (60, (353, 382, 406, 417)),
        (60, (476, 382, 537, 417)), (60, (541, 332, 611, 412)),
        (870, (500, 356, 582, 423)), (870, (206, 118, 268, 195)),
    ), lambda r, g, b: (r > 160) & (g > 160) & (b + 25 < g),
        90, tolerance=28, MP6_TEST_MG_NIGHT="1")
    report["painted_line"] = check_painted_line(args)
    # All five pairs of tree eyes point toward the hidden gem.
    report["tree_eyes"] = check_lit_regions(args, "m663dll", "tree_eyes", (
        (100, (518, 92, 562, 136)), (100, (80, 170, 131, 225)),
        (210, (408, 67, 442, 99)), (210, (562, 82, 594, 115)),
        (210, (238, 92, 274, 122)), (210, (685, 139, 718, 169)),
        (210, (148, 144, 180, 183)),
    ), lambda r, g, b: (r > 170) & (g > 170) & (b > 170), 100, preserve_color=True)
    report["raft_water"] = check_raft_water(args)
    report["raft_water_night"] = check_raft_water(args, True)
    # The last raft turns toward the camera as the winner lands. Keep
    # the contact under the dress at the wide and close camera angles.
    report["raft_results"] = measure_shadow_regions(args, (
        ("m609dll", "raft_deck", (
            (1700, (412, 149, 486, 192), 470),
            (1790, (353, 267, 423, 316), 160),
            (1840, (389, 312, 503, 383), 340),
            (1950, (401, 211, 502, 263), 310),
        ), {"MP6_RT_QA_NO_NATIVE_SHADOW": "1"}, {}),
    ))
    # The night backdrop finishes its lighting pass immediately before
    # these pink letters. A leftover texture swap turns them cyan.
    report["raft_titles"] = check_lit_regions(args, "m609dll", "raft_titles", (
        (960, (470, 224, 620, 281)), (1220, (371, 223, 531, 281)),
    ), lambda r, g, b: (r > 180) & (g < 100) & (b > 65), 800,
        preserve_color=True, MP6_TEST_MG_NIGHT="1")
    # A second floor comes into view as the mist lifts. Cover each
    # character before the close-up, during the jump and after landing.
    report["mist_results"] = measure_shadow_regions(args, (
        ("m663dll", "mist_floor", (
            (2020, (325, 300, 400, 335), 260), (2020, (490, 300, 560, 335), 170),
            (2120, (300, 355, 395, 405), 640), (2120, (500, 365, 620, 405), 820),
            (2230, (265, 365, 360, 407), 800), (2230, (515, 365, 605, 407), 420),
        ), {"MP6_RT_QA_NO_NATIVE_SHADOW": "1"}, {}),
    ))
    # The operator and cannon cast onto the cloud, but the folds along
    # its front should not turn into dark slashes.
    report["operator_cloud"] = check_lit_regions(args, "m643dll", "operator_cloud", (
        (1340, (607, 460, 642, 502)),
    ), lambda r, g, b: (r > 180) & (g > 180) & (b > 180), 1400)
    # Both teams aim across the white brickwork. Preserve the moving
    # arrows without filling the open center of the ring.
    report["aim_arrows"] = check_lit_regions(args, "m643dll", "aim_arrows", (
        (815, (303, 105, 309, 120)), (815, (303, 159, 310, 176)),
        (1340, (244, 332, 260, 351)),
    ), lambda r, g, b: (g < 55) & (((r > 170) & (b < 55)) | ((b > 170) & (r < 55))),
        50, preserve_color=True)
    # The ghosts cross several stone dividers, including two at once.
    # Their shadows are faint under the pink body, so compare both ways.
    report["ghost_dividers"] = check_lit_regions(args, "m660dll", "ghost_dividers", (
        (540, (299, 293, 316, 327)), (815, (416, 380, 458, 418)),
        (870, (476, 314, 506, 331)), (900, (366, 129, 382, 163)),
        (900, (499, 107, 518, 123)), (1380, (454, 106, 500, 123)),
    ), lambda r, g, b: r > 20, 200, preserve_color=True, tolerance=3)
    # The pen discs are translucent. Tracing the ground below them
    # misses the contact where the ghosts gather under the lamps.
    report["ghost_pens"] = check_lit_regions(args, "m661dll", "ghost_pens", (
        (1340, (124, 239, 207, 303)), (1340, (687, 239, 763, 299)),
        (1700, (124, 239, 207, 303)), (1700, (687, 239, 763, 299)),
        (1840, (124, 239, 207, 303)), (1840, (687, 239, 763, 299)),
    ), lambda r, g, b: (g > r + 10) & (g > b + 13), 2000, preserve_color=True, tolerance=4)
    # The riders share their hovercraft's projection. Their bodies and
    # the mounted panels must not leave extra silhouettes on the road.
    report["rider_shadows"] = check_lit_regions(args, "m665dll", "rider_shadows", (
        (610, (358, 366, 408, 412)), (610, (531, 365, 580, 400)),
    ), lambda r, g, b: (r > g + 17) & (g > b + 7), 900)
    # Only the lower rims are clear. The players and their raised
    # spiked balls still shade the tops of the clouds.
    report["thrower_clouds"] = check_lit_regions(args, "m667dll", "thrower_clouds", (
        (420, (177, 263, 263, 275)), (420, (627, 263, 713, 275)),
        (420, (588, 163, 655, 175)),
    ), lambda r, g, b: (r > 145) & (g > 150) & (b > 145), 320, tolerance=12)
    # The balcony below the host blocks his local uplight if it is
    # traced as a scene light. Keep the bright chest and hands visible.
    report["balcony_fill"] = check_lit_regions(args, "m672dll", "balcony_fill", (
        (420, (636, 58, 715, 136)), (2230, (636, 58, 715, 136)),
        (2490, (636, 44, 718, 136)),
    ), lambda r, g, b: (r > 210) & (g > 140) & (b < 145), 140, tolerance=25)
    # Block Star moves flat strips inside the two timer housings. Keep
    # their colors and the horizon beyond the solo board clear of shade.
    report["block_hills"] = check_lit_regions(args, "m678dll", "block_hills", (
        (900, (588, 439, 640, 495)),
    ), lambda r, g, b: (g > 105) & (r > b + 30), 1700, preserve_color=True, tolerance=4)
    report["block_timers"] = check_lit_regions(args, "m678dll", "block_timers", (
        (900, (390, 220, 405, 275)), (900, (485, 220, 500, 275)),
    ), lambda r, g, b: np.abs(r - b) > 35, 370,
        preserve_color=True, tolerance=4, MP6_TEST_BLOCK_STAR_DUO="1")
    # The first Lab Brats companion walks along the bottom of the view.
    # The blue backdrop used to put a dark stripe across its head.
    report["maze_rim"] = check_lit_regions(args, "m679dll", "maze_rim", (
        (960, (105, 489, 159, 504)), (1100, (103, 459, 154, 474)),
    ), lambda r, g, b: (r > 120) & (g > 55) & (r > g + 54) & (g > b + 26), 245, tolerance=12)
    # Each additive glow crosses the silhouette of a different cave wall.
    report["cave_lamps"] = check_lit_regions(args, "m664dll", "cave_lamps", (
        (660, (140, 160, 298, 275)), (660, (597, 160, 758, 275)),
        (660, (750, 190, 890, 337)),
    ), lambda r, g, b: (r > 120) & (b > 160) & (b > g + 32), 3200)
    # Keep sunlit reds on the hull and the swimmer's cap. Recomputing
    # them from the daytime light alone darkened both outside shadows.
    report["whirlpool_daylight"] = check_lit_regions(args, "m619dll", "whirlpool_daylight", (
        (60, (247, 255, 556, 282)), (1100, (200, 139, 274, 218)),
        (1790, (478, 323, 603, 440)),
    ), lambda r, g, b: (r > 220) & (g < 120) & (b < 95), 300)
    # The whirlpool covers the sinking ship. Later the emerging tip
    # should keep its original lighting in both versions of the scene.
    for suffix, scene in (("", {}), ("_night", {"MP6_TEST_MG_NIGHT": "1"})):
        report["whirlpool" + suffix] = check_lit_regions(args, "m619dll", "whirlpool" + suffix, (
            (260, (512, 136, 682, 226)),
        ), lambda r, g, b: (b > 80) & (b > r + 45), 9000, preserve_color=True, **scene)
        report["tentacle" + suffix] = check_lit_regions(args, "m619dll", "tentacle" + suffix, (
            (1790, (612, 199, 653, 255)),
        ), lambda r, g, b: (r > 225) & (g > 225) & (b > 225), 1000, **scene)
        # At the star gates, check both sets of indicator lights on the
        # right gondola, then the left team's lights under the next gate.
        report["gondola_lights" + suffix] = check_lit_regions(args, "m638dll", "gondola_lights" + suffix, (
            (712, (552, 361, 599, 387)), (712, (716, 362, 762, 387)),
            (1030, (134, 364, 183, 390)), (1220, (249, 366, 298, 389)),
        ), lambda r, g, b: (r > 215) & (r > g + 28) & (g > b + 19) & (g >= 140) & (b > 80) & (b < 190),
            250, preserve_color=True, **scene)
        report["gondola_skirt" + suffix] = check_lit_regions(args, "m638dll", "gondola_skirt" + suffix, (
            (1450, (503, 289, 575, 303)),
        ), lambda r, g, b: (r > 180) & (r > g + 50) & (b > g + 13) & (r > b + 20), 700, **scene)
    report["arena_ironwork"] = check_arena_ironwork(args)
    report["garden_wing"] = check_garden_wing(args)
    # The player's projection crosses the bed's painted contact as
    # the camera moves in. Repainting the bare rug brightens this patch
    # by over 30 levels. Keep the wall lit under the night lamp too.
    report["dust_rug"] = check_lit_regions(args, "m634dll", "dust_rug", (
        (1700, (474, 140, 488, 155)), (1790, (494, 138, 510, 149)),
    ), lambda r, g, b: (r > 95) & (g > 65) & (b < 112), 140, preserve_color=True, tolerance=20)
    report["dust_rug_night"] = check_lit_regions(args, "m634dll", "dust_rug_night", (
        (1700, (474, 140, 488, 155)), (1790, (494, 138, 510, 149)),
        (1700, (144, 410, 242, 498)),
    ), lambda r, g, b: (r > 95) & (g > 65) & (b < 112), 140,
        preserve_color=True, tolerance=20, MP6_TEST_MG_NIGHT="1")
    # The flat plant behind the path has no traced contact. Check its
    # painted shadow in the opening and again from the results camera.
    report["garden_path"] = check_lit_regions(args, "m635dll", "garden_path", (
        (100, (383, 27, 422, 49)), (1700, (221, 170, 301, 187)),
    ), lambda r, g, b: (r < 36) & (g > 86) & (b < 54), 110,
        preserve_color=True, tolerance=10)
    report["garden_path_night"] = check_lit_regions(args, "m635dll", "garden_path_night", (
        (100, (383, 27, 422, 49)), (1700, (221, 170, 301, 187)),
    ), lambda r, g, b: (r < 12) & (g < 48) & (b > 65), 95,
        preserve_color=True, tolerance=7, MP6_TEST_MG_NIGHT="1")
    # The opening flash sits in front of all three runners. Replaying
    # their unlit material over that flash cuts three dark holes in it.
    report["electric_flash"] = check_lit_regions(args, "m628dll", "electric_flash", (
        (180, (337, 123, 396, 184)), (180, (491, 124, 553, 191)),
        (180, (338, 261, 393, 317)),
    ), lambda r, g, b: (g > 156) & (b > 185), 2350)
    # A shadowed floor is the input to the orb's indirect texture.
    report["electric_orb"] = check_lit_regions(args, "m628dll", "electric_orb", (
        (900, (360, 207, 426, 282)), (1340, (392, 235, 490, 342)),
    ), lambda r, g, b: (b > 115) & (b > r + 55) & (b > g + 55), 1800, preserve_color=True)
    report["rope_shadow_pixels"] = check_ropes(args)
    # The additive flash spans the host and the background. Allow for
    # ambient occlusion on the face under it, but keep the light intact.
    report["seer_flash"] = check_lit_regions(args, "m677dll", "seer_flash", (
        (2020, (347, 250, 537, 302)),
    ), lambda r, g, b: (r >= 233) & (g >= 208) & (b >= 48), 5000, tolerance=24)
    # Both headlights cross the road as the camera leaves the split
    # view. At 420 a jumping runner's shadow crosses the left beam.
    # The beam is white to blue. Warm highlights on the cars and
    # drivers are still visible with the entire headlight draw omitted.
    report["road_beams"] = check_lit_regions(args, "m644dll", "road_beams", (
        (60, (410, 245, 653, 474)),
        (420, (160, 295, 318, 367)),
        (900, (120, 260, 300, 334)), (900, (570, 260, 745, 334)),
        (4660, (440, 308, 754, 494)),
    ), lambda r, g, b: (r > 192) & (g > 192) & (b >= r),
        900, tolerance=24, strict=True, MP6_TEST_MG_NIGHT="1")
    # The post office lights cross the trees in the opening shot.
    # Letters and players can darken the walls around the lit panes.
    report["plaza_lamps"] = check_lit_regions(args, "m607dll", "plaza_lamps", (
        (180, (6, 169, 96, 237)), (180, (796, 169, 884, 237)),
    ), lambda r, g, b: (g > 136) & (g > r + 16) & (g > b + 16),
        3600, MP6_TEST_MG_NIGHT="1")
    report["plaza_windows"] = check_lit_regions(args, "m607dll", "plaza_windows", (
        (1100, (636, 101, 666, 137)), (1790, (661, 356, 684, 398)), (1840, (97, 246, 132, 291)),
    ), lambda r, g, b: (r > 202) & (g > 190) & (g > b + 30) & (r > b + 50),
        200, MP6_TEST_MG_NIGHT="1")
    # The two lit windows above the timer are blended over a single wall.
    # Both survive the close-up even when the gameplay view loses them.
    report["plaza_upper_windows"] = check_lit_regions(args, "m607dll", "plaza_upper_windows", (
        (320, (563, 19, 624, 74)), (320, (704, 39, 787, 95)),
        (1790, (358, 0, 414, 38)), (1790, (480, 0, 533, 38)),
    ), lambda r, g, b: (r > 202) & (g > 190) & (g > b + 30) & (r > b + 50),
        400, preserve_color=True, MP6_TEST_MG_NIGHT="1")
    # This empty blue space bridges the open metal grate. Its face
    # must not inherit the stripes on the lower floor.
    report["garage_grate"] = check_lit_regions(args, "w02dll", "garage_grate", (
        (4880, (568, 275, 697, 360)),
    ), lambda r, g, b: (b > 150) & (b > r + 90) & (b > g + 60), 1850, preserve_color=True)
    # All four cursors pass over point values. A second dark cursor
    # across the white numerals makes the values hard to read.
    report["target_values"] = check_lit_regions(args, "m646dll", "target_values", (
        (610, (242, 286, 308, 334)), (610, (441, 283, 510, 333)),
        (778, (232, 265, 327, 329)), (778, (348, 314, 418, 335)),
        (420, (280, 188, 364, 238)), (778, (384, 220, 448, 277)),
    ), lambda r, g, b: (r > 239) & (g > 239) & (b > 239), 140, preserve_color=True)
    # Slot Trot's star lights and the two teams' segmented gauges sit
    # directly in the ride's shadow. Check the opening and a live spin.
    report["slot_stars"] = check_lit_regions(args, "m637dll", "slot_stars", (
        (60, (402, 108, 489, 150)), (610, (209, 156, 272, 187)),
        (610, (620, 162, 676, 184)), (2070, (389, 42, 502, 98)),
    ), lambda r, g, b: (r > 246) & (g > 185) & (r > b + 85), 400, preserve_color=True)
    report["slot_gauges"] = check_lit_regions(args, "m637dll", "slot_gauges", (
        (60, (328, 126, 389, 161)), (1030, (137, 166, 198, 203)), (1030, (688, 171, 744, 207)),
    ), lambda r, g, b: ((b < 110) & ((r > g + 50) | ((g > r + 20) & (g > b + 20)))) |
        ((g > 245) & (r > 218) & (g > r + 16) & (b > 193) & (b < 216)),
        500, preserve_color=True)
    # In Smashdance the glow from a scored panel reaches the underside
    # of the dress. Night has a separate, dimmer overhead light.
    report["panel_fill"] = check_lit_regions(args, "m601dll", "panel_fill", (
        (712, (615, 261, 640, 276)),
    ), lambda r, g, b: (r > g + 24) & (r > b - 8) & (r > 100), 240, tolerance=12)
    report["panel_fill_night"] = check_lit_regions(args, "m601dll", "panel_fill_night", (
        (712, (357, 233, 372, 247)),
    ), lambda r, g, b: (r > g + 24) & (r > b - 8) & (r > 100), 50,
        tolerance=59, MP6_TEST_MG_NIGHT="1")
    # The host is still above the shadow cutoff. The left barrel
    # should stay lit until he drops into the arena.
    report["tally_barrel"] = check_lit_regions(args, "m674dll", "tally_barrel", (
        (60, (88, 428, 156, 476)),
    ), lambda r, g, b: (r > 150) & (g > 100) & (r > b + 54), 1100,
        tolerance=18)
    # The mushrooms below the green must not cast long shadows up
    # the floodlit turf to the outside players.
    report["night_green"] = check_lit_regions(args, "m648dll", "night_green", (
        (1100, (205, 342, 255, 373)), (1030, (636, 328, 691, 380)),
    ), lambda r, g, b: (g > 60) & (g > b + 15) & (g > r - 10), 1450,
        tolerance=12, MP6_TEST_MG_NIGHT="1")
    # Both desks have shadows painted into the floor. A second cast
    # from the room light used to darken the tiles under their legs.
    report["stamp_floor"] = check_lit_regions(args, "m649dll", "stamp_floor", (
        (100, (167, 258, 188, 309)), (420, (68, 304, 89, 352)),
    ), lambda r, g, b: (r > g + 5) & (g > b - 8) & (r < 219), 650, preserve_color=True)
    # The scanner preview and the lights alongside each belt must
    # keep their colors. Exclude the raised monitor frames.
    report["belt_preview"] = check_lit_regions(args, "m622dll", "belt_preview", (
        (100, (313, 165, 501, 319)), (180, (186, 124, 254, 180)),
        (180, (188, 212, 230, 256)), (180, (177, 298, 220, 344)),
        (180, (164, 390, 210, 440)),
    ), lambda r, g, b: (g > r + 18) & (abs(r - b) < 10), 600, preserve_color=True, tolerance=3)
    # At tick 114 Luigi's green cap covers part of the first display.
    report["belt_edge"] = check_lit_regions(args, "m622dll", "belt_edge", (
        (114, (330, 230, 368, 249)),
    ), visible_scanner, 400, preserve_color=True, tolerance=0)
    report["belt_indicators"] = check_lit_regions(args, "m622dll", "belt_indicators", (
        (100, (555, 319, 580, 423)), (610, (275, 179, 289, 223)),
        (610, (267, 261, 281, 305)), (610, (258, 348, 274, 397)),
        (610, (249, 445, 265, 496)),
    ), lambda r, g, b: (np.maximum(np.maximum(r, g), b) > 190) & (r > 80) & (g > 80) & (b > 80),
        100, preserve_color=True)
    # Dark ’n Crispy lights a moving patch under each player. Independent
    # wall shadows used to cut across both of the lower circles.
    report["crispy_floor"] = check_lit_regions(args, "m673dll", "crispy_floor", (
        (260, (312, 351, 380, 374)), (260, (506, 352, 568, 373)),
        (420, (506, 352, 568, 373)), (900, (312, 351, 380, 374)),
    ), lambda r, g, b: (g >= 100) & (g >= r), 300)
    report["crispy_bulbs"] = check_lit_regions(args, "m673dll", "crispy_bulbs", (
        (200, (408, 406, 485, 497)), (200, (405, 0, 485, 67)),
        (200, (128, 176, 202, 267)), (200, (688, 176, 762, 267)),
    ), lambda r, g, b: (r > 230) & (g > 230) & (b > 200), 200)
    report["crispy_fire"] = check_lit_regions(args, "m673dll", "crispy_fire", (
        (755, (290, 118, 610, 284)),
    ), lambda r, g, b: (r > 209) & (r > g + 44) & (g > 78) & (b < 120), 6500)
    # The Pitifall room light is tangent to the winner's star. The
    # camera sees this patch in front of the feet after the text clears.
    report["podium_star"] = check_lit_regions(args, "m655dll", "podium_star", (
        (1840, (393, 383, 497, 395)),
    ), lambda r, g, b: (r > 160) & (g > 100), 1200)
    report["contact_brightened_pixels"] = check_contacts(args)
    report["tower_windows"] = check_tower_windows(args)
    # AO also relights the road on frames with no rock shadow. Keep
    # the original contact paint below both cars in that case.
    report["road_contacts"] = check_contacts(
        args, CAR_CONTACTS, "_road", traced_options={"MP6_SHADOW_SOFT": "1", "MP6_RT_AO": "1"},
    )
    for layout, scene in (("day", {}), ("night", {"MP6_TEST_MG_NIGHT": "1"})):
        report["bone_contacts_" + layout] = check_contacts(
            args, BONE_CONTACTS, "_bone_" + layout,
            traced_options={"MP6_SHADOW_SOFT": "1", "MP6_RT_AO": "1"}, **scene,
        )
    report["night_contact_brightened_pixels"] = check_contacts(args, (
        SLIDE_CONTACT,
        *NIGHT_BEACH,
        *RUNNER_CONTACTS,
        *CLEANER_CONTACTS,
        *PHOTO_CONTACTS,
        *BONE_CONTACTS,
    ), "_night", MP6_TEST_MG_NIGHT="1")
    (args.out / "report.json").write_text(json.dumps(report, indent=2))
    print("Cage warnings, lit regions, rope shadows, caster exclusions, controls and contacts passed.")


if __name__ == "__main__":
    main()
