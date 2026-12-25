"""Native renderer: material records (on by default; MP6_NATIVE_MATERIALS=0 turns them off).

FaceDraw's material block runs as before, but the material registers it sets
are kept out of the command stream: Aurora makes each distinct set a record
once (third_party/aurora/lib/gx/material.hpp) and the stream carries
GX2_SET_MATERIAL with the record's handle. The decoder applies a record's
entries through the same BP/XF handlers. The exit line "[NATIVE-MATERIAL]"
counts blocks, records and the register writes kept out of the stream."""
from pathlib import Path
import subprocess
import tempfile
import unittest

from tests.test_frame_resource_lifetimes import function

ROOT = Path(__file__).resolve().parents[1]
AURORA = ROOT / 'third_party/aurora'


def read(path):
    return Path(path).read_text(encoding='utf-8')


class NativeMaterial(unittest.TestCase):
    def test_records(self):
        from tools import build
        fmt = sorted(ROOT.glob('build/*/_deps/fmt-src/include'))
        if not fmt:
            self.skipTest('no fmt headers (build Aurora first)')
        with tempfile.TemporaryDirectory(prefix='material-', dir=ROOT / 'build') as temporary:
            exe = Path(temporary) / 'mr.exe'
            result = subprocess.run([build.ZIG, 'c++', '-std=c++20', '-O2', '-UNDEBUG', '-DFMT_HEADER_ONLY',
                                     '-Ithird_party/aurora/lib', '-Ithird_party/aurora/include', f'-I{fmt[0]}',
                                     'tests/native/material_record_selftest.cpp',
                                     'third_party/aurora/lib/gx/material.cpp', '-o', str(exe)],
                                    cwd=ROOT, capture_output=True, text=True, timeout=300)
            self.assertEqual(result.returncode, 0, result.stderr)
            result = subprocess.run([str(exe)], capture_output=True, text=True, timeout=30)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn('material records: PASS', result.stdout)

    def test_writes_go_through_the_capture(self):
        gx = read(AURORA / 'lib/dolphin/gx/__gx.h')
        self.assertIn('#define GX_WRITE_RAS_REG(value) aurora::gx::fifo::write_bp_reg(', gx)
        self.assertIn('aurora::gx::fifo::write_xf_reg(static_cast<uint32_t>(addr)', gx)
        # No GX function writes BP or XF registers past those two paths, except
        # matrix and light loads, which a record never holds.
        for path in (AURORA / 'lib/dolphin/gx').glob('*.cpp'):
            text = path.read_text(encoding='utf-8')
            self.assertNotIn('GX_WRITE_U8(0x61)', text, path.name)
            if 'GX_WRITE_U8(0x10)' in text:
                self.assertIn(path.name, ('GXTransform.cpp', 'GXLighting.cpp'))

    def test_end_flushes_deferred_state_inside_the_capture(self):
        end = function(read(AURORA / 'lib/dolphin/gx/GXAurora.cpp'), 'GX2MaterialEnd')
        self.assertLess(end.index('__GXSetDirtyState();'), end.index('capture_end()'))
        self.assertLess(end.index('capture_end()'), end.index('GX_WRITE_AURORA(GX2_SET_MATERIAL);'))

    def test_decoder_and_walkers_know_the_command(self):
        decoder = read(AURORA / 'lib/gx/command_processor.cpp')
        apply = function(decoder, 'apply_material')
        self.assertIn('handle_bp(', apply)
        self.assertIn('set_scalar_xf(', apply)
        self.assertIn('set_scalar_xf(reg, val);', function(decoder, 'handle_xf'))
        self.assertNotIn('bswap(', apply)
        self.assertIn('CHECK(pos + 4 <= size, "GX2_SET_MATERIAL read overrun");', decoder)
        fi = read(ROOT / 'src/gx/frame_interp.c')
        self.assertIn('case GX2_SET_MATERIAL:                 len = 4;  break;', fi)
        # The scanner follows z mode and blend mode through records.
        self.assertIn('GX2MaterialDepthRegs(rd_be32(at + 3), regs)', fi)
        self.assertIn('lib/gx/material.cpp', read(AURORA / 'cmake/aurora_gx.cmake'))
        self.assertIn('../lib/gx/material.cpp', read(AURORA / 'tests/CMakeLists.txt'))

    def test_facedraw_block_is_captured_unless_hooked(self):
        patch = read(ROOT / 'compat/decomp/src__game__hsfdraw.c.patch')
        self.assertIn('+            mp6NativeMaterialBegin((flags & HSF_MATERIAL_MATHOOK) && modelP->matHook);', patch)
        self.assertIn('+        mp6NativeMaterialEnd(nativeMaterial);', patch)
        draw = read(ROOT / 'src/hsf/mp6_native_draw.c')
        begin = function(draw, 'mp6NativeMaterialBegin')
        self.assertIn('if (!s_materials || hooked) return 0;', begin)
        self.assertIn('"MP6_NATIVE_MATERIALS"', begin)
        # On unless set to 0, as the resident geometry they draw with.
        self.assertIn("s_materials = env == NULL || env[0] != '0';", begin)
        self.assertIn("s_enabled = env == NULL || env[0] != '0';", function(draw, 'native_enabled'))


if __name__ == '__main__':
    unittest.main()
