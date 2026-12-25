"""Test the actual snapshot, camera-cut and reset functions without the engine."""
from pathlib import Path
import subprocess
import tempfile
import unittest
from tools import build

ROOT = Path(__file__).resolve().parents[1]


class ReplayCameraCache(unittest.TestCase):
    def test_snapshots_cuts_invalid_cameras_and_reset(self):
        source = (ROOT/'src/hsf/mp6_fi_model.c').read_text()
        definitions = source[source.index('#define FI_CAM_TRANSLATION_CUT'):
                             source.index('/* Must match hsfdraw.c')]
        epoch = next(line for line in source.splitlines(keepends=True)
                     if line.startswith('static uint64_t s_assetEpoch '))
        state = source[source.index('static FiCamera s_camPrev'):
                       source.index('static uint32_t next_generation')]
        reset = source.index('void mp6_fi_model_reset')
        functions = source[source.index('void mp6_fi_model_snapshot'):source.index('\n}', reset) + 2]
        # The CPU-deformed buffer registry sits between the camera functions
        # and reset; it needs the HSF model types and is not under test here.
        deformed = functions.index('/* ---- CPU-deformed vertex buffers')
        functions = functions[:deformed] + functions[functions.index('void mp6_fi_model_reset'):]
        functions = functions.replace('static int fi_camera_stable_uncached(int camera_id)\n{',
            'static int fi_camera_stable_uncached(int camera_id)\n{\n    ++calculations;')
        with tempfile.TemporaryDirectory(prefix='fi-camera-', dir=ROOT/'build') as tmp:
            folder = Path(tmp)
            (folder/'camera-under-test.inc').write_text(definitions+epoch+state+functions)
            exe = folder/'test.exe'
            result = subprocess.run([build.ZIG, 'cc', '-O2', '-UNDEBUG', '-I'+str(folder),
                str(ROOT/'tests/native/replay_camera_cache_selftest.c'), '-o', str(exe)],
                capture_output=True, text=True, timeout=90)
            self.assertEqual(result.returncode, 0, result.stderr)
            result = subprocess.run([str(exe)], capture_output=True, text=True, timeout=30)
            self.assertEqual(result.returncode, 0, result.stdout+result.stderr)


if __name__ == '__main__':
    unittest.main()
