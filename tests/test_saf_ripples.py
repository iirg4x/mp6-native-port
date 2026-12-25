"""Exercise the ripple mesh's native pointer table on the host ABI."""
from pathlib import Path
import subprocess
import tempfile
import unittest

from tools import apply_patches, build

ROOT = Path(__file__).resolve().parents[1]


class RippleMesh(unittest.TestCase):
    def test_top_edge_pointer_table(self):
        source = apply_patches.generated_source(
            apply_patches.require_pinned_decomp(), 'src/REL/safdll/saf.c')
        start = source.index('topEdgeY = -100000.0f;')
        end = source.index('wavePhaseDegrees = 0.0f;', start)
        with tempfile.TemporaryDirectory() as temporary:
            directory = Path(temporary)
            (directory / 'ripple_setup.inc').write_text(source[start:end], encoding='utf-8')
            executable = directory / 'saf_ripples.exe'
            result = subprocess.run([
                build.ZIG, 'cc', '-std=c11', '-I', str(directory), '-O1', '-UNDEBUG',
                str(ROOT / 'tests/native/saf_ripples_selftest.c'), '-o', str(executable),
            ], capture_output=True, text=True, timeout=120)
            self.assertEqual(result.returncode, 0, result.stderr)
            result = subprocess.run([str(executable)], capture_output=True, text=True, timeout=10)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)


if __name__ == '__main__':
    unittest.main()
