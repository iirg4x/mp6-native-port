#pragma once

#include <cstdlib>

struct CertifiedPositionBounds {
  u32 count = 0;
  bool operator==(const CertifiedPositionBounds&) const = default;
};
struct DrawData;

struct ShaderConfig {
  u8 motionVectors = 0;
  u8 materialMode = 0;
  u32 alphaCompare = 0;
};

static void attach_gx_position_bounds(DrawData&, const ShaderConfig&, bool) {}

// Per-draw bounds (off-screen rejection) are outside these fixtures: with them
// off, draws join as they did when only a certified array carried a box.
static CertifiedPositionBounds sDrawBounds;
static bool draw_bounds_enabled() { return false; }
static bool skipping_draws() { return false; }
static CertifiedPositionBounds draw_position_bounds(GXVtxFmt, const u8*, u32 count, u32) { return {count}; }
static void join_draw_bounds(DrawData&, GXVtxFmt, const u8*, u32, u32) {}
static void draw_bounds_before_push() {}
static void draw_bounds_after_push() {}

struct PipelineConfig {
  ShaderConfig shaderConfig;
  u32 msaaSamples = 1;
  bool depthCompare = false;
  bool depthUpdate = false;
  bool colorUpdate = true;
  bool alphaUpdate = true;
  GXCompare depthFunc = GX_LEQUAL;
};

// Index and topology fixtures use plain draws without a texture or water.
enum class WaterOrder : uint8_t { Fixed };
struct ShaderInfo { u32 waterFloats = 0; };
static const PipelineConfig& draw_variant(const PipelineConfig& c, bool&) { return c; }
static WaterOrder water_order(const PipelineConfig&, bool) { return WaterOrder::Fixed; }

// These fixtures exercise ordinary index generation. Leave foreground capture
// disabled and fail if an extracted draw enters its alternate submission path.
static struct {
  bool needs_draw() const { return false; }
  bool can_extend(const DrawData&) const { std::abort(); }
  void extend(const DrawData&) { std::abort(); }
  void append(const DrawData&, u32, u32) { std::abort(); }
} sForeground;

static bool foreground_pipeline(PipelineConfig&, bool) { std::abort(); }
static void resolve_skipped_draw_textures(GXPrimitive, GXVtxFmt) { std::abort(); }
static bool clear_fold(GXPrimitive, GXVtxFmt, const u8*, u32, u32) { return false; }
static bool alpha_dead_enabled() { return false; }
static int alpha_dead_mode() { std::abort(); }
static bool alpha_test_kills_all(const ShaderConfig&) { std::abort(); }
namespace resident { struct MsaaDraw { u32 begin, end; }; }
#ifndef GX2_DRAW_RESIDENT_SAMPLES
constexpr u16 GX2_DRAW_RESIDENT_SAMPLES = 0x100D;
constexpr u16 GX2_DRAW_RESIDENT_RANGES = 0x100E;
#endif
namespace gfx {
static bool is_offscreen() { return false; }
static bool draw_times_enabled() { return false; }
static void set_draw_tag(u32) { std::abort(); }
static u32 draw_tag() { std::abort(); }
constexpr u32 AlphaDeadCheckTag = 1;
}
