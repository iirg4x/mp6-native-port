#pragma once

#include "gpu.hpp"

// [MP6] Present-pass post effects (bloom, highlight roll-off). See post.cpp.
namespace aurora::webgpu::post {
// --- Any thread. 0 Off, 1 Subtle, 2 Strong.
void set_bloom(int level) noexcept;
int bloom_level() noexcept;
// Which bloom chain the worker builds: -1 the platform's own, 0 RGB10A2
// four-tap, 1 RGBA16Float nine-tap. Takes effect on the next frame.
void set_bloom_chain(int chain) noexcept;
// How much of the bloom image the present shader adds; 0 when off.
float bloom_strength() noexcept;

// --- Render worker.
// Filters `source` (what the present pass will read) into the bloom chain.
// Returns the bloom image, or null when bloom is off.
const wgpu::TextureView* bloom(const wgpu::CommandEncoder& encoder, const TextureWithSampler& source);
// A 1x1 black stand-in bound while bloom is off.
const wgpu::TextureView& black_view();
void shutdown() noexcept;
} // namespace aurora::webgpu::post
