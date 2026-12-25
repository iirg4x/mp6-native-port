#pragma once

#include "gfx.hpp"
#include "raytracing_types.h"

#include <span>

namespace aurora::gfx::raytracing {

using ShadowTriangle = mp6rt_triangle;
using ShadowLight = mp6rt_light;
using Receiver = mp6rt_receiver;
using DiffuseBlock = mp6rt_diffuse_block;
using MaskedTriangle = mp6rt_masked_triangle;
using OpacityMask = mp6rt_opacity_mask;

// Encode a completed render pass into the supplied
// single-sample, EFB-sized R32Float attachment. Background pixels should hold
// clearDepth. Return true when the depth is ready for tracing.
using PrepareDepthCallback = bool (*)(const EncoderTaskContext&, const wgpu::CommandEncoder&,
                                     const wgpu::TextureView& target, void* userdata);

struct RayDesc {
  std::span<const ShadowTriangle> triangles;
  std::span<const ShadowLight> lights;
  std::span<const uint32_t> triangleCasterIds;
  std::span<const Receiver> triangleReceivers;
  std::span<const DiffuseBlock> diffuseBlocks;
  // Leave all three spans empty for opaque geometry. A masked scene has one
  // triangleMasks entry per triangle. MP6RT_OPAQUE_MASK entries use no texture.
  // Mask descriptors refer to tightly packed R8 alpha texels in opacityTexels.
  std::span<const MaskedTriangle> triangleMasks;
  std::span<const OpacityMask> opacityMasks;
  std::span<const uint8_t> opacityTexels;
  // Optional per-triangle MP6RT_GEOMETRY_* role. Defaults to world geometry.
  std::span<const uint8_t> triangleGroups;
  uint32_t focusCasterId = 0;
  uint32_t cameraKey = 0; // Stable camera identity. Zero uses viewport history only.
  // Row-major inverse GPU projection, acting on column vectors. Clip-space
  // y points up, depth spans [0, 1], and raster jitter is part of the matrix.
  float inverseProjection[4][4]{};
  // x, y, width, height, minDepth, maxDepth in physical WebGPU coordinates.
  float viewport[6]{};
  uint32_t rect[4]{}; // x, y, width, height in EFB pixels
  float clearDepth = 0.0f;
  float rayBias = 0.5f;
  float maxDistance = 10000.0f;
  bool shadows = true;
  bool softShadows = false;
  bool ambientOcclusion = false;
  bool directLighting = false;
  bool globalIllumination = false;
  bool authoredShadows = false;
  mp6rt_projector authoredProjector{};
  float aoRadius = 20.0f;
  float aoBias = 0.5f;
  PrepareDepthCallback prepareDepth = nullptr;
  void* prepareDepthData = nullptr;
  // One scene for every camera of a frame. The first job brings the merged
  // geometry in its own view space, which becomes the scene's: triangles,
  // receiver normals, lights and the projector of every job are given there.
  // The others set followPrevious and the same spans, and only trace.
  bool sharedScene = false;
  bool followPrevious = false;
  // This camera among the owners of the masked triangles
  // (MP6RT_CAMERA_OWNERS): a triangle with owners is hit by their rays only.
  uint32_t cameraBit = 0;
  float sceneFromView[3][4]{}; // this camera's view space to the scene's
};

bool supported() noexcept;          // Native capability for the current renderer.
bool ready() noexcept;              // Also considers a temporary submission cooldown.
bool lighting_supported() noexcept; // Direct lighting is ready for this frame.

// Optional. Starts the native recording of a job ahead of its trace() call,
// while the caller still encodes the passes before it. desc and everything it
// refers to must stay unchanged until trace() is called with the same object
// or cancel_prepared() returns. One job at a time; false means nothing was
// started and trace() does all the work. Render worker only.
bool prepare(const EncoderTaskContext& ctx, const RayDesc& desc);
// Abandons a prepared job: the one for desc, or whichever is pending if null.
void cancel_prepared(const RayDesc* desc = nullptr);

// Batched tracing: every camera of a frame queues its job, and one flush
// submits them together. Each job writes only its own rect of the shared
// outputs, so the cameras' rects must not overlap. Render worker only.
bool batching() noexcept; // the helper can record jobs and submit them later
// Inside an ordered interop encoder task with readsDepth, after the camera's
// passes: prepares its depth and starts recording its job on another thread.
// desc and everything it refers to must stay unchanged until flush_jobs
// returns. False means the job was not queued. Aurora may submit and replace
// cmd (only when the shared targets have to be replaced).
bool queue_job(const EncoderTaskContext& ctx, wgpu::CommandEncoder& cmd, const RayDesc& desc);
struct BatchOutputs {
  wgpu::TextureView visibility;
  wgpu::TextureView preparedDepth;
  wgpu::TextureView lighting; // null when no queued job asked for direct lighting
};
// Inside an ordered interop encoder task: submits the frame's commands so far
// and then every queued job. Encode the outputs' consumers before the next
// queue_job() or the end of the frame. False when nothing was traced.
bool flush_jobs(const EncoderTaskContext& ctx, wgpu::CommandEncoder& cmd, BatchOutputs& outputs);
// After flush_jobs: 0 when the job queued for desc was not traced, 1 when it
// was, 2 when it also wrote direct lighting.
int job_traced(const RayDesc& desc) noexcept;

// Call inside an ordered interop encoder task with readsDepth enabled. Aurora
// may submit and replace cmd. Encode the mask's consumers before the next call
// to trace() or the end of the frame. Null indicates unavailable visibility.
// Red is direct-light visibility, green marks focusCasterId hits, and blue is
// ambient visibility. Disabled effects return visibility 1. When requested,
// preparedDepth receives the sampled R32Float input to support spatial filtering
// in the same continuation. With directLighting enabled, lighting receives an
// RGBA16Uint image. Each RGB channel packs UNORM8 direct light in the low byte
// and UNORM8 ambient light in the high byte. Alpha is 1 for eligible receivers.
// The views are EFB-sized and have the same lifetime.
wgpu::TextureView trace(const EncoderTaskContext& ctx, wgpu::CommandEncoder& cmd,
                        const RayDesc& desc, wgpu::TextureView* preparedDepth = nullptr,
                        wgpu::TextureView* lighting = nullptr);

} // namespace aurora::gfx::raytracing
