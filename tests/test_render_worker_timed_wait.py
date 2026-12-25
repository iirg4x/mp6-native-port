"""The render worker's timed waits use a high-resolution timer.

present_held_frame (a held tick frame presented in its refresh slot) waited
for its time with std::this_thread::sleep_for. On Windows that is a Sleep in
whole periods of the system timer: up to 15.6 ms when no timer resolution is
in force for the process (a background window; Windows 11 ignores
timeBeginPeriod for those). A held frame asked for 1 ms later was presented
anywhere up to 16 ms later (measured in m625 at 144 Hz: delays spread evenly
over 0-16 ms), after its refresh had ended; the next frame, on time, queued
behind it, the vsync FIFO queue stayed one or two frames deeper, the render
worker waited for a swapchain image at every refresh, the present latency
average rose, and with it the held frames' requested wait: the sleep ran on
every held frame and the run stayed in that state (about 1000 late frames in
23 s, against 0 for a run that never entered it). The wait now uses a
high-resolution waitable timer and yields the rest.

The capture also records the presents' surface acquisitions (Z), the
display's vertical blanks (M) and the frame thread's frames (O), which is
what showed it."""
from pathlib import Path
import unittest

from tests.test_frame_resource_lifetimes import function

ROOT = Path(__file__).resolve().parents[1]
AURORA = ROOT / 'third_party/aurora'


def read(path):
    return Path(path).read_text(encoding='utf-8')


class RenderWorkerTimedWaits(unittest.TestCase):
    def test_no_coarse_sleep_in_the_renderer(self):
        for unit in ('lib/aurora.cpp', 'lib/gfx/common.cpp', 'lib/gfx/render_worker.cpp'):
            text = read(AURORA / unit)
            # Only the non-Windows branch of render_worker::wait_until may sleep_for.
            if unit.endswith('render_worker.cpp'):
                text = text.replace(text[text.index('#else\n  // clock_nanosleep'):text.index('#endif\n  while (steady_clock::now() < until)')], '')
            self.assertNotIn('sleep_for(', text, unit)

    def test_held_present_waits_precisely(self):
        aurora = read(AURORA / 'lib/aurora.cpp')
        held = function(aurora, 'present_held_frame')
        self.assertIn("worker_wait_until(std::min(atNs, steady_ns() + 1'500'000));", held)
        self.assertLess(held.index('worker_wait_until('), held.index('g_surface.GetCurrentTexture(&surfaceTexture);'))
        wait = function(aurora, 'worker_wait_until')
        self.assertIn('gfx::render_worker::wait_until(', wait)

    def test_wait_until_uses_a_high_resolution_timer(self):
        worker = read(AURORA / 'lib/gfx/render_worker.cpp')
        wait = function(worker, 'wait_until')
        self.assertIn('CreateWaitableTimerExW(nullptr, nullptr, 0x00000002 /* CREATE_WAITABLE_TIMER_HIGH_RESOLUTION */',
                      wait)
        self.assertIn('SetWaitableTimerEx(timer, &due, 0, nullptr, nullptr, nullptr, 0)', wait)
        # The last part yielded, never past the deadline asleep.
        self.assertIn('const auto sleep = until - Spin - steady_clock::now();', wait)
        self.assertTrue(wait.rstrip().endswith('while (steady_clock::now() < until) std::this_thread::yield();\n}'))
        self.assertIn('void wait_until(std::chrono::steady_clock::time_point until);',
                      read(AURORA / 'lib/gfx/render_worker.hpp'))

    def test_capture_records_present_detail(self):
        header = read(AURORA / 'include/aurora/aurora.h')
        for field in ('int64_t acquireStartNs;', 'int64_t acquireEndNs;', 'int64_t presentCallNs;'):
            self.assertIn(field, header)
        aurora = read(AURORA / 'lib/aurora.cpp')
        self.assertIn('{held->seq, 0, 0, presentNs, acquireStartNs, acquireEndNs, presentCallNs}',
                      function(aurora, 'present_held_frame'))
        self.assertIn('g_workerAcquireStartNs = g_workerAcquireEndNs = g_workerPresentCallNs = 0;',
                      function(aurora, 'finish_frame_timing'))
        capture = read(ROOT / 'src/diag/perf_capture.c')
        self.assertIn('mp6_perf_line("Z %llu %lld %lld %lld"', capture)
        self.assertIn('mp6_perf_line("O %llu %lld %lld %d"', capture)
        self.assertIn('"M %lld\\n"', capture)
        bridge = read(ROOT / 'src/gx/aurora_bridge.c')
        self.assertIn('mp6_perf_present_detail(t->seq, t->acquireStartNs, t->acquireEndNs, t->presentCallNs);', bridge)
        fi = read(ROOT / 'src/gx/frame_interp.c')
        drain = function(fi[fi.index(' * Frame thread (see the s_ft* state'):], 'mp6_ft_drain_presents')
        self.assertIn('mp6_perf_ft_frame(', drain)
        # Held shows are recorded for the capture only, not counted as presents twice.
        self.assertIn('if (!s_ftPresents[i].held) mp6_present_counters_add_frame(', drain)


if __name__ == '__main__':
    unittest.main()
