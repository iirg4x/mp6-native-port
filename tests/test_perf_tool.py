"""tools/perf.py reads a capture (include/mp6_perf.h) into the right numbers."""
import io
import json
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from types import SimpleNamespace
from unittest import mock

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tools'))
import perf  # noqa: E402

MS = 1000000
TICK_NS = 16666667


def capture(game_ms, hitch_at=None, stall_at=None):
    """300 ticks of scene m648dll after 50 of selmenu; one frame per tick, shown 2 ms later."""
    lines = ['mp6perf 2', 'I platform=windows start_tick=10 frame_budget_ns=%d' % TICK_NS,
             'I window=1280x720 render=1280x720 tick_hz=60.000', 'S 10 0 selmenu']
    t = 0
    hitches = 0
    for tick in range(10, 360):
        if tick == 60:
            lines += ['E 1000 50 %d %d' % (50 * MS, 2 * MS), 'S 60 %d m648dll' % t]
        game = game_ms * MS
        late = 0
        if tick in (hitch_at, stall_at):
            game = 40 * MS
            late = 10 * MS  # the frame reaches the screen that much later
            hitches += 1
            lines.append('X %d %d 2000' % (tick, 38 * MS))
            lines.append('K %d %d %d %d frame' % (hitches, tick, t + 2 * MS, t + TICK_NS + late + 2 * MS))
            if tick == stall_at:
                lines.append('C %d 3 28.00 20.00 3' % tick)
            else:
                lines += ['H %d g 30 40 HuDecodeData' % hitches, 'H %d g 10 40 mp6_host_sleep_until_ns' % hitches,
                          'H %d r 5 5 [ntdll.dll] <- std::__1::__libcpp_condvar_wait' % hitches]
        t += TICK_NS
        # tick t game endframe overlay seal vipost late slack procs draws self
        lines.append('T %d %d %d %d %d %d %d 0 %d %d 400 %d' % (
            tick, t, game + 100000, 2 * MS, MS // 2, MS // 4, MS // 4, 10 * MS, game // 2, 100000))
        lines.append('F %d %d 0' % (t, tick))
        lines.append('D %d %d' % (tick, t + late + 2 * MS))
        if tick % 120 == 0:
            lines.append('G %d 120 3.000 4.000 0.500 EFB=2.000|GTAO pass=1.000' % tick)
    lines += ['E 2000 300 %d %d' % (300 * game_ms * MS // 2, 38 * MS), 'Q 1 g 90 200 Hu3DExec',
              'Q 1 g 100 200 [ntdll.dll] <- mp6_host_sleep_until_ns', 'Q 1 g 10 200 memcpy',
              'A 1000 SelMenuMain', 'A 2000 fn_1_ABC (m648dll/main.c:10)']
    return '\n'.join(lines) + '\n'


FIRST_ID = 9007199254741123


def correlated_capture():
    """Timing results deliberately arrive in a different order from submissions."""
    first, warm, real, replay, missing = range(FIRST_ID, FIRST_ID + 5)
    lines = ['mp6perf 3',
             'I gpu_status=ready gpu_dropped=1 worker_dropped=2 frame_budget_ns=4000000 tick_budget_ns=16000000',
             'S 0 0 menu', f'U {real} 5000000 1000000 EFB=3000000|AO resolve=1000000']

    def tick(number):
        return f'T {number} {(number + 1) * 10 * MS} 1000000 100000 0 100000 0 0 0 0 100 0'

    lines += [tick(0), f'F 12000000 {first} 0 -1 1', tick(1),
              'S 2 21000000 board', f'F 22000000 {warm} 0 2000 2', tick(2),
              f'F 31000000 {real} 0 3000 3', f'F 32000000 {replay} 1 3250 3', tick(3),
              f'F 41000000 {missing} 1 4250 4', tick(4),
              f'D {first} 14000000', f'D {warm} 23000000', f'D {real} 33000000',
              f'D {replay} 43000000', f'D {missing} 49000000',
              f'W {real} 30500000 32000000', f'W {first} 12000000 13000000',
              f'U {replay} 0 0', f'U {warm} 30000000 0 EFB=30000000',
              f'U {first} 10000000 0 EFB=10000000', 'U 17 50000000 0 EFB=50000000',
              f'R {real} 4000000 3000000 2 2', f'R {replay} 90000000 90000000 1 2',
              f'R {missing} 0 0 0 1', 'K 1 3 23000000 33000000 frame', 'K 2 4 33000000 43000000 frame']
    return '\n'.join(lines) + '\n'


class PerfToolTest(unittest.TestCase):
    def load(self, text):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / 'run.mp6perf'
            path.write_text(text, encoding='utf-8')
            return perf.Capture(path)

    def test_interactive_profile_launch_preserves_player_controls_and_existing_files(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            exe = root / 'build/perf/runtime/mp6native.exe'
            exe.parent.mkdir(parents=True)
            exe.touch()
            args = SimpleNamespace(exe=None, scene='play', label='session', free_run=False, ticks=None,
                                   size=None, unlocked=False, sample=False, no_gpu=False, env=[],
                                   timeout=None, uncapped=False, profile=True)

            def fake_run(command, env, timeout, **_kwargs):
                self.assertEqual(command, [str(exe)])
                self.assertIsNone(timeout)
                for key in ('MP6_LAUNCHER', 'SDL_AUDIODRIVER', 'MP6_BACKGROUND_QA', 'MP6_TICK_HZ', 'MP6_PERF_TICKS'):
                    self.assertNotIn(key, env)
                self.assertEqual(env['MP6_PERF_SAMPLE'], '2')
                self.assertEqual(env['MP6_PERF_GPU_PASSES'], '1')
                self.assertEqual(Path(env['MP6_PERF_STACKS']), Path(env['MP6_PERF']).with_suffix('.speedscope.json'))
                Path(env['MP6_PERF']).write_text(correlated_capture(), encoding='utf-8')
                return SimpleNamespace(returncode=0)

            with (mock.patch.object(perf, 'ROOT', root), mock.patch.object(perf.sys, 'platform', 'win32'),
                  mock.patch.dict(perf.os.environ, {}, clear=True), mock.patch.object(perf, 'other_games', return_value=0),
                  mock.patch.object(perf, 'git_commit', return_value='test'), mock.patch.object(perf.host_cpus, 'apply_cpu_exclusion'),
                  mock.patch.object(perf.subprocess, 'run', side_effect=fake_run) as launch):
                path = perf.run(args)
                before = path.read_bytes()
                with self.assertRaisesRegex(SystemExit, 'already exists'):
                    perf.run(args)
                launch.assert_called_once()
                self.assertEqual(path.read_bytes(), before)

    def test_uncapped_launch_keeps_real_time_and_records_present_mode(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            exe = root / 'mp6native.exe'
            exe.touch()
            args = SimpleNamespace(exe=exe, scene='m648dll', label='test', free_run=False, ticks=300,
                                   size=None, unlocked=False, sample=False, no_gpu=False,
                                   env=['MP6_LAUNCHER=1'], timeout=3, uncapped=True)

            def fake_run(_cmd, env, stdout, **_kwargs):
                self.assertEqual(env['MP6_LAUNCHER'], '1')
                for key, value in perf.UNCAPPED_ENV.items():
                    self.assertEqual(env[key], value)
                Path(env['MP6_PERF']).write_text(capture(4), encoding='utf-8')
                stdout.write('[AURORA INFO: aurora::gpu] Using surface format BGRA8Unorm, present mode Mailbox\n')
                return SimpleNamespace(returncode=0)

            with (mock.patch.object(perf, 'ROOT', root),
                  mock.patch.object(perf.host_cpus, 'apply_cpu_exclusion'),
                  mock.patch.object(perf, 'other_games', return_value=0),
                  mock.patch.object(perf, 'git_commit', return_value='pinned'),
                  mock.patch.object(perf.subprocess, 'run', side_effect=fake_run)):
                path = perf.run(args)
                self.assertIn('uncapped requested, boot present mode Mailbox', perf.describe(perf.Capture(path)))
                args.env = ['MP6_VSYNC=1']
                with self.assertRaisesRegex(SystemExit, '--uncapped requires MP6_VSYNC=0'):
                    perf.run(args)
                self.assertTrue(path.exists())

    def test_encoded_draws_join_rendered_frames_and_held_presents(self):
        _, _, real, replay, pending = range(FIRST_ID, FIRST_ID + 5)
        records = correlated_capture() + (
            f'W {replay} 32000000 32500000\n'
            f'N {real} 42\nN {replay} 0\nN {pending} 1\nN {real} 1\n'
        )
        metrics = perf.measure(self.load(records), scene_name='board', skip=1)
        frames, real_draws, replay_draws = metrics['renderer']['encoded_draws']
        self.assertEqual((frames['n'], frames['avg']), (2, 21.5))
        self.assertEqual((real_draws['n'], real_draws['avg']), (1, 43))
        self.assertEqual((replay_draws['n'], replay_draws['avg']), (1, 0))
        out = io.StringIO()
        perf.report(metrics, out=lambda line: out.write(line + '\n'))
        self.assertIn('WebGPU draws per rendered frame', out.getvalue())

        missing = self.load(records + f'N {real} -1\nN {real} 1\n')
        summary = perf.measure(missing, scene_name='board', skip=1)['renderer']['encoded_draws']
        self.assertEqual(summary[0]['n'], 1)
        self.assertIsNone(missing.encoded_draws[real])

    def test_fifo_refreshes_shown_ignores_present_jitter(self):
        refresh = 1e9 / 240
        # Every frame on its own refresh; Present returns up to 2 ms early or late.
        jitter = [0, 1.9e6, -1.6e6, 2.1e6, -2.0e6, 0, 0.5e6, -0.4e6] * 20
        times = [k * refresh + j for k, j in enumerate(jitter)]
        self.assertEqual(perf.fifo_refreshes_shown(times, refresh), [1] * (len(times) - 1))

    def test_fifo_refreshes_shown_counts_a_stall(self):
        refresh = 1e9 / 240
        times = [k * refresh for k in range(50)] + [(k + 3) * refresh for k in range(50, 100)]
        shown = perf.fifo_refreshes_shown(times, refresh)
        self.assertEqual(sum(1 for v in shown if v > 1), 1)
        self.assertEqual(shown[49], 4)
        self.assertEqual(sum(shown), 99 + 3)

    def test_scene_numbers(self):
        m = perf.measure(self.load(capture(4, hitch_at=200)))
        self.assertEqual(m['scene'], 'm648dll')
        self.assertEqual(m['n'], 300 - 120)
        self.assertAlmostEqual(m['tick_rate'], 60.0, places=1)
        # game 4 (its 0.1 ms of capture cost taken off) + submit 2 + seal 0.25 + vi/post 0.25
        self.assertAlmostEqual(m['cpu']['p50'], 6.5, places=3)
        self.assertAlmostEqual(m['cpu']['max'], 42.5, places=3)
        self.assertAlmostEqual(m['phase']['overlay'], 0.5, places=3)
        self.assertAlmostEqual(m['phase']['submit'], 1.5, places=3)
        self.assertTrue(m['on_screen'])
        self.assertAlmostEqual(m['fps'], 60.0, places=1)
        self.assertEqual(m['late_frames'], 1)
        self.assertAlmostEqual(m['lost_ms'], 10.0, places=3)
        self.assertEqual([h[1] for h in m['hitches']], [200])
        self.assertAlmostEqual(m['gpu']['span'], 3.0)
        self.assertEqual(m['gpu']['passes'][0], ('EFB', 2.0))
        self.assertEqual(m['procs'][0][2], 'fn_1_ABC (m648dll/main.c:10)')
        work, waiting = m['fns']['g']
        self.assertEqual(work[0], (45.0, 'Hu3DExec'))
        self.assertAlmostEqual(waiting, 50.0)
        out = io.StringIO()
        perf.report(m, out=lambda s: out.write(s + '\n'))
        text = out.getvalue()
        self.assertIn('hitches: 1', text)
        self.assertIn('game thread (game): HuDecodeData', text)
        self.assertIn('process fn_1_ABC (m648dll/main.c:10) 38.0 ms', text)
        self.assertNotIn('condvar_wait', text)  # the render worker was only waiting

    def test_playthrough_names_causes(self):
        cap = self.load(capture(4, hitch_at=200, stall_at=260))
        out = io.StringIO()
        perf.playthrough(cap, 120, 30, out=lambda s: out.write(s + '\n'))
        text = out.getvalue()
        self.assertIn('2 late frames', text)
        self.assertRegex(text, r'1\s+10\.0\s+26\.7\s+shader build')
        self.assertRegex(text, r'1\s+10\.0\s+26\.7\s+game thread \(game\): HuDecodeData')
        self.assertIn('3 draws waited 28.0 ms for pipelines', text)

    def test_other_scene_and_compare(self):
        m = perf.measure(self.load(capture(4)), scene_name='selmenu', skip=0)
        self.assertEqual(m['n'], 49)
        self.assertEqual(m['procs'][0][2], 'SelMenuMain')
        a, b = perf.measure(self.load(capture(4))), perf.measure(self.load(capture(6)))
        out = io.StringIO()
        perf.compare(a, b, out=lambda s: out.write(s + '\n'))
        row = [line for line in out.getvalue().splitlines() if line.startswith('tick CPU avg')][0]
        self.assertIn('+2.00', row)
        self.assertIn('worse', row)

    def test_motion_error(self):
        """Four frames a tick, each a quarter tick of game time on from the last:
        shown evenly the motion is exact, shown in a bunch it is not."""
        def text(offsets_ms):
            lines = ['mp6perf 2', 'I platform=windows start_tick=1 frame_budget_ns=4166667', 'S 1 0 m648dll']
            seq = 0
            for tick in range(1, 200):
                t = tick * TICK_NS
                lines.append('T %d %d 1000000 100000 0 100000 0 0 0 0 100 0' % (tick, t))
                for k, off in enumerate(offsets_ms):
                    seq += 1
                    lines.append('F %d %d 1 %d' % (t + off * MS, seq, tick * 1000 + 250 * k))
                    lines.append('D %d %d' % (seq, t + off * MS + MS))
            return '\n'.join(lines) + '\n'
        even = perf.measure(self.load(text([1, 1 + 25 / 6, 1 + 50 / 6, 1 + 75 / 6])), skip=10)
        self.assertLess(even['motion']['error']['max'], 0.01)
        bunched = perf.measure(self.load(text([1, 3, 5, 7])), skip=10)
        self.assertAlmostEqual(bunched['motion']['error']['p50'], 25 / 6 - 2, places=2)
        self.assertAlmostEqual(bunched['motion']['error']['max'], 16.667 - 6 - 25 / 6, places=2)
        self.assertIsNone(perf.measure(self.load(capture(4)))['motion'])

    def test_truncated_capture(self):
        text = capture(4)
        m = perf.measure(self.load(text[:len(text) // 2 + 7]))  # a process killed mid-line
        self.assertEqual(m['scene'], 'm648dll')
        self.assertGreater(m['n'], 0)

    def test_frame_timings_use_submission_ids_ticks_and_complete_samples(self):
        cap = self.load(correlated_capture())
        self.assertEqual(cap.tick_budget, 16 * MS)
        self.assertEqual(cap.budget, 4 * MS)
        menu = perf.measure(cap, 'menu', skip=0)
        self.assertEqual(menu['renderer']['gpu'][0]['avg'], 10)
        m = perf.measure(cap, 'board', skip=1)
        timings = m['renderer']
        self.assertEqual(timings['submitted'], (1, 2))
        self.assertEqual(timings['presented'], 3)
        self.assertEqual([s['n'] for s in timings['gpu']], [2, 1, 1])
        self.assertEqual(timings['gpu'][0]['avg'], 2.5)
        self.assertEqual(timings['gpu'][1]['max'], 5)
        self.assertEqual(timings['gpu'][2]['max'], 0)
        self.assertEqual(timings['worker'][0]['avg'], 1.5)
        self.assertEqual(timings['between']['avg'], 0.5)
        self.assertEqual([(name, s['avg'], s['n']) for name, s in timings['passes']],
                         [('EFB', 3, 1), ('AO resolve', 1, 1)])
        self.assertEqual((timings['rt_frames'], timings['rt_measured'], timings['rt_expected']), (3, 3, 5))
        self.assertEqual(timings['accel']['n'], 1)
        self.assertEqual(timings['accel']['avg'], 4)
        self.assertEqual(timings['rays']['avg'], 3)

        lines = []
        perf.report(m, out=lines.append)
        text = '\n'.join(lines)
        self.assertIn('GPU first to last pass  2/3 submissions sampled, 1 missing', text)
        self.assertIn('DXR native GPU timings  1/3 submissions fully sampled, 3/5 camera jobs sampled', text)
        self.assertIn(f'submission {FIRST_ID + 3} (replay), render worker missing, GPU span 0.00 ms', text)
        self.assertIn('GPU timing results dropped during capture  1', text)
        self.assertIn('render worker timing results dropped during capture  2', text)

        evidence = []
        perf.hitch_lines(cap, cap.hitches[0], 3, evidence.append)
        self.assertIn(f'submission {FIRST_ID + 2} (real), render worker 1.50 ms, GPU span 5.00 ms, '
                      'longest recorded pass EFB 3.00 ms', '\n'.join(evidence))

        lines = []
        perf.playthrough(cap, 0, 5, out=lines.append)
        self.assertTrue(any('menu from tick 1' in s and 'GPU real 10.00' in s for s in lines))
        self.assertTrue(any('board from tick 2' in s and 'GPU replay 0.00' in s for s in lines))

    def test_missing_gpu_results_are_missing_in_comparison(self):
        recorded = correlated_capture()
        without_gpu = '\n'.join(s for s in recorded.splitlines() if not s.startswith('U ')) + '\n'
        without_gpu = without_gpu.replace('gpu_status=ready', 'gpu_status=disabled')
        a = perf.measure(self.load(recorded), 'board', skip=1)
        b = perf.measure(self.load(without_gpu), 'board', skip=1)
        lines = []
        perf.compare(a, b, out=lines.append)
        self.assertRegex(next(s for s in lines if s.startswith('GPU span avg')), r'2\.50\s+-\s+-$')

        lines = []
        perf.report(b, out=lines.append)
        self.assertIn('GPU first to last pass  0/3 submissions sampled, 3 missing (GPU timing disabled)', lines)
        coverage = lines.index('GPU first to last pass  0/3 submissions sampled, 3 missing (GPU timing disabled)')
        self.assertTrue(lines[coverage + 1].lstrip().startswith('real'))

    def test_held_real_frame_can_present_after_replays(self):
        cap = self.load('\n'.join([
            'mp6perf 3', 'I frame_budget_ns=4000000', 'S 0 0 board',
            'T 0 10000000 1000000 100000 0 100000 0 0 0 0 100 0',
            'F 11000000 10 0 1200 1', 'F 12000000 11 1 1050 1',
            'F 13000000 12 1 1100 1', 'F 14000000 13 0 2000 1',
            'D 11 13000000', 'D 12 14000000', 'D 10 21000000',
            'K 1 1 14000000 21000000 frame', 'D 12 21500000', 'D 14 22000000',
            'U 10 4000000 0 Held frame=4000000',
            'T 1 30000000 1000000 100000 0 100000 0 0 0 0 100 0', '',
        ]))
        m = perf.measure(cap, skip=0)
        self.assertEqual(m['renderer']['submitted'], (2, 2))
        self.assertEqual(m['renderer']['presented'], 3)

        lines = []
        perf.hitch_lines(cap, cap.hitches[0], 1, lines.append)
        self.assertIn('submission 10 (real), render worker missing, GPU span 4.00 ms, '
                      'longest recorded pass Held frame 4.00 ms', '\n'.join(lines))
        presents = [e for e in perf.trace_events(cap) if e['name'] == 'Present returned']
        self.assertEqual([e['args']['submission_id'] for e in presents], ['11', '12', '10', '12', '14'])
        self.assertEqual([e['ts'] for e in presents], [13_000, 14_000, 21_000, 21_500, 22_000])

    def test_savestate_tick_jumps_keep_scenes_and_submissions_in_capture_order(self):
        cap = self.load('\n'.join([
            'mp6perf 3', 'S 40 0 menu',
            'F 9000000 100 0 40000 40',
            'T 40 10000000 1000000 0 0 0 0 0 0 0 0 0',
            'F 19000000 101 0 41000 41', 'C 41 1 2.00 2.00 1',
            'L 42 5 20000000', 'T 4 21000000 1000000 0 0 0 0 0 0 0 0 0',
            'S 5 21000000 board', 'B 5 21000000 16000000 16000000',
            'F 29000000 102 0 5000 5', 'C 5 2 3.00 2.00 2',
            'K 1 5 21000000 30000000 tick', 'X 5 800000 a0',
            'T 5 30000000 1000000 0 0 0 0 0 0 0 0 0',
            'F 39000000 103 0 6000 6',
            'L 7 90 40000000', 'T 89 41000000 1000000 0 0 0 0 0 0 0 0 0',
            'F 49000000 104 0 90000 90',
            'T 90 50000000 1000000 0 0 0 0 0 0 0 0 0',
            'D 100 10000000', 'D 101 20000000', 'D 102 30000000', 'D 103 40000000',
            'D 104 50000000', 'W 102 29000000 31000000', '',
        ]))
        self.assertEqual(list(cap.col[perf.TICK]), [40, 41, 42, 43, 44])
        self.assertEqual(list(cap.frame_tick), [40, 41, 42, 43, 44])
        self.assertEqual(list(cap.frame_content), [40000, 41000, 5000, 6000, 90000])
        self.assertEqual(cap.scene_rows(0), (0, 2))
        self.assertEqual(cap.scene_rows(1), (2, 5))
        self.assertEqual(perf.measure(cap, index=1, skip=0)['renderer']['submitted'], (3, 0))
        self.assertEqual(cap.budget_rows[0][0], 42)
        self.assertEqual(set(cap.stalls), {41, 42})
        self.assertEqual(cap.slow[42], [(800000, 'a0')])
        self.assertEqual(cap.hitches[0][1], 42)
        self.assertEqual(cap.worker, {102: (29 * MS, 31 * MS)})
        self.assertEqual(perf.motion(cap, 0, 5)['step']['n'], 2)
        restores = [e for e in perf.trace_events(cap) if e['name'] == 'Savestate restored']
        self.assertEqual([e['ts'] for e in restores], [20_000, 40_000])
        self.assertEqual(restores[0]['args'], {'previous_game_tick': 42, 'restored_game_tick': 5})

    def test_budgets_follow_present_and_tick_timestamps(self):
        lines = ['mp6perf 3', 'I frame_budget_ns=4000000 tick_budget_ns=8000000 stop_policy=completed_only',
                 'B 0 0 16000000 16000000', 'S 0 0 board']
        for tick in range(6):
            t = (tick + 1) * 10 * MS
            if 1 <= tick <= 4:
                lines.append(f'F {t - MS} {tick} 0 -1 {tick}')
            if tick == 3:
                lines += ['B 3 40000000 4000000 8000000', 'C 3 5 20.00 15.00 5']
            lines.append(f'T {tick} {t} 10000000 0 0 0 0 0 0 0 100 0')
        lines += ['D 1 20000000', 'D 2 30000000', 'D 3 40000000',
                  'K 1 3 30000000 40000000 frame', 'D 4 46000000', '']
        cap = self.load('\n'.join(lines))
        m = perf.measure(cap, skip=0)
        self.assertTrue(m['on_screen'])
        self.assertEqual(m['late_frames'], 1)
        self.assertEqual(m['lost_ms'], 6)
        self.assertEqual(perf.measure(cap, skip=3)['warm_over'], 1)
        self.assertIn('mixed frame budgets 4.00 to 16.00 ms', perf.describe(cap, m['time']))
        self.assertIn('mixed tick budgets 8.00 to 16.00 ms', perf.describe(cap, m['time']))
        self.assertNotIn('mixed', perf.describe(cap, (40 * MS, 60 * MS)))

        later_shader = perf.explain(cap, (42, 2, 20 * MS, 30 * MS, 'frame'))
        self.assertEqual(later_shader[0], 'unexplained')
        self.assertEqual(perf.explain(cap, cap.hitches[0])[0], 'shader build overlap')
        report = []
        perf.report(m, out=report.append)
        self.assertIn('Missing samples can include work still in flight when capture stopped.', report)

        events = list(perf.trace_events(cap))
        epochs = [event for event in events if event['name'] == 'Budget changed']
        self.assertEqual([event['ts'] for event in epochs], [0, 40_000])
        self.assertEqual(epochs[1]['args'], {'tick': 3, 'frame_budget_ns': 4 * MS, 'tick_budget_ns': 8 * MS})
        hitch = next(event for event in events if event['name'] == 'Frame hitch')
        self.assertEqual(hitch['args']['budget_ns'], 4 * MS)

    def test_trace_cli_keeps_host_timestamps_and_device_durations_distinct(self):
        with tempfile.TemporaryDirectory() as tmp:
            path, output = Path(tmp) / 'play.mp6perf', Path(tmp) / 'trace.json'
            path.write_text(correlated_capture(), encoding='utf-8')
            subprocess.run([sys.executable, str(ROOT / 'tools' / 'perf.py'), 'trace', str(path), str(output)],
                           check=True, capture_output=True)
            events = json.loads(output.read_text(encoding='utf-8'))['traceEvents']
        times = [event['ts'] for event in events if 'ts' in event]
        self.assertEqual(times, sorted(times))
        real_id, replay_id, missing_id = (str(FIRST_ID + n) for n in (2, 3, 4))

        def frame_event(name, seq):
            return next(e for e in events if e['name'] == name and e['args'].get('submission_id') == seq)

        submit = frame_event('Submit real', real_id)
        self.assertEqual(submit['ts'], 31000)
        self.assertEqual(submit['args']['scene'], 'board')
        self.assertEqual(submit['args']['tick'], 3)
        self.assertEqual(submit['args']['gpu_span_ms'], 5)
        self.assertEqual(submit['args']['gpu_passes_ms']['AO resolve'], 1)
        self.assertEqual(submit['args']['dxr_ray_dispatch_ms'], 3)
        self.assertEqual(frame_event('Present returned', real_id)['ts'], 33000)
        self.assertEqual(frame_event('Render worker elapsed', real_id)['ts'], 30500)
        self.assertEqual(frame_event('Render worker elapsed', real_id)['dur'], 1500)
        replay = frame_event('Submit replay', replay_id)
        self.assertTrue(replay['args']['gpu_sampled'])
        self.assertEqual(replay['args']['gpu_span_ms'], 0)
        self.assertEqual(replay['args']['dxr_jobs_expected'], 2)
        self.assertNotIn('dxr_ray_dispatch_ms', replay['args'])
        self.assertFalse(frame_event('Submit replay', missing_id)['args']['gpu_sampled'])
        gpu = [e for e in events if 'GPU' in e['name']]
        self.assertTrue(gpu)
        self.assertTrue(all(e['ph'] == 'C' and 'dur' not in e for e in gpu))
        self.assertFalse(any(e['args'].get('submission_id') == '17' for e in events))

    def test_truncated_gpu_record_and_version_one(self):
        text = correlated_capture() + f'U {FIRST_ID + 4} 4000000 0 EFB=4'
        m = perf.measure(self.load(text), 'board', skip=1)
        self.assertEqual(m['renderer']['gpu'][0]['n'], 2)

        cap = self.load(capture(4).replace('mp6perf 2', 'mp6perf 1', 1))
        self.assertAlmostEqual(perf.measure(cap)['gpu']['span'], 3)
        self.assertTrue(any(e['name'] == 'Legacy GPU snapshot (ms)' for e in perf.trace_events(cap)))

    def test_device_trace_preserves_overlap_order_gaps_and_quantized_passes(self):
        first, second = FIRST_ID + 2, FIRST_ID + 3
        origin = (1 << 63) + 17
        with tempfile.TemporaryDirectory() as tmp:
            path, output = Path(tmp) / 'play.mp6perf', Path(tmp) / 'gpu.json'
            path.write_text(correlated_capture() +
                            f'V {second} {origin+9000} 1 EFB=0,1000\n'
                            f'V {first} {origin} 4 EFB=0,5000|AO=2000,4000|EFB=6000,0|Present=7000,1000\n'
                            f'V {first} {origin} 2 invalid=0,1000|bad=0,-1\n'
                            f'V {first} {origin} 2 incomplete=0,1\n'
                            f'V {first} {perf.U64_MAX} 1 overflow=1,0\n'
                            f'V {first} {origin} 1 truncated=0,9', encoding='utf-8')
            self.assertIsNone(perf.Capture(path).gpu_timeline)
            cap = perf.Capture(path, gpu_passes=True)
            perf.trace(cap, output, device=True)
            events = json.loads(output.read_text(encoding='utf-8'))['traceEvents']
        slices = [e for e in events if e['ph'] == 'X']
        self.assertEqual([(e['name'], e['ts'], e['dur']) for e in slices],
                         [('EFB', 0, 5), ('AO', 2, 4), ('EFB', 6, 0), ('Present', 7, 1), ('EFB', 9, 1)])
        self.assertNotEqual(slices[0]['tid'], slices[1]['tid'])
        self.assertEqual(len({e['tid'] for e in slices}), 2)
        self.assertEqual([e['args']['frame_kind'] for e in slices], ['real'] * 4 + ['replay'])
        self.assertEqual(slices[-1]['args']['submission_id'], str(second))
        self.assertFalse(any('DXR' in e['name'] for e in events))

    def test_missing_gpu_queries_leave_existing_export_intact(self):
        with tempfile.TemporaryDirectory() as tmp:
            path, output = Path(tmp) / 'old.mp6perf', Path(tmp) / 'gpu.json'
            path.write_text(correlated_capture(), encoding='utf-8')
            output.write_text('previous trace', encoding='utf-8')
            with self.assertRaisesRegex(SystemExit, 'no individual'):
                perf.trace(perf.Capture(path, gpu_passes=True), output, device=True)
            self.assertEqual(output.read_text(encoding='utf-8'), 'previous trace')


if __name__ == '__main__':
    unittest.main()
