"""Verify GI, authored clues and the raster fallback in an isolated Windows build.

Use --exe, --disc-root and a new --out directory. The fixed game seed and
camera size come from rt_shadow_cues. The output includes per-tick captures.
"""
import argparse
import json
from pathlib import Path
import sys

import numpy as np

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT))
from tests.integration.rt_shadow_cues import BONE_CONTACTS, CAGES, capture, check_cages
from tests.integration.twila_shadow_qa import diagnostic_counts, stage_runtime
from tools.host_cpus import apply_cpu_exclusion


def render(args, overlay, name, ticks, enabled, **options):
    images = capture(args, overlay, name, ticks, MP6_RT_GI=str(int(enabled)), **options)
    log = (args.out / name / "game.log").read_text(errors="replace")
    counts = diagnostic_counts(log, "MP6-RT")
    expected = enabled and options.get("MP6_RT_SHADOWS", "1") == "1"
    if bool(counts.get("gi_dispatches")) != expected:
        raise ValueError(f"Unexpected GI dispatches in {name}: {counts}")
    return images


def check_windows(args):
    # Follow both upper windows from the establishing shot to the play camera.
    windows = {320: ((563, 19, 624, 74), (704, 39, 787, 95)),
               1790: ((358, 0, 414, 38), (480, 0, 533, 38))}
    off, on = (render(args, "m607dll", f"night_{gi}", sorted(windows), gi,
                      MP6_TEST_MG_NIGHT="1") for gi in (0, 1))
    physical = render(args, "m607dll", "night_pbr", sorted(windows), True,
                      MP6_RT_PBR="1", MP6_TEST_MG_NIGHT="1")
    report = {}
    for tick, rects in windows.items():
        changed = int(np.any(on[tick] != off[tick], axis=2).sum())
        if changed < 1000:
            raise ValueError(f"No significant bounce at tick {tick}")
        counts = []
        for x0, y0, x1, y1 in rects:
            region = np.s_[y0:y1, x0:x1]
            r, g, b = np.moveaxis(off[tick][region].astype(int), 2, 0)
            glow = (r > 202) & (g > 190) & (g > b + 30) & (r > b + 50)
            if glow.sum() < 100 or any(np.any(frame[tick][region][glow] != off[tick][region][glow])
                                       for frame in (on, physical)):
                raise ValueError(f"Missing or altered window at tick {tick}, x={x0}")
            counts.append(int(glow.sum()))
        report[tick] = {"unchanged_window_pixels": counts, "scene_pixels_changed": changed}
    return report


def check_bone_contacts(args, time, rt, scene):
    # Keep the stock comparison on every pixel in the ordinary GI run.
    # The frame also contains the tip of a completely black Chomp at the
    # right edge. Score the same visible ground in both lighting modes.
    ticks = sorted({tick for _, _, poses, _, _ in BONE_CONTACTS for tick in poses})
    stock = render(args, "m650dll", f"bone_{time}_stock", ticks, False, MP6_RT_SHADOWS="0", **scene)
    lit, physical = (render(args, "m650dll", f"bone_{time}_{flag}", ticks, True,
                            MP6_RT_PBR=str(flag), **rt, **scene) for flag in (0, 1))
    report = dict(contacts={}, pbr_contacts={}, foreground_pixels={})
    for _, name, poses, (x0, y0, x1, y1), limit in BONE_CONTACTS:
        report["contacts"][name] = {}
        report["pbr_contacts"][name] = {}
        for tick in poses:
            region = np.s_[y0:y1, x0:x1]
            ref, gi, pbr = (frames[tick][region].astype(int) for frames in (stock, lit, physical))
            if min(ref.std(), gi.std(), pbr.std()) < 4:
                raise ValueError(f"Empty bone reference or contact at tick {tick}")
            foreground = (ref.max(axis=2) == 0) & (gi.max(axis=2) == 0)
            y, x = np.where(foreground)
            if len(x) > {772: 25, 775: 10}.get(tick, 0) or np.any(x + x0 < 585) or np.any(y + y0 < 195):
                raise ValueError(f"Unexpected foreground in the bone contact at tick {tick}")
            report["foreground_pixels"][tick] = len(x)
            for key, actual in (("contacts", gi), ("pbr_contacts", pbr)):
                brighter = (actual - ref).mean(axis=2) > 12
                if key == "pbr_contacts":
                    brighter &= ~foreground
                count = int(brighter.sum())
                if count > limit:
                    raise ValueError(f"Missing {name} in {key} at tick {tick}, {count} bright pixels")
                report[key][name][tick] = count
    return report


