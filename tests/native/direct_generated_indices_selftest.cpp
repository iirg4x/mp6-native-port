#include <algorithm>
#include <array>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <vector>

#include <dolphin/gx/GXEnum.h>
#include <dolphin/gx/GXCommandList.h>

template <class T>
struct ArrayRef {
  const T* data;
  std::size_t size;
};

struct TestLog {
  template <class... Args>
  void warn(Args&&...) {}
  template <class... Args>
  [[noreturn]] void fatal(Args&&...) {
    throw std::runtime_error("renderer fatal");
  }
} Log;

#define ZoneScoped
#define ZoneScopedN(name)
#define LIKELY
#define UNLIKELY
#define AURORA_ALIGN(value, alignment) (((value) + (alignment)-1) & ~((alignment)-1))
#ifdef MP6_RENDERER_RELEASE
#define NDEBUG
#endif
#include "checks.inc"
#ifdef MP6_RENDERER_RELEASE
#undef NDEBUG
#endif
#include "buffer.inc"

namespace gfx {
struct Range {
  u32 offset = 0;
  u32 size = 0;
};
struct IndexReservation {
  Range range;
  u8* data = nullptr;
};
static size_t IndexBufferSize = 1048576;
static constexpr size_t StorageBufferSize = 1048576;
static constexpr struct { size_t minStorageBufferOffsetAlignment = 256; } g_cachedLimits;
static bool g_retainRecording = false;
#include "frame_stream.inc"

struct FramePacket {
  FrameStream indices;
  FrameStream storage;
};
static FramePacket frame;
static ByteBuffer verts;
static bool recording = true;
static unsigned copiedIndexUploads = 0;

static FramePacket& current_frame_packet() { return frame; }
static bool check_recording(const char*) { return recording; }
// Retained replay's note of an array upload is not under test here.
static void retained_note_storage(const u8*, size_t, const Range&) {}

#include "reserve.inc"

static Range push_verts(const u8* data, std::size_t length, std::size_t alignment) {
  const auto begin = verts.size();
  const auto aligned = alignment == 0 ? begin : AURORA_ALIGN(begin, alignment);
  if (aligned > begin) verts.append_zeroes(aligned - begin);
  const auto offset = verts.size();
  verts.append(data, length);
  return {static_cast<u32>(offset), static_cast<u32>(length)};
}
using PipelineRef = int;
static u32 frame_vertex_end() { return static_cast<u32>(verts.size()); }
static u32 frame_index_end() { return static_cast<u32>(frame_stream_size(frame.indices)); }
static u8* frame_uniform_data(u32) { return nullptr; }
} // namespace gfx

static std::vector<u16> commands;
static std::vector<u16> scratchOracle;

struct GXBindGroups { u32 textureBindGroup = 0; };
#include "gx_index_draw_stubs.h"
struct DrawData {
  int pipeline = 0;
  gfx::Range vertRange;
  gfx::Range idxRange;
  gfx::Range uniformRange;
  u32 vtxCount = 0;
  u32 indexCount = 0;
  u32 instanceCount = 1;
  CertifiedPositionBounds positionBounds;
  u32 clipMatrixOffset = 0;
  bool clipRejected = false;
  GXBindGroups bindGroups;
  u32 dstAlpha = 0;
  GXVtxFmt vtxFmt = GX_MAX_VTXFMT;
  bool mergeable = false;
  u8 resident = 0;
  u8 depthWrite = 1, depthTest = 1;
  WaterOrder waterOrder = WaterOrder::Fixed;
};

struct State {
  GXProjectionType projType = GX_PERSPECTIVE;
  CertifiedPositionBounds positionBounds;
  bool stateDirty = true;
  GXVtxFmt lastVtxFmt = GX_MAX_VTXFMT;
  u32 lastVtxSize = 0;
  u32 dstAlpha = 0;
  GXAttrType vtxDesc[GX_VA_TEX7 + 1]{};
  struct {
    gfx::Range cachedRange;
    const void* data = nullptr;
    std::size_t size = 0;
    const void* source() const { return data; }
  } arrays[GX_VA_TEX7 + 1]{};
} g_gxState;

