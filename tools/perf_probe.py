"""Repeat a scene with controlled renderer or executable changes."""
import argparse
import json
import math
import os
import re
import tempfile
from pathlib import Path
from uuid import uuid4

import perf_target

# Only these settings can become environment variables from capture metadata.
OBSERVED = {
    'aa': 'MP6_ENH_AA',
    'ao': 'MP6_ENH_AMBIENT_OCCLUSION',
    'bloom': 'MP6_ENH_BLOOM',
    'camera_effects': 'MP6_ENH_CAMERA_EFFECTS',
    'shadows': 'MP6_ENH_SHADOW_QUALITY',
    'shadow_soft': 'MP6_SHADOW_SOFT',
    'rt_lighting': 'MP6_RT_SHADOWS',
    'rt_ao': 'MP6_RT_AO',
    'rt_gi': 'MP6_RT_GI',
    'rt_pbr': 'MP6_RT_PBR',
    'per_pixel': 'MP6_PER_PIXEL_LIGHTING',
    'widescreen': 'MP6_ENH_WIDESCREEN',
    'vsync': 'MP6_VSYNC',
    'unlocked_fps': 'MP6_UNLOCKED_FPS',
    'tick_hz': 'MP6_TICK_HZ',
}
RECORDED_ENV = ('MP6_ANISOTROPY', 'MP6_TEXTURE_UPSCALE', 'MP6_TEST_FRAND_SEED', 'MP6_TEST_ALL_COM',
                'MP6_FI_MIN_SPACING_US', 'MP6_FI_REFRESH_BUDGET', 'MP6_FREE_ASPECT', 'MP6_WIDESCREEN')
REFERENCE_SETTINGS = {**OBSERVED, **{key: key for key in RECORDED_ENV}}
CONTROLLED = {'MP6_PERF', 'MP6_TICK_HZ', 'MP6_WINDOW_SIZE', 'MP6_WINDOW_DISPLAY',
              'MP6_GPU_CACHE_PATH', 'MP6_QA_USER_PATH', 'MP6_LAUNCHER', 'MP6_BACKGROUND_QA',
              'MP6_BOOT_TO', 'MP6_AUTO_START_TICKS', 'MP6_QUICK_PLAY', 'MP6_FAST_FORWARD',
              'MP6_DISC_ROOT', 'MP6_SAVE_DIR', 'MP6_HOST_BASE'}


def add_arguments(subparsers):
    p = subparsers.add_parser('probe', help='capture and rank repeatable renderer experiments')
    p.add_argument('reference', help='capture that supplies the scene, duration, and recorded renderer settings')
    p.add_argument('--case', nargs='+', action='append', default=[], metavar='NAME_OR_SETTING',
                   help='NAME MP6_OPTION=VALUE [MP6_OPTION=VALUE ...]; repeat for additional cases')
    p.add_argument('--case-exe', nargs=2, action='append', default=[], metavar=('NAME', 'EXE'),
                   help='run a named case with a different executable; may be combined with --case')
    p.add_argument('--exe', type=Path, help='executable for baseline and cases without --case-exe')
    p.add_argument('--display', help='pin all launches to this 1-based display index or name')
    p.add_argument('--free-aspect', action='store_true', help='use the full window for rendering without an aspect-ratio fit')
    p.add_argument('--gpu-passes', action='store_true', help='record individual WebGPU pass timestamps (adds overhead)')
    p.add_argument('--repeats', type=int, default=3, help='measured launches per case after one warmup (default 3)')
    p.add_argument('--hz', type=float, default=240, help='target presentations per second (default 240)')
    p.add_argument('--scene', help='overlay to replay (default: longest scene in the reference)')
    p.add_argument('--ticks', type=int, help='capture duration in scene ticks (default: match the reference)')
    p.add_argument('--skip', type=int, default=120, help='ticks to leave out of the report (default 120)')
    p.add_argument('--after-event', help='start measurement at the named log event before applying --skip')
    p.add_argument('--window-ticks', type=int, help='measure exactly this many ticks after applying --skip')
    p.add_argument('--timeout', type=float, help='maximum seconds per launch')
    p.add_argument('--json', type=Path, metavar='OUT', help='save the ranked comparison and capture paths to a new file')


