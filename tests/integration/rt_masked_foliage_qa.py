"""Prove a real Towering Treetop cutout casts through its texture alpha.

The normal and forced-opaque captures highlight rays whose nearest blocker is
the named HSF object. Pixels highlighted in both show retained leaf shadows.
Pixels highlighted only with the opaque control show rays passing its holes.
The AO and direct modes compare the final game color with debug drawing off.
"""
import argparse
import csv
from dataclasses import dataclass
import hashlib
import json
import os
from pathlib import Path
import re
import struct
import subprocess
import sys
import zlib

import numpy as np
from PIL import Image, ImageDraw

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT))
from tests.integration.background_qa import background_process_flags, isolate_background
from tests.integration.render_frame_contact_sheet import frame
from tests.integration.twila_shadow_oracle import read_capture as read_geometry
from tests.integration.twila_shadow_qa import BOARD_REPLAY, FAIL_MARKERS, diagnostic_counts, stage_runtime
from tools.gc_tex_decode import decode
from tools.host_cpus import apply_cpu_exclusion

OVERLAY = "w01dll"
OBJECT_LEVER = "MP6_RT_MASK_QA_OBJECT"
OPAQUE_LEVER = "MP6_RT_MASKS_OPAQUE"
PROFILES = ("game", "cutout", "opaque-control")
AO_PROFILES = ("ao", "ao-opaque-control")
DIRECT_PROFILES = ("direct", "direct-opaque-control")
EFFECT_PROFILES = {"shadow": PROFILES, "ao": AO_PROFILES, "direct": DIRECT_PROFILES}


@dataclass(frozen=True)
class LeafAsset:
    entry: int
    bitmap: str
    size: tuple[int, int]
    format: str
    triangle_uv: tuple[tuple[float, float], ...]
    hole_weights: tuple[int, int, int]
    solid_weights: tuple[int, int, int]


# Weights are integer sixteenths in the renderer's emitted triangle order.
LEAF_ASSETS = {
    "a_ff6": LeafAsset(6, "s3b01_t219", (16, 16), "CMPR", ((1, 0), (1, 1), (0, 1)),
                       (1, 1, 14), (3, 3, 10)),
    "clover_ee3": LeafAsset(6, "s3b01_t218", (32, 32), "CMPR", ((0, 1), (0, 0), (1, 0)),
                             (1, 1, 14), (2, 6, 8)),
    "ha10": LeafAsset(4, "leaf", (64, 128), "RGB5A3", ((1, 1), (1, 0.8671875), (0.515625, 0.8671875)),
                       (1, 4, 11), (1, 11, 4)),
}


def verify_leaf_asset(disc_root, asset):
    """Decode original texture alpha and verify two points on one emitted triangle."""
    archive = (disc_root / "files/data/w01.bin").read_bytes()
    start, end = struct.unpack_from(">II", archive, 4 + 4 * asset.entry)
    # The W01 archive entry has a 16-byte prefix before its zlib HSF payload.
    hsf = zlib.decompress(archive[start + 16:end])
    if not hsf.startswith(b"HSFV037\0"):
        raise ValueError(f"W01 entry {asset.entry} is not the expected HSF model")
    bitmap_table, bitmap_count = struct.unpack_from(">II", hsf, 8 + 8 * 9)
    string_table, string_size = struct.unpack_from(">II", hsf, 8 + 8 * 20)
    strings = hsf[string_table:string_table + string_size]
    bitmap_name = asset.bitmap.encode("ascii") + b"\0"
    for i in range(bitmap_count):
        at = bitmap_table + 32 * i
        name_at = struct.unpack_from(">I", hsf, at)[0]
        if strings[name_at:name_at + len(bitmap_name)] == bitmap_name:
            break
    else:
        raise ValueError(f"W01 entry {asset.entry} has no {asset.bitmap} bitmap")
    width, height = struct.unpack_from(">HH", hsf, at + 10)
    hsf_fmt, gx_fmt = (7, 14) if asset.format == "CMPR" else (5, 5)
    if (width, height) != asset.size or hsf[at + 8] != hsf_fmt:
        raise ValueError(f"unexpected dimensions or format for W01 {asset.bitmap}")
    data_at = bitmap_table + 32 * bitmap_count + struct.unpack_from(">I", hsf, at + 28)[0]
    mip_size = width * height // 2 if asset.format == "CMPR" else 2 * width * height
    rgba = decode(hsf[data_at:data_at + mip_size], width, height, gx_fmt)
    alpha = np.frombuffer(rgba, dtype=np.uint8).reshape(height, width, 4)[:, :, 3]
    uv_triangle = np.asarray(asset.triangle_uv)
    probes = {}
    for name, weights, expected in (("hole", asset.hole_weights, 0), ("solid", asset.solid_weights, 255)):
        u, v = np.asarray(weights) @ uv_triangle / 16
        x, y = int(u * width), int(v * height)
        columns = np.clip(np.arange(x - 1, x + 2), 0, width - 1)
        rows = np.clip(np.arange(y - 1, y + 2), 0, height - 1)
        if not np.all(alpha[np.ix_(rows, columns)] == expected):
            raise ValueError(f"W01 leaf probe {name} does not match authored alpha")
        probes[name] = {"uv": [u, v], "texel": [x, y], "alpha": expected}
    return {"archive": "w01.bin", "entry": asset.entry, "bitmap": asset.bitmap, "format": asset.format,
            "size": [width, height], "cutoff": 128, "alpha_sha256": hashlib.sha256(alpha.tobytes()).hexdigest(),
            "triangle_uv": asset.triangle_uv, "probes": probes}


