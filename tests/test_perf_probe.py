"""Controlled performance trials use the ordinary capture and report paths."""
import argparse
import json
import sys
import tempfile
import unittest
from pathlib import Path
from types import SimpleNamespace
from unittest import mock

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tools'))
import perf  # noqa: E402
import perf_probe  # noqa: E402


def write_capture(path, *, rt_ao='1', interval=10_000_000, render='2560x1440', ticks=10):
    lines = [
        'mp6perf 3',
        f'I window=2560x1440 render={render} tick_hz=60.000 refresh_hz=240.000 vsync=1',
        f'I aa=8 ao=2 camera_effects=3 shadows=16 shadow_soft=1 rt_lighting=1 rt_ao={rt_ao} rt_gi=1 rt_pbr=0 unlocked_fps=1',
        'I MP6_ANISOTROPY=16 MP6_TEXTURE_UPSCALE=2 MP6_TEST_FRAND_SEED=7',
        'I MP6_PERF_SAMPLE=2 MP6_QA_USER_PATH=player MP6_RT_DIAG=1 MP6_UNRECOGNIZED=1',
        'I worker_dropped=0 gpu_dropped=0',
        'S 100 0 m606dll',
    ]
    for i in range(ticks):
        tick = i + 100
        time = (i + 1) * interval
        lines.extend((f'T {tick} {time} 1000000 100000 0 0 0 0 0 0 100 0',
                      f'F {time - 6} {tick} 0 {tick * 1000} {tick}', f'D {tick} {time - 3}'))
    path.write_text('\n'.join(lines) + '\n', encoding='utf-8')


class PerfProbeTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.exe = self.root / 'mp6native.exe'
        self.exe.touch()
        self.reference = self.root / 'reference.mp6perf'
        write_capture(self.reference)
        self.parser = argparse.ArgumentParser()
        perf_probe.add_arguments(self.parser.add_subparsers(dest='command'))

    def args(self, *options):
        return self.parser.parse_args(['probe', str(self.reference), '--exe', str(self.exe), '--skip', '1', *options])

    def execute(self, args, run=perf.run):
        return perf_probe.execute(args, run=run, capture=perf.Capture, measure=perf.measure,
                                  spread=perf.spread, out=lambda _: None)

    def test_warms_each_case_preserves_settings_and_alternates_repeat_order(self):
        alternate = self.root / 'alternate.exe'
        alternate.touch()
        (self.root / 'saves').mkdir()
        existing_save = self.root / 'saves' / 'card.raw'
        existing_save.write_bytes(b'existing save')
        existing_cfg = self.root / 'mp6_config.json'
        existing_cfg.write_bytes(b'existing config')
        reference_before = self.reference.read_bytes()
        launched = []
        output = self.root / 'comparison.json'

        def fake_launch(command, cwd, env, stdout, **_):
            self.assertIn('--input-script', command)
            self.assertEqual(env['MP6_LAUNCHER'], '0')
            self.assertEqual(env['MP6_BACKGROUND_QA'], '1')
            self.assertEqual(env['MP6_TICK_HZ'], '60.000')
            self.assertEqual(env['MP6_TEST_FRAND_SEED'], '7')
            self.assertEqual(env['MP6_WINDOW_SIZE'], '2560x1440')
            self.assertEqual(env['MP6_WINDOW_DISPLAY'], '1')
            self.assertEqual(env['MP6_FREE_ASPECT'], '1')
            self.assertEqual(env['MP6_ENH_AA'], '8')
            self.assertEqual(env['MP6_ENH_CAMERA_EFFECTS'], '3')
            self.assertEqual(env['MP6_TEXTURE_UPSCALE'], '2')
            self.assertEqual(env['MP6_ANISOTROPY'], '16')
            self.assertEqual(env['MP6_RT_SHADOWS'], '1')
            self.assertEqual(env['MP6_RT_GI'], '1')
            self.assertEqual(env['MP6_RT_PBR'], '0')
            self.assertEqual(env['MP6_UNLOCKED_FPS'], '1')
            for key in ('MP6_RT_DIAG', 'MP6_UNRECOGNIZED', 'MP6_PERF_GPU_PASSES', 'MP6_PERF_SAMPLE'):
                self.assertNotIn(key, env)
            path = Path(env['MP6_PERF'])
            _, _, case, phase = path.stem.split('-')
            self.assertEqual(Path(command[0]), alternate if case == 'binary' else self.exe)
            self.assertEqual(Path(env['MP6_QA_USER_PATH']).parent, cwd)
            self.assertNotEqual(cwd, self.exe.parent)
            (cwd / 'saves').mkdir()
            (cwd / 'saves' / 'card.raw').write_bytes(b'probe save')
            launched.append((case, phase, Path(env['MP6_GPU_CACHE_PATH']), path))
            interval = {'baseline': 10_000_000, 'ao': 9_000_000, 'binary': 8_000_000}[case]
            write_capture(path, rt_ao=env['MP6_RT_AO'], interval=interval, ticks=int(env['MP6_PERF_TICKS']))
            stdout.write('[EVENT] se.play=25 status=ok tick=103\n')
            return SimpleNamespace(returncode=0)

        args = self.args('--case', 'ao', 'MP6_RT_AO=0', '--case-exe', 'binary', str(alternate),
                         '--display', '1', '--free-aspect',
                         '--repeats', '2', '--after-event', 'se.play=25', '--window-ticks', '4', '--json', str(output))
        with (mock.patch.object(perf, 'ROOT', self.root),
              mock.patch.object(perf.host_cpus, 'apply_cpu_exclusion'),
              mock.patch.object(perf, 'other_games', return_value=0),
              mock.patch.object(perf, 'git_commit', return_value='test'),
              mock.patch.dict(perf.os.environ, {'MP6_PERF_GPU_PASSES': '1', 'MP6_PERF': str(self.reference)}),
              mock.patch.object(perf.subprocess, 'run', side_effect=fake_launch)):
            result = self.execute(args)

        self.assertEqual([(name, phase) for name, phase, _, _ in launched],
                         [('baseline', 'warmup'), ('ao', 'warmup'), ('binary', 'warmup'),
                          ('binary', 'r1'), ('ao', 'r1'), ('baseline', 'r1'),
                          ('baseline', 'r2'), ('ao', 'r2'), ('binary', 'r2')])
        caches = {name: cache for name, _, cache, _ in launched}
        self.assertEqual(len(set(caches.values())), 3)
        self.assertTrue(all(cache == caches[name] for name, _, cache, _ in launched))
        self.assertTrue(all(path.is_file() for _, _, _, path in launched))
        self.assertEqual(len({path for _, _, _, path in launched}), 9)
        self.assertEqual([row['label'] for row in result['trials']], ['binary', 'ao'])
        self.assertAlmostEqual(result['trials'][0]['saved_ms'], 2.0)
        self.assertEqual(result['trials'][1]['changed_settings']['rt_ao'], ['1', '0'])
        self.assertEqual([r['ticks'] for r in result['captures']['baseline']], [4, 4])
        self.assertEqual(json.loads(output.read_text(encoding='utf-8')), result)
        self.assertEqual(existing_save.read_bytes(), b'existing save')
        self.assertEqual(existing_cfg.read_bytes(), b'existing config')
        self.assertEqual(self.reference.read_bytes(), reference_before)

    def test_gpu_passes_opt_in_reaches_all_launches_and_measured_report(self):
        def fake_run(args, **_):
            self.assertTrue(args.gpu_passes)
            path = self.root / f'{args.label}.mp6perf'
            env = dict(pair.split('=', 1) for pair in args.env)
            write_capture(path, rt_ao=env['MP6_RT_AO'])
            with path.open('a', encoding='utf-8') as stream:
                stream.write('V 103 0 2 EFB=0,1000000|Present=2000000,1000000\n')
            return path

        args = self.args('--case', 'ao', 'MP6_RT_AO=0', '--repeats', '1', '--gpu-passes')
        result = self.execute(args, fake_run)
        baseline = result['captures']['baseline'][0]
        self.assertEqual(baseline['gpu_interval_frames'], 1)
        self.assertEqual(baseline['gpu_gaps_ms_per_frame'], {'EFB -> Present': 1.0})

    def test_rejects_case_override_of_capture_destination_before_launch(self):
        run = mock.Mock()
        with self.assertRaisesRegex(ValueError, 'MP6_PERF is controlled by probe'):
            self.execute(self.args('--case', 'bad', 'MP6_PERF=existing.mp6perf'), run)
        run.assert_not_called()

    def test_stops_when_fresh_capture_does_not_match_reference_geometry(self):
        path = self.root / 'changed.mp6perf'
        write_capture(path, render='1280x720')
        run = mock.Mock(return_value=path)
        with self.assertRaisesRegex(ValueError, 'expected render=2560x1440, got 1280x720'):
            self.execute(self.args('--case', 'ao', 'MP6_RT_AO=0'), run)
        run.assert_called_once()


if __name__ == '__main__':
    unittest.main()