def get_cases(args):
    groups = {'baseline': (args.exe, {})}
    for name, *pairs in args.case:
        if not pairs:
            raise ValueError('--case requires a name and at least one MP6_OPTION=VALUE pair')
        if name in groups:
            raise ValueError(f'duplicate or reserved case name: {name}')
        changes = {}
        for pair in pairs:
            key, eq, value = pair.partition('=')
            if not eq or not re.fullmatch(r'MP6_[A-Z0-9_]+', key) or not re.fullmatch(r'[^\s=\x00]+', value):
                raise ValueError(f'{name}: expected an MP6_OPTION=VALUE pair, got {pair}')
            if key in CONTROLLED or key.startswith(('MP6_PERF_', 'MP6_TEST_')):
                raise ValueError(f'{name}: {key} is controlled by probe')
            if key in OBSERVED.values() or key == 'MP6_SHADOW_QUALITY':
                if not re.fullmatch(r'[0-9]+', value):
                    raise ValueError(f'{name}: {key} requires a numeric setting')
            if key in changes:
                raise ValueError(f'{name}: duplicate override for {key}')
            changes[key] = value
        groups[name] = args.exe, changes
    exe_cases = set()
    for name, exe in args.case_exe:
        if name == 'baseline' or name in exe_cases:
            raise ValueError(f'duplicate or reserved --case-exe name: {name}')
        exe_cases.add(name)
        _, changes = groups.get(name, (None, {}))
        groups[name] = Path(exe), changes
    if len(groups) == 1:
        raise ValueError('probe requires --case or --case-exe')
    for name, (exe, _) in groups.items():
        if not re.fullmatch(r'[a-zA-Z0-9][a-zA-Z0-9_-]{0,47}', name):
            raise ValueError(f'invalid case name: {name}')
        if exe is not None and not exe.is_file():
            raise ValueError(f'{name}: no executable at {exe}')
    if len({name.lower() for name in groups}) != len(groups):
        raise ValueError('case names must be unique regardless of case')
    return groups


def reference_environment(cap):
    env = {'MP6_TEST_FRAND_SEED': '1'}
    for field, key in REFERENCE_SETTINGS.items():
        if field not in cap.info:
            continue
        value = cap.info[field]
        pattern = r'[0-9]+(?:\.[0-9]+)?' if field == 'tick_hz' else r'[0-9]+'
        if field == 'MP6_TEST_FRAND_SEED':
            pattern = r'(?:[0-9]+|0[xX][0-9a-fA-F]+)'
        if not re.fullmatch(pattern, value):
            raise ValueError(f'{cap.path}: invalid recorded {field}: {value!r}')
        env[key] = value
    if cap.info.get('uncapped') == '1':
        env.setdefault('MP6_FI_REFRESH_BUDGET', '0')
        env.setdefault('MP6_FI_MIN_SPACING_US', '0')
    return env


def validate_capture(cap, scene, ticks, reference, env):
    start, end = cap.scene_rows(cap.scene_index(scene))
    if end - start != ticks or cap.restores or cap.col[0][end - 1] - cap.col[0][start] != ticks - 1:
        raise ValueError(f'{cap.path}: expected {ticks} consecutive ticks in {scene}, got {end - start} tick records')
    for field in ('window', 'render', 'refresh_hz'):
        expected = reference.info.get(field)
        if expected is not None and cap.info.get(field) != expected:
            raise ValueError(f'{cap.path}: expected {field}={expected}, got {cap.info.get(field)}')
    for field, key in OBSERVED.items():
        expected = env.get(key)
        observed = cap.info.get(field)
        if key == 'MP6_ENH_SHADOW_QUALITY' and 'MP6_SHADOW_QUALITY' in env:
            expected = env['MP6_SHADOW_QUALITY']
        if expected is not None and (observed is None or float(observed) != float(expected)):
            raise ValueError(f'{cap.path}: expected {field}={expected}, got {observed}')


