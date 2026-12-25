#pragma once

#include "../gfx/common.hpp"
#include "gx.hpp"

namespace aurora::gx {
enum class WaterOrder : uint8_t { Fixed, Surface, Occluder };
struct DrawData {
  gfx::PipelineRef pipeline;
  gfx::Range vertRange;
  gfx::Range idxRange;
  gfx::Range uniformRange;
  uint32_t vtxCount;
  uint32_t indexCount;
  uint32_t instanceCount;
  GXBindGroups bindGroups;
  uint32_t dstAlpha;
  GXVtxFmt vtxFmt;
  bool mergeable;
  bool clipRejected = false;
  uint32_t clipMatrixOffset = 0;
  CertifiedPositionBounds positionBounds;
  // [MP6] Resident geometry (resident.hpp): vertRange and idxRange are in the
  // resident heaps, the indices are u32. Never merged. 2: the arrays are
  // resident too (both storage bindings are the resident vertex heap).
  uint8_t resident = 0;
  // [MP6] Its pipeline may write depth (depth compare and update both on):
  // MP6_EFB_UNIFORM_DEPTH tracks the EFB depth a pass leaves.
  uint8_t depthWrite = 1;
  // [MP6] Its pipeline compares depth (reads the depth attachment).
  uint8_t depthTest = 1;
  WaterOrder waterOrder = WaterOrder::Fixed;
};

constexpr uint32_t GXPipelineConfigVersion = 14;
struct PipelineConfig {
  uint32_t version = GXPipelineConfigVersion;
  // Preserve existing little-endian keys. Ordinary sample counts fit the
  // low half and the 4x coverage mask uses only four bits of the third byte.
  uint16_t msaaSamples = 1;
  uint8_t sampleMask = 0;
  uint8_t shadowMask = 0; // Red-only color, no depth attachment.
  ShaderConfig shaderConfig;
  GXCompare depthFunc;
  GXCullMode cullMode;
  GXBlendMode blendMode;
  GXBlendFactor blendFacSrc, blendFacDst;
  GXLogicOp blendOp;
  uint32_t dstAlpha;
  uint32_t polygonOffsetBits;
  uint32_t polygonOffsetScaleBits;
  uint32_t polygonOffsetClampBits;
  bool depthCompare, depthUpdate, alphaUpdate, colorUpdate;
};
static_assert(std::has_unique_object_representations_v<PipelineConfig>);

wgpu::RenderPipeline create_pipeline([[maybe_unused]] const PipelineConfig& config);
bool foreground_pipeline(PipelineConfig& config, bool erase) noexcept;
// Owned by one render pass, and reset whenever a non-GX draw changes bindings.
struct RenderState {
  gfx::BindGroupRef textureBindGroup = 0;
  bool indexBufferBound = false;
  uint8_t residentBound = 0; // [MP6] DrawData::resident of group 0 and the index buffer now
};
void render(const DrawData& data, const wgpu::RenderPassEncoder& pass, RenderState& state);

void queue_surface(const u8* dlStart, uint32_t dlSize, bool bigEndian) noexcept;
} // namespace aurora::gx
