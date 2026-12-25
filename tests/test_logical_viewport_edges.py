"""A full-frame logical viewport/scissor must reach the render target's last column.

Widescreen renders a logical framebuffer 16-aligned below the window aspect
(1920x1080 -> 848x480) and Aurora maps it onto the real target. With a float
scale factor, 848 * (1920 / 848) is 1919.9999, so the rightmost column of a
1920- or 3840-wide window was never drawn (a black line). This compiles the
production map_logical_viewport/map_logical_scissor against minimal stubs and
checks every window width and common heights.
"""
from pathlib import Path
import re
import subprocess
import tempfile
import unittest
from tools import build

ROOT = Path(__file__).resolve().parents[1]

HARNESS = r'''
#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <utility>
using u32 = uint32_t;
using f32 = float;
template <typename T> struct Vec2 { T x, y; };
enum AuroraViewportPolicy { AURORA_VIEWPORT_FIT, AURORA_VIEWPORT_STRETCH, AURORA_VIEWPORT_NATIVE };
namespace gfx {
struct Viewport { float left, top, width, height, znear, zfar; };
struct ClipRect { int32_t x, y, width, height; };
static Vec2<uint32_t> g_target;
static bool g_offscreen;
static Vec2<uint32_t> get_render_target_size() noexcept { return g_target; }
static bool is_offscreen() noexcept { return g_offscreen; }
} // namespace gfx
static struct {
  AuroraViewportPolicy viewportPolicy = AURORA_VIEWPORT_FIT;
  gfx::Viewport logicalViewport;
  gfx::ClipRect logicalScissor;
} g_gxState;
namespace aurora {
namespace gfx = ::gfx;
namespace gx::fifo {
static unsigned drains;
void drain() { ++drains; }
}
}
namespace vi {
static Vec2<uint32_t> g_size;
static Vec2<uint32_t> configured_fb_size() noexcept { return g_size; }
}
static Vec2<uint32_t> g_logical;
static Vec2<uint32_t> logical_fb_size() noexcept { return g_logical; }
gfx::Viewport map_logical_viewport(const gfx::Viewport&, bool useEfbLogicalSize = false) noexcept;
gfx::ClipRect map_logical_scissor(const gfx::ClipRect&, bool useEfbLogicalSize = false) noexcept;
namespace aurora::gx {
using ::map_logical_viewport;
using ::map_logical_scissor;
}
static gfx::Viewport coverage;
static gfx::ClipRect coverageScissor;
static unsigned viewportWrites, scissorWrites;
// What the decoder's GX2_SET_EFB_COVERAGE_VIEWPORT handler calls.
static void set_render_viewport(const gfx::Viewport& viewport) {
  ++viewportWrites;
  coverage = viewport;
}
static void set_render_scissor(const gfx::ClipRect& scissor) {
  ++scissorWrites;
  coverageScissor = scissor;
}
#define CHECK(condition, ...) assert(condition)
using u8 = uint8_t;
static f32 read_f32(const u8* data, bool) {
  f32 value;
  std::memcpy(&value, data, 4);
  return value;
}
#include "subject.inc"
// The handler as the decoder runs it, on the command's two floats.
static void GX2SetEfbCoverageViewport(f32 offsetX, f32 offsetY) {
  u8 data[8];
  std::memcpy(data, &offsetX, 4);
  std::memcpy(data + 4, &offsetY, 4);
  u32 pos = 0;
  const u32 size = sizeof(data);
  const bool bigEndian = false;
  {
#include "handler.inc"
  }
  assert(pos == size);
}

static void verify_coverage_uses_efb_basis() {
  // Keep the fractional origin and depth range obtained from XF, even though
  // the current private pass ordinarily maps against its physical size.
  vi::g_size = g_logical = {848u, 480u};
  gfx::g_target = {1707u, 960u};
  g_gxState.logicalViewport = {0.000015258789f, 199.999985f, 445.200043f, 280.f, 0.1f, 0.9f};
  g_gxState.logicalScissor = {425, 242, 425, 238};
  const auto onscreen = map_logical_viewport(g_gxState.logicalViewport);
  const auto scissor = map_logical_scissor(g_gxState.logicalScissor);
  assert(scissor.x == 855 && scissor.y == 484 && scissor.width == 852 && scissor.height == 476);
  g_logical = gfx::g_target;
  GX2SetEfbCoverageViewport(0, 0);
  assert(viewportWrites == 0 && scissorWrites == 0);

  gfx::g_offscreen = true;
  GX2SetEfbCoverageViewport(0.125f, 0.375f);
  assert(viewportWrites == 1 && scissorWrites == 1);
  assert(coverage.left == onscreen.left + 0.125f && coverage.top == onscreen.top + 0.375f);
  assert(coverage.width == onscreen.width && coverage.height == onscreen.height);
  assert(coverage.znear == onscreen.znear && coverage.zfar == onscreen.zfar);
  assert(coverageScissor.x == scissor.x && coverageScissor.y == scissor.y &&
         coverageScissor.width == scissor.width && coverageScissor.height == scissor.height);

  g_gxState.viewportPolicy = AURORA_VIEWPORT_NATIVE;
  GX2SetEfbCoverageViewport(0, 0);
  assert(coverage.left == g_gxState.logicalViewport.left && coverage.width == g_gxState.logicalViewport.width);
  assert(coverageScissor.x == g_gxState.logicalScissor.x && coverageScissor.width == g_gxState.logicalScissor.width);
}

static int logical_width(int w, int h) {
  int raw = (int)(480.0f * ((float)w / (float)h));
  raw &= ~15;
  return raw < 640 ? 640 : raw;
}

int main() {
  const int heights[] = {480, 720, 768, 900, 1080, 1200, 1440, 1600, 2160, 2880, 4320};
  int failures = 0;
  for (int h : heights) {
    for (int w = 640; w <= 7680; ++w) {
      const int lw = logical_width(w, h);
      g_logical = {(uint32_t)lw, 480u};
      gfx::g_target = {(uint32_t)w, (uint32_t)h};
      const gfx::Viewport vp = map_logical_viewport({0.f, 0.f, (float)lw, 480.f, 0.f, 1.f});
      const gfx::ClipRect sc = map_logical_scissor({0, 0, lw, 480});
      // The last pixel centre must be inside the viewport, and the scissor must
      // cover the whole target.
      const bool ok = vp.left == 0.f && vp.top == 0.f && vp.left + vp.width >= (float)w &&
                      vp.top + vp.height >= (float)h && sc.x == 0 && sc.y == 0 && sc.width == w &&
                      sc.height == h;
      if (!ok && failures++ < 10) {
        std::printf("%dx%d (logical %d): viewport %.6f+%.6f, %.6f+%.6f scissor %d,%d %dx%d\n", w, h, lw,
                    vp.left, vp.width, vp.top, vp.height, sc.x, sc.y, sc.width, sc.height);
      }
    }
  }
  verify_coverage_uses_efb_basis();
  std::printf("failures: %d\n", failures);
  return failures == 0 ? 0 : 1;
}
'''


