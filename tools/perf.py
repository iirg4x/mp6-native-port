"""Measure the game's performance, find its hitches, compare two measurements.

    python tools/perf.py run m648dll                    one minigame, played by the CPU to its end
    python tools/perf.py run w01dll --ticks 3600        a minute of Towering Treetop
    python tools/perf.py run m648dll --sample --unlocked --label before
    python tools/perf.py run m606dll --profile --ticks 900
    python tools/perf.py run play --profile             record a normal interactive play session
    python tools/perf.py report build/perf/m648dll/before.mp6perf [--chart out.png]
    python tools/perf.py compare before.mp6perf after.mp6perf
    python tools/perf.py target before.mp6perf --trial candidate after.mp6perf --hz 240
    python tools/perf.py probe before.mp6perf --case without-rtao MP6_RT_AO=0
    python tools/perf.py hitches build/perf/play-20261113-170000.mp6perf     a whole play session
    python tools/perf.py trace before.mp6perf before.json                  open in Perfetto

`run` starts the release build straight into a scene with MP6_PERF capturing it
(include/mp6_perf.h), then prints the report. A capture made any other way
reads the same: MP6_PERF=<file or folder/> on any launch (build/Play MP6
profiled.cmd does that for a normal play session), or `perf start` /
`perf stop` in the in-game console, on Windows or Android.

`report` covers one scene of the capture (the longest, or --scene) and leaves
out its first --skip ticks, where loading and first-use shader builds live;
those are summed up on their own line. `hitches` covers every scene of a
capture: where the frame rate fell below the display's, how often, and why.

    frame budget the time one frame may take: the display's refresh period
                 with Unlocked FPS on, one tick (16.7 ms) otherwise
    frame time   the gap between successful present returns when logged
    hitch        a gap of over one and a half budgets: a frame came late
    tick CPU     the game thread's work for one of the game's 60 updates a
                 second: game (processes + drawing), submit (handing the frame
                 to the renderer), seal (keeping it for Unlocked FPS), vi/post
    idle         what was left of the tick's 16.7 ms after that work
    GPU          pass timestamps, where the graphics driver has them
"""
import argparse
import json
import os
import re
import subprocess
import sys
import time
from array import array
from bisect import bisect_left, bisect_right
from collections import defaultdict
from contextlib import nullcontext
from heapq import merge
from operator import itemgetter
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tools'))
import host_cpus  # noqa: E402
import perf_etw  # noqa: E402
from perf_gpu import GpuPassTimeline  # noqa: E402

EXE = ROOT / 'build' / 'release' / 'mp6native.exe'
UNCAPPED_ENV = {'MP6_VSYNC': '0', 'MP6_TICK_HZ': '60', 'MP6_UNLOCKED_FPS': '1',
                'MP6_FI_REFRESH_BUDGET': '0', 'MP6_FI_MIN_SPACING_US': '0'}
MS = 1e-6
US = 1e-3
U64_MAX = (1 << 64) - 1
I64_MIN, I64_MAX = -(1 << 63), (1 << 63) - 1
TICK, T, GAME, ENDFRAME, OVERLAY, SEAL, VIPOST, LATE, SLACK, PROCS, DRAWS, SELF = range(12)
# Sampled labels that are a thread waiting, not working.
PACING = ('mp6_host_sleep_until_ns', 'mp6_tick_throttle_wait', 'mp6_host_sleep_ns')
WAITING = ('condvar', 'WaitForSingleObject', 'WaitForMultipleObjects', 'SleepConditionVariable', 'SleepEx',
           'NtWaitFor', 'NtDelayExecution', 'semaphore')


def short(name):
    """A sampled label without the checkout's path or the standard library's wrapping."""
    name = re.sub(r'[A-Za-z]:/[^ `]*?/(?=(?:third_party|src|compat|include|build)/)', '', name)
    name = name.replace('std::__1::__function::__func<', '').replace('std::__1::', 'std::')
    return name if len(name) <= 110 else name[:107] + '...'


class GpuSamples:
    """Column storage for asynchronously delivered GPU samples by submission ID."""

    def __init__(self):
        self.index = {}
        self.span_ns, self.between_ns = array('Q'), array('Q')
        self.pass_offsets = array('Q', [0])
        self.pass_ns, self.pass_ids = array('Q'), array('I')
        self.names, self.name_ids = [], {}

    def add(self, seq, span, between, passes):
        if any(not 0 <= n <= U64_MAX for n in (seq, span, between, *passes.values())):
            raise ValueError('invalid GPU timestamp duration or submission ID')
        self.index[seq] = len(self.span_ns)
        self.span_ns.append(span)
        self.between_ns.append(between)
        for name, ns in passes.items():
            if name not in self.name_ids:
                self.name_ids[name] = len(self.names)
                self.names.append(name)
            self.pass_ids.append(self.name_ids[name])
            self.pass_ns.append(ns)
        self.pass_offsets.append(len(self.pass_ns))

    def passes(self, i):
        return ((self.names[self.pass_ids[j]], self.pass_ns[j])
                for j in range(self.pass_offsets[i], self.pass_offsets[i + 1]))


