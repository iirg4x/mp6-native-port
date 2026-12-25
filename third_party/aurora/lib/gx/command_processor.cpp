#include "command_processor.hpp"
#include "fifo.hpp"

#include "../gfx/common.hpp"
#include "../gfx/depth_peek.hpp"
#include "../gfx/pipeline_cache.hpp"
#include "../gfx/upscale.hpp"
#include "dolphin/gx/GXAurora.h"
#include "gx.hpp"
#include "gx_fmt.hpp"
#include "material.hpp"
#include "motion.hpp"
#include "pipeline.hpp"
#include "resident.hpp"
#include "ubershader.hpp"
#include "shader_info.hpp"
#include "../internal.hpp"

#include <absl/container/flat_hash_map.h>
#include <tracy/Tracy.hpp>

#include <algorithm>
#include <cmath>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <optional>

namespace aurora::gfx {
bool gx_position_cull_enabled() noexcept;
bool gx_keep_visible_bounds() noexcept;
bool gx_box_beyond_planes(const gx::CertifiedPositionBounds&, const gx::RejectPlanes&) noexcept;
bool gx_certified_frustum_reject(const gx::CertifiedPositionBounds&, const std::array<float, 28>&, const Viewport&,
                                 const ClipRect&, gx::RejectPlanes*) noexcept;
}

namespace aurora::gx {
void invalidate_vertex_fetch_layout(u32 fmt) noexcept;
}