def verify_runtime_atlas(directory, start, name, source):
    tick, camera, geometry, _ = read_geometry(directory / "geometry.txt")
    mask_data = bytearray()
    masks = {}
    matches = []
    with (directory / "opacity.txt").open(encoding="utf-8") as stream:
        if stream.readline().split() != ["TICK", str(tick), "CAMERA", str(camera)]:
            raise ValueError("opacity atlas and geometry disagree on tick or camera")
        kind, expected_masks, expected_size = stream.readline().split()
        if kind != "ATLAS":
            raise ValueError("missing opacity atlas header")
        for line in stream:
            tag, index, *fields = line.split()
            index = int(index)
            if tag == "MASK":
                masks[index] = tuple(map(int, fields))
            elif tag == "DATA":
                if index != len(mask_data):
                    raise ValueError("non-contiguous opacity atlas data")
                mask_data.extend(bytes.fromhex(fields[0]))
            elif tag == "TRI" and geometry.names[index] == name:
                mask, *uv = fields
                matches.append((index, int(mask), np.asarray(uv, dtype=float).reshape(3, 2)))
    if len(masks) != int(expected_masks) or len(mask_data) != int(expected_size):
        raise ValueError("incomplete runtime opacity atlas")
    for index, mask, uv in matches:
        offset, width, height, wrap_s, wrap_t, filt, comp0, ref0, op, comp1, ref1 = masks[mask]
        if (width, height) != tuple(source["size"]) or not np.allclose(uv, source["triangle_uv"], rtol=0, atol=1e-6):
            continue
        digest = hashlib.sha256(mask_data[offset:offset + width * height]).hexdigest()
        # GX hard-cutout compares GEQUAL twice with OR.
        cutoff = source["cutoff"]
        if digest == source["alpha_sha256"] and (comp0, ref0, op, comp1, ref1) == (6, cutoff, 1, 6, cutoff):
            return {"pose": tick - start, "camera": camera, "triangle": index, "mask": mask,
                    "masked_triangles_on_object": len(matches), "alpha_sha256": digest,
                    "triangle_uv": uv.tolist(), "wrap": [wrap_s, wrap_t], "filter": filt}
    raise ValueError(f"runtime atlas has no matching source alpha, UV and cutoff for {name} at tick {tick}")