def function(source, signature):
    start = source.index(signature)
    end = source.index('\n}\n', start) + 3
    return source[start:end]


class LogicalViewportEdges(unittest.TestCase):
    def test_full_frame_reaches_last_column(self):
        source = (ROOT / 'third_party/aurora/lib/gx/gx.cpp').read_text(encoding='utf-8')
        subject = '\n'.join(function(source, signature) for signature in (
            'static float map_logical_coord(',
            'gfx::Viewport map_logical_viewport(',
            'gfx::ClipRect map_logical_scissor(',
        ))
        self.assertNotRegex(subject, r'scale[XY]\s*=', 'mapping must not go through a rounded scale factor')
        # The cover-pass viewport is placed by the decoder from the viewport
        # it has decoded; the front end only records the offsets.
        exports = (ROOT / 'third_party/aurora/lib/dolphin/gx/GXAurora.cpp').read_text(encoding='utf-8')
        front = function(exports, 'void GX2SetEfbCoverageViewport(')
        self.assertIn('GX_WRITE_AURORA(GX2_SET_EFB_COVERAGE_VIEWPORT);', front)
        self.assertNotIn('drain', front)
        decoder = (ROOT / 'third_party/aurora/lib/gx/command_processor.cpp').read_text(encoding='utf-8')
        begin = decoder.index('  } else if (subCmd == GX2_SET_EFB_COVERAGE_VIEWPORT) {')
        begin = decoder.index('\n', begin) + 1
        handler = decoder[begin:decoder.index('  } else if (subCmd == ', begin)]
        with tempfile.TemporaryDirectory(prefix='viewport-edges-', dir=ROOT / 'build') as temporary:
            directory = Path(temporary)
            (directory / 'subject.inc').write_text(subject)
            (directory / 'handler.inc').write_text(handler)
            (directory / 'harness.cpp').write_text(HARNESS)
            exe = directory / 'test.exe'
            result = subprocess.run([build.ZIG, 'c++', '-std=c++20', '-O2', '-I' + str(directory),
                                     str(directory / 'harness.cpp'), '-o', str(exe)],
                                    capture_output=True, text=True, timeout=120)
            self.assertEqual(result.returncode, 0, result.stderr)
            result = subprocess.run([str(exe)], capture_output=True, text=True, timeout=60)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)


if __name__ == '__main__':
    unittest.main()