class Capture:
    """A capture file as columns: a play session is millions of lines."""

    def __init__(self, path, *, gpu_passes=False):
        self.path = Path(path)
        self.info = {}
        self.budget_rows = []               # (tick, t, frame budget ns, simulation tick budget ns)
        self.budget_times = []
        self.scenes = []                    # (tick, t, name)
        self.restores = []                   # (previous game tick, restored game tick, t)
        self.restore_times = []
        self.tick_offset = 0                # game tick -> continuous capture tick
        self.col = [array('q') for _ in range(12)]  # one array per T field
        self.frame_t, self.frame_seq, self.frame_replay = array('q'), array('Q'), array('b')
        self.frame_content = array('q')     # thousandths of a tick, -1 unknown
        self.frame_tick = array('q')        # submitting tick, explicit in version 3
        self.shown_seq, self.shown_t = array('Q'), array('q')
        self.hitches = []                   # (id, tick, from, to, kind)
        self.hitch_fns = defaultdict(list)  # id -> [(thread, count, total, name)]
        self.slow = defaultdict(list)       # tick -> [(ns, addr)]
        self.stalls = {}                    # tick -> (stalls, stall ms, max ms, built)
        self.interp = []                    # (tick, {reason: count}) for the 60 ticks before it
        self.procs = defaultdict(dict)      # scene index -> addr -> (calls, sum, max)
        self.gpu = []                       # (tick, frames, span, spanmax, between, {pass: ms})
        self.gpu_samples = GpuSamples()
        self.gpu_timeline = GpuPassTimeline() if gpu_passes else None
        self.worker = {}                    # submission ID -> (start ns, end ns)
        self.encoded_draws = {}             # submission ID -> draw calls, None if unavailable
        self.rt_gpu = {}                    # submission ID -> (accel ns, dispatch ns, measured jobs, expected jobs)
        self.scene_fns = defaultdict(list)  # scene index -> [(thread, count, total, name)]
        self.governor = []                  # (tick, level before, level after, fps, target): effect governor steps
        self.clocks = []                    # (t, {gpu_mhz|gpu_busy|gpu_max_mhz|cpu<policy>: value}), once a second
        self.names = {}
        with open(path, encoding='utf-8', errors='replace') as f:
            magic, _, version = f.readline().strip().partition(' ')
            if magic != 'mp6perf' or not version.isdecimal():
                raise SystemExit(f'{path}: not a performance capture')
            self.version = int(version)
            for line in f:
                if self.version >= 3 and not line.endswith('\n'):
                    break  # a capture that ended while writing a record
                kind, _, rest = line.rstrip('\n').partition(' ')
                try:
                    self._record(kind, rest)
                except (ValueError, IndexError):
                    pass  # a line cut short by the process ending
        self.budget = int(self.info.get('frame_budget_ns', 16666667))
        self.tick_budget = int(self.info.get('tick_budget_ns', self.budget))
        # A held real frame may present after later replays. Keep present
        # times in log order and index coverage by the matching submission.
        self.frame_presented = bytearray(len(self.frame_seq)) if self.version >= 3 else bytearray()
        if self.version >= 3:
            for seq in self.shown_seq:
                i = self.frame_index(seq)
                if i is not None:
                    self.frame_presented[i] = 1

    def _record(self, kind, rest):
        scene = len(self.scenes) - 1
        offset = self.tick_offset
        if kind == 'T':
            tick, *phases = map(int, rest.split())
            values = (tick + offset, *phases)
            if len(values) != 12 or any(not I64_MIN <= n <= I64_MAX for n in values):
                raise ValueError(rest)
            for column, value in zip(self.col, values):
                column.append(value)
        elif kind == 'F':
            t, seq, replay, *more = map(int, rest.split())
            tick = more[1] + offset if len(more) > 1 else -1
            if (not 0 <= seq <= U64_MAX or replay not in (0, 1)
                    or (self.version >= 3 and len(more) < 2)
                    or any(not I64_MIN <= n <= I64_MAX for n in (t, tick, *more))):
                raise ValueError(rest)
            self.frame_t.append(t)
            self.frame_seq.append(seq)
            self.frame_replay.append(replay)
            self.frame_content.append(more[0] if more else -1)
            self.frame_tick.append(tick)
        elif kind == 'D':
            seq, t = map(int, rest.split())
            if not 0 <= seq <= U64_MAX or not I64_MIN <= t <= I64_MAX:
                raise ValueError(rest)
            self.shown_seq.append(seq)
            self.shown_t.append(t)
        elif kind == 'K':
            ident, tick, start, end, what = rest.split()
            self.hitches.append((int(ident), int(tick) + offset, int(start), int(end), what))
        elif kind == 'H':
            ident, thread, count, total, name = rest.split(' ', 4)
            self.hitch_fns[int(ident)].append((thread, int(count), int(total), short(name)))
        elif kind == 'S':
            tick, t, name = rest.split(' ', 2)
            self.scenes.append((int(tick) + offset, int(t), name))
        elif kind == 'L':
            previous, restored, t = map(int, rest.split())
            if (not 0 <= previous <= I64_MAX or not 0 <= restored <= I64_MAX
                    or not 0 <= t <= I64_MAX or (self.restore_times and t < self.restore_times[-1])):
                raise ValueError(rest)
            self.restore_times.append(t)
            self.restores.append((previous, restored, t))
            self.tick_offset += previous - restored
        elif kind == 'I':
            for pair in rest.split():
                key, _, value = pair.partition('=')
                self.info[key] = value
        elif kind == 'B':
            tick, t, frame_ns, tick_ns = map(int, rest.split())
            tick += offset
            if t >= 0 and frame_ns > 0 and tick_ns > 0:
                if self.budget_times and t == self.budget_times[-1]:
                    self.budget_rows[-1] = (tick, t, frame_ns, tick_ns)
                else:
                    self.budget_times.append(t)
                    self.budget_rows.append((tick, t, frame_ns, tick_ns))
        elif kind == 'X':
            tick, ns, addr = rest.split()
            self.slow[int(tick) + offset].append((int(ns), addr))
        elif kind == 'J':
            tick, *pairs = rest.split()
            self.interp.append((int(tick) + offset, {k: int(v) for k, v in (p.split('=') for p in pairs)}))
        elif kind == 'C':
            tick, stalls, stall_ms, max_ms, built = rest.split()
            self.stalls[int(tick) + offset] = (int(stalls), float(stall_ms), float(max_ms), int(built))
        elif kind == 'E':
            addr, calls, total, worst = rest.split()
            self.procs[scene][addr] = (int(calls), int(total), int(worst))
        elif kind == 'G':
            tick, frames, span, spanmax, between, passes = (rest.split(' ', 5) + [''])[:6]
            rows = {}
            for item in passes.split('|'):
                name, _, ms = item.rpartition('=')
                if name:
                    rows[name] = float(ms)
            self.gpu.append((int(tick) + offset, int(frames), float(span), float(spanmax), float(between), rows))
        elif kind == 'U':
            seq, span, between, *rows = rest.split(maxsplit=3)
            passes = {}
            if rows:
                for item in rows[0].split('|'):
                    name, sep, ns = item.rpartition('=')
                    ns = int(ns)
                    if not sep or not name or ns < 0:
                        raise ValueError(rest)
                    passes[name] = passes.get(name, 0) + ns
            self.gpu_samples.add(int(seq), int(span), int(between), passes)
        elif kind == 'V' and self.gpu_timeline is not None:
            self.gpu_timeline.record(rest)
        elif kind == 'W':
            seq, start, end = map(int, rest.split())
            if 0 <= seq <= U64_MAX and 0 <= start <= end <= I64_MAX:
                self.worker[seq] = (start, end)
        elif kind == 'N':
            seq, draws = map(int, rest.split())
            if 0 <= seq <= U64_MAX and -1 <= draws < 0xffffffff:
                previous = self.encoded_draws.get(seq, 0)
                self.encoded_draws[seq] = None if draws == -1 or previous is None else previous + draws
        elif kind == 'R':
            seq, accel, dispatch, measured, expected = map(int, rest.split())
            if (all(0 <= n <= U64_MAX for n in (seq, accel, dispatch))
                    and 0 < expected <= U64_MAX and 0 <= measured <= expected):
                self.rt_gpu[seq] = (accel, dispatch, measured, expected)
        elif kind == 'Q':
            index, thread, count, total, name = rest.split(' ', 4)
            self.scene_fns[int(index)].append((thread, int(count), int(total), short(name)))
        elif kind == 'A':
            addr, name = rest.split(' ', 1)
            self.names[addr] = name.strip()
        elif kind == 'Y':
            tick, before, after, fps10, target = map(int, rest.split())
            self.governor.append((tick + offset, before, after, fps10 / 10.0, target))
        elif kind == 'P':
            t, *pairs = rest.split()
            values = {k: int(v) for k, _, v in (p.partition('=') for p in pairs)}
            self.clocks.append((int(t), values))

    def name(self, addr):
        return self.names.get(addr, '0x' + addr)

    def scene_rows(self, index):
        """The T rows [a, b) of scene `index` (-1: the whole capture)."""
        ticks = self.col[TICK]
        if index < 0:
            return 0, len(ticks)
        a = bisect_left(ticks, self.scenes[index][0])
        b = bisect_left(ticks, self.scenes[index + 1][0]) if index + 1 < len(self.scenes) else len(ticks)
        return a, b

    def frame_rows(self, index, a, b):
        """Submissions for tick rows [a, b), bounded by the scene change."""
        if self.version < 3:
            return bisect_left(self.frame_t, self.col[T][a]), bisect_right(self.frame_t, self.col[T][b - 1])
        first = bisect_left(self.frame_tick, self.col[TICK][a])
        last = bisect_right(self.frame_tick, self.col[TICK][b - 1])
        if index >= 0:
            first = bisect_left(self.frame_t, self.scenes[index][1], first, last)
            if index + 1 < len(self.scenes):
                last = bisect_left(self.frame_t, self.scenes[index + 1][1], first, last)
        return first, last

    def frame_index(self, seq):
        i = bisect_left(self.frame_seq, seq)
        return i if i < len(self.frame_seq) and self.frame_seq[i] == seq else None

    def budgets_at(self, t):
        """Display and simulation tick budgets effective at host time t."""
        i = bisect_right(self.budget_times, t) - 1
        if i >= 0:
            return self.budget_rows[i][2:]
        return self.budget, self.tick_budget

    def budget_epochs(self, start, end):
        """Starting budget and subsequent changes over a report's time window."""
        yield (start, *self.budgets_at(start))
        first, last = bisect_right(self.budget_times, start), bisect_right(self.budget_times, end)
        for i in range(first, last):
            yield self.budget_rows[i][1:]

    def scene_index(self, wanted=None):
        """The scene to report: the named one, else the one with the most ticks."""
        if not self.scenes:
            return -1
        spans = []
        for i, scene in enumerate(self.scenes):
            a, b = self.scene_rows(i)
            spans.append((b - a, i, scene[2]))
        if wanted:
            spans = [s for s in spans if s[2].lower() == wanted.lower()]
            if not spans:
                raise SystemExit(f'{self.path}: no scene {wanted}; it has '
                                 + ', '.join(sorted({s[2] for s in self.scenes})))
        return max(spans)[1]

    def cpu(self, i):
        """Row i's game-thread work in ms; a headless capture has only its processes."""
        c = self.col
        work = max(0, c[GAME][i] - c[SELF][i]) + c[ENDFRAME][i] + c[SEAL][i] + c[VIPOST][i]
        return max(work, c[PROCS][i]) * MS


def clock_summary(cap, t0, t1):
    """GPU and CPU clocks (P records, about one a second) between two capture
    times: {'n', 'gpu': spread of MHz, 'busy': spread of %, 'gpu_cap': lowest
    reported maximum MHz, 'cpu': {policy: spread of MHz}}, or None."""
    rows = [values for t, values in cap.clocks if t0 <= t <= t1]
    if not rows:
        return None
    gpu = [v['gpu_mhz'] for v in rows if 'gpu_mhz' in v]
    busy = [v['gpu_busy'] for v in rows if 'gpu_busy' in v]
    caps = [v['gpu_max_mhz'] for v in rows if 'gpu_max_mhz' in v]
    cpu = defaultdict(list)
    for values in rows:
        for key, value in values.items():
            if key.startswith('cpu') and key[3:].isdecimal():
                cpu[int(key[3:])].append(value)
    def stats(values):
        return dict(spread(values), min=min(values)) if values else None
    return {'n': len(rows), 'gpu': stats(gpu), 'busy': stats(busy),
            'gpu_cap': min(caps) if caps else None, 'cpu': {p: stats(v) for p, v in sorted(cpu.items())}}


def clock_lines(cap, clocks, out, indent=''):
    """The clock lines of one scene. Nothing for a capture that never asked
    (PC, captures older than clock telemetry)."""
    info = cap.info
    if 'clock_gpu' not in info and not cap.clocks:
        return
    if clocks and clocks['gpu']:
        g = clocks['gpu']
        text = (f"{indent}GPU clock    avg {g['avg']:.0f} MHz   min {g['min']:.0f}   max {g['max']:.0f} MHz"
                f"  ({g['n']} samples, one a second)")
        if 'gpu_min_mhz' in info or 'gpu_max_mhz' in info:
            text += f"; device range {info.get('gpu_min_mhz', '?')}-{info.get('gpu_max_mhz', '?')} MHz"
        if clocks['gpu_cap'] is not None and str(clocks['gpu_cap']) != info.get('gpu_max_mhz'):
            text += f", capped to {clocks['gpu_cap']} MHz at times"
        out(text)
        if clocks['busy']:
            b = clocks['busy']
            out(f"{indent}GPU busy     avg {b['avg']:.0f}%   min {b['min']:.0f}%   max {b['max']:.0f}%")
        elif info.get('gpu_busy', 'sysfs') != 'sysfs':
            out(f"{indent}GPU busy     not readable on this device ({info['gpu_busy']})")
    elif info.get('clock_gpu') == 'unreadable':
        out(f"{indent}GPU clock    not readable on this device ({info.get('gpu_clock_error', '?')})")
    elif 'clock_gpu' in info:
        out(f"{indent}GPU clock    no readings in this scene")
    if clocks and clocks['cpu']:
        ranges = {p: info.get(f'cpu{p}_range_mhz') for p in clocks['cpu']}
        out(f"{indent}CPU clock    " + '   '.join(
            f"policy{p} avg {s['avg']:.0f} (min {s['min']:.0f}, max {s['max']:.0f}"
            + (f" of {ranges[p]}" if ranges[p] else '') + ')' for p, s in clocks['cpu'].items()) + ' MHz')
    elif info.get('clock_cpu') == 'unreadable':
        out(f"{indent}CPU clock    not readable on this device")


def percentile(ordered, fraction):
    if not ordered:
        return 0.0
    return ordered[min(len(ordered) - 1, int(len(ordered) * fraction))]


def spread(values, scale=1.0):
    ordered = sorted(values)
    n = len(ordered)
    return {'avg': sum(ordered) * scale / n if n else 0.0, 'p50': percentile(ordered, 0.5) * scale,
            'p95': percentile(ordered, 0.95) * scale, 'p99': percentile(ordered, 0.99) * scale,
            'max': ordered[-1] * scale if n else 0.0, 'n': n}