def capture(exe, args, profile):
    directory = args.out / profile
    directory.mkdir()
    prefs = directory / "prefs"
    prefs.mkdir()
    ambient = profile in AO_PROFILES
    focused = profile in ("cutout", "opaque-control")
    forced = profile.endswith("opaque-control")
    env = {key: value for key, value in os.environ.items() if not key.startswith("MP6_")}
    isolate_background(env, exe)
    env.update(
        MP6_QA_USER_PATH=str(prefs),
        MP6_GPU_CACHE_PATH=str(args.out / "cache"),
        MP6_LAUNCHER="0",
        MP6_BOOT_TO="mdsel",
        MP6_TEST_LOAD_DLL=OVERLAY,
        MP6_TEST_LOAD_DLL_HOLD="1",
        MP6_TEST_BOARD_HUMAN="1",
        MP6_TEST_FRAND_SEED="1",
        MP6_WINDOW_SIZE=f"{args.width}x{args.height}",
        MP6_TICK_HZ="120",
        MP6_VSYNC="0",
        MP6_UNLOCKED_FPS="0",
        MP6_ENH_WIDESCREEN="0",
        MP6_ENH_AA="0",
        MP6_ENH_AMBIENT_OCCLUSION="0",
        MP6_PER_PIXEL_LIGHTING="1",
        MP6_RT_SHADOWS=str(int(not ambient)),
        MP6_RT_AO=str(int(ambient)),
        MP6_RT_DIAG="1",
        MP6_RT_DEBUG=str(int(focused)),
        MP6_FRAME_DUMP=str(directory / "frames"),
        MP6_FRAME_DUMP_TRIGGER=f"ovl.start={OVERLAY}",
        MP6_FRAME_DUMP_TICKS=",".join(map(str, args.ticks)),
    )
    if focused or forced:
        env[OBJECT_LEVER] = args.object
    if forced:
        env[OPAQUE_LEVER] = "1"
    if profile == "cutout" and args.object in LEAF_ASSETS:
        env.update(MP6_RT_DUMP_GEOMETRY=str(directory / "geometry.txt"),
                   MP6_RT_DUMP_MASKS=str(directory / "opacity.txt"), MP6_RT_DUMP_OVERLAY=OVERLAY)
    if profile == "direct" and args.geometry_tick is not None:
        env.update(MP6_RT_DUMP_GEOMETRY=str(directory / "geometry.txt"), MP6_RT_DUMP_OVERLAY=OVERLAY,
                   MP6_RT_DUMP_TICK=str(args.geometry_tick))

    log_path = directory / "game.log"
    print(f"Capturing {profile} in {directory}", flush=True)
    budget = 2190 + max(args.ticks)
    with log_path.open("wb") as log:
        subprocess.run([str(exe), str(budget), "--input-script", BOARD_REPLAY],
                       cwd=directory, env=env, stdout=log, stderr=subprocess.STDOUT,
                       creationflags=background_process_flags(), timeout=180, check=True)

    log = log_path.read_text(encoding="utf-8", errors="replace")
    if "[BACKGROUND-QA] verified hidden=1 input-subsystems=0" not in log or "API: D3D12" not in log:
        raise ValueError(f"missing isolated D3D12 runtime in {log_path}")
    errors = [line for line in log.splitlines() if any(marker in line for marker in FAIL_MARKERS)]
    if errors:
        raise ValueError(f"runtime errors in {log_path}\n" + "\n".join(errors))
    counts = diagnostic_counts(log, "MP6-RT")
    if (bool(counts.get("shadows_composited")) == ambient or bool(counts.get("ao_composited")) != ambient or
            counts.get("unavailable") or
            bool(counts.get("alpha_opaque_controls")) != forced or
            (not forced and not counts.get("alpha_masked_dispatches"))):
        raise ValueError(f"unexpected ray tracing diagnostics in {log_path}: {counts}")
    entry = re.search(rf"^\[EVENT\] ovl.start={OVERLAY} .*?tick=(\d+)\b", log, re.MULTILINE)
    if entry is None:
        raise ValueError(f"Towering Treetop was not entered in {log_path}")
    start = int(entry[1])
    with (directory / "frames/index.csv").open(newline="", encoding="utf-8") as stream:
        rows = list(csv.DictReader(stream))
    if [int(row["tick"]) - start for row in rows] != args.ticks:
        raise ValueError(f"capture missed requested board poses in {directory}")
    for pose, row in zip(args.ticks, rows):
        tick, rgb = frame(directory / "frames" / f"f{int(row['seq']):06}.mfd")
        if tick != pose + start or row["replay"] != "0" or rgb.shape[:2] != (args.height, args.width):
            raise ValueError(f"wrong frame tick, dimensions or replay flag at {directory}/{pose}")
        Image.fromarray(rgb).save(directory / f"{pose}.png")
    return {"overlay_tick": start, "rt": counts}


