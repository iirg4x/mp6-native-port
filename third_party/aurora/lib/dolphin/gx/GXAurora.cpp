#include "dolphin/gx/GXAurora.h"

#include <algorithm>
#include <cstdlib>
#include <limits>

#include "__gx.h"
#include "gx.hpp"
#include "../../window.hpp"

#include "../../gfx/common.hpp"
#include "../../gx/fifo.hpp"
#ifdef _WIN32
#include "../../gx/foreground_scope.hpp"
#endif
#include "../../gx/material.hpp"
#include "../../gx/resident.hpp"
#include "../../webgpu/gpu.hpp"
#include "../vi/vi_internal.hpp"

static void GXWriteString(const char* label) {
  auto length = strlen(label);

  if (length > std::numeric_limits<u16>::max()) {
    Log.warn("Debug marker size over u16 max, truncating");
    length = std::numeric_limits<u16>::max();
  }

  GX_WRITE_U16(length);
  GX_WRITE_DATA(label, length);
}

void GXPushDebugGroup(const char* label) {
  GX_WRITE_AURORA(GX_AURORA_DEBUG_GROUP_PUSH);
  GXWriteString(label);
}

void GXPopDebugGroup() { GX_WRITE_AURORA(GX_AURORA_DEBUG_GROUP_POP); }

void GXInsertDebugMarker(const char* label) {
  GX_WRITE_AURORA(GX_AURORA_DEBUG_MARKER_INSERT);
  GXWriteString(label);
}

void AuroraSetViewportPolicy(AuroraViewportPolicy policy) {
  g_gxState.viewportPolicy = policy;
  aurora::window::set_frame_buffer_aspect_fit(policy == AURORA_VIEWPORT_FIT);
}

void AuroraGetRenderSize(u32* width, u32* height) {
  const auto windowSize = aurora::window::get_window_size();
  if (width != nullptr) {
    *width = windowSize.fb_width;
  }
  if (height != nullptr) {
    *height = windowSize.fb_height;
  }
}

void GXSetViewportRender(f32 left, f32 top, f32 wd, f32 ht, f32 nearz, f32 farz) {
  GX_WRITE_AURORA(GX_AURORA_LOAD_VIEWPORT_RENDER);
  GX_WRITE_F32(left);
  GX_WRITE_F32(top);
  GX_WRITE_F32(wd);
  GX_WRITE_F32(ht);
  GX_WRITE_F32(nearz);
  GX_WRITE_F32(farz);
}

void GXSetScissorRender(u32 left, u32 top, u32 wd, u32 ht) {
  GX_WRITE_AURORA(GX_AURORA_LOAD_SCISSOR_RENDER);
  GX_WRITE_U32(left);
  GX_WRITE_U32(top);
  GX_WRITE_U32(wd);
  GX_WRITE_U32(ht);
}

void GX2SetEfbCoverageViewport(f32 offsetX, f32 offsetY) {
  // The decoder places the viewport from the camera's GX writes as it has
  // decoded them: the XF viewport roundtrip can change its origin and depth
  // bounds enough to fail an exact depth comparison.
  GX_WRITE_AURORA(GX2_SET_EFB_COVERAGE_VIEWPORT);
  GX_WRITE_F32(offsetX);
  GX_WRITE_F32(offsetY);
}

extern "C" int GX2EfbCoverageViewportSizeOf(f32 logicalWidth, f32 logicalHeight, f32 size[2]) {
  if (!(logicalWidth > 0.f && logicalHeight > 0.f)) return 0;
  size[0] = logicalWidth;
  size[1] = logicalHeight;
  if (g_gxState.viewportPolicy == AURORA_VIEWPORT_NATIVE) return 1;
  const auto [logicalFbWidth, logicalFbHeight] = aurora::vi::configured_fb_size();
  const auto target = aurora::webgpu::g_frameBuffer.size;
  if (logicalFbWidth == 0 || logicalFbHeight == 0 || target.width == 0 || target.height == 0) return 1;
  size[0] = static_cast<f32>(static_cast<double>(logicalWidth) * target.width / logicalFbWidth);
  size[1] = static_cast<f32>(static_cast<double>(logicalHeight) * target.height / logicalFbHeight);
  return 1;
}

extern "C" int GX2EfbCoverageViewportSize(f32 size[2]) {
  if (!aurora::gfx::is_offscreen()) return 0;
  // GX2SetEfbCoverageViewport has already drained the camera's XF writes.
  const auto viewport = aurora::gx::map_logical_viewport(g_gxState.logicalViewport, true);
  if (!(viewport.width > 0.f && viewport.height > 0.f)) return 0;
  size[0] = viewport.width;
  size[1] = viewport.height;
  return 1;
}

void GXSetProjectionFull(const void* mtx) {
  const f32* values = reinterpret_cast<const f32*>(mtx);
  GX_WRITE_AURORA(GX_AURORA_LOAD_PROJECTION_FULL);
  for (int i = 0; i < 16; ++i) {
    GX_WRITE_F32(values[i]);
  }
}

