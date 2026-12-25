"""One widescreen-scenery iteration for one scene: build, capture, review, flag.

    python tools/ws_iter.py m648dll [--at TICK ...] [--sizes 853x480 1120x480]
                            [--night] [--count 36] [--save-baseline] [--env K=V]

1. Rebuilds the widescreen QA executable only when a source changed since the
   last build this tool made (tests/integration/build_widescreen_qa.py --fast),
   and says how long it took.
2. Captures the wide sizes and 640x480 in parallel, all players CPU with the
   random streams pinned, at the given scene ticks (counted from the scene's
   start) or at --count ticks spread over the whole game, opening and results
   included. The first run of a scene measures how long it lasts.
3. Writes, per tick, the left and right margins of every wide size side by
   side at full resolution (everything outside the centred 4:3 area plus a
   little of it), and sheets of six ticks per size.
4. Flags suspect margins: black voids, flat single-colour patches beside
   textured 4:3 content of the same colour, and hard vertical seams on the
   4:3 boundary. Worst first; read the strips anyway.
5. Compares the 640x480 frames with a baseline saved by --save-baseline
   (run that once on the unmodified tree): identical/differs per tick.

Output: build/widescreen-qa/ws_iter/<scene>[-night]/<time>/ (report.txt,
margins/, sheets/, frames/). Needs the env of a normal QA build
(MP6_DECOMP_DIR, MP6_DISC_ROOT).
"""
import argparse
from datetime import datetime
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import time

import numpy as np
from PIL import Image, ImageDraw

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT))
sys.path.insert(0, str(ROOT / 'tools'))
import host_cpus  # noqa: E402
from tests.integration.render_frame_contact_sheet import frame  # noqa: E402

QA = ROOT / 'build' / 'widescreen-qa'
WORK = QA / 'ws_iter'
NATIVE = '640x480'
SEED = '7'
OVERLAP = 24     # pixels of the 4:3 area shown beside each margin
BLOCK = 8
BUILD_INPUTS = ('src', 'include', 'compat', 'tools/build.py', 'tools/apply_patches.py',
                'tests/integration/build_widescreen_qa.py')


# ---------------------------------------------------------------- build
def source_fingerprint():
    """Size and timestamps of every build input; cheap, and any edit moves it."""
    rows = [os.environ.get('MP6_DECOMP_DIR', '')]
    for item in BUILD_INPUTS:
        path = ROOT / item
        walk = os.walk(path) if path.is_dir() else [(str(path.parent), [], [path.name])]
        for current, dirnames, filenames in walk:
            dirnames.sort()
            for name in sorted(filenames):
                info = os.stat(os.path.join(current, name))
                rows.append(f'{current}/{name}:{info.st_size}:{info.st_mtime_ns}')
    ready = QA / 'ready.json'
    rows.append(ready.read_text() if ready.is_file() else 'no exe')
    return '\n'.join(rows)


def build(force):
    stamp = WORK / 'build-inputs.txt'
    before = source_fingerprint()
    if not force and stamp.is_file() and stamp.read_text() == before:
        print('build: sources unchanged, QA executable reused (0 s)')
        return True
    started = time.monotonic()
    proc = subprocess.run([sys.executable, '-m', 'tests.integration.build_widescreen_qa', '--fast',
                           '-j', str(host_cpus.allowed_cpu_count())],
                          cwd=ROOT, capture_output=True, text=True, errors='replace')
    took = time.monotonic() - started
    compiled = re.search(r'Compiled: \d+ .*', proc.stdout)
    if proc.returncode:
        print(proc.stdout[-6000:], proc.stderr[-3000:])
        print(f'build: FAILED after {took:.0f} s')
        return False
    print(f'build: {took:.0f} s ({compiled[0] if compiled else "?"})')
    stamp.write_text(source_fingerprint())
    return True


