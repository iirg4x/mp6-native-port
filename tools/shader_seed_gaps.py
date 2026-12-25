#!/usr/bin/env python3
"""What real play needed that the bundled shader seed lacks, per scene.

  python tools/shader_seed_gaps.py <pipeline_cache.db> [--seed <seed.db>]
  python tools/shader_seed_gaps.py <capture.mp6perf>
  python tools/shader_seed_gaps.py <cache.db> --max-missing 0     # fail on any gap

A runtime cache (pipeline_cache.db in the game's gpu-cache-v3 folder; opened
read-only) holds every pipeline each scene drew on that machine. Each one the
seed doesn't list for that scene is a pipeline the first visit had to build
mid-play (behind the ubershader at best). Pipelines that differ only in the
player's anti-aliasing, per-pixel lighting or motion vector settings count as
one, as Aurora replays them (generate_shader_seed.canonical_config).

A capture (MP6_PERF, include/mp6_perf.h) reports the draws that waited for a
pipeline (C lines), per scene.

Fix gaps with: python tools/generate_shader_seed.py --harvest <cache.db>
(docs/SHADER_CACHE.md).
"""
import argparse
import collections
import os
import re
import sqlite3
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tools'))
from generate_shader_seed import (SEED, TYPE_GX_UBER, canonical_config, decode_config,  # noqa: E402
                                  open_readonly_copy)

BOOT_SCENE = 0xFFFFFFFE


def overlay_names(decomp):
    """Scene ids are the game's overlay numbers: lines of ovl_table.h."""
    names = {BOOT_SCENE: 'boot (menus)'}
    table = Path(decomp) / 'include' / 'ovl_table.h'
    if table.is_file():
        for i, name in enumerate(re.findall(r'DLL\((\w+)\)', table.read_text())):
            names[i] = name.lower()
    return names


def scene_sets(path, configs=None, versions=None):
    """{scene: set of canonical pipelines} and the configs it holds by
    (type, hash). Rows whose config this database lacks use `configs`;
    configs whose version differs from `versions` (other builds) are left out."""
    if Path(str(path) + '-wal').exists():
        # A running game's cache: read a copy, so nothing is written beside it.
        copy = Path(tempfile.mkdtemp()) / 'pipeline_cache.db'
        open_readonly_copy(path, copy)
        path = copy
    con = sqlite3.connect(f'file:{Path(path).as_posix()}?mode=ro&immutable=1', uri=True)
    own = {(t, h): (v, decode_config(c, s)) for t, h, v, c, s in
           con.execute('SELECT type, hash, config_version, config, config_size FROM pipeline_cache')
           if versions is None or versions.get(t, v) == v}
    sets = collections.defaultdict(set)
    for scene, t, h, main_target in con.execute('SELECT scene, type, hash, main_target FROM pipeline_scene_v2'):
        if t == TYPE_GX_UBER:
            continue
        entry = own.get((t, h)) or (configs or {}).get((t, h))
        if entry is not None:
            sets[scene & 0xFFFFFFFF].add((t, main_target != 0, canonical_config(t, entry[1], main_target)))
    con.close()
    return sets, own


def cache_gaps(cache, seed):
    seed_sets, seed_configs = scene_sets(seed)
    play_sets, _ = scene_sets(cache, seed_configs, {t: v for (t, _), (v, _) in seed_configs.items()})
    anywhere = set().union(*seed_sets.values()) if seed_sets else set()
    result = {}
    for scene, pipelines in play_sets.items():
        missing = pipelines - seed_sets.get(scene, set())
        result[scene] = (len(seed_sets.get(scene, ())), len(pipelines), len(missing), len(missing - anywhere))
    return result


def capture_stalls(capture):
    stalls = collections.defaultdict(lambda: [0, 0.0, 0.0])
    scene = '(before the first scene)'
    with open(capture, encoding='utf-8', errors='replace') as f:
        for line in f:
            if line.startswith('S '):
                scene = line.split()[3]
            elif line.startswith('C '):
                _, _, count, ms, worst, _ = line.split()[:6]
                entry = stalls[scene]
                entry[0] += int(count)
                entry[1] += float(ms)
                entry[2] = max(entry[2], float(worst))
    return stalls


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('inputs', nargs='+', help='runtime caches (.db) and/or captures (.mp6perf)')
    parser.add_argument('--seed', default=str(SEED))
    parser.add_argument('--decomp', default=os.environ.get('MP6_DECOMP_DIR', str(ROOT / 'build' / 'deps' / 'marioparty6')))
    parser.add_argument('--max-missing', type=int, help='exit 1 when caches need more pipelines than this')
    args = parser.parse_args()
    names = overlay_names(args.decomp)
    total_missing = 0
    for path in args.inputs:
        if path.endswith('.db'):
            gaps = cache_gaps(path, args.seed)
            print(f'{path} against {args.seed}')
            print(f'  {"scene":<16}{"seed":>7}{"played":>8}{"missing":>9}{"not in seed at all":>20}')
            totals = [0, 0, 0, 0]
            for scene, row in sorted(gaps.items(), key=lambda kv: -kv[1][2]):
                totals = [a + b for a, b in zip(totals, row)]
                if row[2]:
                    print(f'  {names.get(scene, hex(scene)):<16}{row[0]:>7}{row[1]:>8}{row[2]:>9}{row[3]:>20}')
            print(f'  {"all scenes":<16}{totals[0]:>7}{totals[1]:>8}{totals[2]:>9}{totals[3]:>20}')
            total_missing += totals[2]
        else:
            print(f'{path}: draws that waited for a pipeline')
            for scene, (count, ms, worst) in sorted(capture_stalls(path).items(), key=lambda kv: -kv[1][1]):
                if count:
                    print(f'  {scene:<16}{count:>6} draws {ms:>9.1f} ms  worst {worst:.1f} ms')
    if args.max_missing is not None and total_missing > args.max_missing:
        print(f'{total_missing} pipelines missing from the seed (allowed: {args.max_missing})')
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main())
