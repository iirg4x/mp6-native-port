"""Aux buses (reverb/delay) and output mode: src/audio/msm_aux.c."""
from pathlib import Path
import struct
import subprocess
import tempfile
import unittest

from tools import build
from tests.disc_support import DISC_FILES

ROOT = Path(__file__).resolve().parents[1]
MSM = DISC_FILES / 'sound/MP6_SND.msm'


class AudioAux(unittest.TestCase):
    def test_effects_and_selection(self):
        with tempfile.TemporaryDirectory(prefix='msm-aux-', dir=ROOT / 'build') as temporary:
            exe = Path(temporary) / 'aux.exe'
            result = subprocess.run([build.ZIG, 'cc', '-std=c11', '-O2', '-UNDEBUG', '-Iinclude',
                                     'tests/native/msm_aux_selftest.c', 'src/audio/msm_aux.c', '-o', str(exe)],
                                    cwd=ROOT, capture_output=True, text=True, timeout=90)
            self.assertEqual(result.returncode, 0, result.stderr)
            result = subprocess.run([str(exe)], capture_output=True, text=True, timeout=30)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn('msm aux: PASS', result.stdout)

    def test_disc_uses_only_the_implemented_effects(self):
        """MP6_SND.msm's presets are ReverbHI (0) and Delay (3) only; bus B is NULL."""
        if not MSM.is_file():
            self.skipTest('disc assets are not extracted')
        data = MSM.read_bytes()
        info_ofs, = struct.unpack_from('>i', data, 16)
        aux_ofs, aux_size = struct.unpack_from('>iI', data, 24)
        aux_a, aux_b = struct.unpack_from('>bb', data, info_ofs + 14)
        self.assertEqual((aux_a, aux_b), (0, -2))
        # Seven 40-byte presets padded to 32-byte alignment (288 bytes).
        self.assertEqual(aux_size // 40, 7)
        types = [struct.unpack_from('>b', data, aux_ofs + 40 * i)[0] for i in range(aux_size // 40)]
        self.assertLessEqual(set(types), {0, 3})
        # The scene table only names presets that exist.
        table = (Path(build.DECOMP) / 'src/game/audio.c').read_text(encoding='utf-8')
        named = {int(n) for n in __import__('re').findall(r'MSM_AUX_(\d+)', table)}
        self.assertTrue(named and max(named) < aux_size // 40, named)

    def test_engine_wiring(self):
        bridge = (ROOT / 'src/audio/msm_bridge.c').read_text(encoding='utf-8')
        for needle in ('s32 msmSysSetAux(s32 auxA, s32 auxB)', 'BOOL msmSysSetOutputMode(SND_OUTPUTMODE mode)',
                       'mp6_msm_aux_mix(sends, out, frames);', 'MP6_MSM_OUTPUT_MONO',
                       'def->reverb', 'MSM_SEPARAM_AUXVOLA', 'MSM_STREAMPARAM_AUXA'):
            self.assertIn(needle, bridge)
        for shim in ('src/null/shims_generated.c', 'src/null/shims_generated_aurora.c'):
            text = (ROOT / shim).read_text(encoding='utf-8')
            self.assertNotIn('msmSysSetAux', text)
            self.assertNotIn('msmSysSetOutputMode', text)
        self.assertEqual((ROOT / 'tools/build.py').read_text(encoding='utf-8').count('"src/audio/msm_aux.c"'), 2)


if __name__ == '__main__':
    unittest.main()
