"""Exercise the actual read-only pass admission and attachment descriptor."""
from pathlib import Path
import subprocess
import tempfile
import unittest
from tools import build
from tests.test_frame_resource_lifetimes import function

ROOT = Path(__file__).resolve().parents[1]


class ReadonlyFoliageDepth(unittest.TestCase):
    def test_production_admission_and_descriptor(self):
        source = (ROOT/'third_party/aurora/lib/gfx/common.cpp').read_text()
        render = function(source, 'render')
        start = render.index('      depthStencilAttachment = {')
        end = render.index('      depthStencilAttachmentPtr', start)
        descriptor = ('wgpu::RenderPassDepthStencilAttachment descriptor(const Pass& passInfo) {\n'
                      '  const bool captureDepthSnapshot=false;\n'
                      '  wgpu::RenderPassDepthStencilAttachment depthStencilAttachment;\n'
                      +render[start:end]+'  return depthStencilAttachment;\n}\n')
        with tempfile.TemporaryDirectory(prefix='foliage-readonly-', dir=ROOT/'build') as tmp:
            folder=Path(tmp)
            (folder/'subject.inc').write_text(function(source, 'create_pass_with_readonly_efb_depth')+'\n'+descriptor)
            exe=folder/'test.exe'
            result=subprocess.run([build.ZIG, 'c++', '-std=c++20', '-O2', '-UNDEBUG',
                '-I'+str(folder), str(ROOT/'tests/native/readonly_foliage_depth_selftest.cpp'),
                '-o', str(exe)], capture_output=True, text=True, timeout=90)
            self.assertEqual(result.returncode,0,result.stderr)
            result=subprocess.run([str(exe)],capture_output=True,text=True,timeout=10)
            self.assertEqual(result.returncode,0,result.stdout+result.stderr)

    def test_contract_and_fallback(self):
        source=(ROOT/'src/gx/ambient_occlusion.cpp').read_text()
        begin=source[source.index('static bool begin_scene_depth_pass'):source.index('extern "C" int mp6_ao_foliage_begin')]
        self.assertIn('!gfx::ao_compatibility_mode() && gfx::create_pass_with_readonly_efb_depth(width,height)',begin)
        self.assertLess(begin.index('create_pass_with_readonly_efb_depth'),begin.index('FoliageSeedJob'))
        for name, note in [('mp6_ao_foliage_begin','mp6_fi_note_ao_foliage'), ('mp6_rt_material_begin','mp6_fi_note_rt_material')]:
            wrapper = function(source, name)
            self.assertLess(wrapper.index('begin_scene_depth_pass'), wrapper.index(note))
        mask=(ROOT/'include/mp6_ao_foliage_draw.h').read_text()
        self.assertIn('GXSetZMode(!mp6AoOverlayDrawing,GX_LEQUAL,GX_FALSE);',mask)
        self.assertIn('mp6AoOverlayDrawing=saved->colorLayer && saved->ui && '
                      '(draw->model->attr & HU3D_ATTR_ZCMP_OFF);',mask)
        self.assertIn('mp6AoOverlayDrawing=0;',mask)


if __name__=='__main__':
    unittest.main()
