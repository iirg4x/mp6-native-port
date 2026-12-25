"""Exercise Aurora's texgen dependency analysis without a renderer or disc."""

from pathlib import Path
import re
import subprocess
import tempfile
import unittest

from tools import build

try:
    from tests.test_gx_pipeline_config_reuse import balanced_block
except ModuleNotFoundError:
    from test_gx_pipeline_config_reuse import balanced_block


ROOT = Path(__file__).resolve().parents[1]
AURORA = ROOT / 'third_party/aurora'


class GxTexgen(unittest.TestCase):
    def test_file_select_wipe_and_inactive_selectors(self):
        gx = (AURORA / 'lib/gx/gx.hpp').read_text(encoding='utf-8')
        header = (AURORA / 'lib/gx/shader_info.hpp').read_text(encoding='utf-8')
        source = (AURORA / 'lib/gx/shader_info.cpp').read_text(encoding='utf-8')
        # Use the production shader configuration and analysis. The code under
        # test only needs these CPU-side types and uniform size utilities.
        fixture = r'''
#include <array>
#include <bitset>
#include <cassert>
#include <cfloat>
#include <cstdlib>
#include <aurora/math.hpp>
#include <aurora/gx_water.h>
#include <dolphin/gx/GXEnum.h>

#define ZoneScoped
using namespace aurora;
namespace GX { constexpr u8 MaxLights = 8; }
namespace gfx { u32 align_uniform(u32 size) { return (size + 255) & ~255u; } }
namespace motion { u32 uniform_size(bool) { return 0; } }
constexpr u8 color_channel(GXChannelID id) { return id % 2; }
struct { void fatal(auto...) { std::abort(); } } Log;
'''
        fixture += '\n'.join(re.findall(r'^constexpr u32 Max\w+ = .*?;', gx, re.M)) + '\n'
        fixture += 'template <typename Arg, Arg Default>\n'
        for name in ('TevPass', 'TevOp', 'TevStage', 'IndStage', 'ColorChannelConfig',
                     'TcgConfig', 'TevSwap', 'AlphaCompare', 'Light', 'Fog',
                     'AttrConfig', 'ShaderConfig', 'ShaderInfo'):
            fixture += balanced_block(gx, f'struct {name} {{') + ';\n'
        for text, signatures in (
            (header, ('inline bool has_texgens(', 'inline GXTexCoordID resolve_tev_texcoord(')),
            (source, ('bool is_alpha_bump_channel(', 'bool uses_alpha_bump(', 'void color_arg_reg_info(',
                      'void alpha_arg_reg_info(', 'bool uses_tev_texture(', 'ShaderInfo build_shader_info(')),
        ):
            fixture += '\n'.join(balanced_block(text, signature) for signature in signatures) + '\n'
        fixture += r'''
int main() {
  // The File Select depth wipe uses constants and zero texgens, but inherits
  // indirect warp state from the animated file-slot material.
  ShaderConfig config{};
  config.tevStageCount = 1;
  config.numIndStages = 1;
  config.indStages[0] = {GX_TEXCOORD1, GX_TEXMAP2, GX_ITS_1, GX_ITS_1};
  auto& stage = config.tevStages[0];
  stage.colorPass.d = GX_CC_ONE;
  stage.texCoordId = GX_TEXCOORD0;
  stage.indTexMtxId = GX_ITM_0;
  stage.indTexBiasSel = GX_ITB_STU;
  auto info = build_shader_info(config);
  assert(info.sampledTexCoords.none());
  assert(info.sampledTextures.none());
  assert(info.usedIndStages.none());
  assert(info.usedIndTexMtxs.none());

  // Both the direct and indirect selectors exceed the single active texgen.
  config.tcgs[0].src = GX_TG_TEX0;
  stage.texMapId = GX_TEXMAP6;
  stage.texCoordId = GX_TEXCOORD7;
  stage.colorPass.d = GX_CC_TEXC;
  info = build_shader_info(config);
  assert(info.sampledTexCoords.to_ulong() == 1u);
  assert(info.sampledTextures.to_ulong() == ((1u << GX_TEXMAP2) | (1u << GX_TEXMAP6)));
  assert(info.usedIndStages.to_ulong() == 1u);

  // A combiner reading alpha bump still needs the indirect sample even
  // when its UV defaults to the origin.
  config.tcgs[0] = {};
  stage.colorPass.d = GX_CC_RASA;
  stage.channelId = GX_ALPHA_BUMP;
  stage.indTexAlphaSel = GX_ITBA_S;
  info = build_shader_info(config);
  assert(info.sampledTexCoords.none());
  assert(info.sampledTextures.to_ulong() == (1u << GX_TEXMAP2));
  assert(info.usedIndStages.to_ulong() == 1u);
  assert(info.usedIndTexMtxs.none());
}
'''
        with tempfile.TemporaryDirectory(prefix='gx-texgen-') as temporary:
            folder = Path(temporary)
            cpp = folder / 'test.cpp'
            cpp.write_text(fixture, encoding='utf-8')
            executable = folder / 'gx-texgen.exe'
            compile_result = subprocess.run(
                [build.ZIG, 'c++', '-std=c++20', '-O2', '-UNDEBUG', '-DTARGET_PC',
                 '-I' + str(AURORA / 'include'), str(cpp), '-o', str(executable)],
                cwd=ROOT, capture_output=True, text=True, timeout=90,
            )
            self.assertEqual(compile_result.returncode, 0, compile_result.stderr)
            run = subprocess.run([str(executable)], capture_output=True, text=True, timeout=10)
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