static std::vector<DrawData> drawCommands;

namespace gfx {
static int g_mergedDrawCallCount = 0;
template <class T>
static T* get_last_draw_command() {
  return drawCommands.empty() ? nullptr : reinterpret_cast<T*>(&drawCommands.back());
}
static void push_draw_command(DrawData data) { drawCommands.push_back(data); }
static int find_gx_pipeline(...) { return 1; }
} // namespace gfx

struct BindGroupRanges {
  gfx::Range vaRanges[GX_VA_TEX7 - GX_VA_POS + 1];
};
// Resident (GX2_DRAW_RESIDENT) geometry is outside this fixture.
static const gfx::Range* sResidentArrayRanges = nullptr;
static bool sResidentDraw = false, sResidentFullDraw = false;
static void populate_pipeline_config(PipelineConfig&, GXPrimitive, GXVtxFmt) {}
// Pipeline preparation is outside this index-reservation fixture. The
// dedicated config-reuse fixture exercises the actual memo helper separately.
static const PipelineConfig& get_pipeline_config(GXPrimitive prim, GXVtxFmt fmt) {
  static PipelineConfig config;
  populate_pipeline_config(config, prim, fmt);
  return config;
}
static int find_draw_pipeline(const PipelineConfig&, ShaderInfo&, bool& uber, bool opaque) {
  assert(!opaque);
  uber = false;
  return gfx::find_gx_pipeline();
}
static void resolve_sampled_textures(const ShaderInfo&) {}
static GXBindGroups build_bind_groups(const ShaderInfo&) { return {}; }
static gfx::Range build_uniform(const ShaderInfo&, u32, const BindGroupRanges&) {
  g_gxState.stateDirty = false;
  return {};
}
// The ubershader path (a pipeline still building) is outside this fixture.
static gfx::Range build_uber_uniform(const ShaderConfig&, const ShaderInfo& info, u32 offset,
                                     const BindGroupRanges& ranges) {
  return build_uniform(info, offset, ranges);
}
static void note_efb_depth_write() {}
static void mark_pipeline_state_dirty() { g_gxState.stateDirty = true; }
// Motion vectors (temporal upscalers) are outside this fixture.
namespace motion {
static void note_draw_vertices(const u8*, u32) {}
static void note_pos_array(const void*, const void*, u32, const gfx::Range&, bool) {}
static void note_resident_pos(u32) {}
} // namespace motion
static u32 calculate_last_vtx_size(GXVtxFmt fmt) {
  g_gxState.lastVtxFmt = fmt;
  return g_gxState.lastVtxSize = fmt == GX_VTXFMT0 ? 4 : 8;
}
[[noreturn]] static void handle_draw_overrun(std::uint64_t, const u8*, const u32&, u32) {
  throw std::runtime_error("overrun");
}

#include "indices.inc"
#include "array_uploads.inc"
// Retained replay's ubershader guard is not under test here.
static void note_uber_draw() {}
#include "draws.inc"

static std::vector<u16> legacy_indices(GXPrimitive prim, u16 vtxStart, u16 vtxCount) {
  const u32 count = drawable_vertex_count(prim, vtxCount);
  std::vector<u16> out;
  auto tri = [&](u32 a, u32 b, u32 c) {
    out.push_back(static_cast<u16>(vtxStart + a));
    out.push_back(static_cast<u16>(vtxStart + b));
    out.push_back(static_cast<u16>(vtxStart + c));
  };
  if (count == 0) return out;
  if (prim == GX_LINES || prim == GX_LINESTRIP || prim == GX_POINTS) {
    return {0, 1, 3, 3, 2, 0};
  }
  if (prim == GX_QUADS) {
    for (u32 v = 0; v + 3 < count; v += 4) {
      tri(v, v + 1, v + 2);
      tri(v + 2, v + 3, v);
    }
    if (count % 4 == 3) {
      const u32 v = count - 3;
      tri(v, v + 1, v + 2);
    }
  } else if (prim == GX_TRIANGLES) {
    for (u32 v = 0; v < count; ++v) out.push_back(static_cast<u16>(vtxStart + v));
  } else if (prim == GX_TRIANGLEFAN) {
    for (u32 v = 2; v < count; ++v) tri(0, v - 1, v);
  } else {
    for (u32 v = 2; v < count; ++v) {
      if (v & 1) tri(v - 1, v - 2, v);
      else tri(v - 2, v - 1, v);
    }
  }
  return out;
}

