#include <array>
#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <cstdio>
#include <vector>
#include <aurora/draw_count.hpp>
#include <dolphin/gx/GXEnum.h>

namespace wgpu {
enum class IndexFormat { Uint16, Uint32 };
constexpr uint64_t kWholeSize = UINT64_MAX;
struct Color { double r, g, b, a; };
struct Draw {
  bool indexed;
  uint32_t count, instances, uniform, pipeline;
  uint64_t texture, indexByteOffset;
  double alpha;
  bool operator==(const Draw&) const = default;
};
struct RenderPassEncoder {
  mutable uint64_t texture = 0, offset = 0, size = 0;
  mutable uint32_t uniform = 0, pipeline = 0;
  mutable IndexFormat format = IndexFormat::Uint16;
  mutable double alpha = 0;
  mutable uint32_t textureCalls = 0, indexCalls = 0, uniformCalls = 0;
  mutable uint64_t group0 = 0;
  mutable uint32_t group0Calls = 0;
  mutable bool residentIndex = false;
  mutable std::vector<Draw> draws;
  void SetBindGroup(uint32_t slot, uint64_t group, size_t count = 0, const uint32_t* offsets = nullptr) const {
    if (slot == 1) {
      assert(group == 13 && count == 1);
      uniform = offsets[0];
      ++uniformCalls;
    } else if (slot == 0) {
      group0 = group;
      ++group0Calls;
    } else {
      assert(slot == 2);
      texture = group;
      ++textureCalls;
    }
  }
  void SetIndexBuffer(uint32_t buffer, IndexFormat fmt, uint64_t start, uint64_t length) const {
    // 19 is the resident geometry's u32 index buffer (8 MiB heap).
    const uint64_t capacity = buffer == 19 ? (8ull << 20) : 1048576;
    if (length == kWholeSize) length = capacity - start;
    assert((buffer == 17 || buffer == 19) && start + length <= capacity);
    assert((buffer == 19) == (fmt == IndexFormat::Uint32));
    residentIndex = buffer == 19;
    format = fmt; offset = start; size = length; ++indexCalls;
  }
  void SetBlendConstant(const Color* color) const { alpha = color->a; }
  void Draw(uint32_t count, uint32_t instances) const {
    draws.push_back({false, count, instances, uniform, pipeline, texture, 0, alpha});
  }
  void DrawIndexed(uint32_t count, uint32_t instances, uint32_t firstIndex = 0) const {
    const uint64_t width = residentIndex ? 4 : 2;
    assert(format == (residentIndex ? IndexFormat::Uint32 : IndexFormat::Uint16));
    assert(uint64_t(firstIndex + count) * width <= size);
    draws.push_back({true, count, instances, uniform, pipeline, texture, offset + firstIndex * width, alpha});
  }
};
}

namespace aurora::gfx {
using BindGroupRef = uint64_t;
using PipelineRef = uint32_t;
struct Range { uint32_t offset, size; };
constexpr uint64_t IndexBufferSize = 1048576;
constexpr uint32_t g_indexBuffer = 17;
constexpr uint64_t g_uniformBindGroup = 13;
constexpr uint64_t g_staticBindGroup = 21;
// Resident geometry (gfx/resident): group 0 and a u32 index buffer of its own.
uint64_t resident_bind_group(bool arrays) { return arrays ? 32 : 31; }
uint32_t resident_index_buffer() { return 19; }
bool bind_pipeline(PipelineRef pipeline, const wgpu::RenderPassEncoder& pass) {
  if (!pipeline) return false;
  pass.pipeline = pipeline;
  return true;
}
uint64_t find_bind_group(uint64_t id) { assert(id); return id; }
}
namespace aurora::gx {
struct GXBindGroups { gfx::BindGroupRef textureBindGroup; };
}
#include "gx_bindings_subject.inc"

