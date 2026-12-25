#include "gx.hpp"
#include "resident.hpp"
#include "water_map.hpp"
#include "command_processor.hpp"

#include "pipeline.hpp"
#include "../dolphin/vi/vi_internal.hpp"
#include "../webgpu/gpu.hpp"
#include "../internal.hpp"
#include "../gfx/common.hpp"
#include "../gfx/tex_palette_conv.hpp"
#include "../gfx/tex_upscale.hpp"
#include "../gfx/texture.hpp"
#include "../gfx/texture_convert.hpp"
#include "../gfx/upscale.hpp"
#include "../gfx/texture_replacement.hpp"
#include "gx_fmt.hpp"
#include "dolphin/gx/GXAurora.h"
#include "dolphin/gx/GXCommandList.h"

#include <absl/container/flat_hash_map.h>
#include <absl/container/flat_hash_set.h>
#include <tracy/Tracy.hpp>

#include <atomic>
#include <algorithm>
#include <array>
#include <bit>
#include <cfloat>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <mutex>
#include <optional>
#include <utility>

static aurora::Module Log("aurora::gx");

namespace aurora::gx {
using webgpu::g_device;
using webgpu::g_graphicsConfig;

GXState g_gxState{};

static wgpu::Sampler sEmptySampler;
static wgpu::Texture sEmptyTexture;
static wgpu::TextureView sEmptyTextureView;
static std::mutex sBindGroupLayoutMutex;
static absl::flat_hash_map<u32, wgpu::BindGroupLayout> sUniformBindGroupLayouts;
static absl::flat_hash_map<u32, std::pair<wgpu::BindGroupLayout, wgpu::BindGroupLayout>> sTextureBindGroupLayouts;
static wgpu::BindGroupLayout sTextureBindGroupLayout;
static wgpu::BindGroupLayout sSamplerBindGroupLayout;
static wgpu::PipelineLayout sPipelineLayout;
wgpu::BindGroup g_emptyTextureBindGroup;

namespace {
struct DynamicPaletteKey {
  const void* sourceIdentity = nullptr;
  u32 width = 0;
  u32 height = 0;
  u32 format = 0;