def renderer_timings(cap, first, last):
    """Summarize submitted frames using the duration records for those IDs."""
    gpu = cap.gpu_samples
    spans, work = (array('Q'), array('Q')), (array('Q'), array('Q'))
    draws = ([], [])
    between, passes = array('Q'), defaultdict(lambda: array('Q'))
    accel, rays = array('Q'), array('Q')
    rt_frames = rt_measured = rt_expected = 0
    for i in range(first, last):
        seq, replay = cap.frame_seq[i], cap.frame_replay[i]
        j = gpu.index.get(seq)
        if j is not None:
            spans[replay].append(gpu.span_ns[j])
            between.append(gpu.between_ns[j])
            for name, ns in gpu.passes(j):
                passes[name].append(ns)
        render = cap.worker.get(seq)
        if render is not None:
            work[replay].append(render[1] - render[0])
            count = cap.encoded_draws.get(seq)
            if count is not None:
                draws[replay].append(count)
        rt = cap.rt_gpu.get(seq)
        if rt:
            accel_ns, rays_ns, measured, expected = rt
            rt_frames += 1
            rt_measured += measured
            rt_expected += expected
            if measured == expected:
                accel.append(accel_ns)
                rays.append(rays_ns)
    replays = sum(cap.frame_replay[first:last])
    return {
        'submitted': (last - first - replays, replays),
        'presented': sum(cap.frame_presented[first:last]),
        'gpu': (spread(spans[0] + spans[1], MS), spread(spans[0], MS), spread(spans[1], MS)),
        'between': spread(between, MS),
        'passes': sorted(((name, spread(rows, MS)) for name, rows in passes.items()),
                         key=lambda item: (-item[1]['avg'], item[0])),
        'worker': (spread(work[0] + work[1], MS), spread(work[0], MS), spread(work[1], MS)),
        'encoded_draws': (spread(draws[0] + draws[1]), spread(draws[0]), spread(draws[1])),
        'rt_frames': rt_frames, 'rt_measured': rt_measured, 'rt_expected': rt_expected,
        'accel': spread(accel, MS), 'rays': spread(rays, MS),
    }


def busy(fns, thread):
    """A hitch's or scene's sampled functions on one thread that are work, as
    (share of that thread's samples, name), and the share spent waiting."""
    rows = [f for f in fns if f[0] == thread]
    total = max((f[2] for f in rows), default=0)
    work, waiting = [], 0.0
    for _thread, count, _total, name in rows:
        share = 100.0 * count / total if total else 0.0
        if any(p in name for p in PACING) or (thread in 'rf' and any(w in name for w in WAITING)):
            waiting += share
        else:
            work.append((share, name))
    return work, waiting


def explain(cap, hitch, warm_until=None):
    """Why a frame came late: (category, what) from the ticks it spans, the
    pipelines built in them and what the two threads were sampled doing."""
    ident, tick, start, end, _kind = hitch
    c = cap.col
    # T records mark tick ends. Include only ticks whose time intervals
    # intersect the hitch. A C record cannot position its waits within a tick.
    a = bisect_right(c[T], start)
    b = min(len(c[T]), bisect_left(c[T], end) + 1)
    rows = range(a, b)
    load = warm_until is not None and tick < warm_until
    prefix = 'scene start: ' if load else ''
    stalls = [cap.stalls[c[TICK][i]] for i in rows if c[TICK][i] in cap.stalls]
    stall_ms = sum(s[1] for s in stalls)
    # Draws waiting for pipelines explain a hitch only when they are a fair
    # part of its lateness: a scene start's first ticks often hold a few ms of
    # waits inside a load that took hundreds (tablet w01: 7.2 ms of a 478 ms
    # gap was named a shader build).
    late_ms = max(0, end - start - hitch_budget(cap, hitch)) * MS
    if stall_ms >= 1.0 and stall_ms >= 0.25 * late_ms:
        return prefix + 'shader build overlap', (
            f'{sum(s[0] for s in stalls)} draws waited {stall_ms:.1f} ms for pipelines in overlapping ticks')
    game, _ = busy(cap.hitch_fns.get(ident, []), 'g')
    render, _ = busy(cap.hitch_fns.get(ident, []), 'r')
    worst = max((i for i in rows if cap.cpu(i) * 1e6 > cap.budgets_at(c[T][i])[1]), key=cap.cpu, default=None)
    if worst is not None:
        phases = {'game': max(0, c[GAME][worst] - c[SELF][worst]), 'submit': c[ENDFRAME][worst],
                  'seal': c[SEAL][worst], 'vi/post': c[VIPOST][worst]}
        phase = max(phases, key=phases.get)
        if game and any(w in game[0][1] for w in WAITING):
            what = render[0][1] if render else game[0][1]
            return prefix + 'game thread waiting on the renderer', what
        if game:
            return prefix + f'game thread ({phase})', game[0][1]
        slow = sorted(cap.slow.get(c[TICK][worst], []), reverse=True)
        if slow:
            return prefix + f'game thread ({phase})', 'process ' + cap.name(slow[0][1])
        if ident not in cap.hitch_fns and int(cap.info.get('hitches_unsampled', 0)):
            # The capture samples at most 30 hitches a second; at Quick Party
            # speed ticks over their short budget use that up.
            return prefix + f'game thread ({phase})', 'not sampled (over 30 hitches a second)'
        if ident in cap.hitch_fns and cap.info.get('platform') == 'android':
            # Other threads have samples. Android's sampler counts CPU time,
            # so a game thread with none was blocked, not working.
            return prefix + f'game thread ({phase})', 'no game thread samples (blocked)'
        return prefix + f'game thread ({phase})', 'not sampled'
    if render:
        return prefix + 'render thread', render[0][1]
    if game and not any(w in game[0][1] for w in WAITING):
        return prefix + 'game thread (between ticks)', game[0][1]
    return prefix + 'unexplained', 'no tick over budget and no samples'


def refresh_period_ns(cap):
    """The display's refresh period when the capture ran with vsync on, else None."""
    info = cap.info
    if info.get('vsync') != '1' or info.get('uncapped') == '1':
        return None
    hz = float(info.get('refresh_hz', 0) or 0)
    return 1e9 / hz if hz > 0 else None


def fifo_refreshes_shown(times, refresh, ahead=8):
    """Refreshes each frame after the first stayed on screen, from Present return times.

    With vsync the swap chain is FIFO (Fifo or FifoRelaxed): every frame is
    shown, for whole refreshes, in order. When Present RETURNED is not when
    the frame reached the screen -- the queue absorbs a frame handed over 1-2
    ms late. behind[k] = refreshes elapsed at present k minus frames presented
    (phase follows slow clock drift). A missed refresh is a lasting step up in
    it; a present that is late with the next one back on the grid is jitter,
    so steps are taken from the lowest value over the next `ahead` presents.
    """
    behind, phase = [0], times[0]
    for k, end in enumerate(times[1:], 1):
        slot = round((end - phase) / refresh)
        phase += 0.02 * ((end - phase) - slot * refresh)
        behind.append(slot - k)
    floor = [min(behind[k:k + ahead]) for k in range(len(behind))]
    return [1 + max(0, floor[k] - floor[k - 1]) for k in range(1, len(times))]


def measure(cap, scene_name=None, skip=120, index=None, *, start_tick=None, window_ticks=None):
    """Every number the report prints, for one scene of a capture."""
    if index is None:
        index = cap.scene_index(scene_name)
    c = cap.col
    a, b = cap.scene_rows(index)
    if index <= 0:
        a += 1  # the capture's first tick was only partly timed
    if start_tick is not None:
        a = bisect_left(c[TICK], start_tick, a, b)
        if a >= b or c[TICK][a] != start_tick:
            raise ValueError(f'{cap.path}: requested start tick {start_tick} is outside the measured scene')
    body = min(b, a + skip)
    if window_ticks is not None:
        if window_ticks < 2 or body + window_ticks > b:
            raise ValueError(f'{cap.path}: incomplete window of {window_ticks} ticks after skipping {skip}')
        b = body + window_ticks
        if c[TICK][b - 1] - c[TICK][body] != window_ticks - 1:
            raise ValueError(f'{cap.path}: missing simulation ticks within the comparison window')
    m = {'scene': cap.scenes[index][2] if index >= 0 else '(whole capture)', 'index': index, 'cap': cap,
         'first': c[TICK][a] if a < b else 0, 'rows': (body, b), 'warm': (a, body), 'n': b - body}
    if b <= body:
        return m
    rows = range(body, b)
    n = b - body
    t0, t1 = c[T][body], c[T][b - 1]
    m['time'] = t0, t1
    m['seconds'] = (t1 - t0) / 1e9
    m['tick_rate'] = (n - 1) / m['seconds'] if m['seconds'] > 0 else 0.0
    m['headless'] = not any(c[GAME][i] or c[ENDFRAME][i] for i in rows)
    m['cpu'] = spread([cap.cpu(i) for i in rows])
    m['phase'] = {
        'processes': sum(c[PROCS][body:b]) * MS / n,
        'drawing': sum(max(0, c[GAME][i] - c[SELF][i] - c[PROCS][i]) for i in rows) * MS / n,
        'submit': sum(max(0, c[ENDFRAME][i] - c[OVERLAY][i]) for i in rows) * MS / n,
        'overlay': sum(c[OVERLAY][body:b]) * MS / n,
        'seal': sum(c[SEAL][body:b]) * MS / n,
        'vi/post': sum(c[VIPOST][body:b]) * MS / n,
    }
    m['slack'] = spread([v * MS for v in c[SLACK][body:b]])
    m['late'] = [v * MS for v in c[LATE][body:b] if v > 1000000]
    # A tick that reached the throttle past its deadline never waited (slack 0):
    # its lateness is how far the game had fallen behind, not a timer waking late.
    waited = [i for i in range(body, b) if c[SLACK][i] > 0]
    m['waited'] = len(waited)
    m['behind'] = [c[LATE][i] * MS for i in range(body, b) if c[SLACK][i] == 0 and c[LATE][i] > 1000000]
    m['woke_late'] = [c[LATE][i] * MS for i in waited if c[LATE][i] > 1000000]
    m['draws'] = spread([float(v) for v in c[DRAWS][body:b]])
    warm_cpu = [cap.cpu(i) for i in range(a, body)]
    m['warm_cpu'] = spread(warm_cpu)
    m['warm_over'] = sum(v * 1e6 > cap.budgets_at(t)[1] for v, t in zip(warm_cpu, c[T][a:body]))

    # Frames: when each reached the screen, where the renderer recorded it.
    fa, fb = cap.frame_rows(index, body, b)
    sa, sb = bisect_left(cap.shown_t, t0), bisect_right(cap.shown_t, t1)
    m['frames'] = fb - fa
    m['on_screen'] = sb - sa > 1 and sb - sa >= 0.4 * (fb - fa)
    times = cap.shown_t[sa:sb] if m['on_screen'] else cap.frame_t[fa:fb]
    gaps = []
    late_frames, lost_ns = 0, 0
    for start, end in zip(times, times[1:]):
        if end <= start:
            continue
        gap = end - start
        gaps.append(gap * MS)
        budget = cap.budgets_at(end)[0]
        if gap > budget + budget // 2:
            late_frames += 1
            lost_ns += gap - budget
    m['present_calls'] = None
    refresh = refresh_period_ns(cap)
    if m['on_screen'] and refresh and len(times) > 2:
        m['present_calls'] = spread(gaps)
        shown_refreshes = fifo_refreshes_shown(times, refresh)
        gaps = []
        late_frames, lost_ns = 0, 0
        for k in range(1, len(times)):
            shown = shown_refreshes[k - 1] * refresh
            end = times[k]
            gaps.append(shown * MS)
            budget = cap.budgets_at(end)[0]
            if shown > budget + budget // 2:
                late_frames += 1
                lost_ns += shown - budget
    m['frame'] = spread(gaps)
    m['frame_p999'] = percentile(sorted(gaps), 0.999) if gaps else 0.0
    m['fps'] = len(gaps) / (sum(gaps) / 1000.0) if gaps else 0.0
    m['replays'] = sum(cap.frame_replay[fa:fb]) / (fb - fa) if fb > fa else 0.0
    m['late_frames'] = late_frames
    m['lost_ms'] = lost_ns * MS

    m['motion'] = motion(cap, sa, sb) if m['on_screen'] else None
    m['renderer'] = renderer_timings(cap, fa, fb) if cap.version >= 3 and fb > fa else None

    kinds = {h[4] for h in cap.hitches}
    want = 'frame' if 'frame' in kinds and m['on_screen'] else 'tick'
    m['hitches'] = sorted((h for h in cap.hitches if h[4] == want and t0 <= h[3] <= t1),
                          key=lambda h: h[2] - h[3])
    m['warm_until'] = c[TICK][body]
    scene_ticks = max(1, b - a)
    m['procs'] = sorted(((total * MS / scene_ticks, worst * MS, cap.name(addr))
                         for addr, (_calls, total, worst) in cap.procs.get(index, {}).items()), reverse=True)
    gpu = [g for g in cap.gpu if c[TICK][body] <= g[0] <= c[TICK][b - 1]]
    m['gpu'] = None
    if gpu:
        passes = defaultdict(float)
        for g in gpu:
            for name, ms in g[5].items():
                passes[name] += ms / len(gpu)
        m['gpu'] = {'span': sum(g[2] for g in gpu) / len(gpu), 'max': max(g[3] for g in gpu),
                    'between': sum(g[4] for g in gpu) / len(gpu),
                    'passes': sorted(passes.items(), key=lambda kv: -kv[1])}
    m['fns'] = {thread: busy(cap.scene_fns.get(index, []), thread) for thread in 'grf'}
    m['clocks'] = clock_summary(cap, t0, t1)
    first_tick, last_tick = cap.col[TICK][a], cap.col[TICK][b - 1]
    m['governor'] = [g for g in cap.governor if first_tick <= g[0] <= last_tick]
    return m


