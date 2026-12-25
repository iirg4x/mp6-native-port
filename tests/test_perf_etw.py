"""WPR capture ownership, cleanup, and failure reporting."""
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'tools'))
import perf_etw  # noqa: E402


class EtwCaptureTest(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.output = Path(temp.name) / 'run.etl'
        find_tool = mock.patch.object(perf_etw, 'find_tool', return_value='wpr.exe')
        self.addCleanup(find_tool.stop)
        find_tool.start()

    def run_wpr(self, cmd, **_kwargs):
        if cmd[1] == '-stop':
            Path(cmd[2]).write_bytes(b'trace')
        return subprocess.CompletedProcess(cmd, 0, stdout='')

    def test_capture_in_one_named_cpu_and_gpu_session(self):
        with mock.patch.object(perf_etw.subprocess, 'run', side_effect=self.run_wpr) as wpr:
            with perf_etw.record(self.output):
                self.assertFalse(self.output.exists())
                self.assertEqual(wpr.call_count, 1)
        start, stop = (call.args[0] for call in wpr.call_args_list)
        self.assertEqual(start[1:7], ['-start', 'CPU.light', '-start', 'GPU', '-filemode', '-recordtempto'])
        self.assertEqual(stop[1], '-stop')
        self.assertIn('-skipPdbGen', stop)
        self.assertEqual(start[-2], '-instancename')
        self.assertEqual(start[-2:], stop[-2:])
        self.assertTrue(start[-1].startswith('MP6'))
        self.assertEqual(self.output.read_bytes(), b'trace')
        self.assertFalse(Path(start[7]).exists())

    def test_workload_failure_still_saves_trace(self):
        with mock.patch.object(perf_etw.subprocess, 'run', side_effect=self.run_wpr):
            with self.assertRaisesRegex(ValueError, 'game failed'):
                with perf_etw.record(self.output):
                    raise ValueError('game failed')
        self.assertEqual(self.output.read_bytes(), b'trace')

    def test_denied_start_fails_before_launch_with_elevation_help(self):
        denied = subprocess.CompletedProcess([], 0xc5585011, stdout='Failed to enable policy.')
        inactive = subprocess.CompletedProcess([], 0xc5583000, stdout='No trace profiles are running.')
        with mock.patch.object(perf_etw.subprocess, 'run', side_effect=[denied, inactive]) as wpr:
            with self.assertRaisesRegex(perf_etw.TraceError, '0xc5585011.*Administrator terminal'):
                with perf_etw.record(self.output):
                    self.fail('game launched')
        start, cancel = (call.args[0] for call in wpr.call_args_list)
        self.assertEqual(cancel[1:], ['-cancel', *start[-2:]])
        self.assertFalse(self.output.exists())

    def test_failed_stop_cancels_only_owned_session(self):
        ok = subprocess.CompletedProcess([], 0, stdout='')
        denied = subprocess.CompletedProcess([], 5, stdout='Access is denied.')
        with mock.patch.object(perf_etw.subprocess, 'run', side_effect=[ok, denied, ok]) as wpr:
            with self.assertRaisesRegex(perf_etw.TraceError, 'could not stop'):
                with perf_etw.record(self.output):
                    pass
        start, stop, cancel = (call.args[0] for call in wpr.call_args_list)
        self.assertEqual(stop[-2:], start[-2:])
        self.assertEqual(cancel[1:], ['-cancel', *start[-2:]])
        self.assertFalse(self.output.exists())

    def test_existing_trace_is_preserved(self):
        self.output.write_bytes(b'previous trace')
        with mock.patch.object(perf_etw.subprocess, 'run') as wpr:
            with self.assertRaisesRegex(perf_etw.TraceError, 'already exists'):
                with perf_etw.record(self.output):
                    self.fail('game launched')
        wpr.assert_not_called()
        self.assertEqual(self.output.read_bytes(), b'previous trace')


if __name__ == '__main__':
    unittest.main()