  bool operator==(const DynamicPaletteKey& rhs) const = default;
  template <typename H>
  friend H AbslHashValue(H h, const DynamicPaletteKey& key) {
    return H::combine(std::move(h), key.sourceIdentity, key.width, key.height, key.format);
  }
};

struct DynamicPaletteEntry {
  gfx::TextureHandle handle;
  u32 sourceRevision = 0;
  u32 tlutDataVersion = 0;
};

struct CachedTextureEntry {
  gfx::TextureHandle handle;
  gfx::TextureDataKey sourceData;
  gfx::PaletteDataKey paletteData;
  u32 lastUsed = 0;    // gfx::current_frame() of the last draw that resolved it
  u64 contentKey = 0;  // s_textureContentCache key, 0 when not content-addressed
  u64 previousPaletteKey = 0; // one alternate, subject to the normal content sweep
  gfx::PaletteDataKey previousPalette;
  bool previousUsed = false;
  bool written = false; // the game wrote its source since the conversion; recheck the bytes
};

// Converted textures by content. The game loads the same texture data again
// and again (a board's models and sprites after every event, minigame and
// menu), each time into a fresh heap block, so the texture object cache keyed
// on the source address misses. An identical reload reuses the conversion.
// Entries no texture object owns any more stay for MP6_TEXTURE_KEEP_SECONDS
// (default 10) so a reload right after the free still finds them.
struct ContentTextureEntry {
  gfx::TextureHandle handle;
  u32 unownedSince = 0; // content_clock() second it lost its last owner, 0 while owned
};

struct CachedTlutTextureEntry {
  gfx::TextureHandle handle;
  gfx::PaletteDataKey sourceData;
};

struct TlutObjectCache {
  CachedTlutTextureEntry tlutTexture;
  absl::flat_hash_map<DynamicPaletteKey, DynamicPaletteEntry> dynamicPaletteTextures;
  absl::flat_hash_set<u32> staticTextureUsers;
  u32 lastUsed = 0;
};

absl::flat_hash_map<u32, CachedTextureEntry> s_textureObjectCaches;
absl::flat_hash_map<u64, ContentTextureEntry> s_textureContentCache;
absl::flat_hash_map<u32, TlutObjectCache> s_tlutObjectCaches;
std::atomic_bool s_staticTextureCacheClearPending = false;

void do_clear_static_texture_cache() noexcept {
  s_textureObjectCaches.clear();
  s_textureContentCache.clear();
  for (auto& [_, cache] : s_tlutObjectCaches) {
    cache.staticTextureUsers.clear();
  }
  // Retire live static bindings as well as secondary cache entries. Destroyed
  // objects may retain an uploaded image, but their CPU source is no longer
  // guaranteed to exist. Copy images are unrelated to replacement reloads.
  for (u32 i = 0; i < MaxTextures; ++i) {
    const auto& obj = g_gxState.loadedTextures[i];
    const auto tlutIdx = static_cast<size_t>(obj.tlut);
    const bool retiredPalette = is_palette_format(obj.format()) && tlutIdx < g_gxState.loadedTluts.size() &&
                                g_gxState.loadedTluts[tlutIdx].no_cache();
    auto& bound = g_gxState.textures[i];
    if (!obj.no_cache() && !retiredPalette && !g_gxState.copyTextures.contains(bound.texObj.data)) {
      bound.texObj.texObjId = 0;
    }
  }
}

DynamicPaletteKey make_dynamic_palette_key(const GXTexObj_& obj, const GXState::CopyTextureRef& source) {
  return {
      .sourceIdentity = source.handle.get(),
      .width = obj.width(),
      .height = obj.height(),
      .format = obj.format(),
  };
}

void clear_texture_dependency(u32 texObjId, u32 tlutObjId) {
  if (texObjId == 0 || tlutObjId == 0) {
    return;
  }
  if (auto it = s_tlutObjectCaches.find(tlutObjId); it != s_tlutObjectCaches.end()) {
    it->second.staticTextureUsers.erase(texObjId);
    if (!it->second.tlutTexture.handle && it->second.dynamicPaletteTextures.empty() &&
        it->second.staticTextureUsers.empty()) {
      s_tlutObjectCaches.erase(it);
    }
  }
}

// A loaded GX slot may describe a depth operation or a copy destination.
// Only host images supported by convert_texture can be hashed and uploaded.
// GPU copies already have a texture handle and bypass this test.
bool can_upload_image(const GXTexObj_& obj) noexcept {
  if (!obj.has_data() || obj.width() == 0 || obj.height() == 0) return false;
  switch (obj.format()) {
  case GX_TF_I4:
  case GX_TF_I8:
  case GX_TF_IA4:
  case GX_TF_IA8:
  case GX_TF_RGB565:
  case GX_TF_RGB5A3:
  case GX_TF_RGBA8:
  case GX_TF_C4:
  case GX_TF_C8:
  case GX_TF_C14X2:
  case GX_TF_CMPR:
  case GX_TF_R8_PC:
  case GX_TF_RG8_PC:
  case GX_TF_RGBA8_PC:
  case GX_TF_BC1_PC:
    return true;
  default:
    return false;
  }
}

bool can_upload_palette(const GXTlutObj_& tlut) noexcept {
  return reinterpret_cast<uintptr_t>(tlut.data) >= 0x10000 && tlut.numEntries != 0 &&
         (tlut.format == GX_TL_IA8 || tlut.format == GX_TL_RGB565 || tlut.format == GX_TL_RGB5A3);
}

// Hash of everything a conversion reads: the texels with all mips, and the
// palette. 0 for formats the GX size rules don't cover.
u64 texture_content_key(const GXTexObj_& obj, const GXTlutObj_* tlut) noexcept {
  const u32 format = obj.format();
  if (obj.data == nullptr || format > GX_TF_CMPR) {
    return 0;
  }
  const u32 mips = obj.mip_count();
  const u32 bytes = GXGetTexBufferSize(obj.width(), obj.height(), format, mips > 1, mips);
  const u64 shape = u64{format} | u64{obj.width()} << 8 | u64{obj.height()} << 24 | u64{mips} << 40;
  u64 key = XXH3_64bits_withSeed(obj.data, bytes, shape);
  if (tlut != nullptr) {
    key = XXH3_64bits_withSeed(tlut->data, size_t{tlut->numEntries} * sizeof(u16),
                               key ^ (u64{tlut->numEntries} | u64{static_cast<u32>(tlut->format)} << 16));
  }
  return key != 0 ? key : 1;
}

gfx::TextureHandle find_content_texture(u64 contentKey) noexcept {
  if (contentKey == 0) {
    return {};
  }
  const auto it = s_textureContentCache.find(contentKey);
  return it != s_textureContentCache.end() ? it->second.handle : gfx::TextureHandle{};
}

void store_cached_texture(const GXTexObj_& obj, gfx::TextureHandle handle, const GXTlutObj_* tlut, u64 contentKey) {
  if (obj.texObjId == 0) {
    return;
  }

  if (contentKey != 0) {
    auto& content = s_textureContentCache[contentKey];
    content.handle = handle;
    content.unownedSince = 0;
  }
  const auto paletteData = gfx::PaletteDataKey::from(tlut);
  auto& entry = s_textureObjectCaches[obj.texObjId];
  if (entry.paletteData.id != paletteData.id) {
    clear_texture_dependency(obj.texObjId, entry.paletteData.id);
  }
  // Some draws alternate palettes on the same indexed image. Let the last
  // variant survive by content only: switching back still hashes the texels
  // and palette, and the normal sweep can reclaim it under memory pressure.
  // Limit this to one alternate, and retire rewrites in place immediately.
  const bool switchedPalette = entry.paletteData.id != 0 && paletteData.id != 0 &&
                               entry.paletteData.id != paletteData.id && !entry.written &&
                               entry.sourceData.matches(obj) && contentKey != 0 && entry.handle;
  const u64 previous = switchedPalette ? entry.contentKey : 0;
  if (entry.previousPaletteKey != 0 && entry.previousPaletteKey != contentKey && entry.previousPaletteKey != previous) {
    s_textureContentCache.erase(entry.previousPaletteKey);
  }
  if (entry.contentKey != 0 && entry.contentKey != contentKey && !switchedPalette) {
    s_textureContentCache.erase(entry.contentKey);
  }
  entry = {std::move(handle), gfx::TextureDataKey::from(obj), paletteData, gfx::current_frame(), contentKey,
           previous, previous != 0 ? entry.paletteData : gfx::PaletteDataKey{}, previous != 0};
  if (paletteData.id != 0) {
    s_tlutObjectCaches[paletteData.id].staticTextureUsers.insert(obj.texObjId);
  }
}

// [MP6] aurora_gx_forbid_host_reads(): see aurora.h. A lookup that would have
// read host memory returns what the object cache still holds and flags the
// bind, so it is resolved again once reading is allowed.
static bool s_hostReadsForbidden = false;
static bool s_hostReadSkipped = false;
// Binds that wanted host memory while it was forbidden (aurora_gx_host_read_skips).
static std::atomic<uint64_t> g_hostReadSkips{0};

gfx::TextureHandle get_tlut_texture(const GXTlutObj_& tlut) {
  const bool cacheable = tlut.tlutObjId != 0 && !tlut.no_cache();
  if (cacheable) {
    auto& cache = s_tlutObjectCaches[tlut.tlutObjId];
    cache.lastUsed = gfx::current_frame();
    if (cache.tlutTexture.handle && cache.tlutTexture.sourceData.matches(tlut)) {
      return cache.tlutTexture.handle;
    }
    if (s_hostReadsForbidden) {
      s_hostReadSkipped = true;
      return cache.tlutTexture.handle;
    }
    cache.dynamicPaletteTextures.clear();
    // Static conversions may already use this exact palette, even when its
    // GPU TLUT image has not been needed yet. Retain those users; invalidate
    // only stale dependencies instead of uploading correct images again.
    for (auto it = cache.staticTextureUsers.begin(); it != cache.staticTextureUsers.end();) {
      const auto image = s_textureObjectCaches.find(*it);
      if (image == s_textureObjectCaches.end() || !image->second.paletteData.matches(tlut)) {
        if (image != s_textureObjectCaches.end()) {
          s_textureObjectCaches.erase(image);
        }
        cache.staticTextureUsers.erase(it++);
      } else {
        ++it;
      }
    }
  }

  if (s_hostReadsForbidden) {
    s_hostReadSkipped = true;
    return {};
  }
  const auto handle = gfx::new_static_texture_2d(
      tlut.numEntries, 1, 1, gfx::tlut_texture_format(tlut.format),
      {static_cast<const u8*>(tlut.data), static_cast<size_t>(tlut.numEntries) * sizeof(u16)}, true, "Loaded TLUT");
  if (cacheable) {
    s_tlutObjectCaches[tlut.tlutObjId].tlutTexture = {handle, gfx::PaletteDataKey::from(&tlut)};
  }
  return handle;
}

static gfx::TextureHandle without_host_read(const GXTexObj_& obj) {
  s_hostReadSkipped = true;
  if (obj.texObjId != 0) {
    if (const auto it = s_textureObjectCaches.find(obj.texObjId); it != s_textureObjectCaches.end()) {
      return it->second.handle;
    }
  }
  return {};
}

gfx::TextureHandle resolve_static_texture(const GXTexObj_& obj, bool flat2D = false) {
  ZoneScoped;
  if (obj.texObjId != 0) {
    if (const auto it = s_textureObjectCaches.find(obj.texObjId); it != s_textureObjectCaches.end()) {
      auto& entry = it->second;
      if (entry.handle && !entry.written && entry.sourceData.matches(obj) && entry.paletteData.id == 0 &&
          (flat2D || !entry.handle->deferredMips)) {
        entry.lastUsed = gfx::current_frame();
        return entry.handle;
      }
    }
  }
  if (s_hostReadsForbidden) return without_host_read(obj);

  const u64 contentKey = obj.no_cache() ? 0 : texture_content_key(obj, nullptr);
  if (auto handle = find_content_texture(contentKey); handle && (flat2D || !handle->deferredMips)) {
    store_cached_texture(obj, handle, nullptr, contentKey);
    return handle;
  }
  gfx::TextureHandle handle;
  if (const auto replacement = gfx::texture_replacement::find_replacement(obj); replacement.has_value()) {
    handle = *replacement;
  } else {
#if DEBUG
    const auto name = gfx::texture_replacement::build_texture_replacement_name(obj);
    const auto nameStr = name.c_str();
#else
    const auto nameStr = "GX Static Texture";
#endif
    handle = gfx::new_static_texture_2d(obj.width(), obj.height(), obj.mip_count(), obj.format(),
                                        {static_cast<const uint8_t*>(obj.data), UINT32_MAX}, false, nameStr, flat2D);
  }
  if (!obj.no_cache()) {
    store_cached_texture(obj, handle, nullptr, contentKey);
  }
  return handle;
}

gfx::TextureHandle resolve_static_palette_texture(const GXTexObj_& obj, const GXTlutObj_& tlut) {
  ZoneScoped;
  if (obj.texObjId != 0 && tlut.tlutObjId != 0) {
    if (const auto it = s_textureObjectCaches.find(obj.texObjId); it != s_textureObjectCaches.end()) {
      auto& entry = it->second;
      if (entry.handle && !entry.written && entry.sourceData.matches(obj)) {
        if (entry.paletteData.matches(tlut)) {
          entry.lastUsed = gfx::current_frame();
          if (auto tlutIt = s_tlutObjectCaches.find(tlut.tlutObjId); tlutIt != s_tlutObjectCaches.end()) {
            tlutIt->second.lastUsed = entry.lastUsed;
          }
          return entry.handle;
        }
        // Prefetch or synchronous decoding can finish on the other
        // palette. A replay may follow a tick that never drew the image.
        // Use only a matching conversion still in the content cache.
        if (s_hostReadsForbidden && !obj.no_cache() && !tlut.no_cache() &&
            entry.previousPalette.matches(tlut)) {
          if (auto handle = find_content_texture(entry.previousPaletteKey)) {
            entry.previousUsed = true;
            entry.lastUsed = gfx::current_frame();
            return handle;
          }
        }
      }
    }
  }

  if (s_hostReadsForbidden) return without_host_read(obj);
  const bool cacheable = !obj.no_cache() && tlut.tlutObjId != 0 && !tlut.no_cache();
  const u64 contentKey = cacheable ? texture_content_key(obj, &tlut) : 0;
  if (auto handle = find_content_texture(contentKey)) {
    store_cached_texture(obj, handle, &tlut, contentKey);
    return handle;
  }
  gfx::TextureHandle handle;
  if (const auto replacement = gfx::texture_replacement::find_replacement(obj, tlut); replacement.has_value()) {
    handle = *replacement;
  } else {
    auto converted = gfx::convert_texture_palette(
        obj.format(), obj.width(), obj.height(), obj.mip_count(), {static_cast<const u8*>(obj.data), UINT32_MAX},
        tlut.format, tlut.numEntries, {static_cast<const u8*>(tlut.data), static_cast<size_t>(tlut.numEntries) * 2});
    if (converted.data.empty()) {
      return {};
    }
    handle =
        gfx::new_static_texture_2d(obj.width(), obj.height(), obj.mip_count(), GX_TF_RGBA8_PC,
                                   {converted.data.data(), converted.data.size()}, false, "GX Static Palette Texture");
    handle->hasArbitraryMips = converted.hasArbitraryMips;
  }
  if (cacheable) {
    store_cached_texture(obj, handle, &tlut, contentKey);
  }
  return handle;
}

gfx::TextureHandle resolve_dynamic_palette_texture(const GXTexObj_& obj, const GXState::CopyTextureRef& source,
                                                   const GXTlutObj_& tlut) {
  ZoneScoped;

  const auto tlutHandle = get_tlut_texture(tlut);
  // Anonymous/retired palettes have no persistent cache owner. A local entry
  // still leaves queued draws and the bound slot holding their GPU resources.
  DynamicPaletteEntry uncachedEntry;
  auto& entry = tlut.tlutObjId != 0 && !tlut.no_cache()
                    ? s_tlutObjectCaches[tlut.tlutObjId].dynamicPaletteTextures[make_dynamic_palette_key(obj, source)]
                    : uncachedEntry;
  // get_tlut_texture above marked this palette's cache as used this frame.
  const bool needsInitialConversion = !entry.handle;
  if (needsInitialConversion) {
    // Use source size instead of target (logical) size
    entry.handle = gfx::new_conv_texture(source.handle->size.width, source.handle->size.height, GX_TF_RGBA8,
                                         "GX Dynamic Palette Texture");
  }
  if (needsInitialConversion || entry.sourceRevision != source.revision ||
      entry.tlutDataVersion != tlut.tlutDataVersion) {
    gfx::queue_palette_conv({
        .variant = obj.format() == GX_TF_C4 ? gfx::tex_palette_conv::Variant::FromFloat4
                                            : gfx::tex_palette_conv::Variant::FromFloat8,
        .src = source.handle,
        .dst = entry.handle,
        .tlut = tlutHandle,
    });
    entry.sourceRevision = source.revision;
    entry.tlutDataVersion = tlut.tlutDataVersion;
  }
  return entry.handle;
}

u32 resolved_format_for_handle(const gfx::TextureHandle& handle) {
  if (!handle) {
    return GX_TF_RGBA8;
  }
  if (handle->gxFormat != gfx::InvalidTextureFormat) {
    return handle->gxFormat;
  }
  return GX_TF_RGBA8_PC;
}

template <typename T>
T round_away_from_zero(float value) noexcept {
  return static_cast<T>(value < 0.0f ? std::floor(value) : std::ceil(value));
}

std::pair<f32, f32> polygon_offset_for_cull_mode(GXCullMode cullMode) noexcept {
  if (cullMode == GX_CULL_FRONT) {
    return {g_gxState.backOffset, g_gxState.backScale};
  }
  return {g_gxState.frontOffset, g_gxState.frontScale};
}
} // namespace

static float map_logical_coord(float logical, uint32_t target, uint32_t logicalSize) noexcept {
  return static_cast<float>(static_cast<double>(logical) * static_cast<double>(target) /
                            static_cast<double>(logicalSize));
}

Vec2<uint32_t> logical_fb_size() noexcept {
  return gfx::is_offscreen() ? gfx::get_render_target_size() : vi::configured_fb_size();
}

gfx::Viewport map_logical_viewport(const gfx::Viewport& logicalViewport, bool useEfbLogicalSize) noexcept {
  if (g_gxState.viewportPolicy == AURORA_VIEWPORT_NATIVE) {
    return logicalViewport;
  }

  const auto [logicalFbWidth, logicalFbHeight] = useEfbLogicalSize ? vi::configured_fb_size() : logical_fb_size();
  const auto [targetWidth, targetHeight] = gfx::get_render_target_size();
  if (logicalFbWidth == 0 || logicalFbHeight == 0 || targetWidth == 0 || targetHeight == 0) {
    return logicalViewport;
  }

  // [MP6] Multiply before dividing, in double, and map both edges: a float
  // scale factor rounds, so an edge on the logical framebuffer's own border
  // (848 logical -> 1920 target) landed at 1919.9999 and the last target
  // column was never drawn.
  const float left = map_logical_coord(logicalViewport.left, targetWidth, logicalFbWidth);
  const float top = map_logical_coord(logicalViewport.top, targetHeight, logicalFbHeight);
  return {
      .left = left,
      .top = top,
      .width = map_logical_coord(logicalViewport.left + logicalViewport.width, targetWidth, logicalFbWidth) - left,
      .height = map_logical_coord(logicalViewport.top + logicalViewport.height, targetHeight, logicalFbHeight) - top,
      .znear = logicalViewport.znear,
      .zfar = logicalViewport.zfar,
  };
}

gfx::ClipRect map_logical_scissor(const gfx::ClipRect& logicalScissor, bool useEfbLogicalSize) noexcept {
  if (g_gxState.viewportPolicy == AURORA_VIEWPORT_NATIVE) {
    return logicalScissor;
  }

  const auto [logicalFbWidth, logicalFbHeight] = useEfbLogicalSize ? vi::configured_fb_size() : logical_fb_size();
  const auto [targetWidth, targetHeight] = gfx::get_render_target_size();
  if (logicalFbWidth == 0 || logicalFbHeight == 0 || targetWidth == 0 || targetHeight == 0) {
    return logicalScissor;
  }

  const float left = map_logical_coord(static_cast<float>(logicalScissor.x), targetWidth, logicalFbWidth);
  const float top = map_logical_coord(static_cast<float>(logicalScissor.y), targetHeight, logicalFbHeight);
  const float right =
      map_logical_coord(static_cast<float>(logicalScissor.x + logicalScissor.width), targetWidth, logicalFbWidth);
  const float bottom =
      map_logical_coord(static_cast<float>(logicalScissor.y + logicalScissor.height), targetHeight, logicalFbHeight);

  const auto mappedLeft = std::clamp(static_cast<int32_t>(std::floor(left)), 0, static_cast<int32_t>(targetWidth));
  const auto mappedTop = std::clamp(static_cast<int32_t>(std::floor(top)), 0, static_cast<int32_t>(targetHeight));
  const auto mappedRight =
      std::clamp(static_cast<int32_t>(std::ceil(right)), mappedLeft, static_cast<int32_t>(targetWidth));
  const auto mappedBottom =
      std::clamp(static_cast<int32_t>(std::ceil(bottom)), mappedTop, static_cast<int32_t>(targetHeight));

  return {
      .x = mappedLeft,
      .y = mappedTop,
      .width = mappedRight - mappedLeft,
      .height = mappedBottom - mappedTop,
  };
}

/* WS16 (mp6-native port, black-bar/boxing live-resize fix).
 *
 * g_gxState.logicalViewport/logicalScissor are the RAW arguments from the
 * game's own last GXSetViewport/GXSetScissor call, expressed in units of
 * "the logical framebuffer size AT THAT CALL" (every widened camera/2D
 * setup in this port passes mp6_widescreen_render_width() as this exact
 * width, by construction, matching whatever RenderMode->fbWidth was at
 * that moment). On real hardware that size is a process-lifetime constant,
 * so this is a non-issue there: GXSetViewport is set once and its effect
 * stays valid forever, matching a real HW register that never needs
 * resubmitting. This port's own dynamic-widescreen feature intentionally
 * breaks that invariant: RenderMode->fbWidth changes on every live window
 * resize (via VIConfigure, see vi.cpp's configure() below), independent of
 * whether the game ever re-issues GXSetViewport/GXSetScissor again -- and
 * several scene/camera/UI setups in this game run their OWN GXSetViewport
 * call exactly ONCE, matching the real-hardware idiom.
 *
 * map_logical_viewport()/map_logical_scissor() already recompute their
 * scale ratio every single frame (gfx::begin_frame(), lib/gfx/common.cpp:
 * "Refresh render viewport/scissor from logical in case FB size changed")
 * from a FRESH logical_fb_size() denominator -- but a STALE numerator
 * (this cached logicalViewport/logicalScissor, left over from whichever
 * GXSetViewport call happened before the resize) still maps to the WRONG
 * absolute rectangle even so: scaleX = newTargetWidth/newLogicalWidth,
 * applied to an old-logical-width-shaped rect, undershoots the new target.
 * Confirmed by direct capture + math: a live 1280x720->2560x1180 resize
 * left content filling only ~2085 of 2560px -- exactly
 * 2560*(848/1040), the ratio between the OLD (1280x720-derived, 848) and
 * NEW (2560x1180-derived, 1040) logical widths this port computes, i.e.
 * the frame was mapped using the NEW denominator against the STALE
 * numerator instead of a numerator that agrees with it.
 *
 * Fix: whenever vi::configure() (VIConfigure) actually changes
 * logical_fb_size()'s own non-offscreen source (vi::configured_fb_size()),
 * proportionally rescale the CACHED logicalViewport/logicalScissor from
 * the OLD size to the NEW one -- preserving whatever fraction of the
 * logical frame they covered (a full-frame viewport stays full-frame; a
 * genuine sub-rect, e.g. a split-screen half, stays the same fraction
 * too), so the very next map_logical_viewport()/map_logical_scissor() call
 * (already running every frame, see above) maps a numerator that once
 * again agrees with the fresh denominator -- with no dependency on the
 * game ever re-issuing GXSetViewport/GXSetScissor. Deliberately NOT hooked
 * inside logical_fb_size()/map_logical_viewport() themselves, since those
 * also run for OFFSCREEN targets (gfx::is_offscreen()) whose size
 * legitimately changes on every EFB-copy call for unrelated reasons (a
 * texture-copy destination's own size, nothing to do with this port's
 * live-resize tracking) -- rescaling on THOSE changes would corrupt a
 * viewport/scissor the game just correctly set for that specific copy.
 * vi::configure() is the one and only place logical_fb_size()'s onscreen
 * source actually changes, so hooking there has no such risk. A true
 * no-op whenever oldLogicalSize/newLogicalSize actually match (true every
 * tick except the rare one where a live resize -- or any other
 * VIConfigure call that changes size -- just happened) or either old axis
 * is zero (nothing sane to rescale against, e.g. a never-yet-configured
 * RenderMode). */
void rescale_logical_viewport_scissor(Vec2<uint32_t> oldLogicalSize, Vec2<uint32_t> newLogicalSize) noexcept {
  if (oldLogicalSize.x == 0 || oldLogicalSize.y == 0 || oldLogicalSize == newLogicalSize) {
    return;
  }
  const float scaleX = static_cast<float>(newLogicalSize.x) / static_cast<float>(oldLogicalSize.x);
  const float scaleY = static_cast<float>(newLogicalSize.y) / static_cast<float>(oldLogicalSize.y);
  auto& vp = g_gxState.logicalViewport;
  vp.left *= scaleX;
  vp.width *= scaleX;
  vp.top *= scaleY;
  vp.height *= scaleY;
  auto& sc = g_gxState.logicalScissor;
  sc.x = round_away_from_zero<int32_t>(static_cast<float>(sc.x) * scaleX);
  sc.width = round_away_from_zero<int32_t>(static_cast<float>(sc.width) * scaleX);
  sc.y = round_away_from_zero<int32_t>(static_cast<float>(sc.y) * scaleY);
  sc.height = round_away_from_zero<int32_t>(static_cast<float>(sc.height) * scaleY);
}

void set_logical_viewport(const gfx::Viewport& viewport) noexcept {
  g_gxState.logicalViewport = viewport;
  set_render_viewport(map_logical_viewport(viewport));
}

void set_render_viewport(const gfx::Viewport& viewport) noexcept {
  g_gxState.renderViewport = viewport;
  gfx::set_viewport(viewport);
}

Mat4x4<float> viewport_clip_projection(const Mat4x4<float>& proj) noexcept {
#ifdef __EMSCRIPTEN__
  const auto& vp = g_gxState.renderViewport;
  const auto size = gfx::get_render_target_size();
  gfx::Viewport clipped = vp;
  if (!gfx::clip_viewport_to_target(clipped, static_cast<float>(size.x), static_cast<float>(size.y)) ||
      clipped.width <= 0.f || clipped.height <= 0.f || vp.width <= 0.f || vp.height <= 0.f) {
    return proj;
  }
  // Pixel x = left + (ndc.x + 1) / 2 * width must hold for the clipped
  // viewport too (y runs down from top, ndc.y up): ndc' = s * ndc + o,
  // applied in clip space as x' = s * x + o * w.
  const float sx = vp.width / clipped.width;
  const float ox = (2.f * (vp.left - clipped.left) + vp.width - clipped.width) / clipped.width;
  const float sy = vp.height / clipped.height;
  const float oy = (clipped.height - 2.f * (vp.top - clipped.top) - vp.height) / clipped.height;
  Mat4x4<float> out = proj;
  out.m0 = proj.m0 * Vec4<float>{sx, sx, sx, sx} + proj.m3 * Vec4<float>{ox, ox, ox, ox};
  out.m1 = proj.m1 * Vec4<float>{sy, sy, sy, sy} + proj.m3 * Vec4<float>{oy, oy, oy, oy};
  return out;
#else
  return proj;
#endif
}

void set_logical_scissor(const gfx::ClipRect& scissor) noexcept {
  g_gxState.logicalScissor = scissor;
  set_render_scissor(map_logical_scissor(g_gxState.logicalScissor));
}

void set_render_scissor(const gfx::ClipRect& scissor) noexcept {
  g_gxState.renderScissor = scissor;
  gfx::set_scissor(scissor);
}

const gfx::TextureBind& get_texture(GXTexMapID id) noexcept { return g_gxState.textures[static_cast<size_t>(id)]; }

void evict_texture_object(u32 texObjId) noexcept {
  if (const auto it = s_textureObjectCaches.find(texObjId); it != s_textureObjectCaches.end()) {
    clear_texture_dependency(texObjId, it->second.paletteData.id);
    s_textureObjectCaches.erase(it);
  }
  // If there is a loaded slot with this ID, mark it as no_cache to avoid inserting it when it's resolved.
  // This also handles the case where the texture was created, loaded, and immediately destroyed before we resolved it.
  for (auto& obj : g_gxState.loadedTextures) {
    if (obj.texObjId == texObjId) {
      obj.set_no_cache(true);
    }
  }
}

void evict_tlut_object(u32 tlutObjId) noexcept {
  if (const auto it = s_tlutObjectCaches.find(tlutObjId); it != s_tlutObjectCaches.end()) {
    for (const u32 texObjId : it->second.staticTextureUsers) {
      s_textureObjectCaches.erase(texObjId);
    }
    s_tlutObjectCaches.erase(it);
  }
  // If there is a loaded slot with this ID, mark it as no_cache to avoid inserting it when it's resolved.
  // This also handles the case where the texture was created, loaded, and immediately destroyed before we resolved it.
  for (auto& obj : g_gxState.loadedTluts) {
    if (obj.tlutObjId == tlutObjId) {
      obj.set_no_cache(true);
    }
  }
}

// GX has no "texture freed" call: the game frees textures with its heap. The
// host reports each released block or heap (aurora_texture_sources_released),
// and conversions read from there are dropped at the end of the frame, so GPU
// memory follows the game's own memory. Textures that are only drawn now and
// then stay converted while their source lives.
static std::mutex g_releasedMutex;
static std::vector<std::pair<uintptr_t, uintptr_t>> g_releasedRanges;
// Copy destinations written this frame. A release reported in the same frame
// may predate the copy into reused memory, so those copies stay.
static absl::flat_hash_set<const void*> s_copiedThisFrame;

uint64_t g_copyTextureWrites = 0;
void note_copy_texture(const void* dest) noexcept {
  s_copiedThisFrame.insert(dest);
  ++g_copyTextureWrites;
}
void evict_copy_texture(const void* dest) noexcept;

static void drop_released_textures() noexcept {
  std::vector<std::pair<uintptr_t, uintptr_t>> ranges;
  absl::flat_hash_set<const void*> copiedThisFrame;
  copiedThisFrame.swap(s_copiedThisFrame);
  {
    std::lock_guard lock{g_releasedMutex};
    if (g_releasedRanges.empty()) return;
    ranges.swap(g_releasedRanges);
  }
  std::sort(ranges.begin(), ranges.end());
  size_t merged = 0;
  for (const auto& range : ranges) {
    if (merged != 0 && range.first <= ranges[merged - 1].second) {
      ranges[merged - 1].second = std::max(ranges[merged - 1].second, range.second);
    } else {
      ranges[merged++] = range;
    }
  }
  ranges.resize(merged);
  const auto released = [&](const void* p) {
    const auto at = reinterpret_cast<uintptr_t>(p);
    auto it = std::upper_bound(ranges.begin(), ranges.end(), at,
                               [](uintptr_t value, const auto& range) { return value < range.first; });
    return it != ranges.begin() && at < (--it)->second;
  };
  // An EFB copy outranks memory at its destination, so once that memory is
  // freed the copy must go too: a texture the game later writes there (the
  // instruction preview after the bus menu) would otherwise sample the copy.
  std::vector<const void*> copyDests;
  for (const auto& [dest, _] : g_gxState.copyTextures) {
    if (released(dest) && !copiedThisFrame.contains(dest)) copyDests.push_back(dest);
  }
  for (const auto& [key, _] : g_gxState.copyTextureCache) {
    if (released(key.dest) && !copiedThisFrame.contains(key.dest)) copyDests.push_back(key.dest);
  }
  for (const void* dest : copyDests) evict_copy_texture(dest);
  for (auto it = s_textureObjectCaches.begin(); it != s_textureObjectCaches.end();) {
    auto& entry = it->second;
    if (entry.previousPalette.id != 0 && released(entry.previousPalette.data)) entry.previousPalette = {};
    if (released(entry.sourceData.data) || (entry.paletteData.id != 0 && released(entry.paletteData.data))) {
      clear_texture_dependency(it->first, entry.paletteData.id);
      s_textureObjectCaches.erase(it++);
    } else {
      ++it;
    }
  }
  for (auto it = s_tlutObjectCaches.begin(); it != s_tlutObjectCaches.end();) {
    auto& cache = it->second;
    if (cache.tlutTexture.handle && released(cache.tlutTexture.sourceData.data)) {
      cache.tlutTexture = {};
      cache.dynamicPaletteTextures.clear();
    }
    if (!cache.tlutTexture.handle && cache.dynamicPaletteTextures.empty() && cache.staticTextureUsers.empty()) {
      s_tlutObjectCaches.erase(it++);
    } else {
      ++it;
    }
  }
}

// Some textures are drawn into by the game itself (Mowtown's mowed lawn), and
// GXInitTexObj's version is only a sampled fingerprint, so a small edit leaves
// it unchanged. Like the GameCube, the game flushes the CPU cache over what it
// wrote before the GPU reads it; the host reports those flushes
// (aurora_texture_sources_written). Conversions and binds read from there are
// rechecked at their next draw: unchanged bytes find their conversion by
// content, changed bytes convert again.
static std::mutex g_writtenMutex;
static std::vector<std::pair<uintptr_t, uintptr_t>> g_writtenRanges;
static std::atomic_bool g_writtenPending{false};

static uintptr_t texture_source_end(const gfx::TextureDataKey& key) noexcept {
  const auto begin = reinterpret_cast<uintptr_t>(key.data);
  if (key.format > GX_TF_CMPR) return begin + 1;
  return begin + GXGetTexBufferSize(key.width, key.height, key.format, key.mipCount > 1, key.mipCount);
}

static void apply_written_textures() noexcept {
  std::vector<std::pair<uintptr_t, uintptr_t>> ranges;
  {
    std::lock_guard lock{g_writtenMutex};
    ranges.swap(g_writtenRanges);
  }
  if (ranges.empty()) return;
  const auto written = [&](const void* data, uintptr_t end) {
    const auto begin = reinterpret_cast<uintptr_t>(data);
    if (data == nullptr) return false;
    for (const auto& range : ranges) {
      if (begin < range.second && range.first < end) return true;
    }
    return false;
  };
  const auto palette_written = [&](const gfx::PaletteDataKey& key) {
    return key.id != 0 && written(key.data, reinterpret_cast<uintptr_t>(key.data) + size_t{key.numEntries} * 2);
  };
  for (auto& [_, entry] : s_textureObjectCaches) {
    if (palette_written(entry.previousPalette)) entry.previousPalette = {};
    if (written(entry.sourceData.data, texture_source_end(entry.sourceData)) || palette_written(entry.paletteData)) {
      entry.written = true;
    }
  }
  for (auto& [_, cache] : s_tlutObjectCaches) {
    if (cache.tlutTexture.handle && palette_written(cache.tlutTexture.sourceData)) {
      cache.tlutTexture = {};
      cache.dynamicPaletteTextures.clear();
    }
  }
  for (auto& bind : g_gxState.textures) {
    if (bind.ref && !g_gxState.copyTextures.contains(bind.texObj.data) &&
        (written(bind.sourceData.data, texture_source_end(bind.sourceData)) || palette_written(bind.paletteData))) {
      bind.reset();
    }
  }
}

// A slower fallback for sources the host never reports: textures no draw has
// used for MP6_TEXTURE_IDLE_SECONDS (default 30, 0 keeps them) are dropped.
// Bound textures stay.
static bool texture_bound(const gfx::TextureHandle& handle) noexcept {
  for (const auto& bind : g_gxState.textures) {
    if (bind.ref == handle) return true;
  }
  return false;
}

static std::atomic_int g_textureIdleOverride{0};
} // namespace aurora::gx
namespace aurora::gfx {
void set_texture_idle_seconds(int seconds) noexcept { gx::g_textureIdleOverride.store(seconds, std::memory_order_relaxed); }
} // namespace aurora::gfx
namespace aurora::gx {

static void expire_content_textures(u32 second, u32 keepSeconds) noexcept;

static void sweep_content_textures() noexcept {
  using Clock = std::chrono::steady_clock;
  static const Clock::time_point start = Clock::now();
  static u32 lastSecond = 0;
  static const u32 envKeepSeconds = [] {
    const char* env = std::getenv("MP6_TEXTURE_KEEP_SECONDS");
    return env != nullptr && env[0] != '\0' ? static_cast<u32>(std::max(0, std::atoi(env))) : 10u;
  }();
  // +1 so 0 stays free to mean "owned".
  const u32 second = static_cast<u32>(std::chrono::duration_cast<std::chrono::seconds>(Clock::now() - start).count()) + 1;
  if (second == lastSecond) return;
  lastSecond = second;
  // A host under memory pressure (the web GPU budget) keeps nothing unowned.
  const u32 keepSeconds = g_textureIdleOverride.load(std::memory_order_relaxed) > 0 ? 0 : envKeepSeconds;
  expire_content_textures(second, keepSeconds);
}

static void expire_content_textures(u32 second, u32 keepSeconds) noexcept {
  absl::flat_hash_set<u64> owned;
  owned.reserve(s_textureObjectCaches.size());
  for (auto& [_, entry] : s_textureObjectCaches) {
    if (entry.contentKey != 0) owned.insert(entry.contentKey);
    // With zero retention a sweep can fall between the tick and its
    // replays. Protect a palette used since the last sweep, then let
    // the next sweep reclaim it if draws stopped alternating.
    if (entry.previousUsed && entry.previousPalette.id != 0) owned.insert(entry.previousPaletteKey);
    entry.previousUsed = false;
  }
  for (auto it = s_textureContentCache.begin(); it != s_textureContentCache.end();) {
    auto& entry = it->second;
    if (owned.contains(it->first)) {
      entry.unownedSince = 0;
    } else if (entry.unownedSince == 0 && keepSeconds != 0) {
      entry.unownedSince = second;
    } else if (keepSeconds == 0 || second - entry.unownedSince >= keepSeconds) {
      s_textureContentCache.erase(it++);
      continue;
    }
    ++it;
  }
}

void sweep_idle_textures() noexcept {
  drop_released_textures();
  sweep_content_textures();
  using Clock = std::chrono::steady_clock;
  static const int envIdleSeconds = [] {
    const char* env = std::getenv("MP6_TEXTURE_IDLE_SECONDS");
    return env != nullptr && env[0] != '\0' ? std::max(0, std::atoi(env)) : 30;
  }();
  // A host under memory pressure (the web GPU budget) may shorten it.
  const int overrideSeconds = g_textureIdleOverride.load(std::memory_order_relaxed);
  const int idleSeconds =
      envIdleSeconds == 0 ? 0 : overrideSeconds > 0 ? std::min(overrideSeconds, envIdleSeconds) : envIdleSeconds;
  if (idleSeconds == 0) return;
  // The frame counter at each of the last few one-second marks: a texture is
  // idle when no frame since `idleSeconds` ago resolved it.
  static std::array<u32, 16> marks{};
  static size_t markCount = 0;
  static Clock::time_point nextMark{};
  const auto now = Clock::now();
  if (now < nextMark) return;
  nextMark = now + std::chrono::seconds(1);
  marks[markCount++ % marks.size()] = gfx::current_frame();
  if (markCount <= static_cast<size_t>(idleSeconds)) return;
  const u32 idleBefore = marks[(markCount - 1 - static_cast<size_t>(idleSeconds)) % marks.size()];
  const u32 frame = gfx::current_frame();
  const auto idle = [&](u32 lastUsed) { return frame - lastUsed > frame - idleBefore; };
  for (auto it = s_textureObjectCaches.begin(); it != s_textureObjectCaches.end();) {
    if (idle(it->second.lastUsed) && !texture_bound(it->second.handle)) {
      clear_texture_dependency(it->first, it->second.paletteData.id);
      s_textureObjectCaches.erase(it++);
    } else {
      ++it;
    }
  }
  for (auto it = s_tlutObjectCaches.begin(); it != s_tlutObjectCaches.end();) {
    auto& cache = it->second;
    if (cache.staticTextureUsers.empty() && idle(cache.lastUsed)) {
      bool bound = false;
      for (const auto& [_, entry] : cache.dynamicPaletteTextures) bound = bound || texture_bound(entry.handle);
      if (!bound) {
        s_tlutObjectCaches.erase(it++);
        continue;
      }
    }
    ++it;
  }
}

void clear_copy_texture_cache() noexcept {
  g_gxState.copyTextures.clear();
  g_gxState.copyTextureCache.clear();
  for (auto& [_, cache] : s_tlutObjectCaches) {
    cache.dynamicPaletteTextures.clear();
  }
}

} // namespace aurora::gx