def motion(cap, sa, sb):
    """How evenly the game moves on screen: for each shown frame, the game
    time it advanced by against the time it was shown after the one before.
    None when the capture has no frame content (Unlocked FPS off, old file)."""
    c = cap.col
    errors, steps = [], []
    last = None
    for k in range(sa, sb):
        i = cap.frame_index(cap.shown_seq[k])
        if i is None or cap.frame_content[i] < 0:
            last = None
            continue
        row = min(max(1, bisect_left(c[T], cap.shown_t[k])), len(c[T]) - 1)
        period = (c[T][row] - c[T][row - 1]) * MS  # the tick this frame was shown in
        epoch = bisect_right(cap.restore_times, cap.frame_t[i]) if cap.restore_times else 0
        now = (cap.frame_content[i], cap.shown_t[k], epoch)
        if last is not None and now[2] == last[2] and 2.0 < period < 40.0:
            step = (now[0] - last[0]) / 1000.0 * period
            steps.append(step)
            errors.append(abs(step - (now[1] - last[1]) * MS))
        last = now
    return {'error': spread(errors), 'step': spread(steps)} if errors else None


def describe(cap, span=None):
    i = cap.info
    parts = [i.get('platform', '?')]
    if 'label' in i:
        parts.append(i['label'])
    if 'commit' in i:
        parts.append(i['commit'])
    if 'window' in i:
        parts.append(f"window {i['window']} render {i.get('render', '?')}")
    if 'tick_hz' in i:
        parts.append('free-running' if float(i['tick_hz']) == 0 else f"{float(i['tick_hz']):g} ticks/s")
    if 'refresh_hz' in i:
        parts.append(f"{float(i['refresh_hz']):g} Hz, vsync {'on' if i.get('vsync') == '1' else 'off'}")
    if i.get('uncapped') == '1':
        parts.append(f"uncapped requested, boot present mode {i.get('boot_present_mode', 'unknown')}")
    if i.get('gpu_boost', '0') != '0':
        # include/mp6_gpu_boost.h lever bits (the last value set in the capture)
        parts.append(f"gpu boost {i['gpu_boost']}")
    if span is None:
        span = 0, cap.budget_times[-1] if cap.budget_times else 0
    _, frame_budgets, tick_budgets = zip(*cap.budget_epochs(*span))
    for label, budgets in (('frame', frame_budgets), ('tick', tick_budgets)):
        if label == 'tick' and not cap.budget_rows and 'tick_budget_ns' not in i:
            continue
        low, high = min(budgets) * MS, max(budgets) * MS
        if low == high:
            parts.append(f'{label} budget {low:.2f} ms')
        else:
            parts.append(f'mixed {label} budgets {low:.2f} to {high:.2f} ms')
    settings = ' '.join(f'{k}={i[k]}' for k in ('unlocked_fps', 'widescreen', 'aa', 'ao', 'bloom', 'camera_effects',
                                                'shadows', 'per_pixel', 'rt_lighting', 'rt_ao', 'rt_gi', 'rt_pbr',
                                                'shadow_soft') if k in i)
    return ', '.join(parts) + ('\n  ' + settings if settings else '')


def line(label, s, unit='ms'):
    return (f"{label:<12} avg {s['avg']:7.2f}   p50 {s['p50']:7.2f}   p95 {s['p95']:7.2f}   "
            f"p99 {s['p99']:7.2f}   max {s['max']:7.2f} {unit}")


def frame_at_present(cap, t):
    shown = bisect_left(cap.shown_t, t)
    if shown < len(cap.shown_t) and cap.shown_t[shown] == t:
        return cap.frame_index(cap.shown_seq[shown])
    return None


def hitch_budget(cap, hitch):
    frame_ns, tick_ns = cap.budgets_at(hitch[3])
    return tick_ns if hitch[4] == 'tick' else frame_ns


def hitch_lines(cap, hitch, warm_until, out, detail=True):
    ident, tick, start, end, kind = hitch
    category, what = explain(cap, hitch, warm_until)
    out(f"  tick {tick}: {(end - start) * MS:6.1f} ms  {category}: {what}")
    if not detail:
        return
    if cap.version >= 3 and kind == 'frame':
        frame = frame_at_present(cap, end)
        if frame is not None:
            seq = cap.frame_seq[frame]
            samples = cap.gpu_samples
            j = samples.index.get(seq)
            gpu = 'missing' if j is None else f'{samples.span_ns[j] * MS:.2f} ms'
            slowest = max(samples.passes(j), key=itemgetter(1), default=None) if j is not None else None
            worker = cap.worker.get(seq)
            work = f'{(worker[1] - worker[0]) * MS:.2f} ms' if worker else 'missing'
            label = 'replay' if cap.frame_replay[frame] else 'real'
            evidence = f'      submission {seq} ({label}), render worker {work}, GPU span {gpu}'
            if slowest:
                evidence += f', longest recorded pass {slowest[0]} {slowest[1] * MS:.2f} ms'
            out(evidence)
    c = cap.col
    i = bisect_left(c[TICK], tick)
    if i < len(c[TICK]) and c[TICK][i] == tick and cap.cpu(i) * 1e6 > cap.budgets_at(c[T][i])[1]:
        out(f"      tick CPU {cap.cpu(i):.1f} ms = game {max(0, c[GAME][i] - c[SELF][i]) * MS:.1f} "
            f"submit {c[ENDFRAME][i] * MS:.1f} seal {c[SEAL][i] * MS:.1f} vi/post {c[VIPOST][i] * MS:.1f}")
        for ns, addr in sorted(cap.slow.get(tick, []), reverse=True)[:2]:
            out(f"      process {cap.name(addr)} {ns * MS:.1f} ms")
    for thread, title in (('g', 'game'), ('r', 'render'), ('f', 'frame')):
        work, _waiting = busy(cap.hitch_fns.get(ident, []), thread)
        for share, name in work[:3]:
            out(f"      {title:<6} {share:4.0f}%  {name}")


def timing_coverage(count, total):
    return f'{count}/{total} submissions sampled, {total - count} missing'


def renderer_report(timing, gpu_status, out):
    total = sum(timing['submitted'])
    out(f"present returned  {timing['presented']}/{total} submissions")
    for title, key, unit in (('render worker span (frame begun to handed over, waits for the game thread included)', 'worker', 'ms'),
                             ('GPU first to last pass', 'gpu', 'ms'),
                             ('WebGPU draws per rendered frame', 'encoded_draws', 'draws')):
        all_frames, *kinds = timing[key]
        if key == 'encoded_draws' and not all_frames['n']:
            continue
        status = f' (GPU timing {gpu_status})' if key == 'gpu' and gpu_status else ''
        out(f"{title}  {timing_coverage(all_frames['n'], total)}{status}")
        if all_frames['n']:
            out(line('  all frames', all_frames, unit))
        for label, submitted, stats in zip(('real', 'replay'), timing['submitted'], kinds):
            if submitted:
                coverage = timing_coverage(stats['n'], submitted)
                out((line('  ' + label, stats, unit) + f'  ({coverage})') if stats['n'] else f'  {label}  {coverage}')
    if timing['between']['n']:
        out(line('  between', timing['between']))
    if timing['passes']:
        out('GPU pass durations for frames with a recorded duration')
        for name, stats in timing['passes'][:10]:
            out(line('  ' + name, stats) + f"  ({stats['n']} samples)")
    if timing['rt_expected']:
        out(f"DXR native GPU timings  {timing['accel']['n']}/{timing['rt_frames']} submissions fully sampled, "
            f"{timing['rt_measured']}/{timing['rt_expected']} camera jobs sampled")
        if timing['accel']['n']:
            out(line('  accel', timing['accel']))
            out(line('  ray dispatch', timing['rays']))


def capture_completion_report(cap, out):
    if cap.info.get('stop_policy') == 'completed_only':
        out('Missing samples can include work still in flight when capture stopped.')
    for field, title in (('worker_dropped', 'render worker'), ('gpu_dropped', 'GPU')):
        dropped = int(cap.info.get(field, 0))
        if dropped:
            out(f'{title} timing results dropped during capture  {dropped}')


