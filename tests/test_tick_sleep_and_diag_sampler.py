"""Tick-wait lateness test, GPU timing capture accounting and the diagnostic sampler.

* The tick throttle's wait is replayed by tests/native/host_sleep_lateness_selftest.c
  against the real Windows backend (the printed numbers are the measurement).
* A frame that recorded no timed pass is not a dropped GPU timing result.
* Record Diagnostic samples the game, render and frame threads in dev builds,
  and the Android host implements the capture sampler."""
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import unittest

from tools import build
from tests.test_frame_resource_lifetimes import function

ROOT = Path(__file__).resolve().parents[1]


def read(rel):
    return (ROOT / rel).read_text(encoding='utf-8')


class HostSleepLateness(unittest.TestCase):
    @unittest.skipUnless(sys.platform == 'win32', 'links the Windows host backend')
    def test_windows_wait_wakes_on_time(self):
        with tempfile.TemporaryDirectory(prefix='hostsleep-', dir=ROOT / 'build') as tmp:
            exe = Path(tmp) / 'hostsleep.exe'
            result = subprocess.run([build.ZIG, 'cc', '-std=c11', '-O2', '-I' + str(ROOT / 'src/host'),
                                     '-I' + str(ROOT / 'include'), '-I' + str(ROOT / 'src'),
                                     str(ROOT / 'tests/native/host_sleep_lateness_selftest.c'),
                                     str(ROOT / 'src/host/host_win32.c'),
                                     '-ldbghelp', '-lpsapi', '-lwinmm', '-o', str(exe)],
                                    capture_output=True, text=True, timeout=180)
            self.assertEqual(result.returncode, 0, result.stderr)
            result = subprocess.run([str(exe), '110', '300', '3.0'], capture_output=True, text=True, timeout=60)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn('woke late', result.stdout)

    def test_standalone_form_for_a_device(self):
        source = read('tests/native/host_sleep_lateness_selftest.c')
        self.assertIn('MP6_SLEEP_STANDALONE', source)
        self.assertIn('clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME', source)


class GpuTimingDrops(unittest.TestCase):
    def test_empty_frames_are_not_drops(self):
        source = read('third_party/aurora/lib/webgpu/gpu_prof.cpp')
        start = source.index('void frame_end(const wgpu::CommandEncoder& encoder, uint64_t frameSeq)')
        end = source[start:source.index('void after_submit()', start)]
        self.assertIn('const bool noSlot = !recording;', end)
        self.assertIn('if (noSlot && frameSeq', end)
        self.assertNotIn('if (frameSeq && (frameCaptureRequest & 1) && supported.load()) drop_capture', end)

    def test_queues_are_sized_for_unlocked_fps(self):
        source = read('third_party/aurora/lib/webgpu/gpu_prof.cpp')
        self.assertRegex(source, r'RingDepth = (8|1[0-9]|[2-9][0-9]),')
        capacity = int(re.search(r'CaptureCapacity = (\d+);', source).group(1))
        self.assertGreaterEqual(capacity, 512)
        self.assertLessEqual(capacity, 4096)  # bounded memory


class DiagnosticSampler(unittest.TestCase):

    def test_android_host_has_the_capture_sampler(self):
        host = read('src/host/host_android.c')
        for name in ('mp6_host_sample_begin', 'mp6_host_sample_pause', 'mp6_host_sample_report'):
            self.assertRegex(host, r'\n(int|void) ' + name + r'\(')
        # CPU-time timers: a sleeping thread is never signalled.
        self.assertIn('mp6_cs_cpu_clock(tid)', host)
        self.assertIn('sev.sigev_value.sival_int = thread;', host)
        # The frame thread arms itself when it announces its id.
        self.assertIn('mp6_csample_frame_thread_arm();', function(host, 'mp6_host_sample_frame_thread_here'))


def body(source, name):
    """A C function's text without its comments."""
    return re.sub(r'/\*.*?\*/', '', function(source, name), flags=re.S)


