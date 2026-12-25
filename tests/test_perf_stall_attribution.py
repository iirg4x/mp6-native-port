"""tools/perf.py names a hitch's cause from what really took its time.

The tablet diagnostic of 2026-11-30 (APK 40860) listed its w01 board start,
a 478 ms gap, as a "shader build overlap" because 7.2 ms of pipeline waits
fell in the same ticks; and 31 board hitches as "not sampled" without saying
that the capture had simply stopped sampling (at most 30 hitches a second, and
at Quick Party speed every tick over its 1.7 ms budget is one)."""
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tools'))
import perf  # noqa: E402

MS = 1000000


def capture(stall_ms, *, platform='android', samples=(), unsampled=0, game_ms=4):
    """Six 10 ms ticks; tick 3 takes `game_ms` and the frame after it comes 60 ms late."""
    lines = ['mp6perf 3', f'I platform={platform} frame_budget_ns={8 * MS} tick_budget_ns={2 * MS}',
             'B 0 0 8333333 1666667', 'S 0 0 w01dll']
    for tick in range(6):
        t = (tick + 1) * 10 * MS
        game = game_ms * MS if tick == 3 else MS
        lines.append(f'F {t - MS} {tick} 0 -1 {tick}')
        lines.append(f'T {tick} {t} {game} 0 0 0 0 0 0 0 100 0')
        lines.append(f'D {tick} {t}')
    lines.append(f'K 1 3 {30 * MS} {98 * MS} frame')
    if stall_ms:
        lines.append(f'C 3 3 {stall_ms:.2f} {stall_ms:.2f} 3')
    lines += [f'H 1 {thread} {count} {total} {name}' for thread, count, total, name in samples]
    if unsampled:
        lines.append(f'I hitches_unsampled={unsampled}')
    return '\n'.join(lines) + '\n'


class StallAttribution(unittest.TestCase):
    def load(self, text):
        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder) / 'c.mp6perf'
            path.write_text(text, encoding='utf-8')
            return perf.Capture(path)

    def test_small_pipeline_waits_do_not_explain_a_long_gap(self):
        cap = self.load(capture(7.2, samples=[('g', 90, 93, 'HuDecodeData')]))
        category, what = perf.explain(cap, cap.hitches[0])
        self.assertNotIn('shader', category)
        self.assertEqual(what, 'HuDecodeData')

    def test_pipeline_waits_that_make_the_lateness_still_do(self):
        cap = self.load(capture(40.0, samples=[('g', 90, 93, 'HuDecodeData')]))
        self.assertEqual(perf.explain(cap, cap.hitches[0])[0], 'shader build overlap')

    def test_unsampled_hitch_says_the_capture_stopped_sampling(self):
        cap = self.load(capture(0, unsampled=4019))
        self.assertEqual(perf.explain(cap, cap.hitches[0]),
                         ('game thread (game)', 'not sampled (over 30 hitches a second)'))

    def test_android_game_thread_without_samples_was_blocked(self):
        cap = self.load(capture(0, samples=[('r', 1, 1, 'libGLES_mali.so')], unsampled=10))
        self.assertEqual(perf.explain(cap, cap.hitches[0])[1], 'no game thread samples (blocked)')
        # Windows samples wall-clock time: no such conclusion there.
        cap = self.load(capture(0, platform='windows', samples=[('r', 1, 1, 'Present')]))
        self.assertEqual(perf.explain(cap, cap.hitches[0])[1], 'not sampled')


if __name__ == '__main__':
    unittest.main()