def check_riders(args):
    # Throw Me a Bone pairs half-strength daytime lighting with a 2x GX
    # color combiner. A missing stage darkens all four players even without
    # GI. At night the stage must remain off. Use the same pose in each view.
    boxes = {"Mario": (215, 95, 248, 164), "Luigi": (636, 105, 655, 135),
             "Peach": (213, 318, 249, 354), "Yoshi": (658, 318, 684, 374)}
    report = {}
    for time, scene in (("day", {}), ("night", {"MP6_TEST_MG_NIGHT": "1"})):
        common = dict(MP6_ENH_AA="1", MP6_ENH_BLOOM="1", MP6_ANISOTROPY="4", MP6_ENH_SHADOW_QUALITY="8", **scene)
        rt = dict(MP6_SHADOW_SOFT="1", MP6_RT_AO="1")
        stock = render(args, "m650dll", f"riders_{time}_stock", [815], False, MP6_RT_SHADOWS="0",
                       MP6_PER_PIXEL_LIGHTING="0", **common)[815]
        off, on = (render(args, "m650dll", f"riders_{time}_{gi}", [815], gi, **rt, **common)[815]
                   for gi in (0, 1))
        physical = render(args, "m650dll", f"riders_{time}_pbr", [815], True,
                          MP6_RT_PBR="1", **rt, **common)[815]
        levels = {}
        for player, (x0, y0, x1, y1) in boxes.items():
            ref, direct, bounced = (float(frame[y0:y1, x0:x1].mean()) for frame in (stock, off, on))
            if ref < 30 or abs(direct - ref) > 0.16 * ref or not direct - 1 <= bounced <= 1.3 * ref:
                raise ValueError(f"{player} lighting in {time} scene: {ref}, {direct}, {bounced}")
            pbr = float(physical[y0:y1, x0:x1].mean())
            if abs(pbr - ref) > 0.3 * ref:
                raise ValueError(f"{player} brightness with PBR in {time} scene: {ref}, {pbr}")
            levels[player] = dict(original=ref, rt=direct, rt_gi=bounced, pbr=pbr)
        for rect in (np.s_[0:25, 0:240], np.s_[198:246, 185:290], np.s_[215:242, 100:144]):
            if np.any(on[rect] != off[rect]):
                raise ValueError(f"GI reached the sky, Chomp highlight or painted sand in the {time} scene")
        for rect in (np.s_[0:25, 0:240], np.s_[215:242, 100:144]):
            if np.any(physical[rect] != on[rect]):
                raise ValueError(f"PBR affected the sky or painted sand in the {time} scene")
        if time == "day":
            finish = physical[198:246, 185:290].mean(axis=2)
            if (finish > 200).sum() < 20 or np.median(finish[:, :20]) < 8:
                raise ValueError("Missing Chomp highlight or dark reflection")
        report[time] = dict(players=levels, **check_bone_contacts(args, time, rt, scene))
    return report


def check_balls(args):
    # A rough dielectric, exposed rail and the blue ball are separate
    # finishes. The padded purple edges share the rail's bitmap.
    rt = dict(MP6_SHADOW_SOFT="1", MP6_RT_AO="1", MP6_ENH_AA="1", MP6_ANISOTROPY="4",
              MP6_ENH_BLOOM="1", MP6_ENH_SHADOW_QUALITY="8")
    before, after = (render(args, "m627dll", f"ball_pbr_{mode}", [815], True,
                            MP6_RT_PBR=str(mode), **rt)[815] for mode in (0, 1))
    delta = np.abs(after.astype(int) - before).max(axis=2)
    colored = int((delta[135:195, 671:739] > 8).sum())
    cushion = after[143:209, 792:840].mean(axis=(0, 1))
    if colored < 1000 or not (cushion[2] > cushion[0] > cushion[1] > 100):
        raise ValueError(f"Missing glossy ball or damaged purple padding: {colored}, {cushion}")
    # PBR cannot opt a highlight into the private albedo pass while GI is
    # suspended. This exercises the geometry classification and the shader.
    # Use hard shadows and single-sample rendering for exact comparison.
    # Repeated soft MSAA captures vary by one code value at rail edges.
    images = [render(args, "m627dll", f"ball_no_gi_{mode}", [815], False,
                     MP6_RT_PBR=str(mode), MP6_ANISOTROPY="4", MP6_ENH_SHADOW_QUALITY="8")[815]
              for mode in (0, 1)]
    if not np.array_equal(*images):
        raise ValueError("PBR preference affected a scene with GI disabled")
    return dict(blue_pixels_changed=colored, padding_mean_rgb=cushion.tolist(), gi_off_identical=True)


def check_whirlpool(args):
    # The old daylight workaround kept every surface in the baked pass,
    # including the ship and swimmers. Both should now receive bounce.
    ticks = [60, 260, 420, 1100, 1790]
    off, on = (render(args, "m619dll", f"whirlpool_{gi}", ticks, gi, MP6_ENH_AA="1", MP6_ENH_BLOOM="1",
                      MP6_SHADOW_SOFT="1", MP6_RT_AO="1", MP6_ANISOTROPY="4", MP6_ENH_SHADOW_QUALITY="8")
               for gi in (0, 1))
    for tick, rect in ((60, np.s_[:80, :370]), (260, np.s_[136:226, 512:682]), (1790, np.s_[199:255, 612:653])):
        if np.any(np.abs(on[tick][rect].astype(int) - off[tick][rect]) > 2):
            raise ValueError(f"GI changed the sky, whirlpool or tentacle tip at tick {tick}")
    report = {}
    for name, tick, rect in (("hull", 60, np.s_[257:313, 245:603]),
                             ("left_players", 60, np.s_[185:243, 379:445]),
                             ("right_players", 60, np.s_[185:243, 485:563]),
                             ("swimming", 420, np.s_[:, :]), ("late", 1790, np.s_[:, :])):
        delta = on[tick][rect].astype(int) - off[tick][rect]
        report[name] = int(np.any(delta > 8, axis=2).sum())
        if report[name] < 100:
            raise ValueError(f"Missing daytime diffuse bounce on {name} at tick {tick}")
    return report


