#include "slow_call.hpp"
#include "common.hpp"

#include "../internal.hpp"
#include "../webgpu/gpu.hpp"
#include "aurora/aurora.h"
#include "texture.hpp"
#include "texture_convert.hpp"
#include "tex_upscale.hpp"
#include "../gx/gx_fmt.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <utility>
#include <utility>

#include <fmt/format.h>
#include <tracy/Tracy.hpp>
#include <webgpu/webgpu_cpp.h>

namespace aurora::gfx {
using webgpu::g_device;
using webgpu::g_queue;

namespace {
Module Log("aurora::gfx");

wgpu::Extent3D physical_size(wgpu::Extent3D size, TextureFormatInfo info) {
  const uint32_t width = ((size.width + info.blockWidth - 1) / info.blockWidth) * info.blockWidth;
  const uint32_t height = ((size.height + info.blockHeight - 1) / info.blockHeight) * info.blockHeight;
  return {.width = width, .height = height, .depthOrArrayLayers = size.depthOrArrayLayers};
}

bool setup_swizzle(wgpu::TextureComponentSwizzleDescriptor& swizzle, u32 format) noexcept {
  if (!webgpu::g_textureComponentSwizzleSupported) {
    return false;
  }

  switch (format) {
  case GX_TF_R8_PC:
    swizzle.swizzle.r = wgpu::ComponentSwizzle::R;
    swizzle.swizzle.g = wgpu::ComponentSwizzle::R;
    swizzle.swizzle.b = wgpu::ComponentSwizzle::R;
    swizzle.swizzle.a = wgpu::ComponentSwizzle::R;
    return true;
  case GX_TF_RG8_PC:
    swizzle.swizzle.r = wgpu::ComponentSwizzle::R;
    swizzle.swizzle.g = wgpu::ComponentSwizzle::R;
    swizzle.swizzle.b = wgpu::ComponentSwizzle::R;
    swizzle.swizzle.a = wgpu::ComponentSwizzle::G;
    return true;
  default:
    return false;
  }
}

// [MP6] Levels 1.. of a generated mip chain after an RGBA8 level 0, each a
// 2x2 box filter of the one above (anisotropic filtering, tex_upscale.hpp).
std::vector<uint8_t> build_mip_chain(const uint8_t* level0, uint32_t width, uint32_t height, uint32_t levels) {
  size_t total = 0;
  for (uint32_t level = 0; level < levels; ++level) {
    total += size_t{std::max(width >> level, 1u)} * std::max(height >> level, 1u) * 4;
  }
  std::vector<uint8_t> out(total);
  std::memcpy(out.data(), level0, size_t{width} * height * 4);
  size_t srcOffset = 0;
  size_t dstOffset = size_t{width} * height * 4;
  uint32_t srcWidth = width;
  uint32_t srcHeight = height;
  for (uint32_t level = 1; level < levels; ++level) {
    const uint32_t dstWidth = std::max(srcWidth >> 1, 1u);
    const uint32_t dstHeight = std::max(srcHeight >> 1, 1u);
    const uint8_t* src = out.data() + srcOffset;
    uint8_t* dst = out.data() + dstOffset;
    for (uint32_t y = 0; y < dstHeight; ++y) {
      const uint32_t y0 = std::min(y * 2, srcHeight - 1);
      const uint32_t y1 = std::min(y * 2 + 1, srcHeight - 1);
      for (uint32_t x = 0; x < dstWidth; ++x) {
        const uint32_t x0 = std::min(x * 2, srcWidth - 1);
        const uint32_t x1 = std::min(x * 2 + 1, srcWidth - 1);
        const uint8_t* p00 = src + (size_t{y0} * srcWidth + x0) * 4;
        const uint8_t* p01 = src + (size_t{y0} * srcWidth + x1) * 4;
        const uint8_t* p10 = src + (size_t{y1} * srcWidth + x0) * 4;
        const uint8_t* p11 = src + (size_t{y1} * srcWidth + x1) * 4;
        for (int c = 0; c < 4; ++c) {
          *dst++ = static_cast<uint8_t>((p00[c] + p01[c] + p10[c] + p11[c] + 2) / 4);
        }
      }
    }
    srcOffset = dstOffset;
    dstOffset += size_t{dstWidth} * dstHeight * 4;
    srcWidth = dstWidth;
    srcHeight = dstHeight;
  }
  return out;
}

bool opaque_rgba8(const uint8_t* pixels, size_t bytes) {
  if (bytes == 0 || bytes % 4 != 0) return false;
  for (size_t i = 3; i < bytes; i += 4) {
    if (pixels[i] != 255) return false;
  }
  return true;
}
} // namespace

TextureHandle new_static_texture_2d(uint32_t width, uint32_t height, uint32_t mips, u32 format, ArrayRef<uint8_t> data,
                                    bool tlut, const char* label, bool flat2D) noexcept {
  ZoneScoped;

  // [MP6] Anisotropic filtering: single-level colour textures get a
  // generated chain (tex_upscale::auto_mip_levels).
  const uint32_t levels = tex_upscale::auto_mip_levels(format, width, height, mips, tlut);
  const uint32_t autoMips = flat2D ? 0 : levels;
  auto handle = new_dynamic_texture_2d(width, height, autoMips != 0 ? autoMips : mips, format, label);
  auto& ref = *handle;
  ref.deferredMips = flat2D && levels != 0;
  ref.staticImage = !tlut;

  ConvertedTexture converted;
  if (ref.gxFormat != InvalidTextureFormat) {
    if (tlut) {
      CHECK(ref.size.height == 1, "new_static_texture_2d[{}]: expected tlut height 1, got {}", label, ref.size.height);
      CHECK(ref.mipCount == 1, "new_static_texture_2d[{}]: expected tlut mipCount 1, got {}", label, ref.mipCount);
      converted = convert_tlut(ref.gxFormat, ref.size.width, data);
    } else {
      converted = convert_texture(ref.gxFormat, ref.size.width, ref.size.height, mips, data);
    }
    if (!converted.data.empty()) {
      data = converted.data;
      ref.hasArbitraryMips = converted.hasArbitraryMips;
    }
  }
  std::vector<uint8_t> mipChain;
  if (autoMips != 0) {
    mipChain = build_mip_chain(data.data(), width, height, autoMips);
    data = {mipChain.data(), mipChain.size()};
    ref.autoMips = true;
  }

  ref.opaqueAlpha = ref.staticImage && ref.format == wgpu::TextureFormat::RGBA8Unorm;
  uint32_t offset = 0;
  for (uint32_t mip = 0; mip < ref.mipCount; ++mip) {
    const wgpu::Extent3D mipSize{
        .width = std::max(ref.size.width >> mip, 1u),
        .height = std::max(ref.size.height >> mip, 1u),
        .depthOrArrayLayers = ref.size.depthOrArrayLayers,
    };
    const auto info = format_info(ref.format);
    const auto physicalSize = physical_size(mipSize, info);
    const uint32_t widthBlocks = physicalSize.width / info.blockWidth;
    const uint32_t heightBlocks = physicalSize.height / info.blockHeight;
    const uint32_t bytesPerRow = widthBlocks * info.blockSize;
    const uint32_t dataSize = bytesPerRow * heightBlocks * mipSize.depthOrArrayLayers;
    CHECK(offset + dataSize <= data.size(), "new_static_texture_2d[{}]: expected at least {} bytes, got {}", label,
          offset + dataSize, data.size());
    // Certify the converted pixels, including generated and authored mips,
    // before a packed upload can move them to the render worker.
    ref.opaqueAlpha = ref.opaqueAlpha && opaque_rgba8(data.data() + offset, dataSize);
    const wgpu::TexelCopyTextureInfo dstView{
        .texture = ref.texture,
        .mipLevel = mip,
    };
    if constexpr (UseTextureBuffer) {
#ifndef __EMSCRIPTEN__
      // Move small, immutable HUD conversions into the frame. The render
      // worker can publish their tight rows without another copy or a
      // 256-byte staging stride. Never queue a pointer into GX memory.
      if (flat2D && ref.mipCount == 1 && ref.format == wgpu::TextureFormat::RGBA8Unorm &&
          bytesPerRow < 256 && dataSize <= 16 * 1024 && converted.data.size() == dataSize) {
        TextureUpload upload{{.bytesPerRow = bytesPerRow, .rowsPerImage = heightBlocks}, dstView, physicalSize};
        upload.packed = std::move(converted.data);
        queue_texture_upload(std::move(upload));
        return handle;
      }
#endif
      queue_texture_upload_data(data.data() + offset, bytesPerRow, heightBlocks, std::move(dstView), physicalSize);
    } else {
      const wgpu::TexelCopyBufferLayout dataLayout{
          .bytesPerRow = bytesPerRow,
          .rowsPerImage = heightBlocks,
      };
      const SlowCall slow{"texture upload", dataSize};
      g_queue.WriteTexture(&dstView, data.data() + offset, dataSize, &dataLayout, &physicalSize);
    }
    offset += dataSize;
  }
  if (data.size() != UINT32_MAX && offset < data.size()) {
    Log.warn("new_static_texture_2d[{}]: texture used {} bytes, but given {} bytes", label, offset, data.size());
  }
  return handle;
}

TextureHandle new_dynamic_texture_2d(uint32_t width, uint32_t height, uint32_t mips, u32 gxFormat,
                                     const char* label) noexcept {
  ZoneScopedS(3);
  const auto wgpuFormat = to_wgpu(gxFormat);
  const wgpu::Extent3D size{
      .width = width,
      .height = height,
      .depthOrArrayLayers = 1,
  };
  const wgpu::TextureDescriptor textureDescriptor{
      .label = label,
      .usage = wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::CopyDst,
      .dimension = wgpu::TextureDimension::e2D,
      .size = size,
      .format = wgpuFormat,
      .mipLevelCount = mips,
      .sampleCount = 1,
  };
  const SlowCall slow{"texture creation", uint64_t{textureDescriptor.size.width} * textureDescriptor.size.height};
  auto texture = g_device.CreateTexture(&textureDescriptor);
  const auto viewLabel = fmt::format("{} view", label);
  wgpu::TextureViewDescriptor textureViewDescriptor{
      .label = viewLabel.c_str(),
      .format = wgpuFormat,
      .dimension = wgpu::TextureViewDimension::e2D,
      .mipLevelCount = mips,
  };
  wgpu::TextureComponentSwizzleDescriptor swizzle;
  if (setup_swizzle(swizzle, gxFormat)) {
    textureViewDescriptor.nextInChain = &swizzle;
  }
  auto textureView = texture.CreateView(&textureViewDescriptor);
  return std::make_shared<TextureRef>(std::move(texture), std::move(textureView), wgpu::TextureView{}, size, wgpuFormat,
                                      mips, gxFormat);
}

TextureHandle new_render_texture(uint32_t width, uint32_t height, u32 gxFormat, const char* label,
                                 uint32_t mips) noexcept {
  ZoneScoped;

  const auto wgpuFormat = webgpu::g_graphicsConfig.surfaceConfiguration.format;
  const wgpu::Extent3D size{
      .width = width,
      .height = height,
      .depthOrArrayLayers = 1,
  };
  const wgpu::TextureDescriptor textureDescriptor{
      .label = label,
      // CopySrc (aurora-patches/0016): lets a debug tool (MP6 shadow-map
      // dump, lib/gfx/debug_readback.cpp) read a resolved EFB/offscreen copy
      // back to CPU via CopyTextureToBuffer. Aurora itself never reads one of
      // these back, so this is a pure capability addition -- it changes
      // nothing about how the texture is bound/sampled/rendered into.
      .usage = wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::CopyDst |
               wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::CopySrc,
      .dimension = wgpu::TextureDimension::e2D,
      .size = size,
      .format = wgpuFormat,
      .mipLevelCount = mips,
      .sampleCount = 1,
  };
  const SlowCall slow{"texture creation", uint64_t{textureDescriptor.size.width} * textureDescriptor.size.height};
  auto texture = g_device.CreateTexture(&textureDescriptor);

  // Create texture view for color attachments. A render attachment view must
  // cover exactly one mip level, so with a mip chain the attachment view pins
  // level 0 while the sample view spans the whole chain.
  const auto viewLabel = fmt::format("{} view", label);
  wgpu::TextureViewDescriptor textureViewDescriptor{
      .label = viewLabel.c_str(),
      .format = wgpuFormat,
      .dimension = wgpu::TextureViewDimension::e2D,
      .baseMipLevel = 0,
      .mipLevelCount = 1,
  };
  auto attachmentTextureView = texture.CreateView(&textureViewDescriptor);
  wgpu::TextureView sampleTextureView = attachmentTextureView;
  if (mips > 1) {
    wgpu::TextureViewDescriptor sampleViewDescriptor{
        .label = viewLabel.c_str(),
        .format = wgpuFormat,
        .dimension = wgpu::TextureViewDimension::e2D,
        .mipLevelCount = mips,
    };
    sampleTextureView = texture.CreateView(&sampleViewDescriptor);
  }
  return std::make_shared<TextureRef>(std::move(texture), std::move(sampleTextureView),
                                      std::move(attachmentTextureView), size, wgpuFormat, mips, gxFormat);
}

// [MP6] A copy whose conversion writes one value to all four channels (I4,
// I8, R4, R8, G8, B8, A8: the shadow maps) is stored as R8 and sampled
// through an r -> rgba swizzle: the same values, read and written at a
// quarter of the bytes by the copy, its blur, its mips and every sampler.
// MP6_COPY_R8=0 keeps such copies RGBA8.
bool single_value_copy_r8(u32 gxFormat) noexcept {
  static const bool enabled = [] {
    const char* env = std::getenv("MP6_COPY_R8");
    return env == nullptr || env[0] != '0';
  }();
  if (!enabled || !webgpu::g_textureComponentSwizzleSupported) {
    return false;
  }
  switch (gxFormat) {
  case GX_TF_I4:
  case GX_TF_I8:
  case GX_CTF_R4:
  case GX_CTF_R8:
  case GX_CTF_G8:
  case GX_CTF_B8:
  case GX_CTF_A8:
    return true;
  default:
    return false;
  }
}

TextureHandle new_conv_texture(uint32_t width, uint32_t height, u32 gxFormat, const char* label,
                               uint32_t mips) noexcept {
  ZoneScoped;

  const bool r8 = single_value_copy_r8(gxFormat);
  const auto wgpuFormat = r8 ? wgpu::TextureFormat::R8Unorm : to_wgpu(gxFormat);
  const wgpu::Extent3D size{
      .width = width,
      .height = height,
      .depthOrArrayLayers = 1,
  };
  const wgpu::TextureDescriptor textureDescriptor{
      .label = label,
      // CopySrc (aurora-patches/0016): see new_render_texture's identical
      // comment above -- lets a debug tool read a resolved copy back to CPU;
      // a pure capability addition, nothing about existing behavior changes.
      .usage = wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::RenderAttachment |
               wgpu::TextureUsage::CopySrc,
      .dimension = wgpu::TextureDimension::e2D,
      .size = size,
      .format = wgpuFormat,
      .mipLevelCount = mips,
      .sampleCount = 1,
  };
  const SlowCall slow{"texture creation", uint64_t{textureDescriptor.size.width} * textureDescriptor.size.height};
  auto texture = g_device.CreateTexture(&textureDescriptor);

  // Create texture view for color attachments (single-mip; see
  // new_render_texture above for the mip-chain split).
  const auto viewLabel = fmt::format("{} view", label);
  wgpu::TextureViewDescriptor textureViewDescriptor{
      .label = viewLabel.c_str(),
      .format = wgpuFormat,
      .dimension = wgpu::TextureViewDimension::e2D,
      .baseMipLevel = 0,
      .mipLevelCount = 1,
  };
  auto attachmentTextureView = texture.CreateView(&textureViewDescriptor);
  wgpu::TextureView sampleTextureView = attachmentTextureView;
  if (mips > 1 || r8) {
    wgpu::TextureViewDescriptor sampleViewDescriptor{
        .label = viewLabel.c_str(),
        .format = wgpuFormat,
        .dimension = wgpu::TextureViewDimension::e2D,
        .mipLevelCount = mips,
    };
    wgpu::TextureComponentSwizzleDescriptor swizzle;
    if (r8) {
      swizzle.swizzle.r = wgpu::ComponentSwizzle::R;
      swizzle.swizzle.g = wgpu::ComponentSwizzle::R;
      swizzle.swizzle.b = wgpu::ComponentSwizzle::R;
      swizzle.swizzle.a = wgpu::ComponentSwizzle::R;
      sampleViewDescriptor.nextInChain = &swizzle;
    }
    sampleTextureView = texture.CreateView(&sampleViewDescriptor);
  }
  return std::make_shared<TextureRef>(std::move(texture), std::move(sampleTextureView),
                                      std::move(attachmentTextureView), size, wgpuFormat, mips, gxFormat);
}

void write_texture(TextureRef& ref, ArrayRef<uint8_t> data) noexcept {
  ref.opaqueAlpha = false;
  ZoneScoped;

  ConvertedTexture converted;
  if (ref.gxFormat != InvalidTextureFormat) {
    converted = convert_texture(ref.gxFormat, ref.size.width, ref.size.height, ref.mipCount, data);
    ref.hasArbitraryMips = converted.hasArbitraryMips;
    if (!converted.data.empty()) {
      data = converted.data;
    }
  }

  uint32_t offset = 0;
  for (uint32_t mip = 0; mip < ref.mipCount; ++mip) {
    const wgpu::Extent3D mipSize{
        .width = std::max(ref.size.width >> mip, 1u),
        .height = std::max(ref.size.height >> mip, 1u),
        .depthOrArrayLayers = ref.size.depthOrArrayLayers,
    };
    const auto info = format_info(ref.format);
    const auto physicalSize = physical_size(mipSize, info);
    const uint32_t widthBlocks = physicalSize.width / info.blockWidth;
    const uint32_t heightBlocks = physicalSize.height / info.blockHeight;
    const uint32_t bytesPerRow = widthBlocks * info.blockSize;
    const uint32_t dataSize = bytesPerRow * heightBlocks * mipSize.depthOrArrayLayers;
    CHECK(offset + dataSize <= data.size(), "write_texture: expected at least {} bytes, got {}", offset + dataSize,
          data.size());
    const wgpu::TexelCopyTextureInfo dstView{
        .texture = ref.texture,
        .mipLevel = mip,
    };
    if constexpr (UseTextureBuffer) {
      queue_texture_upload_data(data.data() + offset, bytesPerRow, heightBlocks, std::move(dstView), physicalSize);
    } else {
      const wgpu::TexelCopyBufferLayout dataLayout{
          .bytesPerRow = bytesPerRow,
          .rowsPerImage = heightBlocks,
      };
      const SlowCall slow{"texture upload", dataSize};
      g_queue.WriteTexture(&dstView, data.data() + offset, dataSize, &dataLayout, &physicalSize);
    }
    offset += dataSize;
  }
  if (data.size() != UINT32_MAX && offset < data.size()) {
    Log.warn("write_texture: texture used {} bytes, but given {} bytes", offset, data.size());
  }
}
// [MP6] In a browser a GPUTexture nobody destroy()s keeps its GPU memory
// until the page's garbage collector frees the JS object, and Safari collects
// late: on an iPhone Quick Party board, textures the game re-converted piled
// up past a gigabyte and iOS killed the page. The last reference to a texture
// can go while a frame that draws it is still being recorded, so the destroy
// waits until a few more frames have been recorded and submitted; WebGPU
// keeps a destroyed texture alive for work already submitted.
namespace {
#ifdef __EMSCRIPTEN__
constexpr uint32_t kRetireFrames = 4;
std::mutex g_retiredMutex;
std::deque<std::pair<uint32_t, wgpu::Texture>> g_retiredTextures;
#endif
} // namespace

void retire_texture(wgpu::Texture texture) noexcept {
#ifdef __EMSCRIPTEN__
  if (texture) {
    std::lock_guard lock{g_retiredMutex};
    g_retiredTextures.emplace_back(current_frame(), std::move(texture));
  }
#else
  static_cast<void>(texture);
#endif
}

TextureRef::~TextureRef() { retire_texture(std::move(texture)); }

void destroy_retired_textures() noexcept {
#ifdef __EMSCRIPTEN__
  const uint32_t frame = current_frame();
  std::lock_guard lock{g_retiredMutex};
  while (!g_retiredTextures.empty() && frame - g_retiredTextures.front().first >= kRetireFrames) {
    g_retiredTextures.front().second.Destroy();
    g_retiredTextures.pop_front();
  }
#endif
}

} // namespace aurora::gfx
