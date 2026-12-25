#include <algorithm>
#include <array>
#include <cassert>
#include <cstdint>
#include <vector>

using u32 = uint32_t;
struct Range {
  u32 offset = 0, size = 0;
  bool operator==(const Range&) const = default;
};
struct DrawData {
  int tag;
  Range vertRange, idxRange, uniformRange;
  u32 vtxCount = 0, indexCount = 0;
};
struct { bool colorUpdate = true, depthCompare = true, depthUpdate = false; } g_gxState;

namespace gfx {
struct Viewport {
  float left, top;
  bool operator==(const Viewport&) const = default;
};
struct ClipRect {
  int x, y, width, height;
  bool operator==(const ClipRect&) const = default;
};
struct Submitted { DrawData draw; Viewport viewport; ClipRect scissor; };

uint64_t frame = 1;
bool offscreen = false;
Viewport viewport{1, 2};
ClipRect scissor{3, 4, 20, 30};
std::vector<Submitted> submits;

uint64_t recording_frame_id() { return frame; }
bool is_offscreen() { return offscreen; }
u32 get_sample_count() { return 1; }
Viewport current_viewport() { return viewport; }
ClipRect current_scissor() { return scissor; }
void set_viewport(Viewport p) { viewport = p; }
void set_scissor(ClipRect r) { scissor = r; }
void retained_note_external_state() {}
void push_draw_command(DrawData draw) { submits.push_back({draw, viewport, scissor}); }
}

#include "foreground_order_subject.inc"

int main() {
  sForeground.set_scope(1);
  assert(sForeground.needs_draw());
  DrawData early{10, {32, 60}, {4, 12}, {100, 48}, 4, 6};
  auto coverage = early;
  coverage.uniformRange.offset = 160;
  sForeground.append(coverage, early.uniformRange.offset, 1);
  assert(!sForeground.can_extend(coverage));
  assert(sForeground.can_extend(early));
  early.vertRange.size = 120;
  early.idxRange.size = 24;
  early.vtxCount = 8;
  early.indexCount = 12;
  sForeground.extend(early);
  sForeground.set_scope(0);
  assert(!sForeground.can_extend(early));

  g_gxState.depthUpdate = true;
  assert(sForeground.needs_draw());
  gfx::scissor = {10, 8, 30, 20};
  sForeground.append({20}, 200, 1); // Later opaque eraser while tracking.

  sForeground.set_scope(2);
  g_gxState.depthUpdate = false;
  assert(sForeground.needs_draw());
  gfx::viewport = {20, 30};
  gfx::scissor = {12, 9, 16, 8};
  sForeground.append({30}, 300, 4); // Late additive with 4x sample 0 alignment.
  sForeground.set_scope(0);

  g_gxState.depthUpdate = true;
  assert(sForeground.needs_draw());
  sForeground.append({40}, 400, 1); // Trailing eraser before composite.
  sForeground.boundary(3, true);
  assert(!sForeground.needs_draw());

  sForeground.replay(1); // Outside a coverage pass.
  assert(gfx::submits.empty());
  gfx::offscreen = true;
  gfx::viewport = {0, 0};
  gfx::scissor = {0, 0, 160, 120};
  sForeground.replay(1);
  sForeground.replay(2);
  sForeground.replay(3);
  sForeground.replay(2); // Consumed captures must not be applied again.
  assert(gfx::submits.size() == 4);
  const std::array expected{10, 20, 30, 40};
  for (size_t i = 0; i < expected.size(); ++i) assert(gfx::submits[i].draw.tag == expected[i]);
  const auto& merged = gfx::submits.front().draw;
  assert(merged.vertRange == early.vertRange && merged.idxRange == early.idxRange);
  assert(merged.vtxCount == 8 && merged.indexCount == 12);
  assert(merged.uniformRange == coverage.uniformRange);
  assert((gfx::submits[1].scissor == gfx::ClipRect{10, 8, 30, 20}));
  assert((gfx::submits[2].scissor == gfx::ClipRect{12, 9, 16, 8}));
  assert((gfx::submits[2].viewport == gfx::Viewport{20.125f, 30.375f}));
  assert((gfx::viewport == gfx::Viewport{0, 0}));
  assert((gfx::scissor == gfx::ClipRect{0, 0, 160, 120}));

  ++gfx::frame;
  sForeground.replay(1);
  assert(gfx::submits.size() == 4);
  assert(sForeground.spans.empty() && sForeground.draws.empty());
}
