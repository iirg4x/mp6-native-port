#pragma once
#include <dolphin/gx.h>

#include <atomic>
#include <utility>
#include <vector>

#include "common.hpp"

namespace aurora::gfx {
struct TextureUpload {
  wgpu::TexelCopyBufferLayout layout;
  wgpu::TexelCopyTextureInfo tex;
  wgpu::Extent3D size;
  wgpu::Buffer buffer;
  ByteBuffer packed; // optional single-level conversion, owned until the worker publishes it

  TextureUpload(wgpu::TexelCopyBufferLayout layout, wgpu::TexelCopyTextureInfo tex, wgpu::Extent3D size) noexcept
  : layout(layout), tex(std::move(tex)), size(size) {}
  TextureUpload(wgpu::TexelCopyBufferLayout layout, wgpu::TexelCopyTextureInfo tex, wgpu::Extent3D size,
                wgpu::Buffer buffer) noexcept
  : layout(layout), tex(std::move(tex)), size(size), buffer(std::move(buffer)) {}
};
void queue_texture_upload(TextureUpload upload);
// Whether an upload of this size goes through the frame's staging buffer.
bool texture_upload_fits_staging(uint32_t bytesPerRow, uint32_t rowsPerImage);
void queue_texture_upload_data(const uint8_t* data, uint32_t bytesPerRow, uint32_t rowsPerImage,
                               wgpu::TexelCopyTextureInfo tex, wgpu::Extent3D size);

struct TextureFormatInfo {
  uint8_t blockWidth;
  uint8_t blockHeight;
  uint8_t blockSize;
  bool compressed;
};
TextureFormatInfo format_info(wgpu::TextureFormat format) noexcept;
uint64_t calc_texture_size(wgpu::TextureFormat format, uint32_t width, uint32_t height, uint32_t mips) noexcept;
bool is_block_aligned(wgpu::TextureFormat format, uint32_t width, uint32_t height) noexcept;

constexpr u32 InvalidTextureFormat = -1;
struct TextureRef {
  wgpu::Texture texture;
  wgpu::TextureView sampleTextureView;
  wgpu::TextureView attachmentTextureView;
  wgpu::Extent3D size;
  wgpu::TextureFormat format;
  uint32_t mipCount;
  u32 gxFormat;
  bool hasArbitraryMips = false;
  bool isReplacement = false;
  // Renderer-generated mip chain (GX_AURORA_SET_COPY_MIP_GEN copy resolves):
  // GX_LINEAR binds of this texture sample the chain trilinearly even though
  // the guest texobj itself is single-level.
  bool generatedMips = false;
  // Worker-owned views of immutable mip subresources, retired with the texture.
  mutable std::vector<wgpu::TextureView> generatedMipViews;
  // [MP6] Texture filtering (gfx/tex_upscale.hpp). autoMips: the game gave
  // one level and conversion generated the rest for anisotropic filtering;
  // only 3D draws with the setting on sample past level 0. staticImage: a
  // converted game image (new_static_texture_2d), the kind 2D draws may
  // sample from an upscaled copy, which is made by the recording thread on
  // first use and lives as long as this texture.
  bool autoMips = false;
  // A 2D draw only needed the original level. A later perspective bind
  // must request the complete chain before it uses anisotropic filtering.
  bool deferredMips = false;
  bool staticImage = false;
  // True only for an immutable RGBA8 upload with alpha 255 in every mip.
  bool opaqueAlpha = false;
  mutable std::shared_ptr<TextureRef> upscaled;
  mutable u32 upscaledKey = 0;
  mutable u32 upscaleQueuedFrame = 0;
  // Set on the destination by the render worker once it encodes the pass.
  std::atomic<bool> upscaleEncoded{false};