extern "C" void aurora_texture_fingerprint_forget(const void* begin, const void* end);

extern "C" void aurora_texture_sources_released(const void* begin, const void* end) {
  if (begin >= end) return;
  aurora_texture_fingerprint_forget(begin, end);
  std::lock_guard lock{aurora::gx::g_releasedMutex};
  aurora::gx::g_releasedRanges.emplace_back(reinterpret_cast<uintptr_t>(begin), reinterpret_cast<uintptr_t>(end));
}

void aurora_gx_forbid_host_reads(int forbid) { aurora::gx::s_hostReadsForbidden = forbid != 0; }
uint64_t aurora_gx_host_read_skips(void) { return aurora::gx::g_hostReadSkips.load(std::memory_order_relaxed); }

// [MP6] Texture prefetch (aurora.h). A mirror of the decoder's texture and
// TLUT slots follows the stream's texture commands the way handle_bp and the
// GX_AURORA_LOAD_TEXOBJ/LOAD_TLUT handlers set them; at each draw the slots
// changed since the last one are resolved as resolve_sampled_textures would
// (it may sample any of them), reading host memory now. Slots the stream never
// loads start as the decoder's own, all due at the first draw: a texture bound
// earlier and rewritten since is read again too.
namespace aurora::gx {
namespace {
struct Prefetch {
  std::array<GXTexObj_, MaxTextures> tex;
  std::array<GXTlutObj_, MaxTluts> tlut;
  std::array<u32, 0x100> bp;
  const void* copyDest = nullptr;
  // Only destinations that do not already have a GPU copy. Never
  // publish the prediction into the real copy cache.
  std::vector<const void*> newCopies;
  u32 dirty = 0;
  u32 resolved = 0;
  bool unsafe = false;
};
Prefetch s_prefetch;

u32 prefetch_be32(const u8* p) { return u32{p[0]} << 24 | u32{p[1]} << 16 | u32{p[2]} << 8 | u32{p[3]}; }
u64 prefetch_be64(const u8* p) { return u64{prefetch_be32(p)} << 32 | prefetch_be32(p + 4); }

void prefetch_bp(u32 value) {
  auto& pf = s_prefetch;
  const u32 regId = value >> 24 & 0xFF;
  if (regId == 0xFE) {
    pf.bp[0xFE] = value & 0x00FFFFFF;
    return;
  }
  const u32 mask = pf.bp[0xFE];
  pf.bp[0xFE] = 0x00FFFFFF;
  const u32 merged = (pf.bp[regId] & ~mask) | (value & mask);
  value = regId << 24 | (merged & 0x00FFFFFF);
  if (pf.bp[regId] == value && regId != 0x52 && regId != 0x65 && regId != 0x00) return;
  pf.bp[regId] = value;
  if (regId == 0x52) {
    // GXCopyTex executes here, after the destination command. A draw
    // before this write still needs the original CPU texture. Display
    // copies (bit 14) do not produce an image at the texture destination.
    const void* dest = pf.copyDest;
    if (!(value & (1u << 14)) && dest && !g_gxState.copyTextures.contains(dest) &&
        std::find(pf.newCopies.begin(), pf.newCopies.end(), dest) == pf.newCopies.end()) {
      pf.newCopies.push_back(dest);
      // The real copy invalidates earlier binds. An indexed copy now
      // needs its palette uploaded separately even without a new bind.
      for (u32 i = 0; i < MaxTextures; ++i) {
        if (pf.tex[i].data == dest) pf.dirty |= 1u << i;
      }
    }
    return;
  }
  if (regId == 0x65) {
    const u32 idx = value & 0x3FF;
    if (idx < MaxTluts) {
      pf.tlut[idx].loadTlut0 = pf.bp[0x64];
      pf.tlut[idx].numEntries = static_cast<u16>((value >> 10 & 0x3FF) + 1);
      for (u32 i = 0; i < MaxTextures; ++i) {
        if (static_cast<u32>(pf.tex[i].tlut) == idx) pf.dirty |= 1u << i;
      }
    }
    return;
  }
  if (!((regId >= 0x80u && regId <= 0x9Bu) || (regId >= 0xA0u && regId <= 0xBBu))) return;
  const u32 local = regId - 0x80u;
  const u32 slot = (local & 3u) + (((local >> 5) & 1u) << 2);
  auto& obj = pf.tex[slot];
  switch ((local & 0x1Fu) >> 2) {
  case 0: obj.mode0 = value; break;
  case 1: obj.mode1 = value; pf.dirty |= 1u << slot; break;
  case 2:
    obj.image0 = value;
    obj.mWidth = 0;
    obj.mHeight = 0;
    obj.mFormat = gfx::InvalidTextureFormat;
    pf.dirty |= 1u << slot;
    break;
  case 5: obj.image3 = value; break;
  default: break;
  }
}

void prefetch_resolve(u32 slot) {
  auto& pf = s_prefetch;
  const GXTexObj_& obj = pf.tex[slot];
  if (!obj.has_data()) return;
  const bool copy = g_gxState.copyTextures.contains(obj.data) ||
                    std::find(pf.newCopies.begin(), pf.newCopies.end(), obj.data) != pf.newCopies.end();
  if (!copy && !can_upload_image(obj)) return;
  if (is_palette_format(obj.format())) {
    const auto idx = static_cast<size_t>(obj.tlut);
    if (idx >= MaxTluts) return;
    const GXTlutObj_& tlut = pf.tlut[idx];
    if (!can_upload_palette(tlut)) return;
    if (copy) {
      (void)get_tlut_texture(tlut);
    } else {
      (void)resolve_static_palette_texture(obj, tlut);
    }
  } else if (!copy) {
    (void)resolve_static_texture(obj);
  }
  ++pf.resolved;
}
} // namespace
} // namespace aurora::gx