def focus_pixels(rgb):
    # The point-sampled debug composite writes exact magenta to the EFB.
    return np.all(rgb == (255, 0, 255), axis=2)


def compare(game, cutout, opaque):
    ordinary_magenta = focus_pixels(game)
    cutout_hits = focus_pixels(cutout) & ~ordinary_magenta
    opaque_hits = focus_pixels(opaque) & ~ordinary_magenta
    kept = opaque_hits & cutout_hits
    passed = opaque_hits & ~cutout_hits
    unexpected = cutout_hits & ~opaque_hits
    # Both diagnostic renders share the same raster scene. Any differences
    # outside tagged hits would undermine the paired-pixel comparison.
    backdrop_changes = np.any(cutout != opaque, axis=2) & ~(cutout_hits | opaque_hits)
    result = {"solid_leaf_hits": int(kept.sum()), "rays_through_holes": int(passed.sum()),
              "cutout_only_hits": int(unexpected.sum()), "backdrop_changes": int(backdrop_changes.sum())}
    result["passed"] = (result["solid_leaf_hits"] >= 4 and result["rays_through_holes"] >= 4 and
                        not result["cutout_only_hits"] and not result["backdrop_changes"])
    return result, kept, passed


def compare_production(cutout, opaque):
    # A closer occluder reduces the available light in the ordinary game
    # compositor. Verify that other parts of the frame match as well.
    delta = cutout.astype(np.int16) - opaque
    benefit = (delta.max(axis=2) >= 3) & (delta.min(axis=2) >= -1)
    regression = (delta.min(axis=2) <= -3) & ~benefit
    changed = np.any(delta != 0, axis=2)
    result = {"visible_pixels_relieved": int(benefit.sum()), "unexpected_darkened_pixels": int(regression.sum()),
              "unchanged_pixels": int((~changed).sum()), "peak_rgb_step": int(delta.max())}
    result["passed"] = (result["visible_pixels_relieved"] >= 4 and not result["unexpected_darkened_pixels"] and
                        result["unchanged_pixels"] >= 0.99 * changed.size)
    return result, benefit, delta