void GX2SetPolygonOffset(f32 mFrontOffset, f32 mFrontScale, f32 mBackOffset, f32 mBackScale, f32 mClamp) {
  GX_WRITE_AURORA(GX2_SET_POLYGON_OFFSET);
  GX_WRITE_F32(mFrontOffset);
  GX_WRITE_F32(mFrontScale);
  GX_WRITE_F32(mBackOffset);
  GX_WRITE_F32(mBackScale);
  GX_WRITE_F32(mClamp);
}

void GX2SetCoverageBlendAlpha(u32 enabled) {
  GX_WRITE_AURORA(GX2_SET_COVERAGE_BLEND_ALPHA);
  GX_WRITE_U8(enabled != 0);
}

void GX2BeginWater(unsigned profile, const float values[GX2_WATER_FLOATS]) {
  GX_WRITE_AURORA(GX2_BEGIN_WATER);
  GX_WRITE_U8(static_cast<u8>(profile));
  const unsigned count = GX2WaterFloatCount(profile);
  for (unsigned i = 0; i < count; ++i) GX_WRITE_F32(values[i]);
}

void GX2EndWater() {
  GX_WRITE_AURORA(GX2_END_WATER);
}

void GX2SetMaterialOutput(u32 bits) {
  GX_WRITE_AURORA(GX2_SET_MATERIAL_OUTPUT);
  GX_WRITE_U16(static_cast<u16>(bits));
}

u32 GX2ResidentCreate(const void* vertexBytes, u32 vertexSize, const u32* indices, u32 indexCount,
                      const GX2ResidentArray* arrays, u32 arrayCount) {
  return GX2ResidentCreateWithMsaa(vertexBytes, vertexSize, indices, indexCount, arrays, arrayCount, 0, 0, 0);
}

u32 GX2ResidentCreateWithMsaa(const void* vertexBytes, u32 vertexSize, const u32* indices, u32 indexCount,
                              const GX2ResidentArray* arrays, u32 arrayCount, u16 drawIndices, u16 begin, u16 end) {
  std::vector<aurora::gx::resident::ArrayDesc> descs;
  for (u32 i = 0; arrays != nullptr && i < arrayCount; ++i) {
    descs.push_back({arrays[i].attr, arrays[i].data, arrays[i].size});
  }
  return aurora::gx::resident::create(vertexBytes, vertexSize, indices, indexCount, descs.data(),
                                      static_cast<u32>(descs.size()), {drawIndices, begin, end});
}

#ifndef AURORA_PLAYER_BUILD
void GX2ResidentStats(unsigned long long* fromResidentArrays, unsigned long long* withStagedArrays) {
  aurora::gx::resident::draw_stats(*fromResidentArrays, *withStagedArrays);
}
#endif

void GX2ResidentRelease(u32 handle) { aurora::gx::resident::release(handle); }

void GX2ResidentCollect(void) { aurora::gx::resident::collect(); }

static void write_resident_draw(u16 command, u32 handle, u32 vertexStart, u32 cpuOffset, u32 vertexCount,
                                u32 firstIndex, u32 indexCount) {
  // As GXBegin and GXCallDisplayList: vertex format and other state set
  // since the last draw reach the stream only when a draw flushes them.
  if (__gx->dirtyState != 0) {
    __GXSetDirtyState();
  }
  if (*reinterpret_cast<u32*>(&__gx->vNum) != 0) {
    __GXSendFlushPrim();
  }
  GX_WRITE_AURORA(command);
  GX_WRITE_U32(handle);
  GX_WRITE_U32(vertexStart);
  GX_WRITE_U32(cpuOffset);
  GX_WRITE_U32(vertexCount);
  GX_WRITE_U32(firstIndex);
  GX_WRITE_U32(indexCount);
#ifdef _WIN32
  aurora::gx::fifo::foregroundScope.note_draw(indexCount != 0, __gx->inDispList != 0);
#endif
}

void GX2DrawResident(u32 handle, u32 vertexStart, u32 cpuOffset, u32 vertexCount, u32 firstIndex,
                     u32 indexCount) {
  write_resident_draw(GX2_DRAW_RESIDENT, handle, vertexStart, cpuOffset, vertexCount, firstIndex, indexCount);
}

#ifdef _WIN32
void GX2DrawResidentSamples(u32 handle, u32 vertexStart, u32 cpuOffset, u32 vertexCount, u32 firstIndex,
                            u32 indexCount) {
  write_resident_draw(GX2_DRAW_RESIDENT_SAMPLES, handle, vertexStart, cpuOffset, vertexCount, firstIndex, indexCount);
}

void GX2DrawResidentRanges(u32 handle, u32 vertexStart, u32 cpuOffset, u32 vertexCount, u32 firstIndex,
                           u32 indexCount) {
  write_resident_draw(GX2_DRAW_RESIDENT_RANGES, handle, vertexStart, cpuOffset, vertexCount, firstIndex, indexCount);
}
#endif

#ifndef AURORA_PLAYER_BUILD
int GX2DrawTagsEnabled(void) {
  static const int on = [] {
    // MP6_GPU_DRAW_TAGS=0 keeps the times but leaves the tags out (they keep
    // draws of different owners apart, which merging would otherwise join).
    const char* env = std::getenv("MP6_GPU_DRAW_TIMES");
    const char* tags = std::getenv("MP6_GPU_DRAW_TAGS");
    return env != nullptr && env[0] == '1' && !(tags != nullptr && tags[0] == '0') ? 1 : 0;
  }();
  return on;
}