namespace aurora::gx::fifo {
static Module Log("aurora::gx::fifo");

// Value-only recording-thread memo. No GPU/resource/draw data is retained.
static bool g_pipelineConfigDirty = true;
struct ConfigMemo {
  PipelineConfig value{};
  u32 frame=0, samples=0;
  uint64_t serial=0; // changes whenever value is rebuilt
  GXPrimitive prim{};
  GXVtxFmt fmt{};
  bool valid=false;
  bool motion=false; // [MP6] the pass writes motion vectors (gfx::recording_motion_pass)
  bool material=false; // [MP6] the pass has a material target (gfx::recording_material_pass)
};
static ConfigMemo sConfigMemo;
void invalidate_pipeline_config() noexcept {
  sConfigMemo.valid=false;
  g_pipelineConfigDirty=true;
}
#ifdef MP6_CONFIG_REUSE_DIAGNOSTIC
extern "C" unsigned mp6_diag_board_ticks(void);
static uint64_t sConfigCalls=0, sConfigHits=0;
static void report_config_reuse() {
  std::fprintf(stderr,"[CONFIG-REUSE] calls=%llu hits=%llu mismatch=0\n",
    static_cast<unsigned long long>(sConfigCalls),static_cast<unsigned long long>(sConfigHits));
}
#endif
static const PipelineConfig& get_pipeline_config(GXPrimitive prim, GXVtxFmt fmt) {
  const auto frame=gfx::current_frame();
  const auto samples=gfx::get_sample_count();
  const bool motion=gfx::recording_motion_pass();
  const bool material=gfx::recording_material_pass();
  const bool hit=sConfigMemo.valid && !g_pipelineConfigDirty && frame==sConfigMemo.frame &&
    samples==sConfigMemo.samples && prim==sConfigMemo.prim && fmt==sConfigMemo.fmt && motion==sConfigMemo.motion &&
    material==sConfigMemo.material;
#ifdef MP6_CONFIG_REUSE_DIAGNOSTIC
  static bool registered=false;
  static PipelineConfig fresh;
  if (!registered) { std::atexit(report_config_reuse); registered=true; }
  fresh={};
  populate_pipeline_config(fresh,prim,fmt);
  const auto age=mp6_diag_board_ticks();
  if (age>=1800 && age<=5799) { ++sConfigCalls; if (hit) ++sConfigHits; }
  ASSERT(!hit || std::memcmp(&fresh,&sConfigMemo.value,sizeof(fresh))==0,
        "Pipeline config reuse mismatch");
  sConfigMemo.value=fresh;
#else
  if (hit) return sConfigMemo.value;
  // Restore all defaults, including inactive stages, without rebuilding the
  // large aggregate's identical member initializers on every cache miss.
  static constexpr PipelineConfig defaults{};
  sConfigMemo.value=defaults;
  populate_pipeline_config(sConfigMemo.value,prim,fmt);
#endif
  sConfigMemo.frame=frame; sConfigMemo.samples=samples;
  sConfigMemo.prim=prim; sConfigMemo.fmt=fmt; sConfigMemo.valid=true; sConfigMemo.motion=motion;
  sConfigMemo.material=material;
  ++sConfigMemo.serial;
  g_pipelineConfigDirty=false;
#ifdef MP6_CONFIG_REUSE_DIAGNOSTIC
  return fresh; // The oracle renders only freshly rebuilt data.
#else
  return sConfigMemo.value;
#endif
}



// Pipeline-config inputs also prevent merging the previous recorded draw.
static inline void mark_pipeline_state_dirty() noexcept {
  g_pipelineConfigDirty = true;
  g_gxState.stateDirty = true;
}

// Owned by the FIFO/game thread, independent of worker and GPU completion.
static uint64_t g_efbDepthWriteSerial = 0;
uint64_t efb_depth_write_serial() noexcept { return g_efbDepthWriteSerial; }

static void note_efb_depth_write() {
  if (g_gxState.depthCompare && g_gxState.depthUpdate && !gfx::is_offscreen()) {
    ++g_efbDepthWriteSerial;
  }
}

// [MP6] Retained replay (compat/aurora/windows/0006).
//
// Unlocked FPS presents extra frames by replaying the previous tick's GX
// stream with only its position/normal matrix payloads rewritten. Decoding the
// whole stream again for every such frame is most of a frame's CPU cost, so a
// replay stream is processed once with recording on: gfx keeps the region's
// commands and bytes, and this file records where each matrix lands in the
// uniforms and which stream bytes it came from. A later replay is re-emitted
// from the recording, with only those uniform bytes patched, when it is
// provably what a full decode would produce:
//   - every stream byte outside the direct pos/nrm matrix payloads is equal,
//   - the GX state it starts from is byte-equal (matrices aside: a matrix the
//     region reads before loading it is patched from the live state), and
//   - gfx sees the same frame position, targets, viewport and scissor.
// Anything else decodes in full and records again.
bool g_retainRecording = false;
namespace {
constexpr u32 RetainCarry = UINT32_MAX;     // loaded before the region: use live state
constexpr u32 RetainFixed = UINT32_MAX - 1; // indexed load from memory: unchanged
// [MP6] MP6_CLEAR_FOLD: the geometry of a draw folded into its pass's clear,
// kept by a retained recording so a reuse can prove it again for the matrix
// that stream loads (the matrix payloads are the bytes a reuse may change).
struct FoldGeometry {
  u32 slot = 0;
  u32 source = 0; // RetainState::pos[slot] when recorded
  Mat3x4<float> model{};
  std::array<std::array<float, 3>, 4> pos{};
  Mat4x4<float> clip{}; // the shader's projection: viewport clip, reversed z
  gfx::Viewport viewport{};
  gfx::ClipRect scissor{};
  u32 width = 0, height = 0;
  GXCullMode cull = GX_CULL_NONE;
};

struct RetainPatch {
  u32 uniformOffset;
  u32 source;
  u8 slot;
  bool normal;
  u8 texture = 0; // floats of a texture matrix load (8 or 12), zero for pos/nrm
};

struct RetainState {
  bool valid = false;
  const u8* base = nullptr;
  u32 size = 0;
  std::array<u32, MaxPnMtx> pos{};
  std::array<u32, MaxPnMtx> nrm{};
  std::array<u32, MaxTexMtx> tex{};
  std::array<u8, MaxTexMtx> texLength{};
  std::vector<RetainPatch> patches;
  struct WaterTime {
    u32 offset;
    float seconds;
  };
  std::vector<WaterTime> waterTimes;
  std::vector<FoldGeometry> folds; // [MP6] MP6_CLEAR_FOLD draws of the recording
  std::vector<std::pair<u32, u32>> masked;
  std::vector<u8> stream;
  std::vector<u8> mask; // 0xFF over the matrix payloads, else 0; same size as stream
  std::vector<u8> state;
  std::vector<u32> hooks; // [MP6] hook offsets the recording was made with
  // [MP6] A segment slot's GX state where its decode ended: reuse leaves the
  // state there, as a decode would, for the segment after it.
  std::unique_ptr<GXState> endState;
  uint64_t copyWrites = 0; // g_copyTextureWrites when recorded
  // [MP6] Motion vectors: every draw's motion block and every position-array
  // upload of the recording, replayed on reuse as a decode would (motion.cpp).
  struct MotionBlock {
    u32 block;     // uniform offset of the motion block
    uintptr_t geometry;
    u8 first, count, current;
    u32 source;    // first of `count` entries in motionSources/motionFixed
    Mat4x4<float> plain;
  };
  std::vector<MotionBlock> motionBlocks;
  std::vector<u32> motionSources;           // per matrix: stream offset, RetainCarry or RetainFixed
  std::vector<Mat3x4<float>> motionFixed;   // per matrix: as recorded
  std::vector<motion::ReplayUpload> motionUploads;
  uint64_t depthSerialDelta = 0;
  uint64_t reused = 0, recorded = 0, refused = 0, streamMismatch = 0, stateMismatch = 0, gfxMismatch = 0;
  uint64_t motionMismatch = 0;
};
// [MP6] One recording per slot: the frame thread replays a stream in
// segments between its effect markers, each recorded and reused on its own
// (aurora_gx_replay_segment). Slot 0 is the whole-stream replay.
constexpr size_t RetainSlots = 16;
RetainState sRetainSlots[RetainSlots];
RetainState* sRetainCur = &sRetainSlots[0];

const u8* retain_state_begin() { return reinterpret_cast<const u8*>(&g_gxState.currentPnMtx); }
size_t retain_state_size() {
  return static_cast<size_t>(reinterpret_cast<const u8*>(&g_gxState + 1) - retain_state_begin());
}

void retain_note_xf(u32 addr, const u8* payload, u32 count) {
  if ((*sRetainCur).base == nullptr || payload < (*sRetainCur).base || payload >= (*sRetainCur).base + (*sRetainCur).size) return;
  const auto offset = static_cast<u32>(payload - (*sRetainCur).base);
  if (addr < 0x78 && addr % 12 == 0 && count == 12) {
    (*sRetainCur).pos[addr / 12] = offset;
    (*sRetainCur).masked.emplace_back(offset, count * 4);
  } else if (addr >= 0x400 && addr < 0x45A && (addr - 0x400) % 9 == 0 && count == 9) {
    (*sRetainCur).nrm[(addr - 0x400) / 9] = offset;
    (*sRetainCur).masked.emplace_back(offset, count * 4);
  } else if (addr >= 0x78 && addr < 0xF0 && (addr - 0x78) % 12 == 0 && (count == 8 || count == 12)) {
    // Scrolling and animated textures: the replay rewrites these payloads.
    const u32 slot = (addr - 0x78) / 12;
    (*sRetainCur).tex[slot] = offset;
    (*sRetainCur).texLength[slot] = static_cast<u8>(count);
    (*sRetainCur).masked.emplace_back(offset, count * 4);
  }
}

void retain_note_indexed(u32 addr) {
  if (addr < 0x78) {
    (*sRetainCur).pos[addr / 12] = RetainFixed;
  } else if (addr < 0xF0) {
    (*sRetainCur).tex[(addr - 0x78) / 12] = RetainFixed;
  } else if (addr >= 0x400 && addr < 0x45A) {
    (*sRetainCur).nrm[(addr - 0x400) / 9] = RetainFixed;
  }
}

// A draw on the ubershader cannot be reused: its uniform block has another
// layout, and the draw should move to its own pipeline once that is built.
void note_uber_draw() {
  if (g_retainRecording) gfx::retained_note_external_state();
}

f32 retain_read_f32(const u8* p) {
  u32 v;
  std::memcpy(&v, p, sizeof(v));
  v = bswap(v);
  f32 f;
  std::memcpy(&f, &v, sizeof(f));
  return f;
}

// Writes the matrix exactly as copy_xf_data stores it.
void retain_write_mtx(Mat3x4<float>& mtx, const u8* payload, bool normal) {
  f32* flat = reinterpret_cast<f32*>(&mtx);
  if (normal) {
    for (u32 i = 0; i < 9; ++i) flat[(i / 3) * 4 + i % 3] = retain_read_f32(payload + i * 4);
  } else {
    for (u32 i = 0; i < 12; ++i) flat[i] = retain_read_f32(payload + i * 4);
  }
}
} // namespace

// A retained replay may show another fraction of the same tick. Use the
// captured tick as the origin each time, including for delayed poses.
static float sWaterSeconds = 0.f;

extern "C" void GX2SetWaterReplayPhase(float ticks) {
  sWaterSeconds = ticks * (1.f / 60.f);
}

float water_phase(float seconds, size_t uniformOffset) noexcept {
  if (g_retainRecording) sRetainCur->waterTimes.push_back({static_cast<u32>(uniformOffset), seconds});
  return seconds + sWaterSeconds;
}

void retained_note_matrix(size_t uniformOffset, u32 slot, bool normal) noexcept {
  if (slot >= MaxPnMtx) return;
  const u32 source = normal ? (*sRetainCur).nrm[slot] : (*sRetainCur).pos[slot];
  if (source == RetainFixed) return;
  (*sRetainCur).patches.push_back({static_cast<u32>(uniformOffset), source, static_cast<u8>(slot), normal});
}

// [MP6] MP6_CLEAR_FOLD: a fold of the recording, proved again on reuse.
static void retained_note_fold(const FoldGeometry& g) {
  auto& r = (*sRetainCur);
  FoldGeometry noted = g;
  noted.source = r.pos[g.slot];
  r.folds.push_back(noted);
}

void retained_note_texture_matrix(size_t uniformOffset, u32 slot) noexcept {
  if (slot >= MaxTexMtx) return;
  const u32 source = (*sRetainCur).tex[slot];
  if (source == RetainFixed) return;
  const u8 length = source == RetainCarry ? u8{12} : (*sRetainCur).texLength[slot];
  (*sRetainCur).patches.push_back({static_cast<u32>(uniformOffset), source, static_cast<u8>(slot), false, length});
}

void retained_note_motion_block(size_t blockOffset, uintptr_t geometry, u32 first, u32 count, u32 current,
                                const Mat4x4<float>& plain) noexcept {
  auto& r = (*sRetainCur);
  if (first + count > MaxPnMtx) {
    gfx::retained_note_external_state();
    return;
  }
  r.motionBlocks.push_back({static_cast<u32>(blockOffset), geometry, static_cast<u8>(first), static_cast<u8>(count),
                            static_cast<u8>(current), static_cast<u32>(r.motionSources.size()), plain});
  for (u32 i = 0; i < count; ++i) {
    r.motionSources.push_back(r.pos[first + i]);
    r.motionFixed.push_back(g_gxState.pnMtx[first + i].pos);
  }
}

void retained_note_motion_upload(uintptr_t address, const void* source, u32 size, u32 offset, bool pushed,
                                 u32 prevOffset) noexcept {
  (*sRetainCur).motionUploads.push_back({address, source, size, offset, prevOffset, pushed});
}

// Consume the whole command but submit only complete hardware primitives.
// Quads with three trailing vertices still form one triangle.
static u16 drawable_vertex_count(GXPrimitive prim, u16 count) {
  switch (prim) {
  case GX_QUADS:
    return count - (count % 4 == 3 ? 0 : count % 4);
  case GX_TRIANGLES:
    return count - count % 3;
  case GX_TRIANGLESTRIP:
  case GX_TRIANGLEFAN:
    return count >= 3 ? count : 0;
  case GX_LINES:
    return count - count % 2;
  case GX_LINESTRIP:
    return count >= 2 ? count : 0;
  case GX_POINTS:
    return count;
  default:
    FATAL("unsupported primitive type {}", static_cast<u32>(prim));
  }
}

static u32 index_count(GXPrimitive prim, u16 vtxCount) {
  const u32 count = drawable_vertex_count(prim, vtxCount);
  if (count == 0) return 0;
  if (prim == GX_LINES || prim == GX_LINESTRIP || prim == GX_POINTS) return 6;
  return prim == GX_QUADS ? (count / 4) * 6 + (count % 4 == 3 ? 3 : 0) :
         prim == GX_TRIANGLES ? count : (count - 2) * 3;
}

static u32 write_idx_buffer(u16* out, GXPrimitive prim, u16 vtxStart, u16 vtxCount) {
  const u32 count = drawable_vertex_count(prim, vtxCount);
  if (count == 0) return 0;
  if (prim == GX_LINES || prim == GX_LINESTRIP || prim == GX_POINTS) {
    constexpr std::array<u16, 6> quad{0, 1, 3, 3, 2, 0};
    for (const u16 index : quad) *out++ = index;
    return 6;
  }
  ASSERT(static_cast<u32>(vtxStart) + count <= 0xFFFFu, "triangle batch exceeds u16 vertex range");
  // Common single-primitive draws do not need the loop setup.
  if (count == 3) {
    *out++ = vtxStart;
    *out++ = static_cast<u16>(vtxStart + 1);
    *out++ = static_cast<u16>(vtxStart + 2);
    return 3;
  }
  if (count == 4) {
    const u16 v1 = vtxStart + 1, v2 = vtxStart + 2, v3 = vtxStart + 3;
    const std::array<u16, 6> quad{vtxStart, v1, v2,
        prim == GX_TRIANGLEFAN ? vtxStart : v2,
        prim == GX_TRIANGLESTRIP ? v1 : prim == GX_TRIANGLEFAN ? v2 : v3,
        prim == GX_QUADS ? vtxStart : v3};
    for (const u16 index : quad) *out++ = index;
    return 6;
  }
  const u32 numIndices = index_count(prim, vtxCount);
  const auto triangle = [&](u32 a, u32 b, u32 c) {
    *out++ = static_cast<u16>(vtxStart + a);
    *out++ = static_cast<u16>(vtxStart + b);
    *out++ = static_cast<u16>(vtxStart + c);
  };
  if (prim == GX_QUADS) {
    u32 v = 0;
    for (; v + 3 < count; v += 4) {
      triangle(v, v + 1, v + 2);
      triangle(v + 2, v + 3, v);
    }
    if (v + 2 < count) triangle(v, v + 1, v + 2);
  } else if (prim == GX_TRIANGLES) {
    for (u32 v = 0; v < count; ++v) *out++ = static_cast<u16>(vtxStart + v);
  } else if (prim == GX_TRIANGLEFAN) {
    for (u32 v = 2; v < count; ++v) triangle(0, v - 1, v);
  } else {
    for (u32 v = 2; v < count; ++v) {
      if (v & 1) triangle(v - 1, v - 2, v);
      else triangle(v - 2, v - 1, v);
    }
  }
  return numIndices;
}

// GX FIFO opcodes - use CP_ prefix to avoid clashing with GXCommandList.h macros
static constexpr u8 CP_CMD_NOP = GX_NOP;
static constexpr u8 CP_CMD_LOAD_CP_REG = GX_LOAD_CP_REG;
static constexpr u8 CP_CMD_LOAD_XF_REG = GX_LOAD_XF_REG;
static constexpr u8 CP_CMD_LOAD_INDX_A = GX_LOAD_INDX_A;
static constexpr u8 CP_CMD_LOAD_INDX_B = GX_LOAD_INDX_B;
static constexpr u8 CP_CMD_LOAD_INDX_C = GX_LOAD_INDX_C;
static constexpr u8 CP_CMD_LOAD_INDX_D = GX_LOAD_INDX_D;
static constexpr u8 CP_CMD_CALL_DL = GX_CMD_CALL_DL;
static constexpr u8 CP_CMD_INVAL_VTX = GX_CMD_INVL_VC;
static constexpr u8 CP_CMD_LOAD_BP_REG = GX_LOAD_BP_REG & GX_OPCODE_MASK;

// Primitive type mask
static constexpr u8 CP_OPCODE_MASK = GX_OPCODE_MASK;
static constexpr u8 CP_VAT_MASK = GX_VAT_MASK;

// Read helpers for big/little endian
#if _MSC_VER
template <typename T>
__forceinline // Yes, this was necessary.
    inline T unaligned_load(const void* ptr) {
  return *static_cast<const __unaligned T*>(ptr);
}
#else
// NOTE(mp6-native/aurora-patches): templated on T but deliberately takes a
// `const void*`, not `const T*`. A `const T*` parameter still carries T's
// alignment requirement in the abstract machine even though memcpy itself
// doesn't care about the source's alignment -- an optimizer is entitled to
// (and, under zig cc's LLVM backend, does) lower this memcpy into a plain
// `load ..., align sizeof(T)` and trap on the genuinely-unaligned FIFO
// command-stream pointers this is called with. Confirmed via direct repro:
// zig-cc-built aurora crashed with "panic: load of misaligned address ...
// which requires 4 byte alignment" inside this function on the very first
// aurora_end_frame()/fifo::drain() call. Taking `const void*` removes the
// alignment assumption at its source instead of only hiding it one call
// deeper (the call sites below also stopped forming a typed, possibly-
// misaligned `const T*` at all, for the same reason).
template <typename T>
inline T unaligned_load(const void* ptr) {
  T copy;
  memcpy(&copy, ptr, sizeof(T));
  return copy;
}
#endif

static inline u16 read_u16(const u8* ptr, bool bigEndian) {
  const u16 val = unaligned_load<u16>(ptr);
  if (bigEndian) {
    return bswap(val);
  }
  return val;
}

static inline u32 read_u32(const u8* ptr, bool bigEndian) {
  const u32 val = unaligned_load<u32>(ptr);
  if (bigEndian) {
    return bswap(val);
  }
  return val;
}

static u32 bp_get(u32 reg, u32 size, u32 shift);

static GXPixelFmt decode_pixel_fmt(u32 peCtrl, u32 cmode1) {
  switch (bp_get(peCtrl, 3, 0)) {
  case 0:
    return GX_PF_RGB8_Z24;
  case 1:
    return GX_PF_RGBA6_Z24;
  case 2:
    return GX_PF_RGB565_Z16;
  case 3:
    return GX_PF_Z24;
  case 4:
    switch (bp_get(cmode1, 2, 9)) {
    case 0:
      return GX_PF_Y8;
    case 1:
      return GX_PF_U8;
    case 2:
      return GX_PF_V8;
    default:
      Log.warn("command_processor: unsupported cmode1 pixel subtype {}", bp_get(cmode1, 2, 9));
      return GX_PF_Y8;
    }
  case 5:
    return GX_PF_YUV420;
  default:
    Log.warn("command_processor: unsupported PE pixel format {}", bp_get(peCtrl, 3, 0));
    return GX_PF_RGB8_Z24;
  }
}

static inline u64 read_u64(const u8* ptr, bool bigEndian) {
  u64 loaded;
  // Unaligned-safe load
  memcpy(&loaded, ptr, sizeof(u64));

  if (bigEndian) {
    return bswap(loaded);
  }

  return loaded;
}

struct TexBpRegMapping {
  u8 texMapId;
  enum class Kind : uint8_t { Mode0, Mode1, Image0, Image1, Image2, Image3, Tlut } kind;
};

static std::optional<TexBpRegMapping> decode_tex_bp_reg(u32 regId) {
  if (!((regId >= 0x80u && regId <= 0x9Bu) ||
        (regId >= 0xA0u && regId <= 0xBBu))) {
    return std::nullopt;
  }
  const u32 local = regId - 0x80u;
  const u32 bank = (local >> 5) & 1u;
  const u32 low5 = local & 0x1Fu;
  const u32 kind = low5 >> 2;
  const u32 slot = (low5 & 3u) + (bank << 2);
  return TexBpRegMapping{.texMapId = static_cast<u8>(slot),
                         .kind = static_cast<TexBpRegMapping::Kind>(kind)};
}

// Helper to convert packed RGBA8 to Vec4<float>
static Vec4<float> unpack_color(u32 packed) {
  return {
      static_cast<float>(packed >> 24 & 0xFF) / 255.f,
      static_cast<float>(packed >> 16 & 0xFF) / 255.f,
      static_cast<float>(packed >> 8 & 0xFF) / 255.f,
      static_cast<float>(packed & 0xFF) / 255.f,
  };
}

static inline f32 read_f32(const u8* ptr, bool bigEndian) {
  u32 bits = read_u32(ptr, bigEndian);
  f32 val;
  std::memcpy(&val, &bits, sizeof(val));
  return val;
}

static bool copy_xf_data(u32 addr, const u8* data, u32 len, bool bigEndian) {
  if (addr < 0x78) {
    // Position matrices (0x0000 - 0x0077)
    u32 mtxIdx = addr / 12;
    u32 startOffset = addr % 12;
    // We only support full writes to matrices
    CHECK(mtxIdx < MaxPnMtx, "XF: PosMtx copy oob? Should never happen; mtxIdx={}", mtxIdx);
    CHECK(startOffset == 0 && len == 12, "XF: PosMtx sub-copy unsupported: offs={}, len={}", startOffset, len);
    auto& mtx = g_gxState.pnMtx[mtxIdx].pos;
    f32* flat = reinterpret_cast<f32*>(&mtx);
    for (u32 i = 0; i < len; i++) {
      flat[i] = read_f32(data + i * 4, bigEndian);
    }
    g_gxState.stateDirty = true;
  } else if (addr < 0x0F0) {
    // Texture matrices (0x078-0x0EF)
    u32 texBase = addr - 0x078;
    u32 mtxIdx = texBase / 12;
    u32 startOffset = texBase % 12;
    CHECK(mtxIdx < MaxTexMtx, "XF TexMtx copy oob? Should never happen; mtxIdx={}", mtxIdx);
    CHECK(startOffset == 0 && (len == 8 || len == 12), "XF TexMtx sub-copy unsupported: offs={}, len={}", startOffset,
          len);

    // Determine if 2x4 or 3x4 from count
    auto& mtx = g_gxState.texMtxs[mtxIdx];
    f32* flat = reinterpret_cast<f32*>(&mtx);
    for (u32 i = 0; i < len; i++) {
      flat[i] = read_f32(data + i * 4, bigEndian);
    }
    g_gxState.stateDirty = true;
    return true;
  } else if (addr >= 0x400 && addr < 0x45A) {
    // Normal matrices (0x400-0x459)
    u32 nrmBase = addr - 0x400;
    u32 mtxIdx = nrmBase / 9;
    u32 startOffset = nrmBase % 9;
    // We only support full writes to matrices
    CHECK(mtxIdx < MaxPnMtx, "XF: NrmMtx copy oob? Should never happen; mtxIdx={}", mtxIdx);
    CHECK(startOffset == 0 && len == 9, "XF: NrmMtx sub-copy unsupported: offs={}, len={}", startOffset, len);
    auto& mtx = g_gxState.pnMtx[mtxIdx].nrm;
    f32* flat = reinterpret_cast<f32*>(&mtx);
    for (u32 i = 0; i < len; i++) {
      u32 xfIdx = i;
      u32 row = xfIdx / 3;
      u32 col = xfIdx % 3;
      if (row < 3) {
        flat[row * 4 + col] = read_f32(data + i * 4, bigEndian);
      }
    }
    g_gxState.stateDirty = true;
    return true;
  } else if (addr >= 0x500 && addr < 0x5F0) {
    // Post-transform texture matrices (0x500-0x5EF)
    u32 ptBase = addr - 0x500;
    u32 mtxIdx = ptBase / 12;
    u32 startOffset = ptBase % 12;
    CHECK(mtxIdx < MaxPTTexMtx, "XF: PTTexMtx copy oob? Should never happen; mtxIdx={}", mtxIdx);
    CHECK(startOffset == 0 && len == 12, "XF: PTTexMtx sub-copy unsupported: offs={}, len={}", startOffset, len);
    auto& mtx = g_gxState.ptTexMtxs[mtxIdx];
    f32* flat = reinterpret_cast<f32*>(&mtx);
    for (u32 i = 0; i < len; i++) {
      flat[startOffset + i] = read_f32(data + i * 4, bigEndian);
    }
    g_gxState.stateDirty = true;
    return true;
  } else if (addr >= 0x600 && addr < 0x680) {
    // Lights (0x600-0x67F) - 8 lights, 16 values each
    u32 lightBase = addr - 0x600;
    u32 lightIdx = lightBase / 0x10;
    u32 startOffset = lightBase % 0x10;
    CHECK(lightIdx < 8, "XF: Light copy oob? Should never happen; lightIdx={}", lightIdx);
    CHECK(startOffset + len <= 0x10, "XF: Light copy that crosses across light boundaries unsupported: offs={}, len={}",
          startOffset, len);
    auto& light = g_gxState.lights[lightIdx];
    for (u32 i = 0; i < len; i++) {
      u32 field = startOffset + i;
      f32 val = read_f32(data + i * 4, bigEndian);
      u32 ival = read_u32(data + i * 4, bigEndian);
      switch (field) {
      case 3: // Color (packed u32)
        light.color = unpack_color(ival);
        break;
      case 4:
        light.cosAtt[0] = val;
        break; // a0
      case 5:
        light.cosAtt[1] = val;
        break; // a1
      case 6:
        light.cosAtt[2] = val;
        break; // a2
      case 7:
        light.distAtt[0] = val;
        break; // k0
      case 8:
        light.distAtt[1] = val;
        break; // k1
      case 9:
        light.distAtt[2] = val;
        break; // k2
      case 10:
        light.pos[0] = val;
        break; // px
      case 11:
        light.pos[1] = val;
        break; // py
      case 12:
        light.pos[2] = val;
        break; // pz
      case 13:
        light.dir[0] = val;
        break; // nx
      case 14:
        light.dir[1] = val;
        break; // ny
      case 15:
        light.dir[2] = val;
        break; // nz
      default:
        break; // padding (0-2)
      }
    }
    g_gxState.stateDirty = true;
    return true;
  }
  return false;
}

// Forward declarations for register handlers
static void handle_bp(u32 value, bool bigEndian);
static void handle_cp(u8 addr, u32 value, bool bigEndian);
static void handle_xf(const u8* data, u32& pos, u32 size, bool bigEndian);
static void handle_draw(u8 cmd, const u8* data, u32& pos, u32 size, bool bigEndian);
static void handle_aurora(const u8* data, u32& pos, u32 size, bool bigEndian);

// A FIFO decode reads bound CPU arrays synchronously. Rebindings within
// that decode can reuse staged bytes until GX explicitly invalidates the cache.
// No entry is carried into another decode or a retained recording.
struct ArrayUpload {
  const void* data = nullptr;
  gfx::Range range{};
  uint64_t epoch = 0;
};
static constexpr size_t ArrayUploadSlots = 256;
static std::array<ArrayUpload, ArrayUploadSlots> sArrayUploads;
static uint64_t sArrayUploadEpoch = 0;

static void next_array_upload_epoch() {
  if (++sArrayUploadEpoch == 0) {
    sArrayUploads = {};
    ++sArrayUploadEpoch;
  }
}

// [MP6] aurora_gx_set_array_source(): stands in for the contents of the
// arrays the stream binds (null = each array's own address).
static const void* (*sArraySourceFn)(const void* data, uint32_t size, void* user) = nullptr;
static void* sArraySourceUser = nullptr;
static const void* array_source(const void* data, u32 size) {
  if (sArraySourceFn == nullptr || data == nullptr || size == 0) return data;
  const void* source = sArraySourceFn(data, size, sArraySourceUser);
  return source != nullptr ? source : data;
}

// `data` names the array (the upload is found again by it), `bytes` is read.
static gfx::Range stage_vertex_array(const void* data, const void* bytes, u32 size) {
  const uintptr_t address = reinterpret_cast<uintptr_t>(data);
  const size_t slot = ((address >> 4) ^ (address >> 13) ^ (size >> 4)) & (ArrayUploadSlots - 1);
  auto& entry = sArrayUploads[slot];
  if (entry.epoch == sArrayUploadEpoch && entry.data == data && entry.range.size == size && size != 0) {
    return entry.range;
  }
  const auto range = gfx::push_storage(static_cast<const uint8_t*>(bytes), size);
  entry = {data, range, sArrayUploadEpoch};
  return range;
}

static void invalidate_vertex_cache() {
  next_array_upload_epoch();
  g_gxState.positionBounds = {};
  // Uploaded ranges are snapshots of mutable CPU arrays. An explicit GX
  // invalidation must retire them before another draw can use those arrays,
  // even if their addresses and layouts have not changed.
  for (auto& array : g_gxState.arrays) {
    array.cachedRange = {};
  }
  // Never merge across snapshots. The array layouts and the shader stay
  // the same until a separate format, stride or byte-order write.
  g_gxState.stateDirty = true;
}

// [MP6] set_skip_draws(): the decode of draws nothing will read (the end of
// a frame that is never shown). Per thread: the frame thread decodes too.
static thread_local bool tSkipDraws = false;
void set_skip_draws(bool skip) noexcept { tSkipDraws = skip; }
static bool skipping_draws() { return tSkipDraws; }
// A stepped-over draw still resolves the textures it samples. The frames
// built beside the game thread (Smooth mode's in-between frames) may not read
// its memory, so a texture first drawn in a skipped tail, or one dropped by a
// cache clear (switching texture filtering on), was otherwise never made and
// stayed black there. Only the shader's sampled set; its info is kept while
// the pipeline config is unchanged.
static void resolve_skipped_draw_textures(GXPrimitive prim, GXVtxFmt fmt) {
  static thread_local uint64_t serial = UINT64_MAX;
  static thread_local ShaderInfo info{};
  const auto& config = get_pipeline_config(prim, fmt);
  if (serial != sConfigMemo.serial) {
    info = build_shader_info(config.shaderConfig);
    serial = sConfigMemo.serial;
  }
  resolve_sampled_textures(info);
}
#ifndef AURORA_PLAYER_BUILD
// A command that reads what was drawn, decoded while draws are stepped over:
// its writer did not call fifo::note_read(). Said in the log, never silent.
static void check_read_not_skipped(const char* what) {
  if (!skipping_draws()) return;
  static uint32_t said = 0;
  if (said < 16) {
    ++said;
    Log.error("[MP6-SKIP-READ] {} decoded while a hidden frame's draws were stepped over", what);
  }
}
#else
#define check_read_not_skipped(what) ((void)0)
#endif

static u32 skip_nop_padding(const u8* data, u32 pos, u32 size) {
  while (size - pos >= sizeof(std::uint64_t)) {
    std::uint64_t word;
    std::memcpy(&word, data + pos, sizeof(word));
    if (word & UINT64_C(0xf8f8f8f8f8f8f8f8)) break;
    pos += sizeof(word);
  }
  while (pos < size && (data[pos] & 0xf8) == 0) ++pos;
  return pos;
}

void process(const u8* data, u32 size, bool bigEndian) {
  ZoneScoped;
  next_array_upload_epoch();
  u32 pos = 0;

  while (pos < size) {
    u8 cmd = data[pos++];
    u8 opcode = cmd & CP_OPCODE_MASK;
    // Log.warn("Processing opcode {:02x} at pos {} (size {})", opcode, pos - 1, size);

    switch (opcode) {
    case CP_CMD_NOP:
      pos = skip_nop_padding(data, pos, size);
      continue;

    case CP_CMD_LOAD_BP_REG: {
      CHECK(pos + 4 <= size, "BP reg read overrun");
      u32 value = read_u32(data + pos, bigEndian);
      pos += 4;
      handle_bp(value, bigEndian);
      break;
    }

    case CP_CMD_LOAD_CP_REG: {
      CHECK(pos + 5 <= size, "CP reg read overrun");
      u8 addr = data[pos++];
      u32 value = read_u32(data + pos, bigEndian);
      pos += 4;
      handle_cp(addr, value, bigEndian);
      break;
    }

    case CP_CMD_LOAD_XF_REG: {
      handle_xf(data, pos, size, bigEndian);
      break;
    }

    case CP_CMD_LOAD_INDX_A:
    case CP_CMD_LOAD_INDX_B:
    case CP_CMD_LOAD_INDX_C:
    case CP_CMD_LOAD_INDX_D: {
      ZoneScopedN("LOAD_INDX");
      // Indexed XF load: 4 bytes of data
      CHECK(pos + 4 <= size, "indexed XF read overrun");
      u32 arrayType = GX_POS_MTX_ARRAY + (opcode - (CP_CMD_LOAD_INDX_A / 0x08));
      u8 srcArrayIdx = data[pos++];
      auto const& array = g_gxState.arrays[arrayType];
      u8* srcData = ((u8*)array.data) + srcArrayIdx * array.stride;
      u16 addrLen = read_u16(data + pos, bigEndian);
      u16 len = (addrLen >> 12) + 1;
      u16 dstAddr = addrLen & 0x0FFF;
      if (g_retainRecording) retain_note_indexed(dstAddr);
      if (!copy_xf_data(dstAddr, srcData, len, bigEndian)) {
#ifndef NDEBUG
        Log.debug("Unimplemented indexed XF load (opcode 0x{:02X}, dstAddr=%04x)", opcode, dstAddr);
#endif
      }
      pos += 4;
      break;
    }

    case CP_CMD_CALL_DL: {
      // Call display list: 8 bytes (address + size)
      CHECK(pos + 8 <= size, "call DL read overrun");
      Log.warn("Ignoring nested GX_CMD_CALL_DL");
      pos += 8;
      break;
    }

    case CP_CMD_INVAL_VTX: {
      invalidate_vertex_cache();
      break;
    }

    case GX_AURORA: {
      handle_aurora(data, pos, size, bigEndian);
      break;
    }

    // Draw commands: 0x80-0xBF
    case GX_DRAW_QUADS:
    case GX_DRAW_TRIANGLES:
    case GX_DRAW_TRIANGLE_STRIP:
    case GX_DRAW_TRIANGLE_FAN:
    case GX_DRAW_LINES:
    case GX_DRAW_LINE_STRIP:
    case GX_DRAW_POINTS: {
      handle_draw(cmd, data, pos, size, bigEndian);
      break;
    }

    default:
      // Check if it's a draw command (0x80-0xBF range)
      if (cmd >= 0x80) {
        handle_draw(cmd, data, pos, size, bigEndian);
      } else {
        // Hex dump surrounding bytes for debugging
        {
          u32 dumpStart = (pos > 17) ? pos - 17 : 0;
          u32 dumpEnd = (pos + 16 < size) ? pos + 16 : size;
          std::string hex;
          for (u32 i = dumpStart; i < dumpEnd; i++) {
            if (i == pos - 1)
              hex += fmt::format("[{:02x}]", data[i]);
            else
              hex += fmt::format(" {:02x}", data[i]);
          }
          Log.error("  hex dump (pos {}-{}):{}", dumpStart, dumpEnd - 1, hex);
        }
        FATAL("command_processor: unknown opcode 0x{:02X} at pos {}", cmd, pos - 1);
      }
      break;
    }
  }
  next_array_upload_epoch();
}

// Helper to extract bit fields from a 32-bit register
inline static u32 bp_get(u32 reg, u32 size, u32 shift) { return reg >> shift & (1u << size) - 1; }

static inline gfx::ClipRect bp_scissor() {
  const u32 scis0 = g_gxState.bpRegCache[0x20];
  const u32 scis1 = g_gxState.bpRegCache[0x21];
  const int32_t tp = static_cast<int32_t>(bp_get(scis0, 11, 0)) - 342;
  const int32_t lf = static_cast<int32_t>(bp_get(scis0, 11, 12)) - 342;
  const int32_t bm = static_cast<int32_t>(bp_get(scis1, 11, 0)) - 342;
  const int32_t rt = static_cast<int32_t>(bp_get(scis1, 11, 12)) - 342;
  const int32_t wd = std::max(rt - lf + 1, 0);
  const int32_t ht = std::max(bm - tp + 1, 0);
  return {lf, tp, wd, ht};
}

// Raw-register equality is not enough when another command can change the
// decoded field. Keep BP's raw words intact: selective writes still merge them.
static inline bool repeated_bp_register(u32 reg, u32 value) {
  if (g_gxState.bpRegCache[reg] != value) return false;
  // An Aurora override can change the active scissor without changing
  // either raw word. A subsequent matching BP pair must restore it.
  if (reg == 0x20 || reg == 0x21) return g_gxState.logicalScissor == bp_scissor();
  if (reg == 0x00) {
    // XF also writes numChans / numTexGens. The stage check admits the first
    // zero GENMODE write (raw zero means one TEV stage, not zero stages).
    return g_gxState.numChans == bp_get(value, 3, 4) &&
           g_gxState.numTexGens == bp_get(value, 4, 0) &&
           g_gxState.numTevStages == bp_get(value, 4, 10) + 1;
  }
  return reg != 0x52 && reg != 0x65; // Copy and palette-load commands must execute.
}

static inline bool repeated_xf_register(u32 reg, u32 value) {
  // Texgen and post-transform writes own disjoint fields of each coordinate.
  // Matrix index A/B only update .mtx. Viewport and projection are blocks.
  u32 slot = reg;
  if (reg > 0x19) {
    if (reg == 0x3F) return g_gxState.numTexGens == value; // Also written by GENMODE.
    if (reg >= 0x40 && reg <= 0x47) slot = 0x1A + reg - 0x40;
    else if (reg >= 0x50 && reg <= 0x57) slot = 0x22 + reg - 0x50;
    else return false;
  }
  const uint64_t mask = uint64_t(1) << slot;
  if ((g_gxState.xfRegCacheValid & mask) && g_gxState.xfRegCache[slot] == value) {
    if (reg == 0x09) return g_gxState.numChans == value; // Also written by BP GENMODE.
    if (reg == 0x18) return g_gxState.currentPnMtx == bp_get(value, 6, 0) / 3; // Also written by CP.
    return true;
  }
  g_gxState.xfRegCache[slot] = value;
  g_gxState.xfRegCacheValid |= mask;
  return false; // First zero writes must decode nonzero defaults.
}

// Only changed BP words need the full register decoder.
static void decode_bp(u32 regId, u32 value, bool bigEndian);

static inline void handle_bp(u32 value, bool bigEndian) {
  u32 regId = (value >> 24) & 0xFF;
  // Mask off the register ID from the value for field extraction
  // (the regId is stored in bits 24-31, data is in bits 0-23)

  if (regId == 0xFE) {
    g_gxState.bpRegCache[regId] = value & 0x00FFFFFF;
    return;
  } else {
    u32 ssMask = g_gxState.bpRegCache[0xFE];
    g_gxState.bpRegCache[0xFE] = 0x00FFFFFF;
    const u32 merged = (g_gxState.bpRegCache[regId] & ~ssMask) | (value & ssMask);
    value = (regId << 24) | (merged & 0x00FFFFFF);
    if (repeated_bp_register(regId, value))
      return;
    g_gxState.bpRegCache[regId] = value;
  }

  decode_bp(regId, value, bigEndian);
}

static void decode_bp(u32 regId, u32 value, bool bigEndian) {
  // TEV color combiner stages (0xC0, 0xC2, 0xC4, ... 0xDE)
  if (regId >= 0xC0 && regId <= 0xDE && (regId & 1) == 0) {
    u32 stage = (regId - 0xC0) / 2;
    if (stage < MaxTevStages) {
      auto& s = g_gxState.tevStages[stage];
      s.colorPass.d = static_cast<GXTevColorArg>(bp_get(value, 4, 0));
      s.colorPass.c = static_cast<GXTevColorArg>(bp_get(value, 4, 4));
      s.colorPass.b = static_cast<GXTevColorArg>(bp_get(value, 4, 8));
      s.colorPass.a = static_cast<GXTevColorArg>(bp_get(value, 4, 12));
      s.colorOp.clamp = bp_get(value, 1, 19) != 0;
      s.colorOp.outReg = static_cast<GXTevRegID>(bp_get(value, 2, 22));
      if (bp_get(value, 2, 16) == 3) {
        // Bias==3 means compare mode: reconstruct GXTevOp enum (8 + 3-bit hw value)
        u32 hwOp = bp_get(value, 1, 18) | (bp_get(value, 2, 20) << 1);
        s.colorOp.op = static_cast<GXTevOp>(hwOp + 8);
        s.colorOp.bias = GX_TB_ZERO;
        s.colorOp.scale = GX_CS_SCALE_1;
      } else {
        // Normal mode: bit18 is op (0=ADD, 1=SUB), bits16-17 is bias, bits20-21 is scale
        s.colorOp.op = static_cast<GXTevOp>(bp_get(value, 1, 18));
        s.colorOp.bias = static_cast<GXTevBias>(bp_get(value, 2, 16));
        s.colorOp.scale = static_cast<GXTevScale>(bp_get(value, 2, 20));
      }
      mark_pipeline_state_dirty();
    }
    return;
  }

  // TEV alpha combiner stages (0xC1, 0xC3, 0xC5, ... 0xDF)
  if (regId >= 0xC1 && regId <= 0xDF && (regId & 1) == 1) {
    u32 stage = (regId - 0xC1) / 2;
    if (stage < MaxTevStages) {
      auto& s = g_gxState.tevStages[stage];
      s.tevSwapRas = static_cast<GXTevSwapSel>(bp_get(value, 2, 0));
      s.tevSwapTex = static_cast<GXTevSwapSel>(bp_get(value, 2, 2));
      s.alphaPass.d = static_cast<GXTevAlphaArg>(bp_get(value, 3, 4));
      s.alphaPass.c = static_cast<GXTevAlphaArg>(bp_get(value, 3, 7));
      s.alphaPass.b = static_cast<GXTevAlphaArg>(bp_get(value, 3, 10));
      s.alphaPass.a = static_cast<GXTevAlphaArg>(bp_get(value, 3, 13));
      s.alphaOp.clamp = bp_get(value, 1, 19) != 0;
      s.alphaOp.outReg = static_cast<GXTevRegID>(bp_get(value, 2, 22));
      if (bp_get(value, 2, 16) == 3) {
        u32 hwOp = bp_get(value, 1, 18) | (bp_get(value, 2, 20) << 1);
        s.alphaOp.op = static_cast<GXTevOp>(hwOp + 8);
        s.alphaOp.bias = GX_TB_ZERO;
        s.alphaOp.scale = GX_CS_SCALE_1;
      } else {
        s.alphaOp.op = static_cast<GXTevOp>(bp_get(value, 1, 18));
        s.alphaOp.bias = static_cast<GXTevBias>(bp_get(value, 2, 16));
        s.alphaOp.scale = static_cast<GXTevScale>(bp_get(value, 2, 20));
      }
      mark_pipeline_state_dirty();
    }
    return;
  }

  switch (regId) {
  // genMode (0x00)
  case 0x00: {
    g_gxState.numTexGens = bp_get(value, 4, 0);
    g_gxState.numChans = bp_get(value, 3, 4);
    g_gxState.numTevStages = bp_get(value, 4, 10) + 1;
    u32 hwCull = bp_get(value, 2, 14);
    // Swap front/back to match GX convention
    switch (hwCull) {
    case GX_CULL_FRONT:
      g_gxState.cullMode = GX_CULL_BACK;
      break;
    case GX_CULL_BACK:
      g_gxState.cullMode = GX_CULL_FRONT;
      break;
    default:
      g_gxState.cullMode = static_cast<GXCullMode>(hwCull);
      break;
    }
    g_gxState.numIndStages = bp_get(value, 3, 16);
    mark_pipeline_state_dirty();
    break;
  }

  // BP mask (0x0F) - internal, applies to next BP write
  case 0x0F:
#ifndef NDEBUG
    Log.debug("BP mask set to {:06x}, but selective updates are not implemented", value & 0xFFFFFF);
#endif
    break;

  // TEV indirect stages (0x10-0x1F)
  case 0x10:
  case 0x11:
  case 0x12:
  case 0x13:
  case 0x14:
  case 0x15:
  case 0x16:
  case 0x17:
  case 0x18:
  case 0x19:
  case 0x1A:
  case 0x1B:
  case 0x1C:
  case 0x1D:
  case 0x1E:
  case 0x1F: {
    u32 stage = regId - 0x10;
    if (stage < MaxTevStages) {
      auto& s = g_gxState.tevStages[stage];
      s.indTexStage = static_cast<GXIndTexStageID>(bp_get(value, 2, 0));
      s.indTexFormat = static_cast<GXIndTexFormat>(bp_get(value, 2, 2));
      s.indTexBiasSel = static_cast<GXIndTexBiasSel>(bp_get(value, 3, 4));
      s.indTexAlphaSel = static_cast<GXIndTexAlphaSel>(bp_get(value, 2, 7));
      s.indTexMtxId = static_cast<GXIndTexMtxID>(bp_get(value, 4, 9));
      s.indTexWrapS = static_cast<GXIndTexWrap>(bp_get(value, 3, 13));
      s.indTexWrapT = static_cast<GXIndTexWrap>(bp_get(value, 3, 16));
      s.indTexUseOrigLOD = bp_get(value, 1, 19) != 0;
      s.indTexAddPrev = bp_get(value, 1, 20) != 0;
      mark_pipeline_state_dirty();
    }
    break;
  }

  // Scissor registers (0x20, 0x21)
  case 0x20:
  case 0x21: {
    set_logical_scissor(bp_scissor());
    break;
  }

  // Line/point size (0x22)
  case 0x22: {
    g_gxState.lineWidth = static_cast<u8>(bp_get(value, 8, 0));
    g_gxState.pointSize = static_cast<u8>(bp_get(value, 8, 8));
    g_gxState.lineTexOffset = static_cast<GXTexOffset>(bp_get(value, 3, 16));
    g_gxState.pointTexOffset = static_cast<GXTexOffset>(bp_get(value, 3, 19));
    g_gxState.lineHalfAspect = bp_get(value, 1, 22) != 0;
    mark_pipeline_state_dirty();
    break;
  }

  // Indirect texture scale (0x25, 0x26)
  case 0x25: {
    if (MaxIndStages > 0) {
      g_gxState.indStages[0].scaleS = static_cast<GXIndTexScale>(bp_get(value, 4, 0));
      g_gxState.indStages[0].scaleT = static_cast<GXIndTexScale>(bp_get(value, 4, 4));
    }
    if (MaxIndStages > 1) {
      g_gxState.indStages[1].scaleS = static_cast<GXIndTexScale>(bp_get(value, 4, 8));
      g_gxState.indStages[1].scaleT = static_cast<GXIndTexScale>(bp_get(value, 4, 12));
    }
    mark_pipeline_state_dirty();
    break;
  }
  case 0x26: {
    if (MaxIndStages > 2) {
      g_gxState.indStages[2].scaleS = static_cast<GXIndTexScale>(bp_get(value, 4, 0));
      g_gxState.indStages[2].scaleT = static_cast<GXIndTexScale>(bp_get(value, 4, 4));
    }
    if (MaxIndStages > 3) {
      g_gxState.indStages[3].scaleS = static_cast<GXIndTexScale>(bp_get(value, 4, 8));
      g_gxState.indStages[3].scaleT = static_cast<GXIndTexScale>(bp_get(value, 4, 12));
    }
    mark_pipeline_state_dirty();
    break;
  }

  // Indirect texture reference (0x27)
  case 0x27: {
    for (u32 i = 0; i < MaxIndStages; i++) {
      g_gxState.indStages[i].texMapId = static_cast<GXTexMapID>(bp_get(value, 3, i * 6));
      g_gxState.indStages[i].texCoordId = static_cast<GXTexCoordID>(bp_get(value, 3, i * 6 + 3));
    }
    mark_pipeline_state_dirty();
    break;
  }

  // TEV order / tref (0x28-0x2F) - 2 stages per register
  case 0x28:
  case 0x29:
  case 0x2A:
  case 0x2B:
  case 0x2C:
  case 0x2D:
  case 0x2E:
  case 0x2F: {
    u32 idx = regId - 0x28;
    u32 stage0 = idx * 2;
    u32 stage1 = idx * 2 + 1;

    // Channel ID reverse mapping from hardware to GX
    static const GXChannelID r2c[] = {GX_COLOR0A0, GX_COLOR1A1,   GX_COLOR0A0,    GX_COLOR1A1,
                                      GX_COLOR0A0, GX_ALPHA_BUMP, GX_ALPHA_BUMPN, GX_COLOR_ZERO};

    if (stage0 < MaxTevStages) {
      auto& s = g_gxState.tevStages[stage0];
      s.texMapId = static_cast<GXTexMapID>(bp_get(value, 3, 0));
      s.texCoordId = static_cast<GXTexCoordID>(bp_get(value, 3, 3));
      // bit 6 = tex enable
      if (!bp_get(value, 1, 6)) {
        s.texMapId = GX_TEXMAP_NULL;
      }
      u32 chanHw = bp_get(value, 3, 7);
      s.channelId = (chanHw < 8) ? r2c[chanHw] : GX_COLOR_NULL;
    }
    if (stage1 < MaxTevStages) {
      auto& s = g_gxState.tevStages[stage1];
      s.texMapId = static_cast<GXTexMapID>(bp_get(value, 3, 12));
      s.texCoordId = static_cast<GXTexCoordID>(bp_get(value, 3, 15));
      if (!bp_get(value, 1, 18)) {
        s.texMapId = GX_TEXMAP_NULL;
      }
      u32 chanHw = bp_get(value, 3, 19);
      s.channelId = (chanHw < 8) ? r2c[chanHw] : GX_COLOR_NULL;
    }
    mark_pipeline_state_dirty();
    break;
  }

  // Z mode (0x40)
  case 0x40: {
    g_gxState.depthCompare = bp_get(value, 1, 0) != 0;
    g_gxState.depthFunc = static_cast<GXCompare>(bp_get(value, 3, 1));
    g_gxState.depthUpdate = bp_get(value, 1, 4) != 0;
    mark_pipeline_state_dirty();
    break;
  }

  // Blend mode / cmode0 (0x41)
  case 0x41: {
    bool blendEn = bp_get(value, 1, 0) != 0;
    bool logicEn = bp_get(value, 1, 1) != 0;
    bool dither = bp_get(value, 1, 2) != 0;
    g_gxState.colorUpdate = bp_get(value, 1, 3) != 0;
    g_gxState.alphaUpdate = bp_get(value, 1, 4) != 0;
    g_gxState.blendFacDst = static_cast<GXBlendFactor>(bp_get(value, 3, 5));
    g_gxState.blendFacSrc = static_cast<GXBlendFactor>(bp_get(value, 3, 8));
    bool subtract = bp_get(value, 1, 11) != 0;
    g_gxState.blendOp = static_cast<GXLogicOp>(bp_get(value, 4, 12));

    if (subtract) {
      g_gxState.blendMode = GX_BM_SUBTRACT;
    } else if (blendEn) {
      g_gxState.blendMode = GX_BM_BLEND;
    } else if (logicEn) {
      g_gxState.blendMode = GX_BM_LOGIC;
    } else {
      g_gxState.blendMode = GX_BM_NONE;
    }
    mark_pipeline_state_dirty();
    break;
  }

  // Dst alpha / cmode1 (0x42)
  case 0x42: {
    u8 alpha = bp_get(value, 8, 0);
    bool enabled = bp_get(value, 1, 8) != 0;
    g_gxState.dstAlpha = enabled ? alpha : UINT32_MAX;
    g_gxState.pixelFmt = decode_pixel_fmt(g_gxState.bpRegCache[0x43], value);
    mark_pipeline_state_dirty();
    break;
  }

  // PE control (0x43) - pixel format, z format, zcomp location
  case 0x43: {
    g_gxState.pixelFmt = decode_pixel_fmt(value, g_gxState.bpRegCache[0x42]);
    g_gxState.zFmt = static_cast<GXZFmt16>(bp_get(value, 3, 3));
    g_gxState.zCompLocBeforeTex = bp_get(value, 1, 6) != 0;
    mark_pipeline_state_dirty();
    break;
  }

  // Texture copy
  case 0x52: {
    const bool clear = bp_get(value, 1, 11) != 0;
    if (bp_get(value, 1, 14) != 0) {
      Log.warn("STUB: display copy is not implemented");
    } else {
      check_read_not_skipped("texture copy");
      copy_tex(g_gxState.texCopyDest, clear);
    }
    break;
  }

  // TLUT load address / execute (0x64, 0x65)
  case 0x64:
    break;
  case 0x65: {
    const auto idx = bp_get(value, 10, 0);
    if (idx < MaxTluts) {
      auto& slot = g_gxState.loadedTluts[idx];
      slot.loadTlut0 = g_gxState.bpRegCache[0x64];
      slot.numEntries = static_cast<u16>(bp_get(value, 10, 10) + 1);
    }
    break;
  }

  // Alpha compare (0xF3)
  case 0xF3: {
    g_gxState.alphaCompare.ref0 = bp_get(value, 8, 0);
    g_gxState.alphaCompare.ref1 = bp_get(value, 8, 8);
    g_gxState.alphaCompare.comp0 = static_cast<GXCompare>(bp_get(value, 3, 16));
    g_gxState.alphaCompare.comp1 = static_cast<GXCompare>(bp_get(value, 3, 19));
    g_gxState.alphaCompare.op = static_cast<GXAlphaOp>(bp_get(value, 2, 22));
    mark_pipeline_state_dirty();
    break;
  }

  // TEV K color/alpha select (0xF6-0xFD)
  case 0xF6:
  case 0xF7:
  case 0xF8:
  case 0xF9:
  case 0xFA:
  case 0xFB:
  case 0xFC:
  case 0xFD: {
    u32 kselIdx = regId - 0xF6;
    // Swap table entries (packed into pairs of ksel registers)
    if (kselIdx < MaxTevSwap * 2) {
      u32 swapIdx = kselIdx / 2;
      if (kselIdx & 1) {
        g_gxState.tevSwapTable[swapIdx].blue = static_cast<GXTevColorChan>(bp_get(value, 2, 0));
        g_gxState.tevSwapTable[swapIdx].alpha = static_cast<GXTevColorChan>(bp_get(value, 2, 2));
      } else {
        g_gxState.tevSwapTable[swapIdx].red = static_cast<GXTevColorChan>(bp_get(value, 2, 0));
        g_gxState.tevSwapTable[swapIdx].green = static_cast<GXTevColorChan>(bp_get(value, 2, 2));
      }
    }
    // K color/alpha selection for 2 stages per register
    u32 stage0 = kselIdx * 2;
    u32 stage1 = kselIdx * 2 + 1;
    if (stage0 < MaxTevStages) {
      g_gxState.tevStages[stage0].kcSel = static_cast<GXTevKColorSel>(bp_get(value, 5, 4));
      g_gxState.tevStages[stage0].kaSel = static_cast<GXTevKAlphaSel>(bp_get(value, 5, 9));
    }
    if (stage1 < MaxTevStages) {
      g_gxState.tevStages[stage1].kcSel = static_cast<GXTevKColorSel>(bp_get(value, 5, 14));
      g_gxState.tevStages[stage1].kaSel = static_cast<GXTevKAlphaSel>(bp_get(value, 5, 19));
    }
    mark_pipeline_state_dirty();
    break;
  }

  // Fog A/B parameters (0xEE-0xF0)
  // FOG0 (0xEE): A parameter - sign(1)|exp(8)|mantissa(11) partial IEEE 754 float
  case 0xEE: {
    g_gxState.fog.fog0Raw = value;
    // Reconstruct A = a_encoded * 2^b_s
    u32 a_mant = bp_get(value, 11, 0);
    u32 a_exp = bp_get(value, 8, 11);
    u32 a_sign = bp_get(value, 1, 19);
    u32 a_bits = (a_sign << 31) | (a_exp << 23) | (a_mant << 12);
    float a_encoded;
    std::memcpy(&a_encoded, &a_bits, sizeof(a_encoded));
    u32 b_s = g_gxState.fog.fog2Raw & 0x1F;
    g_gxState.fog.a = std::ldexp(a_encoded, static_cast<int>(b_s));
    mark_pipeline_state_dirty();
    break;
  }
  // FOG1 (0xEF): B mantissa (24-bit)
  case 0xEF: {
    g_gxState.fog.fog1Raw = value;
    u32 b_m = bp_get(value, 24, 0);
    u32 b_s = g_gxState.fog.fog2Raw & 0x1F;
    float B_mant = static_cast<float>(b_m) / 8388638.0f;
    g_gxState.fog.b = std::ldexp(B_mant, static_cast<int>(b_s) - 1);
    mark_pipeline_state_dirty();
    break;
  }
  // FOG2 (0xF0): B shift/exponent (5-bit)
  case 0xF0: {
    g_gxState.fog.fog2Raw = value;
    u32 b_s = bp_get(value, 5, 0);
    // Recompute A with updated b_s
    u32 a_mant = bp_get(g_gxState.fog.fog0Raw, 11, 0);
    u32 a_exp = bp_get(g_gxState.fog.fog0Raw, 8, 11);
    u32 a_sign = bp_get(g_gxState.fog.fog0Raw, 1, 19);
    u32 a_bits = (a_sign << 31) | (a_exp << 23) | (a_mant << 12);
    float a_encoded;
    std::memcpy(&a_encoded, &a_bits, sizeof(a_encoded));
    g_gxState.fog.a = std::ldexp(a_encoded, static_cast<int>(b_s));
    // Recompute B with updated b_s
    u32 b_m = bp_get(g_gxState.fog.fog1Raw, 24, 0);
    float B_mant = static_cast<float>(b_m) / 8388638.0f;
    g_gxState.fog.b = std::ldexp(B_mant, static_cast<int>(b_s) - 1);
    mark_pipeline_state_dirty();
    break;
  }

  // Fog type + C parameter from FOG3 (0xF1)
  case 0xF1: {
    GXFogType fogType = static_cast<GXFogType>(bp_get(value, 3, 21));
    g_gxState.fog.type = fogType;
    // Decode C parameter (same partial float encoding as A)
    u32 c_mant = bp_get(value, 11, 0);
    u32 c_exp = bp_get(value, 8, 11);
    u32 c_sign = bp_get(value, 1, 19);
    u32 c_bits = (c_sign << 31) | (c_exp << 23) | (c_mant << 12);
    std::memcpy(&g_gxState.fog.c, &c_bits, sizeof(g_gxState.fog.c));
    mark_pipeline_state_dirty();
    break;
  }

  // Fog color from FOGCLR (0xF2)
  case 0xF2: {
    u8 b = bp_get(value, 8, 0);
    u8 g = bp_get(value, 8, 8);
    u8 r = bp_get(value, 8, 16);
    g_gxState.fog.color = {
        static_cast<float>(r) / 255.f,
        static_cast<float>(g) / 255.f,
        static_cast<float>(b) / 255.f,
        1.f,
    };
    mark_pipeline_state_dirty();
    break;
  }

  // TEV color registers / K color registers (0xE0-0xE7)
  // RA registers: 0xE0, 0xE2, 0xE4, 0xE6 (even)
  // BG registers: 0xE1, 0xE3, 0xE5, 0xE7 (odd)
  // Bit 23 distinguishes: 0 = TEV color register, 1 = K color register
  case 0xE0:
  case 0xE1:
  case 0xE2:
  case 0xE3:
  case 0xE4:
  case 0xE5:
  case 0xE6:
  case 0xE7: {
    u32 idx = (regId - 0xE0) / 2;
    bool isRA = (regId & 1) == 0;
    bool isKColor = bp_get(value, 1, 23) != 0;

    // K and TEV colors are uniforms. Changing their values breaks a draw
    // batch, but the combiner and the pipeline still have the same layout.
    if (isKColor) {
      // K color register (8-bit components)
      if (idx < GX_MAX_KCOLOR) {
        auto& kc = g_gxState.kcolors[idx];
        if (isRA) {
          kc[0] = static_cast<float>(bp_get(value, 8, 0)) / 255.f;  // R
          kc[3] = static_cast<float>(bp_get(value, 8, 12)) / 255.f; // A
        } else {
          kc[2] = static_cast<float>(bp_get(value, 8, 0)) / 255.f;  // B
          kc[1] = static_cast<float>(bp_get(value, 8, 12)) / 255.f; // G
        }
        g_gxState.stateDirty = true;
      }
    } else {
      // TEV color register (11-bit signed components)
      if (idx < MaxTevRegs) {
        auto& cr = g_gxState.colorRegs[idx];
        if (isRA) {
          // 11-bit signed: sign-extend from 11 bits
          s32 r = bp_get(value, 11, 0);
          if (r & 0x400)
            r |= ~0x7FF; // sign extend
          s32 a = bp_get(value, 11, 12);
          if (a & 0x400)
            a |= ~0x7FF;
          cr[0] = static_cast<float>(r) / 255.f;
          cr[3] = static_cast<float>(a) / 255.f;
        } else {
          s32 b = bp_get(value, 11, 0);
          if (b & 0x400)
            b |= ~0x7FF;
          s32 g = bp_get(value, 11, 12);
          if (g & 0x400)
            g |= ~0x7FF;
          cr[2] = static_cast<float>(b) / 255.f;
          cr[1] = static_cast<float>(g) / 255.f;
        }
        g_gxState.stateDirty = true;
      }
    }
    break;
  }

  // Indirect texture matrices (0x06-0x0E)
  // Each matrix uses 3 consecutive registers (one per row of the 3x2 matrix).
  // Matrix 0: 0x06-0x08, Matrix 1: 0x09-0x0B, Matrix 2: 0x0C-0x0E
  case 0x06:
  case 0x07:
  case 0x08:
  case 0x09:
  case 0x0A:
  case 0x0B:
  case 0x0C:
  case 0x0D:
  case 0x0E: {
    u32 idx = (regId - 0x06) / 3;    // matrix index (0-2)
    u32 column = (regId - 0x06) % 3; // column index (0-2)
    auto& info = g_gxState.indTexMtxs[idx];

    // Decode one packed matrix column: [m[0][column], m[1][column]].
    s32 col0 = bp_get(value, 11, 0);
    if (col0 & 0x400)
      col0 |= ~0x7FF; // sign-extend from 11 bits
    s32 col1 = bp_get(value, 11, 11);
    if (col1 & 0x400)
      col1 |= ~0x7FF;

    auto& packedColumn = column == 0 ? info.mtx.m0 : (column == 1 ? info.mtx.m1 : info.mtx.m2);
    packedColumn.x = static_cast<float>(col0) / 1024.0f;
    packedColumn.y = static_cast<float>(col1) / 1024.0f;

    // Accumulate the indirect matrix scale exponent. The SDK writes two bits per column, but
    // the hardware appears to ignore the top bit from the third column, leaving an effective
    // 5-bit value for adjScale = scaleExp + 17.
    u32 scaleBits = bp_get(value, 2, 22);
    u32 shift = column * 2;
    if (column == 2) {
      info.adjScaleRaw = (info.adjScaleRaw & ~(1u << shift)) | ((scaleBits & 1u) << shift);
    } else {
      info.adjScaleRaw = (info.adjScaleRaw & ~(3u << shift)) | (scaleBits << shift);
    }
    info.scaleExp = static_cast<s8>(info.adjScaleRaw) - 17;

    mark_pipeline_state_dirty();
    break;
  }

  // SU texture coordinate scale registers (0x30-0x3F)
  // Even registers (suTs0): S-axis scale, bias, cyl wrap, line/point offset
  // Odd registers (suTs1): T-axis scale, bias, cyl wrap
  case 0x30:
  case 0x31:
  case 0x32:
  case 0x33:
  case 0x34:
  case 0x35:
  case 0x36:
  case 0x37:
  case 0x38:
  case 0x39:
  case 0x3A:
  case 0x3B:
  case 0x3C:
  case 0x3D:
  case 0x3E:
  case 0x3F: {
    u32 coordIdx = (regId - 0x30) / 2;
    bool isT = (regId & 1) != 0;
    auto& tcs = g_gxState.texCoordScales[coordIdx];
    if (isT) {
      tcs.scaleT = static_cast<u16>(bp_get(value, 16, 0));
      tcs.biasT = bp_get(value, 1, 16) != 0;
      tcs.cylWrapT = bp_get(value, 1, 17) != 0;
    } else {
      tcs.scaleS = static_cast<u16>(bp_get(value, 16, 0));
      tcs.biasS = bp_get(value, 1, 16) != 0;
      tcs.cylWrapS = bp_get(value, 1, 17) != 0;
      tcs.lineOffset = bp_get(value, 1, 18) != 0;
      tcs.pointOffset = bp_get(value, 1, 19) != 0;
    }
    g_gxState.stateDirty = true;
    break;
  }

  // Copy clear color (0x4F-0x50) and depth (0x51)
  case 0x4F: {
    u8 r = bp_get(value, 8, 0);
    u8 a = bp_get(value, 8, 8);
    g_gxState.clearColor[0] = static_cast<float>(r) / 255.f;
    g_gxState.clearColor[3] = static_cast<float>(a) / 255.f;
    mark_pipeline_state_dirty();
    break;
  }
  case 0x50: {
    u8 b = bp_get(value, 8, 0);
    u8 g = bp_get(value, 8, 8);
    g_gxState.clearColor[2] = static_cast<float>(b) / 255.f;
    g_gxState.clearColor[1] = static_cast<float>(g) / 255.f;
    mark_pipeline_state_dirty();
    break;
  }
  case 0x51: {
    g_gxState.clearDepth = bp_get(value, 24, 0);
    mark_pipeline_state_dirty();
    break;
  }

  default:
    if (const auto mapping = decode_tex_bp_reg(regId); mapping.has_value()) {
      auto& slot = g_gxState.loadedTextures[mapping->texMapId];
      switch (mapping->kind) {
      // The resolved image fast path keys on image ID/version, not sampler
      // state. Refresh the bound sampler words here, only on changed BP writes.
      // Already-recorded draws retain their immutable sampler handles.
      case TexBpRegMapping::Kind::Mode0:
        slot.mode0 = value;
        g_gxState.textures[mapping->texMapId].texObj.mode0 = value;
        break;
      case TexBpRegMapping::Kind::Mode1:
        slot.mode1 = value;
        g_gxState.textures[mapping->texMapId].texObj.mode1 = value;
        break;
      case TexBpRegMapping::Kind::Image0:
        slot.image0 = value;
        slot.mWidth = 0;
        slot.mHeight = 0;
        slot.mFormat = gfx::InvalidTextureFormat;
        break;
      case TexBpRegMapping::Kind::Image3:
        slot.image3 = value;
        break;
      case TexBpRegMapping::Kind::Tlut:
        // TLUT region's TMEM offset
        break;
      case TexBpRegMapping::Kind::Image1:
      case TexBpRegMapping::Kind::Image2:
        // GXTexRegion regs
        break;
      }
      g_gxState.stateDirty = true;
    } else {
#ifndef NDEBUG
      Log.debug("Unhandled BP register 0x{:02X} (value 0x{:06X})", regId, value & 0xFFFFFF);
#endif
    }
    break;
  }
}

// Only these pure CP registers own vtxDesc/vtxFmts. Matrix registers also
// have XF writers, and array commands can refer to changed data at the same
// address, so neither belongs in this cache. Keep the validity with GXState:
// a first zero write must still decode, and a state reset resets the cache.
static inline bool repeated_vertex_format_register(u32 index, u32 value) {
  const u32 mask = 1u << index;
  if ((g_gxState.vertexFormatRegsValid & mask) && g_gxState.vertexFormatRegs[index] == value)
    return true;
  g_gxState.vertexFormatRegs[index] = value;
  g_gxState.vertexFormatRegsValid |= mask;
  return false;
}

// CP register handler - decodes CP register writes and updates g_gxState
static void handle_cp(u8 addr, u32 value, bool bigEndian) {
  switch (addr) {
  // VCD low (0x50)
  case 0x50: {
    if (repeated_vertex_format_register(0, value)) return;
    auto& vd = g_gxState.vtxDesc;
    vd[GX_VA_PNMTXIDX] = static_cast<GXAttrType>(bp_get(value, 1, 0));
    vd[GX_VA_TEX0MTXIDX] = static_cast<GXAttrType>(bp_get(value, 1, 1));
    vd[GX_VA_TEX1MTXIDX] = static_cast<GXAttrType>(bp_get(value, 1, 2));
    vd[GX_VA_TEX2MTXIDX] = static_cast<GXAttrType>(bp_get(value, 1, 3));
    vd[GX_VA_TEX3MTXIDX] = static_cast<GXAttrType>(bp_get(value, 1, 4));
    vd[GX_VA_TEX4MTXIDX] = static_cast<GXAttrType>(bp_get(value, 1, 5));
    vd[GX_VA_TEX5MTXIDX] = static_cast<GXAttrType>(bp_get(value, 1, 6));
    vd[GX_VA_TEX6MTXIDX] = static_cast<GXAttrType>(bp_get(value, 1, 7));
    vd[GX_VA_TEX7MTXIDX] = static_cast<GXAttrType>(bp_get(value, 1, 8));
    vd[GX_VA_POS] = static_cast<GXAttrType>(bp_get(value, 2, 9));
    vd[GX_VA_NRM] = static_cast<GXAttrType>(bp_get(value, 2, 11));
    vd[GX_VA_CLR0] = static_cast<GXAttrType>(bp_get(value, 2, 13));
    vd[GX_VA_CLR1] = static_cast<GXAttrType>(bp_get(value, 2, 15));
    mark_pipeline_state_dirty();
    g_gxState.clearVtxSizeCache();
    invalidate_vertex_fetch_layout(GX_MAX_VTXFMT);
    break;
  }

  // VCD high (0x60)
  case 0x60: {
    if (repeated_vertex_format_register(1, value)) return;
    auto& vd = g_gxState.vtxDesc;
    vd[GX_VA_TEX0] = static_cast<GXAttrType>(bp_get(value, 2, 0));
    vd[GX_VA_TEX1] = static_cast<GXAttrType>(bp_get(value, 2, 2));
    vd[GX_VA_TEX2] = static_cast<GXAttrType>(bp_get(value, 2, 4));
    vd[GX_VA_TEX3] = static_cast<GXAttrType>(bp_get(value, 2, 6));
    vd[GX_VA_TEX4] = static_cast<GXAttrType>(bp_get(value, 2, 8));
    vd[GX_VA_TEX5] = static_cast<GXAttrType>(bp_get(value, 2, 10));
    vd[GX_VA_TEX6] = static_cast<GXAttrType>(bp_get(value, 2, 12));
    vd[GX_VA_TEX7] = static_cast<GXAttrType>(bp_get(value, 2, 14));
    mark_pipeline_state_dirty();
    g_gxState.clearVtxSizeCache();
    invalidate_vertex_fetch_layout(GX_MAX_VTXFMT);
    break;
  }

  // Matrix index A (0x30)
  case 0x30: {
    g_gxState.currentPnMtx = bp_get(value, 6, 0) / 3;
    g_gxState.stateDirty = true;
    break;
  }

  // Matrix index B (0x40)
  case 0x40:
    // Texture matrix indices - used for multi-matrix texgen
    break;

  default:
    // VAT A registers (0x70-0x77)
    if (addr >= 0x70 && addr <= 0x77) {
      u32 fmt = addr - 0x70;
      if (repeated_vertex_format_register(2 + fmt, value)) return;
      auto& vf = g_gxState.vtxFmts[fmt];
      vf.attrs[GX_VA_POS].cnt = static_cast<GXCompCnt>(bp_get(value, 1, 0));
      vf.attrs[GX_VA_POS].type = static_cast<GXCompType>(bp_get(value, 3, 1));
      vf.attrs[GX_VA_POS].frac = static_cast<u8>(bp_get(value, 5, 4));
      const auto nrm_cnt = bp_get(value, 1, 9);
      const auto nrm_nbt3 = bp_get(value, 1, 31);
      vf.attrs[GX_VA_NRM].cnt = static_cast<GXCompCnt>(nrm_nbt3 ? GX_NRM_NBT3 : (nrm_cnt ? GX_NRM_NBT : GX_NRM_XYZ));
      vf.attrs[GX_VA_NRM].type = static_cast<GXCompType>(bp_get(value, 3, 10));
      if (vf.attrs[GX_VA_NRM].type == GX_U8 || vf.attrs[GX_VA_NRM].type == GX_S8) {
        vf.attrs[GX_VA_NRM].frac = 6;
      } else if (vf.attrs[GX_VA_NRM].type == GX_U16 || vf.attrs[GX_VA_NRM].type == GX_S16) {
        vf.attrs[GX_VA_NRM].frac = 14;
      } else {
        vf.attrs[GX_VA_NRM].frac = 0;
      }
      vf.attrs[GX_VA_CLR0].cnt = static_cast<GXCompCnt>(bp_get(value, 1, 13));
      vf.attrs[GX_VA_CLR0].type = static_cast<GXCompType>(bp_get(value, 3, 14));
      vf.attrs[GX_VA_CLR0].frac = 0;
      vf.attrs[GX_VA_CLR1].cnt = static_cast<GXCompCnt>(bp_get(value, 1, 17));
      vf.attrs[GX_VA_CLR1].type = static_cast<GXCompType>(bp_get(value, 3, 18));
      vf.attrs[GX_VA_CLR1].frac = 0;
      vf.attrs[GX_VA_TEX0].cnt = static_cast<GXCompCnt>(bp_get(value, 1, 21));
      vf.attrs[GX_VA_TEX0].type = static_cast<GXCompType>(bp_get(value, 3, 22));
      vf.attrs[GX_VA_TEX0].frac = static_cast<u8>(bp_get(value, 5, 25));
      mark_pipeline_state_dirty();
      g_gxState.clearVtxSizeCache();
      invalidate_vertex_fetch_layout(fmt);
    }
    // VAT B registers (0x80-0x87)
    else if (addr >= 0x80 && addr <= 0x87) {
      u32 fmt = addr - 0x80;
      if (repeated_vertex_format_register(10 + fmt, value)) return;
      auto& vf = g_gxState.vtxFmts[fmt];
      vf.attrs[GX_VA_TEX1].cnt = static_cast<GXCompCnt>(bp_get(value, 1, 0));
      vf.attrs[GX_VA_TEX1].type = static_cast<GXCompType>(bp_get(value, 3, 1));
      vf.attrs[GX_VA_TEX1].frac = static_cast<u8>(bp_get(value, 5, 4));
      vf.attrs[GX_VA_TEX2].cnt = static_cast<GXCompCnt>(bp_get(value, 1, 9));
      vf.attrs[GX_VA_TEX2].type = static_cast<GXCompType>(bp_get(value, 3, 10));
      vf.attrs[GX_VA_TEX2].frac = static_cast<u8>(bp_get(value, 5, 13));
      vf.attrs[GX_VA_TEX3].cnt = static_cast<GXCompCnt>(bp_get(value, 1, 18));
      vf.attrs[GX_VA_TEX3].type = static_cast<GXCompType>(bp_get(value, 3, 19));
      vf.attrs[GX_VA_TEX3].frac = static_cast<u8>(bp_get(value, 5, 22));
      vf.attrs[GX_VA_TEX4].cnt = static_cast<GXCompCnt>(bp_get(value, 1, 27));
      vf.attrs[GX_VA_TEX4].type = static_cast<GXCompType>(bp_get(value, 3, 28));
      // TEX4 frac is in VAT C
      mark_pipeline_state_dirty();
      g_gxState.clearVtxSizeCache();
      invalidate_vertex_fetch_layout(fmt);
    }
    // VAT C registers (0x90-0x97)
    else if (addr >= 0x90 && addr <= 0x97) {
      u32 fmt = addr - 0x90;
      if (repeated_vertex_format_register(18 + fmt, value)) return;
      auto& vf = g_gxState.vtxFmts[fmt];
      vf.attrs[GX_VA_TEX4].frac = static_cast<u8>(bp_get(value, 5, 0));
      vf.attrs[GX_VA_TEX5].cnt = static_cast<GXCompCnt>(bp_get(value, 1, 5));
      vf.attrs[GX_VA_TEX5].type = static_cast<GXCompType>(bp_get(value, 3, 6));
      vf.attrs[GX_VA_TEX5].frac = static_cast<u8>(bp_get(value, 5, 9));
      vf.attrs[GX_VA_TEX6].cnt = static_cast<GXCompCnt>(bp_get(value, 1, 14));
      vf.attrs[GX_VA_TEX6].type = static_cast<GXCompType>(bp_get(value, 3, 15));
      vf.attrs[GX_VA_TEX6].frac = static_cast<u8>(bp_get(value, 5, 18));
      vf.attrs[GX_VA_TEX7].cnt = static_cast<GXCompCnt>(bp_get(value, 1, 23));
      vf.attrs[GX_VA_TEX7].type = static_cast<GXCompType>(bp_get(value, 3, 24));
      vf.attrs[GX_VA_TEX7].frac = static_cast<u8>(bp_get(value, 5, 27));
      mark_pipeline_state_dirty();
      g_gxState.clearVtxSizeCache();
      invalidate_vertex_fetch_layout(fmt);
    }
    // Array base addresses (0xA0-0xAF)
    else if (addr >= 0xA0 && addr <= 0xAF) {
      Log.error("CP_REG_ARRAYBASE_ID is not supported on Aurora. Use GX_AURORA_LOAD_ARRAYBASE instead.");
    }
    // Array strides (0xB0-0xBF)
    else if (addr >= 0xB0 && addr <= 0xBF) {
      u32 attrIdx = addr - 0xB0 + GX_VA_POS;
      if (attrIdx < GX_VA_MAX_ATTR) {
        auto& array = g_gxState.arrays[attrIdx];
        const auto newStride = static_cast<u8>(value);
        if (array.stride != newStride) {
          array.stride = newStride;
          invalidate_vertex_fetch_layout(GX_MAX_VTXFMT);
          if (attrIdx == GX_VA_POS) g_gxState.positionBounds = {};
          mark_pipeline_state_dirty();
        }
      }
    }
    break;
  }
}

// Scalar register values arrive either in the FIFO or already decoded as
// native-endian material words. Only matrices and lights have retained payloads.
static void decode_scalar_xf(u32 reg, u32 val) {
  switch (reg) {
  case 0x08:
    // XF vertex specs (numColors, numNormals, numTexCoords) - informational
    break;
  case 0x09:
    // numChans
    g_gxState.numChans = val;
    mark_pipeline_state_dirty();
    break;
  case 0x0A:
    // Ambient color 0
    g_gxState.colorChannelState[GX_COLOR0].ambColor = unpack_color(val);
    g_gxState.colorChannelState[GX_ALPHA0].ambColor = unpack_color(val);
    g_gxState.stateDirty = true;
    break;
  case 0x0B:
    // Ambient color 1
    g_gxState.colorChannelState[GX_COLOR1].ambColor = unpack_color(val);
    g_gxState.colorChannelState[GX_ALPHA1].ambColor = unpack_color(val);
    g_gxState.stateDirty = true;
    break;
  case 0x0C:
    // Material color 0
    g_gxState.colorChannelState[GX_COLOR0].matColor = unpack_color(val);
    g_gxState.colorChannelState[GX_ALPHA0].matColor = unpack_color(val);
    g_gxState.stateDirty = true;
    break;
  case 0x0D:
    // Material color 1
    g_gxState.colorChannelState[GX_COLOR1].matColor = unpack_color(val);
    g_gxState.colorChannelState[GX_ALPHA1].matColor = unpack_color(val);
    g_gxState.stateDirty = true;
    break;
  case 0x0E:
  case 0x0F:
  case 0x10:
  case 0x11: {
    // Channel control registers
    u32 chanId = reg - 0x0E;
    if (chanId < MaxColorChannels) {
      auto& chan = g_gxState.colorChannelConfig[chanId];
      chan.matSrc = static_cast<GXColorSrc>(bp_get(val, 1, 0));
      chan.lightingEnabled = bp_get(val, 1, 1) != 0;
      u32 lightsLo = bp_get(val, 4, 2);
      chan.ambSrc = static_cast<GXColorSrc>(bp_get(val, 1, 6));
      chan.diffFn = static_cast<GXDiffuseFn>(bp_get(val, 2, 7));
      // Encoding: bit 9 = (attnFn != GX_AF_SPEC), bit 10 = (attnFn != GX_AF_NONE)
      bool bit9 = bp_get(val, 1, 9) != 0;
      bool bit10 = bp_get(val, 1, 10) != 0;
      u32 lightsHi = bp_get(val, 4, 11);
      if (!bit10) {
        chan.attnFn = GX_AF_NONE;
      } else if (!bit9) {
        chan.attnFn = GX_AF_SPEC;
      } else {
        chan.attnFn = GX_AF_SPOT;
      }
      u32 lightMask = lightsLo | (lightsHi << 4);
      g_gxState.colorChannelState[chanId].lightMask = GX::LightMask{lightMask};
      mark_pipeline_state_dirty();
    }
    break;
  }
  case 0x18: {
    // Matrix index A: PnMtx + TexCoord0-3 matrix indices
    g_gxState.currentPnMtx = bp_get(val, 6, 0) / 3;
    for (u32 i = 0; i < 4 && i < MaxTexCoord; i++) {
      auto texMtx = static_cast<GXTexMtx>(bp_get(val, 6, 6 + i * 6));
      assert(texMtx >= 0 && texMtx <= GXTexMtx::GX_IDENTITY);
      g_gxState.tcgs[i].mtx = texMtx;
    }
    mark_pipeline_state_dirty();
    break;
  }
  case 0x19: {
    // Matrix index B: TexCoord4-7 matrix indices
    for (u32 i = 0; i < 4 && (i + 4) < MaxTexCoord; i++) {
      g_gxState.tcgs[i + 4].mtx = static_cast<GXTexMtx>(bp_get(val, 6, i * 6));
    }
    mark_pipeline_state_dirty();
    break;
  }
  case 0x3F:
    // numTexGens
    if (g_gxState.numTexGens != val) g_pipelineConfigDirty = true;
    g_gxState.numTexGens = val;
    g_gxState.stateDirty = true;
    break;
  default:
    // TexGen config (0x40-0x4F) and post-transform (0x50-0x5F)
    if (reg >= 0x40 && reg <= 0x4F) {
      u32 tcIdx = reg - 0x40;
      if (tcIdx < MaxTexCoord) {
        auto& tcg = g_gxState.tcgs[tcIdx];
        const auto previous = tcg;
        bool proj = bp_get(val, 1, 1) != 0;
        u32 form = bp_get(val, 1, 2);
        u32 tgType = bp_get(val, 3, 4);
        u32 srcRow = bp_get(val, 5, 7);

        if (tgType == 0) {
          tcg.type = proj ? GX_TG_MTX3x4 : GX_TG_MTX2x4;
        } else if (tgType == 1) {
          // Bump mapping: type encodes emboss light
          tcg.type = static_cast<GXTexGenType>(bp_get(val, 3, 15) + 2);
        } else if (tgType == 2 || tgType == 3) {
          tcg.type = GX_TG_SRTG;
        }
        // Emboss source texcoord (bits 12-14); 0 for non-bump types
        tcg.embossSrc = bp_get(val, 3, 12);

        // Decode source from row
        static const GXTexGenSrc rowToSrc[] = {GX_TG_POS,  GX_TG_NRM,  GX_TG_COLOR0, GX_TG_BINRM, GX_TG_TANGENT,
                                               GX_TG_TEX0, GX_TG_TEX1, GX_TG_TEX2,   GX_TG_TEX3,  GX_TG_TEX4,
                                               GX_TG_TEX5, GX_TG_TEX6, GX_TG_TEX7};
        if (srcRow < 13) {
          tcg.src = rowToSrc[srcRow];
        }
        if (tcg != previous) g_pipelineConfigDirty = true;
        g_gxState.stateDirty = true;
      }
    } else if (reg >= 0x50 && reg <= 0x5F) {
      u32 tcIdx = reg - 0x50;
      if (tcIdx < MaxTexCoord) {
        const auto previous = g_gxState.tcgs[tcIdx];
        g_gxState.tcgs[tcIdx].postMtx = static_cast<GXPTTexMtx>(bp_get(val, 6, 0) + 64);
        g_gxState.tcgs[tcIdx].normalize = bp_get(val, 1, 8) != 0;
        if (g_gxState.tcgs[tcIdx] != previous) g_pipelineConfigDirty = true;
        g_gxState.stateDirty = true;
      }
    } else {
#ifndef NDEBUG
      Log.debug("Unhandled XF register 0x{:04X} (value 0x{:08X})", reg, val);
#endif
    }
    break;
  }
}

static inline void set_scalar_xf(u32 reg, u32 val) {
  if (!repeated_xf_register(reg, val)) decode_scalar_xf(reg, val);
}

// XF register handler - decodes XF (transform unit) register writes and updates g_gxState
static void handle_xf(const u8* data, u32& pos, u32 size, bool bigEndian) {
  CHECK(pos + 4 <= size, "XF header read overrun");
  u32 header = read_u32(data + pos, bigEndian);
  pos += 4;

  u32 count = ((header >> 16) & 0xFFFF) + 1;
  u32 addr = header & 0xFFFF;
  u32 dataBytes = count * 4;
  // Log.warn("  xf: addr {:04x} count {} dataBytes {} pos {} -> {}", addr, count, dataBytes, pos, pos + dataBytes);
  CHECK(pos + dataBytes <= size, "XF data read overrun: need {} bytes at pos {}", dataBytes, pos);

  const u8* xfData = data + pos;
  if (g_retainRecording) retain_note_xf(addr, xfData, count);

  if (copy_xf_data(addr, xfData, count, bigEndian)) {
    // copy_xf_data handled everything.
  } else if (addr >= 0x1000) {
    // XF registers (0x1000+)
    u32 xfAddr = addr - 0x1000;
    for (u32 i = 0; i < count; i++) {
      u32 reg = xfAddr + i;
      u32 val = read_u32(xfData + i * 4, bigEndian);

      switch (reg) {
      case 0x1A:
      case 0x1B:
      case 0x1C:
      case 0x1D:
      case 0x1E:
      case 0x1F: {
        // Viewport: sx, sy, sz, ox, oy, oz at XF 0x101A-0x101F
        u32 vpOff = reg - 0x1A;
        if (vpOff == 0 && count >= 6) {
          f32 sx = read_f32(xfData + 0, bigEndian);
          f32 sy = read_f32(xfData + 4, bigEndian);
          f32 sz = read_f32(xfData + 8, bigEndian);
          f32 ox = read_f32(xfData + 12, bigEndian);
          f32 oy = read_f32(xfData + 16, bigEndian);
          f32 oz = read_f32(xfData + 20, bigEndian);
          f32 width = sx * 2.0f;
          f32 height = -sy * 2.0f;
          set_logical_viewport({
              .left = ox - 340.0f - width / 2.0f,
              .top = oy - 340.0f - height / 2.0f,
              .width = width,
              .height = height,
              .znear = (oz - sz) / 1.6777215e7f,
              .zfar = oz / 1.6777215e7f,
          });
        }
        break;
      }
      case 0x20:
      case 0x21:
      case 0x22:
      case 0x23:
      case 0x24:
      case 0x25:
      case 0x26: {
        // Projection: 6 params + type at XF 0x1020-0x1026
        u32 projOff = reg - 0x20;
        if (projOff == 0 && count >= 7) {
          f32 p0 = read_f32(xfData + 0, bigEndian);
          f32 p1 = read_f32(xfData + 4, bigEndian);
          f32 p2 = read_f32(xfData + 8, bigEndian);
          f32 p3 = read_f32(xfData + 12, bigEndian);
          f32 p4 = read_f32(xfData + 16, bigEndian);
          f32 p5 = read_f32(xfData + 20, bigEndian);
          u32 projType = read_u32(xfData + 24, bigEndian);
          g_gxState.projType = static_cast<GXProjectionType>(projType);
          // Reconstruct 4x4 projection matrix from 6 params
          auto& proj = g_gxState.proj;
          proj = {};
          proj.m0[0] = p0;
          proj.m1[1] = p2;
          proj.m2[2] = p4;
          proj.m2[3] = p5;
          if (projType == GX_ORTHOGRAPHIC) {
            proj.m0[3] = p1;
            proj.m1[3] = p3;
            proj.m3[3] = 1.0f;
          } else {
            proj.m0[2] = p1;
            proj.m1[2] = p3;
            proj.m3[2] = -1.0f;
          }
          g_gxState.stateDirty = true;
        }
        break;
      }
      default:
        set_scalar_xf(reg, val);
        break;
      }
    }
  }

  pos += dataBytes;
}

// [MP6] GX2_SET_MATERIAL: a material record's registers, in the order of
// their last write, through the same handlers their commands would reach.
static void apply_material(u32 handle) {
  const auto* rec = material::find(handle);
  if (rec == nullptr) {
    static bool warned = false;
    if (!warned) {
      warned = true;
      Log.warn("GX2_SET_MATERIAL: unknown handle {}; skipped", handle);
    }
    return;
  }
  for (const auto& e : rec->entries) {
    if (e.xf == 0) {
      if (e.mask != 0x00FFFFFFu) handle_bp((0xFEu << 24) | e.mask, true);
      handle_bp((u32(e.reg) << 24) | (e.value & 0x00FFFFFFu), true);
    } else {
      set_scalar_xf(e.reg, e.value);
    }
  }
}

static void handle_draw_overrun [[noreturn]] (uint64_t totalVtxBytes, const u8* data, const u32& pos, u32 size) {
  // Hex dump around the draw command for debugging
  u32 cmdPos = pos - 2 - 1; // opcode byte position (before vtxCount and pos++)
  u32 dumpStart = (cmdPos > 16) ? cmdPos - 16 : 0;
  u32 dumpEnd = (cmdPos + 32 < size) ? cmdPos + 32 : size;
  std::string hex;
  for (u32 i = dumpStart; i < dumpEnd; i++) {
    if (i == cmdPos)
      hex += fmt::format("[{:02x}]", data[i]);
    else
      hex += fmt::format(" {:02x}", data[i]);
  }
  Log.error("  hex dump around draw cmd (pos {}-{}):{}", dumpStart, dumpEnd - 1, hex);
  FATAL("draw vertex data overrun: need {} bytes at pos {}, have {}", totalVtxBytes, pos, size);
}

// Draw command handler - parses vertices inline and caches results
static u32 calculate_last_vtx_size(GXVtxFmt fmt) {
  u32 vtxSize = 0;
  const auto& vtxFmt = g_gxState.vtxFmts[fmt];
  for (int i = GX_VA_PNMTXIDX; i <= GX_VA_TEX7; ++i) {
    switch (g_gxState.vtxDesc[i]) {
    case GX_NONE:
      break;
    case GX_DIRECT: {
      const auto attr = static_cast<GXAttr>(i);
      const auto& attrFmt = vtxFmt.attrs[i];
      vtxSize += comp_type_size(attr, attrFmt.type) * comp_cnt_count(attr, attrFmt.cnt);
      break;
    }
    case GX_INDEX8:
      vtxSize += (i == GX_VA_NRM && vtxFmt.attrs[i].cnt == GX_NRM_NBT3) ? 3 : 1;
      break;
    case GX_INDEX16:
      vtxSize += (i == GX_VA_NRM && vtxFmt.attrs[i].cnt == GX_NRM_NBT3) ? 6 : 2;
      break;
    }
  }

  g_gxState.lastVtxFmt = fmt;
  g_gxState.lastVtxSize = vtxSize;

  return vtxSize;
}

// [MP6] Bounds for every rigid draw. Three out of four draws of a board or a
// split-screen minigame put no pixel on the screen: the game submits a whole
// model and the camera shows a corner of it. The frustum test that rejects a
// draw before the GPU sees it needs a box around its positions, and only a
// few models certified by the game had one (around a whole position array,
// which a model's draws usually share, so it seldom fit). Here each draw gets
// the box of what it uses: the array range its indices span, or its own
// immediate vertices. Exact for the bytes drawn, on every platform, and
// tested again with the interpolated matrices of an in-between frame.
// MP6_GX_DRAW_BOUNDS=0 turns it off.
static bool draw_bounds_enabled() {
  static const bool enabled = [] {
    const char* env = std::getenv("MP6_GX_DRAW_BOUNDS");
    return !(env != nullptr && env[0] == '0');
  }();
  return enabled;
}

// Only the current draw can reuse its early visibility check. In
// particular, a late merge, folded clear or dropped repeat may exit
// without ever reaching the usual draw submission path.
static CertifiedPositionBounds sDrawBounds;
static bool sDrawBoundsVisible;
struct DrawBoundsScope {
  ~DrawBoundsScope() {
    sDrawBounds = {};
    sDrawBoundsVisible = false;
  }
};

struct RangeBounds {
  const void* data = nullptr;
  const void* bytes = nullptr;
  uint64_t epoch = 0;
  u32 first = 0, last = 0;
  CertifiedPositionBounds bounds{};
};
static std::array<RangeBounds, 512> sRangeBounds;

// [MP6] Resident draws of static geometry: the vertices are the geometry's
// CPU copy and the position array one of its resident arrays, neither
// rewritten while the geometry is not stale (resident.hpp), so the draw's
// box and its array's box are the same every frame. Computed once by the
// functions below, then kept: keyed by the draw and everything the box
// depends on (vertex layout, array identity and size).
struct ResidentBox {
  u32 handle = 0, cpuOffset = 0, vertexCount = 0, vtxSize = 0, layout = 0, arraySize = 0;
  const void* array = nullptr;
  CertifiedPositionBounds box{};   // draw_position_bounds of the draw's vertices
  CertifiedPositionBounds whole{}; // array_range_bounds of the whole array
  bool wholeValid = false;
};
static std::array<ResidentBox, 8192> sResidentBoxes;
// The resident draw being decoded, when its box is known.
static ResidentBox* sKnownBox = nullptr;
static const u8* sKnownVerts = nullptr;

static bool finite_box(const float lo[3], const float hi[3]) {
  return std::isfinite(lo[0] + lo[1] + lo[2] + hi[0] + hi[1] + hi[2]);
}

// Positions first..last (inclusive) of a little-endian float-triple array.
static CertifiedPositionBounds array_range_bounds(const void* data, const void* bytes, u32 first, u32 last) {
  const uintptr_t address = reinterpret_cast<uintptr_t>(data);
  auto& entry = sRangeBounds[((address >> 4) ^ (address >> 13) ^ (first * 31u) ^ (last * 131u)) & (sRangeBounds.size() - 1)];
  if (entry.epoch == sArrayUploadEpoch && entry.data == data && entry.bytes == bytes && entry.first == first &&
      entry.last == last) {
    return entry.bounds;
  }
  const auto* in = static_cast<const u8*>(bytes) + size_t{first} * 12;
  float lo[3], hi[3];
  std::memcpy(lo, in, 12);
  std::memcpy(hi, in, 12);
  bool clean = true;
  for (u32 i = first; i <= last; ++i, in += 12) {
    float v[3];
    std::memcpy(v, in, 12);
    // A NaN fails every comparison and would slip through min/max unseen.
    clean = clean && v[0] == v[0] && v[1] == v[1] && v[2] == v[2];
    for (unsigned axis = 0; axis < 3; ++axis) {
      lo[axis] = std::min(lo[axis], v[axis]);
      hi[axis] = std::max(hi[axis], v[axis]);
    }
  }
  CertifiedPositionBounds bounds{};
  if (clean && finite_box(lo, hi)) {
    bounds.count = last - first + 1;
    bounds.min = {lo[0], lo[1], lo[2]};
    bounds.max = {hi[0], hi[1], hi[2]};
  }
  entry = {data, bytes, sArrayUploadEpoch, first, last, bounds};
  return bounds;
}

// The box of the positions `count` vertices at `verts` use, or empty.
static CertifiedPositionBounds draw_position_bounds(GXVtxFmt fmt, const u8* verts, u32 count, u32 vtxSize) {
  if (sKnownBox != nullptr && verts == sKnownVerts && count == sKnownBox->vertexCount) return sKnownBox->box;
  if (!draw_bounds_enabled() || count == 0 || g_gxState.vtxDesc[GX_VA_PNMTXIDX] != GX_NONE) {
    return {}; // a matrix index per vertex: skinned, the box says nothing
  }
  const auto type = g_gxState.vtxDesc[GX_VA_POS];
  const auto& vtxFmt = g_gxState.vtxFmts[fmt];
  u32 offset = 0;
  for (int i = GX_VA_PNMTXIDX; i < GX_VA_POS; ++i) {
    switch (g_gxState.vtxDesc[i]) {
    case GX_NONE:
      break;
    case GX_DIRECT:
      offset += comp_type_size(static_cast<GXAttr>(i), vtxFmt.attrs[i].type) *
                comp_cnt_count(static_cast<GXAttr>(i), vtxFmt.attrs[i].cnt);
      break;
    case GX_INDEX8:
      offset += 1;
      break;
    case GX_INDEX16:
      offset += 2;
      break;
    }
  }
  const auto& attrFmt = vtxFmt.attrs[GX_VA_POS];
  if (type == GX_INDEX8 || type == GX_INDEX16) {
    const auto& array = g_gxState.arrays[GX_VA_POS];
    if (array.data == nullptr || !array.le || array.stride != 12 || array.size < 12 || array.size % 12 != 0 ||
        attrFmt.type != GX_F32 || comp_cnt_count(GX_VA_POS, attrFmt.cnt) != 3) {
      return {};
    }
    const u32 width = type == GX_INDEX16 ? 2 : 1;
    if (offset + width > vtxSize) return {};
    const u8* at = verts + offset;
    u32 first = UINT32_MAX, last = 0;
    for (u32 i = 0; i < count; ++i, at += vtxSize) {
      const u32 index = width == 2 ? (u32{at[0]} << 8 | at[1]) : at[0]; // the stream is big-endian
      first = std::min(first, index);
      last = std::max(last, index);
    }
    // An index outside the array draws garbage on a console; no box for it.
    if (last >= array.size / 12) return {};
    return array_range_bounds(array.data, array.source(), first, last);
  }
  if (type != GX_DIRECT || attrFmt.type != GX_F32) return {};
  const u32 components = comp_cnt_count(GX_VA_POS, attrFmt.cnt);
  if ((components != 2 && components != 3) || offset + components * 4 > vtxSize) return {};
  float lo[3] = {0.f, 0.f, 0.f}, hi[3] = {0.f, 0.f, 0.f};
  bool clean = true;
  const u8* at = verts + offset;
  for (u32 i = 0; i < count; ++i, at += vtxSize) {
    for (u32 axis = 0; axis < components; ++axis) {
      const float v = read_f32(at + axis * 4, true);
      clean = clean && v == v;
      if (i == 0) {
        lo[axis] = hi[axis] = v;
      } else {
        lo[axis] = std::min(lo[axis], v);
        hi[axis] = std::max(hi[axis], v);
      }
    }
  }
  CertifiedPositionBounds bounds{};
  if (clean && finite_box(lo, hi)) {
    bounds.count = count;
    bounds.min = {lo[0], lo[1], lo[2]};
    bounds.max = {hi[0], hi[1], hi[2]};
  }
  return bounds;
}

// The box of the bound position array as a whole (kept for a resident draw's
// own static array, see ResidentBox).
static CertifiedPositionBounds whole_position_bounds(const AttrArray& array) {
  if (sKnownBox != nullptr && sKnownBox->array == array.data && sKnownBox->arraySize == array.size) {
    if (!sKnownBox->wholeValid) {
      sKnownBox->whole = array_range_bounds(array.data, array.source(), 0, array.size / 12 - 1);
      sKnownBox->wholeValid = true;
    }
    return sKnownBox->whole;
  }
  return array_range_bounds(array.data, array.source(), 0, array.size / 12 - 1);
}

static void test_position_bounds(DrawData& draw);
// The three places draw_prim and handle_draw_unmerged meet the boxes.
static void start_draw_bounds(GXVtxFmt fmt, const u8* verts, u32 count, u32 vtxSize);
static void join_draw_bounds(DrawData& last, GXVtxFmt fmt, const u8* verts, u32 count, u32 vtxSize);
static void draw_bounds_before_push();
static void draw_bounds_after_push();
// Why the draw at sRejectedDraw (the newest, if it was rejected) was rejected.
static RejectPlanes sRejectPlanes;
static const DrawData* sRejectedDraw = nullptr;
// The position array (identity, bytes, size) that lies beyond those planes as
// a whole, and its box: any piece of sRejectedDraw indexing it is beyond them.
static const void* sRejectedArray = nullptr;
static const void* sRejectedArrayBytes = nullptr;
static u32 sRejectedArraySize = 0;
static CertifiedPositionBounds sRejectedArrayBounds;

static bool indexes_rejected_array() {
  const auto type = g_gxState.vtxDesc[GX_VA_POS];
  const auto& array = g_gxState.arrays[GX_VA_POS];
  return sRejectedArray != nullptr && (type == GX_INDEX8 || type == GX_INDEX16) &&
         g_gxState.vtxDesc[GX_VA_PNMTXIDX] == GX_NONE && array.data == sRejectedArray &&
         array.source() == sRejectedArrayBytes && array.size == sRejectedArraySize;
}

struct PreparedDraw;
static void handle_draw_unmerged(GXPrimitive prim, GXVtxFmt fmt, u16 vtxCount, gfx::Range vertRange,
                                 const PreparedDraw* prepared);
static void push_gx_draw(GXPrimitive prim, GXVtxFmt fmt, u16 vtxCount, gfx::Range vertRange, gfx::Range idxRange,
                         u32 numIndices);

namespace {
struct ForegroundDraw {
  DrawData draw;
  gfx::Viewport viewport;
  gfx::ClipRect scissor;
  uint32_t sourceUniformOffset, scope;
};

struct ForegroundSpan {
  u32 id;
  size_t begin, end;
};

struct ForegroundCapture {
  std::vector<ForegroundDraw> draws;
  std::vector<ForegroundSpan> spans;
  uint64_t frame = 0;
  size_t pending = 0;
  u32 rawId = 0;
  bool rawDraw = false;
  bool tracking = false;

