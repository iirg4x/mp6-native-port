"""Compare the loader's repair behavior with and without its authoring counters."""
from pathlib import Path
import subprocess
import tempfile
import unittest

from tests.build_profiles import PROFILES, compiler_flags
from tools import build

ROOT = Path(__file__).resolve().parents[1]


class MeshCorners(unittest.TestCase):
    def test_preflight_and_face_repair(self):
        hsf = ROOT / 'src/hsf'
        loader = (hsf / 'hsf_load_native.c').read_text(encoding='utf-8')
        helpers = loader[loader.index('static s16 ClampFaceCornerIdx('):
                         loader.index('static void SanitizeMeshFaceCorners(')]
        fixture = (ROOT / 'tests/native/hsf_face_corners_selftest.c').read_text(encoding='utf-8')
        with tempfile.TemporaryDirectory(prefix='face-corners-') as tmp:
            source = Path(tmp) / 'probe.c'
            source.write_text(fixture.replace('/* __MP6_CORNER_HELPERS__ */', helpers), encoding='utf-8')
            for developer in PROFILES:
                with self.subTest(developer=developer):
                    exe = Path(tmp) / f'corners-{developer}.exe'
                    result = subprocess.run(
                        [build.ZIG, 'cc', '-std=c11', '-O2', '-Wall', '-Wextra',
                         '-Werror', '-Wno-unused-function', '-I', hsf,
                         *compiler_flags(developer), source, '-o', exe],
                        capture_output=True, cwd=ROOT, text=True, timeout=90)
                    self.assertEqual(result.returncode, 0, result.stderr)
                    subprocess.run([exe], cwd=ROOT, check=True, timeout=15)
