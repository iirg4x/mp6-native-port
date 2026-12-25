"""Check the native HSF face and display-list ranges together."""
from pathlib import Path
import subprocess
import tempfile
import unittest

from tools import build

ROOT = Path(__file__).resolve().parents[1]


class HsfDrawRuns(unittest.TestCase):
    def test_mixed_primitives_and_legacy_batches(self):
        with tempfile.TemporaryDirectory() as temporary:
            executable = Path(temporary) / "hsf-draw-runs.exe"
            compile_result = subprocess.run(
                [build.ZIG, "cc", "-std=c99", "-O2", "-UNDEBUG", "-Iinclude",
                 "tests/native/hsf_draw_runs_selftest.c", "-o", str(executable)],
                cwd=ROOT, capture_output=True, text=True, timeout=60,
            )
            self.assertEqual(compile_result.returncode, 0, compile_result.stderr)
            result = subprocess.run([str(executable)], capture_output=True, text=True, timeout=10)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)


if __name__ == "__main__":
    unittest.main()
