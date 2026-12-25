"""Target refresh-rate reports use surface presents and exactly aligned simulation windows."""
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tools'))
import perf  # noqa: E402
import perf_target  # noqa: E402

MS = 1_000_000


def timing_capture(*records, version=3, omit_tick=None, tick_ms=10):
    tick_ns = tick_ms * MS
    lines = [
        f'mp6perf {version}',
        'I render=2560x1440 window=2560x1440 rt_ao=1 rt_gi=1 rt_pbr=0 refresh_hz=240.000 '
        'worker_dropped=0 gpu_dropped=0 unrelated_setting=ignored',
        'S 9 0 menu',
        f'S 10 {10 * tick_ns - tick_ns // 2} m606dll',
        f'S 17 {17 * tick_ns - tick_ns // 2} next',
    ]
    for tick in range(9, 19):
        if tick != omit_tick:
            lines.append(f'T {tick} {tick * tick_ns} 1000000 100000 0 0 0 0 0 0 100 0')
    return '\n'.join([*lines, *records]) + '\n'


class PerfTargetTest(unittest.TestCase):
    def setUp(self):
        workspace = tempfile.TemporaryDirectory()
        self.addCleanup(workspace.cleanup)
        self.root = Path(workspace.name)

    def load(self, *records, filename='round.mp6perf', **capture_options):
        path = self.root / filename
        path.write_text(timing_capture(*records, **capture_options), encoding='utf-8')
        return perf.Capture(path, gpu_passes=True)

    def window(self, cap, **kwargs):
        options = {'skip': 0, 'after_event': None, 'window_ticks': None}
        options.update(kwargs)
        return perf_target.window_metrics(cap, 'm606dll', measure=perf.measure, **options)

    def test_aligns_exact_event_in_scene_before_applying_skip(self):
        cap = self.load(filename='timing.mp6perf')
        log = self.root / 'game.log'
        log.write_text(
            '[EVENT] round.play=25 tick=9\n'
            '[EVENT] roundXplay=25 tick=10\n'
            '[EVENT] round.play=250 tick=10\n'
            '[EVENT] round.play=25 status=ok tick=12\n'
            '[EVENT] round.play=25 tick=17\n', encoding='utf-8')

        metrics = self.window(cap, skip=2, after_event='round.play=25', window_ticks=3)

        self.assertEqual(metrics['first'], 12)
        a, b = metrics['rows']
        self.assertEqual(list(cap.col[perf.TICK][a:b]), [14, 15, 16])
        self.assertEqual(metrics['time'], (140 * MS, 160 * MS))

    def test_rejects_ambiguous_and_incomplete_event_windows(self):
        cap = self.load()
        log = cap.path.with_suffix('.log')
        log.write_text('[EVENT] round.play=25 tick=12\n[EVENT] round.play=25 tick=13\n', encoding='utf-8')
        with self.assertRaisesRegex(ValueError, r'expected one round\.play=25.*found 2'):
            self.window(cap, after_event='round.play=25', window_ticks=2)
        with self.assertRaisesRegex(ValueError, 'found 0'):
            self.window(cap, after_event='round.play=26', window_ticks=2)
        log.write_text('[EVENT] round.play=25 tick=15\n', encoding='utf-8')
        with self.assertRaisesRegex(ValueError, 'incomplete window'):
            self.window(cap, skip=1, after_event='round.play=25', window_ticks=2)
        log.write_text('[EVENT] round.play=25 tick=12\n', encoding='utf-8')
        missing_tick = self.load(omit_tick=13)
        with self.assertRaisesRegex(ValueError, 'missing simulation ticks'):
            self.window(missing_tick, after_event='round.play=25', window_ticks=2)
        restored = self.load('L 14 12 145000000')
        with self.assertRaisesRegex(ValueError, 'savestate restores'):
            self.window(restored, after_event='round.play=25', window_ticks=2)

    def test_fps_uses_all_window_presents_and_stage_totals_use_joined_frames(self):
        cap = self.load(
            'F 112000000 100 0 11000 11',  # older submission displayed in range
            'F 119000000 101 0 12000 12',  # hidden submission
            'F 123000000 102 1 12000 12',
            'F 129000000 103 1 12000 13',
            'F 132000000 104 1 11750 13',
            'F 133000000 105 1 -1 13',
            'F 137000000 106 1 11000 13',
            'F 143000000 107 0 14000 14',
            'D 998 119000000',  # outside the time window
            'D 999 120000000',  # successful presents need no matching F record
            'D 100 124000000',
            'D 102 128000000',
            'D 103 132000000',
            'D 104 136000000',
            'D 105 140000000',
            'D 106 144000000',
            'D 107 148000000',
            'D 1000 153000000',
            'D 1001 160000000',
            'D 1002 161000000',
            'U 101 99000000 0 Hidden=99000000',
            'U 102 11000000 3000000 EFB=4000000|AO=2000000|Composite=1000000|UI=1000000',
            'V 103 800000000 2 Material=0,1000000|EFB=1000000,2000000',
            'V 102 900000000 5 UI=10000000,1000000|Composite=7000000,1000000|'
            'Covered=1000000,1000000|EFB=0,4000000|AO=3000000,3000000',
            'V 101 10000000 2 HiddenA=0,1000|HiddenB=100000000,1000',
            'V 1000 10000000 2 UnjoinedA=0,1000|UnjoinedB=100000000,1000',
            'W 100 112000000 124000000',
            'W 102 122000000 128000000',
            'R 102 1000000 2000000 4 4',
            'R 103 35000000 65000000 3 4',
        )
        result = perf_target.sample(self.window(cap, skip=2, window_ticks=5), 240, perf.spread)

        self.assertEqual(result['settings'], {'render': '2560x1440', 'window': '2560x1440',
                                             'rt_ao': '1', 'rt_gi': '1', 'rt_pbr': '0', 'refresh_hz': '240.000'})
        self.assertEqual(result['submitted'], {'real': 2, 'replay': 5})
        self.assertEqual(result['presented'], {'real': 1, 'replay': 5, 'total': 10, 'unmatched': 4})
        groups = result['present_intervals_by_submission_tick_ms']
        self.assertEqual(groups['within_tick']['n'], 3)
        self.assertEqual(groups['across_ticks']['n'], 2)
        self.assertEqual(groups['across_ticks']['p95'], 4.0)
        self.assertEqual(result['gap_ms']['n'], 9)
        self.assertAlmostEqual(result['gap_ms']['avg'], 40 / 9)
        self.assertAlmostEqual(result['fps'], 225)
        self.assertEqual(result['over_budget'], 2)
        self.assertEqual(result['poses'], {'known_poses': 5, 'exact': 4, 'duplicate': 1, 'backward': 1})
        self.assertEqual(result['gpu_interval_frames'], 2)
        self.assertEqual({name: value for name, value in result['gpu_gaps_ms_per_frame'].items() if value},
                         {'AO -> Composite': 0.5, 'Composite -> UI': 1.0})
        for name, duration in (
            ('WebGPU first-to-last span', 11),
            ('Inside named WebGPU passes (union)', 8),
            ('Between named WebGPU passes', 3),
            ('DXR acceleration structures', 1),
            ('DXR ray dispatch', 2),
            ('Render worker elapsed (includes waits)', 6),
        ):
            with self.subTest(stage=name):
                self.assertEqual(result['stages_ms'][name]['n'], 1)
                self.assertEqual(result['stages_ms'][name]['avg'], duration)

    def test_ignores_malformed_timestamp_records_without_fabricating_metrics(self):
        cap = self.load(
            'F 120000000 101 0 12000 12',
            'F 130000000 102 1 12500 13',
            'D 101 120000000',
            'D 102 130000000',
            'D 101 malformed',
            'D 103 9223372036854775808',
            'W 101 130000000 120000000',
            'U 101 5000000 1000000 pass=malformed',
            'V 101 900000000 2 Valid=1000000,1000000|Malformed=2000000,-1',
            'R 102 0 0 0 1',
        )
        result = perf_target.sample(self.window(cap, skip=2, window_ticks=2), 240, perf.spread)

        self.assertEqual(result['fps'], 100)
        self.assertEqual(result['gap_ms']['n'], 1)
        self.assertEqual(result['stages_ms'], {})
        self.assertEqual(result['gpu_interval_frames'], 0)
        self.assertEqual(result['gpu_gaps_ms_per_frame'], {})

    def test_reports_missing_surface_timestamps_and_invalid_target(self):
        cap = self.load('F 120000000 101 0 12000 12', 'F 130000000 102 1 12500 13', 'D 101 120000000')
        metrics = self.window(cap, skip=2, window_ticks=2)
        with self.assertRaisesRegex(ValueError, 'successful surface presents'):
            perf_target.sample(metrics, 240, perf.spread)
        for hz in (0, -1, float('nan'), float('inf')):
            with self.subTest(hz=hz), self.assertRaisesRegex(ValueError, 'finite and positive'):
                perf_target.sample(metrics, hz, perf.spread)
        with self.assertRaisesRegex(ValueError, 'version 3'):
            perf_target.sample(self.window(self.load(version=2)), 240, perf.spread)

    def test_rejects_flat_or_reversed_surface_timestamps(self):
        for presents in ((120, 120), (120, 126, 125, 130)):
            with self.subTest(presents=presents):
                cap = self.load(*(f'D {100 + i} {t * MS}' for i, t in enumerate(presents)))
                with self.assertRaisesRegex(ValueError, 'valid timestamps'):
                    perf_target.sample(self.window(cap, skip=2, window_ticks=2), 240, perf.spread)

    def test_same_timestamp_presents_still_count_when_time_advances(self):
        cap = self.load('D 101 120000000', 'D 102 120000000', 'D 103 130000000')
        result = perf_target.sample(self.window(cap, skip=2, window_ticks=2), 240, perf.spread)
        self.assertEqual(result['presented'], {'real': 0, 'replay': 0, 'total': 3, 'unmatched': 3})
        self.assertEqual(result['fps'], 200)
        self.assertEqual(result['gap_ms']['n'], 2)
        self.assertIsNone(result['min_presents_in_one_second'])

    def test_rolling_second_finds_a_lull_across_whole_second_boundaries(self):
        times_ms = (5000, 5100, 5400, 5500, 5620, 6520, 6700, 6950, 7000, 7100, 7450, 7775, 8000)
        cap = self.load(*(f'D {100 + i} {t * MS}' for i, t in enumerate(times_ms)), tick_ms=500)
        result = perf_target.sample(self.window(cap), 240, perf.spread)
        self.assertEqual(result['min_presents_in_one_second'], 1)

        # One full rolling second includes its opening timestamp, but excludes its closing timestamp.
        cap = self.load('D 101 5000000000', 'D 102 5500000000', 'D 103 6000000000', tick_ms=500)
        result = perf_target.sample(self.window(cap, window_ticks=3), 240, perf.spread)
        self.assertEqual(result['min_presents_in_one_second'], 2)

    def test_reads_complete_interop_contexts_and_ignores_malformed_footer(self):
        cap = self.load('D 101 120000000', 'D 102 130000000', filename='timing.mp6perf')
        (self.root / 'game.log').write_text(
            'MP6_RT_INTEROP_PROFILE queue=shared ring=4 attempts=17 jobs=15 camera_jobs=2:10,3:5 '
            'slot_waits=2 slot_ms=3.125 record_ms=2.5\n'
            'MP6_RT_INTEROP_PROFILE queue=private ring=4 attempts=9 jobs=9 camera_jobs=- '
            'slot_waits=0 slot_ms=nan record_ms=1\n'
            'MP6_RT_INTEROP_PROFILE queue=shared ring=4 attempts=2 jobs=1 camera_jobs=2:',
            encoding='utf-8',
        )
        result = perf_target.sample(self.window(cap, skip=2, window_ticks=2), 240, perf.spread)
        self.assertEqual(result['interop_contexts'], [
            {'queue': 'shared', 'ring': 4, 'attempts': 17, 'jobs': 15, 'camera_jobs': {'2': 10, '3': 5},
             'slot_waits': 2, 'slot_ms': 3.125, 'record_ms': 2.5},
        ])

    @staticmethod
    def run_summary(fps, p95, *, scene='m606dll', ticks=10, rt_ao='1', **settings):
        return {'scene': scene, 'ticks': ticks, 'fps': fps, 'gap_ms': {'avg': 1000 / fps, 'p95': p95},
                'settings': {'rt_ao': rt_ao, 'render': '2560x1440', **settings}}

    def test_records_effective_present_mode_and_rejects_mixed_display_repeats(self):
        log = self.root / 'game.log'
        log.write_text('\n'.join('Using surface format BGRA8Unorm, present mode ' + mode
                                 for mode in ('Fifo', 'Fifo', 'Immediate')), encoding='utf-8')
        self.assertEqual(perf_target.renderer_log(log), (['Fifo', 'Immediate'], []))
        a = self.run_summary(160, 8, refresh_hz='239.970')
        b = self.run_summary(140, 10, refresh_hz='143.973')
        with self.assertRaisesRegex(ValueError, r'refresh_hz 239.970 -> 143.973'):
            perf_target.compare_runs([a, b], {}, 240)

    def test_ranks_medians_and_reports_recorded_settings_changes(self):
        baseline = [self.run_summary(100, 14), self.run_summary(200, 6)]
        trials = {
            'ao disabled': [self.run_summary(250, 5, rt_ao='0'), self.run_summary(125, 11, rt_ao='0')],
            'faster': [self.run_summary(500, 3, refresh_hz='240.000'), self.run_summary(250, 6, refresh_hz='240.000')],
        }

        result = perf_target.compare_runs(baseline, trials, 240)

        self.assertEqual(result['baseline'], {'runs': 2, 'fps': 150, 'fps_range': [100, 200],
                                             'mean_gap_ms': 7.5, 'p95_gap_ms': 10})
        first, second = result['trials']
        self.assertEqual((first['label'], first['fps'], first['saved_ms']), ('faster', 375, 4.5))
        self.assertEqual(first['changed_settings'], {'refresh_hz': [None, '240.000']})
        self.assertEqual((second['label'], second['fps'], second['saved_ms']), ('ao disabled', 187.5, 1.5))
        self.assertEqual(second['changed_settings'], {'rt_ao': ['1', '0']})
        self.assertEqual(second['p95_gap_ms'], 8)
        self.assertAlmostEqual(result['budget_ms'], 1000 / 240)

    def test_rejects_incompatible_scoring_windows_and_repeat_settings(self):
        baseline = self.run_summary(100, 10)
        for alternate in (self.run_summary(100, 10, scene='other'), self.run_summary(100, 10, ticks=9)):
            with self.subTest(alternate=alternate), self.assertRaisesRegex(ValueError, 'scene or measured tick count'):
                perf_target.compare_runs([baseline], {'condition': [alternate]}, 240)
        changed = self.run_summary(100, 10, rt_ao='0')
        with self.assertRaisesRegex(ValueError, 'baseline: repeat captures have different recorded settings'):
            perf_target.compare_runs([baseline, changed], {}, 240)
        with self.assertRaisesRegex(ValueError, 'condition: repeat captures have different recorded settings'):
            perf_target.compare_runs([baseline], {'condition': [changed, baseline]}, 240)

    def test_rejects_empty_and_reserved_comparison_groups(self):
        baseline = self.run_summary(100, 10)
        for baselines, trials in (([], {}), ([baseline], {'empty': []}), ([baseline], {'baseline': [baseline]})):
            with self.subTest(baselines=baselines, trials=trials), self.assertRaisesRegex(ValueError, 'reserve baseline'):
                perf_target.compare_runs(baselines, trials, 240)


if __name__ == '__main__':
    unittest.main()