  void sync_frame() {
    const auto current = gfx::recording_frame_id();
    if (frame == current) return;
    frame = current;
    draws.clear();
    spans.clear();
    pending = 0;
    rawId = 0;
    rawDraw = tracking = false;
  }

  void mark(u32 id) {
    if (pending == draws.size()) return;
    if (id != 0) {
      const ForegroundSpan span{id, pending, draws.size()};
      if (spans.empty() || spans.back().id < id) spans.push_back(span);
      else spans.insert(find_span(id), span);
    }
    pending = draws.size();
  }

  std::vector<ForegroundSpan>::iterator find_span(u32 id) {
    return std::lower_bound(spans.begin(), spans.end(), id,
                            [](const auto& span, u32 key) { return span.id < key; });
  }

  void set_scope(u32 id) {
    sync_frame();
    if (rawDraw) mark(rawId);
    rawId = id;
    rawDraw = false;
  }

  void boundary(u32 id, bool finish) {
    sync_frame();
    if (finish) set_scope(0);
    mark(id);
    if (finish) tracking = false;
  }

  bool needs_draw() const {
    if ((!rawId && !tracking) || !g_gxState.colorUpdate || gfx::is_offscreen() ||
        frame != gfx::recording_frame_id()) return false;
    return g_gxState.depthCompare && g_gxState.depthUpdate ? tracking : rawId != 0;
  }