def check_court(args):
    # Dunk Bros. starts with a single overhead light. Reading the original
    # big-endian position as a native float loses both it and the bounce.
    ticks = [420, 815, 1560]
    off, on = (render(args, "m699dll", f"court_{gi}", ticks, gi, MP6_ENH_AA="1",
                      MP6_SHADOW_SOFT="1", MP6_RT_AO="1") for gi in (0, 1))
    report = {}
    for tick in ticks:
        delta = on[tick].astype(int) - off[tick]
        if np.any(delta[:85]):
            raise ValueError(f"GI reached the Dunk Bros. scoreboard at tick {tick}")
        report[tick] = int(np.any(delta[280:412] > 8, axis=2).sum())
        if report[tick] < 1000:
            raise ValueError(f"Missing court bounce at tick {tick}")
    return report


def check_silhouette(args):
    # Enter the seeded shadow question via the quiz selector. Loading the
    # question overlay directly skips the setup that chooses its content.
    script = ("timeout:90000;waitev:ovl.start/micquizseldll;wait:35;"
              + "stick:down;wait:6;" * 4 + "press:r;wait:4;" * 2
              + "press:a;waitev:ovl.start/micquizishidll;wait:20000")
    ticks = [80, 130, 170, 200, 250, 300, 350, 400, 460, 530,
             630, 768, 900, 1060, 1220, 1500, 1730, 1860, 2000, 2200]
    off, on = (render(args, "micquizishidll", f"quiz_{gi}", ticks, gi,
                      MP6_TEST_LOAD_DLL="micquizseldll", input_script=script) for gi in (0, 1))
    physical = render(args, "micquizishidll", "quiz_pbr", ticks, True, MP6_RT_PBR="1",
                      MP6_TEST_LOAD_DLL="micquizseldll", input_script=script)
    aperture = np.s_[132:309, 360:530]
    counts = {}
    for tick in ticks:
        before = off[tick][aperture]
        counts[tick] = int((before.max(axis=2) < 8).sum())
        if tick >= 300 and counts[tick] < 1500:
            raise ValueError(f"Missing reference silhouette at tick {tick}")
        if any(np.any(before != frame[tick][aperture]) for frame in (on, physical)):
            raise ValueError(f"GI changed the quiz aperture at tick {tick}")
    return counts


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--exe", type=Path, required=True)
    parser.add_argument("--disc-root", type=Path, default=ROOT / "build/disc-cache/orig/GP6E01")
    parser.add_argument("--out", type=Path, required=True)
    args = parser.parse_args()
    apply_cpu_exclusion()
    args.disc_root = args.disc_root.resolve()
    args.out = args.out.resolve()
    args.out.mkdir(parents=True)
    (args.out / "cache").mkdir()
    args.exe, digest = stage_runtime(args.exe.resolve(), args.out, ("MP6_RT_GI", "MP6_RT_PBR", "MP6_RT_SHADOW_QA_OMIT"))
    report = {"executable_sha256": digest}
    off, on = (render(args, "m620dll", f"raster_{gi}", [647], gi, MP6_RT_SHADOWS="0", MP6_RT_PBR=str(gi))
               for gi in (0, 1))
    if np.any(off[647] != on[647]):
        raise ValueError("GI preference affected the raster fallback")
    report["raster_unchanged"] = True
    report["balls"] = check_balls(args)
    report["riders"] = check_riders(args)
    report["whirlpool_brightened_pixels"] = check_whirlpool(args)
    report["night"] = check_windows(args)
    report["court_brightened_pixels"] = check_court(args)
    report["silhouette_pixels"] = check_silhouette(args)
    for soft, label in enumerate(("sharp", "soft")):
        control = render(args, "m620dll", label + "_no_projection", CAGES, True,
                         MP6_SHADOW_SOFT=str(soft), MP6_RT_SHADOW_QA_OMIT="1")
        images = render(args, "m620dll", label, CAGES, True, MP6_SHADOW_SOFT=str(soft))
        report[label] = check_cages(control, images)
        pbr = dict(MP6_RT_PBR="1", MP6_SHADOW_SOFT=str(soft))
        control = render(args, "m620dll", label + "_pbr_no_projection", CAGES, True,
                         MP6_RT_SHADOW_QA_OMIT="1", **pbr)
        images = render(args, "m620dll", label + "_pbr", CAGES, True, **pbr)
        report[label + "_pbr"] = check_cages(control, images)
    (args.out / "report.json").write_text(json.dumps(report, indent=2) + "\n")
    print("GI and PBR checks passed for raster fallback, balls, rider lighting, bone contacts, whirlpool, "
          "windows, court, quiz and cages")


if __name__ == "__main__":
    main()