void aurora_gx_prefetch_begin(void) {
  using namespace aurora::gx;
  if (g_writtenPending.load(std::memory_order_relaxed) && g_writtenPending.exchange(false, std::memory_order_acquire)) {
    apply_written_textures();
  }
  if (s_staticTextureCacheClearPending.load(std::memory_order_relaxed) &&
      s_staticTextureCacheClearPending.exchange(false, std::memory_order_acq_rel)) {
    do_clear_static_texture_cache();
  }
  auto& pf = s_prefetch;
  pf.tex = g_gxState.loadedTextures;
  pf.tlut = g_gxState.loadedTluts;
  pf.bp = g_gxState.bpRegCache;
  pf.copyDest = g_gxState.texCopyDest;
  pf.newCopies.clear();
  pf.dirty = (1u << MaxTextures) - 1u;
  pf.resolved = 0;
  pf.unsafe = false;
}

void aurora_gx_prefetch_command(const uint8_t* cmd, uint32_t size) {
  using namespace aurora::gx;
  auto& pf = s_prefetch;
  if (size == 0 || pf.unsafe) return;
  const auto draw = [&pf] {
    if (pf.dirty == 0) return;
    for (u32 i = 0; i < MaxTextures; ++i) {
      if (pf.dirty & 1u << i) prefetch_resolve(i);
    }
    pf.dirty = 0;
  };
  if (cmd[0] >= 0x80) {
    draw();
    return;
  }
  if ((cmd[0] & 0xF8u) == (GX_LOAD_BP_REG & 0xF8u)) { // one BP write, or a run of them
    for (u32 pos = 0; pos + 5 <= size && (cmd[pos] & 0xF8u) == (GX_LOAD_BP_REG & 0xF8u); pos += 5) {
      prefetch_bp(prefetch_be32(cmd + pos + 1));
    }
    return;
  }
  if (cmd[0] != GX_AURORA || size < 3) return;
  const u32 sub = u32{cmd[1]} << 8 | cmd[2];
  const u8* p = cmd + 3;
  if (sub == GX_AURORA_DRAW_SIZED || sub == GX_AURORA_DRAW_INDEXED || sub == GX2_DRAW_RESIDENT ||
      sub == GX2_DRAW_RESIDENT_SAMPLES || sub == GX2_DRAW_RESIDENT_RANGES) {
    draw();
  } else if (sub == GX_AURORA_LOAD_COPY_DEST && size >= 3 + 8) {
    pf.copyDest = reinterpret_cast<const void*>(prefetch_be64(p));
  } else if (sub == GX_AURORA_LOAD_TEXOBJ && size >= 3 + 34) {
    const u32 slot = p[0];
    if (slot >= MaxTextures) return;
    auto& obj = pf.tex[slot];
    obj.data = reinterpret_cast<const void*>(prefetch_be64(p + 1));
    obj.mWidth = prefetch_be32(p + 9);
    obj.mHeight = prefetch_be32(p + 13);
    obj.mFormat = prefetch_be32(p + 17);
    obj.tlut = static_cast<GXTlut>(prefetch_be32(p + 21));
    if (p[25] != 0) {
      obj.flags |= 1u;
    } else {
      obj.flags &= ~1u;
    }
    obj.texObjId = prefetch_be32(p + 26);
    obj.texDataVersion = prefetch_be32(p + 30);
    obj.set_no_cache(false);
    pf.dirty |= 1u << slot;
  } else if (sub == GX_AURORA_LOAD_TLUT && size >= 3 + 23) {
    const u32 idx = p[0];
    if (idx >= MaxTluts) return;
    auto& tlut = pf.tlut[idx];
    tlut.data = reinterpret_cast<const void*>(prefetch_be64(p + 1));
    tlut.format = static_cast<GXTlutFmt>(prefetch_be32(p + 9));
    tlut.numEntries = static_cast<u16>(u32{p[13]} << 8 | p[14]);
    tlut.tlutObjId = prefetch_be32(p + 15);
    tlut.tlutDataVersion = prefetch_be32(p + 19);
    tlut.set_no_cache(false);
    for (u32 i = 0; i < MaxTextures; ++i) {
      if (static_cast<u32>(pf.tex[i].tlut) == idx) pf.dirty |= 1u << i;
    }
  } else if (sub == GX_AURORA_DESTROY_TEXOBJ || sub == GX_AURORA_DESTROY_TLUT || sub == GX_AURORA_DESTROY_COPY_TEX) {
    // The decoder drops a cache entry part way through: what the stream draws
    // after it is resolved again then, and only host memory has it.
    pf.unsafe = true;
  }
}