  u32 scope_for_current_draw() const {
    return g_gxState.depthCompare && g_gxState.depthUpdate ? 0 : rawId;
  }

  bool can_extend(const DrawData& mainDraw) const {
    if (pending == draws.size()) return false;
    const auto& saved = draws.back();
    return saved.sourceUniformOffset == mainDraw.uniformRange.offset && saved.scope == scope_for_current_draw();
  }

  void extend(const DrawData& mainDraw) {
    auto& draw = draws.back().draw;
    draw.vertRange = mainDraw.vertRange;
    draw.idxRange = mainDraw.idxRange;
    draw.vtxCount = mainDraw.vtxCount;
    draw.indexCount = mainDraw.indexCount;
  }

  void append(const DrawData& draw, uint32_t sourceUniformOffset, u32 samples) {
    auto viewport = gfx::current_viewport();
    // The single-sample private pass uses sample zero of the EFB depth.
    // D3D12's 4x sample zero is (-2, -6) in sixteenths of a pixel.
    if (samples == 4) {
      viewport.left += 0.125f;
      viewport.top += 0.375f;
    }
    const u32 scope = scope_for_current_draw();
    draws.push_back({draw, viewport, gfx::current_scissor(), sourceUniformOffset, scope});
    if (scope) rawDraw = tracking = true;
    gfx::retained_note_external_state();
  }

