"""Compare a target refresh rate with observed presents and controlled experiments."""
import math
import re
from bisect import bisect_left, bisect_right
from collections import Counter, defaultdict
from statistics import median

# Changes to these can alter image quality or the workload/presentation policy.
SETTINGS = ('render', 'window', 'aa', 'ao', 'bloom', 'camera_effects', 'shadows', 'shadow_soft',
            'rt_lighting', 'rt_ao', 'rt_gi', 'rt_pbr', 'per_pixel', 'widescreen', 'tick_hz', 'vsync', 'unlocked_fps',
            'refresh_hz', 'present_mode', 'MP6_ANISOTROPY', 'MP6_TEXTURE_UPSCALE', 'MP6_TEST_FRAND_SEED',
            'MP6_TEST_ALL_COM', 'MP6_FI_MIN_SPACING_US', 'MP6_FI_REFRESH_BUDGET', 'MP6_FREE_ASPECT')


def companion_log(cap):
    log = cap.path.with_suffix('.log')
    if not log.is_file() and cap.path.name == 'timing.mp6perf':
        log = cap.path.with_name('game.log')
    return log


def renderer_log(log):
    """Read surface configuration and native counters emitted during this launch."""
    modes, contexts = [], []
    if not log.is_file():
        return modes, contexts
    with log.open(encoding='utf-8', errors='replace') as stream:
        for line in stream:
            if 'present mode ' in line:
                match = re.search(r'Using surface format \w+, present mode (\w+)\b', line)
                if match and (not modes or modes[-1] != match[1]):
                    modes.append(match[1])
            _, marker, footer = line.partition('MP6_RT_INTEROP_PROFILE queue=')
            if not marker:
                continue
            fields = dict(re.findall(r'(\w+)=([^\s]+)', 'queue=' + footer))
            try:
                data = {k: (float(v) if k.endswith('_ms') else int(v)) for k, v in fields.items()
                        if k not in ('queue', 'camera_jobs')}
                if not all(math.isfinite(v) and v >= 0 for v in data.values()):
                    continue
                data.update(queue=fields['queue'], camera_jobs={} if fields['camera_jobs'] == '-' else
                            dict((k, int(v)) for k, v in (pair.split(':') for pair in fields['camera_jobs'].split(','))))
                if all(key in data for key in ('ring', 'attempts', 'jobs', 'slot_waits', 'slot_ms', 'record_ms')):
                    contexts.append(data)
            except (KeyError, ValueError):
                continue  # Process shutdown may truncate the final line.
    return modes, contexts


def window_metrics(cap, scene, skip, after_event, window_ticks, measure):
    if skip < 0:
        raise ValueError('--skip must be nonnegative')
    start = None
    if after_event:
        if cap.restores:
            raise ValueError(f'{cap.path}: game log ticks can be ambiguous across savestate restores')
        a, b = cap.scene_rows(cap.scene_index(scene))
        if a == b:
            raise ValueError(f'{cap.path}: selected scene contains no ticks')
        log = companion_log(cap)
        pattern = re.compile(r'\[EVENT\]\s+' + re.escape(after_event) + r'\s+.*?\btick=(\d+)\b')
        with log.open(encoding='utf-8', errors='replace') as stream:
            ticks = [int(m[1]) for line in stream if (m := pattern.search(line))]
        matches = [t for t in ticks if cap.col[0][a] <= t <= cap.col[0][b-1]]
        if len(matches) != 1:
            raise ValueError(f'{log}: expected one {after_event} in scene, found {len(matches)}')
        start = matches[0]
    return measure(cap, scene, skip, start_tick=start, window_ticks=window_ticks)