int aurora_gx_prefetch_end(uint32_t* resolved) {
  using namespace aurora::gx;
  if (resolved != nullptr) *resolved = s_prefetch.resolved;
  return s_prefetch.unsafe ? 0 : 1;
}
extern "C" void aurora_texture_sources_written(const void* begin, const void* end) {
  if (begin >= end) return;
  aurora_texture_fingerprint_forget(begin, end);
  aurora::gx::resident::note_written(begin, end); // [MP6] resident arrays the game rewrote
  {
    std::lock_guard lock{aurora::gx::g_writtenMutex};
    aurora::gx::g_writtenRanges.emplace_back(reinterpret_cast<uintptr_t>(begin), reinterpret_cast<uintptr_t>(end));
  }
  aurora::gx::g_writtenPending.store(true, std::memory_order_release);
}

namespace aurora::gx {
void clear_static_texture_cache() noexcept { s_staticTextureCacheClearPending.store(true, std::memory_order_release); }
bool static_texture_cache_clear_pending() noexcept {
  return s_staticTextureCacheClearPending.load(std::memory_order_acquire);
}

void evict_copy_texture(const void* dest) noexcept {
  absl::flat_hash_set<const void*> sourceIdentities;
  if (const auto it = g_gxState.copyTextures.find(dest); it != g_gxState.copyTextures.end()) {
    if (it->second.handle) {
      sourceIdentities.insert(it->second.handle.get());
    }
    g_gxState.copyTextures.erase(it);
  }

  for (auto it = g_gxState.copyTextureCache.begin(); it != g_gxState.copyTextureCache.end();) {
    if (it->first.dest == dest) {
      if (it->second.handle) {
        sourceIdentities.insert(it->second.handle.get());
      }
      g_gxState.copyTextureCache.erase(it++);
    } else {
      ++it;
    }
  }

  if (sourceIdentities.empty()) {
    return;
  }

  for (auto& [_, cache] : s_tlutObjectCaches) {
    for (auto it = cache.dynamicPaletteTextures.begin(); it != cache.dynamicPaletteTextures.end();) {
      if (sourceIdentities.contains(it->first.sourceIdentity)) {
        cache.dynamicPaletteTextures.erase(it++);
      } else {
        ++it;
      }
    }
  }
}

// A projection change alone must never read a retired GX source. Its
// already-bound GPU image may legitimately outlive both the object and
// its backing heap. Check only when a bound sprite changes to 3D.
static bool can_promote_sprite(const GXTexObj_& obj) noexcept {
  if (obj.no_cache() || s_hostReadsForbidden) return false;
  const auto it = s_textureObjectCaches.find(obj.texObjId);
  if (it == s_textureObjectCaches.end() || !it->second.sourceData.matches(obj)) return false;
  // Releases are normally drained by the end-of-frame sweep.
  const auto address = reinterpret_cast<uintptr_t>(obj.data);
  std::lock_guard lock{g_releasedMutex};
  return std::none_of(g_releasedRanges.begin(), g_releasedRanges.end(), [address](const auto& range) {
    return address >= range.first && address < range.second;
  });
}

void resolve_sampled_textures(const ShaderInfo& info) noexcept {
  ZoneScoped;
  if (g_writtenPending.load(std::memory_order_relaxed) && g_writtenPending.exchange(false, std::memory_order_acquire)) {
    apply_written_textures();
  }
  // UI replacement reload requests are consumed on the render producer, before
  // the binding fast path. No atomic RMW on ordinary draws or texture misses.
  if (s_staticTextureCacheClearPending.load(std::memory_order_relaxed) &&
      s_staticTextureCacheClearPending.exchange(false, std::memory_order_acq_rel)) {
    do_clear_static_texture_cache();
  }

  const bool flat2D = g_gxState.projType == GX_ORTHOGRAPHIC;
  for (u32 i = 0; i < MaxTextures; ++i) {
    if (!info.sampledTextures.test(i)) {
      continue;
    }

    const auto& obj = g_gxState.loadedTextures[i];
    auto& textureBind = g_gxState.textures[i];
    const bool palette = is_palette_format(obj.format());
    const auto tlutIdx = static_cast<size_t>(obj.tlut);
    const GXTlutObj_* tlut = palette && tlutIdx < g_gxState.loadedTluts.size()
                                ? &g_gxState.loadedTluts[tlutIdx] : nullptr;
    if (textureBind.ref && obj.texObjId != 0 && obj.texObjId == textureBind.texObj.texObjId &&
        textureBind.sourceData.matches(obj) &&
        (flat2D || !textureBind.ref->deferredMips || !can_promote_sprite(obj)) &&
        (!palette || (tlut && tlut->tlutObjId != 0 && textureBind.paletteData.matches(*tlut)))) {
      continue;
    }

    gfx::TextureHandle handle;
    s_hostReadSkipped = false;
    const auto copyIt = g_gxState.copyTextures.find(obj.data);
    const GXState::CopyTextureRef* copyRef = copyIt != g_gxState.copyTextures.end() ? &copyIt->second : nullptr;
    if (palette) {
      if (tlut && can_upload_palette(*tlut)) {
        if (copyRef != nullptr) {
          handle = resolve_dynamic_palette_texture(obj, *copyRef, *tlut);
        } else if (can_upload_image(obj)) {
          handle = resolve_static_palette_texture(obj, *tlut);
        }
      }
    } else if (copyRef != nullptr) {
      handle = copyRef->handle;
    } else if (can_upload_image(obj)) {
      handle = resolve_static_texture(obj, flat2D);
    }

    textureBind = gfx::TextureBind{obj, std::move(handle), tlut};
    textureBind.texObj.mFormat = resolved_format_for_handle(textureBind.ref);
    // Not what the object asks for: look again at the next draw that may read.
    if (s_hostReadSkipped) {
      textureBind.texObj.texObjId = 0;
      g_hostReadSkips.fetch_add(1, std::memory_order_relaxed);
    }
  }
}

static inline wgpu::BlendFactor to_blend_factor(GXBlendFactor fac, bool isDst) {
  switch (fac) {
    DEFAULT_FATAL("invalid blend factor {}", underlying(fac));
  case GX_BL_ZERO:
    return wgpu::BlendFactor::Zero;
  case GX_BL_ONE:
    return wgpu::BlendFactor::One;
  case GX_BL_SRCCLR: // + GX_BL_DSTCLR
    if (isDst) {
      return wgpu::BlendFactor::Src;
    } else {
      return wgpu::BlendFactor::Dst;
    }
  case GX_BL_INVSRCCLR: // + GX_BL_INVDSTCLR
    if (isDst) {
      return wgpu::BlendFactor::OneMinusSrc;
    } else {
      return wgpu::BlendFactor::OneMinusDst;
    }
  case GX_BL_SRCALPHA:
    return wgpu::BlendFactor::SrcAlpha;
  case GX_BL_INVSRCALPHA:
    return wgpu::BlendFactor::OneMinusSrcAlpha;
  case GX_BL_DSTALPHA:
    return wgpu::BlendFactor::DstAlpha;
  case GX_BL_INVDSTALPHA:
    return wgpu::BlendFactor::OneMinusDstAlpha;
  }
}

static inline wgpu::CompareFunction to_compare_function(GXCompare func) {
  switch (func) {
    DEFAULT_FATAL("invalid depth fn {}", underlying(func));
  case GX_NEVER:
    return wgpu::CompareFunction::Never;
  case GX_LESS:
    return UseReversedZ ? wgpu::CompareFunction::Greater : wgpu::CompareFunction::Less;
  case GX_EQUAL:
    return wgpu::CompareFunction::Equal;
  case GX_LEQUAL:
    return UseReversedZ ? wgpu::CompareFunction::GreaterEqual : wgpu::CompareFunction::LessEqual;
  case GX_GREATER:
    return UseReversedZ ? wgpu::CompareFunction::Less : wgpu::CompareFunction::Greater;
  case GX_NEQUAL:
    return wgpu::CompareFunction::NotEqual;
  case GX_GEQUAL:
    return UseReversedZ ? wgpu::CompareFunction::LessEqual : wgpu::CompareFunction::GreaterEqual;
  case GX_ALWAYS:
    return wgpu::CompareFunction::Always;
  }
}

// The pipeline key's other destination-alpha values are a GX byte or the
// UINT32_MAX sentinel for normal GX blending.
constexpr uint32_t kCoverageBlendAlpha = UINT32_MAX - 1;

static bool compare_full_alpha(GXCompare compare, uint32_t reference) noexcept {
  switch (compare) {
  case GX_NEVER: return false;
  case GX_LESS: return 255 < reference;
  case GX_EQUAL: return 255 == reference;
  case GX_LEQUAL: return 255 <= reference;
  case GX_GREATER: return 255 > reference;
  case GX_NEQUAL: return 255 != reference;
  case GX_GEQUAL: return 255 >= reference;
  case GX_ALWAYS: return true;
  }
  return false;
}

static bool keeps_opaque_fragments(const AlphaCompare& compare) noexcept {
  const bool a = compare_full_alpha(compare.comp0, compare.ref0);
  const bool b = compare_full_alpha(compare.comp1, compare.ref1);
  switch (compare.op) {
  case GX_AOP_AND: return a && b;
  case GX_AOP_OR: return a || b;
  case GX_AOP_XOR: return a != b;
  case GX_AOP_XNOR: return a == b;
  }
  return false;
}

bool foreground_pipeline(PipelineConfig& config, bool erase) noexcept {
  const bool depthWriter = config.depthCompare && config.depthUpdate;
  if (!config.colorUpdate || depthWriter != erase) return false;
  const bool alphaSource = config.blendMode == GX_BM_BLEND && config.blendFacSrc == GX_BL_SRCALPHA;
  const bool sourceOver = alphaSource && config.blendFacDst == GX_BL_INVSRCALPHA;
  if (erase) {
    if (config.depthFunc != GX_LEQUAL && config.depthFunc != GX_GEQUAL &&
        config.depthFunc != GX_EQUAL && config.depthFunc != GX_ALWAYS) return false;
    const bool replaces = config.blendMode == GX_BM_NONE ||
        (config.blendMode == GX_BM_BLEND && config.blendFacSrc == GX_BL_ONE && config.blendFacDst == GX_BL_ZERO) ||
        (config.blendMode == GX_BM_LOGIC && (config.blendOp == GX_LO_CLEAR || config.blendOp == GX_LO_COPY));
    if (!replaces && !(sourceOver && keeps_opaque_fragments(config.shaderConfig.alphaCompare))) return false;
    if (!replaces) {
      config.shaderConfig.alphaCompare = {GX_EQUAL, 255, GX_AOP_AND, GX_ALWAYS, 0};
    }
    // A later fully opaque color draw at the final depth replaced any
    // previously captured non-depth-writing foreground at this pixel.
    config.blendMode = GX_BM_LOGIC;
    config.blendOp = GX_LO_CLEAR;
    config.depthFunc = GX_EQUAL;
    config.alphaUpdate = true;
    config.dstAlpha = UINT32_MAX;
  } else if (sourceOver) {
    config.alphaUpdate = true;
    config.dstAlpha = kCoverageBlendAlpha;
  } else if (alphaSource && config.blendFacDst == GX_BL_ONE) {
    config.alphaUpdate = false;
    config.dstAlpha = UINT32_MAX;
  } else {
    if (config.blendMode == GX_BM_LOGIC && config.blendOp == GX_LO_NOOP) return false;
    // The foreground buffer cannot reconstruct a destination-dependent
    // blend. An opaque alpha marker keeps the original EFB color intact.
    config.blendMode = GX_BM_NONE;
    config.colorUpdate = false;
    config.alphaUpdate = true;
    config.dstAlpha = 255;
  }
  config.depthUpdate = false;
  config.shaderConfig.motionVectors = 0;
  config.shaderConfig.materialMode = 0;
  config.shaderConfig.materialTag254 = 0;
  config.shaderConfig.materialUnitStage0 = 0;
  config.shaderConfig.materialSkipFirst = 0;
  config.shaderConfig.materialSkipCount = 0;
  config.msaaSamples = 1;
  return true;
}

static inline wgpu::BlendState to_blend_state(GXBlendMode mode, GXBlendFactor srcFac, GXBlendFactor dstFac,
                                              GXLogicOp op, u32 dstAlpha) {
  wgpu::BlendComponent colorBlendComponent;
  switch (mode) {
    DEFAULT_FATAL("unsupported blend mode {}", underlying(mode));
  case GX_BM_NONE:
    colorBlendComponent = {
        .operation = wgpu::BlendOperation::Add,
        .srcFactor = wgpu::BlendFactor::One,
        .dstFactor = wgpu::BlendFactor::Zero,
    };
    break;
  case GX_BM_BLEND:
    colorBlendComponent = {
        .operation = wgpu::BlendOperation::Add,
        .srcFactor = to_blend_factor(srcFac, false),
        .dstFactor = to_blend_factor(dstFac, true),
    };
    break;
  case GX_BM_SUBTRACT:
    colorBlendComponent = {
        .operation = wgpu::BlendOperation::ReverseSubtract,
        .srcFactor = wgpu::BlendFactor::One,
        .dstFactor = wgpu::BlendFactor::One,
    };
    break;
  case GX_BM_LOGIC:
    switch (op) {
      DEFAULT_FATAL("unsupported logic op {}", underlying(op));
    case GX_LO_CLEAR:
      colorBlendComponent = {
          .operation = wgpu::BlendOperation::Add,
          .srcFactor = wgpu::BlendFactor::Zero,
          .dstFactor = wgpu::BlendFactor::Zero,
      };
      break;
    case GX_LO_COPY:
      colorBlendComponent = {
          .operation = wgpu::BlendOperation::Add,
          .srcFactor = wgpu::BlendFactor::One,
          .dstFactor = wgpu::BlendFactor::Zero,
      };
      break;
    case GX_LO_NOOP:
      colorBlendComponent = {
          .operation = wgpu::BlendOperation::Add,
          .srcFactor = wgpu::BlendFactor::Zero,
          .dstFactor = wgpu::BlendFactor::One,
      };
      break;
    }
    break;
  }
  wgpu::BlendComponent alphaBlendComponent;
  if (dstAlpha == kCoverageBlendAlpha) {
    alphaBlendComponent = {
        .operation = wgpu::BlendOperation::Add,
        .srcFactor = wgpu::BlendFactor::One,
        .dstFactor = wgpu::BlendFactor::OneMinusSrcAlpha,
    };
  } else if (dstAlpha != UINT32_MAX) {
    alphaBlendComponent = wgpu::BlendComponent{
        .operation = wgpu::BlendOperation::Add,
        .srcFactor = wgpu::BlendFactor::Constant,
        .dstFactor = wgpu::BlendFactor::Zero,
    };
  } else {
    alphaBlendComponent = colorBlendComponent;
  }
  return {
      .color = colorBlendComponent,
      .alpha = alphaBlendComponent,
  };
}

static inline wgpu::ColorWriteMask to_write_mask(bool colorUpdate, bool alphaUpdate) {
  wgpu::ColorWriteMask writeMask = wgpu::ColorWriteMask::None;
  if (colorUpdate) {
    writeMask |= wgpu::ColorWriteMask::Red | wgpu::ColorWriteMask::Green | wgpu::ColorWriteMask::Blue;
  }
  if (alphaUpdate) {
    writeMask |= wgpu::ColorWriteMask::Alpha;
  }
  return writeMask;
}

static inline wgpu::PrimitiveState to_primitive_state(GXCullMode gx_cullMode) {
  auto cullMode = wgpu::CullMode::None;
  switch (gx_cullMode) {
    DEFAULT_FATAL("unsupported cull mode {}", underlying(gx_cullMode));
  case GX_CULL_FRONT:
    cullMode = wgpu::CullMode::Front;
    break;
  case GX_CULL_BACK:
    cullMode = wgpu::CullMode::Back;
    break;
  case GX_CULL_NONE:
    break;
  }
  return {
      .topology = wgpu::PrimitiveTopology::TriangleList,
      .stripIndexFormat = wgpu::IndexFormat::Undefined,
      .frontFace = wgpu::FrontFace::CW,
      .cullMode = cullMode,
  };
}

// [MP6] The motion-vector target (temporal upscalers). A surface reports its
// motion as far as it covers what is behind it: opaque draws replace the
// motion, alpha-blended ones (most HSF materials, sprites, text) mix it in by
// their alpha (the shader writes alpha into the motion target's w), and
// additive or subtractive effects leave it alone, as do depth-only draws (the
// game's full-screen depth resets would otherwise zero everything).
static wgpu::ColorTargetState motion_target(const PipelineConfig& config, bool opaque) noexcept {
  const bool alphaBlend = config.blendMode == GX_BM_BLEND && config.blendFacSrc == GX_BL_SRCALPHA &&
                          config.blendFacDst == GX_BL_INVSRCALPHA;
  const bool replacesMotion = config.colorUpdate && opaque;
  const bool mixesMotion = config.colorUpdate && !opaque && alphaBlend;
  static constexpr wgpu::BlendState motionBlend{
      .color = {.operation = wgpu::BlendOperation::Add,
                .srcFactor = wgpu::BlendFactor::SrcAlpha,
                .dstFactor = wgpu::BlendFactor::OneMinusSrcAlpha},
      .alpha = {.operation = wgpu::BlendOperation::Add,
                .srcFactor = wgpu::BlendFactor::Zero,
                .dstFactor = wgpu::BlendFactor::One},
  };
  return {
      .format = gfx::upscale::MotionFormat,
      .blend = mixesMotion ? &motionBlend : nullptr,
      .writeMask = replacesMotion || mixesMotion ? wgpu::ColorWriteMask::All : wgpu::ColorWriteMask::None,
  };
}

// [MP6] The material target keeps the unlit color of the visible receiver.
// A draw that writes depth replaces what is behind it there (a receiver with
// its color, anything else with zero). A draw that leaves depth alone is an
// overlay, which the foreground coverage accounts for separately.
static wgpu::ColorTargetState material_target(const PipelineConfig& config) noexcept {
  const bool writesDepth = config.depthCompare && config.depthUpdate;
  return {
      .format = gfx::MaterialFormat,
      .writeMask = writesDepth ? wgpu::ColorWriteMask::All : wgpu::ColorWriteMask::None,
  };
}

wgpu::RenderPipeline build_pipeline(const PipelineConfig& config, ArrayRef<wgpu::VertexBufferLayout> vtxBuffers,
                                    wgpu::ShaderModule shader, const char* label) noexcept {
  ZoneScoped;
  const float depthBias = (UseReversedZ ? -1.0f : 1.0f) * std::bit_cast<float>(config.polygonOffsetBits);
  const float depthBiasSlopeScale = (UseReversedZ ? -1.0f : 1.0f) * std::bit_cast<float>(config.polygonOffsetScaleBits);
  const float depthBiasClamp = webgpu::g_hasCoreFeatures
                                   ? std::bit_cast<float>(config.polygonOffsetClampBits)
                                   : 0.0f;
  const wgpu::DepthStencilState depthStencil{
      .format = g_graphicsConfig.depthFormat,
      .depthWriteEnabled = config.depthCompare && config.depthUpdate,
      .depthCompare = config.depthCompare ? to_compare_function(config.depthFunc) : wgpu::CompareFunction::Always,
      .depthBias = round_away_from_zero<int32_t>(depthBias),
      .depthBiasSlopeScale = depthBiasSlopeScale,
      .depthBiasClamp = depthBiasClamp,
  };
  const auto blendState =
      to_blend_state(config.blendMode, config.blendFacSrc, config.blendFacDst, config.blendOp, config.dstAlpha);
  // An enabled ONE/ZERO blend is mathematically a replacement, but still
  // advertises a framebuffer dependency to mobile tile/hidden-surface paths.
  // Only written channels matter; retain destination-alpha and real blending.
  const auto replaces = [](const wgpu::BlendComponent& c) {
    return c.operation == wgpu::BlendOperation::Add &&
           c.srcFactor == wgpu::BlendFactor::One && c.dstFactor == wgpu::BlendFactor::Zero;
  };
  const bool opaque = (!config.colorUpdate || replaces(blendState.color)) &&
                      (!config.alphaUpdate || replaces(blendState.alpha));
  std::array<wgpu::ColorTargetState, 3> colorTargets{
      wgpu::ColorTargetState{
          .format = config.shadowMask ? wgpu::TextureFormat::R8Unorm : g_graphicsConfig.surfaceConfiguration.format,
          .blend = opaque ? nullptr : &blendState,
          .writeMask = config.shadowMask ? wgpu::ColorWriteMask::Red
                                         : to_write_mask(config.colorUpdate, config.alphaUpdate),
      },
  };
  uint32_t targetCount = 1;
  if (config.shaderConfig.motionVectors) {
    colorTargets[targetCount++] = motion_target(config, opaque);
  }
  if (config.shaderConfig.materialMode) {
    colorTargets[targetCount++] = material_target(config);
  }
  const wgpu::ConstantEntry rasterMsaa{.key = "raster_msaa", .value = 1.0};
  const wgpu::FragmentState fragmentState{
      .module = shader,
      .entryPoint = "fs_main",
      .constantCount = config.msaaSamples == 4 ? 1u : 0u,
      .constants = &rasterMsaa,
      .targetCount = targetCount,
      .targets = colorTargets.data(),
  };
  const wgpu::RenderPipelineDescriptor descriptor{
      .label = label,
      .layout = sPipelineLayout,
      .vertex =
          {
              .module = shader,
              .entryPoint = "vs_main",
              .bufferCount = static_cast<uint32_t>(vtxBuffers.size()),
              .buffers = vtxBuffers.data(),
          },
      .primitive = to_primitive_state(config.cullMode),
      .depthStencil = config.shadowMask ? nullptr : &depthStencil,
      .multisample =
          wgpu::MultisampleState{
              .count = config.msaaSamples,
#ifdef _WIN32
              .mask = config.msaaSamples == 4 && config.sampleMask ? config.sampleMask : 0xffffffffu,
#endif
          },
      .fragment = &fragmentState,
  };
  return webgpu::create_render_pipeline(descriptor);
}

// [MP6] Per-pixel lighting. Written by the game thread between frames, read
// by the game thread's config population and by prewarm (pipeline threads).
static std::atomic_bool g_perPixelLighting{false};

bool per_pixel_lighting() noexcept { return g_perPixelLighting.load(std::memory_order_relaxed); }
void set_per_pixel_lighting(bool enabled) noexcept { g_perPixelLighting.store(enabled, std::memory_order_relaxed); }

void apply_lighting_variant(ShaderConfig& config) noexcept {
  bool lit = false;
  for (const auto& cc : config.colorChannels) {
    lit = lit || cc.lightingEnabled;
  }
  config.perPixelLighting = lit && per_pixel_lighting() ? 1 : 0;
}

// The vertex fetch layout depends on VCD/VAT and the indexed array
// stride/endianness. Changing material, view, position data or jitter does
// not require rebuilding it for each specialized pipeline configuration.
struct VertexFetchLayout {
  std::array<AttrConfig, MaxVtxAttr> attrs{};
  u8 stride = 0;
};
static std::array<VertexFetchLayout, GX_MAX_VTXFMT> sVertexFetchLayouts;
static u32 sVertexFetchValid = 0;

void invalidate_vertex_fetch_layout(u32 fmt) noexcept {
  if (fmt < GX_MAX_VTXFMT) sVertexFetchValid &= ~(1u << fmt);
  else sVertexFetchValid = 0;
}

static void build_vertex_fetch_layout(VertexFetchLayout& layout, GXVtxFmt fmt) noexcept {
  const auto& vtxFmt = g_gxState.vtxFmts[fmt];
  u8 vtxOffset = 0;
  for (int i = GX_VA_PNMTXIDX; i <= GX_VA_TEX7; ++i) {
    const auto attr = static_cast<GXAttr>(i);
    const auto type = g_gxState.vtxDesc[i];
    auto& mapping = layout.attrs[i];
    if (type == GX_NONE) {
      mapping = {};
      continue;
    }
    const auto& attrFmt = vtxFmt.attrs[i];
    const auto cnt = comp_cnt_count(attr, attrFmt.cnt);
    const bool nbt3 = attr == GX_VA_NRM && attrFmt.cnt == GX_NRM_NBT3;
    mapping = AttrConfig{
        .attrType = static_cast<u8>(type),
        .cnt = cnt,
        .compType = static_cast<u8>(attrFmt.type),
        .offset = vtxOffset,
        .stride = 0,
        .frac = attrFmt.frac,
        .le = false,
        .nbt3 = nbt3,
    };
    switch (type) {
    case GX_DIRECT: {
      vtxOffset += comp_type_size(attr, attrFmt.type) * cnt;
      break;
    }
    case GX_INDEX8:
      mapping.stride = g_gxState.arrays[i].stride;
      mapping.le = g_gxState.arrays[i].le;
      vtxOffset += nbt3 ? 3 : 1;
      break;
    case GX_INDEX16:
      mapping.stride = g_gxState.arrays[i].stride;
      mapping.le = g_gxState.arrays[i].le;
      vtxOffset += nbt3 ? 6 : 2;
      break;
    default:
      Log.fatal("populate_pipeline_config: Invalid vertex type {}", type);
    }
  }
  layout.stride = vtxOffset;
}

static const VertexFetchLayout& vertex_fetch_layout(GXVtxFmt fmt) noexcept {
  const u32 bit = 1u << fmt;
  auto& layout = sVertexFetchLayouts[fmt];
  if (!(sVertexFetchValid & bit)) {
    build_vertex_fetch_layout(layout, fmt);
    sVertexFetchValid |= bit;
  }
  return layout;
}

void populate_pipeline_config(PipelineConfig& config, GXPrimitive primitive, GXVtxFmt fmt) noexcept {
  ZoneScoped;

  const auto& layout = vertex_fetch_layout(fmt);
  config.shaderConfig.attrs = layout.attrs;
  config.shaderConfig.vtxStride = layout.stride;
  config.shaderConfig.fogType = g_gxState.fog.type;
  if (primitive == GX_LINES) {
    config.shaderConfig.lineMode = 1;
  } else if (primitive == GX_LINESTRIP) {
    config.shaderConfig.lineMode = 2;
  } else if (primitive == GX_POINTS) {
    config.shaderConfig.lineMode = 3;
  } else {
    config.shaderConfig.lineMode = 0;
  }
  config.shaderConfig.tevSwapTable = g_gxState.tevSwapTable;
  for (u8 i = 0; i < g_gxState.numTevStages; ++i) {
    config.shaderConfig.tevStages[i] = g_gxState.tevStages[i];
  }
  config.shaderConfig.tevStageCount = g_gxState.numTevStages;
  for (u8 i = 0; i < g_gxState.numIndStages; ++i) {
    config.shaderConfig.indStages[i] = g_gxState.indStages[i];
  }
  config.shaderConfig.numIndStages = g_gxState.numIndStages;
  for (u8 i = 0; i < MaxColorChannels; ++i) {
    const auto& cc = g_gxState.colorChannelConfig[i];
    if (cc.lightingEnabled) {
      config.shaderConfig.colorChannels[i] = cc;
    } else {
      // Only matSrc matters when lighting disabled
      config.shaderConfig.colorChannels[i] = {
          .matSrc = cc.matSrc,
      };
    }
  }
  for (u8 i = 0; i < g_gxState.numTexGens; ++i) {
    config.shaderConfig.tcgs[i] = g_gxState.tcgs[i];
  }
  if (g_gxState.alphaCompare) {
    config.shaderConfig.alphaCompare = g_gxState.alphaCompare;
  }
  config.shaderConfig.motionVectors = gfx::recording_motion_pass() ? 1 : 0;
  config.shaderConfig.waterProfile = g_gxState.waterProfile;
  if (gfx::recording_material_pass()) {
    const u32 bits = g_gxState.materialOutput;
    const u32 mode = bits & 3u;
    // A draw that cannot write depth never reaches the target (its write
    // mask is empty), so it shares the erase shader.
    const bool writes = mode >= GX2_MATERIAL_UNLIT && g_gxState.depthCompare && g_gxState.depthUpdate;
    config.shaderConfig.materialMode = writes ? mode : 1;
    if (writes) {
      config.shaderConfig.materialTag254 = (bits & GX2_MATERIAL_TAG_254) != 0;
      if (mode == GX2_MATERIAL_UNLIT) {
        config.shaderConfig.materialUnitStage0 = (bits & GX2_MATERIAL_UNIT_STAGE0) != 0;
        config.shaderConfig.materialSkipFirst = (bits >> 4) & 15u;
        config.shaderConfig.materialSkipCount = (bits >> 8) & 3u;
      }
    }
  }
  apply_lighting_variant(config.shaderConfig);
  const auto cullMode = config.shaderConfig.lineMode == 0 ? g_gxState.cullMode : GX_CULL_NONE;
  const auto [polygonOffset, polygonOffsetScale] = polygon_offset_for_cull_mode(cullMode);
  config = {
      .msaaSamples = static_cast<decltype(config.msaaSamples)>(gfx::get_sample_count()),
      .shaderConfig = config.shaderConfig,
      .depthFunc = g_gxState.depthFunc,
      .cullMode = cullMode,
      .blendMode = g_gxState.blendMode,
      .blendFacSrc = g_gxState.blendFacSrc,
      .blendFacDst = g_gxState.blendFacDst,
      .blendOp = g_gxState.blendOp,
      .dstAlpha = g_gxState.coverageBlendAlpha && g_gxState.alphaUpdate ? kCoverageBlendAlpha : g_gxState.dstAlpha,
      .polygonOffsetBits = std::bit_cast<uint32_t>(polygonOffset),
      .polygonOffsetScaleBits = std::bit_cast<uint32_t>(polygonOffsetScale),
      .polygonOffsetClampBits = std::bit_cast<uint32_t>(g_gxState.clamp),
      .depthCompare = g_gxState.depthCompare,
      .depthUpdate = g_gxState.depthUpdate,
      .alphaUpdate = g_gxState.alphaUpdate,
      .colorUpdate = g_gxState.colorUpdate,
  };
}

// Recording-thread-only memo. These are all inputs to get_descriptor(), not
// texture identity: two textures may safely use the same immutable sampler.
struct SamplerMemoKey {
  u32 mode0;
  u32 mode1;
  u32 anisotropy;
  u32 mipFlags;
  bool operator==(const SamplerMemoKey&) const = default;
};
struct SamplerMemo {
  SamplerMemoKey key{};
  wgpu::Sampler sampler;
};
static std::array<SamplerMemo, MaxTextures> sSamplerMemo;

struct TextureBindGroupMemoKey {
  WGPUBindGroupLayout layout{};
  std::array<WGPUTextureView, MaxTextures> textureViews{};
  std::array<WGPUSampler, MaxTextures> samplers{};
  bool operator==(const TextureBindGroupMemoKey&) const = default;
};
struct TextureBindGroupMemo {
  TextureBindGroupMemoKey key{};
  GXBindGroups bindGroups{};
  u32 frame = UINT32_MAX;
  bool valid = false;
};
static TextureBindGroupMemo sTextureBindGroupMemo;

constexpr size_t TextureBindGroupMemoTableSize = 64;
struct TextureBindGroupMemoTableEntry {
  TextureBindGroupMemoKey key{};
  GXBindGroups bindGroups{};
  bool valid = false;
};
static std::array<TextureBindGroupMemoTableEntry, TextureBindGroupMemoTableSize> sTextureBindGroupMemoTable;
static u32 sTextureBindGroupMemoFrame = UINT32_MAX;

static_assert(std::is_trivially_copyable_v<TextureBindGroupMemoKey>);
static_assert(std::has_unique_object_representations_v<TextureBindGroupMemoKey>);
static_assert(sizeof(TextureBindGroupMemoKey) == sizeof(WGPUBindGroupLayout) +
              sizeof(std::array<WGPUTextureView, MaxTextures>) + sizeof(std::array<WGPUSampler, MaxTextures>));

static size_t texture_bind_group_memo_slot(const TextureBindGroupMemoKey& key) noexcept {
  return static_cast<size_t>(xxh3_hash(key) & (TextureBindGroupMemoTableSize - 1));
}
void clear_bind_group_memo() noexcept {
  sTextureBindGroupMemo = {};
  for (auto& entry : sTextureBindGroupMemoTable) {
    entry.valid = false;
  }
  sTextureBindGroupMemoFrame = UINT32_MAX;
}

static void refresh_texture_bind_group_memo_frame(u32 frame) noexcept {
  if (sTextureBindGroupMemoFrame == frame) {
    return;
  }
  sTextureBindGroupMemo.valid = false;
  for (auto& entry : sTextureBindGroupMemoTable) {
    entry.valid = false;
  }
  sTextureBindGroupMemoFrame = frame;
}

static WGPUSampler texture_sampler(u32 slot, const gfx::TextureBind& tex, bool flat2D) {
  const SamplerMemoKey key{
      tex.texObj.mode0, tex.texObj.mode1,
      static_cast<u32>(g_graphicsConfig.textureAnisotropy) | gfx::tex_upscale::anisotropy() << 16,
      (tex.ref->isReplacement ? 1u : 0u) |
          (tex.ref->generatedMips ? 2u : 0u) |
          (tex.ref->hasArbitraryMips ? 4u : 0u) |
          (tex.ref->autoMips ? 8u : 0u) |
          (flat2D ? 16u : 0u)};
  auto& memo = sSamplerMemo[slot];
  if (!memo.sampler || !(memo.key == key)) {
    memo.sampler = gfx::sampler_ref(tex.get_descriptor(flat2D));
    memo.key = key;
  }
  return memo.sampler.Get();
}

// Only a free texture binding on the selected water draw is overridden.
// The game's texture objects, sampler settings and residency stay unchanged.
static wgpu::TextureView sWaterView;
static wgpu::Sampler sWaterSampler;

static void ensure_water_map() {
  if (sWaterView) return;
  constexpr wgpu::TextureDescriptor descriptor{
      .label = "Water slopes",
      .usage = wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::CopyDst,
      .size = {WaterMap::Side, WaterMap::Side, 1},
      .format = wgpu::TextureFormat::RGBA8Unorm,
      .mipLevelCount = WaterMap::Levels,
  };
  auto texture = g_device.CreateTexture(&descriptor);
  WaterMap map;
  for (u32 level = 0; level < WaterMap::Levels; ++level) {
    const u32 size = WaterMap::Side >> level;
    gfx::queue_texture_upload_data(reinterpret_cast<const uint8_t*>(map.pixels.data()), size * 4, size,
                                   {.texture = texture, .mipLevel = level}, {size, size, 1});
    if (size > 1) map.downsample(size);
  }
  sWaterView = texture.CreateView();
  constexpr wgpu::SamplerDescriptor sampler{
      .label = "Water ripples",
      .addressModeU = wgpu::AddressMode::Repeat,
      .addressModeV = wgpu::AddressMode::Repeat,
      .magFilter = wgpu::FilterMode::Linear,
      .minFilter = wgpu::FilterMode::Linear,
      .mipmapFilter = wgpu::MipmapFilterMode::Linear,
  };
  sWaterSampler = gfx::sampler_ref(sampler);
}

GXBindGroups build_bind_groups(const ShaderInfo& info) noexcept {
  ZoneScoped;

  if (!info.waterFloats && !info.sampledTextures.any() && !info.sampledIndTextures.any()) {
    // Don't bother re-binding anything
    return {};
  }

  TextureBindGroupMemoKey key{};
  key.layout = sTextureBindGroupLayout.Get();
  // [MP6] Texture filtering (gfx/tex_upscale.hpp): 2D draws keep the game's
  // own sampling and may draw from an upscaled copy.
  const bool flat2D = g_gxState.projType == GX_ORTHOGRAPHIC;
  for (u32 i = 0; i < MaxTextures; ++i) {
    const auto& tex = g_gxState.textures[i];
    if (tex && (info.sampledTextures[i] || info.sampledIndTextures[i])) {
      // The previous frame's map must never alias a new render attachment.
      if (tex.ref->generatedMips && gfx::is_offscreen()) gfx::note_offscreen_input(tex.ref->texture.Get());
      key.textureViews[i] = flat2D && !info.sampledIndTextures[i] ? gfx::tex_upscale::view_for_2d(tex)
                                                                  : tex.ref->sampleTextureView.Get();
      key.samplers[i] = texture_sampler(i, tex, flat2D);
    } else {
      key.textureViews[i] = sEmptyTextureView.Get();
      key.samplers[i] = sEmptySampler.Get();
    }
  }
  if (info.waterFloats) {
    ensure_water_map();
    key.textureViews[MaxTextures - 1] = sWaterView.Get();
    key.samplers[MaxTextures - 1] = sWaterSampler.Get();
  }
  const auto frame = gfx::current_frame();
  refresh_texture_bind_group_memo_frame(frame);
  if (sTextureBindGroupMemo.valid && sTextureBindGroupMemo.frame == frame &&
      sTextureBindGroupMemo.key == key) {
    return sTextureBindGroupMemo.bindGroups;
  }

  auto& tableEntry = sTextureBindGroupMemoTable[texture_bind_group_memo_slot(key)];
  if (tableEntry.valid && tableEntry.key == key) {
    sTextureBindGroupMemo = {
        .key = tableEntry.key,
        .bindGroups = tableEntry.bindGroups,
        .frame = frame,
        .valid = true,
    };
    return tableEntry.bindGroups;
  }

  // Using C WGPU types instead of C++ wrappers to avoid destructor overhead
  std::array<WGPUBindGroupEntry, MaxTextures * 2> textureEntries{};
  for (u32 i = 0; i < MaxTextures; ++i) {
    WGPUBindGroupEntry& textureEntry = textureEntries[i * 2];
    WGPUBindGroupEntry& samplerEntry = textureEntries[i * 2 + 1];
    textureEntry.binding = i * 2;
    samplerEntry.binding = i * 2 + 1;
    textureEntry.textureView = key.textureViews[i];
    samplerEntry.sampler = key.samplers[i];
  }
  const WGPUBindGroupDescriptor textureBindGroupDescriptor{
      .label = {"GX Texture Bind Group", WGPU_STRLEN},
      .layout = key.layout,
      .entryCount = textureEntries.size(),
      .entries = textureEntries.data(),
  };
  const GXBindGroups bindGroups{
      .textureBindGroup = gfx::bind_group_ref(textureBindGroupDescriptor),
  };
  sTextureBindGroupMemo = {
      .key = key,
      .bindGroups = bindGroups,
      .frame = frame,
      .valid = true,
  };
  tableEntry = {
      .key = key,
      .bindGroups = bindGroups,
      .valid = true,
  };
  return bindGroups;
}

void initialize() noexcept {
  invalidate_vertex_fetch_layout(GX_MAX_VTXFMT);
  fifo::invalidate_pipeline_config();
  clear_bind_group_memo();
  sSamplerMemo = {};
  {
    std::array<wgpu::BindGroupLayoutEntry, MaxTextures * 2> textureEntries;
    for (u32 i = 0; i < MaxTextures; ++i) {
      textureEntries[i * 2] = {
          .binding = i * 2,
          .visibility = wgpu::ShaderStage::Fragment,
          .texture =
              {
                  .sampleType = wgpu::TextureSampleType::Float,
                  .viewDimension = wgpu::TextureViewDimension::e2D,
              },
      };
      textureEntries[i * 2 + 1] = {
          .binding = i * 2 + 1,
          .visibility = wgpu::ShaderStage::Fragment,
          .sampler = {.type = wgpu::SamplerBindingType::Filtering},
      };
    }
    const wgpu::BindGroupLayoutDescriptor descriptor{
        .label = "GX Texture Bind Group Layout",
        .entryCount = textureEntries.size(),
        .entries = textureEntries.data(),
    };
    sTextureBindGroupLayout = g_device.CreateBindGroupLayout(&descriptor);
  }
  {
    constexpr wgpu::SamplerDescriptor descriptor{.label = "Empty sampler"};
    sEmptySampler = gfx::sampler_ref(descriptor);
  }
  {
    constexpr wgpu::TextureDescriptor descriptor{
        .label = "Empty texture",
        .usage = wgpu::TextureUsage::TextureBinding,
        .size = {1, 1},
        .format = wgpu::TextureFormat::RGBA8Unorm,
    };
    sEmptyTexture = g_device.CreateTexture(&descriptor);
    sEmptyTextureView = sEmptyTexture.CreateView();
  }
  {
    std::array<wgpu::BindGroupEntry, MaxTextures * 2> entries;
    for (u32 i = 0; i < MaxTextures; ++i) {
      entries[i * 2] = {
          .binding = i * 2,
          .textureView = sEmptyTextureView,
      };
      entries[i * 2 + 1] = {
          .binding = i * 2 + 1,
          .sampler = sEmptySampler,
      };
    }
    const wgpu::BindGroupDescriptor desc{
        .label = "GX Empty Texture Bind Group",
        .layout = sTextureBindGroupLayout,
        .entryCount = entries.size(),
        .entries = entries.data(),
    };
    g_emptyTextureBindGroup = g_device.CreateBindGroup(&desc);
  }
  {
    const std::array layouts{
        gfx::g_staticBindGroupLayout,
        gfx::g_uniformBindGroupLayout,
        sTextureBindGroupLayout,
    };
    const wgpu::PipelineLayoutDescriptor desc{
        .label = "GX Pipeline Layout",
        .bindGroupLayoutCount = layouts.size(),
        .bindGroupLayouts = layouts.data(),
    };
    sPipelineLayout = g_device.CreatePipelineLayout(&desc);
  }
}

void shutdown() noexcept {
  invalidate_vertex_fetch_layout(GX_MAX_VTXFMT);
  fifo::invalidate_pipeline_config();
  clear_bind_group_memo();
  sSamplerMemo = {};
  // TODO we should probably store this all in g_state.gx instead
  sWaterView = {};
  sWaterSampler = {};
  sSamplerBindGroupLayout = {};
  sTextureBindGroupLayout = {};
  {
    std::lock_guard lock{sBindGroupLayoutMutex};
    sUniformBindGroupLayouts.clear();
    sTextureBindGroupLayouts.clear();
  }
  for (auto& item : g_gxState.textures) {
    item.ref.reset();
  }
  s_textureObjectCaches.clear();
  s_tlutObjectCaches.clear();
  g_gxState.loadedTextures.fill({});
  g_gxState.loadedTluts.fill({});
  clear_copy_texture_cache();
}
} // namespace aurora::gx

