// MP6 "Shadow Dump" debug lever (aurora-patches/0016): a host-callable,
// C-linkage GPU->CPU readback of a resolved EFB/offscreen copy texture,
// keyed by its copy-dest pointer -- the SAME aurora::gx::g_gxState.
// copyTextures map a later GXInitTexObj bind of that same pointer itself
// consults (see copy_tex(), lib/dolphin/gx/GXFrameBuffer.cpp: the CPU bytes
// at a copy-dest pointer are never written on this renderer, the resolved
// data lives GPU-side only, keyed by that pointer's identity).
//
// Deliberately additive and self-contained, in the shape the retired
// aurora-patches/0015 used in lib/gx/fifo.cpp: no public header changes,
// no new GX_AURORA_* FIFO subcommand (unlike 0014's GXSetTexCopyMipGen,
// this is a pure post-hoc query -- it doesn't affect GX state or drawing,
// so it doesn't need FIFO ordering of its own; the render-worker enqueue
// below already orders it after any already-enqueued frame work). Debug/
// tooling use only -- does nothing and costs nothing unless called, and
// when called it deliberately stalls the calling thread until the GPU
// readback completes (fine for a debug tool, never acceptable on a hot
// path).
#include "../gx/gx.hpp"
#include "../webgpu/gpu.hpp"
#include "png_io.hpp"
#include "render_worker.hpp"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <vector>

