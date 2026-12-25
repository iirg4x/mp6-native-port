"""Loader checks must catch logged faults even after a clean process exit."""
import unittest

from tests.integration.run_native_coverage_qa import evaluate_module

BOOT = """OSLink: bound bootdll prolog/epilog
objDll> dll/bootdll.rel prolog end
"""
ENTRY = """OSLink: bound safdll prolog/epilog
[EVENT] ovl.start=safdll
objDll> dll/safdll.rel prolog end
"""


class NativeCoverageResults(unittest.TestCase):
    def test_clean_first_run(self):
        # The overlay can finish naturally before a forced exit is necessary.
        log = BOOT + ENTRY + """[AURORA ERROR: aurora::card] Failed to open file: MARIPA6
[MP6-HEAP] window=1.00s malloc_used=64MB
"""
        self.assertTrue(evaluate_module('safdll', log, 0, False)['passed'])

    def test_incomplete_launch(self):
        for log, code, timeout in ((ENTRY, 0, False), (BOOT, 0, False),
                                   (BOOT + ENTRY, 1, False), (BOOT + ENTRY, 0, True)):
            with self.subTest(log=log, code=code, timeout=timeout):
                self.assertFalse(evaluate_module('safdll', log, code, timeout)['passed'])

    def test_reported_errors_fail_even_on_zero_exit(self):
        for fault in ('[MP6-HEAP] heap 3 broken after tick 4789: invalid block',
                      'HEAP ERROR', 'mismatched checksum', 'retaining last presented frame',
                      '[AURORA ERROR: aurora::card] Failed to write file: MARIPA6'):
            with self.subTest(fault=fault):
                report = evaluate_module('safdll', BOOT + ENTRY + fault, 0, False)
                self.assertFalse(report['passed'])
                self.assertEqual(report['error_count'], 1)
                self.assertEqual(report['errors'], [fault])