def report(m, out=print):
    cap = m['cap']
    out(f"{cap.path.name}: {describe(cap, m.get('time'))}")
    if m['n'] <= 0:
        out(f"scene {m['scene']}: no ticks after the first {m['warm'][1] - m['warm'][0]}; lower --skip")
        return
    warm = m['warm'][1] - m['warm'][0]
    out(f"scene {m['scene']}: {m['n']} ticks from tick {cap.col[TICK][m['rows'][0]]} "
        f"({m['seconds']:.1f} s, {m['tick_rate']:.2f} ticks/s), after {warm} skipped")
    if warm:
        out(f"  skipped start: tick CPU avg {m['warm_cpu']['avg']:.2f}, worst {m['warm_cpu']['max']:.1f} ms, "
            f"{m['warm_over']} over the tick budget")
    out('')
    if m['headless']:
        out(line('processes', m['cpu']))
        out('  headless capture: the game\'s processes are all that is timed')
    else:
        f = m['frame']
        if f['n']:
            where = 'from surface presents' if m['on_screen'] else 'handed to the renderer'
            low = 1000.0 / f['p99'] if f['p99'] else 0.0
            late_rate = 60 * m['late_frames'] / m['seconds'] if m['seconds'] else 0.0
            if m.get('present_calls'):
                where = 'on screen (vsync: refreshes each frame stayed up)'
            out(line('frame time', f))
            low_tenth = 1000.0 / m['frame_p999'] if m.get('frame_p999') else 0.0
            out(f"  {m['fps']:.1f} fps {where}, 1% low {low:.1f} fps, 0.1% low {low_tenth:.1f} fps, "
                f"{100 * m['replays']:.0f}% interpolated; "
                f"{m['late_frames']} late frames ({late_rate:.1f} a minute, "
                f"{m['lost_ms']:.0f} ms lost)")
            if m.get('present_calls'):
                out(line('present calls', m['present_calls']))
                out('  between Present returns: jitter the FIFO swap chain absorbs, not what the screen shows')
        if cap.info.get('uncapped') == '1' and not m['on_screen']:
            out('  successful surface presents could not be measured for this interval')
        if m.get('motion'):
            out(line('motion error', m['motion']['error']))
            step = m['motion']['step']
            out(f"  game time a frame moves by, against the time it is shown for; "
                f"steps p50 {step['p50']:.2f} p95 {step['p95']:.2f} max {step['max']:.2f} ms")
        out(line('tick CPU', m['cpu']))
        out('  ' + '   '.join(f'{k} {v:.2f}' for k, v in m['phase'].items() if v >= 0.005))
        s = m['slack']
        out(f"idle         avg {s['avg']:7.2f} ms left per tick; {len(m['woke_late'])} of {m['waited']} ticks that waited "
            f"woke over 1 ms late" + (f" (worst {max(m['woke_late']):.1f} ms)" if m['woke_late'] else ''))
        if m['behind']:
            out(f"             {len(m['behind'])} ticks reached the throttle over 1 ms past their deadline and did not "
                f"wait (the game fell behind; worst {max(m['behind']):.1f} ms)")
        d = m['draws']
        out(f"GX draws/tick avg {d['avg']:7.0f}   max {d['max']:7.0f}")
        lo, hi = cap.col[TICK][m['rows'][0]], cap.col[TICK][m['rows'][1] - 1]
        census = {}
        seconds = 0
        for tick, counts in cap.interp:
            if lo + 60 <= tick <= hi + 1:
                seconds += 1
                for reason, count in counts.items():
                    census[reason] = census.get(reason, 0) + count
        if census.get('ft-ticks'):
            ticks = census.pop('ft-ticks')
            frames = census.pop('ft-frames', 0)
            waits = [census.pop(k, 0) / ticks / 1000.0 for k in ('ft-park-us', 'ft-tick-us', 'ft-first-us')]
            slot = census.pop('ft-tickslot-us', 0) / ticks / 1000.0
            first_wait = census.pop('ft-firstwait-us', 0) / ticks / 1000.0
            built = census.pop('ft-firstbuilt', None)
            out(f"frame thread       {frames / seconds:.0f} frames a second; the game thread waited a tick: "
                f"{waits[0]:.2f} ms for it to stop, {waits[1]:.2f} ms for the tick's own frame, "
                f"{waits[2]:.2f} ms for the first frame after")
            if built is not None:
                out(f"                   of which: {slot:.2f} ms the tick's frame waited for a frame slot, "
                    f"{first_wait:.2f} ms the first frame waited for the renderer; "
                    f"first frame built for {100.0 * built / ticks:.0f}% of ticks")
        if seconds:
            shown = census.pop('ok', 0)
            refused = ', '.join(f'{k} {v / seconds:.0f}' for k, v in sorted(census.items(), key=lambda kv: -kv[1]))
            out(f"in-between frames  {shown / seconds:.0f} shown a second; refused a second: {refused or 'none'}")
    if m['renderer']:
        renderer_report(m['renderer'], cap.info.get('gpu_status'), out)
    elif m['gpu']:
        g = m['gpu']
        out(f"GPU          avg {g['span']:7.2f}   max {g['max']:7.2f} ms from first pass to last "
            f"({g['between']:.2f} between passes)")
        for name, ms in g['passes'][:10]:
            out(f"  {ms:7.3f}  {name}")
    elif not m['headless']:
        out('GPU          no pass timestamps in this capture')
    clock_lines(cap, m.get('clocks'), out)
    if m.get('governor'):
        steps = ', '.join(f'tick {t}: {x}->{y} at {fps:.0f} of {target} fps' for t, x, y, fps, target in m['governor'][:12])
        out(f"effect governor  {len(m['governor'])} level changes (1 no motion blur, 2 also no bloom, 3 also no depth of field): {steps}")
    capture_completion_report(cap, out)
    out('')
    out(f"hitches: {len(m['hitches'])}, longest first")
    for hitch in m['hitches'][:10]:
        hitch_lines(cap, hitch, m['warm_until'], out)
    if m['procs']:
        out('')
        out('processes (ms per tick over the whole scene, worst tick)')
        for avg, worst, name in m['procs'][:12]:
            out(f"  {avg:7.3f}  {worst:7.2f}  {name}")
    for thread, title in (('g', 'game thread'), ('r', 'render worker'), ('f', 'frame thread')):
        work, waiting = m['fns'][thread]
        if work or waiting:
            out('')
            out(f"hottest functions on the {title} (share of its samples; {waiting:.0f}% waiting)")
            for share, name in work[:20]:
                out(f"  {share:5.1f}%  {name}")


def playthrough(cap, skip, top, out=print):
    """Every scene of a capture: where frames came late, how often, and why."""
    out(f"{cap.path.name}: {describe(cap)}")
    scenes = [measure(cap, skip=skip, index=i) for i in range(len(cap.scenes))] or [measure(cap, skip=skip, index=-1)]
    scenes = [m for m in scenes if m['n'] > 0]
    if not scenes:
        raise SystemExit('no scene in this capture is longer than --skip ticks')
    seconds = sum(m['seconds'] for m in scenes)
    late = sum(m['late_frames'] for m in scenes)
    frames = sum(m['frame']['n'] for m in scenes)
    out(f"{len(scenes)} scenes, {seconds / 60:.1f} minutes after each scene's first {skip} ticks: {late} late frames "
        f"of {frames} ({100.0 * late / max(1, frames):.2f}%), {sum(m['lost_ms'] for m in scenes) / 1000:.1f} s lost")
    out('')
    out(f"{'scene':<14}{'minutes':>8}{'fps':>8}{'1% low':>8}{'late':>7}{'a minute':>10}{'worst ms':>10}{'tick CPU p99':>14}")
    merged = {}
    for m in scenes:
        row = merged.setdefault(m['scene'], {'seconds': 0.0, 'late': 0, 'worst': 0.0, 'gaps': 0, 'p99': 0.0, 'cpu': 0.0})
        row['seconds'] += m['seconds']
        row['late'] += m['late_frames']
        row['worst'] = max(row['worst'], m['frame']['max'])
        row['gaps'] += m['frame']['n']
        row['p99'] = max(row['p99'], m['frame']['p99'])
        row['cpu'] = max(row['cpu'], m['cpu']['p99'])
    for name, row in sorted(merged.items(), key=lambda kv: -kv[1]['late']):
        out(f"{name:<14}{row['seconds'] / 60:>8.1f}{row['gaps'] / row['seconds'] if row['seconds'] else 0:>8.1f}"
            f"{1000.0 / row['p99'] if row['p99'] else 0:>8.1f}{row['late']:>7}"
            f"{60 * row['late'] / row['seconds'] if row['seconds'] else 0:>10.1f}{row['worst']:>10.1f}{row['cpu']:>14.2f}")

    if any(m['renderer'] for m in scenes):
        out('')
        out('Render timing by scene  (p95 / p99 / max in ms, samples / submissions)')
        for m in scenes:
            timing = m['renderer']
            if not timing:
                continue
            parts = []
            real, replay = timing['submitted']
            for title, stats, total in (('worker', timing['worker'][0], real + replay),
                                        ('GPU real', timing['gpu'][1], real),
                                        ('GPU replay', timing['gpu'][2], replay)):
                if total:
                    stats_text = f"{stats['p95']:.2f} / {stats['p99']:.2f} / {stats['max']:.2f}" if stats['n'] else 'missing'
                    parts.append(f"{title} {stats_text} ({stats['n']}/{total})")
            if timing['rt_expected']:
                parts.append(f"DXR {timing['accel']['n']}/{timing['rt_frames']} submissions fully sampled")
            out(f"  {m['scene']} from tick {m['first']}   " + '   '.join(parts))
        capture_completion_report(cap, out)

    if 'clock_gpu' in cap.info or cap.clocks:
        out('')
        out('Clocks by scene')
        for m in scenes:
            out(f"  {m['scene']} from tick {m['first']}")
            clock_lines(cap, m.get('clocks'), out, indent='    ')

    causes = defaultdict(lambda: [0, 0.0, set(), 0.0])
    every = []
    for m in scenes:
        for hitch in m['hitches']:
            category, what = explain(cap, hitch, m['warm_until'])
            lost = max(0, hitch[3] - hitch[2] - hitch_budget(cap, hitch)) * MS
            entry = causes[(category, '' if category.endswith('shader build overlap') else what)]
            entry[0] += 1
            entry[1] += lost
            entry[2].add(m['scene'])
            entry[3] = max(entry[3], (hitch[3] - hitch[2]) * MS)
            every.append((hitch[3] - hitch[2], m, hitch))
    out('')
    out('hitch evidence, by time lost  (hitches, ms lost, longest ms, where)')
    for (category, what), (count, lost, where, longest) in sorted(causes.items(), key=lambda kv: -kv[1][1])[:top]:
        places = ' '.join(sorted(where)[:6]) + (' ...' if len(where) > 6 else '')
        out(f"  {count:5d} {lost:9.1f} {longest:8.1f}  {category}{': ' + what if what else ''}  [{places}]")
    out('')
    out('longest hitches')
    for _length, m, hitch in sorted(every, key=lambda e: -e[0])[:top]:
        out(f" {m['scene']}")
        hitch_lines(cap, hitch, m['warm_until'], out)
    unsampled = int(cap.info.get('hitches_unsampled', 0))
    if unsampled:
        out(f"\n{unsampled} hitches came faster than {30} a second and were not sampled")


