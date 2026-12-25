#pragma once

#include <cstddef>
#include <cstdint>

#include <webgpu/webgpu_cpp.h>

namespace aurora::gfx {

/// Optional timestamps for a custom pass; call only on the render worker.
#ifndef AURORA_PLAYER_BUILD
const wgpu::PassTimestampWrites* gpu_pass_timestamps(const char* label) noexcept;
#else
inline constexpr const wgpu::PassTimestampWrites* gpu_pass_timestamps(const char*) noexcept { return nullptr; }
#endif

inline constexpr size_t InlineDrawPayloadSize = 128;

/// Generational handle: 0 is never valid, and IDs are not reused after unregister_draw_type.
using DrawTypeId = uint64_t;
inline constexpr DrawTypeId InvalidDrawType = 0;

struct Range {
  uint32_t offset = 0;
  uint32_t size = 0;

  bool operator==(const Range& rhs) const { return offset == rhs.offset && size == rhs.size; }
  bool operator!=(const Range& rhs) const { return !(*this == rhs); }
};

struct DrawContext {
  wgpu::Device device;
  wgpu::Queue queue;
  wgpu::Buffer vertexBuffer;
  wgpu::Buffer indexBuffer;
  wgpu::Buffer uniformBuffer;
  wgpu::Buffer storageBuffer;
  wgpu::TextureFormat colorFormat;
  wgpu::TextureFormat depthFormat;
  uint32_t sampleCount = 1;
  uint32_t targetWidth = 0;
  uint32_t targetHeight = 0;
  /// [MP6] Not Undefined: the pass has a second color target of this format
  /// (motion vectors for a temporal upscaler). Pipelines drawn in it must
  /// declare that target too; leave its write mask empty unless the draw
  /// reports motion (previous minus current position, render-target UV).
  wgpu::TextureFormat motionFormat = wgpu::TextureFormat::Undefined;
  /// [MP6] Not Undefined: the pass also has a material target of this format,
  /// after the motion target when both exist. Pipelines drawn in it must
  /// declare it. Only GX draws write it; leave its write mask empty.
  wgpu::TextureFormat materialFormat = wgpu::TextureFormat::Undefined;
  /// Conservative pixel bounds of the pass's GX draws. A coverage pass may
  /// seed its private depth only in this area. Unknown coverage is full size.
  struct Bounds {
    uint32_t x, y, width, height;
  } gxBounds{};
};

/// [MP6] Format of the material target (unlit receiver color, alpha as tag).
inline constexpr wgpu::TextureFormat MaterialFormat = wgpu::TextureFormat::RGBA8Unorm;
/// Appends the extra color targets of the pass (motion, then material) with
/// empty write masks after a custom pipeline's own targets. Returns the count.
template <typename Targets>
uint32_t append_pass_targets(const DrawContext& ctx, Targets& targets, uint32_t count) {
  if (ctx.motionFormat != wgpu::TextureFormat::Undefined) {
    targets[count++] = wgpu::ColorTargetState{.format = ctx.motionFormat, .writeMask = wgpu::ColorWriteMask::None};
  }
  if (ctx.materialFormat != wgpu::TextureFormat::Undefined) {
    targets[count++] = wgpu::ColorTargetState{.format = ctx.materialFormat, .writeMask = wgpu::ColorWriteMask::None};
  }
  return count;
}
/// [MP6] Single-sample EFB passes of the frames that follow carry the
/// material target while this is on. Game thread.
void set_material_target(bool enabled) noexcept;
/// The pass being recorded has the material target. Game thread.
bool recording_material_pass() noexcept;
/// The texture an encoder task copies the material target into, for the
/// frame being recorded. Null when that frame has no material target.
wgpu::TextureView material_snapshot_view(uint32_t& width, uint32_t& height) noexcept;
/// The texture an encoder task copies the material target into, for the
/// frame being recorded. Null when that frame has no material target.
wgpu::TextureView material_snapshot_view(uint32_t& width, uint32_t& height) noexcept;

/// Invoked on the render worker thread while replaying the pass the draw was
/// recorded into. The encoder's pipeline/bind-group/viewport/scissor state is
/// restored after the callback returns. Handles in the context are borrowed and
/// valid only for the duration of the call. sampleCount/target dimensions are
/// those of the containing pass (offscreen passes are always single-sample).
using DrawCallback = void (*)(const DrawContext& ctx, const wgpu::RenderPassEncoder& pass,
                              const void* payload, size_t payloadSize, void* userdata);

struct DrawTypeDescriptor {
  const char* label = nullptr;
  DrawCallback draw = nullptr;
  void* userdata = nullptr;
  // [MP6] Its pipelines never test or write depth (pass statistics count
  // the depth use of a pass's draws, MP6_EFB_PASS_STATS=2).
  bool depthFree = false;
};

wgpu::Device device() noexcept;
wgpu::Queue queue() noexcept;
/// Reuse immutable bindings; entries expire after inactivity or cache reset.
/// A returned handle keeps its resources alive independently of the cache.
wgpu::BindGroup cached_bind_group(const wgpu::BindGroupDescriptor& descriptor);
wgpu::TextureFormat color_format() noexcept;
wgpu::TextureFormat depth_format() noexcept;
uint32_t sample_count() noexcept;
bool uses_reversed_z() noexcept;
/// Port AO recovery policy, fixed by the selected adapter for this device.
bool ao_compatibility_mode() noexcept;
/// [MP6] The EFB's sample count, whether or not a frame is being recorded.
uint32_t efb_sample_count() noexcept;
/// Expected motion attachment for a presented frame, before recording starts.
wgpu::TextureFormat warmup_motion_format() noexcept;
/// [MP6] The EFB's size in render pixels. Not tied to a frame being recorded.
void efb_size(uint32_t& width, uint32_t& height) noexcept;

DrawTypeId register_draw_type(const DrawTypeDescriptor& desc);
void unregister_draw_type(DrawTypeId type) noexcept;
/// Records an inline custom draw into the currently open render pass at the
/// current position in the command stream. Payload (<= InlineDrawPayloadSize)
/// is copied. Returns false (with a warning) outside an active render pass.
bool push_custom_draw(DrawTypeId type, const void* payload, size_t payloadSize);
/// A custom draw whose outputs are consumed only by this frame's scene effects.
bool push_frame_effect_draw(DrawTypeId type, const void* payload, size_t payloadSize);

// Custom render pipelines in the shared pipeline cache. A type is a pure
// function from a small POD key (no padding, no pointers) to a pipeline; the
// keys a scene uses are recorded and built ahead of use on later visits like
// GX pipelines, and a missing one is counted as a stall. create may run on a
// pipeline compile thread, so it must only use the key and objects it makes
// thread-safely itself. Bump version when create's output changes for a key.
using PipelineTypeId = uint64_t;
inline constexpr PipelineTypeId InvalidPipelineType = 0;
inline constexpr size_t MaxPipelineKeySize = 96;
using PipelineCreateCallback = wgpu::RenderPipeline (*)(const void* key, size_t keySize);
// Adapts a recorded key (from the bundled seed, recorded on another platform,
// or this device's own recording) to what this device would ask for: target
// formats, sample count, platform variants. Returns false to skip the key.
using PipelineReplayCallback = bool (*)(void* key, size_t keySize);
struct PipelineTypeDescriptor {
  const char* name = nullptr; // stable across runs: identifies saved keys
  uint32_t version = 0;
  PipelineCreateCallback create = nullptr;
  PipelineReplayCallback replay = nullptr; // optional
};
PipelineTypeId register_pipeline_type(const PipelineTypeDescriptor& desc);
// The pipeline for key, built now on this thread if nothing has built it yet.
wgpu::RenderPipeline custom_pipeline(PipelineTypeId type, const void* key, size_t keySize);
// Best-effort preparation on the existing compile workers. A real draw
// still calls custom_pipeline and owns any first-use recording.
void prewarm_custom_pipeline(PipelineTypeId type, const void* key, size_t keySize);

/// Generational handle: 0 is never valid, and IDs are not reused after unregister_encoder_task_type.
using EncoderTaskId = uint64_t;
inline constexpr EncoderTaskId InvalidEncoderTask = 0;

struct EncoderTaskContext {
  wgpu::Device device;
  wgpu::Queue queue;
  wgpu::Buffer vertexBuffer;
  wgpu::Buffer indexBuffer;
  wgpu::Buffer uniformBuffer;
  wgpu::Buffer storageBuffer;
  // Requested by readsDepth; valid only while encoding this task. Never retain
  // it for a later draw: the loading continuation will write the attachment.
  wgpu::TextureView depth;
  uint32_t targetWidth = 0;
  uint32_t targetHeight = 0;
  uint32_t sampleCount = 1;
  /// [MP6] The frame's motion-vector target (RG16Float, previous minus current
  /// position in render-target UV), or null when the frame records none. It
  /// holds the EFB passes encoded so far; copy it, never sample it in a pass
  /// of this frame that draws to the EFB.
  wgpu::Texture motion;
  /// [MP6] No pass after this task writes the motion target (the effect
  /// asked for ResolveDesc::lastMotionRead), so it may be sampled directly.
  bool motionFinal = false;
  /// [MP6] The frame's material target and the texture a task copies the
  /// part it needs into (CopyTextureToTexture), or null when the frame has
  /// none. The target holds the EFB passes encoded so far; a pass of this
  /// frame that draws to the EFB can sample only the copy.
  wgpu::Texture material;
  wgpu::Texture materialSnapshot;
  // Raster jitter in EFB pixels, captured for this frame.
  float jitter[2]{};
};

/// Invoked on the render worker thread with the frame's command encoder,
/// positioned between two render passes. The callback may begin/end compute
/// passes and record copies on the encoder; it must leave no pass open when it
/// returns and must not Finish the encoder. Handles in the context are borrowed
/// and valid only for the duration of the call. Data appended to the streaming
/// buffers before the task was pushed is GPU-visible inside it.
using EncoderTaskCallback = void (*)(const EncoderTaskContext& ctx, const wgpu::CommandEncoder& cmd,
                                     const void* payload, size_t payloadSize, void* userdata);
// Same ordering as an encoder task. Aurora's native GPU interop may submit
// commands and replace the encoder. Use the updated handle for later commands.
using InteropEncoderTaskCallback = void (*)(const EncoderTaskContext& ctx, wgpu::CommandEncoder& cmd,
                                           const void* payload, size_t payloadSize, void* userdata);

struct EncoderTaskDescriptor {
  const char* label = nullptr;
  EncoderTaskCallback callback = nullptr;
  void* userdata = nullptr;
  // Seal/store EFB depth and expose it to this ordered task, without a copy.
  // The task must consume depth before returning; this is not a snapshot API.
  bool readsDepth = false;
  InteropEncoderTaskCallback interopCallback = nullptr;
  // [MP6] Pushed with push_frame_effect_task, it only changes the frame's
  // picture and keeps nothing for later frames: a frame that is never shown
  // leaves it out, and it does not keep that frame's earlier passes alive.
  bool skipWhenHidden = false;
};

EncoderTaskId register_encoder_task_type(const EncoderTaskDescriptor& desc);
void unregister_encoder_task_type(EncoderTaskId type) noexcept;
/// Seals the current EFB pass, records an encoder task to execute on the frame
/// encoder at this point, and resumes rendering on a pass that loads the
/// existing contents. Payload semantics match push_custom_draw. Returns false
/// (with a warning) outside an active render pass or while an offscreen pass
/// is open.
bool push_encoder_task(EncoderTaskId type, const void* payload, size_t payloadSize);
/// The task only produces color for the current frame. The worker may report
/// that color is unobserved; the callback still executes in order.
bool push_frame_effect_task(EncoderTaskId type, const void* payload, size_t payloadSize);
bool effect_output_unobserved() noexcept;

/// The current recording (zero outside a frame), and the last frame whose
/// commands have all left the render worker. Skipped effects can release
/// their CPU-side inputs at that point. This is not a GPU completion fence.
uint64_t recording_frame_id() noexcept;
uint64_t retired_frame_id() noexcept;

/// Reject visible output without dropping the frame's graphics dependencies.
void invalidate_recording_frame_output() noexcept;
void invalidate_worker_frame_output() noexcept;
/// Zero for an ordinary, hidden or replay packet.
uint64_t recording_frame_output_recovery() noexcept;

/// Append transient data to the shared per-frame streaming buffers. Returned
/// ranges are valid for the current frame only. Returns an empty Range (with a
/// warning) outside an active recording frame.
Range push_verts(const uint8_t* data, size_t length, size_t alignment);
Range push_indices(const uint8_t* data, size_t length, size_t alignment);
Range push_uniform(const uint8_t* data, size_t length);
Range push_storage(const uint8_t* data, size_t length);

struct ResolveDesc {
  bool color = true;
  bool depth = false;
  // [MP6] For a frame effect (resolve_frame_effect): no later effect of this
  // frame reads motion vectors. Unless a temporal upscaler reads them, the EFB
  // passes after this one then write none.
  bool lastMotionRead = false;
};

// Preserve work that produces the EFB for a reader outside its scene effects.
void preserve_efb_output() noexcept;

struct ResolvedTargets {
  wgpu::TextureView color;  // single-sample snapshot; null if not requested
  wgpu::TextureView depth;  // single-sample R32Float depth snapshot; null if not requested
  wgpu::TextureFormat colorFormat = wgpu::TextureFormat::Undefined;
  uint32_t width = 0;
  uint32_t height = 0;
};

/// Snapshots the current pass targets into pooled textures (valid for the
/// current frame), then: on the EFB, continues rendering on a fresh EFB pass
/// (GXCopyTex semantics); in an offscreen pass created by create_pass, ends it
/// and restores the suspended EFB pass (GXRestoreFrameBuffer semantics).
/// Requesting neither color nor depth is a plain pass break (or offscreen
/// close, discarding its output). Depth is left null when unsupported by the
/// device. Returns false (with a warning) outside an active render pass.
bool resolve_pass(const ResolveDesc& desc, ResolvedTargets& out);
struct ResolveRegion {
  float left, top, right, bottom; // EFB-normalized clip rectangle
  float filterRadiusOverTargetHeight = 0.f;
};

/// Like resolve_pass, with EFB-coordinate snapshots populated within the
/// conservative pixel bounds of region plus its declared filter halo.
/// Consumers must only sample this coverage. Texture sizes and coordinates
/// remain those of the EFB. Offscreen and invalid regions use full snapshots.
bool resolve_pass_region(const ResolveDesc& desc, ResolvedTargets& out, const ResolveRegion& region);
/// The snapshot is consumed only by effects that modify the current frame.
bool resolve_frame_effect(const ResolveDesc& desc, ResolvedTargets& out,
                          const ResolveRegion* region = nullptr);

/// All reads of this private snapshot (including any paired depth) have
/// been queued on the current EFB pass. Its storage may be reused after
/// that pass. Never release an exported view or a pending batched read.
void retire_effect_snapshot(const wgpu::TextureView& color);

/// Game-thread serial of potential GX depth writes to the EFB (not offscreen
/// targets). Drains pending FIFO state without breaking the pass or waiting for
/// the GPU. Compare for inequality; merged draws also advance this serial.
/// Clears expressed as GX draws count too; callers must mark their clear boundary.
uint64_t efb_depth_write_serial();

/// Opens an offscreen render pass (GXCreateFrameBuffer semantics): cleared
/// single-sample color+depth at (width, height) with full-target
/// viewport/scissor. Subsequent draws target it until resolve_pass restores the
/// EFB. Nesting is unsupported: returns false (with a warning) outside an
/// active render pass or while any offscreen pass is already open.
/// Color is frame-owned and exported without a copy when this pass is resolved
/// directly. GXCreateFrameBuffer retains its separate reusable-target behavior.
bool create_pass(uint32_t width, uint32_t height);

struct BorrowedPassDepth {
  wgpu::TextureView view;
  uint32_t width = 0, height = 0, sampleCount = 0;
};

/// Seal EFB writes and open a same-size, cleared single-sample offscreen pass.
/// Its draws may sample the borrowed EFB depth attachment until resolve_pass
/// closes this offscreen pass. This is NOT a snapshot: never use the view in
/// a later EFB pass or retain it across frames. MSAA consumers must explicitly
/// select a sample. No EFB depth writes occur during this offscreen bracket.
/// Returns false with an empty output without opening a pass on invalid input.
bool create_pass_from_efb_depth(BorrowedPassDepth& out);

/// Open the compatibility coverage target with a private R32 depth copy.
/// Only valid for its seed draw, within that draw's gxBounds. The snapshot
/// must not be published to a later pass or used as a full EFB copy.
bool create_coverage_pass(ResolvedTargets& out);

/// Seal EFB writes and open a same-size color-only coverage target using the
/// existing single-sample EFB depth attachment read-only. All draws MUST have
/// depth/stencil writes disabled. resolve_pass closes this bracket before EFB
/// writes resume. No depth copy or private depth allocation is needed.
/// MSAA/nested/inactive passes return false, with zero output dimensions.
bool create_pass_with_readonly_efb_depth(uint32_t& width, uint32_t& height);

/// True while an offscreen pass (create_pass or GXCreateFrameBuffer) is open.
bool is_offscreen() noexcept;

/// Blocks until the render worker has drained its queue. After this returns,
/// no draw callback is executing or queued to execute; used before unloading
/// code that registered draw types. Callable from the game thread only.
void synchronize();

/// Release a texture the caller is done with. In a browser it is destroyed a
/// few recorded frames later (a dropped GPUTexture otherwise keeps its memory
/// until the page's garbage collector runs, which Safari does late); elsewhere
/// the reference is just dropped. Safe for textures used by recorded frames.
void retire_texture(wgpu::Texture texture) noexcept;

/// Converted GX textures not drawn for this many seconds are dropped (0 or
/// less: the MP6_TEXTURE_IDLE_SECONDS default, 3). A host under memory
/// pressure can shorten it; it never lengthens the configured time.
void set_texture_idle_seconds(int seconds) noexcept;

} // namespace aurora::gfx