extern "C" {

// Looks up the most recently resolved copy texture for copy-dest pointer
// `dest`, reads mip level 0 back from the GPU, and writes it to `path` as an
// 8-bit grayscale PNG. Every GX_CTF_R8/GX_TF_I8-style copy-conversion
// pipeline in tex_copy_conv.cpp replicates its resolved intensity value into
// R=G=B=A of an RGBA8Unorm texture (see FragR8/FragI8 et al) -- every copy
// resolve texture aurora creates is RGBA8Unorm regardless of the GX copy
// format (see to_wgpu()'s default case) -- so the R channel alone IS the
// intensity value; this reads it back and de-interleaves straight into a
// tight one-byte-per-texel grayscale image, the map's real dimensions.
//
// Returns true on success. False if: `dest` has no resolved copy yet, the
// GPU buffer map times out or fails, or the PNG write fails. Blocking:
// enqueues the work onto aurora's render worker (so it runs strictly after
// any frame work already enqueued for that dest's copy, and safely on the
// thread that owns the GPU queue/device) and synchronously waits for it to
// finish. Never call this on a hot path.
bool aurora_gx_debug_dump_copy_png(const void* dest, const char* path) {
  bool ok = false;

  aurora::gfx::render_worker::enqueue_work([&]() {
    using aurora::gx::g_gxState;
    const auto it = g_gxState.copyTextures.find(dest);
    if (it == g_gxState.copyTextures.end() || !it->second.handle) {
      return;
    }
    const auto& ref = *it->second.handle;
    const uint32_t width = ref.size.width;
    const uint32_t height = ref.size.height;
    if (width == 0 || height == 0) {
      return;
    }

    using aurora::webgpu::g_device;
    using aurora::webgpu::g_instance;
    using aurora::webgpu::g_queue;

    // R8 copy textures are swizzled through a view when sampled. The
    // buffer copy sees the underlying format, including its byte stride.
    const uint32_t bytesPerPixel = ref.texture.GetFormat() == wgpu::TextureFormat::R8Unorm ? 1u : 4u;
    const uint32_t unpaddedBytesPerRow = width * bytesPerPixel;
    // wgpu requires CopyTextureToBuffer's bytesPerRow to be a multiple of 256.
    const uint32_t bytesPerRow = (unpaddedBytesPerRow + 255u) & ~255u;
    const uint64_t bufferSize = static_cast<uint64_t>(bytesPerRow) * height;

    const wgpu::BufferDescriptor readbackDescriptor{
        .label = "Shadow Dump Readback Buffer",
        .usage = wgpu::BufferUsage::MapRead | wgpu::BufferUsage::CopyDst,
        .size = bufferSize,
    };
    wgpu::Buffer readback = g_device.CreateBuffer(&readbackDescriptor);
    if (!readback) {
      return;
    }

    // Requires CopySrc on the resolved copy texture -- see
    // gfx::new_conv_texture/new_render_texture (lib/gfx/texture.cpp), which
    // this same aurora-patches/0016 also adds (a pure capability addition;
    // aurora itself never reads one of these back on its own).
    wgpu::CommandEncoder encoder = g_device.CreateCommandEncoder();
    const wgpu::TexelCopyTextureInfo copySrc{
        .texture = ref.texture,
        .mipLevel = 0, // the full-resolution level -- generated mip levels
                       // 1..N (aurora-patches/0014) are never what we want here
    };
    const wgpu::TexelCopyBufferInfo copyDst{
        .layout =
            wgpu::TexelCopyBufferLayout{
                .offset = 0,
                .bytesPerRow = bytesPerRow,
                .rowsPerImage = height,
            },
        .buffer = readback,
    };
    const wgpu::Extent3D copySize{width, height, 1};
    encoder.CopyTextureToBuffer(&copySrc, &copyDst, &copySize);
    wgpu::CommandBuffer commands = encoder.Finish();
    g_queue.Submit(1, &commands);

    // Synchronous map wait -- same WaitAnyOnly + Instance::WaitAny idiom
    // lib/webgpu/gpu.cpp uses for RequestAdapter/RequestDevice. Fine here
    // (debug tool, already on the render worker thread); never do this on
    // any per-frame path.
    wgpu::MapAsyncStatus mapStatus = wgpu::MapAsyncStatus::Error;
    const auto future = readback.MapAsync(
        wgpu::MapMode::Read, 0, bufferSize, wgpu::CallbackMode::WaitAnyOnly,
        [&](wgpu::MapAsyncStatus status, wgpu::StringView) { mapStatus = status; });
    const auto waitStatus = g_instance.WaitAny(future, 5'000'000'000);
    if (waitStatus != wgpu::WaitStatus::Success || mapStatus != wgpu::MapAsyncStatus::Success) {
      return;
    }

    const auto* mapped = static_cast<const uint8_t*>(readback.GetConstMappedRange(0, bufferSize));
    if (mapped == nullptr) {
      readback.Unmap();
      return;
    }

    std::vector<uint8_t> gray(static_cast<size_t>(width) * static_cast<size_t>(height));
    for (uint32_t y = 0; y < height; ++y) {
      const uint8_t* rowSrc = mapped + static_cast<uint64_t>(y) * bytesPerRow;
      uint8_t* rowDst = gray.data() + static_cast<size_t>(y) * width;
      for (uint32_t x = 0; x < width; ++x) {
        rowDst[x] = rowSrc[x * bytesPerPixel];
      }
    }
    readback.Unmap();

    ok = aurora::gfx::png::write_png_gray8(path, gray.data(), width, height);
  });
  aurora::gfx::render_worker::synchronize();

  return ok;
}

// MP6 "Frame Dump" debug lever (aurora-patches/0025): a host-callable,
// C-linkage GPU->CPU readback of the frame that was JUST presented.
//
// Source is aurora::webgpu::present_source() -- g_frameBuffer, or
// g_frameBufferResolved when MSAA is on -- i.e. the exact texture
// aurora::end_frame() blits to the swapchain. That means the captured image
// is the GAME image at native framebuffer resolution, BEFORE the
// present-time resample/letterbox pass and BEFORE the ImGui + RmlUi overlay
// passes (those render straight into the surface texture). For a flicker
// investigation that is the wanted signal: no FPS counter, no launcher
// chrome, no aspect-fit black bars, no resampler filtering -- just the
// frame's own pixels.
//
// Contract:
//   out          destination for tightly-packed rows (w*4 bytes per row).
//                Pass nullptr to query size/geometry without copying.
//   outCapacity  bytes available at `out` (ignored when out == nullptr).
//   rectX/rectY/rectW/rectH
//                sub-rectangle of the present source to read back, clamped
//                to the texture. rectW or rectH == 0 means "the whole
//                frame". The crop happens in the GPU->buffer copy, NOT
//                afterwards on the CPU, and that is the point: the readback
//                is the expensive part of this lever, and a small rect is
//                what lets a burst run without eating the whole idle window
//                (on MP6 that window is where the Unlocked-FPS layer
//                presents its interpolated frames -- a full-screen readback
//                starves them out entirely, so a full-screen burst can only
//                ever capture tick frames).
//   outSrcWidth/outSrcHeight  the full present-source size (pre-crop).
//   outWidth/outHeight        the size actually captured (post-clamp crop).
//   outFormat    a STABLE code owned by this function, deliberately not the
//                wgpu enum value (which is version-dependent):
//                  1 = RGBA8Unorm   2 = RGBA8UnormSrgb
//                  3 = BGRA8Unorm   4 = BGRA8UnormSrgb
// All out params are optional and are filled on success (including in the
// out == nullptr query form). Returns the number of bytes the captured
// image needs (w*h*4) -- with data actually written only when `out` was
// non-null AND outCapacity was at least that many bytes. Returns 0 on any
// failure (no frame yet, unsupported surface format, rect entirely outside
// the frame, buffer map timeout).
//
// Blocking, exactly like the copy-PNG dump above: enqueued on the render
// worker (so it is ordered strictly AFTER the end_frame work already queued
// for the frame being captured) and waited on synchronously. Debug tooling
// only -- it stalls the caller for the whole GPU readback.
uint32_t aurora_gx_debug_capture_present_frame(void* out, uint32_t outCapacity, uint32_t rectX, uint32_t rectY,
                                               uint32_t rectW, uint32_t rectH, uint32_t* outSrcWidth,
                                               uint32_t* outSrcHeight, uint32_t* outWidth, uint32_t* outHeight,
                                               uint32_t* outFormat) {
  uint32_t needed = 0;

  aurora::gfx::render_worker::enqueue_work([&]() {
    using aurora::webgpu::g_device;
    using aurora::webgpu::g_instance;
    using aurora::webgpu::g_queue;

    const auto& source = aurora::webgpu::debug_present_source();
    if (!source.texture) {
      return;
    }
    const uint32_t srcWidth = source.size.width;
    const uint32_t srcHeight = source.size.height;
    if (srcWidth == 0 || srcHeight == 0) {
      return;
    }
    if (rectX >= srcWidth || rectY >= srcHeight) {
      return; // rect entirely outside the frame -- a caller mistake, not a copy
    }
    const uint32_t width = (rectW == 0) ? (srcWidth - rectX) : std::min(rectW, srcWidth - rectX);
    const uint32_t height = (rectH == 0) ? (srcHeight - rectY) : std::min(rectH, srcHeight - rectY);
    if (width == 0 || height == 0) {
      return;
    }

    uint32_t formatCode = 0;
    switch (source.format) {
    case wgpu::TextureFormat::RGBA8Unorm:
      formatCode = 1;
      break;
    case wgpu::TextureFormat::RGBA8UnormSrgb:
      formatCode = 2;
      break;
    case wgpu::TextureFormat::BGRA8Unorm:
      formatCode = 3;
      break;
    case wgpu::TextureFormat::BGRA8UnormSrgb:
      formatCode = 4;
      break;
    default:
      // Anything else is not a 4-byte 8-bit-per-channel format this
      // readback knows how to describe; refuse rather than emit bytes the
      // offline converter would misinterpret.
      return;
    }

    constexpr uint32_t bytesPerPixel = 4;
    const uint32_t unpaddedBytesPerRow = width * bytesPerPixel;
    const uint32_t imageBytes = unpaddedBytesPerRow * height;

    if (outSrcWidth != nullptr) {
      *outSrcWidth = srcWidth;
    }
    if (outSrcHeight != nullptr) {
      *outSrcHeight = srcHeight;
    }
    if (outWidth != nullptr) {
      *outWidth = width;
    }
    if (outHeight != nullptr) {
      *outHeight = height;
    }
    if (outFormat != nullptr) {
      *outFormat = formatCode;
    }
    needed = imageBytes;
    if (out == nullptr || outCapacity < imageBytes) {
      return; // size/geometry query, or the caller's buffer is too small
    }

    // wgpu requires CopyTextureToBuffer's bytesPerRow to be a multiple of 256.
    const uint32_t bytesPerRow = (unpaddedBytesPerRow + 255u) & ~255u;
    const uint64_t bufferSize = static_cast<uint64_t>(bytesPerRow) * height;

    const wgpu::BufferDescriptor readbackDescriptor{
        .label = "Frame Dump Readback Buffer",
        .usage = wgpu::BufferUsage::MapRead | wgpu::BufferUsage::CopyDst,
        .size = bufferSize,
    };
    wgpu::Buffer readback = g_device.CreateBuffer(&readbackDescriptor);
    if (!readback) {
      needed = 0;
      return;
    }

    // create_render_texture() already requests CopySrc on both frame
    // buffers (lib/webgpu/gpu.cpp), so no usage-flag change is needed here.
    wgpu::CommandEncoder encoder = g_device.CreateCommandEncoder();
    const wgpu::TexelCopyTextureInfo copySrc{
        .texture = source.texture,
        .mipLevel = 0,
        .origin = wgpu::Origin3D{rectX, rectY, 0},
    };
    const wgpu::TexelCopyBufferInfo copyDst{
        .layout =
            wgpu::TexelCopyBufferLayout{
                .offset = 0,
                .bytesPerRow = bytesPerRow,
                .rowsPerImage = height,
            },
        .buffer = readback,
    };
    const wgpu::Extent3D copySize{width, height, 1};
    encoder.CopyTextureToBuffer(&copySrc, &copyDst, &copySize);
    wgpu::CommandBuffer commands = encoder.Finish();
    g_queue.Submit(1, &commands);

    wgpu::MapAsyncStatus mapStatus = wgpu::MapAsyncStatus::Error;
    const auto future = readback.MapAsync(
        wgpu::MapMode::Read, 0, bufferSize, wgpu::CallbackMode::WaitAnyOnly,
        [&](wgpu::MapAsyncStatus status, wgpu::StringView) { mapStatus = status; });
    const auto waitStatus = g_instance.WaitAny(future, 5'000'000'000);
    if (waitStatus != wgpu::WaitStatus::Success || mapStatus != wgpu::MapAsyncStatus::Success) {
      needed = 0;
      return;
    }

    const auto* mapped = static_cast<const uint8_t*>(readback.GetConstMappedRange(0, bufferSize));
    if (mapped == nullptr) {
      readback.Unmap();
      needed = 0;
      return;
    }

    // De-pad: the readback buffer's rows are 256-byte aligned, the caller's
    // buffer is tightly packed.
    auto* dst = static_cast<uint8_t*>(out);
    for (uint32_t y = 0; y < height; ++y) {
      std::memcpy(dst + static_cast<size_t>(y) * unpaddedBytesPerRow,
                  mapped + static_cast<uint64_t>(y) * bytesPerRow, unpaddedBytesPerRow);
    }
    readback.Unmap();
  });
  aurora::gfx::render_worker::synchronize();

  return needed;
}

} // extern "C"