  void replay(u32 id) {
    sync_frame();
    if (!gfx::is_offscreen() || gfx::get_sample_count() != 1) return;
    const auto span = find_span(id);
    if (span == spans.end() || span->id != id || span->begin == span->end) return;
    gfx::retained_note_external_state();
    const auto viewport = gfx::current_viewport();
    const auto scissor = gfx::current_scissor();
    for (size_t i = span->begin; i < span->end; ++i) {
      const auto& saved = draws[i];
      gfx::set_viewport(saved.viewport);
      gfx::set_scissor(saved.scissor);
      gfx::push_draw_command(saved.draw);
    }
    gfx::set_viewport(viewport);
    gfx::set_scissor(scissor);
    span->end = span->begin;
  }
};

ForegroundCapture sForeground;
} // namespace

void expire_foreground_capture(uint64_t frame) noexcept {
  // Keep capacity warm for active cameras, but drop it once RT capture has
  // been idle for a while. Packed commands already own all staged ranges.
  constexpr uint64_t idleFrameLimit = 120;
  if (sForeground.frame != 0 && frame - sForeground.frame > idleFrameLimit) {
    sForeground = ForegroundCapture{};
  }
}

// [MP6] A draw's resolved state, built before its vertices are placed.
struct PreparedDraw {
  const PipelineConfig* config = nullptr;
  ShaderInfo info{};
  BindGroupRanges ranges{};
  gfx::PipelineRef pipeline{};
  GXBindGroups bindGroups{};
  gfx::Range uniformRange{};
  bool uber = false;
};
// [MP6] Early rejection. A draw the frustum test rejects used to be prepared
// in full first (pipeline, uniforms, its vertices and indices staged) and
// only then marked skipped: two thirds of a four-player minigame's draws, on
// a phone most of the frame thread's time. A draw rejected here costs its box
// and the test. Only while decoding plainly: a retained recording re-tests
// its rejected draws with each frame's matrices and needs them whole, a
// foreground capture keeps its draws, and MP6_DRAW_VISIBILITY=2 draws the
// rejected ones to check the test. MP6_GX_EARLY_REJECT=0: off.
static bool sEarlyRejectRun = false;   // the newest piece was rejected here
static uint64_t sEarlyRejectFrame = 0; // the frame it belongs to

static bool early_reject_enabled() {
  static const bool on = [] {
    const char* env = std::getenv("MP6_GX_EARLY_REJECT");
#ifndef AURORA_PLAYER_BUILD
    const char* vis = std::getenv("MP6_DRAW_VISIBILITY");
    return !(env != nullptr && env[0] == '0') && !(vis != nullptr && vis[0] == '2');
#else
    return !(env != nullptr && env[0] == '0');
#endif
  }();
  return on;
}

static bool early_reject(GXPrimitive prim, GXVtxFmt fmt, const u8* verts, u32 count, u32 vtxSize, bool capture) {
  const uint64_t frame = gfx::recording_frame_id();
  if (!early_reject_enabled() || capture || g_retainRecording || frame == 0 || !gfx::gx_position_cull_enabled() ||
      g_gxState.currentPnMtx >= MaxPnMtx || prim == GX_LINES || prim == GX_LINESTRIP || prim == GX_POINTS) {
    sEarlyRejectRun = false;
    return false;
  }
  // Another piece of the same run, nothing set since, indexing the array
  // that lies wholly beyond the planes the run was rejected by.
  bool rejected = sEarlyRejectRun && sEarlyRejectFrame == frame && !g_gxState.stateDirty && indexes_rejected_array();
  if (!rejected) {
    DrawData probe{};
    probe.positionBounds = draw_position_bounds(fmt, verts, count, vtxSize);
    if (probe.positionBounds.count == 0) {
      sEarlyRejectRun = false;
      return false;
    }
    draw_bounds_before_push();
    test_position_bounds(probe);
    if (!probe.clipRejected) {
      // Preparation doesn't change the vertices, pose or viewport. Keep
      // the box for the command so a replay can test its own matrices.
      if (draw_bounds_enabled()) {
        sDrawBounds = probe.positionBounds;
        sDrawBoundsVisible = true;
      }
      sEarlyRejectRun = false;
      return false;
    }
    rejected = true;
    // As draw_bounds_after_push: the array beyond these planes as a whole.
    sRejectedDraw = nullptr;
    sRejectedArray = nullptr;
    const auto type = g_gxState.vtxDesc[GX_VA_POS];
    const auto& array = g_gxState.arrays[GX_VA_POS];
    if (sRejectPlanes.count != 0 && (type == GX_INDEX8 || type == GX_INDEX16) && array.data != nullptr && array.le &&
        array.stride == 12 && array.size >= 12 && array.size % 12 == 0) {
      const auto whole = whole_position_bounds(array);
      if (gfx::gx_box_beyond_planes(whole, sRejectPlanes)) {
        sRejectedArray = array.data;
        sRejectedArrayBytes = array.source();
        sRejectedArraySize = array.size;
        sRejectedArrayBounds = whole;
      }
    }
  }
  // What a prepared draw would have left behind: motion vectors pair a
  // position array by the order of its uploads in the frame, and the depth
  // serial counts draws that write depth.
  const auto posType = g_gxState.vtxDesc[GX_VA_POS];
  if ((posType == GX_INDEX8 || posType == GX_INDEX16) && gfx::upscale::frame_motion()) {
    auto& array = g_gxState.arrays[GX_VA_POS];
    if (array.cachedRange.size == 0) {
      array.cachedRange = stage_vertex_array(array.data, array.source(), array.size);
      motion::note_pos_array(array.data, array.source(), array.size, array.cachedRange, true);
    }
  }
  note_efb_depth_write();
  sEarlyRejectRun = true;
  sEarlyRejectFrame = frame;
  g_gxState.stateDirty = false; // a change before the next piece is seen again
  return rejected;
}

static void prepare_gx_draw(PreparedDraw& out, GXPrimitive prim, GXVtxFmt fmt, u32 vtxStart);
// Set where the next draw must start a command of its own whatever its state.
static bool sMergeBarrier = false;
// The frame's uniform buffer is upload memory, slow to read back: readable
// copies of the block being built and of the last draw command's block.
static std::array<std::vector<u8>, 2> sUniformShadow;
static u32 sShadowCurrent = 0;
static gfx::Range sShadowLast{}; // the block sUniformShadow[1 - sShadowCurrent] copies
static bool late_merge_enabled();
static bool same_draw_state(const PreparedDraw& prepared, const DrawData& last);
static void set_draw_vertex_start(const PreparedDraw& prepared, u32 vtxStart);
static void finish_gx_draw(const PreparedDraw& prepared, GXPrimitive prim, GXVtxFmt fmt, u16 vtxCount,
                           gfx::Range vertRange, gfx::Range idxRange, u32 numIndices,
                           const resident::MsaaDraw* msaa = nullptr, u16 residentCommand = 0);

// [MP6] MP6_DRAW_REPEAT_DROP=0 turns this off. A primitive that repeats the
// draw command just before it exactly (same primitive, the same direct
// vertex bytes, pipeline, textures and uniform values, nothing in between)
// and whose pipeline gives the same result when applied twice is not drawn
// again. Applied twice means: every write either replaces (no blending, or
// colour / alpha writes off) or blends source-over with a source alpha that
// is the constant 0 or 1 (TEV alpha = KONST); depth is a pure function of
// the same geometry, so a second pass of any depth test leaves it as it is.
// MP6 draws its full-screen depth reset twice in a row where a layer hook
// that ends with one is followed by the next layer's Hu3DZClear (Party
// mode's star tunnel: two 5.5-megapixel fills at 2960x1848).
static bool repeat_drop_enabled() {
  static const bool enabled = [] {
    const char* env = std::getenv("MP6_DRAW_REPEAT_DROP");
    return env == nullptr || env[0] != '0';
  }();
  return enabled;
}

// The last draw command draw_prim pushed on its own: its primitive and vertices.
struct RepeatKey {
  u32 vertOffset = UINT32_MAX;
  u32 vtxCount = 0;
  GXPrimitive prim = GX_POINTS;
};
static RepeatKey sRepeatKey;
static uint64_t sRepeatDrops = 0;

// The TEV's alpha output when it is a constant: one stage, alpha = KONST.
static bool constant_tev_alpha(const ShaderConfig& sc, float& out) {
  if (sc.tevStageCount != 1 || sc.numIndStages != 0) return false;
  const auto& stage = sc.tevStages[0];
  const auto& pass = stage.alphaPass;
  const auto& op = stage.alphaOp;
  if (pass.a != GX_CA_ZERO || pass.b != GX_CA_ZERO || pass.c != GX_CA_ZERO || pass.d != GX_CA_KONST ||
      op.op != GX_TEV_ADD || op.bias != GX_TB_ZERO || op.scale != GX_CS_SCALE_1 || op.outReg != GX_TEVPREV) {
    return false;
  }
  if (stage.kaSel == GX_TEV_KASEL_1) {
    out = 1.f;
  } else if (stage.kaSel >= GX_TEV_KASEL_K0_A && stage.kaSel <= GX_TEV_KASEL_K3_A) {
    out = g_gxState.kcolors[stage.kaSel - GX_TEV_KASEL_K0_A][3];
  } else {
    return false;
  }
  return true;
}

// Drawing this pipeline twice over the same pixels leaves what drawing it once does.
static bool pipeline_idempotent(const PipelineConfig& config) {
  if (config.blendMode == GX_BM_LOGIC) {
    return config.blendOp == GX_LO_CLEAR || config.blendOp == GX_LO_COPY || config.blendOp == GX_LO_SET ||
           config.blendOp == GX_LO_NOOP || config.blendOp == GX_LO_INVCOPY;
  }
  if (config.blendMode == GX_BM_SUBTRACT) return !config.colorUpdate && !config.alphaUpdate;
  const bool replaces = config.blendMode == GX_BM_NONE ||
                        (config.blendFacSrc == GX_BL_ONE && config.blendFacDst == GX_BL_ZERO);
  if (replaces || (!config.colorUpdate && !config.alphaUpdate)) return true;
  float alpha = 0.f;
  return config.blendFacSrc == GX_BL_SRCALPHA && config.blendFacDst == GX_BL_INVSRCALPHA &&
         config.dstAlpha == UINT32_MAX && constant_tev_alpha(config.shaderConfig, alpha) &&
         (alpha == 0.f || alpha == 1.f);
}

static bool repeats_last_draw(const PreparedDraw& prepared, const DrawData& last, GXPrimitive prim, const u8* verts,
                              u16 vtxCount, u32 vtxSize) {
  if (last.resident != 0 || last.vertRange.offset != sRepeatKey.vertOffset || sRepeatKey.prim != prim ||
      sRepeatKey.vtxCount != vtxCount || last.vtxCount != vtxCount || last.instanceCount > 1 ||
      last.vertRange.size != u32(vtxCount) * vtxSize || prepared.config == nullptr) {
    return false;
  }
  // Direct attributes only: indexed ones would read arrays the bytes do not show.
  for (int i = GX_VA_PNMTXIDX; i <= GX_VA_TEX7; ++i) {
    if (g_gxState.vtxDesc[i] == GX_INDEX8 || g_gxState.vtxDesc[i] == GX_INDEX16) return false;
  }
  const u8* lastVerts = gfx::frame_vertex_data(last.vertRange.offset, last.vertRange.size);
  return lastVerts != nullptr && std::memcmp(lastVerts, verts, last.vertRange.size) == 0 &&
         pipeline_idempotent(*prepared.config);
}

// [MP6] MP6_DRAW_ALPHA_DEAD=0 turns this off. A draw whose TEV alpha is
// provably 0 at every fragment, under an alpha test that rejects alpha 0,
// discards every fragment: no colour, alpha, depth, motion or material write.
// It is not recorded. Provably 0: following the stages' alpha outputs, an
// argument is 0 when it is GX_CA_ZERO, a TEV register or KONST whose alpha
// is 0, or the rasterised alpha of a channel whose material alpha register
// is 0 (lit or not, GX multiplies the material in); a stage (add or subtract,
// no bias) gives 0 when d is 0 and both a*(1-c) and b*c are. MP6 fades
// models out by their material alpha and keeps drawing them: Party mode's
// board backdrop draws a faded-out full-screen copy of itself every frame.
#ifndef AURORA_PLAYER_BUILD
// MP6_DRAW_ALPHA_DEAD=2 (check, with MP6_GPU_DRAW_TIMES=1): such a draw is
// drawn after all, tagged gfx::AlphaDeadCheckTag, and the draw-time report
// counts how many of them passed a sample (it must be none).
static int alpha_dead_mode() {
  static const int mode = [] {
    const char* env = std::getenv("MP6_DRAW_ALPHA_DEAD");
    if (env == nullptr) return 1;
    return env[0] == '0' ? 0 : env[0] == '2' ? 2 : 1;
  }();
  return mode;
}
static bool alpha_dead_enabled() { return alpha_dead_mode() != 0; }
#else
static constexpr bool alpha_dead_enabled() { return true; }
#endif

static bool alpha_compare_passes_zero(GXCompare comp, u32 ref) {
  switch (comp) {
  case GX_NEVER: return false;
  case GX_LESS: return 0 < ref;
  case GX_EQUAL: return ref == 0;
  case GX_LEQUAL: return true;
  case GX_GREATER: return false;
  case GX_NEQUAL: return ref != 0;
  case GX_GEQUAL: return ref == 0;
  case GX_ALWAYS: return true;
  }
  return true;
}

// True when every fragment of a draw with this config fails the alpha test.
static bool alpha_test_kills_all(const ShaderConfig& sc) {
  const auto& ac = sc.alphaCompare;
  const bool a = alpha_compare_passes_zero(ac.comp0, ac.ref0);
  const bool b = alpha_compare_passes_zero(ac.comp1, ac.ref1);
  bool passes = true;
  switch (ac.op) {
  case GX_AOP_AND: passes = a && b; break;
  case GX_AOP_OR: passes = a || b; break;
  case GX_AOP_XOR: passes = a != b; break;
  case GX_AOP_XNOR: passes = a == b; break;
  default: return false;
  }
  if (passes || sc.tevStageCount == 0 || sc.tevStageCount > MaxTevStages) return false;
  // Whether each TEV register's alpha is known to be 0 (PREV, REG0-2).
  std::array<bool, 4> zero{};
  for (size_t i = 0; i < zero.size(); ++i) zero[i] = g_gxState.colorRegs[i][3] == 0.f;
  for (u32 s = 0; s < sc.tevStageCount; ++s) {
    const auto& stage = sc.tevStages[s];
    const auto isZero = [&](GXTevAlphaArg arg) -> bool {
      switch (arg) {
      case GX_CA_ZERO: return true;
      case GX_CA_APREV: return zero[0];
      case GX_CA_A0: return zero[1];
      case GX_CA_A1: return zero[2];
      case GX_CA_A2: return zero[3];
      case GX_CA_KONST:
        if (stage.kaSel >= GX_TEV_KASEL_K0_R && stage.kaSel <= GX_TEV_KASEL_K3_A) {
          const u32 k = stage.kaSel & 3u, comp = (stage.kaSel - GX_TEV_KASEL_K0_R) >> 2;
          return g_gxState.kcolors[k][comp] == 0.f;
        }
        return false; // the fractions 1/8 .. 8/8
      case GX_CA_RASA: {
        if (stage.channelId == GX_COLOR_ZERO || stage.channelId == GX_COLOR_NULL) return true;
        if (stage.channelId != GX_COLOR0A0 && stage.channelId != GX_COLOR1A1 && stage.channelId != GX_ALPHA0 &&
            stage.channelId != GX_ALPHA1) {
          return false; // bump alpha
        }
        if (sc.tevSwapTable[stage.tevSwapRas].alpha != GX_CH_ALPHA) return false;
        const u32 chan = (stage.channelId == GX_COLOR1A1 || stage.channelId == GX_ALPHA1) ? 1u : 0u;
        const auto& cca = sc.colorChannels[chan + GX_ALPHA0];
        return cca.matSrc == GX_SRC_REG && g_gxState.colorChannelState[chan + GX_ALPHA0].matColor[3] == 0.f;
      }
      default: return false; // texture alpha
      }
    };
    const auto& pass = stage.alphaPass;
    const auto& op = stage.alphaOp;
    const bool cOne = pass.c == GX_CA_KONST && stage.kaSel == GX_TEV_KASEL_1;
    const bool lerpZero = (isZero(pass.a) || cOne) && (isZero(pass.b) || isZero(pass.c));
    const bool result = (op.op == GX_TEV_ADD || op.op == GX_TEV_SUB) && op.bias == GX_TB_ZERO && isZero(pass.d) &&
                        lerpZero;
    if (op.outReg > GX_TEVREG2) return false;
    zero[op.outReg] = result;
  }
  return zero[sc.tevStages[sc.tevStageCount - 1].alphaOp.outReg];
}

// [MP6] MP6_CLEAR_FOLD=0 turns this off. The first draw of a pass that began
// by clearing colour and alpha, when it provably fills the whole target with
// one constant colour, is not drawn: its colour becomes the clear's.
//  - Coverage: a quad (4 direct positions) whose corners, through the
//    position matrix, the projection the shader uses and the viewport, form
//    a rectangle that holds the whole target, inside the depth range, facing
//    a way the cull mode keeps, under a scissor that holds the target.
//  - Constant: one TEV stage writing PREV whose colour and alpha are each one
//    of its inputs unchanged (lerp terms that vanish, no bias, scale 1), the
//    inputs registers, konstants, 0, 1, or a channel's material register with
//    lighting off; values on the 8-bit grid, so the clear stores the same
//    bytes the draw would. No fog, no indirect stage.
//  - Exact: the alpha test passes it; depth compare off, or ALWAYS without
//    update; blending off, logic copy, or factors that come to (1, 0) for its
//    alpha; dst alpha replaces the alpha when set. Only the channels the draw
//    writes are taken. Not with motion or material targets or a foreground
//    capture (they would see the draw).
// MP6: Hu3DShadowExec's background quad after every shadow copy (one
// full-screen fill per frame per shadow, Party mode's menu and the boards).
static bool clear_fold_enabled() {
  static const bool enabled = [] {
    const char* env = std::getenv("MP6_CLEAR_FOLD");
    return env == nullptr || env[0] != '0';
  }();
  return enabled;
}
static uint64_t sClearFolds = 0;

// One TEV colour/alpha input as a constant; false when it is not one.
static bool fold_channel(const ShaderConfig& sc, const TevStage& stage, bool alpha, Vec4<float>& out) {
  const u32 chan = (stage.channelId == GX_COLOR1A1 || stage.channelId == GX_COLOR1 || stage.channelId == GX_ALPHA1) ? 1u : 0u;
  if (stage.channelId == GX_COLOR_ZERO || stage.channelId == GX_COLOR_NULL) {
    out = {0.f, 0.f, 0.f, 0.f};
    return true;
  }
  if (stage.channelId != GX_COLOR0A0 && stage.channelId != GX_COLOR1A1) return false;
  if (sc.tevSwapTable[stage.tevSwapRas] != TevSwap{}) return false;
  const auto& cc = sc.colorChannels[chan];
  const auto& ca = sc.colorChannels[chan + GX_ALPHA0];
  if (cc.lightingEnabled || ca.lightingEnabled || cc.matSrc != GX_SRC_REG || ca.matSrc != GX_SRC_REG) return false;
  const auto& c = g_gxState.colorChannelState[chan].matColor;
  const auto& a = g_gxState.colorChannelState[chan + GX_ALPHA0].matColor;
  out = {c[0], c[1], c[2], a[3]};
  (void)alpha;
  return true;
}

static bool fold_konst_fraction(u32 sel, float& out) {
  if (sel > 7) return false;
  out = float(8 - sel) / 8.f;
  return true;
}

static bool fold_color_arg(const ShaderConfig& sc, const TevStage& stage, GXTevColorArg arg, Vec4<float>& v) {
  const auto& regs = g_gxState.colorRegs;
  const auto rgb = [&](const Vec4<float>& c) { v = {c[0], c[1], c[2], 0.f}; };
  const auto aaa = [&](float a) { v = {a, a, a, 0.f}; };
  switch (arg) {
  case GX_CC_CPREV: rgb(regs[0]); return true;
  case GX_CC_APREV: aaa(regs[0][3]); return true;
  case GX_CC_C0: rgb(regs[1]); return true;
  case GX_CC_A0: aaa(regs[1][3]); return true;
  case GX_CC_C1: rgb(regs[2]); return true;
  case GX_CC_A1: aaa(regs[2][3]); return true;
  case GX_CC_C2: rgb(regs[3]); return true;
  case GX_CC_A2: aaa(regs[3][3]); return true;
  case GX_CC_ONE: aaa(1.f); return true;
  case GX_CC_HALF: aaa(0.5f); return true;
  case GX_CC_ZERO: aaa(0.f); return true;
  case GX_CC_RASC:
  case GX_CC_RASA: {
    Vec4<float> ras;
    if (!fold_channel(sc, stage, false, ras)) return false;
    if (arg == GX_CC_RASC) rgb(ras);
    else aaa(ras[3]);
    return true;
  }
  case GX_CC_KONST: {
    const u32 sel = stage.kcSel;
    float f;
    if (fold_konst_fraction(sel, f)) {
      aaa(f);
      return true;
    }
    if (sel >= GX_TEV_KCSEL_K0 && sel <= GX_TEV_KCSEL_K3) {
      rgb(g_gxState.kcolors[sel - GX_TEV_KCSEL_K0]);
      return true;
    }
    if (sel >= GX_TEV_KCSEL_K0_R && sel <= GX_TEV_KCSEL_K3_A) {
      aaa(g_gxState.kcolors[sel & 3u][(sel - GX_TEV_KCSEL_K0_R) >> 2]);
      return true;
    }
    return false;
  }
  default: return false; // texture
  }
}

static bool fold_alpha_arg(const ShaderConfig& sc, const TevStage& stage, GXTevAlphaArg arg, float& v) {
  const auto& regs = g_gxState.colorRegs;
  switch (arg) {
  case GX_CA_APREV: v = regs[0][3]; return true;
  case GX_CA_A0: v = regs[1][3]; return true;
  case GX_CA_A1: v = regs[2][3]; return true;
  case GX_CA_A2: v = regs[3][3]; return true;
  case GX_CA_ZERO: v = 0.f; return true;
  case GX_CA_RASA: {
    Vec4<float> ras;
    if (!fold_channel(sc, stage, true, ras)) return false;
    v = ras[3];
    return true;
  }
  case GX_CA_KONST: {
    const u32 sel = stage.kaSel;
    if (fold_konst_fraction(sel, v)) return true;
    if (sel >= GX_TEV_KASEL_K0_R && sel <= GX_TEV_KASEL_K3_A) {
      v = g_gxState.kcolors[sel & 3u][(sel - GX_TEV_KASEL_K0_R) >> 2];
      return true;
    }
    return false;
  }
  default: return false; // texture
  }
}

// d + lerp(a, b, c) (or d - lerp) when it is one of its inputs unchanged.
static bool fold_combine(float a, float b, float c, float d, GXTevOp op, float& out) {
  float lerp;
  if (c == 0.f) lerp = a;
  else if (c == 1.f) lerp = b;
  else if (a == 0.f && b == 0.f) lerp = 0.f;
  else return false;
  if (op == GX_TEV_ADD) {
    if (d != 0.f && lerp != 0.f) return false;
    out = d + lerp;
  } else if (op == GX_TEV_SUB) {
    if (lerp != 0.f) return false;
    out = d;
  } else {
    return false;
  }
  // On the 8-bit grid: the clear stores what the draw would.
  const float scaled = out * 255.f;
  return out >= 0.f && out <= 1.f && std::abs(scaled - std::round(scaled)) < 1e-4f;
}

static bool fold_tev_constant(const ShaderConfig& sc, Vec4<float>& out) {
  if (sc.tevStageCount != 1 || sc.numIndStages != 0 || sc.fogType != GX_FOG_NONE || sc.lineMode != 0) return false;
  const auto& stage = sc.tevStages[0];
  const auto& co = stage.colorOp;
  const auto& ao = stage.alphaOp;
  if (co.outReg != GX_TEVPREV || ao.outReg != GX_TEVPREV || co.bias != GX_TB_ZERO || ao.bias != GX_TB_ZERO ||
      co.scale != GX_CS_SCALE_1 || ao.scale != GX_CS_SCALE_1) {
    return false;
  }
  Vec4<float> a, b, c, d;
  if (!fold_color_arg(sc, stage, stage.colorPass.a, a) || !fold_color_arg(sc, stage, stage.colorPass.b, b) ||
      !fold_color_arg(sc, stage, stage.colorPass.c, c) || !fold_color_arg(sc, stage, stage.colorPass.d, d)) {
    return false;
  }
  for (int i = 0; i < 3; ++i) {
    if (!fold_combine(a[i], b[i], c[i], d[i], co.op, out[i])) return false;
  }
  float aa, ab, ac, ad;
  if (!fold_alpha_arg(sc, stage, stage.alphaPass.a, aa) || !fold_alpha_arg(sc, stage, stage.alphaPass.b, ab) ||
      !fold_alpha_arg(sc, stage, stage.alphaPass.c, ac) || !fold_alpha_arg(sc, stage, stage.alphaPass.d, ad)) {
    return false;
  }
  return fold_combine(aa, ab, ac, ad, ao.op, out[3]);
}

static bool fold_compare(GXCompare comp, u32 value, u32 ref) {
  switch (comp) {
  case GX_NEVER: return false;
  case GX_LESS: return value < ref;
  case GX_EQUAL: return value == ref;
  case GX_LEQUAL: return value <= ref;
  case GX_GREATER: return value > ref;
  case GX_NEQUAL: return value != ref;
  case GX_GEQUAL: return value >= ref;
  case GX_ALWAYS: return true;
  }
  return false;
}

static bool fold_alpha_test_passes(const AlphaCompare& ac, float alpha) {
  const u32 value = static_cast<u32>(std::lround(alpha * 255.f));
  const bool a = fold_compare(ac.comp0, value, ac.ref0), b = fold_compare(ac.comp1, value, ac.ref1);
  switch (ac.op) {
  case GX_AOP_AND: return a && b;
  case GX_AOP_OR: return a || b;
  case GX_AOP_XOR: return a != b;
  case GX_AOP_XNOR: return a == b;
  default: return false;
  }
}

// A blend factor's value for source alpha `a`; false when it reads the target.
static bool fold_blend_factor(GXBlendFactor f, float a, float& v) {
  switch (f) {
  case GX_BL_ZERO: v = 0.f; return true;
  case GX_BL_ONE: v = 1.f; return true;
  case GX_BL_SRCALPHA: v = a; return true;
  case GX_BL_INVSRCALPHA: v = 1.f - a; return true;
  default: return false;
  }
}

// Whether the quad g, through `model`, covers the whole target (see above).
static bool fold_geometry_covers(const FoldGeometry& g, const Mat3x4<float>& model) {
  if (!(g.viewport.width > 0.f && g.viewport.height > 0.f) || g.width == 0 || g.height == 0) return false;
  if (g.scissor.x > 0 || g.scissor.y > 0 || g.scissor.x + g.scissor.width < static_cast<int32_t>(g.width) ||
      g.scissor.y + g.scissor.height < static_cast<int32_t>(g.height)) {
    return false;
  }
  double wx[4], wy[4];
  const Vec4<float>* rows[3] = {&model.m0, &model.m1, &model.m2};
  for (int i = 0; i < 4; ++i) {
    double v[4] = {0., 0., 0., 1.};
    for (int r = 0; r < 3; ++r) {
      const auto& row = *rows[r];
      v[r] = double(row[0]) * g.pos[i][0] + double(row[1]) * g.pos[i][1] + double(row[2]) * g.pos[i][2] + row[3];
    }
    double c[4];
    for (int r = 0; r < 4; ++r) {
      const auto& row = g.clip[r];
      c[r] = double(row[0]) * v[0] + double(row[1]) * v[1] + double(row[2]) * v[2] + double(row[3]) * v[3];
    }
    if (!(c[3] > 0.)) return false;
    // Inside the depth range 0..w; on its edge only exactly (float and double agree there).
    if (!(c[2] >= 0. && c[2] <= c[3])) return false;
    if ((c[2] != 0. && c[2] < 1e-6 * c[3]) || (c[2] != c[3] && c[2] > c[3] * (1. - 1e-6))) return false;
    wx[i] = g.viewport.left + (c[0] / c[3] + 1.) * 0.5 * g.viewport.width;
    wy[i] = g.viewport.top + (1. - c[1] / c[3]) * 0.5 * g.viewport.height;
  }
  const double minX = std::min({wx[0], wx[1], wx[2], wx[3]}), maxX = std::max({wx[0], wx[1], wx[2], wx[3]});
  const double minY = std::min({wy[0], wy[1], wy[2], wy[3]}), maxY = std::max({wy[0], wy[1], wy[2], wy[3]});
  constexpr double eps = 1e-3;
  // An axis-aligned rectangle: each corner on a side, all four corners
  // distinct, v0/v2 and v1/v3 diagonal (the two triangles 012, 230 cover it).
  int corner[4];
  for (int i = 0; i < 4; ++i) {
    const bool left = std::abs(wx[i] - minX) <= eps, right = std::abs(wx[i] - maxX) <= eps;
    const bool top = std::abs(wy[i] - minY) <= eps, bottom = std::abs(wy[i] - maxY) <= eps;
    if (left == right || top == bottom) return false;
    corner[i] = (right ? 1 : 0) | (bottom ? 2 : 0);
  }
  if ((corner[0] ^ corner[2]) != 3 || (corner[1] ^ corner[3]) != 3 || corner[0] == corner[1]) return false;
  if (minX > eps || minY > eps || maxX < g.width - eps || maxY < g.height - eps) return false;
  // GX: clockwise on screen (positive area with y down) is the front.
  double area = 0.;
  for (int i = 0; i < 4; ++i) area += wx[i] * wy[(i + 1) & 3] - wx[(i + 1) & 3] * wy[i];
  switch (g.cull) {
  case GX_CULL_NONE: return area != 0.;
  case GX_CULL_BACK: return area > 0.;
  case GX_CULL_FRONT: return area < 0.;
  default: return false;
  }
}

// Reads the draw's four direct positions.
static bool fold_positions(GXVtxFmt fmt, const u8* verts, u32 vtxSize, std::array<std::array<float, 3>, 4>& out) {
  if (g_gxState.vtxDesc[GX_VA_POS] != GX_DIRECT) return false;
  const auto& vtxFmt = g_gxState.vtxFmts[fmt];
  u32 offset = 0;
  for (int i = GX_VA_PNMTXIDX; i < GX_VA_POS; ++i) {
    switch (g_gxState.vtxDesc[i]) {
    case GX_NONE: break;
    case GX_DIRECT:
      if (i == GX_VA_PNMTXIDX) return false; // a matrix per vertex
      offset += comp_type_size(static_cast<GXAttr>(i), vtxFmt.attrs[i].type) *
                comp_cnt_count(static_cast<GXAttr>(i), vtxFmt.attrs[i].cnt);
      break;
    default: return false;
    }
  }
  const auto& attr = vtxFmt.attrs[GX_VA_POS];
  const u32 components = comp_cnt_count(GX_VA_POS, attr.cnt);
  const u32 size = comp_type_size(GX_VA_POS, attr.type);
  if ((components != 2 && components != 3) || offset + components * size > vtxSize) return false;
  const float scale = attr.type == GX_F32 ? 1.f : 1.f / float(1u << attr.frac);
  for (u32 v = 0; v < 4; ++v) {
    const u8* at = verts + v * vtxSize + offset;
    for (u32 axis = 0; axis < 3; ++axis) {
      float value = 0.f;
      if (axis < components) {
        const u8* p = at + axis * size;
        switch (attr.type) {
        case GX_U8: value = float(p[0]) * scale; break;
        case GX_S8: value = float(static_cast<s8>(p[0])) * scale; break;
        case GX_U16: value = float(u16(p[0] << 8 | p[1])) * scale; break;
        case GX_S16: value = float(static_cast<s16>(u16(p[0] << 8 | p[1]))) * scale; break;
        case GX_F32: value = read_f32(p, true); break;
        default: return false;
        }
      }
      if (!std::isfinite(value)) return false;
      out[v][axis] = value;
    }
  }
  return true;
}

// The draw folded into the pending clear, or false (draw it).
static bool clear_fold(GXPrimitive prim, GXVtxFmt fmt, const u8* verts, u16 vtxCount, u32 vtxSize) {
  if (!clear_fold_enabled() || vtxCount != 4 || (prim != GX_QUADS && prim != GX_TRIANGLEFAN)) return false;
  if (!gfx::current_pass_clear_pending() || gfx::recording_motion_pass() || gfx::recording_material_pass()) {
    return false;
  }
  const auto& config = get_pipeline_config(prim, fmt);
  const auto& sc = config.shaderConfig;
  if (config.depthCompare && (config.depthFunc != GX_ALWAYS || config.depthUpdate)) return false;
  Vec4<float> color;
  if (!fold_tev_constant(sc, color) || !fold_alpha_test_passes(sc.alphaCompare, color[3])) return false;
  const bool dstAlpha = config.alphaUpdate && config.dstAlpha != UINT32_MAX;
  switch (config.blendMode) {
  case GX_BM_NONE: break;
  case GX_BM_LOGIC:
    if (config.blendOp != GX_LO_COPY) return false;
    break;
  case GX_BM_BLEND: {
    float s, d;
    if (dstAlpha || !fold_blend_factor(config.blendFacSrc, color[3], s) ||
        !fold_blend_factor(config.blendFacDst, color[3], d) || s != 1.f || d != 0.f) {
      return false;
    }
  } break;
  default: return false;
  }
  if (dstAlpha) color[3] = float(config.dstAlpha) / 255.f;

  FoldGeometry g;
  if (g_gxState.currentPnMtx >= MaxPnMtx || !fold_positions(fmt, verts, vtxSize, g.pos)) return false;
  auto proj = viewport_clip_projection(g_gxState.proj);
  if constexpr (UseReversedZ) {
    proj.m2 = proj.m2 * Vec4{-1.f, -1.f, -1.f, -1.f};
  } else {
    proj.m2 = proj.m2 + proj.m3;
  }
  Mat4x4<float> plain;
  const auto jittered = motion::jitter_projection(proj, plain);
  if (std::memcmp(&jittered, &proj, sizeof(proj)) != 0) return false; // sub-pixel jitter moves the edges
  g.slot = g_gxState.currentPnMtx;
  g.model = g_gxState.pnMtx[g.slot].pos;
  g.clip = proj;
  g.viewport = gfx::current_viewport();
  g.scissor = gfx::current_scissor();
  const auto size = gfx::get_render_target_size();
  g.width = size.x;
  g.height = size.y;
  g.cull = g_gxState.cullMode;
  if (!fold_geometry_covers(g, g.model)) return false;
  if (g_retainRecording) retained_note_fold(g);
#ifndef AURORA_PLAYER_BUILD
  // MP6_CLEAR_FOLD_CONTROL=1: fold to magenta instead (a control: the frames
  // a check compares must then differ wherever the fold shows).
  static const bool control = [] {
    const char* env = std::getenv("MP6_CLEAR_FOLD_CONTROL");
    return env != nullptr && env[0] == '1';
  }();
  if (control) color = {1.f, 0.f, 1.f, color[3]};
#endif
  gfx::fold_into_pass_clear(color, config.colorUpdate, config.alphaUpdate);
  // Nothing may join a command before it as if it had this state.
  sMergeBarrier = true;
  g_gxState.stateDirty = true;
  sShadowLast = {};
  sRepeatKey = {};
#ifndef AURORA_PLAYER_BUILD
  if (++sClearFolds % 1000 == 1 && gfx::draw_times_enabled()) {
    std::fprintf(stderr, "[MP6-GPU-DRAWS] draws folded into a clear: %llu\n", (unsigned long long)sClearFolds);
  }
#endif
  return true;
}

// Draw command handler - parses vertices inline and caches results

static void draw_prim(GXPrimitive prim, GXVtxFmt fmt, u16 vtxCount, const u8* data, u32& pos, u32 size) {
  ZoneScoped;
  u32 vtxSize;
  if (g_gxState.lastVtxFmt == fmt)
    LIKELY { vtxSize = g_gxState.lastVtxSize; }
  else
    UNLIKELY { vtxSize = calculate_last_vtx_size(fmt); }

  const uint64_t totalVtxBytes = static_cast<uint64_t>(vtxCount) * vtxSize;
  if (pos > size || totalVtxBytes > size - pos)
    UNLIKELY { handle_draw_overrun(totalVtxBytes, data, pos, size); }
  const u32 vertexPos = pos;
  pos += static_cast<u32>(totalVtxBytes);
  if (skipping_draws()) return resolve_skipped_draw_textures(prim, fmt); // the state it was drawn with stays as set
  vtxCount = drawable_vertex_count(prim, vtxCount);
  if (vtxCount == 0) return;

  auto* lastDraw = gfx::get_last_draw_command<DrawData>();
  const bool capture = sForeground.needs_draw();
  DrawBoundsScope drawBoundsScope;
  // With a box for every draw, primitives join whatever the boxes say (see
  // the merge below). Without, only a certified array's box, which joins itself.
  const bool ownBoxes = draw_bounds_enabled();
  if (!ownBoxes) sDrawBounds = g_gxState.positionBounds;
  const bool compatible = lastDraw != nullptr && lastDraw->mergeable && lastDraw->vtxFmt == fmt &&
                          prim != GX_LINES && prim != GX_LINESTRIP && prim != GX_POINTS &&
                          lastDraw->vtxCount + static_cast<u32>(vtxCount) <= 0xFFFFu &&
                          (ownBoxes || (!lastDraw->positionBounds.count && !sDrawBounds.count) ||
                           lastDraw->positionBounds == sDrawBounds) &&
                          (!capture || sForeground.can_extend(*lastDraw));
  // After a piece rejected before it was prepared, nothing joins the older
  // draw unprepared: the rejected piece may have changed the state.
  bool canMerge = compatible && !g_gxState.stateDirty && !sEarlyRejectRun;
  motion::note_draw_vertices(data + vertexPos, vtxCount * vtxSize);
  if (!canMerge && early_reject(prim, fmt, data + vertexPos, vtxCount, vtxSize, capture)) return;
  // [MP6] MP6_CLEAR_FOLD: a full-screen constant first draw becomes the clear.
  if (!canMerge && !capture && clear_fold(prim, fmt, data + vertexPos, vtxCount, vtxSize)) return;

  // [MP6] State was set since the last draw. Resolve it before the vertices
  // are placed: when it comes to the same pipeline, textures and uniform
  // values, the draw continues the last one after all.
  // One instance: most calls here are primitives that need none.
  static PreparedDraw prepared;
  // Not while a retained region records: whether two draws prepare equal
  // follows the pose (their matrices), and a reuse at another pose would
  // re-emit the merged draw with one matrix for both.
  const bool isPrepared = !canMerge && compatible && late_merge_enabled() && !g_retainRecording;
  if (isPrepared) {
    prepare_gx_draw(prepared, prim, fmt, 0);
    canMerge = same_draw_state(prepared, *lastDraw);
    if (canMerge && repeat_drop_enabled() &&
        repeats_last_draw(prepared, *lastDraw, prim, data + vertexPos, vtxCount, vtxSize)) {
      // Nothing to add: the command before already drew exactly this.
#ifndef AURORA_PLAYER_BUILD
      if (++sRepeatDrops % 1000 == 1 && gfx::draw_times_enabled()) {
        std::fprintf(stderr, "[MP6-GPU-DRAWS] repeated draws dropped: %llu\n", (unsigned long long)sRepeatDrops);
      }
#endif
      return;
    }
  }

  // Push raw vertex data to buffer. Merged draws must remain byte-contiguous with the previous range.
  gfx::Range vertRange = gfx::push_verts(data + vertexPos, vtxCount * vtxSize, canMerge ? 0 : 4);

  // Try to merge with previous draw call
  if (canMerge) {
    // Only if the previous draw call was a single instance draw (no lines/points handling)
    u32 numIndices = 0;
    gfx::Range idxRange;
    const bool hadIndexRange = lastDraw->idxRange.size != 0;
    const bool generatePrevious = lastDraw->indexCount == 0 && prim != GX_TRIANGLES;
    const u32 previousIndices = generatePrevious ? index_count(GX_TRIANGLES, static_cast<u16>(lastDraw->vtxCount)) : 0;
    const u32 currentIndices = (lastDraw->indexCount != 0 || generatePrevious) ? index_count(prim, vtxCount) : 0;
    const u32 generatedIndices = previousIndices + currentIndices;
    if (generatedIndices != 0) {
      const auto reservation = gfx::reserve_indices(generatedIndices * sizeof(u16), hadIndexRange ? 0 : 4);
      if (reservation.data != nullptr) {
        auto* out = reinterpret_cast<u16*>(reservation.data);
        if (generatePrevious) {
          lastDraw->indexCount = write_idx_buffer(out, GX_TRIANGLES, 0, static_cast<u16>(lastDraw->vtxCount));
          out += lastDraw->indexCount;
        }
        if (lastDraw->indexCount != 0) {
          numIndices = write_idx_buffer(out, prim, static_cast<u16>(lastDraw->vtxCount), vtxCount);
        }
        idxRange = reservation.range;
      }
    }
    CHECK(lastDraw->vertRange.offset + lastDraw->vertRange.size == vertRange.offset,
          "Non-consecutive vertex ranges ({} < {})", lastDraw->vertRange.offset + lastDraw->vertRange.size,
          vertRange.offset);
    if (hadIndexRange) {
      CHECK(lastDraw->idxRange.offset + lastDraw->idxRange.size == idxRange.offset,
            "Non-consecutive index ranges ({} < {})", lastDraw->idxRange.offset + lastDraw->idxRange.size,
            idxRange.offset);
    }
    lastDraw->vertRange.size += vertRange.size;
    if (lastDraw->idxRange.size == 0) {
      lastDraw->idxRange = idxRange;
    } else {
      lastDraw->idxRange.size += idxRange.size;
    }
    lastDraw->vtxCount += vtxCount;
    lastDraw->indexCount += numIndices;
    sRepeatKey = {};
    if (ownBoxes) join_draw_bounds(*lastDraw, fmt, data + vertexPos, vtxCount, vtxSize);
    if (capture) sForeground.extend(*lastDraw);
#ifndef AURORA_PLAYER_BUILD
    ++gfx::g_mergedDrawCallCount;
#endif
    note_efb_depth_write();
    return;
  }

  if (ownBoxes) start_draw_bounds(fmt, data + vertexPos, vtxCount, vtxSize);
  if (isPrepared) set_draw_vertex_start(prepared, vertRange.offset);
  handle_draw_unmerged(prim, fmt, vtxCount, vertRange, isPrepared ? &prepared : nullptr);
  sRepeatKey = {vertRange.offset, vtxCount, prim};
}


// [MP6] While draw_resident prepares a draw whose arrays are all resident:
// their ranges in the resident vertex heap, by attribute (size 0 = not set).
static const gfx::Range* sResidentArrayRanges = nullptr;

// [MP6] Set while draw_resident pushes its draw (resident.hpp); Full when its
// arrays are resident too.
static bool sResidentDraw = false;
static bool sResidentFullDraw = false;

// Sets sKnownBox for a resident draw whose positions come from a static
// resident array of its own geometry (see ResidentBox).
static void known_resident_box(u32 handle, const resident::Entry& entry, u32 cpuOffset, u32 vertexCount, u32 vtxSize,
                               GXVtxFmt fmt, const u8* verts) {
  const auto posType = g_gxState.vtxDesc[GX_VA_POS];
  if (entry.stale.load(std::memory_order_relaxed) || (posType != GX_INDEX8 && posType != GX_INDEX16)) return;
  const auto& bound = g_gxState.arrays[GX_VA_POS];
  bool own = false;
  for (const auto& array : entry.arrays) {
    if (array.attr == static_cast<u32>(GX_VA_POS) && array.key == bound.data && bound.size <= array.size) {
      own = true;
      break;
    }
  }
  if (!own) return;
  // What draw_position_bounds reads besides the bytes: the matrix-index and
  // position descriptors, the position format and the array's layout.
  u32 layout = 0;
  for (int i = GX_VA_PNMTXIDX; i <= GX_VA_POS; ++i) layout = layout << 2 | (static_cast<u32>(g_gxState.vtxDesc[i]) & 3);
  const auto& posFmt = g_gxState.vtxFmts[fmt].attrs[GX_VA_POS];
  layout = layout << 4 | (static_cast<u32>(posFmt.type) & 15);
  layout = layout << 4 | (static_cast<u32>(posFmt.cnt) & 15);
  layout = layout << 1 | (bound.le ? 1u : 0u);
  layout = layout << 1 | (bound.stride == 12 ? 1u : 0u);
  const u32 slot =
      (handle * 0x9E3779B1u ^ cpuOffset * 0x85EBCA77u ^ vertexCount * 0xC2B2AE3Du) & (sResidentBoxes.size() - 1);
  auto& box = sResidentBoxes[slot];
  if (box.handle != handle || box.cpuOffset != cpuOffset || box.vertexCount != vertexCount || box.vtxSize != vtxSize ||
      box.layout != layout || box.array != bound.data || box.arraySize != bound.size) {
    box = {};
    box.box = draw_position_bounds(fmt, verts, vertexCount, vtxSize);
    box.handle = handle;
    box.cpuOffset = cpuOffset;
    box.vertexCount = vertexCount;
    box.vtxSize = vtxSize;
    box.layout = layout;
    box.array = bound.data;
    box.arraySize = bound.size;
  }
  sKnownBox = &box;
  sKnownVerts = verts;
}

// [MP6] GX2_DRAW_RESIDENT: draw_prim for geometry already on the GPU. The
// CPU copy stands in for the stream's vertex bytes wherever draw_prim reads
// them (early rejection, bounds, motion pairing); the vertex and index ranges
// are the resident heaps', so nothing is copied into the frame's streams.
static void draw_resident(u32 handle, u32 vertexStart, u32 cpuOffset, u32 vertexCount, u32 firstIndex,
                          u32 indexCount, u16 residentCommand) {
  ZoneScoped;
  constexpr GXVtxFmt fmt = GX_VTXFMT0;
  if (indexCount == 0) return;
  if (skipping_draws()) return resolve_skipped_draw_textures(GX_TRIANGLES, fmt);
  const auto entry = resident::find(handle);
  const u32 vtxSize = g_gxState.lastVtxFmt == fmt ? g_gxState.lastVtxSize : calculate_last_vtx_size(fmt);
  if (!entry || vtxSize == 0 || vertexStart % 4 != 0 || indexCount % 3 != 0 ||
      uint64_t{cpuOffset} + uint64_t{vertexCount} * vtxSize > entry->bytes.size() ||
      vertexStart > entry->bytes.size() || uint64_t{firstIndex} + indexCount > entry->indexCount) {
    static bool warned = false;
    if (!warned) {
      warned = true;
      Log.warn("GX2_DRAW_RESIDENT: handle {:x} does not match the draw (vertex size {}); skipped", handle, vtxSize);
    }
    return;
  }
  const u8* verts = entry->bytes.data() + cpuOffset;
  const bool capture = sForeground.needs_draw();
  DrawBoundsScope drawBoundsScope;
  const bool ownBoxes = draw_bounds_enabled();
  if (!ownBoxes) sDrawBounds = g_gxState.positionBounds;
  struct KnownBoxScope {
    ~KnownBoxScope() {
      sKnownBox = nullptr;
      sKnownVerts = nullptr;
    }
  } knownBoxScope;
  known_resident_box(handle, *entry, cpuOffset, vertexCount, vtxSize, fmt, verts);
  motion::note_draw_vertices(verts, vertexCount * vtxSize);
  if (early_reject(GX_TRIANGLES, fmt, verts, vertexCount, vtxSize, capture)) return;
  // A retained recording may hold this draw: its vertex and index ranges are
  // in the resident heaps, which no reuse rebases (offsets match the
  // recording) and which never change under a live handle (geometry is only
  // appended, and released geometry is retired after RetireAfter collects).
  // Its uniforms, matrices and motion offsets are the recording's own bytes.
  if (ownBoxes) start_draw_bounds(fmt, verts, vertexCount, vtxSize);
  static PreparedDraw prepared;
  const u32 heapVertexStart = static_cast<u32>(entry->vertexOffset) + vertexStart;
  // The bound arrays, when every one is a resident array of this geometry
  // that the game has not rewritten: the draw then reads nothing from the
  // frame's streams at all.
  std::array<gfx::Range, GX_VA_MAX_ATTR> arrayRanges{};
  bool residentArrays = !entry->arrays.empty() && !entry->stale.load(std::memory_order_relaxed);
  for (int i = GX_VA_POS; residentArrays && i <= GX_VA_TEX7; ++i) {
    if (g_gxState.vtxDesc[i] != GX_INDEX8 && g_gxState.vtxDesc[i] != GX_INDEX16) continue;
    const auto& bound = g_gxState.arrays[i];
    residentArrays = false;
    for (const auto& array : entry->arrays) {
      // A frame-thread snapshot standing in for the array (bound.source()) holds
      // the same bytes while no flush has marked the geometry stale.
      if (array.attr == static_cast<u32>(i) && array.key == bound.data && bound.size <= array.size) {
        arrayRanges[i] = {static_cast<u32>(entry->vertexOffset + array.offset), array.size};
        residentArrays = true;
        break;
      }
    }
  }
#ifndef AURORA_PLAYER_BUILD
  resident::note_draw(residentArrays);
#endif
  sResidentArrayRanges = residentArrays ? arrayRanges.data() : nullptr;
  prepare_gx_draw(prepared, GX_TRIANGLES, fmt, heapVertexStart);
  sResidentArrayRanges = nullptr;
  sResidentFullDraw = residentArrays;
  const gfx::Range vertRange{heapVertexStart, vertexCount * vtxSize};
  const gfx::Range idxRange{static_cast<u32>(entry->indexOffset) + firstIndex * 4u, indexCount * 4u};
  draw_bounds_before_push();
  sResidentDraw = true;
  finish_gx_draw(prepared, GX_TRIANGLES, fmt, static_cast<u16>(std::min<u32>(vertexCount, 0xFFFFu)), vertRange,
                 idxRange, indexCount, firstIndex == 0 && indexCount == entry->msaa.count ? &entry->msaa : nullptr,
                 residentCommand);
  sResidentDraw = false;
  sResidentFullDraw = false;
  draw_bounds_after_push();
}

static void handle_draw(u8 cmd, const u8* data, u32& pos, u32 size, bool bigEndian) {
  GXVtxFmt fmt = static_cast<GXVtxFmt>(cmd & CP_VAT_MASK);
  GXPrimitive prim = static_cast<GXPrimitive>(cmd & CP_OPCODE_MASK);

  ASSERT(pos <= size && size - pos >= 2, "draw vtxCount read overrun");
  u16 vtxCount = read_u16(data + pos, bigEndian);
  pos += 2;

  draw_prim(prim, fmt, vtxCount, data, pos, size);
}

static void handle_draw_unmerged(GXPrimitive prim, GXVtxFmt fmt, u16 vtxCount, gfx::Range vertRange,
                                 const PreparedDraw* prepared) {
  ZoneScoped;
  u32 numIndices = 0;
  gfx::Range idxRange;

  if (prim != GX_TRIANGLES) {
    ZoneScopedN("write idx buffer");
    numIndices = index_count(prim, vtxCount);
    if (numIndices != 0) {
      const auto reservation = gfx::reserve_indices(numIndices * sizeof(u16), 4);
      if (reservation.data != nullptr) {
        numIndices = write_idx_buffer(reinterpret_cast<u16*>(reservation.data), prim, 0, vtxCount);
        idxRange = reservation.range;
      } else {
        numIndices = 0;
      }
    }
  }

  draw_bounds_before_push();
  if (prepared != nullptr) {
    finish_gx_draw(*prepared, prim, fmt, vtxCount, vertRange, idxRange, numIndices);
  } else {
    push_gx_draw(prim, fmt, vtxCount, vertRange, idxRange, numIndices);
  }
  draw_bounds_after_push();
}

// The ready specialized pipeline found for get_pipeline_config's current value.
static struct {
  gfx::PipelineRef ref{};
  uint64_t generation = 0;
  uint64_t configSerial = 0;
  uint64_t maskPass = 0;
  ShaderInfo info{};
  bool opaque = false;
  bool valid = false;
} sDrawPipeline;

// MP6_DRAW_PIPELINE_VERIFY=1: every reused pipeline is looked up again and
// must match; the counts print at exit.
#ifndef AURORA_PLAYER_BUILD
static bool draw_pipeline_verify() {
  static const bool on = [] {
    const char* env = std::getenv("MP6_DRAW_PIPELINE_VERIFY");
    return env != nullptr && env[0] == '1';
  }();
  return on;
}
#else
static constexpr bool draw_pipeline_verify() { return false; }
#endif

static bool same_shader_info(const ShaderInfo& a, const ShaderInfo& b) {
  return a.sampledTexCoords == b.sampledTexCoords && a.sampledTextures == b.sampledTextures &&
         a.sampledKColors == b.sampledKColors && a.sampledColorChannels == b.sampledColorChannels &&
         a.loadsTevReg == b.loadsTevReg && a.writesTevReg == b.writesTevReg && a.usesPTTexMtx == b.usesPTTexMtx &&
         a.usesTexMtx == b.usesTexMtx && a.indexAttr == b.indexAttr && a.usedIndStages == b.usedIndStages &&
         a.sampledIndTextures == b.sampledIndTextures && a.usedIndTexMtxs == b.usedIndTexMtxs &&
         a.uniformSize == b.uniformSize && a.usesFog == b.usesFog && a.lightingEnabled == b.lightingEnabled &&
         a.compactMatrices == b.compactMatrices && a.lineMode == b.lineMode && a.waterFloats == b.waterFloats;
}

static void verify_draw_pipeline(const PipelineConfig& config, gfx::PipelineRef reused, const ShaderInfo& info) {
  static uint64_t checked = 0, mismatched = 0;
  if (checked == 0) {
    std::atexit([] {
      std::fprintf(stderr, "[MP6-DRAW-PIPELINE] verify: %llu reused, %llu mismatched\n",
                   static_cast<unsigned long long>(checked), static_cast<unsigned long long>(mismatched));
    });
  }
  ShaderInfo fresh{};
  bool uber = false;
  const auto ref = gfx::gx_mask_pass_id() ? gfx::offscreen_gx_pipeline(config, fresh, uber)
                                          : gfx::find_gx_pipeline(config, fresh, uber);
  ++checked;
  if (uber || ref != reused || !same_shader_info(fresh, info)) {
    ++mismatched;
  }
}

// gfx::find_gx_pipeline for the config get_pipeline_config just returned.
// Consecutive draws with the same config (only matrices, colours or geometry
// changed) reuse the previous draw's ready specialized pipeline instead of
// hashing the multi-kilobyte config again. An ubershader result is never
// reused: its specialized pipeline may be ready by the next draw.
static gfx::PipelineRef find_draw_pipeline(const PipelineConfig& config, ShaderInfo& info, bool& uber, bool opaque) {
  // Only reuse a speculative R8 pipeline within the pass which registered
  // it for fallback. Ordinary offscreen draws share the EFB lookup.
  const uint64_t maskPass = gfx::gx_mask_pass_id();
  const uint64_t generation = gfx::gx_ready_pipeline_generation();
  if (sDrawPipeline.valid && sDrawPipeline.configSerial == sConfigMemo.serial &&
      sDrawPipeline.generation == generation && sDrawPipeline.maskPass == maskPass && sDrawPipeline.opaque == opaque) {
    uber = false;
    info = sDrawPipeline.info;
    if (draw_pipeline_verify()) {
      verify_draw_pipeline(config, sDrawPipeline.ref, info);
    }
    return sDrawPipeline.ref;
  }
  const auto pipeline = maskPass ? gfx::offscreen_gx_pipeline(config, info, uber)
                                 : gfx::find_gx_pipeline(config, info, uber);
  sDrawPipeline = {.ref = pipeline, .generation = generation, .configSerial = sConfigMemo.serial,
                   .maskPass = maskPass, .info = info, .opaque = opaque, .valid = !uber};
  return pipeline;
}

static void attach_gx_position_bounds(DrawData& draw, const ShaderConfig& config, bool uber) {
  if (!sDrawBounds.count || config.lineMode || config.attrs[GX_VA_PNMTXIDX].attrType != GX_NONE) return;
  const auto& position = config.attrs[GX_VA_POS];
  const bool indexed = (position.attrType == GX_INDEX16 || position.attrType == GX_INDEX8) &&
                       position.compType == GX_F32 && position.cnt == 3 && position.le && position.stride == 12;
  const bool immediate = position.attrType == GX_DIRECT && position.compType == GX_F32 &&
                         (position.cnt == 3 || position.cnt == 2);
  if (!indexed && !immediate) return;

  // The GX shader's shared prefix precedes projection and position matrices.
  // Specialized rigid geometry packs the active position matrix in slot zero.
  // An uber draw with a different active slot lacks a contiguous matrix pair.
  if (uber && g_gxState.currentPnMtx != 0) return;
  draw.clipMatrixOffset = 32 + MaxIndexAttr * sizeof(uint32_t) + (uber ? 16 : 0);
  draw.positionBounds = sDrawBounds;
  if (!sDrawBoundsVisible) test_position_bounds(draw);
}

// The frustum test for the draw's box under the current matrices.
static void test_position_bounds(DrawData& draw) {
  if (gfx::gx_position_cull_enabled() && g_gxState.currentPnMtx < MaxPnMtx) {
    // FIFO decoding already applied the frame interpolation pose. Use the CPU
    // transform and the same projection jitter as both GX shader variants.
    const auto proj = viewport_clip_projection(g_gxState.proj);
    Mat4x4<float> plain;
    const auto clip = motion::jitter_projection(proj, plain);
    const auto& pose = g_gxState.pnMtx[g_gxState.currentPnMtx].pos;
    std::array<float, 28> matrices;
    static_assert(sizeof(clip) + sizeof(pose) == sizeof(matrices));
    std::memcpy(matrices.data(), &clip, sizeof(clip));
    std::memcpy(matrices.data() + 16, &pose, sizeof(pose));
    draw.clipRejected = gfx::gx_certified_frustum_reject(draw.positionBounds, matrices, gfx::current_viewport(),
                                                         gfx::current_scissor(), &sRejectPlanes);
  }
}

// A new draw: its first piece's box, else the one certified for its array.
static void start_draw_bounds(GXVtxFmt fmt, const u8* verts, u32 count, u32 vtxSize) {
  if (sDrawBoundsVisible) return;
  sDrawBounds = draw_position_bounds(fmt, verts, count, vtxSize);
  if (sDrawBounds.count == 0) sDrawBounds = g_gxState.positionBounds;
}

// A piece joins the newest draw.
static void join_draw_bounds(DrawData& last, GXVtxFmt fmt, const u8* verts, u32 count, u32 vtxSize) {
  if (last.positionBounds.count == 0) return;
  // A draw is made of hundreds of strips and fans. One that is off the
  // screen so far stays rejected only while every piece is: this piece
  // is tested on its own (same state, so the same matrices) and its box
  // joins the draw's, which an interpolated frame tests again. A draw
  // that is visible normally needs no further box. Offscreen shadow
  // filters and coverage seeds need every piece, including merged strips.
  DrawData piece{};
  if (last.clipRejected && &last == sRejectedDraw && indexes_rejected_array()) {
    // Its whole array is beyond the planes: so is this piece, unseen.
    piece.positionBounds = sRejectedArrayBounds;
    piece.clipRejected = true;
  } else if (last.clipRejected) {
    piece.positionBounds = draw_position_bounds(fmt, verts, count, vtxSize);
    if (piece.positionBounds.count != 0) {
      if (&last == sRejectedDraw) {
        // Beyond the planes the draw was rejected by: a few multiplications.
        piece.clipRejected = gfx::gx_box_beyond_planes(piece.positionBounds, sRejectPlanes);
      } else {
        test_position_bounds(piece);
        sRejectedDraw = piece.clipRejected ? &last : nullptr;
      }
    }
  }
  const bool keep = gfx::gx_keep_visible_bounds();
  if (keep && !last.clipRejected) piece.positionBounds = draw_position_bounds(fmt, verts, count, vtxSize);
  if (piece.clipRejected || (keep && piece.positionBounds.count)) {
    last.clipRejected = piece.clipRejected;
    for (unsigned axis = 0; axis < 3; ++axis) {
      last.positionBounds.min[axis] = std::min(last.positionBounds.min[axis], piece.positionBounds.min[axis]);
      last.positionBounds.max[axis] = std::max(last.positionBounds.max[axis], piece.positionBounds.max[axis]);
    }
    last.positionBounds.count += piece.positionBounds.count;
  } else {
    last.positionBounds = {};
    last.clipMatrixOffset = 0;
    last.clipRejected = false;
  }
}

static void draw_bounds_before_push() { sRejectPlanes.count = 0; }

static void draw_bounds_after_push() {
  // The planes belong to the draw just pushed, when its own test set them.
  const auto* pushed = gfx::get_last_draw_command<DrawData>();
  sRejectedDraw = pushed != nullptr && pushed->clipRejected && sRejectPlanes.count != 0 ? pushed : nullptr;
  sRejectedArray = nullptr;
  if (sRejectedDraw != nullptr) {
    const auto type = g_gxState.vtxDesc[GX_VA_POS];
    const auto& array = g_gxState.arrays[GX_VA_POS];
    if ((type == GX_INDEX8 || type == GX_INDEX16) && array.data != nullptr && array.le && array.stride == 12 &&
        array.size >= 12 && array.size % 12 == 0) {
      const auto whole = whole_position_bounds(array);
      if (gfx::gx_box_beyond_planes(whole, sRejectPlanes)) {
        sRejectedArray = array.data;
        sRejectedArrayBytes = array.source();
        sRejectedArraySize = array.size;
        sRejectedArrayBounds = whole;
      }
    }
  }
}

#ifndef AURORA_PLAYER_BUILD
// MP6_DRAW_CENSUS=1: what separates each GX draw from the one before it,
// printed every 600 calls of the frame counter below.
static bool draw_census_enabled() {
  static const bool enabled = [] {
    const char* env = std::getenv("MP6_DRAW_CENSUS");
    return env != nullptr && env[0] == '1';
  }();
  return enabled;
}

static void draw_census(const PreparedDraw& draw) {
  static PreparedDraw last{};
  static std::vector<u8> lastUniform;
  static uint64_t total, pipe, tex, size, same, startOnly, arrays, other;
  static std::array<uint64_t, 64> blocks{};
  static uint64_t otherMatrixOnly;
  const u8* bytes = sUniformShadow[sShadowCurrent].data();
  if (draw.uniformRange.size == 0) return;
  ++total;
  if (draw.pipeline != last.pipeline) {
    ++pipe;
  } else if (draw.bindGroups.textureBindGroup != last.bindGroups.textureBindGroup) {
    ++tex;
  } else if (draw.uniformRange.size != lastUniform.size()) {
    ++size;
  } else {
    const u32 n = static_cast<u32>(lastUniform.size());
    const u32 prefix = 32 + MaxIndexAttr * 4;
    bool diffStart = std::memcmp(bytes, lastUniform.data(), 4) != 0;
    bool diffArrays = std::memcmp(bytes + 32, lastUniform.data() + 32, MaxIndexAttr * 4) != 0;
    bool diffHead = std::memcmp(bytes + 4, lastUniform.data() + 4, 28) != 0;
    bool diffRest = n > prefix && std::memcmp(bytes + prefix, lastUniform.data() + prefix, n - prefix) != 0;
    if (!diffArrays && !diffHead && !diffRest) {
      ++(diffStart ? startOnly : same);
    } else if (!diffHead && !diffRest) {
      ++arrays;
    } else {
      ++other;
      bool pastMatrices = false;
      for (u32 at = prefix; at < n; at += 16) {
        if (std::memcmp(bytes + at, lastUniform.data() + at, std::min<u32>(16, n - at)) != 0) {
          ++blocks[std::min<u32>(at / 16, 63)];
          // compact layout: projection 80..144, position 144..192
          if (at >= 192) pastMatrices = true;
        }
      }
      if (!pastMatrices && !diffHead) ++otherMatrixOnly;
    }
  }
  last = draw;
  lastUniform.assign(bytes, bytes + draw.uniformRange.size);
  if (total % 200000 == 0) {
    std::fprintf(stderr,
                 "[MP6-DRAW-CENSUS] draws=%llu pipeline=%llu texture=%llu size=%llu identical=%llu startOnly=%llu "
                 "arraysOnly=%llu other=%llu (matrixOnly=%llu)\n",
                 (unsigned long long)total, (unsigned long long)pipe, (unsigned long long)tex,
                 (unsigned long long)size, (unsigned long long)same, (unsigned long long)startOnly,
                 (unsigned long long)arrays, (unsigned long long)other, (unsigned long long)otherMatrixOnly);
    std::fprintf(stderr, "[MP6-DRAW-CENSUS] blocks:");
    for (u32 i = 0; i < 64; ++i) {
      if (blocks[i] * 50 > other) std::fprintf(stderr, " %u=%llu", i * 16, (unsigned long long)blocks[i]);
    }
    std::fprintf(stderr, "\n");
  }
}
#endif

// A common HSF material multiplies its texture alpha by one, tests the
// result, then blends with source alpha. A shadow stage may forward PREV.a.
// Prove this from the combiner, not from the model or texture name.
static bool passes_texture_alpha(const PipelineConfig& config) {
  const auto& sc = config.shaderConfig;
  if (!config.colorUpdate || !config.depthCompare || !config.depthUpdate || config.msaaSamples != 1 ||
      config.sampleMask || config.shadowMask || config.dstAlpha != UINT32_MAX || config.blendMode != GX_BM_BLEND ||
      config.blendFacSrc != GX_BL_SRCALPHA || config.blendFacDst != GX_BL_INVSRCALPHA ||
      sc.motionVectors || sc.materialMode || sc.waterProfile || sc.lineMode || sc.numIndStages ||
      sc.tevStageCount == 0 || sc.tevStageCount > MaxTevStages || !fold_alpha_test_passes(sc.alphaCompare, 1.f)) {
    return false;
  }
  const auto& first = sc.tevStages[0];
  if (first.texMapId >= MaxTextures || resolve_tev_texcoord(sc, first.texCoordId) == GX_TEXCOORD_NULL ||
      first.tevSwapTex >= MaxTevSwap || sc.tevSwapTable[first.tevSwapTex].alpha != GX_CH_ALPHA) return false;
  for (u32 i = 0; i < sc.tevStageCount; ++i) {
    const auto& stage = sc.tevStages[i];
    const auto& op = stage.alphaOp;
    const auto& pass = stage.alphaPass;
    if (op.op != GX_TEV_ADD || op.bias != GX_TB_ZERO || op.scale != GX_CS_SCALE_1 ||
        op.outReg != GX_TEVPREV || pass.a != GX_CA_ZERO) return false;
    if (i == 0) {
      if (pass.b != GX_CA_TEXA || pass.c != GX_CA_KONST || stage.kaSel != GX_TEV_KASEL_1 ||
          pass.d != GX_CA_ZERO) return false;
    } else if (pass.b != GX_CA_ZERO || pass.c != GX_CA_ZERO || pass.d != GX_CA_APREV) {
      return false;
    }
  }
  return true;
}

// Texture data can change without invalidating the combiner memo. Recheck
// the resolved image for every candidate. Only the immutable RGBA8 view is
// certified, never a 2D replacement, an EFB copy or a stale binding.
static const PipelineConfig& draw_variant(const PipelineConfig& config, bool& resolved) {
  static uint64_t serial = UINT64_MAX;
  static bool candidate = false;
  static ShaderInfo sampled{};
  static PipelineConfig opaque{};
  if (serial != sConfigMemo.serial) {
    serial = sConfigMemo.serial;
    candidate = passes_texture_alpha(config);
    if (candidate) {
      sampled = build_shader_info(config.shaderConfig);
      candidate = sampled.sampledTextures.test(config.shaderConfig.tevStages[0].texMapId);
      opaque = config;
      opaque.shaderConfig.alphaCompare = {};
      opaque.blendMode = GX_BM_NONE;
      opaque.blendFacSrc = GX_BL_ONE;
      opaque.blendFacDst = GX_BL_ZERO;
    }
  }
  if (!candidate || g_gxState.projType == GX_ORTHOGRAPHIC || gfx::is_offscreen() || sForeground.needs_draw()) {
    return config;
  }
  resolve_sampled_textures(sampled);
  resolved = true;
  const auto& image = g_gxState.textures[config.shaderConfig.tevStages[0].texMapId];
  return image && image.ref->opaqueAlpha ? opaque : config;
}

// Everything a draw needs besides its vertices and indices.
static void prepare_gx_draw(PreparedDraw& out, GXPrimitive prim, GXVtxFmt fmt, u32 vtxStart) {
  BindGroupRanges& ranges = out.ranges;
  ranges = {};
  for (int i = GX_VA_POS; i <= GX_VA_TEX7; ++i) {
    if (g_gxState.vtxDesc[i] != GX_INDEX8 && g_gxState.vtxDesc[i] != GX_INDEX16) {
      continue;
    }
    if (sResidentArrayRanges != nullptr) {
      ranges.vaRanges[i - GX_VA_POS] = sResidentArrayRanges[i];
      if (i == GX_VA_POS) motion::note_resident_pos(sResidentArrayRanges[i].offset);
      continue;
    }
    auto& array = g_gxState.arrays[i];
    const bool needsUpload = array.cachedRange.size == 0;
    if (needsUpload) {
      array.cachedRange = stage_vertex_array(array.data, array.source(), array.size);
    }
    ranges.vaRanges[i - GX_VA_POS] = array.cachedRange;
    if (i == GX_VA_POS) {
      // Motion still pairs the same logical upload ordinal after a rebind.
      motion::note_pos_array(array.data, array.source(), array.size, array.cachedRange, needsUpload);
    }
  }

  const auto& base = get_pipeline_config(prim, fmt);
  bool resolved = false;
  const auto& config = draw_variant(base, resolved);
  out.config = &config;
  // A pipeline that isn't built yet draws through the ubershader this frame
  // (ubershader.hpp), with its config packed into the uniform block.
  out.pipeline = find_draw_pipeline(config, out.info, out.uber, &config != &base);
  if (!resolved) resolve_sampled_textures(out.info);
  out.bindGroups = build_bind_groups(out.info);
  out.uniformRange = out.uber ? (note_uber_draw(), build_uber_uniform(config.shaderConfig, out.info, vtxStart, ranges))
                              : build_uniform(out.info, vtxStart, ranges);
}

// MP6_DRAW_LATE_MERGE=0: every draw that follows a state change stays its own.
static bool late_merge_enabled() {
  static const bool enabled = [] {
    const char* env = std::getenv("MP6_DRAW_LATE_MERGE");
    return env == nullptr || env[0] != '0';
  }();
  return enabled;
}

uint8_t* uniform_shadow(uint32_t capacity) noexcept {
  auto& copy = sUniformShadow[sShadowCurrent];
  if (copy.size() < capacity) copy.resize(capacity);
  return copy.data();
}

// Whether a prepared draw would be drawn exactly as `last` was, from the
// vertices that follow it. The first uniform word is the vertex start.
static bool same_draw_state(const PreparedDraw& prepared, const DrawData& last) {
  const u32 size = prepared.uniformRange.size;
  // Something else may have used the streams since (a culled draw, another
  // pass, a reused recording): the new vertices must directly follow.
  if (sMergeBarrier || last.vertRange.offset + last.vertRange.size != gfx::frame_vertex_end() ||
      (last.idxRange.size != 0 && last.idxRange.offset + last.idxRange.size != gfx::frame_index_end())) {
    return false;
  }
  if (prepared.uber || size <= 4 || size != last.uniformRange.size || prepared.pipeline != last.pipeline ||
      prepared.bindGroups.textureBindGroup != last.bindGroups.textureBindGroup ||
      last.dstAlpha != g_gxState.dstAlpha) {
    return false;
  }
  // The copy must be of that very draw's block.
  if (last.uniformRange.offset != sShadowLast.offset || size != sShadowLast.size) return false;
  const u8* mine = sUniformShadow[sShadowCurrent].data();
  const u8* theirs = sUniformShadow[1 - sShadowCurrent].data();
  return std::memcmp(mine + 4, theirs + 4, size - 4) == 0;
}

static void set_draw_vertex_start(const PreparedDraw& prepared, u32 vtxStart) {
  if (prepared.uniformRange.size < 4) return;
  if (u8* bytes = gfx::frame_uniform_data(prepared.uniformRange.offset)) std::memcpy(bytes, &vtxStart, 4);
}

#ifdef _WIN32
// An extra background sample at a shared edge can change the color
// of a model or displace a texture lookup. Keep each sample in its
// original position, with one depth test and color write. Reuse the
// shader, vertices and uniforms of the logical draw.
static void draw_resident_samples(const DrawData& draw, const PipelineConfig& config, bool uber) {
  auto part = config;
  auto isolated = draw;
  for (unsigned i = 0; i < 4; ++i) {
    part.sampleMask = static_cast<uint8_t>(1u << i);
    isolated.pipeline = gfx::find_gx_masked_pipeline(part, uber);
    gfx::push_draw_command(isolated);
  }
}

// Long strips of small triangles can still expose the background with
// the individual sample masks. Submit them in order, up to 128 triangles
// at a time. Adjacent parts need distinct uniform bindings. Reusing a
// single offset reproduced the same edge changes as the undivided run.
static constexpr u32 MaxRangeIndices = 128u * 3u;
static void draw_resident_ranges(const DrawData& draw, gfx::Range alternate) {
  for (u32 first = 0, part = 0; first < draw.indexCount; ++part) {
    const u32 count = std::min<u32>(draw.indexCount - first, MaxRangeIndices);
    DrawData range = draw;
    range.idxRange = {draw.idxRange.offset + first * 4u, count * 4u};
    range.indexCount = count;
    if (part & 1u) range.uniformRange = alternate;
    gfx::push_draw_command(range);
    first += count;
  }
}
#endif

// Only reorder complete RGB replacements with the same write masks. If
// depth is equal, the later LEQUAL draw wins over the earlier LESS draw.
// It still wins if drawn first, because the surface then fails LESS.
static WaterOrder water_order(const PipelineConfig& config, bool surface) {
  const auto& sc = config.shaderConfig;
  if (!config.depthCompare || !config.depthUpdate || !config.colorUpdate || config.alphaUpdate ||
      config.blendMode != GX_BM_NONE || config.dstAlpha != UINT32_MAX || config.msaaSamples != 1 ||
      config.sampleMask || config.shadowMask || sc.alphaCompare || sc.motionVectors || sc.materialMode || sc.lineMode) {
    return WaterOrder::Fixed;
  }
  if (surface && config.depthFunc == GX_LESS) return WaterOrder::Surface;
  if (!surface && config.depthFunc == GX_LEQUAL) return WaterOrder::Occluder;
  return WaterOrder::Fixed;
}

#ifndef AURORA_PLAYER_BUILD
static uint64_t sAlphaDeadDraws = 0;
#endif
static void finish_gx_draw(const PreparedDraw& prepared, GXPrimitive prim, GXVtxFmt fmt, u16 vtxCount,
                           gfx::Range vertRange, gfx::Range idxRange, u32 numIndices,
                           const resident::MsaaDraw* msaa, u16 residentCommand) {
#ifndef AURORA_PLAYER_BUILD
  // Check mode: the draw keeps its place, under its own tag (a tag also keeps
  // it from merging with its neighbours), and the tag goes back afterwards.
  struct CheckTag {
    bool active = false;
    uint32_t saved = 0;
    ~CheckTag() {
      if (active) gfx::set_draw_tag(saved);
    }
  } checkTag;
#endif
  if (alpha_dead_enabled() && !sForeground.needs_draw() && alpha_test_kills_all(prepared.config->shaderConfig)) {
#ifndef AURORA_PLAYER_BUILD
    if (alpha_dead_mode() == 2) {
      checkTag.active = true;
      checkTag.saved = gfx::draw_tag();
      gfx::set_draw_tag(gfx::AlphaDeadCheckTag);
    } else {
#endif
      // Not recorded. Nothing may join the command before it as if this one
      // had the same state, so the next draw is prepared on its own.
      sMergeBarrier = true;
      g_gxState.stateDirty = true;
      sShadowLast = {};
#ifndef AURORA_PLAYER_BUILD
      if (++sAlphaDeadDraws % 1000 == 1 && gfx::draw_times_enabled()) {
        std::fprintf(stderr, "[MP6-GPU-DRAWS] alpha-dead draws dropped: %llu\n", (unsigned long long)sAlphaDeadDraws);
      }
#endif
      return;
#ifndef AURORA_PLAYER_BUILD
    }
#endif
  }
  sMergeBarrier = false;
#ifndef AURORA_PLAYER_BUILD
  if (draw_census_enabled() && !prepared.uber) draw_census(prepared);
#endif
  // This draw's block is now the one to compare the next against.
  if (prepared.uber) {
    sShadowLast = {};
  } else {
    sShadowLast = prepared.uniformRange;
    sShadowCurrent ^= 1;
  }
  note_efb_depth_write();
  const auto& config = *prepared.config;
  const auto& ranges = prepared.ranges;
  const bool uber = prepared.uber;

  uint32_t instanceCount = 1;
  if (prim == GX_LINES) {
    instanceCount = vtxCount / 2;
  } else if (prim == GX_LINESTRIP) {
    instanceCount = vtxCount - 1;
  } else if (prim == GX_POINTS) {
    instanceCount = vtxCount;
  }
  DrawData draw{
      .pipeline = prepared.pipeline,
      .vertRange = vertRange,
      .idxRange = idxRange,
      .uniformRange = prepared.uniformRange,
      .vtxCount = vtxCount,
      .indexCount = numIndices,
      .instanceCount = instanceCount,
      .bindGroups = prepared.bindGroups,
      .dstAlpha = g_gxState.dstAlpha,
      .vtxFmt = fmt,
      .mergeable = !sResidentDraw && prim != GX_LINES && prim != GX_LINESTRIP && prim != GX_POINTS,
  };
  draw.resident = sResidentDraw ? (sResidentFullDraw ? 2 : 1) : 0;
  draw.depthWrite = config.depthCompare && config.depthUpdate ? 1 : 0; // as the pipeline (gx.cpp)
  draw.depthTest = config.depthCompare ? 1 : 0;
  if (!uber && g_gxState.projType != GX_ORTHOGRAPHIC && !sForeground.needs_draw() && !gfx::is_offscreen()) {
    draw.waterOrder = water_order(config, prepared.info.waterFloats != 0);
  }
  attach_gx_position_bounds(draw, config.shaderConfig, uber);
  if (msaa && config.msaaSamples == 4 && !gfx::is_offscreen() && !sForeground.needs_draw() &&
      config.colorUpdate && !config.shaderConfig.motionVectors && !config.shaderConfig.materialMode) {
    if (msaa->end != 0) {
      // Keep one set of uniforms, bounds and motion data for the whole run.
      for (u32 first = 0; first < numIndices;) {
        const u32 end = first < msaa->begin ? msaa->begin : first < msaa->end ? first + 3 : numIndices;
        DrawData part = draw;
        part.idxRange = {idxRange.offset + first * 4u, (end - first) * 4u};
        part.indexCount = end - first;
        gfx::push_draw_command(part);
        first = end;
      }
      return;
    }
    if (draw.depthWrite && config.depthFunc == GX_LEQUAL) {
      // Run the original alpha test in both passes. Color is blended once.
      // Use the original draw while either pipeline needs a different shader.
      auto depth = config;
      depth.colorUpdate = depth.alphaUpdate = false;
      auto color = config;
      color.depthUpdate = false;
      ShaderInfo info{};
      bool depthUber = false, colorUber = false;
      DrawData prepass = draw;
      prepass.pipeline = gfx::find_gx_pipeline(depth, info, depthUber);
      auto colorPipeline = gfx::find_gx_pipeline(color, info, colorUber);
      if (depthUber == uber && colorUber == uber) {
        gfx::push_draw_command(prepass);
        draw.pipeline = colorPipeline;
        draw.depthWrite = 0;
      }
    }
  }
#ifdef _WIN32
  if (residentCommand == GX2_DRAW_RESIDENT_RANGES && numIndices > MaxRangeIndices &&
      config.msaaSamples == 4 && !config.shaderConfig.motionVectors && !gfx::is_offscreen()) {
    // Pack the second copy with the same layout and vertex base. The
    // original draw still owns the bounds, motion and foreground replay.
    const auto alternate = uber ? build_uber_uniform(config.shaderConfig, prepared.info, vertRange.offset, ranges)
                                : build_uniform(prepared.info, vertRange.offset, ranges);
    draw_resident_ranges(draw, alternate);
  } else if (residentCommand == GX2_DRAW_RESIDENT_SAMPLES && config.msaaSamples == 4 && !gfx::is_offscreen()) {
    draw_resident_samples(draw, config, uber);
  } else
#else
  (void)residentCommand;
#endif
  {
    gfx::push_draw_command(draw);
  }
  // Foreground capture belongs to the logical draw, once.
  if (!sForeground.needs_draw()) return;

  auto coverage = config;
  const bool erase = coverage.depthCompare && coverage.depthUpdate;
  if (!foreground_pipeline(coverage, erase)) return;
  ShaderInfo coverageInfo{};
  bool coverageUber = false;
  DrawData saved = draw;
  saved.pipeline = gfx::find_gx_pipeline(coverage, coverageInfo, coverageUber);
  // The alternate shader only changes motion outputs and alpha comparison.
  // Specialized shaders bake the latter in, while uber draws store it in uniforms.
  if (coverageUber != uber || coverage.shaderConfig.motionVectors != config.shaderConfig.motionVectors ||
      (coverageUber && coverage.shaderConfig.alphaCompare != config.shaderConfig.alphaCompare)) {
    saved.uniformRange = coverageUber ? (note_uber_draw(), build_uber_uniform(coverage.shaderConfig, coverageInfo, vertRange.offset, ranges))
                                      : build_uniform(coverageInfo, vertRange.offset, ranges);
    saved.bindGroups = build_bind_groups(coverageInfo);
  }
  saved.positionBounds = {};
  saved.clipMatrixOffset = 0;
  saved.clipRejected = false;
  attach_gx_position_bounds(saved, coverage.shaderConfig, coverageUber);
  saved.dstAlpha = coverage.colorUpdate ? UINT32_MAX : 255;
  saved.mergeable = false;
  sForeground.append(saved, draw.uniformRange.offset, config.msaaSamples);
}

static void push_gx_draw(GXPrimitive prim, GXVtxFmt fmt, u16 vtxCount, gfx::Range vertRange, gfx::Range idxRange,
                         u32 numIndices) {
  static PreparedDraw prepared;
  prepare_gx_draw(prepared, prim, fmt, vertRange.offset);
  finish_gx_draw(prepared, prim, fmt, vtxCount, vertRange, idxRange, numIndices);
}

std::string read_string(const u8* data, u32& pos, u32 size, bool bigEndian) {
  CHECK(pos + 2 <= size, "Aurora string length read overrun");
  const u16 length = read_u16(data + pos, bigEndian);
  pos += 2;

  CHECK(pos + length <= size, "Aurora string read overrun");
  std::string str(reinterpret_cast<const char*>(data) + pos, length);
  pos += length;
  return str;
}

void handle_aurora(const u8* data, u32& pos, u32 size, bool bigEndian) {
  ZoneScoped;
  ASSERT(pos <= size && size - pos >= 2, "Aurora cmd read overrun");
  u16 subCmd = read_u16(data + pos, bigEndian);
  pos += 2;

  // Setting of vertex array bases.
  if (subCmd == GX_AURORA_LOAD_VIEWPORT_RENDER) {
    CHECK(pos + 24 <= size, "GX_AURORA_LOAD_VIEWPORT_RENDER read overrun");
    const f32 left = read_f32(data + pos, bigEndian);
    pos += 4;
    const f32 top = read_f32(data + pos, bigEndian);
    pos += 4;
    const f32 width = read_f32(data + pos, bigEndian);
    pos += 4;
    const f32 height = read_f32(data + pos, bigEndian);
    pos += 4;
    const f32 nearZ = read_f32(data + pos, bigEndian);
    pos += 4;
    const f32 farZ = read_f32(data + pos, bigEndian);
    pos += 4;
    set_render_viewport({
        .left = left,
        .top = top,
        .width = width,
        .height = height,
        .znear = nearZ,
        .zfar = farZ,
    });
  } else if (subCmd == GX_AURORA_LOAD_SCISSOR_RENDER || subCmd == GX2_SET_LOGICAL_SCISSOR) {
    CHECK(pos <= size && size - pos >= 16, "Aurora scissor read overrun");
    const int32_t left = static_cast<int32_t>(read_u32(data + pos, bigEndian));
    pos += 4;
    const int32_t top = static_cast<int32_t>(read_u32(data + pos, bigEndian));
    pos += 4;
    const int32_t width = static_cast<int32_t>(read_u32(data + pos, bigEndian));
    pos += 4;
    const int32_t height = static_cast<int32_t>(read_u32(data + pos, bigEndian));
    pos += 4;
    if (subCmd == GX2_SET_LOGICAL_SCISSOR) {
      // Wrapped extents are empty. The logical mapper adds signed endpoints.
      if (width < 0 || height < 0 || left > INT32_MAX - width || top > INT32_MAX - height)
        set_logical_scissor({0, 0, 0, 0});
      else
        set_logical_scissor({left, top, width, height});
    } else {
      set_render_scissor({left, top, width, height});
    }
  } else if (subCmd == GX_AURORA_LOAD_PROJECTION_FULL) {
    CHECK(pos + 64 <= size, "GX_AURORA_LOAD_PROJECTION_FULL read overrun");
    auto& proj = g_gxState.proj;
    for (int r = 0; r < 4; ++r) {
      for (int c = 0; c < 4; ++c) {
        proj[r][c] = read_f32(data + pos, bigEndian);
        pos += 4;
      }
    }
    g_gxState.stateDirty = true;
  } else if (subCmd == GX2_CERTIFY_POSITION_BOUNDS) {
    if (pos > size || size - pos < 28) {
      g_gxState.positionBounds = {};
      g_gxState.stateDirty = true;
      pos = size;
      return;
    }
    CertifiedPositionBounds bounds{};
    bounds.count = read_u32(data + pos, bigEndian);
    pos += 4;
    for (auto* values : {&bounds.min, &bounds.max}) {
      for (float& value : *values) {
        value = read_f32(data + pos, bigEndian);
        pos += 4;
      }
    }
    const auto& array = g_gxState.arrays[GX_VA_POS];
    const bool validArray = array.data && array.le && array.stride == 12 &&
                            bounds.count && uint64_t(bounds.count) * 12 == array.size;
    bool finite = validArray;
    for (unsigned axis = 0; axis < 3; ++axis) {
      finite = finite && std::isfinite(bounds.min[axis]) && std::isfinite(bounds.max[axis]) &&
               bounds.min[axis] <= bounds.max[axis];
    }
    g_gxState.positionBounds = finite ? bounds : CertifiedPositionBounds{};
  } else if (subCmd >= GX_AURORA_LOAD_ARRAYBASE && subCmd <= (GX_AURORA_LOAD_ARRAYBASE | 0x0f)) {
    CHECK(pos + 13 <= size, "GX_AURORA_LOAD_ARRAYBASE read overrun");
    u32 attrIdx = subCmd - GX_AURORA_LOAD_ARRAYBASE + GX_VA_POS;

    u64 arrayAddr = read_u64(data + pos, bigEndian);
    pos += 8;
    u32 arraySize = read_u32(data + pos, bigEndian);
    pos += 4;
    bool le = data[pos] == 1;
    pos += 1;

    if (attrIdx == GX_VA_POS && g_gxState.positionBounds.count) {
      g_gxState.positionBounds = {};
    }
    auto& array = g_gxState.arrays[attrIdx];
    const auto newData = reinterpret_cast<void*>(arrayAddr);
    const void* newBytes = array_source(newData, arraySize);
    if (array.data != newData || array.size != arraySize || array.le != le || array.source() != newBytes) {
      array.data = newData;
      array.bytes = newBytes;
      array.size = arraySize;
      if (array.le != le) {
        invalidate_vertex_fetch_layout(GX_MAX_VTXFMT);
        g_pipelineConfigDirty = true;
      }
      array.le = le;
      // Only drop the cached upload when the backing array actually changes.
      array.cachedRange = {};
      g_gxState.stateDirty = true;
    }
  } else if (subCmd == GX_AURORA_LOAD_TEXOBJ) {
    CHECK(pos + 34 <= size, "GX_AURORA_LOAD_TEXOBJ read overrun");
    const auto texMapId = data[pos];
    pos += 1;
    CHECK(texMapId < MaxTextures, "invalid texture map id {}", texMapId);
    auto& slot = g_gxState.loadedTextures[texMapId];
    slot.data = reinterpret_cast<const void*>(read_u64(data + pos, bigEndian));
    pos += 8;
    slot.mWidth = read_u32(data + pos, bigEndian);
    pos += 4;
    slot.mHeight = read_u32(data + pos, bigEndian);
    pos += 4;
    slot.mFormat = static_cast<GXTexFmt>(read_u32(data + pos, bigEndian));
    pos += 4;
    slot.tlut = static_cast<GXTlut>(read_u32(data + pos, bigEndian));
    pos += 4;
    if (data[pos] != 0) {
      slot.flags |= 1u;
    } else {
      slot.flags &= ~1u;
    }
    pos += 1;
    slot.texObjId = read_u32(data + pos, bigEndian);
    pos += 4;
    slot.texDataVersion = read_u32(data + pos, bigEndian);
    pos += 4;
    slot.set_no_cache(false); // Reset no-cache flag
    g_gxState.stateDirty = true;
  } else if (subCmd == GX_AURORA_LOAD_TLUT) {
    CHECK(pos + 23 <= size, "GX_AURORA_LOAD_TLUT read overrun");
    const auto idx = data[pos];
    pos += 1;
    CHECK(idx < MaxTluts, "invalid tlut slot {}", idx);
    auto& slot = g_gxState.loadedTluts[idx];
    slot.data = reinterpret_cast<const void*>(read_u64(data + pos, bigEndian));
    pos += 8;
    slot.format = static_cast<GXTlutFmt>(read_u32(data + pos, bigEndian));
    pos += 4;
    slot.numEntries = read_u16(data + pos, bigEndian);
    pos += 2;
    slot.tlutObjId = read_u32(data + pos, bigEndian);
    pos += 4;
    slot.tlutDataVersion = read_u32(data + pos, bigEndian);
    pos += 4;
    slot.set_no_cache(false); // Reset no-cache flag
    g_gxState.stateDirty = true;
  } else if (subCmd == GX2_SET_POLYGON_OFFSET) {
    CHECK(pos + 20 <= size, "GX2_SET_POLYGON_OFFSET read overrun");
    g_gxState.frontOffset = read_f32(data + pos, bigEndian);
    pos += 4;
    g_gxState.frontScale = read_f32(data + pos, bigEndian);
    pos += 4;
    g_gxState.backOffset = read_f32(data + pos, bigEndian);
    pos += 4;
    g_gxState.backScale = read_f32(data + pos, bigEndian);
    pos += 4;
    g_gxState.clamp = read_f32(data + pos, bigEndian);
    pos += 4;
    mark_pipeline_state_dirty();
  } else if (subCmd == GX_AURORA_LOAD_COPY_SRC) {
    CHECK(pos + 16 <= size, "GX_AURORA_LOAD_COPY_SRC read overrun");
    const int32_t left = static_cast<int32_t>(read_u32(data + pos, bigEndian));
    pos += 4;
    const int32_t top = static_cast<int32_t>(read_u32(data + pos, bigEndian));
    pos += 4;
    const int32_t width = static_cast<int32_t>(read_u32(data + pos, bigEndian));
    pos += 4;
    const int32_t height = static_cast<int32_t>(read_u32(data + pos, bigEndian));
    pos += 4;
    g_gxState.texCopySrc = {left, top, width, height};
  } else if (subCmd == GX_AURORA_LOAD_COPY_DST) {
    CHECK(pos + 13 <= size, "GX_AURORA_LOAD_COPY_DST read overrun");
    g_gxState.texCopyDstWidth = read_u32(data + pos, bigEndian);
    pos += 4;
    g_gxState.texCopyDstHeight = read_u32(data + pos, bigEndian);
    pos += 4;
    g_gxState.texCopyFmt = static_cast<GXTexFmt>(read_u32(data + pos, bigEndian));
    pos += 4;
    g_gxState.texCopyDstWide = true;
  } else if (subCmd == GX_AURORA_LOAD_COPY_DEST) {
    CHECK(pos + 8 <= size, "GX_AURORA_LOAD_COPY_DEST read overrun");
    g_gxState.texCopyDest = reinterpret_cast<const void*>(read_u64(data + pos, bigEndian));
    pos += 8;
  } else if (subCmd == GX2_SET_COVERAGE_BLEND_ALPHA) {
    CHECK(pos + 1 <= size, "GX2_SET_COVERAGE_BLEND_ALPHA read overrun");
    g_gxState.coverageBlendAlpha = data[pos++] != 0;
  } else if (subCmd == GX2_SET_EFB_COVERAGE_VIEWPORT) {
    CHECK(pos + 8 <= size, "GX2_SET_EFB_COVERAGE_VIEWPORT read overrun");
    const f32 offsetX = read_f32(data + pos, bigEndian);
    pos += 4;
    const f32 offsetY = read_f32(data + pos, bigEndian);
    pos += 4;
    if (gfx::is_offscreen()) {
      const auto vp = map_logical_viewport(g_gxState.logicalViewport, true);
      const auto scissor = map_logical_scissor(g_gxState.logicalScissor, true);
      set_render_viewport({
          .left = vp.left + offsetX,
          .top = vp.top + offsetY,
          .width = vp.width,
          .height = vp.height,
          .znear = vp.znear,
          .zfar = vp.zfar,
      });
      set_render_scissor({scissor.x, scissor.y, scissor.width, scissor.height});
    }
  } else if (subCmd == GX2_DRAW_RESIDENT || subCmd == GX2_DRAW_RESIDENT_SAMPLES ||
             subCmd == GX2_DRAW_RESIDENT_RANGES) {
    CHECK(pos + 24 <= size, "GX2_DRAW_RESIDENT read overrun");
    u32 values[6];
    for (u32& value : values) {
      value = read_u32(data + pos, bigEndian);
      pos += 4;
    }
    draw_resident(values[0], values[1], values[2], values[3], values[4], values[5], subCmd);
  } else if (subCmd == GX2_SET_MATERIAL) {
    CHECK(pos + 4 <= size, "GX2_SET_MATERIAL read overrun");
    const u32 handle = read_u32(data + pos, bigEndian);
    pos += 4;
    apply_material(handle);
  } else if (subCmd == GX2_SET_DRAW_TAG) {
    CHECK(pos + 4 <= size, "GX2_SET_DRAW_TAG read overrun");
#ifndef AURORA_PLAYER_BUILD
    gfx::set_draw_tag(read_u32(data + pos, bigEndian));
#endif
    pos += 4;
  } else if (subCmd == GX2_BEGIN_WATER) {
    static_assert(GX2_WATER_FLOATS == std::tuple_size_v<decltype(g_gxState.water)>);
    CHECK(pos < size, "Missing water profile");
    g_gxState.waterProfile = data[pos++];
    const auto count = GX2WaterFloatCount(g_gxState.waterProfile);
    CHECK(count && 4 * count <= size - pos, "Invalid GX2_BEGIN_WATER payload");
    for (u32 i = 0; i < count; ++i) {
      g_gxState.water[i] = read_f32(data + pos, bigEndian);
      pos += 4;
    }
    g_gxState.stateDirty = true;
    invalidate_pipeline_config();
  } else if (subCmd == GX2_END_WATER) {
    g_gxState.waterProfile = 0;
    g_gxState.stateDirty = true;
    invalidate_pipeline_config();
  } else if (subCmd == GX2_SET_MATERIAL_OUTPUT) {
    CHECK(pos + 2 <= size, "GX2_SET_MATERIAL_OUTPUT read overrun");
    const u16 bits = read_u16(data + pos, bigEndian);
    pos += 2;
    if (bits != g_gxState.materialOutput) {
      g_gxState.materialOutput = bits;
      invalidate_pipeline_config();
    }
  } else if (subCmd == GX2_SET_FOREGROUND_CAPTURE || subCmd == GX2_REPLAY_FOREGROUND_CAPTURE) {
    CHECK(pos + 4 <= size, "GX2 foreground scope read overrun");
    const u32 id = read_u32(data + pos, bigEndian);
    pos += 4;
    check_read_not_skipped("foreground capture");
    if (subCmd == GX2_SET_FOREGROUND_CAPTURE) sForeground.set_scope(id);
    else sForeground.replay(id);
  } else if (subCmd == GX2_MARK_FOREGROUND_CAPTURE) {
    CHECK(pos + 5 <= size, "GX2 foreground marker read overrun");
    const u32 id = read_u32(data + pos, bigEndian);
    pos += 4;
    check_read_not_skipped("foreground capture boundary");
    sForeground.boundary(id, data[pos++] != 0);
  } else if (subCmd == GX_AURORA_REQUEST_DEPTH_SNAPSHOT) {
    check_read_not_skipped("depth snapshot request");
    gfx::depth_peek::request_snapshot();
  } else if (subCmd == GX_AURORA_BEGIN_OFFSCREEN) {
    CHECK(pos + 8 <= size, "GX_AURORA_BEGIN_OFFSCREEN read overrun");
    const u32 width = read_u32(data + pos, bigEndian);
    pos += 4;
    const u32 height = read_u32(data + pos, bigEndian);
    pos += 4;
    check_read_not_skipped("offscreen target");
    gfx::begin_offscreen(width, height);
  } else if (subCmd == GX_AURORA_END_OFFSCREEN) {
    check_read_not_skipped("offscreen target end");
    gfx::end_offscreen();
  } else if (subCmd == GX_AURORA_SET_COPY_MIP_GEN) {
    CHECK(pos + 1 <= size, "GX_AURORA_SET_COPY_MIP_GEN read overrun");
    g_gxState.texCopyMipGen = (data[pos] & 1u) != 0;
    g_gxState.texCopySoften = static_cast<u8>(data[pos] >> 1);
    pos += 1;
  } else if (subCmd == GX_AURORA_DESTROY_FRAMEBUFFER_CACHE) {
    gfx::clear_offscreen_cache();
  } else if (subCmd == GX_AURORA_REPLAY_COPY_CLEAR) {
    CHECK(pos + 1 <= size, "GX_AURORA_REPLAY_COPY_CLEAR read overrun");
    const bool clear = data[pos] != 0;
    pos += 1;
    if (clear) {
      gfx::replay_copy_clear(g_gxState.colorUpdate, g_gxState.alphaUpdate, g_gxState.depthUpdate,
                             g_gxState.clearColor, clear_depth_value());
    }
  } else if (subCmd == GX_AURORA_DESTROY_TEXOBJ) {
    CHECK(pos + 4 <= size, "GX_AURORA_DESTROY_TEXOBJ read overrun");
    evict_texture_object(read_u32(data + pos, bigEndian));
    pos += 4;
  } else if (subCmd == GX_AURORA_DESTROY_TLUT) {
    CHECK(pos + 4 <= size, "GX_AURORA_DESTROY_TLUT read overrun");
    evict_tlut_object(read_u32(data + pos, bigEndian));
    pos += 4;
  } else if (subCmd == GX_AURORA_DESTROY_COPY_TEX) {
    CHECK(pos + 8 <= size, "GX_AURORA_DESTROY_COPY_TEX read overrun");
    evict_copy_texture(reinterpret_cast<const void*>(read_u64(data + pos, bigEndian)));
    pos += 8;
  } else if (subCmd == GX_AURORA_DRAW_SIZED) {
    ASSERT(pos <= size && size - pos >= 5, "GX_AURORA_DRAW_SIZED read overrun");
    u8 cmd = data[pos];
    pos += 1;
    u32 byteLen = read_u32(data + pos, bigEndian);
    pos += 4;
    ASSERT(byteLen <= size - pos, "GX_AURORA_DRAW_SIZED data overrun");
    GXVtxFmt fmt = static_cast<GXVtxFmt>(cmd & CP_VAT_MASK);
    GXPrimitive prim = static_cast<GXPrimitive>(cmd & CP_OPCODE_MASK);
    if (byteLen != 0) {
      u32 vtxSize;
      if (g_gxState.lastVtxFmt == fmt) {
        vtxSize = g_gxState.lastVtxSize;
      } else {
        vtxSize = calculate_last_vtx_size(fmt);
      }
      ASSERT(vtxSize != 0 && byteLen % vtxSize == 0,
             "GX_AURORA_DRAW_SIZED: {} bytes is not a whole number of size-{} vertices", byteLen, vtxSize);
      u32 vtxCount = byteLen / vtxSize;
      ASSERT(vtxCount <= 0xFFFF, "GX_AURORA_DRAW_SIZED: too many vertices ({})", vtxCount);
      draw_prim(prim, fmt, static_cast<u16>(vtxCount), data, pos, size);
    }
  } else if (subCmd == GX_AURORA_DRAW_INDEXED) {
    ZoneScopedN("DRAW_INDEXED");
    ASSERT(pos <= size && size - pos >= 7, "GX_AURORA_DRAW_INDEXED read overrun");
    const u8 cmd = data[pos];
    pos += 1;
    const u16 vtxCount = read_u16(data + pos, bigEndian);
    pos += 2;
    const u32 indexCount = read_u32(data + pos, bigEndian);
    pos += 4;
    const GXVtxFmt fmt = static_cast<GXVtxFmt>(cmd & CP_VAT_MASK);
    const GXPrimitive prim = static_cast<GXPrimitive>(cmd & CP_OPCODE_MASK);
    ASSERT(prim == GX_TRIANGLES, "GX_AURORA_DRAW_INDEXED: primitive must be GX_TRIANGLES, got {}",
           static_cast<u32>(prim));
    const uint64_t idxBytes = static_cast<uint64_t>(indexCount) * sizeof(u16);
    u32 vtxSize;
    if (g_gxState.lastVtxFmt == fmt) {
      vtxSize = g_gxState.lastVtxSize;
    } else {
      vtxSize = calculate_last_vtx_size(fmt);
    }
    const uint64_t totalVtxBytes = static_cast<uint64_t>(vtxCount) * vtxSize;
    ASSERT(idxBytes + totalVtxBytes <= size - pos, "GX_AURORA_DRAW_INDEXED data overrun");
    if (indexCount == 0 || vtxCount == 0 || skipping_draws()) {
      pos += static_cast<u32>(idxBytes + totalVtxBytes);
      if (indexCount != 0 && vtxCount != 0) resolve_skipped_draw_textures(prim, fmt);
      return;
    }
    // Validate the entire payload before either upload. The proven lengths
    // now fit the command's u32 byte range; index data stays host-endian.
    const gfx::Range idxRange = gfx::push_indices(data + pos, static_cast<u32>(idxBytes), 4);
    pos += static_cast<u32>(idxBytes);
    const gfx::Range vertRange = gfx::push_verts(data + pos, static_cast<u32>(totalVtxBytes), 4);
    motion::note_draw_vertices(data + pos, static_cast<u32>(totalVtxBytes));
    pos += static_cast<u32>(totalVtxBytes);
    if (indexCount != 0) {
      push_gx_draw(prim, fmt, vtxCount, vertRange, idxRange, indexCount);
    }
  } else if (subCmd == GX_AURORA_DEBUG_GROUP_PUSH) {
    auto label = read_string(data, pos, size, bigEndian);
    gfx::push_debug_group(std::move(label));
  } else if (subCmd == GX_AURORA_DEBUG_GROUP_POP) {
    pop_debug_group();
  } else if (subCmd == GX_AURORA_DEBUG_MARKER_INSERT) {
    auto label = read_string(data, pos, size, bigEndian);
    gfx::insert_debug_marker(std::move(label));
  }

  else {
    Log.error("Unknown Aurora subcommand: {:04X}", subCmd);
  }
}

} // namespace aurora::gx::fifo

