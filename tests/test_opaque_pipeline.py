"""Verify the exact production blend decision, including destination alpha."""
from pathlib import Path
import subprocess
import tempfile
import unittest
from tools import build
from tests.test_engine_pass import function

ROOT=Path(__file__).resolve().parents[1]


class OpaquePipeline(unittest.TestCase):
    def test_all_supported_blend_modes_and_write_masks(self):
        path=ROOT/'third_party/aurora/lib/gx/gx.cpp'
        if not path.exists():self.skipTest('configured local renderer unavailable')
        text=path.read_text()
        coverage_start = text.index('constexpr uint32_t kCoverageBlendAlpha =')
        coverage_alpha = text[coverage_start:text.index(';', coverage_start) + 1]
        funcs = '\n'.join([coverage_alpha] + [function(text, signature) for signature in (
            'static inline wgpu::BlendFactor to_blend_factor(',
            'static inline wgpu::BlendState to_blend_state(',
            'static inline wgpu::ColorWriteMask to_write_mask(',
        )])
        decision=text[text.index('  const auto replaces ='):text.index('  std::array<wgpu::ColorTargetState, 3> colorTargets{')]
        with tempfile.TemporaryDirectory(prefix='opaque-test-',dir=ROOT/'build') as tmp:
            folder=Path(tmp)
            source=folder/'test.cpp'
            source.write_text("""
#include <array>
#include <cstdint>
#include <cstdlib>
#include <dolphin/gx/GXEnum.h>
#include "selftest_assert.h"
namespace wgpu {
enum class BlendFactor {Zero,One,Src,Dst,OneMinusSrc,OneMinusDst,SrcAlpha,
 OneMinusSrcAlpha,DstAlpha,OneMinusDstAlpha,Constant};
enum class BlendOperation {Add,ReverseSubtract};
struct BlendComponent {BlendOperation operation;BlendFactor srcFactor,dstFactor;};
struct BlendState {BlendComponent color,alpha;};
enum class ColorWriteMask : u32 {None=0,Red=1,Green=2,Blue=4,Alpha=8};
ColorWriteMask operator|(ColorWriteMask a, ColorWriteMask b) {
  return static_cast<ColorWriteMask>(static_cast<u32>(a) | static_cast<u32>(b));
}
ColorWriteMask& operator|=(ColorWriteMask& a, ColorWriteMask b) { return a = a | b; }
}
#define DEFAULT_FATAL(...) default: std::exit(2)
"""+funcs+"""
bool candidate(wgpu::BlendState blendState,bool rgb,bool alpha) {
  struct {bool colorUpdate,alphaUpdate;} config{rgb,alpha};
"""+decision+"""
  return opaque;
}
int main() {
  using wgpu::BlendFactor;
  for (int mask = 0; mask < 4; ++mask) {
    assert(static_cast<u32>(to_write_mask(mask & 1, mask & 2)) ==
           ((mask & 1 ? 7u : 0u) | (mask & 2 ? 8u : 0u)));
  }
  constexpr std::array logicOps{GX_LO_CLEAR, GX_LO_COPY, GX_LO_NOOP};
  for (int mode = GX_BM_NONE; mode < GX_MAX_BLENDMODE; ++mode)
  for (int src = GX_BL_ZERO; src <= GX_BL_INVDSTALPHA; ++src)
  for (int dst = GX_BL_ZERO; dst <= GX_BL_INVDSTALPHA; ++dst)
  for (auto op : logicOps)
  for (u32 alpha : {UINT32_MAX, 128u, kCoverageBlendAlpha}) {
    auto state = to_blend_state(GXBlendMode(mode), GXBlendFactor(src), GXBlendFactor(dst), op, alpha);
    if (alpha == kCoverageBlendAlpha) {
      assert(state.alpha.operation == wgpu::BlendOperation::Add);
      assert(state.alpha.srcFactor == BlendFactor::One);
      assert(state.alpha.dstFactor == BlendFactor::OneMinusSrcAlpha);
    } else if (alpha != UINT32_MAX) {
      assert(state.alpha.operation == wgpu::BlendOperation::Add);
      assert(state.alpha.srcFactor == BlendFactor::Constant);
      assert(state.alpha.dstFactor == BlendFactor::Zero);
    }
    bool identity = mode == GX_BM_NONE || (mode == GX_BM_LOGIC && op == GX_LO_COPY) ||
                    (mode == GX_BM_BLEND && src == GX_BL_ONE && dst == GX_BL_ZERO);
    for (int mask = 0; mask < 4; ++mask) {
      bool expected = (!(mask & 1) || identity) && (!(mask & 2) || (identity && alpha == UINT32_MAX));
      assert(candidate(state, mask & 1, mask & 2) == expected);
    }
  }
}
""")
            result=subprocess.run([build.ZIG,'c++','-std=c++20','-O2','-UNDEBUG','-DTARGET_PC=1',str(source),
                '-I'+str(ROOT/'third_party/aurora/include'), '-I'+str(ROOT/'tests/native'),
                '-o',str(folder/'test.exe')],capture_output=True,text=True,timeout=90)
            self.assertEqual(result.returncode,0,result.stderr)
            result=subprocess.run([str(folder/'test.exe')],capture_output=True,text=True,timeout=10)
            self.assertEqual(result.returncode,0,result.stdout+result.stderr)


if __name__=='__main__':unittest.main()