def sample(metrics, hz, spread):
    """Use completed presents. A hidden native submission consumes work but cannot satisfy a refresh."""
    if not math.isfinite(hz) or hz <= 0:
        raise ValueError('target Hz must be finite and positive')
    cap = metrics['cap']
    if cap.version < 3 or metrics['n'] < 2:
        raise ValueError(f'{cap.path}: need a version 3 capture with at least two measured ticks')
    start, end = metrics['time']
    fa, fb = cap.frame_rows(metrics['index'], *metrics['rows'])
    sa, sb = bisect_left(cap.shown_t, start), bisect_right(cap.shown_t, end)
    times = cap.shown_t[sa:sb]
    gaps = [(b - a) / 1e6 for a, b in zip(times, times[1:])]
    if not gaps or times[-1] <= times[0] or min(gaps) < 0:
        raise ValueError(f'{cap.path}: need consecutive successful surface presents with valid timestamps')
    # A rolling [t, t+1s) count can only decrease just after a present leaves it.
    second = 1_000_000_000
    floor = None
    if end - start >= second:
        floor = bisect_left(times, start + second)
        for i, t in enumerate(times):
            if t + second >= end:
                break
            floor = min(floor, bisect_right(times, t + second) - i - 1)
    stages = defaultdict(list)
    counts = Counter()
    last_pose = None
    previous_tick = None
    tick_intervals = defaultdict(list)
    shown_ids = set()
    for n, seq in enumerate(cap.shown_seq[sa:sb]):
        i = cap.frame_index(seq)
        if i is None or not fa <= i < fb:
            last_pose = None
            previous_tick = None
            continue
        counts['replay' if cap.frame_replay[i] else 'real'] += 1
        shown_ids.add(seq)
        pose = cap.frame_content[i]
        epoch = bisect_right(cap.restore_times, cap.frame_t[i])
        tick = cap.frame_tick[i]
        if previous_tick is not None and epoch == previous_tick[0] and tick >= previous_tick[1]:
            group = 'within_tick' if tick == previous_tick[1] else 'across_ticks'
            tick_intervals[group].append(gaps[n - 1])
        previous_tick = (epoch, tick) if tick >= 0 else None
        if pose >= 0:
            counts['known_poses'] += 1
            counts['exact'] += pose % 1000 == 0
            if last_pose is not None and epoch == last_pose[0]:
                counts['backward'] += pose < last_pose[1]
                counts['duplicate'] += pose == last_pose[1]
            last_pose = epoch, pose
        else:
            last_pose = None
        gpu = cap.gpu_samples
        j = gpu.index.get(seq)
        if j is not None:
            stages['WebGPU first-to-last span'].append(gpu.span_ns[j] / 1e6)
            stages['Inside named WebGPU passes (union)'].append((gpu.span_ns[j] - gpu.between_ns[j]) / 1e6)
            stages['Between named WebGPU passes'].append(gpu.between_ns[j] / 1e6)
        rt = cap.rt_gpu.get(seq)
        if rt and rt[2] == rt[3]:
            stages['DXR acceleration structures'].append(rt[0] / 1e6)
            stages['DXR ray dispatch'].append(rt[1] / 1e6)
        worker = cap.worker.get(seq)
        if worker:
            stages['Render worker elapsed (includes waits)'].append((worker[1] - worker[0]) / 1e6)
    budget = 1000 / hz
    gap = spread(gaps)
    interval_groups = {key: dict(spread(samples), at_or_above_overall_p95=sum(v >= gap['p95'] for v in samples))
                       for key, samples in tick_intervals.items()}
    replays = sum(cap.frame_replay[fa:fb])
    boundary_ns, interval_frames = Counter(), 0
    if cap.gpu_timeline is not None:
        for seq, intervals in cap.gpu_timeline.gaps(shown_ids):
            interval_frames += 1
            for before, after, ns in intervals:
                boundary_ns[f'{before} -> {after}'] += ns
    a, b = metrics['rows']
    modes, contexts = renderer_log(companion_log(cap))
    settings = {k: cap.info[k] for k in SETTINGS if k in cap.info}
    if modes:
        settings['present_mode'] = ' -> '.join(modes)
    elif 'boot_present_mode' in cap.info:
        settings['present_mode'] = cap.info['boot_present_mode']
    return {'path': str(cap.path), 'scene': metrics['scene'], 'ticks': metrics['n'],
            'tick_range': [cap.col[0][a], cap.col[0][b - 1]],
            'interop_contexts': contexts, 'settings': settings,
            'present_intervals_by_submission_tick_ms': interval_groups,
            'submitted': {'real': fb - fa - replays, 'replay': replays},
            'presented': {'real': counts['real'], 'replay': counts['replay'], 'total': len(times),
                          'unmatched': len(times) - counts['real'] - counts['replay']},
            'poses': {key: counts[key] for key in ('known_poses', 'exact', 'backward', 'duplicate')},
            'gpu_interval_frames': interval_frames,
            'gpu_gaps_ms_per_frame': {key: ns / (1e6 * interval_frames) for key, ns in boundary_ns.most_common()},
            'fps': 1000 / gap['avg'], 'min_presents_in_one_second': floor,
            'gap_ms': gap, 'over_budget': sum(v > budget for v in gaps),
            'stages_ms': {name: spread(values) for name, values in stages.items()},
            'tick_cpu_ms': metrics['cpu'], 'tick_hz': metrics['tick_rate'],
            'motion_error_p95_ms': metrics['motion']['error']['p95'] if metrics['motion'] else None,
            'dropped_worker_records': cap.info.get('worker_dropped', 'unknown'),
            'dropped_gpu_records': cap.info.get('gpu_dropped', 'unknown')}


