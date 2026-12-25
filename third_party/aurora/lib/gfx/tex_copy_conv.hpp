#pragma once

#include "common.hpp"

#include <dolphin/gx/GXEnum.h>

namespace aurora::gfx::tex_copy_conv {

enum class SampleFilter : uint8_t {
  Nearest,
  Linear,
};

struct ConvRequest {
  GXTexFmt fmt;
  wgpu::TextureView srcView; // View of resolved EFB / offscreen color/depth
  Range uniformRange;        // UV transform uniform (offset + scale)
  TextureHandle dst;         // Destination texture
  SampleFilter sampleFilter = SampleFilter::Nearest;
};

bool needs_conversion(GXTexFmt fmt);

void initialize();
void shutdown();
// A nonempty area bounds the nonzero texels in a black-cleared R8 shadow map.
// Other copies keep the full image. Lower levels expand for linear filtering.
void run(const wgpu::CommandEncoder& cmd, const ConvRequest& req, ClipRect area = {});
void blit(const wgpu::CommandEncoder& cmd, const ConvRequest& req);

// Regenerate mip levels 1..N of a texture from its level 0 (linear 2x2
// downsample blit chain). Used after resolving an EFB/offscreen copy into a
// texture created with a mip chain (GX_AURORA_SET_COPY_MIP_GEN).
void generate_mips(const wgpu::CommandEncoder& cmd, const TextureRef& ref, ClipRect area = {});

// [MP6] Blur level 0 of a resolved copy in place (separable Gaussian whose
// taps span about radiusTexels each way). Run before generate_mips. Used for
// soft shadow-map edges (GXSetTexCopyFilter).
void soften(const wgpu::CommandEncoder& cmd, const TextureRef& ref, float radiusTexels, GXTexFmt copyFormat,
            ClipRect area = {});

bool snapshot_depth_supported() noexcept;
void snapshot_depth(const wgpu::CommandEncoder& cmd, const wgpu::TextureView& srcDepth, uint32_t msaaSamples,
                    const wgpu::TextureView& dst, const ClipRect& region);

} // namespace aurora::gfx::tex_copy_conv
