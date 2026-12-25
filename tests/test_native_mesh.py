"""Native renderer stage 0: display lists -> native geometry (src/hsf/mp6_native_mesh.c).

In-game check: MP6_NATIVE_MESH_CHECK=1 converts every object the game builds
and prints "[NATIVE-MESH] ... 0 batches failed to parse, 0 with a vertex count
other than their faces'" at exit (boot to the w01 board: 3,360 batches)."""
from pathlib import Path
import subprocess
import tempfile
import unittest

from tools import build

ROOT = Path(__file__).resolve().parents[1]


class NativeMesh(unittest.TestCase):
    def test_conversion(self):
        with tempfile.TemporaryDirectory(prefix='native-mesh-', dir=ROOT / 'build') as temporary:
            exe = Path(temporary) / 'nm.exe'
            result = subprocess.run([build.ZIG, 'cc', '-std=c11', '-O2', '-UNDEBUG', '-Iinclude',
                                     'tests/native/native_mesh_selftest.c', 'src/hsf/mp6_native_mesh.c',
                                     '-o', str(exe)], cwd=ROOT, capture_output=True, text=True, timeout=90)
            self.assertEqual(result.returncode, 0, result.stderr)
            result = subprocess.run([str(exe)], capture_output=True, text=True, timeout=30)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn('native mesh: PASS', result.stdout)

    def test_wired_after_each_object_build(self):
        patch = (ROOT / 'compat/decomp/src__game__hsfdraw.c.patch').read_text(encoding='utf-8')
        self.assertIn('+    mp6NativeMeshObject(hsf, objPtr, faceBuf->faces, faceBuf->count, DrawData, drawCnt,', patch)
        source = (ROOT / 'tools/build.py').read_text(encoding='utf-8')
        self.assertEqual(source.count('"src/hsf/mp6_native_mesh.c"'), 1)
        self.assertEqual(source.count('"src/hsf/mp6_native_model.c"'), 1)


if __name__ == '__main__':
    unittest.main()
