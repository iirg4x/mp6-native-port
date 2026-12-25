"""MP6_PERF_SAMPLE=2 samples the frame thread as well as the game thread and the
render worker: in frame-thread mode the per-frame GX decode runs there, and a
capture without it hides that cost. Records use thread letter 'f'."""
from pathlib import Path
import unittest

ROOT = Path(__file__).resolve().parents[1]


def read(rel):
    return (ROOT / rel).read_text(encoding='utf-8')


class PerfFrameThreadSampling(unittest.TestCase):
    def test_sampler_takes_a_third_thread(self):
        host = read('src/host/host_win32.c')
        self.assertIn('static HANDLE g_sampleThread[3];', host)
        self.assertIn('void mp6_host_sample_frame_thread_here(void)', host)
        self.assertIn('if (g_sampleWant[2] && g_sampleThread[2] != NULL) mp6_sample_take(2, tick);', host)
        self.assertIn('"Frame thread"', host)

    def test_frame_thread_registers_itself(self):
        self.assertIn('mp6_host_sample_frame_thread_here();', read('src/gx/frame_interp.c'))
        capture = read('src/diag/perf_capture.c')
        self.assertIn("sample[0] == '2' ? 7 : 1", capture)
        # H and Q lines share the resolver's one thread-letter mapping.
        self.assertEqual(capture.count('"grf"[job->thread]'), 1)
        self.assertIn("{ 'H', (signed char)thread,", capture)
        self.assertIn("{ 'Q', (signed char)thread,", capture)
        # Builds without the Windows sampler link the no-op.
        self.assertIn('__attribute__((weak)) void mp6_host_sample_frame_thread_here(void) {}', capture)

    def test_report_shows_the_frame_thread(self):
        perf = read('tools/perf.py')
        self.assertIn("('f', 'frame thread')", perf)
        self.assertIn("for thread in 'grf'", perf)


if __name__ == '__main__':
    unittest.main()
