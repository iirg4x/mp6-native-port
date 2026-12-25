// Exercise the production helpers with small stand-ins for the GPU and draw queue.
#include <array>
#include <bitset>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <utility>
#include <vector>
#include <dolphin/gx/GXEnum.h>
#include "selftest_assert.h"

namespace gx {
using u8 = uint8_t;
using u32 = uint32_t;
constexpr u32 MaxTevRegs = 4, MaxTevStages = GX_MAX_TEVSTAGE, MaxTextures = GX_MAX_TEXMAP;
constexpr u32 MaxTexCoord = GX_MAX_TEXCOORD, MaxTevSwap = GX_MAX_TEVSWAP, GXPipelineConfigVersion = 0;
#include "stages.inc"

struct ShaderConfig {
  bool motionVectors{}, materialMode{}, lineMode{}, numIndStages{};
  u32 waterProfile{}, tevStageCount{};
  std::array<TcgConfig, MaxTexCoord> tcgs{};
  std::array<TevStage, MaxTevStages> tevStages{};
  std::array<TevSwap, MaxTevSwap> tevSwapTable{};
  AlphaCompare alphaCompare{};
};
struct ShaderInfo {
  std::bitset<MaxTextures> sampledTextures;
};
struct Image { bool opaqueAlpha; };
struct Handle {
  Image* ref{};
  explicit operator bool() const { return ref != nullptr; }
};
static struct { unsigned serial = 1; } sConfigMemo;
static struct {
  std::array<Handle, MaxTextures> textures{};
  GXProjectionType projType = GX_PERSPECTIVE;
} g_gxState;
static struct {
  bool active{};
  bool needs_draw() const { return active; }
} sForeground;

namespace gfx {
static bool offscreen;
static bool is_offscreen() { return offscreen; }
}

static Image* bound;
static bool sampled = true;
static int resolutions;
static ShaderInfo build_shader_info(const ShaderConfig& sc) {
  ShaderInfo info{};
  if (sampled) info.sampledTextures.set(sc.tevStages[0].texMapId);
  return info;
}
static void resolve_sampled_textures(const ShaderInfo& sampledInfo) {
  ++resolutions;
  for (unsigned i = 0; i < MaxTextures; ++i) {
    if (sampledInfo.sampledTextures.test(i)) g_gxState.textures[i].ref = bound;
  }
}

enum class CommandType { Draw, State };
enum class ShaderType { GX, Other };
struct Command {
  char id;
  CommandType type = CommandType::Draw;
  struct {
    struct {
      ShaderType type = ShaderType::GX;
      struct { WaterOrder waterOrder = WaterOrder::Fixed; } gx;
    } draw;
  } data{};
};
struct RenderPass { std::vector<Command> commands; };
#include "pipeline.inc"

static PipelineConfig material() {
  PipelineConfig config{};
  config.depthCompare = config.depthUpdate = config.colorUpdate = true;
  config.dstAlpha = UINT32_MAX;
  config.depthFunc = GX_LEQUAL;
  config.blendMode = GX_BM_BLEND;
  config.blendFacSrc = GX_BL_SRCALPHA;
  config.blendFacDst = GX_BL_INVSRCALPHA;
  auto& sc = config.shaderConfig;
  sc.alphaCompare = {GX_GEQUAL, 1, GX_AOP_AND, GX_GEQUAL, 1};
  sc.tevStageCount = 2;
  sc.tcgs[0].src = GX_TG_TEX0;
  auto& first = sc.tevStages[0];
  first.texMapId = GX_TEXMAP2;
  first.texCoordId = GX_TEXCOORD0;
  first.alphaPass.b = GX_CA_TEXA;
  first.alphaPass.c = GX_CA_KONST;
  sc.tevStages[1].alphaPass.d = GX_CA_APREV;
  sc.tevStages[1].alphaOp.clamp = false;
  return config;
}

static void opacity() {
  uint8_t pixels[] = {0, 0, 0, 255, 0, 1, 255, 255, 2, 2, 2, 255};
  assert(opaque_rgba8(pixels, sizeof pixels));
  assert(!opaque_rgba8(pixels, 0) && !opaque_rgba8(pixels, 11));
  for (size_t i = 3; i < sizeof pixels; i += 4) {
    pixels[i] = 254;
    assert(!(opaque_rgba8(pixels, 8) && opaque_rgba8(pixels + 8, 4)));
    pixels[i] = 255;
  }
  auto base = material();
  assert(passes_texture_alpha(base));
  const auto reject = [&](auto change) {
    auto c = base;
    change(c);
    assert(!passes_texture_alpha(c));
  };
  reject([](auto& c) { c.shaderConfig.tevStageCount = 0; });
  reject([](auto& c) { c.shaderConfig.tevStageCount = MaxTevStages + 1; });
  reject([](auto& c) { c.shaderConfig.tevStages[0].texMapId = GX_TEXMAP_NULL; });
  reject([](auto& c) { c.shaderConfig.tcgs[0].src = GX_MAX_TEXGENSRC; });
  reject([](auto& c) { c.shaderConfig.tevSwapTable[0].alpha = GX_CH_RED; });
  reject([](auto& c) { c.shaderConfig.tevStages[0].kaSel = GX_TEV_KASEL_1_2; });
  reject([](auto& c) { c.shaderConfig.tevStages[1].alphaPass.d = GX_CA_RASA; });
  reject([](auto& c) { c.shaderConfig.tevStages[1].alphaOp.scale = GX_CS_DIVIDE_2; });
  reject([](auto& c) { c.shaderConfig.tevStages[0].alphaOp.outReg = GX_TEVREG0; });
  reject([](auto& c) { c.shaderConfig.alphaCompare.comp0 = GX_LESS; });
  reject([](auto& c) { c.shaderConfig.alphaCompare.op = GX_AOP_XOR; });
  reject([](auto& c) { c.blendFacDst = GX_BL_ONE; });
  reject([](auto& c) { c.shaderConfig.waterProfile = 1; });
  reject([](auto& c) { c.shaderConfig.numIndStages = 1; });
  reject([](auto& c) { c.dstAlpha = 0; });
  reject([](auto& c) { c.msaaSamples = 4; });
  reject([](auto& c) { c.depthUpdate = false; });

  Image opaque{true}, cutout{false};
  const auto variant = [&](Image* image, bool resolvedExpected, bool opaqueExpected) {
    bound = image;
    const auto before = resolutions;
    bool resolved = false;
    const auto& result = draw_variant(base, resolved);
    assert(resolved == resolvedExpected && resolutions == before + int(resolvedExpected));
    assert((&result != &base) == opaqueExpected);
    assert((result.blendMode == GX_BM_NONE) == opaqueExpected);
    assert(bool(result.shaderConfig.alphaCompare) == !opaqueExpected);
    assert(base.blendMode == GX_BM_BLEND && base.shaderConfig.alphaCompare);
  };
  variant(&opaque, true, true);
  variant(&cutout, true, false);
  variant(nullptr, true, false);
  variant(&opaque, true, true);
  g_gxState.projType = GX_ORTHOGRAPHIC;
  variant(&opaque, false, false);
  g_gxState.projType = GX_PERSPECTIVE;
  gfx::offscreen = true;
  variant(&opaque, false, false);
  gfx::offscreen = false;
  sForeground.active = true;
  variant(&opaque, false, false);
  sForeground.active = false;
  ++sConfigMemo.serial;
  sampled = false;
  variant(&opaque, false, false);
}

static void ranges() {
  TevRanges r{};
  assert(!r.unit(GX_CC_CPREV) && !r.unit(GX_CA_APREV));
  assert(!r.unit(GX_CC_RASC) && !r.unit(GX_CC_RASA) && !r.unit(GX_CA_RASA));
  assert(r.unit(GX_CC_TEXC) && r.unit(GX_CA_TEXA) && r.unit(GX_CC_KONST));
  auto c = material();
  auto& first = c.shaderConfig.tevStages[0];
  auto& second = c.shaderConfig.tevStages[1];
  first.colorOp.outReg = GX_TEVREG1;
  r.write(first, false);
  assert(r.unit(GX_CC_C1) && !r.unit(GX_CC_A1) && r.unit(GX_CA_APREV));
  assert(!r.unit(GX_CC_CPREV) && r.unit(GX_CC_APREV));
  second.colorOp.outReg = GX_TEVREG1;
  r.write(second, true);
  assert(!r.unit(GX_CC_C1) && r.unit(GX_CA_APREV));
  second.alphaOp.bias = GX_TB_SUBHALF;
  r.write(second, false);
  assert(r.unit(GX_CC_C1) && !r.unit(GX_CA_APREV));
  second.alphaOp.bias = GX_TB_ZERO;
  second.colorOp.clamp = false;
  r.write(second, false);
  assert(!r.unit(GX_CC_C1) && !r.unit(GX_CA_APREV));
}

static std::string order(const std::string& stream) {
  RenderPass pass;
  for (char id : stream) {
    Command cmd{id};
    if (id == 's') cmd.type = CommandType::State;
    if (id == 'x') cmd.data.draw.type = ShaderType::Other;
    cmd.data.draw.gx.waterOrder = id == 'w' ? WaterOrder::Surface :
                                  id == 'f' ? WaterOrder::Fixed : WaterOrder::Occluder;
    pass.commands.push_back(cmd);
  }
  std::string result;
  const Command* delayed = nullptr;
  for (size_t index = 0; index < pass.commands.size() || delayed;) {
    assert(result.size() < stream.size());
    result += next_water_command(pass, index, delayed).id;
  }
  std::string recorded;
  for (const auto& cmd : pass.commands) recorded += cmd.id;
  assert(recorded == stream);
  return result;
}

static void visibility() {
  auto c = material();
  assert(water_order(c, false) == WaterOrder::Fixed);
  c.shaderConfig.alphaCompare = {};
  c.blendMode = GX_BM_NONE;
  assert(water_order(c, true) == WaterOrder::Fixed);
  assert(water_order(c, false) == WaterOrder::Occluder);
  c.depthFunc = GX_LESS;
  assert(water_order(c, true) == WaterOrder::Surface);
  assert(water_order(c, false) == WaterOrder::Fixed);
  const auto reject = [&](auto change) {
    auto config = c;
    change(config);
    assert(water_order(config, true) == WaterOrder::Fixed);
    config.depthFunc = GX_LEQUAL;
    assert(water_order(config, false) == WaterOrder::Fixed);
  };
  reject([](auto& p) { p.depthUpdate = false; });
  reject([](auto& p) { p.depthCompare = false; });
  reject([](auto& p) { p.colorUpdate = false; });
  reject([](auto& p) { p.alphaUpdate = true; });
  reject([](auto& p) { p.blendMode = GX_BM_BLEND; });
  reject([](auto& p) { p.dstAlpha = 255; });
  reject([](auto& p) { p.msaaSamples = 4; });
  reject([](auto& p) { p.sampleMask = 1; });
  reject([](auto& p) { p.shadowMask = 1; });
  reject([](auto& p) { p.shaderConfig.alphaCompare.comp0 = GX_NEVER; });
  reject([](auto& p) { p.shaderConfig.motionVectors = true; });
  reject([](auto& p) { p.shaderConfig.materialMode = true; });
  reject([](auto& p) { p.shaderConfig.lineMode = true; });
  assert(order("") == "" && order("w") == "w");
  assert(order("wabwcd") == "abwcdw");
  assert(order("wwa") == "waw");
  for (char stop : std::string{"fxs"}) {
    assert(order(std::string{"wa"} + stop + "b") == std::string{"aw"} + stop + "b");
  }
  // Equal depths, clipped pixels (-1), and foreground ties must select
  // exactly the same color and depth before and after scheduling.
  const auto sorted = order("wab");
  assert(sorted == "abw");
  for (int incoming = 0; incoming < 4; ++incoming)
    for (int water = -1; water < 4; ++water)
      for (int a = -1; a < 4; ++a)
        for (int b = -1; b < 4; ++b) {
          auto draw = [&](const std::string& sequence) {
            int z = incoming;
            char color = 'i';
            for (char id : sequence) {
              int d = id == 'w' ? water : id == 'a' ? a : b;
              if (d >= 0 && (d < z || (id != 'w' && d == z))) {
                z = d;
                color = id;
              }
            }
            return std::pair{z, color};
          };
          assert(draw("wab") == draw(sorted));
        }
}
} // namespace gx

int main() {
  gx::opacity();
  gx::ranges();
  gx::visibility();
}