static wgpu::AddressMode wgpu_address_mode(GXTexWrapMode mode) {
  switch (mode) {
    DEFAULT_FATAL("invalid wrap mode {}", underlying(mode));
  case GX_CLAMP:
    return wgpu::AddressMode::ClampToEdge;
  case GX_REPEAT:
    return wgpu::AddressMode::Repeat;
  case GX_MIRROR:
    return wgpu::AddressMode::MirrorRepeat;
  }
}

static std::pair<wgpu::FilterMode, wgpu::MipmapFilterMode> wgpu_filter_mode(GXTexFilter filter) {
  switch (filter) {
    DEFAULT_FATAL("invalid filter mode {}", static_cast<int>(filter));
  case GX_NEAR:
    return {wgpu::FilterMode::Nearest, wgpu::MipmapFilterMode::Undefined};
  case GX_LINEAR:
    return {wgpu::FilterMode::Linear, wgpu::MipmapFilterMode::Undefined};
  case GX_NEAR_MIP_NEAR:
    return {wgpu::FilterMode::Nearest, wgpu::MipmapFilterMode::Nearest};
  case GX_LIN_MIP_NEAR:
    return {wgpu::FilterMode::Linear, wgpu::MipmapFilterMode::Nearest};
  case GX_NEAR_MIP_LIN:
    return {wgpu::FilterMode::Nearest, wgpu::MipmapFilterMode::Linear};
  case GX_LIN_MIP_LIN:
    return {wgpu::FilterMode::Linear, wgpu::MipmapFilterMode::Linear};
  }
}

