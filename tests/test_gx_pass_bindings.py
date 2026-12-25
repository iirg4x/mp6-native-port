"""Check production GX draw-state reuse against independent draw semantics."""
from pathlib import Path
import subprocess
import tempfile
import unittest
from tools import build

ROOT = Path(__file__).resolve().parents[1]


class GxPassBindings(unittest.TestCase):
    def test_draw_state_and_index_addressing(self):
        base = ROOT / 'third_party/aurora/lib'
        header = (base/'gx/pipeline.hpp').read_text()
        gx_header = (base/'gx/gx.hpp').read_text()
        bounds = gx_header[gx_header.index('struct CertifiedPositionBounds {'):gx_header.index('struct GXState {')]
        gpu_header = (base/'webgpu/gpu.hpp').read_text()
        viewport = gpu_header[gpu_header.index('struct Viewport {'):gpu_header.index('extern wgpu::Device')]
        source = (base/'gx/pipeline.cpp').read_text()
        draw = header[header.index('enum class WaterOrder'):header.index('constexpr uint32_t GXPipelineConfigVersion')]
        state = header[header.index('struct RenderState {'):header.index('void render(')]
        render = source[source.index('void render('):source.rindex('} // namespace')]
        common = (base/'gfx/common.cpp').read_text()
        dispatch = common[common.index('static void render_pass('):common.index('void render_pass(const wgpu::RenderPassEncoder& pass, u32')]
        self.assertIn('gx::RenderState gxState{};', dispatch)
        self.assertIn('gx::render(draw.gx, pass, gxState);', dispatch)
        # Every state-changing foreign draw invalidates pass-local GX bindings.
        for marker, end in (('case ShaderType::Clear:', 'break;'),
                            ('case ShaderType::Rml:', 'break;'),
                            ('case CommandType::CustomDraw:', '} break;')):
            block = dispatch[dispatch.index(marker):]
            self.assertIn('gxState = {};', block[:block.index(end)])
        clip = common[common.index('template <typename Box>\nstatic std::pair<double, double> coordinate_range('):common.index('static void seal_pass(FramePacket& frame, uint32_t passIndex) {')]
        common_header = (base/'gfx/common.hpp').read_text()
        clip_rect = common_header[common_header.index('struct ClipRect {'):]
        clip_rect = clip_rect[:clip_rect.index('};') + 3]
        subject = ('namespace aurora::gx {\n' + bounds + draw + state + render + '}\n'
                   + 'namespace aurora::gfx {\n' + viewport + clip_rect + clip + '}\n')
        with tempfile.TemporaryDirectory(prefix='gx-bindings-', dir=ROOT/'build') as temporary:
            directory = Path(temporary)
            (directory/'gx_bindings_subject.inc').write_text(subject)
            exe = directory/'test.exe'
            result = subprocess.run([build.ZIG, 'c++', '-std=c++20', '-O2', '-UNDEBUG',
                '-I'+str(directory), '-I'+str(base.parent/'include'),
                str(ROOT/'tests/native/gx_pass_bindings_selftest.cpp'),
                '-o', str(exe)], capture_output=True, text=True, timeout=90)
            self.assertEqual(result.returncode, 0, result.stderr)
            result = subprocess.run([str(exe)], capture_output=True, text=True, timeout=30)
            self.assertEqual(result.returncode, 0, result.stdout+result.stderr)


if __name__ == '__main__':
    unittest.main()