def execute(args, *, run, capture, measure, spread, out=print):
    groups = get_cases(args)
    if not math.isfinite(args.hz) or args.hz <= 0:
        raise ValueError('--hz must be finite and positive')
    if args.skip < 0 or args.repeats < 1:
        raise ValueError('--skip must be nonnegative and --repeats must be positive')
    if args.timeout is not None and (not math.isfinite(args.timeout) or args.timeout <= 0):
        raise ValueError('--timeout must be finite and positive')
    if args.json is not None and args.json.exists():
        raise ValueError(f'JSON output already exists: {args.json}')
    reference = capture(args.reference)
    if reference.version < 3 or reference.restores:
        raise ValueError('probe requires a version 3 reference without savestate restores')
    index = reference.scene_index(args.scene)
    scene = reference.scenes[index][2].lower() if index >= 0 else ''
    if not re.fullmatch(r'[a-z][a-z0-9_]*dll', scene):
        raise ValueError('probe requires a directly launchable overlay; choose it with --scene')
    first, last = reference.scene_rows(index)
    ticks = last - first if args.ticks is None else args.ticks
    window = 2 if args.window_ticks is None else args.window_ticks
    if window < 2 or ticks < args.skip + window + 1:
        raise ValueError('capture duration must cover the skipped ticks and at least two measured ticks')
    size = reference.info.get('window')
    for field in ('window', 'render'):
        if not re.fullmatch(r'[1-9][0-9]{0,4}x[1-9][0-9]{0,4}', reference.info.get(field, '')):
            raise ValueError(f'{reference.path}: a recorded {field} size is required')
    reference_env = reference_environment(reference)
    if args.display:
        reference_env['MP6_WINDOW_DISPLAY'] = args.display
    if args.free_aspect:
        reference_env['MP6_FREE_ASPECT'] = '1'
    base_env = {k: v for k, v in os.environ.items() if not k.upper().startswith('MP6_')}
    base_env['SDL_AUDIO_DRIVER'] = 'dummy'
    samples = {name: [] for name in groups}
    warmups = {}
    prefix = 'probe-' + uuid4().hex
    with tempfile.TemporaryDirectory(prefix='mp6-probe-') as temporary:
        scratch = Path(temporary)
        for i in range(args.repeats + 1):
            order = groups if i % 2 == 0 else reversed(groups)
            for name in order:
                exe, changes = groups[name]
                phase = f'r{i}' if i else 'warmup'
                label = f'{prefix}-{name}-{phase}'
                cwd = scratch / f'{name}-{phase}'
                prefs, cache = cwd / 'prefs', scratch / f'{name}-gpu'
                prefs.mkdir(parents=True)
                cache.mkdir(exist_ok=True)
                env = dict(reference_env, **changes)
                options = dict(env, MP6_QA_USER_PATH=str(prefs), MP6_GPU_CACHE_PATH=str(cache))
                launch = argparse.Namespace(exe=exe, scene=scene, label=label, ticks=ticks, size=size,
                                            env=[f'{key}={value}' for key, value in options.items()],
                                            timeout=args.timeout, unlocked=False, uncapped=False, free_run=False,
                                            no_gpu=False, sample=False, gpu_passes=args.gpu_passes)
                out(f'{name} {phase} | {scene}, {ticks} ticks, {size}')
                path = run(launch, base_env=base_env, cwd=cwd, fresh=True)
                cap = capture(path, gpu_passes=args.gpu_passes)
                validate_capture(cap, scene, ticks, reference, env)
                metrics = perf_target.window_metrics(cap, scene, args.skip, args.after_event, args.window_ticks, measure)
                sample = perf_target.sample(metrics, args.hz, spread)
                if i:
                    if args.gpu_passes and not sample['gpu_interval_frames']:
                        raise ValueError(f'{path}: no individual GPU pass timestamps on measured presents')
                    samples[name].append(sample)
                else:
                    warmups[name] = str(path)
    result = perf_target.compare_runs(samples.pop('baseline'), samples, args.hz)
    result.update(reference=str(reference.path), warmups=warmups, reference_env=reference_env,
                  capture_ticks=ticks, skip=args.skip, after_event=args.after_event, window_ticks=args.window_ticks,
                  gpu_passes=args.gpu_passes,
                  cases={name: {'exe': str(exe.resolve()) if exe is not None else None, 'env': changes}
                         for name, (exe, changes) in groups.items()})
    perf_target.report(result, out=out)
    if args.json is not None:
        with args.json.open('x', encoding='utf-8') as stream:
            stream.write(json.dumps(result, indent=2) + '\n')
    return result