class DiagnosticRecorderNeverNames(unittest.TestCase):
    """The recorder made the hitches it reported: sample reports (dladdr per
    sample on Android) ran on the recording thread. Names are made on the
    capture's resolver thread; the recording thread only queues windows."""

    def test_recording_thread_queues_instead_of_naming(self):
        capture = read('src/diag/perf_capture.c')
        for name in ('perf_hitch', 'perf_scene_totals', 'mp6_perf_tick', 'mp6_perf_shown', 'perf_job_queue',
                     'perf_resolved_drain'):
            text = body(capture, name)
            self.assertNotIn('mp6_host_sample_report(', text, name)
            self.assertNotIn('mp6_symbolize_addr(', text, name)
        self.assertIn('perf_job_queue(&job);', body(capture, 'perf_hitch'))
        self.assertIn('perf_job_queue(&job);', body(capture, 'perf_scene_totals'))
        # Only the job runner names, and only the resolver thread (or a host
        # with no threads at all) runs jobs.
        runner = body(capture, 'perf_job_run')
        self.assertIn('mp6_host_sample_report(', runner)
        self.assertIn('mp6_symbolize_addr(', runner)
        calls = re.findall(r'\bperf_job_run\(', re.sub(r'/\*.*?\*/', '', capture, flags=re.S))
        self.assertEqual(len(calls), 3)  # its definition, the resolver thread, the no-thread path
        queue = body(capture, 'perf_job_queue')
        self.assertLess(queue.index('if (s_resolver != 1)'), queue.index('perf_job_run('))
        self.assertIn('perf_resolved_drain();', body(capture, 'mp6_perf_tick'))

    def test_stop_writes_every_queued_name_before_the_sampler_stops(self):
        capture = read('src/diag/perf_capture.c')
        stop = body(capture, 'mp6_perf_stop')
        self.assertLess(stop.index('perf_scene_totals();'), stop.index('perf_resolver_finish();'))
        self.assertLess(stop.index('perf_resolver_finish();'), stop.index('if (s_sampling) mp6_host_sample_pause(1);'))
        self.assertLess(stop.index('perf_resolver_finish();'), stop.index('fclose(s_file);'))
        finish = body(capture, 'perf_resolver_finish')
        self.assertIn("'!'", finish)
        self.assertIn('mp6_host_sem_wait(&s_resolveDone);', finish)
        self.assertLess(finish.index('mp6_host_sem_wait(&s_resolveDone);'), finish.index('perf_resolved_drain();'))
        self.assertIn('I resolver_jobs=', finish)

    def test_android_report_names_from_an_index_not_dladdr(self):
        host = read('src/host/host_android.c')
        name = body(host, 'mp6_cs_name')
        self.assertNotIn('dladdr', name)
        self.assertIn('mp6_cs_symbol(index, pc)', name)
        report = body(host, 'mp6_host_sample_report')
        self.assertIn('mp6_cs_index_ready(&g_csIndex)', report)
        # dladdr only when the symbol table could not be read.
        self.assertIn('indexed ? mp6_cs_name(', report)
        self.assertIn('dl_iterate_phdr(mp6_cs_phdr, index);', body(host, 'mp6_cs_index_ready'))
        symbols = body(host, 'mp6_cs_symbols')
        self.assertIn('DT_GNU_HASH', symbols)
        self.assertIn('DT_HASH', symbols)
        self.assertIn('qsort(index->sym', symbols)

    def test_gnu_hash_symbol_count(self):
        """mp6_cs_symbols' walk of a GNU hash table, replayed on a made-up one."""
        def count(symoffset, buckets, chain):
            last = max(buckets) if buckets else 0
            if last < symoffset:
                return symoffset
            while not chain[last - symoffset] & 1:
                last += 1
            return last + 1
        # 3 unhashed symbols, then buckets starting at 3 and 5; the last chain ends at 7.
        self.assertEqual(count(3, [3, 5], [0, 1, 0, 0, 1]), 8)
        self.assertEqual(count(3, [0, 0], []), 3)
        source = body(read('src/host/host_android.c'), 'mp6_cs_symbols')
        self.assertIn('while (!(chain[last - symoffset] & 1)) last++;', source)
        self.assertIn('(const ElfW(Addr) *)(gnu + 4) + bloomSize', source)

    def test_sources_hold_no_stray_bytes(self):
        for rel in ('src/diag/perf_capture.c', 'src/host/host_android.c', 'src/host/host_win32.c',
                    'include/mp6_perf.h'):
            data = (ROOT / rel).read_bytes()
            self.assertNotIn(b'\x00', data, rel)
            self.assertNotIn(b'\r', data, rel)
            data.decode('utf-8')