void GX2SetDrawTag(u32 tag) {
  static u32 last = 0;
  if (!GX2DrawTagsEnabled() || __gx->inDispList || tag == last) return;
  // A pending immediate-mode primitive is written when the next command
  // flushes it: flush it first so the tag lands after it, not before.
  if (*reinterpret_cast<u32*>(&__gx->vNum) != 0) {
    __GXSendFlushPrim();
  }
  last = tag;
  GX_WRITE_AURORA(GX2_SET_DRAW_TAG);
  GX_WRITE_U32(tag);
}
#endif

void GX2MaterialBegin(void) { aurora::gx::material::capture_begin(); }

u32 GX2MaterialEnd(void) {
  if (!aurora::gx::material::capturing()) return 0;
  // The block's deferred state (GENMODE and the vertex format) is written
  // now, inside the capture, rather than at the draw that follows.
  if (__gx->dirtyState != 0) {
    __GXSetDirtyState();
  }
  const u32 handle = aurora::gx::material::capture_end();
  if (handle != 0) {
    GX_WRITE_AURORA(GX2_SET_MATERIAL);
    GX_WRITE_U32(handle);
  }
  return handle;
}

int GX2MaterialDepthRegs(u32 handle, u32 out[4]) {
  const auto* rec = aurora::gx::material::find(handle);
  if (rec == nullptr) return 0;
  out[0] = rec->zmode;
  out[1] = rec->zmask;
  out[2] = rec->cmode0;
  out[3] = rec->cmask;
  return 1;
}

#ifndef AURORA_PLAYER_BUILD
void GX2MaterialStats(unsigned long long out[5]) {
  const auto s = aurora::gx::material::stats();
  out[0] = s.records;
  out[1] = s.captures;
  out[2] = s.entries;
  out[3] = s.writes;
  out[4] = s.overflow;
}
#endif

void GX2CertifyPositionBounds(const f32 minimum[3], const f32 maximum[3], u32 vertexCount) {
  GX_WRITE_AURORA(GX2_CERTIFY_POSITION_BOUNDS);
  GX_WRITE_U32(vertexCount);
  for (int axis = 0; axis < 3; ++axis) GX_WRITE_F32(minimum[axis]);
  for (int axis = 0; axis < 3; ++axis) GX_WRITE_F32(maximum[axis]);
}

void GX2SetForegroundCapture(u32 id) {
#ifdef _WIN32
  aurora::gx::fifo::foregroundScope.set_active(id != 0);
#endif
  GX_WRITE_AURORA(GX2_SET_FOREGROUND_CAPTURE);
  GX_WRITE_U32(id);
  aurora::gx::fifo::note_read();
}

#ifdef _WIN32
int GX2EndForegroundCapture(void) {
  const bool drew = aurora::gx::fifo::foregroundScope.submitted();
  GX2SetForegroundCapture(0);
  return drew;
}
#endif

void GX2MarkForegroundCapture(u32 id) {
  GX_WRITE_AURORA(GX2_MARK_FOREGROUND_CAPTURE);
  GX_WRITE_U32(id);
  GX_WRITE_U8(0);
  aurora::gx::fifo::note_read();
}

void GX2FinishForegroundCapture(u32 id) {
  GX_WRITE_AURORA(GX2_MARK_FOREGROUND_CAPTURE);
  GX_WRITE_U32(id);
  GX_WRITE_U8(1);
  aurora::gx::fifo::note_read();
}

void GX2ReplayForegroundCapture(u32 id) {
  GX_WRITE_AURORA(GX2_REPLAY_FOREGROUND_CAPTURE);
  GX_WRITE_U32(id);
  aurora::gx::fifo::note_read();
}

void GXCreateFrameBuffer(u32 width, u32 height) {
  GX_WRITE_AURORA(GX_AURORA_BEGIN_OFFSCREEN);
  GX_WRITE_U32(width);
  GX_WRITE_U32(height);
  aurora::gx::fifo::note_read();
}

void GXRestoreFrameBuffer() {
  GX_WRITE_AURORA(GX_AURORA_END_OFFSCREEN);
  aurora::gx::fifo::note_read(); // what was drawn into the target is read later
}

void GXSetTexCopyMipGen(u32 enable) {
  GX_WRITE_AURORA(GX_AURORA_SET_COPY_MIP_GEN);
  GX_WRITE_U8(enable != 0);
}

void GXSetTexCopyFilter(u32 mipGen, u32 softenTexels) {
  GX_WRITE_AURORA(GX_AURORA_SET_COPY_MIP_GEN);
  GX_WRITE_U8((mipGen != 0 ? 1u : 0u) | (std::min<u32>(softenTexels, 127u) << 1));
}

void GXDestroyFrameBufferCache() {
  GX_WRITE_AURORA(GX_AURORA_DESTROY_FRAMEBUFFER_CACHE);
}
