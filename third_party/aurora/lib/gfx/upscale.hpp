#pragma once

#include "common.hpp"

#include <aurora/aurora.h>

// [MP6] Upscalers: FSR 1 (spatial, every platform) and the temporal ones
// (NVIDIA DLSS / DLAA, Intel XeSS, AMD FSR 3.1+) that run through
// mp6_upscale.dll on Windows D3D12. See upscale.cpp.
namespace aurora::gfx::upscale {
// RG16Float motion target the EFB passes write while a temporal upscaler runs:
// previous minus current position, in UV units of the render target.
constexpr wgpu::TextureFormat MotionFormat = wgpu::TextureFormat::RG16Float;

// --- Any thread.
void select(AuroraUpscaler kind, AuroraUpscaleQuality quality) noexcept;
// Bit (1 << AuroraUpscaler) for every upscaler this device can run.
uint32_t supported() noexcept;
const char* name(AuroraUpscaler kind) noexcept;
void request_reset() noexcept;
// Motion vectors for the port's own effects (motion blur): EFB draws write
// them even without a temporal upscaler; no jitter, nothing is upscaled.
void set_motion_wanted(bool wanted) noexcept;
// Presented frames will write motion vectors with the current selection (a
// temporal upscaler or motion blur, single-sampled): the pipeline cache
// builds main-target pipelines in that variant too. Any thread.
bool motion_expected() noexcept;

// --- GPU setup (webgpu::initialize / shutdown).
void initialize() noexcept;
void shutdown() noexcept;

// --- Recording thread.
// Between frames: applies a new selection (render scale, history reset).
void apply_pending() noexcept;
// Start of a recorded frame, before its first pass exists.
void begin_frame(bool hidden) noexcept;
// EFB draws of the frame being recorded write motion vectors.
bool frame_motion() noexcept;
// Those motion vectors are for a temporal upscaler, which reads them (and the
// EFB depth) after the frame's last pass.
bool frame_temporal() noexcept;
// This frame's projection jitter in render pixels (x right, y down).
Vec2<float> frame_jitter() noexcept;
const wgpu::TextureView& motion_view() noexcept;
const wgpu::Texture& motion_texture() noexcept;

struct FrameParams {
  bool temporal = false;
  bool motion = false; // the frame wrote motion vectors (temporal, or motion blur)
  bool fsr1 = false;
  bool reset = false;
  float jitterX = 0.f;
  float jitterY = 0.f;
};
// End of the recorded frame: what the render worker needs to upscale it.
// scene: the frame drew something into the EFB. One that did not (the
// launcher menu, a blank frame) has nothing to upscale.
FrameParams end_frame(bool scene) noexcept;

// --- Render worker.
// Upscales a frame whose passes are already encoded in `encoder`. A temporal
// upscaler submits `encoder` and replaces it with a fresh one. Returns the
// image to present in place of the EFB, or null to present the EFB as usual.
const webgpu::TextureWithSampler* evaluate(wgpu::CommandEncoder& encoder, const FrameParams& params,
                                           const Viewport& viewport) noexcept;
// After the frame's last submit.
void after_submit(const FrameParams& params) noexcept;
} // namespace aurora::gfx::upscale
