// MP6_CLEAR_FOLD: the real fold predicates (extracted from
// third_party/aurora/lib/gx/command_processor.cpp by tests/test_efb_dead_stores.py)
// against hand-checked cases. Hu3DShadowExec's background quad must fold;
// anything that leaves a pixel to the previous contents must not.
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include <aurora/math.hpp>
#include <dolphin/gx/GXEnum.h>

using aurora::Mat3x4;
using aurora::Mat4x4;
using aurora::Vec4;

namespace aurora::gfx {
struct Viewport {
  float left, top, width, height, znear, zfar;
};
struct ClipRect {
  int32_t x, y, width, height;
};
} // namespace aurora::gfx
namespace gfx = aurora::gfx;

#include "alpha_compare.inc"
#include "fold.inc"

static int failures = 0;
#define EXPECT(cond)                                                                                                   \
  do {                                                                                                                 \
    if (!(cond)) {                                                                                                     \
      std::printf("FAILED line %d: %s\n", __LINE__, #cond);                                                           \
      ++failures;                                                                                                      \
    }                                                                                                                  \
  } while (0)

static Mat3x4<float> identity3x4() {
  return Mat3x4<float>{Vec4<float>{1.f, 0.f, 0.f, 0.f}, Vec4<float>{0.f, 1.f, 0.f, 0.f},
                       Vec4<float>{0.f, 0.f, 1.f, 0.f}};
}

// MTXOrtho(t, b, l, r, n, f) as GX loads it, with the shader's reversed z (third row negated).
static Mat4x4<float> ortho_clip(float t, float b, float l, float r, float n, float f) {
  Mat4x4<float> m{};
  m.m0 = Vec4<float>{2.f / (r - l), 0.f, 0.f, -(r + l) / (r - l)};
  m.m1 = Vec4<float>{0.f, 2.f / (t - b), 0.f, -(t + b) / (t - b)};
  m.m2 = Vec4<float>{0.f, 0.f, 1.f / (f - n), f / (f - n)};
  m.m3 = Vec4<float>{0.f, 0.f, 0.f, 1.f};
  return m;
}

static FoldGeometry shadow_quad(u32 w, u32 h) {
  FoldGeometry g;
  g.pos = {{{0.f, 0.f, 0.f}, {1.f, 0.f, 0.f}, {1.f, 1.f, 0.f}, {0.f, 1.f, 0.f}}};
  g.model = identity3x4();
  g.clip = ortho_clip(0.f, 1.f, 0.f, 1.f, 0.f, 1.f);
  g.viewport = {0.f, 0.f, float(w), float(h), 0.f, 1.f};
  g.scissor = {0, 0, int32_t(w), int32_t(h)};
  g.width = w;
  g.height = h;
  g.cull = GX_CULL_NONE;
  return g;
}

int main() {
  // Hu3DShadowExec's quad: (0,0) (1,0) (1,1) (0,1) under ortho(0, 1, 0, 1, 0, 1), identity, full viewport.
  {
    auto g = shadow_quad(2960, 1848);
    EXPECT(fold_geometry_covers(g, g.model));
    g.cull = GX_CULL_BACK; // clockwise on screen: the front
    EXPECT(fold_geometry_covers(g, g.model));
    g.cull = GX_CULL_FRONT;
    EXPECT(!fold_geometry_covers(g, g.model));
    g.cull = GX_CULL_ALL;
    EXPECT(!fold_geometry_covers(g, g.model));
  }
  {
    auto g = shadow_quad(1480, 924);
    g.pos[0][0] = 0.01f; // one corner moved in: not a rectangle any more
    g.pos[3][0] = 0.01f; // the left side moved in: a column of pixels is left
    EXPECT(!fold_geometry_covers(g, g.model));
  }
  {
    auto g = shadow_quad(1480, 924);
    g.scissor = {0, 0, 1480, 900}; // the scissor keeps the bottom rows
    EXPECT(!fold_geometry_covers(g, g.model));
    g = shadow_quad(1480, 924);
    g.viewport = {0.f, 0.f, 1000.f, 924.f, 0.f, 1.f}; // a split-screen viewport
    EXPECT(!fold_geometry_covers(g, g.model));
    g = shadow_quad(1480, 924);
    g.width = 1600; // the target is wider than the viewport
    EXPECT(!fold_geometry_covers(g, g.model));
  }
  {
    auto g = shadow_quad(1480, 924);
    std::swap(g.pos[1], g.pos[2]); // a bow tie: the triangles 012 and 230 leave two quarters
    EXPECT(!fold_geometry_covers(g, g.model));
  }
  {
    auto g = shadow_quad(1480, 924);
    auto model = identity3x4();
    model.m2 = Vec4<float>{0.f, 0.f, 1.f, 0.5f}; // z = 0.5: GX z -1.5, past the far plane
    EXPECT(!fold_geometry_covers(g, model));
    model.m2 = Vec4<float>{0.f, 0.f, 1.f, -0.5f}; // inside the depth range
    EXPECT(fold_geometry_covers(g, model));
    model = identity3x4();
    model.m0 = Vec4<float>{2.f, 0.f, 0.f, -0.5f}; // twice as wide, still covering
    EXPECT(fold_geometry_covers(g, model));
    model.m0 = Vec4<float>{0.5f, 0.f, 0.f, 0.f}; // half the width
    EXPECT(!fold_geometry_covers(g, model));
  }
  {
    auto g = shadow_quad(1480, 924);
    g.clip.m3 = Vec4<float>{0.f, 0.f, -1.f, 0.f}; // perspective w = -z: w = 0 on the z = 0 plane
    EXPECT(!fold_geometry_covers(g, g.model));
  }

  // TEV: d + lerp(a, b, c) only when it is one input unchanged, on the 8-bit grid.
  float out = -1.f;
  EXPECT(fold_combine(0.f, 0.f, 0.f, 64.f / 255.f, GX_TEV_ADD, out) && out == 64.f / 255.f);
  EXPECT(fold_combine(0.f, 0.f, 1.f, 1.f, GX_TEV_ADD, out) && out == 1.f);
  EXPECT(fold_combine(0.2f, 0.f, 0.f, 0.f, GX_TEV_ADD, out) == (std::abs(0.2f * 255.f - std::round(0.2f * 255.f)) < 1e-4f));
  EXPECT(!fold_combine(0.f, 0.f, 0.f, 0.5f, GX_TEV_ADD, out)); // 127.5: the draw and the clear may round apart
  EXPECT(!fold_combine(1.f, 0.f, 0.5f, 0.f, GX_TEV_ADD, out)); // a real lerp
  EXPECT(!fold_combine(0.f, 1.f, 1.f, 1.f, GX_TEV_ADD, out));  // a sum
  EXPECT(!fold_combine(0.f, 1.f, 1.f, 1.f, GX_TEV_SUB, out));  // a difference
  EXPECT(!fold_combine(0.f, 0.f, 0.f, 1.f, GX_TEV_COMP_R8_GT, out));

  // Alpha test on the 8-bit alpha.
  AlphaCompare ac{};
  ac.comp0 = GX_GREATER;
  ac.ref0 = 0;
  ac.op = GX_AOP_AND;
  ac.comp1 = GX_ALWAYS;
  ac.ref1 = 0;
  EXPECT(fold_alpha_test_passes(ac, 1.f));
  EXPECT(!fold_alpha_test_passes(ac, 0.f));
  ac.ref0 = 255;
  EXPECT(!fold_alpha_test_passes(ac, 1.f));
  ac.op = GX_AOP_OR;
  EXPECT(fold_alpha_test_passes(ac, 1.f));

  // Blend factors that do not read the target.
  float v = -1.f;
  EXPECT(fold_blend_factor(GX_BL_SRCALPHA, 1.f, v) && v == 1.f);
  EXPECT(fold_blend_factor(GX_BL_INVSRCALPHA, 1.f, v) && v == 0.f);
  EXPECT(!fold_blend_factor(GX_BL_DSTALPHA, 1.f, v));
  EXPECT(!fold_blend_factor(GX_BL_INVDSTALPHA, 1.f, v));

  if (failures != 0) return 1;
  std::printf("clear fold selftest: ok\n");
  return 0;
}