def setting_changes(a, b):
    return {k: [a.get(k), b.get(k)] for k in SETTINGS if a.get(k) != b.get(k)}


def compare_runs(baselines, trials, hz):
    """Repeat counts are explicit. Use one vote per run, independent of its FPS."""
    if not baselines or 'baseline' in trials or any(not runs for runs in trials.values()):
        raise ValueError('provide at least one capture per group and reserve baseline for the reference')
    first = baselines[0]
    groups = {'baseline': baselines, **trials}
    for label, runs in groups.items():
        for run in runs:
            if (run['scene'], run['ticks']) != (first['scene'], first['ticks']):
                raise ValueError(f"{label}: scene or measured tick count differs from baseline")
            changes = setting_changes(runs[0]['settings'], run['settings'])
            if changes:
                details = ', '.join(f'{k} {a} -> {b}' for k, (a, b) in changes.items())
                raise ValueError(f"{label}: repeat captures have different recorded settings ({details})")
    def summarize(runs):
        rates = [r['fps'] for r in runs]
        return {'runs': len(runs), 'fps': median(rates), 'fps_range': [min(rates), max(rates)],
                'mean_gap_ms': median(r['gap_ms']['avg'] for r in runs),
                'p95_gap_ms': median(r['gap_ms']['p95'] for r in runs)}
    base = summarize(baselines)
    ranked = []
    for label, runs in trials.items():
        row = summarize(runs)
        row.update(label=label, saved_ms=base['mean_gap_ms'] - row['mean_gap_ms'],
                   changed_settings=setting_changes(first['settings'], runs[0]['settings']))
        ranked.append(row)
    return {'hz': hz, 'budget_ms': 1000 / hz, 'baseline': base,
            'trials': sorted(ranked, key=lambda r: -r['saved_ms']), 'captures': groups}