def numbers(m):
    """The comparable numbers of one measurement, in report order."""
    rows = []
    if m['n'] <= 0:
        return rows
    if not m['headless'] and m['frame']['n']:
        rows += [('fps', m['fps'], True), ('frame time avg', m['frame']['avg'], False),
                 ('frame time p99', m['frame']['p99'], False), ('frame time max', m['frame']['max'], False),
                 ('late frames a minute', 60 * m['late_frames'] / m['seconds'] if m['seconds'] else 0.0, False)]
        if m.get('motion'):
            rows += [('motion error avg', m['motion']['error']['avg'], False),
                     ('motion error p95', m['motion']['error']['p95'], False)]
    rows += [('tick CPU avg', m['cpu']['avg'], False), ('tick CPU p95', m['cpu']['p95'], False),
             ('tick CPU p99', m['cpu']['p99'], False), ('tick CPU max', m['cpu']['max'], False)]
    if not m['headless']:
        rows += [('  ' + k, v, False) for k, v in m['phase'].items()]
        rows += [('idle avg', m['slack']['avg'], True), ('GX draws/tick avg', m['draws']['avg'], False)]
    if m['renderer']:
        timing = m['renderer']
        submitted = sum(timing['submitted'])
        for title, stats in (('Render worker', timing['worker'][0]), ('GPU span', timing['gpu'][0])):
            rows.append((title + ' coverage (%)', stats['n'] * 100 / submitted, True))
            if stats['n']:
                rows += [(f'{title} {key}', stats[key], False) for key in ('avg', 'p95', 'p99', 'max')]
        rows += [('  GPU pass: ' + name, stats['avg'], False) for name, stats in timing['passes']]
        if timing['rt_expected']:
            rows.append(('DXR camera job coverage (%)', 100 * timing['rt_measured'] / timing['rt_expected'], True))
        if timing['accel']['n']:
            rows += [('DXR accel p95', timing['accel']['p95'], False),
                     ('DXR ray dispatch p95', timing['rays']['p95'], False)]
    elif m['gpu']:
        rows.append(('GPU avg (legacy snapshots)', m['gpu']['span'], False))
        rows += [('  gpu: ' + name, ms, False) for name, ms in m['gpu']['passes']]
    rows += [('  proc: ' + name, avg, False) for avg, _worst, name in m['procs'][:25]]
    for thread, title in (('g', 'game%'), ('r', 'render%'), ('f', 'frame%')):
        rows += [(f'  {title}: {name}', share, False) for share, name in m['fns'][thread][0][:20]]
    return rows


def compare(a, b, out=print):
    out(f"A  {a['cap'].path}: {describe(a['cap'], a.get('time'))}")
    out(f"B  {b['cap'].path}: {describe(b['cap'], b.get('time'))}")
    if a['n'] <= 0 or b['n'] <= 0:
        raise SystemExit('one capture has no ticks for that scene')
    out(f"scene {a['scene']}: A {a['n']} ticks, B {b['n']} ticks")
    if a['scene'] != b['scene']:
        out(f"  note: B's scene is {b['scene']}")
    if abs(a['n'] - b['n']) > 0.1 * a['n']:
        out('  note: the two runs are not the same length; totals over the scene are not like for like')
    out('')
    out(f"{'':<40}{'A':>10}{'B':>10}{'B - A':>10}")
    left, right = dict((k, (v, up)) for k, v, up in numbers(a)), dict((k, (v, up)) for k, v, up in numbers(b))
    order = [k for k, _v, _u in numbers(a)] + [k for k, _v, _u in numbers(b) if k not in left]
    for key in order:
        if key.strip().lower().startswith(('gpu', 'render worker', 'dxr')) and (key not in left or key not in right):
            va = f'{left[key][0]:.2f}' if key in left else '-'
            vb = f'{right[key][0]:.2f}' if key in right else '-'
            out(f"{key[:40]:<40}{va:>10}{vb:>10}{'-':>10}")
            continue
        va, up = left.get(key, (0.0, False))
        vb = right.get(key, (0.0, up))[0]
        delta = vb - va
        if key.startswith('  ') and ':' in key and abs(delta) < 0.05:
            continue  # the long lists show only what moved
        pct = 100.0 * delta / va if va else 0.0
        mark = ''
        if abs(pct) >= 5 and abs(delta) >= 0.05:
            mark = '  better' if (delta > 0) == up else '  worse'
        out(f"{key[:40]:<40}{va:>10.2f}{vb:>10.2f}{delta:>+10.2f}  {pct:>+6.1f}%{mark}")
    out('')
    if any(key.startswith('  GPU pass: ') for key in order):
        out('GPU pass averages use frames with a recorded duration for each pass.')
    out('Run to run, expect a few percent of noise; repeat a run before trusting a small difference.')


def trace_event(tid, name, phase, ns, args, **fields):
    return dict(name=name, ph=phase, pid=1, tid=tid, ts=ns * US, args=args, **fields)


def trace_scenes(cap, tid):
    yield trace_event(tid, 'Capture settings', 'I', 0, cap.info, s='t')
    for tick, t, name in cap.scenes:
        yield trace_event(tid, name, 'I', t, {'tick': tick}, cat='scene', s='t')


def trace_restores(cap, tid):
    for previous, restored, t in cap.restores:
        yield trace_event(tid, 'Savestate restored', 'I', t,
                          {'previous_game_tick': previous, 'restored_game_tick': restored}, cat='scene', s='t')


def trace_budgets(cap, tid):
    for tick, t, frame_ns, tick_ns in cap.budget_rows:
        yield trace_event(tid, 'Budget changed', 'I', t,
                          {'tick': tick, 'frame_budget_ns': frame_ns, 'tick_budget_ns': tick_ns}, cat='budget', s='t')


def trace_ticks(cap, tid):
    c = cap.col
    for i, t in enumerate(c[T]):
        yield trace_event(tid, 'Tick CPU (ms)', 'C', t, {'elapsed': cap.cpu(i)})
        phases = {
            'processes': c[PROCS][i],
            'drawing': max(0, c[GAME][i] - c[SELF][i] - c[PROCS][i]),
            'submit': max(0, c[ENDFRAME][i] - c[OVERLAY][i]),
            'overlay': c[OVERLAY][i], 'seal': c[SEAL][i], 'vi_post': c[VIPOST][i],
        }
        yield trace_event(tid, 'Tick CPU phases (ms)', 'C', t, {k: v * MS for k, v in phases.items()})
        yield trace_event(tid, 'Tick pacing (ms)', 'C', t, {'slack': c[SLACK][i] * MS, 'late': c[LATE][i] * MS})
        pipeline = cap.stalls.get(c[TICK][i])
        if pipeline:
            stalls, stall_ms, max_ms, built = pipeline
            yield trace_event(tid, 'Shader pipeline work', 'I', t,
                              {'draws_waited': stalls, 'wait_ms': stall_ms, 'max_wait_ms': max_ms, 'built': built},
                              cat='shader', s='t')


def trace_frame_args(cap, i, scene_times):
    args = {'submission_id': str(cap.frame_seq[i]), 'frame_kind': 'replay' if cap.frame_replay[i] else 'real'}
    if cap.frame_tick[i] >= 0:
        args['tick'] = cap.frame_tick[i]
    if cap.frame_content[i] >= 0:
        args['content_milli'] = cap.frame_content[i]
    scene = bisect_right(scene_times, cap.frame_t[i]) - 1
    if scene >= 0:
        args['scene'] = cap.scenes[scene][2]
    return args


def trace_submissions(cap, tid, gpu_track, scene_times):
    """Device durations are counter samples indexed by host submission time."""
    gpu = cap.gpu_samples
    for i, (t, seq) in enumerate(zip(cap.frame_t, cap.frame_seq)):
        args = trace_frame_args(cap, i, scene_times)
        j = gpu.index.get(seq)
        if cap.version >= 3:
            args['gpu_sampled'] = j is not None
            args['render_worker_sampled'] = seq in cap.worker
        if j is not None:
            span, between = gpu.span_ns[j] * MS, gpu.between_ns[j] * MS
            args['gpu_span_ms'] = span
            args['gpu_between_passes_ms'] = between
            yield trace_event(gpu_track, 'GPU span at submission (ms)', 'C', t,
                              {'span': span, 'between_passes': between})
            passes = {name: ns * MS for name, ns in gpu.passes(j)}
            if passes:
                args['gpu_passes_ms'] = passes
                yield trace_event(gpu_track, 'GPU passes at submission (ms)', 'C', t, passes)
        rt = cap.rt_gpu.get(seq)
        if rt:
            accel, rays, measured, expected = rt
            args['dxr_jobs_measured'], args['dxr_jobs_expected'] = measured, expected
            if measured == expected:
                args['dxr_accel_ms'], args['dxr_ray_dispatch_ms'] = accel * MS, rays * MS
                durations = {'accel': accel * MS, 'ray_dispatch': rays * MS}
                yield trace_event(gpu_track, 'DXR GPU durations at submission (ms)', 'C', t, durations)
        yield trace_event(tid, 'Submit ' + args['frame_kind'], 'I', t, args, cat='submission', s='t')


def trace_workers(cap, tid, scene_times):
    # The render worker handles submissions in order. Its clock samples can
    # precede the caller's return from the submit API.
    for i, seq in enumerate(cap.frame_seq):
        render = cap.worker.get(seq)
        if render is not None:
            start, end = render
            yield trace_event(tid, 'Render worker elapsed', 'X', start, trace_frame_args(cap, i, scene_times),
                              cat='render', dur=(end - start) * US)


def trace_presents(cap, tid, scene_times):
    for seq, t in zip(cap.shown_seq, cap.shown_t):
        i = cap.frame_index(seq)
        args = trace_frame_args(cap, i, scene_times) if i is not None else {'submission_id': str(seq)}
        yield trace_event(tid, 'Present returned', 'I', t, args, cat='present', s='t')