  TextureRef(wgpu::Texture texture, wgpu::TextureView sampleTextureView, wgpu::TextureView attachmentTextureView,
             wgpu::Extent3D size, wgpu::TextureFormat format, uint32_t mipCount, u32 gxFormat)
  : texture(std::move(texture))
  , sampleTextureView(std::move(sampleTextureView))
  , attachmentTextureView(std::move(attachmentTextureView))
  , size(size)
  , format(format)
  , mipCount(mipCount)
  , gxFormat(gxFormat) {}
  ~TextureRef();
  TextureRef(const TextureRef&) = delete;
  TextureRef& operator=(const TextureRef&) = delete;
};

// [MP6] Destroy textures whose last TextureRef went away a few frames ago
// (web only; a no-op elsewhere). Called once per recorded frame.
void destroy_retired_textures() noexcept;

TextureHandle new_static_texture_2d(uint32_t width, uint32_t height, uint32_t mips, u32 gxFormat,
                                    ArrayRef<uint8_t> data, bool tlut, const char* label, bool flat2D = false) noexcept;
TextureHandle new_dynamic_texture_2d(uint32_t width, uint32_t height, uint32_t mips, u32 gxFormat,
                                     const char* label) noexcept;
TextureHandle new_render_texture(uint32_t width, uint32_t height, u32 gxFormat, const char* label,
                                 uint32_t mips = 1) noexcept;
// [MP6] Whether a copy in this format is stored as R8 (see new_conv_texture).
bool single_value_copy_r8(u32 gxFormat) noexcept;
TextureHandle new_conv_texture(uint32_t width, uint32_t height, u32 gxFormat, const char* label,
                               uint32_t mips = 1) noexcept;
void write_texture(TextureRef& ref, ArrayRef<uint8_t> data) noexcept;
}; // namespace aurora::gfx

struct GXTexObj_ {
  u32 mode0 = 0;
  u32 mode1 = 0;
  u32 image0 = UINT32_MAX;
  u32 image3 = 0;
  const void* userData = nullptr;
  const void* data = nullptr;
  u32 mWidth = 0;
  u32 mHeight = 0;
  u32 mFormat = aurora::gfx::InvalidTextureFormat;
  GXTlut tlut = GX_TLUT0;
  u32 texObjId = 0;
  u32 texDataVersion = 0;
  u8 flags = 0;

  static constexpr u32 get_bits(u32 reg, u32 size, u32 shift) noexcept { return (reg >> shift) & ((1u << size) - 1); }

  u32 width() const noexcept { return mWidth != 0 ? mWidth : get_bits(image0, 10, 0) + 1 & 0x3FF; }
  u32 height() const noexcept { return mHeight != 0 ? mHeight : get_bits(image0, 10, 10) + 1 & 0x3FF; }
  u32 raw_format() const noexcept { return get_bits(image0, 4, 20); }
  u32 format() const noexcept { return mFormat != aurora::gfx::InvalidTextureFormat ? mFormat : raw_format(); }
  GXTexWrapMode wrap_s() const noexcept { return static_cast<GXTexWrapMode>(get_bits(mode0, 2, 0)); }
  GXTexWrapMode wrap_t() const noexcept { return static_cast<GXTexWrapMode>(get_bits(mode0, 2, 2)); }
  GXTexFilter min_filter() const noexcept {
    constexpr GXTexFilter kHwToGxFilter[8] = {
        GX_NEAR, GX_NEAR_MIP_NEAR, GX_LIN_MIP_NEAR, GX_NEAR, GX_LINEAR, GX_NEAR_MIP_LIN, GX_LIN_MIP_LIN, GX_NEAR,
    };
    return kHwToGxFilter[get_bits(mode0, 3, 5)];
  }
  GXTexFilter mag_filter() const noexcept { return get_bits(mode0, 1, 4) != 0 ? GX_LINEAR : GX_NEAR; }
  GXBool has_mips() const noexcept { return (flags & 1u) != 0 ? GX_TRUE : GX_FALSE; }
  u32 mip_count() const noexcept { return has_mips() ? std::max<u32>(static_cast<u32>(max_lod()) + 1, 1u) : 1; }
  GXBool do_edge_lod() const noexcept { return get_bits(mode0, 1, 8) == 0 ? GX_TRUE : GX_FALSE; }
  float lod_bias() const noexcept { return static_cast<float>(static_cast<int8_t>(get_bits(mode0, 8, 9))) / 32.0f; }
  GXAnisotropy max_aniso() const noexcept { return static_cast<GXAnisotropy>(get_bits(mode0, 2, 19)); }
  GXBool bias_clamp() const noexcept { return get_bits(mode0, 1, 21) != 0 ? GX_TRUE : GX_FALSE; }
  float min_lod() const noexcept { return static_cast<float>(get_bits(mode1, 8, 0)) / 16.0f; }
  float max_lod() const noexcept { return static_cast<float>(get_bits(mode1, 8, 8)) / 16.0f; }