// ---------------------------------------------------------------------------
// [MP6] Retained replay entry points (compat/aurora/windows/0006).
// ---------------------------------------------------------------------------
namespace aurora::gx::fifo {
// [MP6] Host hooks run between stream segments (aurora_gx_replay_stream_hooked).
struct ReplayHooks {
  const u32* offsets = nullptr;
  u32 count = 0;
  void (*fn)(u32 index, void* user) = nullptr;
  void* user = nullptr;
};
static ReplayHooks sHooks;

static void process_hooked(const u8* bytes, u32 size) {
  u32 at = 0;
  for (u32 i = 0; i < sHooks.count; ++i) {
    const u32 offset = std::min(sHooks.offsets[i], size);
    if (offset > at) process(bytes + at, offset - at, true);
    at = std::max(at, offset);
    sHooks.fn(i, sHooks.user);
  }
  if (size > at) process(bytes + at, size - at, true);
}

static bool hooks_match() {
  const auto& h = (*sRetainCur).hooks;
  return h.size() == sHooks.count &&
         (sHooks.count == 0 || std::memcmp(h.data(), sHooks.offsets, sHooks.count * sizeof(u32)) == 0);
}

#ifndef AURORA_PLAYER_BUILD
// MP6_RETAIN_WHY=1: which GXState members differ when a recording's start
// state does not match (diagnostics).
static void retained_state_census(const u8* recorded) {
  static const bool on = [] {
    const char* env = std::getenv("MP6_RETAIN_WHY");
    return env != nullptr && env[0] == '1';
  }();
  if (!on) return;
#define MP6_FIELD(name) {#name, offsetof(GXState, name), sizeof(GXState::name)}
  struct Field {
    const char* name;
    size_t offset, size;
  };
  static const Field fields[] = {
      MP6_FIELD(currentPnMtx), MP6_FIELD(proj), MP6_FIELD(fog), MP6_FIELD(colorRegs), MP6_FIELD(kcolors),
      MP6_FIELD(colorChannelConfig), MP6_FIELD(colorChannelState), MP6_FIELD(lights), MP6_FIELD(tevStages),
      MP6_FIELD(textures), MP6_FIELD(loadedTextures), MP6_FIELD(loadedTluts), MP6_FIELD(logicalViewport),
      MP6_FIELD(renderViewport), MP6_FIELD(ptTexMtxs), MP6_FIELD(tcgs), MP6_FIELD(texCoordScales),
      MP6_FIELD(vtxDesc), MP6_FIELD(vtxFmts), MP6_FIELD(indStages), MP6_FIELD(indTexMtxs), MP6_FIELD(arrays),
      MP6_FIELD(positionBounds), MP6_FIELD(texCopySrc), MP6_FIELD(texCopyDest), MP6_FIELD(copyTextures),
      MP6_FIELD(copyTextureCache), MP6_FIELD(stateDirty), MP6_FIELD(bpRegCache), MP6_FIELD(xfRegCache),
      MP6_FIELD(vertexFormatRegs),
  };
#undef MP6_FIELD
  static uint64_t counts[std::size(fields) + 1]{}, total = 0;
  const u8* live = reinterpret_cast<const u8*>(&g_gxState);
  const size_t base = static_cast<size_t>(retain_state_begin() - live);
  bool any = false;
  for (size_t i = 0; i < std::size(fields); ++i) {
    const auto& f = fields[i];
    if (f.offset < base) continue;
    if (std::memcmp(live + f.offset, recorded + (f.offset - base), f.size) != 0) {
      ++counts[i];
      any = true;
    }
  }
  if (!any) ++counts[std::size(fields)];
  if (++total % 500 == 0) {
    std::fprintf(stderr, "[MP6-RETAIN-WHY] state (%llu):", (unsigned long long)total);
    for (size_t i = 0; i < std::size(fields); ++i) {
      if (counts[i]) std::fprintf(stderr, " %s=%llu", fields[i].name, (unsigned long long)counts[i]);
    }
    if (counts[std::size(fields)]) std::fprintf(stderr, " other=%llu", (unsigned long long)counts[std::size(fields)]);
    std::fprintf(stderr, "\n");
  }
}
#endif

// MP6_RETAIN_WHY=1: why reuse attempts fail, by check (diagnostics).
enum RetainWhy { WhyHooks, WhyInvalid, WhySize, WhyTexClear, WhyCopy, WhyState, WhyStream, WhyGfx, WhyMotion,
                 WhyFolds, WhyPatch, WhyGfxReuse, WhyOk, WhyCount };
#ifndef AURORA_PLAYER_BUILD
static void retain_why(RetainWhy why) {
  static const bool on = [] {
    const char* env = std::getenv("MP6_RETAIN_WHY");
    return env != nullptr && env[0] == '1';
  }();
  if (!on) return;
  static const char* const names[WhyCount] = {"hooks", "invalid", "size", "texclear", "efbcopy", "state", "stream",
                                              "gfx", "motion", "folds", "patch", "gfxreuse", "ok"};
  static uint64_t counts[WhyCount]{}, total = 0;
  ++counts[why];
  if (++total % 5000 == 0) {
    std::fprintf(stderr, "[MP6-RETAIN-WHY] reuse (%llu):", (unsigned long long)total);
    for (int i = 0; i < WhyCount; ++i)
      if (counts[i]) std::fprintf(stderr, " %s=%llu", names[i], (unsigned long long)counts[i]);
    std::fprintf(stderr, "\n");
  }
}
#else
static void retain_why(RetainWhy) {}
#endif

static bool retained_check(const u8* bytes, u32 size) {
  auto& r = (*sRetainCur);
#ifndef AURORA_PLAYER_BUILD
  {
    static const bool sizes = [] {
      const char* env = std::getenv("MP6_RETAIN_SIZES");
      const bool on = env != nullptr && env[0] == '1';
      if (on) std::fprintf(stderr, "[MP6-RETAIN-SIZES] state compare %zu bytes\n", retain_state_size());
      return on;
    }();
    (void)sizes;
  }
#endif
  if (!hooks_match()) return retain_why(WhyHooks), false;
  // A pending static-texture-cache clear is consumed by the next decode, which
  // then binds different textures than the recording did.
  if (!r.valid) return retain_why(WhyInvalid), false;
  if (size != r.stream.size()) return retain_why(WhySize), false;
  if (static_texture_cache_clear_pending()) return retain_why(WhyTexClear), false;
  // An EFB copy written since may be what the recording sampled.
  if (r.copyWrites != g_copyTextureWrites) return retain_why(WhyCopy), false;
  // Texture matrices are left out: a replay rewrites them, and each one the
  // region uses is patched from this stream or from the live state.
  const size_t texBegin = static_cast<size_t>(reinterpret_cast<const u8*>(&g_gxState.texMtxs) - retain_state_begin());
  const size_t texEnd = texBegin + sizeof(g_gxState.texMtxs);
  if (std::memcmp(retain_state_begin(), r.state.data(), texBegin) != 0 ||
      std::memcmp(retain_state_begin() + texEnd, r.state.data() + texEnd, r.state.size() - texEnd) != 0) {
#ifndef AURORA_PLAYER_BUILD
    ++r.stateMismatch;
#endif
#ifndef AURORA_PLAYER_BUILD
    retained_state_census(r.state.data());
#endif
    retain_why(WhyState);
    return false;
  }
  // One streaming pass: (new ^ recorded) & ~mask must be zero everywhere.
  // Thousands of short memcmp calls between payloads cost more than this.
  const u8* old = r.stream.data();
  const u8* mask = r.mask.data();
  u32 i = 0;
  for (; i + 8 <= size; i += 8) {
    uint64_t a, b, m;
    std::memcpy(&a, bytes + i, 8);
    std::memcpy(&b, old + i, 8);
    std::memcpy(&m, mask + i, 8);
    if (((a ^ b) & ~m) != 0) {
#ifndef AURORA_PLAYER_BUILD
      ++r.streamMismatch;
#endif
      retain_why(WhyStream);
      return false;
    }
  }
  for (; i < size; ++i) {
    if (((bytes[i] ^ old[i]) & ~mask[i]) != 0) {
#ifndef AURORA_PLAYER_BUILD
      ++r.streamMismatch;
#endif
      retain_why(WhyStream);
      return false;
    }
  }
  if (!gfx::retained_can_reuse()) {
#ifndef AURORA_PLAYER_BUILD
    ++r.gfxMismatch;
#endif
    retain_why(WhyGfx);
    return false;
  }
  // A decode now must push last frame's positions for the same uploads.
  if (gfx::retained_motion() && !motion::replay_uploads_match(r.motionUploads.data(), r.motionUploads.size())) {
#ifndef AURORA_PLAYER_BUILD
    ++r.motionMismatch;
#endif
    retain_why(WhyMotion);
    return false;
  }
  return true;
}

// [MP6] Motion vectors on reuse: the uploads advance the position snapshots
// and write last frame's bytes where the recording pushed them; each motion
// block is paired again from this stream's matrices, as write_uniform would.
static bool retained_apply_motion(const u8* bytes) {
  auto& r = (*sRetainCur);
  if (!gfx::retained_motion()) return true;
  u32 storageBase = 0, storageSize = 0;
  u8* storage = gfx::retained_storage_bytes(storageBase, storageSize);
  if (!motion::replay_uploads(r.motionUploads.data(), r.motionUploads.size(), storage, storageBase, storageSize)) {
    return false;
  }
  u32 base = 0, uniformSize = 0;
  u8* uniforms = gfx::retained_uniform_bytes(base, uniformSize);
  std::array<Mat3x4<float>, MaxPnMtx> pos;
  for (const auto& block : r.motionBlocks) {
    for (u32 i = 0; i < block.count; ++i) {
      const u32 source = r.motionSources[block.source + i];
      if (source == RetainCarry) {
        pos[i] = g_gxState.pnMtx[block.first + i].pos;
      } else {
        pos[i] = r.motionFixed[block.source + i];
        if (source != RetainFixed) retain_write_mtx(pos[i], bytes + source, false);
      }
    }
    const u32 end = motion::BlockPrevPos + static_cast<u32>(sizeof(Mat3x4<float>)) * block.count;
    u8* out = nullptr;
    if (block.block >= base && block.block - base <= uniformSize && end <= uniformSize - (block.block - base)) {
      out = uniforms + (block.block - base);
    }
    motion::replay_block(block.geometry, block.first, block.count, block.current, pos.data(), block.plain, out);
  }
  return true;
}

// Rewrites the recorded uniforms' matrices for this stream.
static bool retained_patch(const u8* bytes) {
  auto& r = (*sRetainCur);
  u32 base = 0, uniformSize = 0;
  u8* uniforms = gfx::retained_uniform_bytes(base, uniformSize);
  for (const auto& water : r.waterTimes) {
    if (water.offset < base || water.offset - base > uniformSize ||
        uniformSize - (water.offset - base) < sizeof(float)) return false;
    const float seconds = water.seconds + sWaterSeconds;
    std::memcpy(uniforms + (water.offset - base), &seconds, sizeof(seconds));
  }
  for (const auto& patch : r.patches) {
    const u32 dst = patch.uniformOffset - base;
    if (patch.uniformOffset < base || dst + sizeof(Mat3x4<float>) > uniformSize) return false;
    Mat3x4<float> mtx;
    if (patch.texture) {
      if (patch.source == RetainCarry) {
        mtx = g_gxState.texMtxs[patch.slot];
      } else {
        // A 2x4 load leaves the third row as the recording had it.
        std::memcpy(static_cast<void*>(&mtx), uniforms + dst, sizeof(mtx));
        f32* flat = reinterpret_cast<f32*>(&mtx);
        for (u32 i = 0; i < patch.texture; ++i) flat[i] = retain_read_f32(bytes + patch.source + i * 4);
      }
      std::memcpy(uniforms + dst, static_cast<const void*>(&mtx), sizeof(mtx));
      continue;
    }
    auto& live = patch.normal ? g_gxState.pnMtx[patch.slot].nrm : g_gxState.pnMtx[patch.slot].pos;
    if (patch.source == RetainCarry) {
      mtx = live;
    } else {
      std::memcpy(static_cast<void*>(&mtx), uniforms + dst, sizeof(mtx));
      retain_write_mtx(mtx, bytes + patch.source, patch.normal);
    }
    std::memcpy(uniforms + dst, static_cast<const void*>(&mtx), sizeof(mtx));
  }
  return true;
}

// [MP6] MP6_CLEAR_FOLD: each fold of the recording still covers the target
// with the position matrix this stream loads for it.
static bool retained_folds_hold(const u8* bytes) {
  auto& r = (*sRetainCur);
  for (const auto& g : r.folds) {
    Mat3x4<float> model = g.model;
    if (g.source == RetainCarry) {
      model = g_gxState.pnMtx[g.slot].pos;
    } else if (g.source != RetainFixed) {
      retain_write_mtx(model, bytes + g.source, false);
    }
    if (!fold_geometry_covers(g, model)) return false;
  }
  return true;
}

static bool retained_try_reuse(const u8* bytes, u32 size) {
  auto& r = (*sRetainCur);
  if (!retained_check(bytes, size)) return false;
  if (!retained_folds_hold(bytes)) {
#ifndef AURORA_PLAYER_BUILD
    ++r.gfxMismatch;
#endif
    retain_why(WhyFolds);
    return false;
  }
  if (!retained_patch(bytes) || !retained_apply_motion(bytes)) return retain_why(WhyPatch), false;
  if (!gfx::retained_reuse()) return retain_why(WhyGfxReuse), false;
  retain_why(WhyOk);
  if (r.endState && sRetainCur != &sRetainSlots[0]) {
    // The state a decode of this segment leaves (start state and stream
    // bytes proven equal), with the live matrices: those are set below.
    // The EFB copy textures are the frame's, not the segment's: kept live.
    const auto pnMtx = g_gxState.pnMtx;
    const auto texMtxs = g_gxState.texMtxs;
    auto copies = std::move(g_gxState.copyTextures);
    auto copyCache = std::move(g_gxState.copyTextureCache);
    g_gxState = *r.endState;
    g_gxState.copyTextures = std::move(copies);
    g_gxState.copyTextureCache = std::move(copyCache);
    g_gxState.pnMtx = pnMtx;
    g_gxState.texMtxs = texMtxs;
    // The state changed under the memos derived from it: the next decoded
    // draw would otherwise take the vertex layout (and pipeline config) of
    // the last draw decoded before this segment, with this segment's
    // texgens: a pipeline reading coordinates its vertices do not have
    // (unmapped vtx attr, m611 with motion blur).
    invalidate_vertex_fetch_layout(GX_MAX_VTXFMT);
    invalidate_pipeline_config();
    g_gxState.stateDirty = true;
  }
  sMergeBarrier = true; // the frame's last draw is now a recorded one
  // Retained draws already carry their own certification. Later FIFO draws
  // must certify their next array binding after replay skips the register loads
  // (a segment slot restored the state the loads left instead).
  if (!(r.endState && sRetainCur != &sRetainSlots[0])) g_gxState.positionBounds = {};
  // Leave the matrix state where a full decode of this stream would.
  for (u32 slot = 0; slot < MaxPnMtx; ++slot) {
    if (r.pos[slot] < RetainFixed) retain_write_mtx(g_gxState.pnMtx[slot].pos, bytes + r.pos[slot], false);
    if (r.nrm[slot] < RetainFixed) retain_write_mtx(g_gxState.pnMtx[slot].nrm, bytes + r.nrm[slot], true);
  }
  for (u32 slot = 0; slot < MaxTexMtx; ++slot) {
    if (r.tex[slot] >= RetainFixed) continue;
    f32* flat = reinterpret_cast<f32*>(&g_gxState.texMtxs[slot]);
    for (u32 i = 0; i < r.texLength[slot]; ++i) flat[i] = retain_read_f32(bytes + r.tex[slot] + i * 4);
  }
  g_efbDepthWriteSerial += r.depthSerialDelta;
#ifndef AURORA_PLAYER_BUILD
  ++r.reused;
#endif
  return true;
}

static void retained_record(const u8* bytes, u32 size) {
  auto& r = (*sRetainCur);
  r.valid = false;
  if (!gfx::retained_begin_record()) {
    process_hooked(bytes, size);
#ifndef AURORA_PLAYER_BUILD
    ++r.refused;
#endif
    return;
  }
  r.base = bytes;
  r.size = size;
  r.pos.fill(RetainCarry);
  r.nrm.fill(RetainCarry);
  r.tex.fill(RetainCarry);
  r.texLength.fill(0);
  // Every array the region reads is uploaded inside it, where reuse can
  // refresh it, and not found in an upload made before the region.
  next_array_upload_epoch();
  r.patches.clear();
  r.waterTimes.clear();
  r.folds.clear();
  r.masked.clear();
  r.motionBlocks.clear();
  r.motionSources.clear();
  r.motionFixed.clear();
  r.motionUploads.clear();
  r.state.assign(retain_state_begin(), retain_state_begin() + retain_state_size());
  const auto serial = g_efbDepthWriteSerial;
  // The region must not merge into a draw recorded before it.
  g_gxState.stateDirty = true;
  sMergeBarrier = true;
  g_retainRecording = true;
  gfx::retained_allow_custom_draws(sHooks.count != 0);
#ifndef AURORA_PLAYER_BUILD
  static const bool timed = [] {
    const char* env = std::getenv("MP6_RETAIN_WHY");
    return env != nullptr && env[0] == '1';
  }();
  using Clock = std::chrono::steady_clock;
  const auto t0 = timed ? Clock::now() : Clock::time_point{};
#endif
  process_hooked(bytes, size);
#ifndef AURORA_PLAYER_BUILD
  const auto t1 = timed ? Clock::now() : Clock::time_point{};
#endif
  gfx::retained_allow_custom_draws(false);
  g_retainRecording = false;
  r.hooks.assign(sHooks.offsets, sHooks.offsets + sHooks.count);
  r.base = nullptr;
  const bool ended = gfx::retained_end_record();
#ifndef AURORA_PLAYER_BUILD
  const auto t2 = timed ? Clock::now() : Clock::time_point{};
  struct TailTimer {
    bool on;
    Clock::time_point t0, t1, t2;
    ~TailTimer() {
      if (!on) return;
      static double decode = 0, end = 0, tail = 0;
      static uint64_t n = 0;
      decode += std::chrono::duration<double, std::micro>(t1 - t0).count();
      end += std::chrono::duration<double, std::micro>(t2 - t1).count();
      tail += std::chrono::duration<double, std::micro>(Clock::now() - t2).count();
      if (++n % 5000 == 0) {
        std::fprintf(stderr, "[MP6-RETAIN-WHY] record us: decode %.1f end %.1f tail %.1f (n=%llu)\n", decode / n,
                     end / n, tail / n, (unsigned long long)n);
      }
    }
  } tailTimer{timed, t0, t1, t2};
#endif
  if (!ended) {
#ifndef AURORA_PLAYER_BUILD
    ++r.refused;
#endif
    return;
  }
  r.stream.assign(bytes, bytes + size);
  r.mask.assign(size, 0);
  for (const auto& [offset, length] : r.masked) std::memset(r.mask.data() + offset, 0xFF, length);
  r.depthSerialDelta = g_efbDepthWriteSerial - serial;
  r.copyWrites = g_copyTextureWrites;
  if (sRetainCur != &sRetainSlots[0]) {
    if (!r.endState) r.endState = std::make_unique<GXState>();
    // The live EFB copy maps stay live (see the reuse): moved aside rather
    // than copied with the state and cleared.
    auto copies = std::move(g_gxState.copyTextures);
    auto copyCache = std::move(g_gxState.copyTextureCache);
    g_gxState.copyTextures.clear();
    g_gxState.copyTextureCache.clear();
    *r.endState = g_gxState;
    g_gxState.copyTextures = std::move(copies);
    g_gxState.copyTextureCache = std::move(copyCache);
  }
  r.valid = true;
  ++r.recorded;
}
} // namespace aurora::gx::fifo