static void reset() {
  drawCommands.clear();
  gfx::frame.indices = {};
  gfx::frame.storage = {};
  gfx::IndexBufferSize = 1048576;
  gfx::verts.clear();
  gfx::recording = true;
  gfx::copiedIndexUploads = 0;
  gfx::g_mergedDrawCallCount = 0;
  g_gxState = State{};
  next_array_upload_epoch();
}

static std::array<GXPrimitive, 7> primitives() {
  return {GX_QUADS, GX_TRIANGLES, GX_TRIANGLEFAN, GX_TRIANGLESTRIP,
          GX_LINES, GX_LINESTRIP, GX_POINTS};
}

static void topology_matches_legacy() {
  for (const auto prim : primitives()) {
    for (u32 count = 0; count <= 512; ++count) {
      for (const u32 start : {u32{0}, u32{65535} - count}) {
        const auto expected = legacy_indices(prim, static_cast<u16>(start), static_cast<u16>(count));
        std::vector<u16> storage(expected.size() + 4, 0xdead);
        const auto got = write_idx_buffer(storage.data() + 2, prim, static_cast<u16>(start), static_cast<u16>(count));
        assert(got == expected.size());
        assert(index_count(prim, static_cast<u16>(count)) == expected.size());
        assert(std::equal(expected.begin(), expected.end(), storage.begin() + 2));
        assert(storage[0] == 0xdead && storage[1] == 0xdead);
        assert(storage[expected.size() + 2] == 0xdead && storage[expected.size() + 3] == 0xdead);
      }
    }
    for (u32 count = 65520; count <= 65535; ++count) {
      const auto expected = legacy_indices(prim, 0, static_cast<u16>(count));
      std::vector<u16> storage(expected.size() + 4, 0xbeef);
      const auto got = write_idx_buffer(storage.data() + 2, prim, 0, static_cast<u16>(count));
      assert(got == expected.size());
      assert(std::equal(expected.begin(), expected.end(), storage.begin() + 2));
      assert(storage[0] == 0xbeef && storage[1] == 0xbeef);
      assert(storage[expected.size() + 2] == 0xbeef && storage[expected.size() + 3] == 0xbeef);
    }
  }
}