int main() {
  using namespace aurora;
  // At Z=-10 a unit projection puts the right viewport edge at view X=10.
  // Reusing the same local box at a changed pose must rerun the clip test.
  gx::CertifiedPositionBounds box{{-1, -1, 0}, {1, 1, 0}, 2};
  gfx::Viewport viewport{0, 0, 1000, 700, 0, 1};
  std::array<float, 28> matrices{};
  matrices[0] = matrices[5] = 1;
  matrices[14] = -1;
  matrices[16] = matrices[21] = matrices[26] = 1;
  matrices[27] = -10;
  // A full square shadow viewport. Include every caster, both sides of
  // its filtering border, and all four corners after dividing by W.
  gfx::ClipRect area{};
  assert(gfx::include_shadow_caster(area, box, matrices, 1000, 10));
  assert(area.x <= 440 && area.y <= 440 && area.x + area.width >= 560 && area.y + area.height >= 560);
  assert(area.width <= 124 && area.height <= 124);
  matrices[19] = 9.75f;
  matrices[23] = -9.75f;
  assert(gfx::include_shadow_caster(area, box, matrices, 1000, 10));
  assert(area.x <= 440 && area.y <= 440 && area.x + area.width == 1000 && area.y + area.height == 1000);
  const auto kept = area;
  matrices[27] = 0;
  assert(!gfx::include_shadow_caster(area, box, matrices, 1000, 10));
  matrices[27] = -10;
  assert(!gfx::include_shadow_caster(area, {}, matrices, 1000, 10));
  matrices[19] = NAN;
  assert(!gfx::include_shadow_caster(area, box, matrices, 1000, 10));
  assert(area == kept);
  matrices[23] = 0;
  // The AO coverage seed shares the clip transform but has a fractional,
  // non-square viewport and must remain inside the effective GX scissor.
  matrices[19] = 0;
  gfx::ClipRect rect{40, 30, 712, 333};
  const gfx::Viewport split{3.5f, 6.25f, 830.75f, 465.5f, 0, 1};
  gfx::clip_coverage_to_box(rect, split, box, matrices);
  assert(rect.x <= 374 && rect.x+rect.width >= 464 && rect.width < 94);
  assert(rect.y <= 213 && rect.y+rect.height >= 264 && rect.height < 56);
  const auto limited = rect;
  matrices[27] = 0;
  gfx::clip_coverage_to_box(rect, split, box, matrices);
  assert(rect == limited);
  matrices[27] = -10;
  matrices[19] = NAN;
  gfx::clip_coverage_to_box(rect, split, box, matrices);
  assert(rect == limited);
  matrices[19] = 0;
  rect = {425, 213, 80, 40};
  gfx::clip_coverage_to_box(rect, split, box, matrices);
  assert(rect.x == 425 && rect.y == 213 && rect.width < 42 && rect.height == 40);
  matrices[19] = 12;
  gfx::clip_coverage_to_box(rect, split, box, matrices);
  assert(rect.width == 0);
  const gfx::ClipRect whole{0, 0, 1000, 700};
  gx::RejectPlanes planes;
  assert(gfx::gx_certified_frustum_reject(box, matrices, viewport, whole, &planes));
  // Rejected in front of the eye by a side: the eye plane and that side.
  assert(planes.count == 2 && gfx::gx_box_beyond_planes(box, planes));
  matrices[19] = 11.02f; // Within the guard band.
  assert(!gfx::gx_certified_frustum_reject(box, matrices, viewport, whole, &planes));
  assert(planes.count == 0);
  matrices[19] = 0;
  matrices[16] = -1;
  assert(!gfx::gx_certified_frustum_reject(box, matrices, viewport, whole, nullptr));
  matrices[19] = 12;
  assert(gfx::gx_certified_frustum_reject(box, matrices, viewport, whole, &planes));
  {
    // A box nearer the centre is not beyond the planes that one was rejected by.
    gx::CertifiedPositionBounds nearer = box;
    nearer.min[0] = 9;
    nearer.max[0] = 11;
    assert(!gfx::gx_box_beyond_planes(nearer, planes));
  }
  box.max[2] = 11; // A corner crosses the eye plane.
  assert(!gfx::gx_certified_frustum_reject(box, matrices, viewport, whole, nullptr));
  box.max[2] = 0;
  // The scissor keeps the right half: a box in the left half is outside it,
  // one in the right half is not, and neither is outside the whole viewport.
  matrices[16] = 1;
  const gfx::ClipRect rightHalf{500, 0, 500, 700};
  matrices[19] = -5;
  assert(!gfx::gx_certified_frustum_reject(box, matrices, viewport, whole, nullptr));
  assert(gfx::gx_certified_frustum_reject(box, matrices, viewport, rightHalf, nullptr));
  matrices[19] = 5;
  assert(!gfx::gx_certified_frustum_reject(box, matrices, viewport, rightHalf, nullptr));
  // Wholly behind the eye: rejected whatever its place across the picture.
  matrices[19] = 0;
  matrices[27] = 10;
  assert(gfx::gx_certified_frustum_reject(box, matrices, viewport, whole, &planes));
  assert(planes.count == 1 && gfx::gx_box_beyond_planes(box, planes));
  matrices[27] = -10;
  wgpu::RenderPassEncoder pass;
  gx::RenderState state{};
  assert(gfx::encodedDraws == gfx::DrawCountUnavailable);
  gfx::encodedDraws = 0;
  std::vector<wgpu::Draw> expected;
  uint32_t seed = 5489, successful = 0, oldTextureCalls = 0;
  uint64_t texture = 0;
  double alpha = 0;
  auto random = [&]() { seed = seed * 1664525 + 1013904223; return seed; };
  for (uint32_t i = 0; i < 200000; ++i) {
    if (i % 257 == 0) { // New encoder/pass: nothing may carry over.
      assert(pass.draws == expected);
      expected.clear(); pass.draws.clear();
      state = {};
      pass.texture = texture = 0; pass.alpha = alpha = 0;
      pass.offset = 0; pass.size = 0;
    } else if (i % 89 == 0 || i % 173 == 0) { // Rml/custom overwrite GX state.
      pass.texture = texture = 987;
      pass.format = wgpu::IndexFormat::Uint32;
      pass.offset = 128; pass.size = 128;
      state = {};
    } else if (i % 113 == 0) { // Clear changes blend state, not the texture.
      pass.alpha = alpha = 1;
      state = {};
    }
    gx::DrawData draw{};
    draw.pipeline = (i % 97 == 0) ? 0 : 1 + random() % 13;
    draw.vtxCount = 1 + random() % 65535;
    draw.indexCount = (i % 7 == 0) ? 0 : 3 + random() % 1024;
    draw.instanceCount = 1 + random() % 32; // Includes line/point instancing.
    draw.uniformRange = {random() & 0x3ff00, 256};
    draw.idxRange.size = draw.indexCount * 2;
    draw.idxRange.offset = (random() % (1048576 - draw.idxRange.size)) & ~3U;
    if (i % 211 == 0) { // Last valid two bytes of the buffer.
      draw.indexCount = 1; draw.idxRange = {1048574, 2};
    }
    draw.bindGroups.textureBindGroup = (i % 11 == 0) ? 0 : 1 + (i / 31) % 64;
    draw.dstAlpha = (i % 3 == 0) ? random() % 256 : UINT32_MAX;
    if (draw.pipeline) {
      ++successful;
      if (draw.bindGroups.textureBindGroup) {
        texture = draw.bindGroups.textureBindGroup;
        ++oldTextureCalls;
      }
      if (draw.dstAlpha != UINT32_MAX) alpha = draw.dstAlpha / 255.f;
      expected.push_back({draw.indexCount != 0,
        draw.indexCount ? draw.indexCount : draw.vtxCount, draw.instanceCount,
        draw.uniformRange.offset, draw.pipeline, texture,
        draw.indexCount ? draw.idxRange.offset : 0, alpha});
    }
    gx::render(draw, pass, state);
    assert(pass.draws.size() == expected.size());
    if (!expected.empty()) assert(pass.draws.back() == expected.back());
  }
  assert(pass.draws == expected);
  // The counter belongs to the frame, including all its encoder prefixes.
  assert(gfx::encodedDraws == successful);
  gfx::encodedDraws = gfx::DrawCountUnavailable;
  gfx::draw(pass, 3u, 1u);
  assert(gfx::encodedDraws == gfx::DrawCountUnavailable);
  assert(pass.uniformCalls == successful);
  assert(pass.indexCalls < successful / 10);
  assert(pass.textureCalls < oldTextureCalls / 10);
  std::printf("200000 draws verified; index binds %u -> %u; texture binds %u -> %u\n",
    successful, pass.indexCalls, oldTextureCalls, pass.textureCalls);
  {
    // Resident draws bind group 0 and the u32 index buffer once, address indices
    // in 4-byte units, and switching back to frame geometry restores both.
    wgpu::RenderPassEncoder rp;
    gx::RenderState rs{};
    auto make = [](uint8_t resident, uint32_t indexOffset) {
      gx::DrawData d{};
      d.pipeline = 1; d.resident = resident; d.indexCount = 6; d.instanceCount = 1;
      d.idxRange = {indexOffset, 24}; d.uniformRange = {256, 256};
      return d;
    };
    gx::render(make(1, 400), rp, rs);
    gx::render(make(1, 800), rp, rs);
    assert(rp.group0Calls == 1 && rp.group0 == 31 && rp.indexCalls == 1 && rp.residentIndex);
    assert(rp.draws.size() == 2 && rp.draws[0].indexByteOffset == 400 && rp.draws[1].indexByteOffset == 800);
    gx::render(make(2, 800), rp, rs); // resident arrays: the other group-0 bind group
    assert(rp.group0Calls == 2 && rp.group0 == 32 && rp.indexCalls == 2);
    gx::render(make(0, 64), rp, rs); // frame geometry again
    assert(rp.group0Calls == 3 && rp.group0 == gfx::g_staticBindGroup);
    assert(rp.indexCalls == 3 && !rp.residentIndex && rp.draws.back().indexByteOffset == 64);
    std::puts("resident draws verified");
  }
}
