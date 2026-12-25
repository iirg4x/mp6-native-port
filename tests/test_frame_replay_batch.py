"""Execute the real replay builder against the per-command-copy reference."""
from pathlib import Path
import re
import subprocess
import tempfile
import unittest
import os
from tools import build

ROOT = Path(__file__).resolve().parents[1]
REPLAY_SOURCE = ROOT/'src/gx/frame_interp.c'
THROTTLE_SOURCE = ROOT/'src/gx/aurora_bridge.c'
REPLAY_FIXTURE = ROOT/'tests/native/frame_replay_batch_selftest.c'
REPLAY_INCLUDE = ROOT/'include'


def demand_phase_source(source):
    idle = source.index('\nint mp6_fi_idle_present(')
    phase_start = source.index('    /* Charge deferred preparation', idle)
    # End at the last required statement, even when the following diagnostics are compiled out.
    phase_end = source.index('\n', source.index('    s_costBuildLastNs =', phase_start)) + 1
    # Supply the already-admitted window and keep the real preparation/phase
    # path through final replay construction. Stop before SDL and submission.
    return (
        '\n#define MP6_FI_DEMAND_WINDOW_TEST 1\n'
        'static double test_replay_phase;\n'
        'static int test_build_idle_replay(int64_t t0, int64_t deadlineNs, int64_t periodNs,\n'
        '                                  int grid, int slotIndex, int budget)\n'
        '{\n'
        '    const FiStream *cur = &s_streams[s_latest], *prev;\n'
        '    const int64_t margin = 0;\n'
        '    const int ordered = 0, delayedImmediate = 0, surfacePaced = 0;\n'
        '    int endpointReplay = 0, lastFraction = 0, reserveExtra = 0;\n'
        '    const int64_t windowDeadline = deadlineNs, endpointCarry = 0, extraCarry = 0;\n'
        '    const long long endpoint = (long long)cur->tick * 1000;\n'
        '    int64_t *cost = &s_replayBudgetNs;\n'
        '    int interp;\n'
        '    double alpha, telAlpha;\n'
        '    uint32_t len;\n'
        + source[phase_start:phase_end] +
        '    test_replay_phase = telAlpha;\n'
        '    return (int)len;\n'
        '}\n'
    )


def replay_test_source(*, include_demand=False, include_presentation=False):
    source = REPLAY_SOURCE.read_text()
    phase = demand_phase_source(source) if include_demand else ''
    start = source.index('static uint32_t fi_build_replay(')
    end = source.index('\nint mp6_fi_idle_present(', start)
    reference = (ROOT/'tests/native/frame_replay_reference.inc').read_text()
    presentation = ''
    if include_presentation:
        assert include_demand
        window_end = source.index('* Savestate restore hook', end)
        window_end = source.rfind('/* ===', end, window_end)
        presentation = ('\n#define MP6_FI_PRESENT_WINDOW_TEST 1\n'
                        'void SDL_PumpEvents(void);\n' + source[end:window_end])
    # The native fixture reaches the plan's file-local state because this
    # extracted source is included into the same translation unit.  Keep the
    # retained-capacity assertions test-only: the initial plan frees storage
    # on ordinary invalidation, while the capacity follow-up retains bounded
    # arrays and releases them from savestate reset.
    retained_capacity = (
        'FI_REPLAY_PLAN_CACHE_MAX_ACTIONS' in source and
        'fi_replay_plan_release' in source
    )
    # No SDL/runtime calls are reachable from the builder under test.
    source = source[:end].replace('#include <SDL3/SDL.h>', '// SDL not needed by the isolated builder')
    source=source.replace('    const uint8_t b = data[pos];',
                          '    #ifndef MP6_BENCHMARK_WALK\n'
                          '    ++test_walk_calls;\n'
                          '    #endif\n'
                          '    const uint8_t b = data[pos];')
    source = source.replace('    FiMtx a;\n    double dx, dy, dz;',
                            '    ++test_prepare_calls;\n    FiMtx a;\n    double dx, dy, dz;')
    source = source.replace('    if (need <= *cap) return 1;',
        '    if (test_cache_grow_fail && (buf == (void **)&s_pairCache || '
        'buf == (void **)&s_pairState)) return 0;\n'
        '    if (need <= *cap) return 1;\n'
        '    if (test_plan_alloc_fail && '
        '(buf == test_plan_actions_addr || buf == test_plan_template_addr)) return 0;')
    capacity_define = ('#define MP6_FI_REPLAY_PLAN_RETAINED_CAPACITY 1\n'
                       if retained_capacity else '')
    reset = REPLAY_SOURCE.read_text().split('void mp6_fi_savestate_reset(void)', 1)[1]
    return ('static unsigned test_walk_calls, test_prepare_calls;\n'
            'static int test_cache_grow_fail;\n'
            'static int test_plan_alloc_fail;\n'
            'static void **test_plan_actions_addr, **test_plan_template_addr;\n'
            + capacity_define + source + phase + presentation + '\n' + reference +
            '\nvoid mp6_fi_savestate_reset(void)'+reset+
            # These GX-only fixtures never capture a ray-tracing scene.
            '\n#ifdef _WIN32\n'
            'void mp6_rt_scene_release(const Mp6RtSceneSnapshot *scene) { (void)scene; abort(); }\n'
            '#endif\n')


def throttle_test_source():
    source = THROTTLE_SOURCE.read_text()
    start = source.index('static void mp6_tick_throttle_wait(void)')
    # Take the complete function without the first conditional of its neighbour.
    end = source.index('\n}\n', start) + 3
    timing = re.findall(r'^#define MP6_TICK_(?:RESNAP_PERIODS|SPIN_WINDOW_MS) .*$', source, re.M)
    assert len(timing) == 2
    return '\n'.join(timing) + '\n' + source[start:end]