# ---------------------------------------------------------------- capture
def run_sizes(scene, sizes, ticks, night, extra_env, timeout=300):
    """One isolated QA process per size, all at once; {size: frames dir}."""
    procs = {}
    for size in sizes:
        command = [sys.executable, '-m', 'tests.integration.run_widescreen_scenes', '--scenes', scene,
                   '--sizes', size, '--all-cpu', '--ticks', ','.join(map(str, ticks)),
                   '--timeout', str(timeout), '--env', 'MP6_TEST_FRAND_SEED=' + SEED,
                   # Parallel processes would lock one shared shader cache.
                   '--env', 'MP6_GPU_CACHE_PATH=' + str(WORK / 'gpu-cache' / size)]
        if night:
            command.append('--night')
        for item in extra_env:
            command += ['--env', item]
        procs[size] = subprocess.Popen(command, cwd=ROOT, stdout=subprocess.PIPE,
                                       stderr=subprocess.STDOUT, text=True, errors='replace')
    runs = {}
    for size, proc in procs.items():
        out = proc.communicate()[0]
        evidence = re.search(r'^Evidence: (.+)$', out, re.M)
        result = re.findall(r'^\{.*\}$', out, re.M)
        if not evidence or not result:
            raise SystemExit(f'capture {size} failed:\n{out[-3000:]}')
        info = json.loads(result[-1])
        if info['errors'] or info['captures'] != len(ticks):
            print(f'capture {size}: ' + '; '.join(info['errors'][:3]))
        runs[size] = Path(evidence[1].strip()) / f'{scene}-{size}'
    return runs


def scene_length(scene, night, extra_env):
    """Ticks from the scene's start to its return, measured once and kept."""
    cache = WORK / 'lengths.json'
    lengths = json.loads(cache.read_text()) if cache.is_file() else {}
    key = scene + ('-night' if night else '')
    if key not in lengths:
        print(f'measuring the length of {key} (once)...', flush=True)
        run = run_sizes(scene, [NATIVE], [12000], night, extra_env)[NATIVE]
        log = (run / 'game.log').read_text(errors='replace')
        armed = re.search(r'\[FRAMEDUMP\] ARMED .* at tick (\d+)', log)
        back = re.search(r'\[EVENT\] ovl\.return=\S* num=\S+ tick=(\d+)', log)
        if not armed or not back:
            raise SystemExit('could not measure the scene length; pass --at')
        lengths[key] = int(back[1]) - int(armed[1])
        cache.write_text(json.dumps(lengths, indent=1))
    return lengths[key]