def trace_legacy_gpu(cap, tid):
    c = cap.col
    for tick, _frames, span, spanmax, between, passes in cap.gpu:
        i = bisect_left(c[TICK], tick)
        if i < len(c[TICK]) and c[TICK][i] == tick:
            yield trace_event(tid, 'Legacy GPU snapshot (ms)', 'C', c[T][i],
                              {'average': span, 'max': spanmax, 'between_passes': between})
            if passes:
                yield trace_event(tid, 'Legacy GPU pass snapshot (ms)', 'C', c[T][i], passes)


def trace_hitches(cap, tid, want):
    name = 'Frame hitch' if want == 'frame' else 'Tick hitch'
    for ident, tick, start, end, kind in cap.hitches:
        if kind != want:
            continue
        hitch = ident, tick, start, end, kind
        evidence, detail = explain(cap, hitch)
        args = {'hitch_id': ident, 'tick': tick, 'evidence': evidence, 'detail': detail,
                'budget_ns': hitch_budget(cap, hitch)}
        if kind == 'frame':
            frame = frame_at_present(cap, end)
            if frame is not None:
                args['submission_id'] = str(cap.frame_seq[frame])
        yield trace_event(tid, name, 'X', start, args, cat='hitch', dur=max(0, end - start) * US)


def trace_events(cap):
    """Merge ordered event streams without buffering the generated trace."""
    tracks = ('Scenes', 'Game tick', 'Render worker', 'Submissions', 'Present calls', 'GPU measurements at submission',
              'Display hitches', 'Tick hitches', 'Budgets')
    scene, game, worker, submit, present, gpu, frame_hitch, tick_hitch, budgets = range(1, len(tracks) + 1)
    yield {'name': 'process_name', 'ph': 'M', 'pid': 1, 'tid': 0, 'args': {'name': 'Mario Party 6'}}
    for tid, title in enumerate(tracks, 1):
        yield {'name': 'thread_name', 'ph': 'M', 'pid': 1, 'tid': tid, 'args': {'name': title}}
    scene_times = [t for _tick, t, _name in cap.scenes]
    yield from merge(trace_scenes(cap, scene), trace_restores(cap, scene), trace_ticks(cap, game),
                     trace_workers(cap, worker, scene_times),
                     trace_submissions(cap, submit, gpu, scene_times), trace_presents(cap, present, scene_times),
                     trace_legacy_gpu(cap, gpu), trace_hitches(cap, frame_hitch, 'frame'),
                     trace_hitches(cap, tick_hitch, 'tick'), trace_budgets(cap, budgets), key=itemgetter('ts'))


def trace(cap, output, *, device=False):
    """Write the trace one event at a time for long play sessions."""
    path = Path(output)
    if path.resolve() == cap.path.resolve() or (path.exists() and cap.path.exists() and path.samefile(cap.path)):
        raise SystemExit('the trace output must differ from the capture')
    if device and (cap.gpu_timeline is None or not cap.gpu_timeline.starts):
        raise SystemExit('no individual WebGPU timestamps were recorded; use --profile or --gpu-passes '
                         'with a profiling-capable build and a timestamp-capable GPU')
    events = cap.gpu_timeline.events(cap) if device else trace_events(cap)
    with path.open('w', encoding='utf-8') as f:
        f.write('{"traceEvents":[\n')
        for i, event in enumerate(events):
            if i:
                f.write(',\n')
            f.write(json.dumps(event, separators=(',', ':')))
        f.write('\n],"displayTimeUnit":"ms"}\n')


def chart(m, path):
    """Tick CPU and frame time over the scene, as a PNG."""
    from PIL import Image, ImageDraw
    cap = m['cap']
    c = cap.col
    a, b = m['warm'][0], m['rows'][1]
    if b <= a:
        raise SystemExit('nothing to draw')
    width, height, left, top = 1600, 560, 60, 30
    plot_w, plot_h = width - left - 20, height - top - 40
    t0, t1 = c[T][a], max(c[T][b - 1], c[T][a] + 1)
    cpu = [cap.cpu(i) for i in range(a, b)]
    use_shown = m.get('on_screen')
    times = cap.shown_t if use_shown else cap.frame_t
    fa, fb = bisect_left(times, t0), bisect_right(times, t1)
    gaps = [(times[i], (times[i] - times[i - 1]) * MS) for i in range(fa + 1, fb)]
    budgets = list(cap.budget_epochs(t0, t1))
    top_ms = max(2.5 * max(frame * MS for _t, frame, _tick in budgets),
                 min(200.0, max(cpu + [g[1] for g in gaps] or [40.0]) * 1.05))
    img = Image.new('RGB', (width, height), 'white')
    d = ImageDraw.Draw(img)

    def x(t):
        return left + plot_w * (t - t0) / (t1 - t0)

    def y(ms):
        return top + plot_h * (1 - min(ms, top_ms) / top_ms)

    step = 5 if top_ms <= 50 else 10 if top_ms <= 100 else 25
    for ms in range(0, int(top_ms) + 1, step):
        d.line([(left, y(ms)), (left + plot_w, y(ms))], fill=(225, 225, 225))
        d.text((8, y(ms) - 6), f'{ms} ms', fill=(90, 90, 90))
    ends = [t for t, _frame, _tick in budgets[1:]] + [t1]
    points = [point for (start, frame, _tick), end in zip(budgets, ends)
              for point in ((x(start), y(frame * MS)), (x(end), y(frame * MS)))]
    d.line(points, fill=(120, 170, 120))
    if m['rows'][0] > a:
        d.rectangle([x(t0), top, x(c[T][m['rows'][0] - 1]), top + plot_h], fill=(245, 245, 235))
    for i, ms in zip(range(a, b), cpu):
        t = c[T][i]
        tick_budget = cap.budgets_at(t)[1] * MS
        d.line([(x(t), y(0)), (x(t), y(ms))], fill=(220, 90, 60) if ms > tick_budget else (240, 170, 90))
    for t, ms in gaps:
        frame_budget = cap.budgets_at(t)[0] * MS
        d.point((x(t), y(ms)), fill=(200, 30, 30) if ms > 1.5 * frame_budget else (60, 110, 220))
    d.text((left, 8), f"{cap.path.name}  {m['scene']}  orange: tick CPU   blue: frame time (red: late)   "
                      "green: frame budget   shaded: skipped start", fill=(0, 0, 0))
    d.text((left, height - 28), f"tick {c[TICK][a]}", fill=(90, 90, 90))
    d.text((left + plot_w - 80, height - 28), f"tick {c[TICK][b - 1]}", fill=(90, 90, 90))
    img.save(path)


def git_commit():
    try:
        return subprocess.run(['git', '-C', str(ROOT), 'rev-parse', '--short', 'HEAD'], capture_output=True, text=True,
                              timeout=10).stdout.strip() or 'unknown'
    except OSError:
        return 'unknown'


def other_games(exe):
    try:
        out = subprocess.run(['tasklist', '/FI', 'IMAGENAME eq mp6native*', '/FO', 'CSV', '/NH'],
                             capture_output=True, text=True, timeout=10).stdout
    except OSError:
        return 0
    return sum(1 for row in out.splitlines() if row.lower().startswith('"mp6native'))


def boot_present_mode(log):
    pattern = re.compile(r'Using surface format \w+, present mode (\w+)\b')
    with log.open(encoding='utf-8', errors='replace') as f:
        for line in f:
            match = pattern.search(line)
            if match:
                return match[1]
    return 'unknown'