  // Custom flag for texture caching
  bool no_cache() const noexcept { return (flags & 0x80) != 0; }
  void set_no_cache(bool value) noexcept { flags = value ? flags | 0x80 : flags & ~0x80; }

  // Hacky workaround for an instances where incremental IDs are used for GXCopyTex, but the copy tex was invalidated
  // and the texture reference is still present.
  bool has_data() const noexcept { return reinterpret_cast<uintptr_t>(data) >= 0x10000; }
};
static_assert(sizeof(GXTexObj_) <= sizeof(GXTexObj), "GXTexObj too small!");
struct GXTlutObj_ {
  u32 tlut = 0;
  u32 loadTlut0 = 0;
  u16 numEntries = 0;
  const void* data = nullptr;
  GXTlutFmt format = GX_TL_IA8;
  u32 tlutObjId = 0;
  u32 tlutDataVersion = 0;
  u8 flags = 0;

  // Custom flag for texture caching
  bool no_cache() const noexcept { return (flags & 0x80) != 0; }
  void set_no_cache(bool value) noexcept { flags = value ? flags | 0x80 : flags & ~0x80; }
};
static_assert(sizeof(GXTlutObj_) <= sizeof(GXTlutObj), "GXTlutObj too small!");

namespace aurora::gfx {
// Keys describe source bytes, not the converted GPU format or sampler state.
// Object IDs select cache owners; metadata and content versions select images.
struct TextureDataKey {
  const void* data = nullptr;
  u32 width = 0, height = 0, format = 0, mipCount = 0, version = 0;

  static TextureDataKey from(const GXTexObj_& obj) noexcept {
    return {obj.data, obj.width(), obj.height(), obj.format(), obj.mip_count(), obj.texDataVersion};
  }
  bool matches(const GXTexObj_& obj) const noexcept {
    return data == obj.data && width == obj.width() && height == obj.height() &&
           format == obj.format() && mipCount == obj.mip_count() && version == obj.texDataVersion;
  }
};

struct PaletteDataKey {
  const void* data = nullptr;
  u32 id = 0, version = 0;
  GXTlutFmt format = GX_TL_IA8;
  u16 numEntries = 0;

  static PaletteDataKey from(const GXTlutObj_* obj) noexcept {
    return obj ? PaletteDataKey{obj->data, obj->tlutObjId, obj->tlutDataVersion, obj->format, obj->numEntries}
               : PaletteDataKey{};
  }
  bool matches(const GXTlutObj_& obj) const noexcept {
    return data == obj.data && id == obj.tlutObjId && version == obj.tlutDataVersion &&
           format == obj.format && numEntries == obj.numEntries;
  }
};

struct TextureBind {
  TextureHandle ref;
  GXTexObj_ texObj;
  TextureDataKey sourceData;
  PaletteDataKey paletteData;

  TextureBind() noexcept = default;
  TextureBind(const GXTexObj_& obj, TextureHandle handle, const GXTlutObj_* tlut = nullptr) noexcept
  : ref(std::move(handle)), texObj(obj), sourceData(TextureDataKey::from(obj)), paletteData(PaletteDataKey::from(tlut)) {}
  void reset() noexcept { ref.reset(); }
  // flat2D: the draw is orthographic, which never takes the anisotropic
  // filtering setting (tex_upscale::anisotropy).
  [[nodiscard]] wgpu::SamplerDescriptor get_descriptor(bool flat2D = false) const noexcept;
  operator bool() const noexcept { return ref.operator bool(); }
};
} // namespace aurora::gfx
