"""Run the GX visibility, alpha and TEV range proofs without a GPU."""
from pathlib import Path
import re
import subprocess
import tempfile
import unittest

from tests.test_frame_resource_lifetimes import declaration, function
from tools import build

ROOT = Path(__file__).resolve().parents[1]
AURORA = ROOT / 'third_party/aurora'


def read(path):
    return (AURORA / 'lib' / path).read_text(encoding='utf-8')


class FragmentWork(unittest.TestCase):
    def test_native_predicates_and_draw_order(self):
        gx = read('gx/gx.hpp')
        pipe = read('gx/pipeline.hpp')
        cp = read('gx/command_processor.cpp')
        info = read('gx/shader_info.hpp')
        headers = {
            'stages.inc': [
                gx[gx.index('template <typename Arg, Arg Default>'):gx.index('struct TevOp {')],
                *(declaration(gx, name) for name in ('TevOp', 'TevStage', 'TevSwap', 'AlphaCompare', 'TcgConfig')),
                re.search(r'enum class WaterOrder[^;]+;', pipe).group(),
            ],
            'pipeline.inc': [
                declaration(pipe, 'PipelineConfig'), declaration(read('gx/shader.cpp'), 'TevRanges'),
                *(function(info, name) for name in ('has_texgens', 'resolve_tev_texcoord')),
                function(read('gfx/texture.cpp'), 'opaque_rgba8'),
                *(function(cp, name) for name in ('fold_compare', 'fold_alpha_test_passes',
                                                 'passes_texture_alpha', 'draw_variant', 'water_order')),
                function(read('gfx/common.cpp'), 'next_water_command'),
            ],
        }
        (ROOT / 'build').mkdir(exist_ok=True)
        with tempfile.TemporaryDirectory(prefix='gx-fragments-', dir=ROOT / 'build') as tmp:
            folder = Path(tmp)
            for filename, pieces in headers.items():
                (folder / filename).write_text('\n'.join(pieces), encoding='utf-8')
            exe = folder / 'test.exe'
            result = subprocess.run([build.ZIG, 'c++', '-std=c++20', '-O2', '-I' + str(folder),
                                     '-I' + str(AURORA / 'include'), str(ROOT / 'tests/native/gx_fragment_work_selftest.cpp'),
                                     '-o', str(exe)], capture_output=True, text=True, timeout=120)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            result = subprocess.run([str(exe)], capture_output=True, text=True, timeout=15)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_upload_and_memo_lifetime(self):
        texture = read('gfx/texture.cpp')
        upload = function(texture, 'new_static_texture_2d')
        self.assertIn('ref.staticImage && ref.format == wgpu::TextureFormat::RGBA8Unorm', upload)
        self.assertIn('ref.opaqueAlpha && opaque_rgba8(data.data() + offset, dataSize)', upload)
        self.assertIn('ref.opaqueAlpha = false', function(texture, 'write_texture'))
        cp = read('gx/command_processor.cpp')
        # One TEV program can alternate opaque and cutout images within a single frame.
        self.assertIn('sDrawPipeline.opaque == opaque', function(cp, 'find_draw_pipeline'))
        self.assertIn('&config != &base', function(cp, 'prepare_gx_draw'))


if __name__ == '__main__':
    unittest.main()