static u16 wgpu_aniso(GXAnisotropy aniso) {
  switch (aniso) {
    DEFAULT_FATAL("invalid aniso {}", static_cast<int>(aniso));
  case GX_ANISO_1:
  case GX_MAX_ANISOTROPY:
    return 1;
  case GX_ANISO_2:
    return std::max<u16>(aurora::webgpu::g_graphicsConfig.textureAnisotropy / 2, 1);
  case GX_ANISO_4:
    return std::max<u16>(aurora::webgpu::g_graphicsConfig.textureAnisotropy, 1);
  }
}

wgpu::SamplerDescriptor aurora::gfx::TextureBind::get_descriptor(bool flat2D) const noexcept {
  auto [minFilter, mipFilter] = wgpu_filter_mode(texObj.min_filter());
  auto [magFilter, _] = wgpu_filter_mode(texObj.mag_filter());
  const bool mipsEnabled = mipFilter != wgpu::MipmapFilterMode::Undefined;
  float minLod = texObj.min_lod();
  float maxLod = texObj.max_lod();
  u16 maxAnisotropy = wgpu_aniso(texObj.max_aniso());
  // [MP6] Anisotropic filtering setting: linear-filtered textures in 3D draws.
  // A texture the game gave no mips samples its generated chain (autoMips);
  // with the setting off it binds exactly as the game set it up.
  const bool linear = minFilter == wgpu::FilterMode::Linear && magFilter == wgpu::FilterMode::Linear;
  const u16 userAnisotropy = flat2D || !linear ? 1 : static_cast<u16>(gfx::tex_upscale::anisotropy());
  const bool userMips = userAnisotropy > 1 && ref && ref->autoMips && !mipsEnabled;
  if (ref && ref->isReplacement) {
    minLod = 0.f;
    maxLod = 1000.f;
    if (!mipsEnabled) {
      mipFilter = wgpu::MipmapFilterMode::Nearest;
    }
  } else if (ref && ref->generatedMips) {
    // Renderer-generated mip chain on an EFB-copy texture
    // (GX_AURORA_SET_COPY_MIP_GEN): the guest texobj is single-level by
    // construction, so honor its GX_LINEAR min filter with trilinear
    // sampling across the generated chain instead of pinning LOD 0.
    minLod = 0.f;
    maxLod = 1000.f;
    mipFilter = minFilter == wgpu::FilterMode::Linear ? wgpu::MipmapFilterMode::Linear
                                                      : wgpu::MipmapFilterMode::Nearest;
  } else if (userMips) {
    minLod = 0.f;
    maxLod = 1000.f;
    mipFilter = wgpu::MipmapFilterMode::Linear;
  } else if (mipFilter == wgpu::MipmapFilterMode::Undefined) {
    minLod = 0.f;
    maxLod = 0.f;
  }
  const bool replacementMips = ref && ref->isReplacement && ref->mipCount > 1;
  if ((ref && ref->hasArbitraryMips) || !(mipsEnabled || userMips || (replacementMips && userAnisotropy > 1))) {
    maxAnisotropy = 1;
  } else {
    maxAnisotropy = std::max(maxAnisotropy, userAnisotropy);
  }
  if (maxAnisotropy > 1) {
    magFilter = wgpu::FilterMode::Linear;
    minFilter = wgpu::FilterMode::Linear;
    mipFilter = wgpu::MipmapFilterMode::Linear;
  }
  return {
      .label = "Generated Filtering Sampler",
      .addressModeU = wgpu_address_mode(texObj.wrap_s()),
      .addressModeV = wgpu_address_mode(texObj.wrap_t()),
      .addressModeW = wgpu::AddressMode::Repeat,
      .magFilter = magFilter,
      .minFilter = minFilter,
      .mipmapFilter = mipFilter,
      .lodMinClamp = minLod,
      .lodMaxClamp = maxLod,
      .maxAnisotropy = maxAnisotropy,
  };
} // namespace aurora::gx
