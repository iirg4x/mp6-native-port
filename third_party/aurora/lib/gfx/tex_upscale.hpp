#pragma once

#include "common.hpp"

#include <dolphin/gx.h>

namespace aurora::gfx {
struct TextureBind;
}

// [MP6] Texture filtering enhancements (aurora_set_texture_filtering).
//
// Anisotropic filtering: N (2..16) on linear-filtered textures drawn by
// perspective (3D) draws. MP6 ships almost every texture without mipmaps, and
// anisotropy needs a mip chain to do anything. Generate it for static
// colour textures used in 3D (TextureRef::autoMips). Orthographic draws
// use level 0 only and can defer generation until the first 3D bind.
//
// 2D art upscaling: textures sampled by orthographic draws (HUD, menus,
// fonts, 2D backdrops) are drawn from an xBR-upscaled copy, made once per
// texture on the GPU at its first 2D draw and kept with it.
namespace aurora::gfx::tex_upscale {

// 1 = off. Read on the recording thread; written from any thread.
u32 anisotropy() noexcept;
u32 upscale_2d() noexcept;
void set(u32 anisotropy, u32 upscale2d) noexcept;

// Levels to give a static texture that the game supplies without mips, or 0
// to keep its own single level.
u32 auto_mip_levels(u32 gxFormat, u32 width, u32 height, u32 mips, bool tlut) noexcept;

struct Request {
  TextureHandle src;
  TextureHandle dst;
  u8 wrapS;
  u8 wrapT;
};

void initialize();
void shutdown();
void run(const wgpu::CommandEncoder& cmd, const Request& req);

// The view to bind for `tex` in a 2D draw: its upscaled copy (queued for
// this frame when new), or the texture's own view when the setting is off or
// the texture is not eligible.
WGPUTextureView view_for_2d(const TextureBind& tex) noexcept;

} // namespace aurora::gfx::tex_upscale
