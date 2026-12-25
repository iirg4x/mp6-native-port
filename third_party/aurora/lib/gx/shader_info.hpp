#pragma once

#include "gx.hpp"

namespace aurora::gx {
// Pipeline population copies the active XF generators. Inactive slots retain
// the sentinel in both live configs and serialized pipeline rows.
inline bool has_texgens(const ShaderConfig& config) noexcept {
  return config.tcgs[0].src != GX_MAX_TEXGENSRC;
}

inline GXTexCoordID resolve_tev_texcoord(const ShaderConfig& config, GXTexCoordID coord) noexcept {
  if (!has_texgens(config)) {
    return GX_TEXCOORD_NULL;
  }
  // GX falls back to coordinate 0 when the selected coordinate is inactive.
  if (coord >= MaxTexCoord || config.tcgs[coord].src == GX_MAX_TEXGENSRC) {
    return GX_TEXCOORD0;
  }
  return coord;
}

bool uses_tev_texture(const TevStage& stage) noexcept;
ShaderInfo build_shader_info(const ShaderConfig& config) noexcept;
gfx::Range build_uniform(const ShaderInfo& info, uint32_t vtxStart, const BindGroupRanges& ranges) noexcept;
u8 color_channel(GXChannelID id) noexcept;
f32 uber_tex_offset(GXTexOffset offs) noexcept;
u32 uber_point_texcoord_mask() noexcept;
u32 uber_line_texcoord_mask() noexcept;
Vec4<float> uber_texture_size_bias(const gfx::TextureBind& tex) noexcept;
}; // namespace aurora::gx