static void reservation_guards() {
  reset();
  auto& indices = gfx::frame.indices;
  auto& prefix = indices.prefix;
  const u8 prefixBytes[] = {0x11, 0x22, 0x33};
  prefix.append(prefixBytes, sizeof(prefixBytes));
  const auto reserved = gfx::reserve_indices(17 * sizeof(u16), 4);
  assert(reserved.range.offset == 4);
  assert(reserved.range.size == 34);
  assert(gfx::frame_stream_size(indices) == 38 && indices.tail.empty());
  assert(prefix.data()[3] == 0);
  std::memset(reserved.data, 0xa5, reserved.range.size);
  assert(std::equal(std::begin(prefixBytes), std::end(prefixBytes), prefix.data()));
  for (u32 i = reserved.range.offset; i < reserved.range.offset + reserved.range.size; ++i) {
    assert(prefix.data()[i] == 0xa5);
  }

  const auto before = gfx::frame_stream_size(indices);
  bool oversized = false;
  try {
    gfx::reserve_indices(UINT32_MAX, 4);
  } catch (const std::runtime_error&) {
    oversized = true;
  }
  assert(oversized && gfx::frame_stream_size(indices) == before && indices.tail.empty());
  gfx::recording = false;
  const auto rejected = gfx::reserve_indices(64, 4);
  assert(rejected.data == nullptr && rejected.range.size == 0);
  assert(gfx::frame_stream_size(indices) == before);

  // Lift Leapers can cross the mapped region while extending a merged draw.
  reset();
  constexpr size_t used = 1045772, requested = 3600;
  std::vector<u8> staging(1048576, 0xcd);
  prefix = ByteBuffer(staging.data(), staging.size());
  const auto mapped = gfx::reserve_indices(used, 4);
  assert(mapped.data == staging.data());
  for (size_t i = 0; i < used; ++i) mapped.data[i] = static_cast<u8>(i);
  const auto tail = gfx::reserve_indices(requested, 0);
  assert(tail.range.offset == used && tail.range.size == requested);
  assert(gfx::frame_stream_size(indices) == used + requested);
  assert(prefix.data() == staging.data() && prefix.size() == used);
  assert(tail.data == indices.tail.data() && indices.tail.size() == requested);
  std::memset(tail.data, 0xa5, requested);
  for (size_t i = 0; i < used; ++i) assert(staging[i] == static_cast<u8>(i));
  assert(staging[used] == 0xcd && staging.back() == 0xcd);
}

static std::vector<u8> raw(70000 * 8, 0x46);
static void draw(GXPrimitive prim, u16 count, GXVtxFmt fmt = GX_VTXFMT0) {
  u32 pos = 0;
  draw_prim(prim, fmt, count, raw.data(), pos, static_cast<u32>(raw.size()));
  assert(pos == count * (fmt == GX_VTXFMT0 ? 4u : 8u));
}

static void indexed_vertex_arrays_keep_each_byte_snapshot() {
  reset();
  u8 array[] = {0x11, 0x22, 0x33, 0x44};
  auto& position = g_gxState.arrays[GX_VA_POS];
  auto& normal = g_gxState.arrays[GX_VA_NRM];
  for (auto attr : {GX_VA_POS, GX_VA_NRM}) {
    g_gxState.vtxDesc[attr] = GX_INDEX8;
    g_gxState.arrays[attr].data = array;
    g_gxState.arrays[attr].size = sizeof(array);
  }

  draw(GX_TRIANGLES, 3);
  const auto first = position.cachedRange;
  auto& storage = gfx::frame.storage.prefix;
  assert(first.size == sizeof(array) && storage.size() == sizeof(array));
  assert(normal.cachedRange.offset == first.offset && normal.cachedRange.size == first.size);
  assert(std::memcmp(storage.data() + first.offset, array, sizeof(array)) == 0);

  array[1] = 0x55;
  invalidate_vertex_cache();
  assert(!position.cachedRange.size && !normal.cachedRange.size && g_gxState.stateDirty);
  draw(GX_TRIANGLES, 3);
  const auto second = position.cachedRange;
  assert(drawCommands.size() == 2);
  assert(second.offset == gfx::g_cachedLimits.minStorageBufferOffsetAlignment && second.size == first.size);
  assert(normal.cachedRange.offset == second.offset && normal.cachedRange.size == second.size);
  assert(storage.size() == second.offset + sizeof(array));
  assert(storage.data()[first.offset + 1] == 0x22);
  assert(std::memcmp(storage.data() + second.offset, array, sizeof(array)) == 0);
}