def proof_sheet(path, images, active, pose, name, labels):
    y, x = np.where(active)
    x0, y0 = max(0, int(x.min()) - 12), max(0, int(y.min()) - 12)
    x1, y1 = min(active.shape[1], int(x.max()) + 13), min(active.shape[0], int(y.max()) + 13)
    bounds = (x0, y0, x1, y1)
    crops = [Image.fromarray(rgb).crop(bounds) for rgb in images]
    scale = max(1, min(3, 620 // max(crops[0].size)))
    width = max(272, crops[0].width * scale)
    height = crops[0].height * scale
    sheet = Image.new("RGB", (2 * width + 36, 2 * height + 112), "#1b2128")
    draw = ImageDraw.Draw(sheet)
    draw.text((12, 12), f"Towering Treetop / {name} / board tick +{pose}", fill="white")
    for i, (label, crop) in enumerate(zip(labels, crops)):
        left, top = 12 + i % 2 * (width + 12), 38 + i // 2 * (height + 34)
        draw.text((left, top), label, fill="white")
        sheet.paste(crop.resize((crop.width * scale, height), Image.Resampling.NEAREST), (left, top + 20))
    sheet.save(path)
    return list(bounds)


def compare_poses(args, profiles, report):
    best = None
    for pose in args.ticks:
        images = [np.asarray(Image.open(args.out / profile / f"{pose}.png").convert("RGB"))
                  for profile in profiles]
        if args.effect != "shadow":
            result, active, delta = compare_production(*images)
            score = result["visible_pixels_relieved"]
            marked = images[0].copy()
            marked[active] = (78, 225, 255)
            amplified = np.clip(delta * 12, 0, 255).astype(np.uint8)
            panels = (*images, marked, amplified)
            effect_label = "Ray-traced AO" if args.effect == "ao" else "Ray-traced lighting"
            labels = (f"{effect_label} with cutout", f"{effect_label} with solid control",
                      "Cyan marks pixels restored by alpha", "RGB difference amplified 12x")
        else:
            result, kept, passed = compare(*images)
            active = kept | passed
            score = min(result["solid_leaf_hits"], result["rays_through_holes"])
            marked = images[0].copy()
            marked[kept] = (255, 0, 255)
            marked[passed] = (78, 225, 255)
            panels = (*images, marked)
            labels = ("Game view", "Masked caster hits", "Forced-opaque caster hits",
                      "Magenta blocks / Cyan passes")
        report["poses"][pose] = result
        if result["passed"] and (best is None or score > best[0]):
            best = (score, pose, panels, active, labels)
    report["passed"] = best is not None
    if best is not None:
        _, pose, panels, active, labels = best
        crop = proof_sheet(args.out / "proof.png", panels, active, pose, args.object, labels)
        report["proof"] = {"pose": pose, "crop": crop,
                           "full_frames": {profile: f"{profile}/{pose}.png" for profile in profiles}}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--exe", type=Path, required=True)
    parser.add_argument("--out", type=Path, required=True, help="new folder for isolated profiles and proof")
    parser.add_argument("--object", default="a_ff6", help="exact HSF object name of the masked caster (default a_ff6)")
    parser.add_argument("--effect", choices=EFFECT_PROFILES, default="shadow",
                        help="focused shadow rays, production ambient occlusion, or production direct lighting")
    parser.add_argument("--disc-root", type=Path, default=ROOT / "build/disc-cache/orig/GP6E01",
                        help="extracted USA disc tree for independent texture verification")
    parser.add_argument("--ticks", type=int, nargs="+", default=[100, 180, 340],
                        help="ascending board overlay-relative game ticks")
    parser.add_argument("--size", type=int, nargs=2, default=(960, 720), metavar=("WIDTH", "HEIGHT"))
    parser.add_argument("--geometry-tick", type=int, help="absolute game tick for a production direct scene dump")
    args = parser.parse_args()
    args.width, args.height = args.size
    if min(args.size) <= 0 or len(args.ticks) > 512 or min(args.ticks) < 1 or args.ticks != sorted(set(args.ticks)):
        parser.error("give positive dimensions and 1 to 512 unique, ascending board ticks")
    if args.geometry_tick is not None and (args.effect != "direct" or args.geometry_tick < 1):
        parser.error("a positive geometry tick requires --effect direct")
    args.out, args.disc_root = args.out.resolve(), args.disc_root.resolve()
    apply_cpu_exclusion()
    args.out.mkdir(parents=True)
    levers = [OBJECT_LEVER, OPAQUE_LEVER]
    if args.effect == "shadow" and args.object in LEAF_ASSETS:
        levers.append("MP6_RT_DUMP_MASKS")
    exe, exe_digest = stage_runtime(args.exe.resolve(), args.out, levers)
    helper_digest = hashlib.sha256(exe.with_name("mp6_rt.dll").read_bytes()).hexdigest()
    (args.out / "cache").mkdir()
    report = {"object": args.object, "effect": args.effect, "size": args.size, "executable_sha256": exe_digest,
              "helper_sha256": helper_digest, "profiles": {}, "poses": {}}
    if args.object in LEAF_ASSETS:
        report["source_texture"] = verify_leaf_asset(args.disc_root, LEAF_ASSETS[args.object])
    result_path = args.out / "capture.json"
    profiles = EFFECT_PROFILES[args.effect]
    for profile in profiles:
        report["profiles"][profile] = capture(exe, args, profile)
        result_path.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    if args.effect == "shadow" and "source_texture" in report:
        report["runtime_texture"] = verify_runtime_atlas(args.out / "cutout", report["profiles"]["cutout"]["overlay_tick"],
                                                         args.object, report["source_texture"])
    compare_poses(args, profiles, report)
    result_path.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print(f"{'Passed' if report['passed'] else 'Failed'} masked foliage check. {result_path}")
    return 0 if report["passed"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