def report(result, out=print):
    hz, budget, base = result['hz'], result['budget_ms'], result['baseline']
    baseline = result['captures']['baseline']
    out(f"{baseline[0]['scene']} | target {hz:g} Hz ({budget:.3f} ms) | {base['runs']} baseline run(s)")
    settings = baseline[0]['settings']
    refresh_text = settings.get('refresh_hz', '')
    if settings.get('vsync') == '1' and re.fullmatch(r'[0-9]+(?:\.[0-9]+)?', refresh_text):
        refresh = float(refresh_text)
        if 0 < refresh < hz * 0.99:
            out(f"  VSync is enabled on a {refresh:.2f} Hz display. Select a display that supports {hz:g} Hz to verify the target.")
    out(f"Surface presents: {base['fps']:.1f} FPS, mean {base['mean_gap_ms']:.3f} ms, "
        f"p95 {base['p95_gap_ms']:.3f} ms. Mean reduction needed: {max(0, base['mean_gap_ms'] - budget):.3f} ms.")
    for r in baseline:
        shown, submitted = r['presented'], r['submitted']
        out(f"  {r['path']}: {shown['total']} successful surface presents "
            f"({shown['real']} native, {shown['replay']} interpolated, {shown['unmatched']} outside the submission window or unknown). "
            f"Submitted {submitted['real']} native and {submitted['replay']} interpolated frames.")
        out(f"  {r['over_budget']}/{r['gap_ms']['n']} measured intervals exceed budget. "
            f"Simulation {r['tick_hz']:.2f} ticks/s, game thread {r['tick_cpu_ms']['avg']:.2f} ms/tick.")
        if r['min_presents_in_one_second'] is not None:
            out(f"  Slowest full rolling second: {r['min_presents_in_one_second']} successful surface presents.")
        groups = r.get('present_intervals_by_submission_tick_ms', {})
        if 'within_tick' in groups and 'across_ticks' in groups:
            within, across = groups['within_tick'], groups['across_ticks']
            out(f"  Present interval p95 within one simulation tick {within['p95']:.3f} ms "
                f"({within['n']} intervals), across ticks {across['p95']:.3f} ms ({across['n']} intervals).")
        poses = r['poses']
        if poses['known_poses']:
            out(f"  {poses['exact']}/{poses['known_poses']} timestamped presents show an exact tick pose; "
                f"{poses['duplicate']} repeated and {poses['backward']} backward steps.")
        if r['dropped_worker_records'] != '0' or r['dropped_gpu_records'] != '0':
            out(f"  Dropped records for this capture: worker {r['dropped_worker_records']}, GPU {r['dropped_gpu_records']}.")
        for ctx in r['interop_contexts']:
            out(f"  Native RT, whole context: {ctx['queue']} queue, {ctx['ring']} slots, "
                f"{ctx['jobs']} submitted camera jobs. {ctx['slot_waits']} slot waits in {ctx['attempts']} attempts "
                f"took {ctx['slot_ms']:.1f} ms of CPU elapsed time. Command recording took {ctx['record_ms']:.1f} ms.")
    out("Measured stages on presented frames (overlapping time domains; median of run means):")
    for name in dict.fromkeys(name for r in baseline for name in r['stages_ms']):
        stage = [r['stages_ms'][name] for r in baseline if name in r['stages_ms']]
        out(f"  {name:38} {median(s['avg'] for s in stage):6.3f} ms   "
            f"p95 {median(s['p95'] for s in stage):6.3f}   n={sum(s['n'] for s in stage)}")
    detailed = [r for r in baseline if r['gpu_interval_frames']]
    if detailed:
        endpoints = set().union(*(r['gpu_gaps_ms_per_frame'] for r in detailed))
        means = {key: median(r['gpu_gaps_ms_per_frame'].get(key, 0) for r in detailed) for key in endpoints}
        out("Largest gaps between named GPU passes, including intervening native work:")
        for key in sorted(means, key=means.get, reverse=True)[:4]:
            out(f"  {key:44} {means[key]:6.3f} ms per timestamped presented frame")
    if result['trials']:
        out("Trials ranked by measured reduction in mean present interval (positive is faster):")
    for row in result['trials']:
        lo, hi = row['fps_range']
        changes = ', '.join(f'{key}={before}->{after}' for key, (before, after) in row['changed_settings'].items())
        out(f"  {row['label']}: {row['saved_ms']:+.3f} ms, {row['fps']:.1f} FPS [{lo:.1f}–{hi:.1f}], "
            f"p95 {row['p95_gap_ms']:.3f} ms, {row['runs']} run(s); {changes or 'matched recorded settings'}")