def spread(length, count):
    """count ticks on a 10-tick grid from just after the start to just before the return."""
    ticks = np.linspace(20, max(30, length - 10), count)
    return sorted({int(t) // 10 * 10 for t in ticks})


# ---------------------------------------------------------------- review
def native_box(width, height):
    """Left and right x of the centred 4:3 area."""
    native = height * 4 / 3
    left = (width - native) / 2
    return int(np.floor(left)), int(np.ceil(left + native))


def margins_row(pixels, label):
    height, width = pixels.shape[:2]
    left, right = native_box(width, height)
    a = pixels[:, :min(width, left + OVERLAP)]
    b = pixels[:, max(0, right - OVERLAP):]
    gap = 6
    bar = 14
    row = Image.new('RGB', (a.shape[1] + gap + b.shape[1], height + bar), (40, 0, 60))
    row.paste(Image.fromarray(a), (0, bar))
    row.paste(Image.fromarray(b), (a.shape[1] + gap, bar))
    draw = ImageDraw.Draw(row)
    draw.text((3, 1), label, fill=(255, 255, 255))
    for x in (left, a.shape[1] + gap + OVERLAP):   # boundary markers above the image
        draw.polygon([(x - 4, bar - 6), (x + 4, bar - 6), (x, bar - 1)], fill=(255, 220, 0))
    return row


def stack(images, vertical=True, gap=6):
    if vertical:
        size = (max(i.width for i in images), sum(i.height for i in images) + gap * (len(images) - 1))
    else:
        size = (sum(i.width for i in images) + gap * (len(images) - 1), max(i.height for i in images))
    sheet = Image.new('RGB', size, (40, 0, 60))
    offset = 0
    for image in images:
        sheet.paste(image, (0, offset) if vertical else (offset, 0))
        offset += (image.height if vertical else image.width) + gap
    return sheet


# ---------------------------------------------------------------- flags
def luma(pixels):
    return pixels[..., :3].astype(np.float32) @ np.array([0.299, 0.587, 0.114], np.float32)


def blocks(pixels):
    """Per 8x8 block: luma mean, luma std and mean RGB."""
    h = pixels.shape[0] // BLOCK * BLOCK
    w = pixels.shape[1] // BLOCK * BLOCK
    rgb = pixels[:h, :w, :3].astype(np.float32).reshape(h // BLOCK, BLOCK, w // BLOCK, BLOCK, 3)
    y = luma(pixels[:h, :w]).reshape(h // BLOCK, BLOCK, w // BLOCK, BLOCK)
    return y.mean((1, 3)), y.std((1, 3)), rgb.mean((1, 3))


def largest_component(mask):
    """(cells, top row, bottom row) of the largest 4-connected True region."""
    seen = np.zeros_like(mask)
    best = (0, 0, 0)
    for start in zip(*np.nonzero(mask)):
        if seen[start]:
            continue
        stack_, cells, rows = [start], 0, []
        seen[start] = True
        while stack_:
            r, c = stack_.pop()
            cells += 1
            rows.append(r)
            for dr, dc in ((1, 0), (-1, 0), (0, 1), (0, -1)):
                n = (r + dr, c + dc)
                if 0 <= n[0] < mask.shape[0] and 0 <= n[1] < mask.shape[1] and mask[n] and not seen[n]:
                    seen[n] = True
                    stack_.append(n)
        if cells > best[0]:
            best = (cells, min(rows), max(rows))
    return best


def margin_flags(pixels, side):
    """Suspicions for one margin: list of (score, text)."""
    height, width = pixels.shape[:2]
    left, right = native_box(width, height)
    k = (left if side == 'L' else width - right) // BLOCK
    if k < 1:
        return []
    if side == 'L':
        margin, band = pixels[:, left - k * BLOCK:left], pixels[:, left:left + k * BLOCK]
    else:
        margin, band = pixels[:, right:right + k * BLOCK], pixels[:, right - k * BLOCK:right]
    m_mean, m_std, m_rgb = blocks(margin)
    b_mean, b_std, b_rgb = blocks(band)
    found = []
    # Void: black where the 4:3 area beside it is not (fades darken both).
    void = (m_mean < 8) & (m_std < 2)
    band_void = ((b_mean < 8) & (b_std < 2)).mean(1)
    void &= (band_void < 0.3)[:, None]
    cells, top, bottom = largest_component(void)
    if cells >= 4:
        found.append((cells * 64 * 3, f'void {cells * 64} px, y {top * BLOCK}-{bottom * BLOCK + BLOCK}'))
    # Flat: untextured blocks of a colour that, at about the same height, the
    # 4:3 area beside them never shows flat (plain lawn beside grass; sky or
    # a plain floor that is plain in the 4:3 area too are excused).
    flat = (m_std < 2.5) & ~void
    band_flat = b_std < 2.5
    for r, c in zip(*np.nonzero(flat)):
        rows = slice(max(0, r - 8), r + 9)
        plain = b_rgb[rows][band_flat[rows]]
        if len(plain) and (np.abs(plain - m_rgb[r, c]).sum(1) < 30).any():
            flat[r, c] = False
    cells, top, bottom = largest_component(flat)
    share = cells / flat.size
    if cells >= 12 and share >= 0.01:
        found.append((cells * 64, f'flat {share:.0%} ({cells * 64} px), y {top * BLOCK}-{bottom * BLOCK + BLOCK}'))
    # Seam: a jump across the boundary far stronger than the texture beside it.
    edge = left if side == 'L' else right
    rgb = pixels[..., :3].astype(np.int32)
    steps = np.abs(np.diff(rgb, axis=1)).sum(2)   # steps[:, x] = |p[x+1] - p[x]|
    lo, hi = max(0, edge - 12), min(steps.shape[1], edge + 11)
    if hi - lo >= 20:
        jump = steps[:, edge - 2:edge + 1].max(1)
        around = np.concatenate([steps[:, lo:edge - 3], steps[:, edge + 2:hi]], 1)
        base = np.median(around, 1)
        seam = (jump > 40) & (jump > 4 * (base + 3))
        run = longest = gap = 0
        for hit in seam:
            if hit:
                run, gap = run + 1, 0
            else:
                gap += 1
                if gap > 2:
                    run = 0
            longest = max(longest, run)
        if longest >= height * 0.08:
            found.append((longest * 40, f'seam {longest} px tall on the 4:3 boundary'))
    return found


# ---------------------------------------------------------------- main
def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('scene')
    parser.add_argument('--at', type=int, nargs='+', help='scene ticks to capture')
    parser.add_argument('--count', type=int, default=36, help='ticks spread over the game without --at')
    parser.add_argument('--sizes', nargs='+', default=['853x480', '1120x480'], help='wide sizes')
    parser.add_argument('--night', action='store_true')
    parser.add_argument('--env', action='append', default=[], metavar='MP6_NAME=VALUE')
    parser.add_argument('--save-baseline', action='store_true',
                        help='keep these 640x480 frames as the 4:3 identity baseline')
    parser.add_argument('--no-build', action='store_true')
    parser.add_argument('--rebuild', action='store_true', help='run the QA build even if nothing changed')
    args = parser.parse_args()
    host_cpus.apply_cpu_exclusion()
    WORK.mkdir(parents=True, exist_ok=True)
    scene = args.scene.lower()
    key = scene + ('-night' if args.night else '')
    clock = time.monotonic()
    if not args.no_build and not build(args.rebuild):
        return 1
    ticks = sorted(set(args.at)) if args.at else spread(scene_length(scene, args.night, args.env), args.count)
    sizes = [NATIVE] + [s for s in args.sizes if s != NATIVE]
    started = time.monotonic()
    runs = run_sizes(scene, sizes, ticks, args.night, args.env)
    print(f'capture: {len(ticks)} ticks x {len(sizes)} sizes in parallel, {time.monotonic() - started:.0f} s')

    out = WORK / key / datetime.now().strftime('%Y%m%d-%H%M%S')
    for sub in ('margins', 'sheets', 'frames'):
        (out / sub).mkdir(parents=True)
    frames = {}
    for size, run in runs.items():
        paths = sorted((run / 'frames').glob('*.mfd'))
        frames[size] = {tick: frame(path)[1] for tick, path in zip(ticks, paths)}

    flags, rows = [], {size: [] for size in sizes if size != NATIVE}
    for tick in ticks:
        parts = []
        for size in rows:
            pixels = frames[size].get(tick)
            if pixels is None:
                continue
            Image.fromarray(pixels).save(out / 'frames' / f'{size}_t{tick:05}.png')
            row = margins_row(pixels, f'{size} t={tick}')
            parts.append(row)
            rows[size].append(row)
            for side in 'LR':
                for score, text in margin_flags(pixels, side):
                    flags.append((score, f'{size} t={tick:5} {side}: {text}'))
        if parts:
            stack(parts).save(out / 'margins' / f't{tick:05}.png')
    for size, items in rows.items():
        # As many ticks as fit 1600 pixels across, so a viewer shows them unscaled.
        group = max(1, 1600 // (items[0].width + 6)) if items else 1
        for start in range(0, len(items), group):
            stack(items[start:start + group], vertical=False).save(
                out / 'sheets' / f'{size}_{start // group:02}.png')

    report = [f'{key}: {len(ticks)} ticks {ticks[0]}..{ticks[-1]}, sizes {" ".join(sizes)}', '']
    report.append(f'flags ({len(flags)}), worst first:' if flags else 'flags: none')
    report += ['  ' + text for _, text in sorted(flags, reverse=True)]

    base = WORK / 'baseline' / key
    if args.save_baseline:
        base.mkdir(parents=True, exist_ok=True)
        for tick, pixels in frames[NATIVE].items():
            Image.fromarray(pixels).save(base / f't{tick:05}.png')
        report += ['', f'4:3 baseline saved: {len(frames[NATIVE])} frames in {base}']
    else:
        same = 0
        report += ['', '4:3 identity against the baseline:']
        for tick in ticks:
            path = base / f't{tick:05}.png'
            pixels = frames[NATIVE].get(tick)
            if pixels is None or not path.is_file():
                report.append(f'  t={tick:5} no {"capture" if pixels is None else "baseline"}')
                continue
            ref = np.asarray(Image.open(path).convert('RGB'))
            if ref.shape == pixels.shape and np.array_equal(ref, pixels):
                same += 1
                report.append(f'  t={tick:5} identical')
            else:
                diff = np.abs(ref.astype(int) - pixels.astype(int)).max(2) if ref.shape == pixels.shape else None
                report.append(f'  t={tick:5} DIFFERS' + (
                    f' ({int((diff > 0).sum())} px, max {int(diff.max())})' if diff is not None else ' (size)'))
        report.append(f'  {same}/{len(ticks)} identical')
    report += ['', f'review: {out / "sheets"} (several ticks per image) and {out / "margins"}',
               f'cycle: {time.monotonic() - clock:.0f} s']
    (out / 'report.txt').write_text('\n'.join(report) + '\n')
    print('\n'.join(report))
    (WORK / 'latest.txt').write_text(str(out))
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