extern "C" {
#ifndef AURORA_PLAYER_BUILD
static int sRetainVerify = 0;
static uint64_t sRetainVerifyOk = 0, sRetainVerifyFail = 0, sRetainVerifyEquivalent = 0;

// MP6_FI_RETAINED_VERIFY: whenever a reuse would happen, decode in full anyway
// and require the decode's recording to equal the patched previous recording.
void aurora_gx_replay_set_verify(int on) { sRetainVerify = on; }
void aurora_gx_replay_verify_stats(uint64_t* ok, uint64_t* fail) {
  *ok = sRetainVerifyOk;
  *fail = sRetainVerifyFail;
}
#else
static constexpr bool sRetainVerify = false;
#endif

// [MP6] From now on the contents of every bound array are read from
// fn(data, size, user) (null result or null fn: from the array itself). The
// arrays bound at this moment are resolved again, and their uploads redone.
void aurora_gx_set_array_source(const void* (*fn)(const void* data, uint32_t size, void* user), void* user) {
  using namespace aurora::gx;
  fifo::drain();
  fifo::sArraySourceFn = fn;
  fifo::sArraySourceUser = user;
  for (auto& array : g_gxState.arrays) {
    const void* bytes = fifo::array_source(array.data, array.size);
    if (array.source() == bytes) continue;
    array.bytes = bytes;
    array.cachedRange = {};
    g_gxState.stateDirty = true;
  }
  fifo::next_array_upload_epoch();
}

// [MP6] The arrays the decoder has bound now (a stream may draw from one it
// does not bind again itself): up to max of them, how many written.
uint32_t aurora_gx_bound_arrays(const void** data, uint32_t* size, uint32_t max) {
  using namespace aurora::gx;
  uint32_t n = 0;
  for (const auto& array : g_gxState.arrays) {
    if (n == max) break;
    if (array.data == nullptr || array.size == 0) continue;
    data[n] = array.data;
    size[n] = array.size;
    ++n;
  }
  return n;
}

// Process one replay stream (already-encoded, big-endian GX commands) into the
// open frame, re-emitting the previous replay's recorded draws when that is
// exactly equivalent. Returns 1 when the recording was reused, 0 after a full
// decode. A full decode records only when `record` is set: recording costs
// extra copies, so a caller that cannot fit another replay of this stream
// should not pay for one.
int aurora_gx_replay_stream(const void* data, uint32_t size, int record) {
  aurora::gx::fifo::drain();
  const auto* bytes = static_cast<const uint8_t*>(data);
#ifndef AURORA_PLAYER_BUILD
  if (sRetainVerify) {
    if (aurora::gx::fifo::retained_check(bytes, size) && aurora::gx::fifo::retained_patch(bytes)) {
      // What a reuse would write, from the tables the decode below starts with.
      aurora::gx::motion::save_state();
      const bool motionOk = aurora::gx::fifo::retained_apply_motion(bytes);
      const bool equivalentOnly = aurora::gfx::retained_motion() && aurora::gx::motion::replay_collapsed();
      aurora::gx::motion::restore_state();
      if (!motionOk && ++sRetainVerifyFail <= 20) std::fprintf(stderr, "[RETAINED-VERIFY] motion replay failed\n");
      aurora::gfx::retained_snapshot();
      aurora::gx::fifo::retained_record(bytes, size);
      const char* why = aurora::gfx::retained_compare_snapshot();
      if (equivalentOnly) {
        // Laid out differently from a decode by construction (motion.hpp,
        // replay_collapsed); not byte-comparable.
        if (++sRetainVerifyEquivalent % 2000 == 0) {
          std::fprintf(stderr, "[RETAINED-VERIFY] equivalent (current positions as previous)=%llu ok=%llu\n",
                       (unsigned long long)sRetainVerifyEquivalent, (unsigned long long)sRetainVerifyOk);
        }
      } else if (why == nullptr) {
        ++sRetainVerifyOk;
      } else if (++sRetainVerifyFail <= 40) {
        // Which motion block field, if any, holds the first different byte.
        const u32 at = aurora::gfx::retained_first_uniform_diff();
        char where[96] = "";
        for (const auto& block : (*aurora::gx::fifo::sRetainCur).motionBlocks) {
          if (at >= block.block && at < block.block + aurora::gx::motion::BlockPrevPos + 48u * block.count) {
            std::snprintf(where, sizeof where, " [motion block +%u count %u geometry %s]", at - block.block,
                          static_cast<u32>(block.count), block.geometry ? "named" : "none");
            u32 reusedWord = 0, decodedWord = 0;
            if (at - block.block >= 80 && at - block.block < 84 &&
                aurora::gfx::retained_uniform_words(block.block + 80, reusedWord, decodedWord)) {
              const auto describe = [](u32 value) {
                for (const auto& u : (*aurora::gx::fifo::sRetainCur).motionUploads) {
                  if (u.offset == value) return u.pushed ? "an upload (pushed)" : "an upload";
                  if (u.pushed && u.prevOffset == value) return "a pushed previous";
                }
                return "nothing uploaded in the region";
              };
              std::fprintf(stderr, "[RETAINED-VERIFY] prev start reused=%u (%s) decoded=%u (%s)\n", reusedWord,
                           describe(reusedWord), decodedWord, describe(decodedWord));
            }
            break;
          }
        }
        std::fprintf(stderr, "[RETAINED-VERIFY] mismatch: %s%s\n", why, where);
      }
      return 0;
    }
    aurora::gx::fifo::retained_record(bytes, size);
    return 0;
  }
#endif
  if (aurora::gx::fifo::retained_try_reuse(bytes, size)) return 1;
  if (record) {
    aurora::gx::fifo::retained_record(bytes, size);
  } else {
    (*aurora::gx::fifo::sRetainCur).valid = false;
    aurora::gx::fifo::process(bytes, size, true);
#ifndef AURORA_PLAYER_BUILD
    ++(*aurora::gx::fifo::sRetainCur).refused;
#endif
  }
  return 0;
}

// [MP6] As aurora_gx_replay_stream, with host hooks: hook(i) runs exactly
// where offsets[i] (ascending, at command boundaries) falls in the stream. The
// hooks may only push custom draws with inline payloads; those are recorded
// and re-emitted in order on reuse, so on a reused frame the hooks do not run.
// A recording is reused only with the same hook offsets.
int aurora_gx_replay_stream_hooked(const void* data, uint32_t size, int record, const uint32_t* offsets,
                                   uint32_t count, void (*hook)(uint32_t index, void* user), void* user) {
  using namespace aurora::gx::fifo;
  sHooks = {offsets, hook ? count : 0, hook, user};
  int reused = 0;
#ifndef AURORA_PLAYER_BUILD
  if (sRetainVerify) {
    // Verification compares two recordings; keep it on the plain path.
    sHooks = {};
    aurora::gx::fifo::drain();
    const auto* bytes = static_cast<const uint8_t*>(data);
    (*sRetainCur).valid = false;
    sHooks = {offsets, hook ? count : 0, hook, user};
    process_hooked(bytes, size);
    sHooks = {};
    return 0;
  }
#endif
  aurora::gx::fifo::drain();
  const auto* bytes = static_cast<const uint8_t*>(data);
  if (retained_try_reuse(bytes, size)) {
    reused = 1;
  } else if (record) {
    retained_record(bytes, size);
  } else {
    (*sRetainCur).valid = false;
    process_hooked(bytes, size);
    ++(*sRetainCur).refused;
  }
  sHooks = {};
  return reused;
}

// [MP6] aurora_gx_replay_stream for one segment of a stream, recorded and
// reused in its own slot (1..15); slot 0 is the whole-stream replay. The hooks
// between segments are run by the caller, live, every frame.
int aurora_gx_replay_segment(int slot, const void* data, uint32_t size, int record) {
  if (slot < 0 || static_cast<size_t>(slot) >= aurora::gx::fifo::RetainSlots) {
    aurora::gx::fifo::drain();
    aurora::gx::fifo::process(static_cast<const uint8_t*>(data), size, true);
    return 0;
  }
  aurora::gx::fifo::sRetainCur = &aurora::gx::fifo::sRetainSlots[slot];
  aurora::gfx::retained_select(static_cast<size_t>(slot));
  // [MP6] Recording costs more than a decode (copies, and every draw is
  // prepared: none is culled before it is known which frames reuse it), so
  // it pays only when enough frames reuse it: on the board at two frames a
  // tick it cost more than it saved. Each slot measures what its decodes,
  // recordings and reuses take, and how many reuses follow a recording, and
  // records only while that is a gain, trying again now and then.
  // MP6_FI_RETAINED_POLICY=0 records whenever asked.
  static const bool policyOn = [] {
    const char* env = std::getenv("MP6_FI_RETAINED_POLICY");
    return env == nullptr || env[0] != '0';
  }();
  // MP6_RETAIN_WHY=1 also prints what the outcomes take (diagnostics).
#ifndef AURORA_PLAYER_BUILD
  static const bool timed = [] {
    const char* env = std::getenv("MP6_RETAIN_WHY");
    return env != nullptr && env[0] == '1';
  }();
#else
  constexpr bool timed = false;
#endif
  struct Policy {
    double decodeUs = 0, recordUs = 0, reuseUs = 0, reusesPerRecord = 0;
    bool haveDecode = false, haveRecord = false, haveReuse = false, haveRatio = false;
    u32 reusesSinceRecord = 0;
    u32 skip = 0;      // record requests to decode plainly instead
    u32 requests = 0;  // record requests seen
#ifndef AURORA_PLAYER_BUILD
    uint64_t n[3]{}, skips = 0, secondFails = 0; // diagnostics (MP6_RETAIN_WHY)
#endif
  };
  static Policy policies[aurora::gx::fifo::RetainSlots];
  auto& policy = policies[slot];
  const bool usePolicy = policyOn && !sRetainVerify;
  const bool askedRecord = record != 0;
  if (usePolicy && record) {
    ++policy.requests;
    if (policy.skip > 0) {
      --policy.skip;
      record = 0;
    } else if (!policy.haveDecode || policy.requests % 64 == 0) {
      record = 0; // a plain decode now and then: what recording is compared with
    }
  }
  const auto recordedBefore = aurora::gx::fifo::sRetainCur->recorded;
  using Clock = std::chrono::steady_clock;
  const bool measure = usePolicy || timed;
  const auto t0 = measure ? Clock::now() : Clock::time_point{};
  const int reused = aurora_gx_replay_stream(data, size, record);
  if (measure) {
    const double us = std::chrono::duration<double, std::micro>(Clock::now() - t0).count();
    const int kind = reused ? 0 : aurora::gx::fifo::sRetainCur->recorded != recordedBefore ? 1 : 2;
    const auto ema = [](double& value, bool& have, double sample) {
      value = have ? value + (sample - value) * 0.125 : sample;
      have = true;
    };
    if (kind == 0) {
      ema(policy.reuseUs, policy.haveReuse, us);
      ++policy.reusesSinceRecord;
    } else if (kind == 1) {
      if (policy.haveRecord) ema(policy.reusesPerRecord, policy.haveRatio, policy.reusesSinceRecord);
      policy.reusesSinceRecord = 0;
      ema(policy.recordUs, policy.haveRecord, us);
    } else {
      ema(policy.decodeUs, policy.haveDecode, us);
    }
    if (usePolicy && kind == 1 && policy.haveDecode && policy.haveReuse && policy.haveRatio) {
      const double gain = policy.reusesPerRecord * (policy.decodeUs - policy.reuseUs);
      const double cost = policy.recordUs - policy.decodeUs;
      if (gain < cost) {
        policy.skip = 32;
#ifndef AURORA_PLAYER_BUILD
        ++policy.skips;
#endif
      }
    }
#ifndef AURORA_PLAYER_BUILD
    if (timed) {
      ++policy.n[kind];
      if (!askedRecord && kind != 0) ++policy.secondFails;
      static uint64_t slotCalls = 0;
      if (++slotCalls % 5000 == 0) {
        for (size_t i = 0; i < aurora::gx::fifo::RetainSlots; ++i) {
          const auto& p = policies[i];
          if (p.n[0] + p.n[1] + p.n[2] == 0) continue;
          std::fprintf(stderr,
                       "[MP6-RETAIN-WHY] slot %zu: reused %llu recorded %llu decoded %llu (not asked to record: %llu)"
                       " skips %llu | us decode %.0f record %.0f reuse %.0f reuses/record %.2f\n",
                       i, (unsigned long long)p.n[0], (unsigned long long)p.n[1], (unsigned long long)p.n[2],
                       (unsigned long long)p.secondFails, (unsigned long long)p.skips, p.decodeUs, p.recordUs,
                       p.reuseUs, p.reusesPerRecord);
        }
      }
    }
    if (timed) {
      static double sum[3]{};
      static uint64_t n[3]{}, calls = 0;
      sum[kind] += us;
      ++n[kind];
      if (++calls % 5000 == 0) {
        std::fprintf(stderr, "[MP6-RETAIN-WHY] segment us: reused %.1f (n=%llu) recorded %.1f (n=%llu) decoded %.1f (n=%llu)\n",
                     n[0] ? sum[0] / n[0] : 0.0, (unsigned long long)n[0], n[1] ? sum[1] / n[1] : 0.0,
                     (unsigned long long)n[1], n[2] ? sum[2] / n[2] : 0.0, (unsigned long long)n[2]);
      }
    }
#endif
  }
  aurora::gx::fifo::sRetainCur = &aurora::gx::fifo::sRetainSlots[0];
  aurora::gfx::retained_select(0);
  return reused;
}

void aurora_gx_replay_invalidate(void) {
  for (auto& slot : aurora::gx::fifo::sRetainSlots) slot.valid = false;
  aurora::gfx::retained_invalidate();
}

#ifndef AURORA_PLAYER_BUILD
void aurora_gx_replay_stats(uint64_t* out /*6*/) {
  // Every slot: whole streams and frame-thread segments.
  for (int i = 0; i < 6; ++i) out[i] = 0;
  for (const auto& r : aurora::gx::fifo::sRetainSlots) {
    out[0] += r.reused;
    out[1] += r.recorded;
    out[2] += r.refused;
    out[3] += r.streamMismatch;
    out[4] += r.stateMismatch;
    out[5] += r.gfxMismatch + r.motionMismatch; // motion: a different push pattern
  }
}
#endif
} // extern "C"