static void direct_merge_and_growth() {
  reset();
  const auto& indices = gfx::frame.indices;
  auto& indexPrefix = gfx::frame.indices.prefix;
  draw(GX_TRIANGLES, 6);
  draw(GX_QUADS, 4);
  draw(GX_TRIANGLESTRIP, 5);
  assert(drawCommands.size() == 1);
  assert(drawCommands[0].vtxCount == 15 && drawCommands[0].indexCount == 21);
  const auto first = legacy_indices(GX_TRIANGLES, 0, 6);
  const auto second = legacy_indices(GX_QUADS, 6, 4);
  const auto third = legacy_indices(GX_TRIANGLESTRIP, 10, 5);
  std::vector<u16> expected = first;
  expected.insert(expected.end(), second.begin(), second.end());
  expected.insert(expected.end(), third.begin(), third.end());
  assert(drawCommands[0].idxRange.offset == 0);
  assert(drawCommands[0].idxRange.size == expected.size() * sizeof(u16));
  assert(gfx::copiedIndexUploads == 0);
  assert(indexPrefix.size() == expected.size() * sizeof(u16) && indices.tail.empty());
  assert(std::memcmp(indexPrefix.data(), expected.data(), indexPrefix.size()) == 0);

  reset();
  const u8 prefix[] = {0x99};
  indexPrefix.append(prefix, sizeof(prefix));
  draw(GX_TRIANGLESTRIP, 65535);
  assert(gfx::copiedIndexUploads == 0);
  assert(indexPrefix.data()[0] == prefix[0]);
  assert(drawCommands[0].idxRange.offset == 4);
  const auto expectedCount = legacy_indices(GX_TRIANGLESTRIP, 0, 65535).size();
  assert(drawCommands[0].idxRange.size == expectedCount * sizeof(u16));
  assert(indexPrefix.size() == 4 + expectedCount * sizeof(u16) && indices.tail.empty());

  const u16 external[] = {7, 8, 9};
  const auto range = gfx::push_indices(reinterpret_cast<const u8*>(external), sizeof(external), 4);
  assert(range.size == sizeof(external) && gfx::copiedIndexUploads == 1);
  assert(std::memcmp(indexPrefix.data() + range.offset, external, sizeof(external)) == 0);
}

static void merged_draw_crosses_mapped_indices() {
  reset();
  alignas(u16) std::array<u8, 16> mapped;
  mapped.fill(0xcd);
  auto& indices = gfx::frame.indices;
  gfx::IndexBufferSize = mapped.size();
  indices.prefix = ByteBuffer(mapped.data(), mapped.size());

  draw(GX_TRIANGLESTRIP, 4);
  assert(indices.prefix.data() == mapped.data());
  const auto first = legacy_indices(GX_TRIANGLESTRIP, 0, 4);
  assert(indices.prefix.size() == first.size() * sizeof(u16));

  draw(GX_QUADS, 4);
  const auto second = legacy_indices(GX_QUADS, 4, 4);
  const auto count = first.size() + second.size();
  const auto bytes = count * sizeof(u16);
  assert(drawCommands.size() == 1 && gfx::g_mergedDrawCallCount == 1);
  assert(drawCommands[0].vtxCount == 8 && drawCommands[0].indexCount == count);
  assert(drawCommands[0].idxRange.offset == 0 && drawCommands[0].idxRange.size == bytes);
  assert(gfx::frame_stream_size(indices) == bytes && gfx::copiedIndexUploads == 0);
  assert(indices.prefix.data() == mapped.data());
  assert(indices.tail.size() == second.size() * sizeof(u16));
  assert(std::memcmp(indices.tail.data(), second.data(), indices.tail.size()) == 0);
  assert(std::memcmp(mapped.data(), first.data(), first.size() * sizeof(u16)) == 0);
  assert(std::all_of(mapped.begin() + first.size() * sizeof(u16), mapped.end(),
                     [](u8 byte) { return byte == 0xcd; }));

  const u16 external[] = {7, 8, 9};
  const auto range = gfx::push_indices(reinterpret_cast<const u8*>(external), sizeof(external), 4);
  assert(range.offset == bytes && range.size == sizeof(external) && gfx::copiedIndexUploads == 1);
  assert(std::memcmp(indices.tail.data() + range.offset - indices.prefix.size(),
                     external, sizeof(external)) == 0);
}

int main() {
  topology_matches_legacy();
  reservation_guards();
  indexed_vertex_arrays_keep_each_byte_snapshot();
  direct_merge_and_growth();
  merged_draw_crosses_mapped_indices();
  std::puts("PASS: direct generated GX indices");
}
