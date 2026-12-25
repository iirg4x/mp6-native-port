"""Run shoreline generation on small HSF fixtures, including slot reuse."""
from pathlib import Path
import subprocess
import tempfile
import unittest

from tools import build

ROOT = Path(__file__).resolve().parents[1]


class WaterCoast(unittest.TestCase):
    def test_bake_and_model_lifetime(self):
        with tempfile.TemporaryDirectory(prefix='coast-', dir=ROOT / 'build') as temporary:
            exe = Path(temporary) / 'water-coast.exe'
            result = subprocess.run(
                [build.ZIG, 'cc', *build.COMMON_FLAGS, '-idirafter', 'third_party/aurora/include',
                 '-O2', '-UNDEBUG', 'tests/native/water_coast_selftest.c',
                 'third_party/aurora/lib/dolphin/mtx/mtx.c',
                 'third_party/aurora/lib/dolphin/mtx/mtxvec.c',
                 'third_party/aurora/lib/dolphin/mtx/vec.c', '-o', str(exe)],
                cwd=ROOT, capture_output=True, text=True, timeout=90)
            self.assertEqual(result.returncode, 0, result.stderr)
            result = subprocess.run([str(exe)], cwd=temporary, capture_output=True, text=True, timeout=15)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)


if __name__ == '__main__':
    unittest.main()