class FrameReplayBatch(unittest.TestCase):
    def test_replay_bytes_markers_and_matrix_rewrites(self):
        self.check_replays(4096)

    def test_bounded_cache_overflow_uses_exact_fallback(self):
        self.check_replays(16)

    @unittest.skipUnless(os.name == 'nt', 'Windows retained replay path')
    def test_immediate_smooth_retained_window(self):
        self.check_replays(4096, retained=True)

    def check_replays(self, limit, retained=False):
        with tempfile.TemporaryDirectory(prefix='fi-copy-', dir=ROOT/'build') as tmp:
            folder = Path(tmp)
            present_window = os.name == 'nt'
            source = replay_test_source(include_demand=True, include_presentation=present_window)
            source = source.replace('#define FI_PAIR_CACHE_MAX 4096u',
                                                  f'#define FI_PAIR_CACHE_MAX {limit}u')
            (folder/'replay-under-test.inc').write_text(source)
            if present_window:
                (folder/'throttle-under-test.inc').write_text(throttle_test_source())
            exe = folder/'test.exe'
            compile_command = [build.ZIG, 'cc', '-O2', '-UNDEBUG', '-DMP6_FI_REPLAY_TEST',
                '-ffunction-sections',
                '-fdata-sections', '-Wl,--gc-sections', '-I'+str(folder), '-I'+str(REPLAY_INCLUDE),
                '-I'+str(ROOT/'include'),
                '-I'+str(ROOT/'src/host'),
                '-I'+str(ROOT/'third_party/aurora/include'),
                str(REPLAY_FIXTURE), '-o', str(exe)]
            benchmark_walk = bool(os.environ.get('MP6_BENCHMARK_WALK'))
            benchmark_memo = bool(os.environ.get('MP6_BENCHMARK_MEMO'))
            benchmark_plan = bool(os.environ.get('MP6_BENCHMARK_PLAN'))
            if retained:
                compile_command.insert(3, '-DMP6_AURORA_RETAINED_REPLAY')
            if benchmark_walk:
                compile_command.insert(3, '-DMP6_BENCHMARK_WALK')
            if benchmark_memo:
                compile_command.insert(3, '-DMP6_BENCHMARK_MEMO')
            if benchmark_plan:
                compile_command.insert(3, '-DMP6_BENCHMARK_PLAN')
            result = subprocess.run(compile_command,
                capture_output=True, text=True, timeout=90)
            self.assertEqual(result.returncode, 0, result.stdout+result.stderr)
            printed_benchmark = False
            for policy in ({}, {'MP6_FI_NO_SCALE_HOLD': '1'},
                           {'MP6_FI_NO_RESIDUAL': '1'}, {'MP6_FI_SCALE_SNAP': '0.01'}):
                env = dict(os.environ, **policy)
                if present_window:
                    env.pop('MP6_FI_SMOOTH', None)
                    env.pop('MP6_FI_NO_INTERP', None)
                    env.update(MP6_FI_MIN_SPACING_US='0', MP6_FI_RETAINED='1', MP6_FI_MARGIN_DIV='32')
                result = subprocess.run([str(exe)], env=env,
                                        capture_output=True, text=True, timeout=30)
                self.assertEqual(result.returncode, 0, result.stdout+result.stderr)
                self.assertIn('Mirrored matrix pair oracle passed', result.stdout)
                self.assertIn('Old/new stream walker oracle passed', result.stdout)
                self.assertIn('Replay plan byte/marker/cut/fallback oracle passed',
                              result.stdout)
                self.assertIn('Replay plan stable/unstable/stable oracle passed',
                              result.stdout)
                if 'MP6_FI_REPLAY_PLAN_RETAINED_CAPACITY' in source:
                    self.assertIn('Replay plan retained-capacity/lifecycle oracle passed',
                                  result.stdout)
                self.assertIn('Deferred window lifecycle, replay bytes and timing passed', result.stdout)
                self.assertIn('Immediate replay chronology and capture reset passed', result.stdout)
                if present_window:
                    self.assertIn('Immediate Smooth replay scheduling and sealed endpoint bytes passed', result.stdout)
                    self.assertIn('Hidden tick AO follows both fractions and the displayed endpoint', result.stdout)
                    self.assertIn('Exact endpoint replay template and material alias parity passed', result.stdout)
                    self.assertIn('Committed Immediate endpoint retry and bounded deadline carry passed', result.stdout)
                    self.assertIn('Immediate throttle retries the pending endpoint in the spin tail', result.stdout)
                    self.assertIn('Late renderer readiness pivots to the exact Immediate endpoint', result.stdout)
                    self.assertIn('Immediate fractional debt recovery, mode switch and uncapped fast window passed', result.stdout)
                    self.assertIn('Strict FIFO refresh quotas, phase ordering and live mode selection passed', result.stdout)
                if benchmark_walk:
                    self.assertIn('WALK trial=19', result.stdout)
                if benchmark_memo:
                    self.assertIn('MEMO_COMPONENT_ONLY replays=8', result.stdout)
                if benchmark_plan:
                    self.assertIn('PLAN_OWNER replays=8', result.stdout)
                if benchmark_walk or benchmark_memo or benchmark_plan:
                    if not printed_benchmark:
                        print(result.stdout, end='')
                        printed_benchmark = True


if __name__ == '__main__':
    unittest.main()