def run(args, *, base_env=None, cwd=None, fresh=False):
    full = getattr(args, 'profile', False)
    gpu_passes = full or getattr(args, 'gpu_passes', False)
    etw = getattr(args, 'etw', False)
    profile_exe = ROOT / 'build/perf/runtime/mp6native.exe'
    exe = Path(args.exe or (profile_exe if (full or gpu_passes) and profile_exe.is_file() else EXE)).resolve()
    if not exe.exists():
        raise SystemExit(f'no build at {exe}')
    scene = args.scene.lower()
    label = args.label or time.strftime('%Y%m%d-%H%M%S')
    out_dir = ROOT / 'build' / 'perf' / scene
    out_dir.mkdir(parents=True, exist_ok=True)
    capture = out_dir / f'{label}.mp6perf'
    stacks = capture.with_suffix('.speedscope.json')
    etl = capture.with_suffix('.etl')
    if gpu_passes and args.no_gpu:
        raise SystemExit('--no-gpu conflicts with detailed GPU profiling')
    if full and sys.platform != 'win32':
        raise SystemExit('--profile requires the Windows CPU stack sampler; use --gpu-passes for a GPU timeline')
    detailed = gpu_passes or etw
    if detailed or fresh:
        products = [capture, capture.with_suffix('.log')]
        if full:
            products.extend((stacks, capture.with_suffix('.trace.json')))
        if gpu_passes:
            products.append(capture.with_suffix('.gpu.json'))
        if etw:
            products.append(etl)
        for product in products:
            if product.exists():
                raise SystemExit(f'profile output already exists: {product}; choose a fresh --label')
    interactive = scene == 'play'
    env = dict(os.environ if base_env is None else base_env, MP6_PERF=str(capture))
    if not interactive:
        env.update(MP6_LAUNCHER='0', MP6_BACKGROUND_QA='1', SDL_AUDIODRIVER='dummy',
                   MP6_TICK_HZ='0' if args.free_run else '60')
    elif args.free_run:
        env['MP6_TICK_HZ'] = '0'
    limit = 400000
    command = [str(exe)]
    if interactive:
        if args.ticks:
            env['MP6_PERF_TICKS'] = str(args.ticks)
    elif scene == 'boot':
        script = 'wait:1'
        env['MP6_PERF_TICKS'] = str(args.ticks or 1800)
    elif scene == 'fileseldll':
        # The real way in: boot, then Start through the warning and title.
        env['MP6_PERF_SCENE'] = scene
        env['MP6_PERF_TICKS'] = str(args.ticks or 1200)
        script = f'timeout:{limit};period:30;pressuntil:start/ovl.start/{scene}'
    else:
        env['MP6_PERF_SCENE'] = scene
        if args.ticks:
            env['MP6_PERF_TICKS'] = str(args.ticks)
        if re.fullmatch(r'w\d\ddll', scene):
            if scene == 'w01dll':
                # The party menu's defaults lead to the first board.
                env['MP6_BOOT_TO'] = 'mdparty'
                script = f'timeout:{limit};period:30;pressuntil:a/ovl.start/{scene};period:60;pressuntil:a/ovl.start'
            else:
                # Other boards load directly, with a computer party (as
                # tools/generate_shader_seed.py records them).
                env.update(MP6_BOOT_TO='mdsel', MP6_TEST_LOAD_DLL=scene, MP6_TEST_LOAD_DLL_HOLD='1')
                script = f'timeout:{limit};period:20;pressuntil:start/ovl.start/{scene};period:60;pressuntil:a/ovl.start'
            if not args.ticks:
                env['MP6_PERF_TICKS'] = '3600'
        else:
            env.update(MP6_BOOT_TO='selmenu', MP6_AUTO_START_TICKS='60,150', MP6_TEST_LOAD_DLL=scene,
                       MP6_TEST_LOAD_DLL_HOLD='1')
            script = f'timeout:{limit};waitev:ovl.start/{scene};period:30;pressuntil:a/ovl.start'
    if not interactive:
        command.extend([str(limit), '--input-script', script])
    if args.size:
        env['MP6_WINDOW_SIZE'] = args.size
    if args.unlocked:
        env['MP6_UNLOCKED_FPS'] = '1'
    if args.sample:
        env['MP6_PERF_SAMPLE'] = '2'
    if args.no_gpu:
        env['MP6_PERF_GPU'] = '0'
    extra = {}
    for pair in args.env:
        key, eq, value = pair.partition('=')
        if not eq:
            raise SystemExit(f'--env wants NAME=VALUE, not {pair}')
        env[key] = extra[key] = value
    detail_env = {}
    if detailed:
        detail_env['MP6_PERF'] = str(capture)
    if gpu_passes:
        detail_env.update(MP6_PERF_GPU='1', MP6_PERF_GPU_PASSES='1')
    if full:
        detail_env.update(MP6_PERF_SAMPLE='2', MP6_PERF_STACKS=str(stacks))
    for key, value in detail_env.items():
        if key in extra and extra[key] != value:
            raise SystemExit(f'detailed profiling requires {key}={value}')
    env.update(detail_env)
    if args.uncapped:
        for key, value in UNCAPPED_ENV.items():
            if key in extra and extra[key] != value:
                raise SystemExit(f'--uncapped requires {key}={value}')
        env.update(UNCAPPED_ENV)
    if not (detailed or fresh) and capture.exists():
        capture.unlink()
    host_cpus.apply_cpu_exclusion()
    others = other_games(exe)
    if others:
        print(f'note: {others} other game process(es) running; expect noisier numbers', flush=True)
    log = capture.with_suffix('.log')
    started = time.time()
    timeout = args.timeout
    if timeout is None and not interactive:
        timeout = 1800
    try:
        with perf_etw.record(etl) if etw else nullcontext():
            with open(log, 'x' if detailed or fresh else 'w', encoding='utf-8', errors='replace') as f:
                code = subprocess.run(command, cwd=cwd or exe.parent, env=env, stdout=f,
                                      stderr=subprocess.STDOUT, timeout=timeout).returncode
    except perf_etw.TraceError as error:
        raise SystemExit(str(error)) from error
    if etw:
        print(f'Windows Performance Analyzer trace: {etl}', flush=True)
    if not capture.exists():
        raise SystemExit(f'exit code {code} and no capture: {scene} never started; see {log}')
    if code and (detailed or fresh):
        raise SystemExit(f'game exited with code {code}; partial capture: {capture}; log: {log}')
    present_mode = boot_present_mode(log) if args.uncapped else None
    with open(capture, 'a', encoding='utf-8') as f:
        f.write(f'I label={label} commit={git_commit()} exe={exe.name}\n')
        if present_mode is not None:
            f.write(f'I uncapped=1 boot_present_mode={present_mode}\n')
        if extra:
            f.write('I ' + ' '.join(f'{k}={v}' for k, v in extra.items()) + '\n')
    print(f'{capture}  ({time.time() - started:.0f} s, exit code {code}, log {log.name})\n', flush=True)
    return capture


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = parser.add_subparsers(dest='command', required=True)

    def scene_options(p):
        p.add_argument('--scene', help='the scene of the capture to report (default: the longest)')
        p.add_argument('--skip', type=int, default=120, help='ticks left out at the start of a scene (default 120)')

    p = sub.add_parser('run', help='capture one scene of the release build and report it')
    p.add_argument('scene', help='play (interactive), boot, or an overlay such as m648dll or w01dll')
    p.add_argument('--ticks', type=int, help='stop this many ticks into the scene (default: its end; boards 3600)')
    p.add_argument('--label', help='the capture\'s name under build/perf/<scene>/ (default: the time)')
    p.add_argument('--size', help='window size, e.g. 1920x1080')
    p.add_argument('--unlocked', action='store_true', help='Unlocked FPS on')
    pacing = p.add_mutually_exclusive_group()
    pacing.add_argument('--free-run', action='store_true', help='no 60 Hz pacing: ticks run as fast as they can')
    pacing.add_argument('--uncapped', action='store_true',
                        help='enable Unlocked FPS and request VSync off while simulation stays at 60 Hz')
    p.add_argument('--sample', action='store_true', help='sample the game thread and the render worker')
    p.add_argument('--profile', action='store_true',
                   help='write Windows CPU call stacks for speedscope and host and GPU timelines for Perfetto')
    p.add_argument('--gpu-passes', action='store_true', help='write individual GPU pass intervals for Perfetto')
    p.add_argument('--etw', action='store_true', help='also record Windows CPU sampling and GPU scheduling to an ETL (elevated terminal)')
    p.add_argument('--no-gpu', action='store_true', help='leave GPU pass timestamps off')
    p.add_argument('--env', action='append', default=[], metavar='NAME=VALUE', help='any other lever for the game')
    p.add_argument('--exe', help='override the game executable')
    p.add_argument('--timeout', type=int, help='maximum run time in seconds (automated scenes default to 1800)')
    p.add_argument('--skip', type=int, default=120)
    p.add_argument('--chart', help='also write the timeline as a PNG')

    p = sub.add_parser('report', help='report one scene of a capture')
    p.add_argument('capture')
    scene_options(p)
    p.add_argument('--chart', help='also write the timeline as a PNG')

    p = sub.add_parser('hitches', help='every scene of a capture: where frames came late and why')
    p.add_argument('capture')
    p.add_argument('--skip', type=int, default=120, help='ticks left out at the start of each scene (default 120)')
    p.add_argument('--top', type=int, default=30, help='causes and hitches listed (default 30)')

    p = sub.add_parser('trace', help='export Chrome trace JSON for Perfetto')
    p.add_argument('capture')
    p.add_argument('output', help='path to the trace JSON')
    p.add_argument('--gpu', action='store_true', help='export individual passes on the WebGPU device clock')

    p = sub.add_parser('compare', help='compare two captures of the same scene')
    p.add_argument('a')
    p.add_argument('b')
    scene_options(p)

    p = sub.add_parser('target', help='measure a refresh target and rank controlled trials by actual present intervals')
    p.add_argument('baselines', nargs='+', metavar='BASELINE', help='one or more repeat captures')
    p.add_argument('--trial', action='append', nargs=2, default=[], metavar=('LABEL', 'CAPTURE'),
                   help='repeat a label to combine runs of the same experiment')
    p.add_argument('--hz', type=float, default=240, help='target presentations per second (default 240)')
    p.add_argument('--json', metavar='OUT', help='also save per-run measurements and ranked comparisons')
    p.add_argument('--after-event', metavar='KEY=VALUE', help='align the start to an exact [EVENT] in the game log, then apply --skip')
    p.add_argument('--window-ticks', type=int, help='measure exactly this many simulation ticks')
    scene_options(p)

    import perf_probe
    perf_probe.add_arguments(sub)
    args = parser.parse_args()
    if args.command == 'probe':
        try:
            perf_probe.execute(args, run=run, capture=Capture, measure=measure, spread=spread)
        except (OSError, ValueError) as error:
            parser.error(str(error))
        return 0
    if args.command == 'target':
        import perf_target
        def read(path, scene):
            cap = Capture(path, gpu_passes=True)
            m = perf_target.window_metrics(cap, scene, args.skip, args.after_event, args.window_ticks, measure)
            return perf_target.sample(m, args.hz, spread)
        baseline, trials = [], defaultdict(list)
        if args.skip < 0:
            parser.error('--skip must be nonnegative')
        try:
            for path in args.baselines:
                baseline.append(read(path, baseline[0]['scene'] if baseline else args.scene))
            for label, path in args.trial:
                if label == 'baseline':
                    parser.error('baseline is reserved for the reference runs')
                trials[label].append(read(path, baseline[0]['scene']))
            result = perf_target.compare_runs(baseline, trials, args.hz)
        except (OSError, ValueError) as error:
            parser.error(str(error))
        perf_target.report(result)
        if args.json:
            output = Path(args.json)
            inputs = args.baselines + [path for _label, path in args.trial]
            if any(output.resolve() == Path(name).resolve() or (output.exists() and output.samefile(name)) for name in inputs):
                parser.error('JSON output must differ from the input captures')
            output.write_text(json.dumps(result, indent=2) + '\n', encoding='utf-8')
        return 0
    if args.command == 'compare':
        a = measure(Capture(args.a), args.scene, args.skip)
        b = measure(Capture(args.b), args.scene or a['scene'], args.skip)
        compare(a, b)
        return 0
    if args.command == 'hitches':
        playthrough(Capture(args.capture), args.skip, args.top)
        return 0
    if args.command == 'trace':
        trace(Capture(args.capture, gpu_passes=args.gpu), args.output, device=args.gpu)
        print(args.output)
        return 0
    if args.command == 'run':
        path, scene = run(args), None if args.scene.lower() in ('play', 'boot') else args.scene
    else:
        path, scene = args.capture, args.scene
    full = args.command == 'run' and args.profile
    device = full or (args.command == 'run' and args.gpu_passes)
    cap = Capture(path, gpu_passes=device)
    m = measure(cap, scene, args.skip)
    report(m)
    missing = []
    if full:
        host_trace = path.with_suffix('.trace.json')
        trace(cap, host_trace)
        print(f'Host timeline: {host_trace}')
        stacks = path.with_suffix('.speedscope.json')
        if stacks.is_file() and stacks.stat().st_size:
            print(f'CPU stacks: {stacks}')
        else:
            missing.append(f'CPU stack samples unavailable (sampler={cap.info.get("sampler", "unknown")})')
    if device:
        if cap.gpu_timeline.starts:
            gpu_trace = path.with_suffix('.gpu.json')
            trace(cap, gpu_trace, device=True)
            print(f'GPU pass timeline: {gpu_trace} ({len(cap.gpu_timeline.starts)} intervals)')
        else:
            missing.append(f'GPU pass intervals unavailable (gpu_status={cap.info.get("gpu_status", "unknown")})')
    if missing:
        raise SystemExit(f'{", ".join(missing)}. Check the profiling build and {path.with_suffix(".log")}.')
    if args.chart:
        chart(m, args.chart)
        print(f'\n{args.chart}')
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