class CaptureClocks(unittest.TestCase):
    """Android captures read the GPU and CPU clocks once a second (P records)
    off the game thread and the render worker; tools/perf.py reports them."""

    def test_clocks_are_read_on_the_resolver_thread(self):
        capture = read('src/diag/perf_capture.c')
        resolver = body(capture, 'perf_resolver_main')
        self.assertIn('perf_clock_sample(&clock, now - t0, &text);', resolver)
        self.assertIn('perf_clock_open(&clock, &text);', resolver)
        self.assertIn('1000000000ull', resolver)
        for name in ('mp6_perf_tick', 'perf_hitch', 'mp6_perf_start'):
            self.assertNotIn('perf_clock_', body(capture, name), name)
        opened = body(capture, 'perf_clock_open')
        for path in ('/sys/kernel/gpu/gpu_clock', '/sys/kernel/gpu/gpu_busy', '/sys/kernel/gpu/gpu_min_clock',
                     '/sys/kernel/gpu/gpu_max_clock', 'policy%d/scaling_cur_freq'):
            self.assertIn(path, opened)
        self.assertIn('I clock_gpu=unreadable gpu_clock_error=%s', opened)
        root = body(capture, 'perf_clock_root')
        self.assertIn('MP6_PERF_CLOCK_ROOT', root)
        self.assertIn('#ifdef __ANDROID__', root)

    def test_device_txt_lists_clock_ranges(self):
        common = read('packaging/android/app/src/main/java/com/mp6/game/Mp6Activity.java')
        self.assertNotIn('diagnosticDevice(', common)
        self.assertIn('cpuinfo_max_freq', device)

    def _report(self, lines):
        sys.path.insert(0, str(ROOT / 'tools'))
        import perf
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / 'c.mp6perf'
            path.write_bytes(('\n'.join(lines) + '\n').encode('ascii'))
            cap = perf.Capture(path)
            out = []
            perf.report(perf.measure(cap, skip=0), out.append)
            hitches = []
            perf.playthrough(cap, 0, 5, hitches.append)
            return cap, '\n'.join(out), '\n'.join(hitches)

    def _capture(self, extra):
        tick_ns = 16666667
        lines = ['mp6perf 3', 'I platform=android start_tick=0 frame_budget_ns=%d tick_budget_ns=%d'
                 % (tick_ns, tick_ns), 'S 0 0 w01dll'] + extra
        for tick in range(1, 400):
            t = tick * tick_ns
            lines.append('T %d %d 1000000 0 0 0 0 0 1000 0 10 0' % (tick, t))
            lines.append('F %d %d 0 -1 %d' % (t, tick, tick))
            lines.append('D %d %d' % (tick, t + 1000000))
        return lines

    def test_report_prints_gpu_clock_per_scene(self):
        extra = ['I clock_gpu=sysfs gpu_busy=sysfs gpu_min_mhz=260 gpu_max_mhz=1300',
                 'I clock_cpu=0,4,7 cpu0_range_mhz=400-2000 cpu4_range_mhz=700-2800 cpu7_range_mhz=1000-3200']
        for i, (mhz, busy) in enumerate(((390, 95), (390, 90), (520, 60), (1300, 99))):
            extra.append('P %d gpu_mhz=%d gpu_busy=%d gpu_max_mhz=1300 cpu0=1500 cpu4=2000 cpu7=%d'
                         % ((i + 1) * 1000000000, mhz, busy, 2500 + i))
        cap, report, hitches = self._report(self._capture(extra))
        self.assertEqual(len(cap.clocks), 4)
        self.assertIn('GPU clock    avg 650 MHz   min 390   max 1300 MHz  (4 samples, one a second); '
                      'device range 260-1300 MHz', report)
        self.assertIn('GPU busy     avg 86%   min 60%   max 99%', report)
        self.assertIn('policy7 avg 2502 (min 2500, max 2503 of 1000-3200)', report)
        self.assertIn('Clocks by scene', hitches)
        self.assertIn('    GPU clock    avg 650 MHz', hitches)

    def test_report_says_when_the_clock_is_not_readable(self):
        extra = ['I clock_gpu=unreadable gpu_clock_error=EACCES', 'I clock_cpu=unreadable']
        _cap, report, hitches = self._report(self._capture(extra))
        self.assertIn('GPU clock    not readable on this device (EACCES)', report)
        self.assertIn('CPU clock    not readable on this device', report)
        self.assertIn('    GPU clock    not readable on this device (EACCES)', hitches)

    def test_older_captures_have_no_clock_lines(self):
        _cap, report, hitches = self._report(self._capture([]))
        self.assertNotIn('GPU clock', report)
        self.assertNotIn('Clocks by scene', hitches)


if __name__ == '__main__':
    unittest.main()
