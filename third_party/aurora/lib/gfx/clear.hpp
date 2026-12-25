#pragma once

#include "common.hpp"

#include <webgpu/webgpu_cpp.h>

namespace aurora::gfx::clear {
struct DrawData {
  PipelineRef pipeline;
  wgpu::Color color;
  float depth = 0.f;
  // [MP6] Whether the draw may write depth (MP6_EFB_UNIFORM_DEPTH tracks the
  // EFB depth a pass leaves). Only a depth clear does; callers say so.
  bool writesDepth = true;
};

constexpr uint32_t ClearPipelineConfigVersion = 2;
struct PipelineConfig {
  uint32_t version = ClearPipelineConfigVersion;
  uint32_t msaaSamples = 1;
  bool clearColor = true;
  bool clearAlpha = true;
  bool clearDepth = true;
  uint8_t motionVectors : 1 = 0; // [MP6] the pass also has the motion target (zero motion)
  // [MP6] The pass also has the material target. A color or alpha clear does
  // not change which receiver is visible, so it is never written here.
  uint8_t materialTarget : 1 = 0;
  // [MP6] MP6_EFB_UNIFORM_DEPTH=2 (check): writes nothing; passes a sample
  // wherever the depth differs from DrawData::depth (counted by an occlusion query).
  uint8_t depthCheck : 1 = 0;
  uint8_t pad : 5 = 0;
};
static_assert(std::has_unique_object_representations_v<PipelineConfig>);

wgpu::RenderPipeline create_pipeline(const PipelineConfig& config);
void render(const DrawData& data, const wgpu::RenderPassEncoder& pass, const wgpu::Extent3D& targetSize);
} // namespace aurora::gfx::clear
