#include "common.hpp"
#include <aurora/draw_count.hpp>
#include "uniform_writer.hpp"

#include "clear.hpp"
#include "depth_peek.hpp"
#include "../internal.hpp"
#include "../webgpu/gpu.hpp"
#include "../webgpu/gpu_prof.hpp"
#include "../gx/pipeline.hpp"
#ifdef AURORA_ENABLE_RMLUI
#include "../rmlui/pipeline.hpp"
#endif
#include "pipeline_cache.hpp"
#include "raytracing.hpp"
#include "render_worker.hpp"
#include "tex_copy_conv.hpp"
#include "tex_palette_conv.hpp"
#include "tex_upscale.hpp"
#include "texture_replacement.hpp"
#include "texture.hpp"
#include "upscale.hpp"
#include "../window.hpp"
#include "../gx/fifo.hpp"
#include "../gx/resident.hpp"
#include "../gx/command_processor.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <bit>
#include <cstdlib>
#include <deque>
#include <mutex>
#include <optional>
#include <ranges>
#include <string>
#include <thread>

#include <absl/container/flat_hash_map.h>
#include <magic_enum.hpp>

#include "tracy/Tracy.hpp"

namespace aurora::gfx {
// [MP6] Resident geometry heaps (gx/resident.hpp), render worker only.
static wgpu::Buffer s_residentVertex;
static wgpu::Buffer s_residentIndex;
static wgpu::BindGroup s_residentGroup;
static WGPUBuffer s_residentGroupStorage = nullptr;
static wgpu::BindGroup s_residentFullGroup; // both bindings the vertex heap

static Module Log("aurora::gfx");

using webgpu::g_device;
using webgpu::g_instance;
using webgpu::g_queue;

#ifdef AURORA_GFX_DEBUG_GROUPS
std::vector<std::string> g_debugGroupStack;
std::vector<std::string> g_debugMarkers;
#endif
#ifndef AURORA_PLAYER_BUILD
// [MP6] GX2_SET_DRAW_TAG (decoder thread): stamped on each recorded command.
static uint32_t g_drawTag = 0;

static std::string pass_label(std::string_view kind) {
#ifdef AURORA_GFX_DEBUG_GROUPS
  if (!g_debugGroupStack.empty()) {
    return fmt::format("{} ({})", kind, g_debugGroupStack.back());
  }
#endif
  return std::string{kind};
}
#endif

// A frame's vertex, uniform, index and storage data, then its texture
// uploads, in one CPU-visible region.
#ifdef __EMSCRIPTEN__
// Web texture uploads go straight to Queue::WriteTexture: no region for them.
constexpr uint64_t FrameTextureUploadSize = 0;
constexpr uint64_t VertexStagingSize = VertexBufferSize;
#else
constexpr uint64_t FrameTextureUploadSize = UseTextureBuffer ? TextureUploadSize : 0;
constexpr uint64_t VertexStagingSize = 512 * 1024;
#endif
// Staging is replicated per in-flight slot. Most frames use less than
// 1 MiB of uniforms and 512 KiB of vertices. Keep the GPU bindings and their
// original limits stable, spilling rare larger uploads to a host tail.
constexpr uint64_t UniformStagingSize = 2 * 1024 * 1024;
static_assert(UniformStagingSize <= UniformBufferSize && VertexStagingSize <= VertexBufferSize);
constexpr uint64_t FrameDataSize =
    UniformStagingSize + VertexStagingSize + IndexBufferSize + StorageBufferSize + FrameTextureUploadSize;
#ifdef __EMSCRIPTEN__
// Web: Queue::WriteBuffer puts the frame's buffer data straight into the
// shared buffers (queue order keeps it behind the previous frame's
// commands), and texture uploads go straight in with Queue::WriteTexture
// (every upload fills a texture created this frame, so nothing has drawn
// from it yet). The GPU staging buffers are left unused: at full size they
// were 3 x 62 MB of the page's GPU memory, which iOS counts.
constexpr uint64_t StagingBufferSize = 4;
#else
constexpr uint64_t StagingBufferSize = FrameDataSize;
#endif
#ifdef _WIN32
// [MP6] Room for one frame being recorded and three with the render worker.
// How many are used is set_frames_ahead()'s choice: free-running Unlocked FPS
// takes them all, so the worker and the GPU still have frames to draw while
// the next tick is simulated; everything else keeps two.
constexpr size_t FrameSlotCount = 4;
#else
constexpr size_t FrameSlotCount = 2;
#endif
#ifdef __EMSCRIPTEN__
// Web: staging is filled by Queue::WriteBuffer at end_frame and its slot is
// free again at once (no MapAsync round trip), so the extra slots that cover
// map latency on native only cost memory: each is 62 MB of GPU buffer, and
// iOS kills the page when its total memory grows too large.
constexpr size_t StagingBufferCount = FrameSlotCount + 1;
#else
constexpr size_t StagingBufferCount = FrameSlotCount + 3;
#endif

#ifdef __EMSCRIPTEN__
// Web: a frame's vertices, uniforms, indices and storage are recorded into
// growable host buffers, and end_frame writes the bytes the frame used to the
// shared GPU buffers with Queue::WriteBuffer. The GPU buffers start at the
// sizes in common.hpp and grow (grow_web_buffer) instead of aborting when a
// frame outgrows them.
enum WebRegion : size_t { WebVerts, WebUniforms, WebIndices, WebStorage, WebRegionCount };
struct WebRegionState {
  uint64_t capacity;
  // The host buffer the last uploaded frame handed back, for the next frame.
  ByteBuffer host;
};
static std::array<WebRegionState, WebRegionCount> g_webRegions{{
    {VertexBufferSize, {}},
    {UniformBufferSize, {}},
    {IndexBufferSize, {}},
    {StorageBufferSize, {}},
}};
static void grow_web_buffer(WebRegion region, uint64_t needed);
#endif

struct StagingHighWater {
  uint32_t verts = 0;
  uint32_t uniforms = 0;
  uint32_t indices = 0;
  uint32_t storage = 0;
  uint32_t textureUpload = 0;
  size_t textureUploadCount = 0;
};

struct CustomDrawCommand {
  DrawTypeId type;
  uint32_t payloadSize;
  std::array<std::byte, InlineDrawPayloadSize> payload;
};

struct ShaderDrawCommand {
  ShaderType type;
  union {
    clear::DrawData clear;
    gx::DrawData gx;
#ifdef AURORA_ENABLE_RMLUI
    rmlui::DrawData rml;
#endif
  };
};
enum class CommandType {
  SetViewport,
  SetScissor,
  Draw,
  CustomDraw,
  DebugMarker,
};
struct Command {
  CommandType type;
#ifndef AURORA_PLAYER_BUILD
  uint32_t tag = 0; // [MP6] GX2_SET_DRAW_TAG at record time (MP6_GPU_DRAW_TIMES)
#endif
#ifdef AURORA_GFX_DEBUG_GROUPS
  std::vector<std::string> debugGroupStack;
#endif
  union Data {
    Viewport setViewport;
    ClipRect setScissor;
    ShaderDrawCommand draw;
    CustomDrawCommand customDraw;
    size_t debugMarkerIndex;
  } data;
};
} // namespace aurora::gfx

namespace aurora {
// For types that we can't ensure are safe to hash with has_unique_object_representations,
// we create specialized methods to handle them. Note that these are highly dependent on
// the structure definition, which could easily change with Dawn updates.
template <>
inline HashType xxh3_hash(const WGPUBindGroupDescriptor& input, HashType seed) {
  constexpr auto offset = offsetof(WGPUBindGroupDescriptor, layout); // skip nextInChain, label
  const auto hash = xxh3_hash_s(reinterpret_cast<const u8*>(&input) + offset,
                                sizeof(WGPUBindGroupDescriptor) - offset - sizeof(void*) /* skip entries */, seed);
  return xxh3_hash_s(input.entries, sizeof(WGPUBindGroupEntry) * input.entryCount, hash);
}
template <>
inline HashType xxh3_hash(const wgpu::SamplerDescriptor& input, HashType seed) {
  constexpr auto offset = offsetof(wgpu::SamplerDescriptor, addressModeU); // skip nextInChain, label
  return xxh3_hash_s(reinterpret_cast<const u8*>(&input) + offset,
                     sizeof(wgpu::SamplerDescriptor) - offset - 2 /* skip padding */, seed);
}
} // namespace aurora

namespace aurora::gfx {
namespace {
struct CachedBindGroup {
  wgpu::BindGroup bindGroup;
  uint32_t lastUsedFrame = 0;
#ifdef __EMSCRIPTEN__
  // Bind groups are keyed by the raw handles in their entries. Native Dawn
  // keeps a bound view/buffer/sampler alive, so a cached key can't be
  // reused; emdawnwebgpu frees the handle as soon as the app drops it and
  // the next CreateView/CreateBuffer can return the same address -- then a
  // lookup hands back the stale group still showing the OLD texture (RmlUi's
  // regenerated font atlas: scrambled menu text on the iPhone). Holding the
  // handles here keeps every cached key unique for as long as it is cached.
  std::vector<wgpu::TextureView> views;
  std::vector<wgpu::Buffer> buffers;
  std::vector<wgpu::Sampler> samplers;
#endif
};

#ifdef __EMSCRIPTEN__
void hold_bind_group_entries(CachedBindGroup& cached, const WGPUBindGroupDescriptor& descriptor) {
  for (size_t i = 0; i < descriptor.entryCount; ++i) {
    const auto& entry = descriptor.entries[i];
    if (entry.textureView) cached.views.emplace_back(entry.textureView);
    if (entry.buffer) cached.buffers.emplace_back(entry.buffer);
    if (entry.sampler) cached.samplers.emplace_back(entry.sampler);
  }
}
#endif

struct RuntimeDrawType {
#ifndef AURORA_PLAYER_BUILD
  std::string label;
#endif
  DrawCallback draw = nullptr;
  void* userdata = nullptr;
  bool depthFree = false;
  uint32_t generation = 1;
};

struct RuntimeEncoderTaskType {
#ifndef AURORA_PLAYER_BUILD
  std::string label;
#endif
  EncoderTaskCallback callback = nullptr;
  InteropEncoderTaskCallback interopCallback = nullptr;
  void* userdata = nullptr;
  bool readsDepth = false;
  bool skipWhenHidden = false;
  uint32_t generation = 1;
};

constexpr uint32_t draw_type_index(DrawTypeId id) { return static_cast<uint32_t>(id & 0xFFFFFFFFu); }
constexpr uint32_t draw_type_generation(DrawTypeId id) { return static_cast<uint32_t>(id >> 32); }
constexpr DrawTypeId make_draw_type_id(uint32_t index, uint32_t generation) {
  return static_cast<DrawTypeId>(generation) << 32 | index;
}

constexpr uint32_t BindGroupCacheRetainFrames = 32;
constexpr uint32_t BindGroupCacheSweepPeriod = 16;
} // namespace

static absl::flat_hash_map<BindGroupRef, CachedBindGroup> g_cachedBindGroups;
static absl::flat_hash_map<SamplerRef, wgpu::Sampler> g_cachedSamplers;
static std::vector<RuntimeDrawType> g_runtimeDrawTypes;
static std::vector<uint32_t> g_freeDrawTypeSlots;
static std::vector<RuntimeEncoderTaskType> g_runtimeEncoderTaskTypes;
static std::vector<uint32_t> g_freeEncoderTaskTypeSlots;
static std::mutex g_bindGroupCacheMutex;
static std::mutex g_samplerCacheMutex;
static std::mutex g_runtimeDrawTypeMutex;

// Requires g_runtimeDrawTypeMutex held.
static const RuntimeDrawType* find_runtime_draw_type(DrawTypeId id) {
  const auto idx = draw_type_index(id);
  if (id == InvalidDrawType || idx >= g_runtimeDrawTypes.size()) {
    return nullptr;
  }
  const auto& slot = g_runtimeDrawTypes[idx];
  if (slot.generation != draw_type_generation(id) || slot.draw == nullptr) {
    return nullptr;
  }
  return &slot;
}

// Requires g_runtimeDrawTypeMutex held.
static const RuntimeEncoderTaskType* find_runtime_encoder_task_type(EncoderTaskId id) {
  const auto idx = draw_type_index(id);
  if (id == InvalidEncoderTask || idx >= g_runtimeEncoderTaskTypes.size()) {
    return nullptr;
  }
  const auto& slot = g_runtimeEncoderTaskTypes[idx];
  if (slot.generation != draw_type_generation(id) || (slot.callback == nullptr && slot.interopCallback == nullptr)) {
    return nullptr;
  }
  return &slot;
}

wgpu::Buffer g_vertexBuffer;
wgpu::Buffer g_uniformBuffer;
wgpu::Buffer g_indexBuffer;
wgpu::Buffer g_storageBuffer;
#ifndef __EMSCRIPTEN__
struct OverflowBuffer {
  wgpu::Buffer buffer;
  wgpu::BindGroup bindGroup;
  uint64_t lastFrame = 0;
};

static OverflowBuffer g_overflowIndices;
static OverflowBuffer g_overflowStorage;
#endif
enum class BufferMapState {
  Unmapped,
  Mapping,
  Mapped,
};
static std::array<wgpu::Buffer, StagingBufferCount> g_stagingBuffers;
static std::array<std::atomic<BufferMapState>, StagingBufferCount> s_mappingStates;
static wgpu::Limits g_cachedLimits;
static std::atomic_uint32_t g_frameIndex{UINT32_MAX};
static PipelineRef g_currentPipeline;
wgpu::BindGroupLayout g_staticBindGroupLayout;
wgpu::BindGroup g_staticBindGroup;
wgpu::BindGroupLayout g_uniformBindGroupLayout;
wgpu::BindGroup g_uniformBindGroup;

#ifndef AURORA_PLAYER_BUILD
// for imgui debug
// One worker publishes complete frames; API callers receive thread-local
// snapshots. Do not expose worker-owned storage or mix atomic/plain accesses.
static AuroraStats s_completedStats{};
static std::mutex s_statsMutex;

static void publish_completed_stats(const AuroraStats& stats) {
  std::lock_guard lock{s_statsMutex};
  s_completedStats = stats;
}

static AuroraStats read_completed_stats() {
  AuroraStats snapshot;
  {
    std::lock_guard lock{s_statsMutex};
    snapshot = s_completedStats;
  }
  read_pipeline_stats(snapshot);
  return snapshot;
}
#endif
uint32_t g_drawCallCount = 0;
#ifndef AURORA_PLAYER_BUILD
uint32_t g_mergedDrawCallCount = 0;
#endif

using CommandList = std::vector<Command>;
struct RenderPass {
#ifndef AURORA_PLAYER_BUILD
  std::string label;
#endif
  wgpu::TextureView colorView;
  wgpu::TextureView resolveView; // MSAA resolve target; null if msaaSamples == 1
  wgpu::TextureView depthStencilView;
  wgpu::Texture copySourceTexture;
  wgpu::TextureView copySourceView;
  wgpu::TextureView copySourceDepthView;
  wgpu::Extent3D targetSize;
  uint32_t msaaSamples = 1;

  TextureHandle resolveTarget;
  GXTexFmt resolveFormat = GX_TF_RGBA8;
  ClipRect resolveRect;
  Range resolveUniformRange;
  ClipRect filterArea{}; // Zero width preserves full-surface filtering.
  float resolveSoften = 0.f; // [MP6] tex_copy_conv::soften radius, texels
  // Zero extent means the entire target. Regional views keep EFB coordinates.
  ClipRect snapshotRegion{};
  // Snapshots for the public resolve_pass API
  wgpu::Texture snapshotColorDst;
  wgpu::TextureView snapshotDepthDst;
  // A private coverage snapshot can wait for the offscreen GX scissor
  // union. The EFB keeps its consumer and store, but only the following
  // coverage pass encodes the copy. No EFB writer can intervene.
  bool snapshotForCoverage = false;
  struct CoverageDepth {
    wgpu::TextureView src, dst;
    uint32_t samples = 0;
  } coverageDepth;
  std::optional<DrawContext::Bounds> coverageBounds;
  // Public offscreen passes own a unique color destination for this frame.
  // Export it directly instead of copying the completed attachment again.
  bool colorSnapshotTarget = false;
  bool deferredOffscreen = false; // Select attachment storage when the copy is known.
  bool independentCopy = false; // The continuation clears both attachments.
  bool directShadow = false; // Mip zero is already the render target.
  bool colorSnapshotExported = false;
  // Immutable snapshot inherited only by a loading continuation. Any draw or
  // clear invalidates reuse; offscreen suspension preserves the EFB identity.
  wgpu::TextureView unchangedDepthSnapshot;
  bool storedDepth = false;
  bool deferColorResolve = false;
  Vec4<float> clearColorValue{0.f, 0.f, 0.f, 0.f};
  float clearDepthValue = gx::UseReversedZ ? 0.f : 1.f;
  wgpu::LoadOp colorLoadOp = wgpu::LoadOp::Undefined;
  wgpu::StoreOp colorStoreOp = wgpu::StoreOp::Store;
  wgpu::LoadOp depthLoadOp = wgpu::LoadOp::Undefined;
  wgpu::StoreOp depthStoreOp = wgpu::StoreOp::Store;
  wgpu::LoadOp stencilLoadOp = wgpu::LoadOp::Undefined;
  wgpu::StoreOp stencilStoreOp = wgpu::StoreOp::Undefined;
  uint32_t stencilClearValue = 0;
  CommandList commands;
  bool clearColor = true;
  bool clearDepth = true;
  bool hasDepth = true;
  bool hasStencil = false;
  bool depthReadOnly = false;
  bool hasDraws = false;
  bool discardable = false;
  bool captureDepthSnapshot = false;
  bool finalEfb = false;
  // [MP6] Its snapshot is read only by a frame effect (resolve_frame_effect):
  // in a hidden frame that is no reason to keep it.
  bool outputSnapshot = false;
  bool scenePass = true;
  bool sealed = false;
  bool hiddenDroppable = false; // [MP6] sealed in a hidden frame that may drop unread passes
  bool hiddenTail = false;      // [MP6] after a hidden frame's last read: dropped (drop_hidden_tail)
  // [MP6] aurora-patches/0020. msResolveCurrent: at the START of this pass the
  // MSAA resolve target already holds resolve(colorView) -- true only for the
  // continuation pass resolve_pass_into() creates, because the pass it just
  // sealed carries a resolveTarget and therefore always resolves.
  // skipRenderPass: this pass mutates nothing, so its BeginRenderPass/End pair
  // (and with it the store+reload of the sample-count-sized color+depth
  // attachment, plus a redundant full-attachment resolve) is pure cost; only
  // the trailing copy is encoded. See resolve_pass_into().
  bool msResolveCurrent = false;
  bool skipRenderPass = false;
  std::vector<tex_palette_conv::ConvRequest> paletteConvs;
  std::vector<tex_upscale::Request> textureUpscales;
  // [MP6] MP6_EFB_UNIFORM_DEPTH (see uniform_depth_mode): what is known of
  // the depth attachment. depthWritten: a command recorded here may write
  // depth. depthUniformAtStart: it starts (loaded) as depthUniformValue
  // everywhere. depthUniformClear: clearDepth was set from that knowledge
  // (the load became a clear), not by GX.
  bool depthWritten = false;
  // [MP6] A command recorded here may compare against depth: a GX draw with
  // depth compare on, or a runtime draw not registered depthFree.
  bool depthTested = false;
  bool drawDepthWritten = false;
  uint16_t customDraws = 0;
  bool depthUniformAtStart = false;
  bool depthUniformClear = false;
  float depthUniformValue = 0.f;
#ifndef AURORA_PLAYER_BUILD
  // [MP6] MP6_CLEAR_FOLD: a full-screen constant draw became this pass's clear colour.
  uint16_t clearFolds = 0;
  bool replayBoundary = false; // [MP6] begun by replay_copy_clear (statistics)
#endif

  // [MP6] The pass ends with its depth uniformly `value` (single value everywhere).
  bool depth_uniform_at_end(float& value) const {
    if (!hasDepth || depthReadOnly || depthWritten || depthLoadOp != wgpu::LoadOp::Undefined) return false;
    if (clearDepth) {
      value = clearDepthValue;
      return true;
    }
    if (depthUniformAtStart) {
      value = depthUniformValue;
      return true;
    }
    return false;
  }

  // Something reads this pass's output: a GX copy, snapshot, or direct export.
  bool has_consumer() const { return resolveTarget || snapshotColorDst || snapshotDepthDst || colorSnapshotExported; }
  // The pass mutates its attachments: draws or pending clears.
  bool has_content() const { return hasDraws || clearColor || clearDepth; }
};

struct TextureCopy {
  wgpu::TexelCopyTextureInfo src;
  wgpu::TexelCopyTextureInfo dst;
  wgpu::Extent3D size;
};

struct EncoderTask {
  wgpu::TextureView depth;
  wgpu::Extent3D targetSize{};
  uint32_t sampleCount = 1;
  bool interop = false;
  bool frameOutputOnly = false;
  bool skipWhenHidden = false; // [MP6] see EncoderTaskDescriptor
  bool skipped = false;        // [MP6] left out of a hidden frame (drop_hidden_tail)
  bool motionFinal = false;    // [MP6] no later pass of the frame writes the motion target
  EncoderTaskId type = InvalidEncoderTask;
  std::array<uint8_t, InlineDrawPayloadSize> payload{};
  uint32_t payloadSize = 0;
};

enum class FrameOpType : uint8_t {
  RenderPass,
  TextureCopy,
  EncoderTask,
};

struct FrameOp {
  FrameOpType type = FrameOpType::RenderPass;
  uint32_t index = 0;
  RenderPass* renderPass = nullptr;
  TextureCopy* textureCopy = nullptr;
  EncoderTask* encoderTask = nullptr;
  StagingHighWater highWater;
  std::vector<const TextureUpload*> textureUploads;
};

using RenderPassList = std::deque<RenderPass>;

struct FrameStream {
  ByteBuffer prefix;
#ifndef __EMSCRIPTEN__
  ByteBuffer tail;
#endif
};

static void copy_texture_rows(uint8_t* dst, const uint8_t* src, uint32_t rowBytes, uint32_t rows, uint32_t pitch) {
  if (rowBytes == pitch) {
    std::memcpy(dst, src, size_t{rowBytes} * rows);
    return;
  }
  for (uint32_t row = 0; row < rows; ++row) {
    std::memcpy(dst, src, rowBytes);
    src += rowBytes;
    dst += pitch;
  }
}

// A burst of small textures can exhaust staging in one pass. Pack the
// remaining uploads into disjoint rows of a mapped page. The commands
// keep the buffers alive through encoding, just like the frame prefix.
struct TextureUploadPage {
  static constexpr uint64_t PageSize = 256 * 1024;
  wgpu::Buffer buffer;
  uint8_t* data = nullptr;
  uint64_t used = 0;

  void seal() {
    if (!buffer) return;
    buffer.Unmap();
    *this = {};
  }

  TextureUpload stage(const uint8_t* src, uint32_t rowBytes, uint32_t rows, wgpu::TexelCopyTextureInfo tex,
                      wgpu::Extent3D size) {
    const uint32_t pitch = AURORA_ALIGN(rowBytes, 256);
    const uint64_t length = uint64_t{pitch} * rows;
    if (!buffer || length > PageSize - used) {
      seal();
      const wgpu::BufferDescriptor desc{
          .label = "Overflow Texture Upload Buffer",
          .usage = wgpu::BufferUsage::MapWrite | wgpu::BufferUsage::CopySrc,
          .size = std::max(length, PageSize),
          .mappedAtCreation = true,
      };
      buffer = g_device.CreateBuffer(&desc);
      data = static_cast<uint8_t*>(buffer.GetMappedRange(0, desc.size));
    }
    copy_texture_rows(data + used, src, rowBytes, rows, pitch);
    const wgpu::TexelCopyBufferLayout layout{.offset = used, .bytesPerRow = rowBytes, .rowsPerImage = rows};
    TextureUpload upload{layout, std::move(tex), size, buffer};
    used += length;
    if (used >= PageSize) seal(); // Full page, or a single larger upload.
    return upload;
  }
};

struct FramePacket {
  RenderPassList renderPasses;
  std::deque<TextureCopy> textureCopies;
  std::deque<EncoderTask> encoderTasks;
  std::vector<FrameOp> deferredOps;
  uint32_t nextOpIndex = 0;
  size_t capturedTextureUploads = 0;
  std::vector<CommandList> recycledCommands;
  std::deque<TextureUpload> textureUploads;
  FrameStream verts;
  FrameStream uniforms;
  FrameStream indices;
  FrameStream storage;
  ByteBuffer textureUpload;
  TextureUploadPage textureOverflow;
  std::vector<std::shared_ptr<const void>> retainedFrameResources;
  wgpu::CommandEncoder encoder;
  uint64_t frameId = 0;
#ifndef AURORA_PLAYER_BUILD
  WorkerFrameTiming workerTiming{};
#endif
  uint32_t frameIndex = 0;
  bool hidden = false; // [MP6] 0008: never presented, unread passes dropped
  bool held = false;   // [MP6] rendered in full, presented later (aurora_hold_next_frame)
  // [MP6] Hidden frame: passes sealed while this is set may be dropped. Off
  // once the frame copies or snapshots the EFB (see note_efb_read).
  bool dropUnread = false;
  // [MP6] A hidden frame whose passes are all encoded at its end, when every
  // read of the EFB is known: see drop_hidden_tail.
  bool deferHidden = false;
  // [MP6] Its last pass was left without its draws (skip_hidden_tail_decode):
  // nothing may read that pass any more.
  bool tailSkipped = false;
  bool efbRead = false;
  bool externalEfbRead = false;
  bool hasNativeFrameEffect = false;
  bool finalEfbSealed = false;
  bool unobservedEfbColor = false;
  FrameOutput output;
  bool workerOutputRejected = false;
  // [MP6] Temporal upscalers: EFB passes also write motion vectors here.
  // The first EFB pass encoded clears it (render worker).
  wgpu::TextureView motionView;
  wgpu::Texture motionTexture;
  bool motionTemporal = false; // a temporal upscaler reads the motion after the last pass
  // [MP6] Ray-traced lighting: single-sample EFB passes also write the unlit
  // receiver color here. The first one encoded clears it (render worker).
  wgpu::TextureView materialView;
  wgpu::Texture materialTexture;
  wgpu::Texture materialSnapshot;
  bool materialCleared = false;
  wgpu::TextureView efbView;
  Vec2<float> jitter{};
  bool motionCleared = false;
  // [MP6] The EFB passes from this index on write no motion: nothing reads it
  // after the camera effect that ended it (ResolveDesc::lastMotionRead).
  uint32_t motionEndPass = UINT32_MAX;
  size_t stagingBuffer = 0;
  StagingHighWater copied;
  AuroraStats stats{};
};

static std::array<FramePacket, FrameSlotCount> g_framePackets;
static FramePacket* g_recordingFrame = nullptr;
static size_t g_recordingFrameSlot = 0;
static thread_local uint64_t g_workerFrameSeq = 0;
static thread_local bool g_effectOutputUnobserved = false;
#ifndef AURORA_PLAYER_BUILD
static thread_local WorkerFrameTiming g_workerFrameTiming{};
#endif
static thread_local FramePacket* g_encodingFrame = nullptr;
static thread_local FrameOutput g_workerFrameOutput;
static FrameOutputRecovery g_frameOutputRecovery;
uint64_t worker_frame_seq() noexcept { return g_workerFrameSeq; }
#ifndef AURORA_PLAYER_BUILD
WorkerFrameTiming worker_frame_timing() noexcept { return g_workerFrameTiming; }
#endif
FrameOutput worker_frame_output() noexcept { return g_workerFrameOutput; }
uint64_t request_frame_output_recovery() noexcept { return g_frameOutputRecovery.request(); }
uint64_t frame_output_recovery_pending() noexcept { return g_frameOutputRecovery.pending(); }
bool frame_output_allows_present(const FrameOutput& output) noexcept {
  return g_frameOutputRecovery.allows_present(output);
}
void frame_output_presented(const FrameOutput& output) noexcept { g_frameOutputRecovery.presented(output); }
static uint64_t g_nextFrameId = 1;
static std::atomic<uint64_t> g_retiredFrameId{0};
static render_worker::FrameSlotPool g_frameSlots{FrameSlotCount};
// [MP6] Frame slots in use at once, of FrameSlotCount (set_frames_ahead).
static std::atomic<size_t> g_framesAhead{2};
static bool frame_slot_allowed() {
  return FrameSlotCount - g_frameSlots.free_count() < g_framesAhead.load(std::memory_order_relaxed);
}
static std::optional<size_t> try_acquire_frame_slot() {
  if (!frame_slot_allowed()) return std::nullopt;
  return g_frameSlots.try_acquire();
}
static render_worker::FrameSlotPool g_stagingSlots{StagingBufferCount};
static std::optional<size_t> g_reservedFrameSlot;
static std::optional<size_t> g_reservedStagingSlot;
static bool g_reservedTryQueue;
static u32 g_currentRenderPass = UINT32_MAX;
static bool g_hideNextFrame = false;
static bool g_holdNextFrame = false;
// [MP6] The last hidden frame copied or snapshotted the EFB mid-frame.
static bool g_hiddenEfbRead = false;
static bool g_inOffscreen = false;
static std::optional<RenderPass> g_suspendedEfbPass;
static Viewport g_suspendedEfbViewport;
static ClipRect g_suspendedEfbScissor;
static webgpu::TextureWithSampler g_offscreenColor;
static webgpu::TextureWithSampler g_offscreenDepth;
// Public snapshot passes and reusable GX shadows have different lifetimes.
// Never let full-screen AO evict the shadow target (or allocate unused color).
static webgpu::TextureWithSampler g_snapshotPassDepth;
static Viewport g_cachedViewport;
static ClipRect g_cachedScissor;

using PresentClock = std::chrono::steady_clock;
#ifndef AURORA_PLAYER_BUILD
static constexpr auto PresentFpsWindow = std::chrono::seconds{1};
static std::mutex g_presentStatsMutex;
static std::deque<PresentClock::time_point> g_presentTimes;
#endif
static std::atomic_bool g_processEventsQueued = false;
static std::atomic_int64_t g_lastPresentNs = 0;
static std::atomic_int64_t g_presentPeriodNs = 0;
static std::atomic_int64_t g_cpuFrameTimeNs = 0;
static PresentClock::time_point g_cpuFrameStart;
static constexpr auto FrameStartSafetyMargin = std::chrono::milliseconds{2};
static constexpr auto MaxPacingSample = std::chrono::milliseconds{250};
static constexpr uint32_t PacingEmaWeight = 8;

static int64_t timestamp_ns(PresentClock::time_point time) {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(time.time_since_epoch()).count();
}

static int64_t duration_ns(PresentClock::duration duration) {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(duration).count();
}

static void update_ema(std::atomic_int64_t& value, int64_t sample) {
  if (sample <= 0 || sample > duration_ns(MaxPacingSample)) {
    return;
  }

  int64_t current = value.load(std::memory_order_acquire);
  while (true) {
    const int64_t next = current == 0 ? sample : current + (sample - current) / static_cast<int64_t>(PacingEmaWeight);
    if (value.compare_exchange_weak(current, next, std::memory_order_acq_rel, std::memory_order_acquire)) {
      return;
    }
  }
}

#ifndef AURORA_PLAYER_BUILD
static void prune_present_times(PresentClock::time_point now) {
  while (!g_presentTimes.empty() && g_presentTimes.front() + PresentFpsWindow < now) {
    g_presentTimes.pop_front();
  }
}
#endif

static void process_events() {
  ZoneScopedN("ProcessEvents");
  if (g_instance) {
    g_instance.ProcessEvents();
  }
}

static void enqueue_process_events() {
  if (render_worker::is_worker_thread()) {
    process_events();
    return;
  }

  bool expected = false;
  if (!g_processEventsQueued.compare_exchange_strong(expected, true, std::memory_order_acq_rel,
                                                     std::memory_order_acquire)) {
    return;
  }

  render_worker::enqueue_work([] {
    process_events();
    g_processEventsQueued.store(false, std::memory_order_release);
  });
}

static void wait_for_gpu_progress(uint64_t observed, std::chrono::nanoseconds sleepDuration) {
  if (render_worker::is_idle()) {
    enqueue_process_events();
  }
  render_worker::wait_for_progress(observed, sleepDuration);
}

static void pace_frame_start() {
  ZoneScopedN("Frame start pacing");
#ifdef __EMSCRIPTEN__
  return; // the browser's animation frame is the pacing clock (aurora.cpp)
#endif
  if (g_frameSlots.free_count() == FrameSlotCount) {
    return;
  }

  const int64_t lastPresentNs = g_lastPresentNs.load(std::memory_order_acquire);
  const int64_t presentPeriodNs = g_presentPeriodNs.load(std::memory_order_acquire);
  const int64_t cpuFrameTimeNs = g_cpuFrameTimeNs.load(std::memory_order_acquire);
  if (lastPresentNs == 0 || presentPeriodNs == 0 || cpuFrameTimeNs == 0) {
    return;
  }

  const int64_t safetyMarginNs = duration_ns(FrameStartSafetyMargin);
  const int64_t targetStartNs = lastPresentNs + presentPeriodNs - cpuFrameTimeNs - safetyMarginNs;
  int64_t nowNs = timestamp_ns(PresentClock::now());
  if (targetStartNs <= nowNs) {
    return;
  }

  const double initialWaitMs = static_cast<double>(targetStartNs - nowNs) / 1'000'000.0;
  TracyPlot("aurora: frameStartPaceWaitMs", initialWaitMs);
  while (nowNs < targetStartNs) {
    const int64_t remainingNs = targetStartNs - nowNs;
    const auto sleepDuration =
        remainingNs > 1'000'000 ? std::chrono::milliseconds{1} : std::chrono::nanoseconds{remainingNs};
    wait_for_gpu_progress(render_worker::progress_version(), sleepDuration);
    nowNs = timestamp_ns(PresentClock::now());
  }
}

#ifdef __EMSCRIPTEN__
// Web: emdawnwebgpu emulates a mapped range with a wasm-heap copy that Unmap
// writes back in full -- 62 MB per frame for this staging layout, measured as
// almost all of the frame's CPU time (and re-mapping cost as much again).
// Instead the staging buffers stay unmapped, each frame is recorded into host
// buffers (g_webRegions), and end_frame uploads only the bytes the frame used
// with Queue::WriteBuffer.
#endif

static void map_staging_buffer(size_t slot, bool releaseSlotOnCompletion = false) {
  auto expected = BufferMapState::Unmapped;
  if (!s_mappingStates[slot].compare_exchange_strong(expected, BufferMapState::Mapping, std::memory_order_acq_rel,
                                                     std::memory_order_acquire)) {
    return;
  }
#ifdef __EMSCRIPTEN__
  s_mappingStates[slot].store(BufferMapState::Mapped, std::memory_order_release);
  if (releaseSlotOnCompletion) {
    g_stagingSlots.release(slot);
  }
  render_worker::notify_progress();
  return;
#endif

  g_stagingBuffers[slot].MapAsync(
      wgpu::MapMode::Write, 0, StagingBufferSize, wgpu::CallbackMode::AllowSpontaneous,
      [slot, releaseSlotOnCompletion](wgpu::MapAsyncStatus status, wgpu::StringView message) {
        if (status == wgpu::MapAsyncStatus::CallbackCancelled || status == wgpu::MapAsyncStatus::Aborted) {
          Log.warn("Buffer mapping {}: {}", magic_enum::enum_name(status), message);
          s_mappingStates[slot].store(BufferMapState::Unmapped, std::memory_order_release);
          if (releaseSlotOnCompletion) {
            g_stagingSlots.release(slot);
          }
          render_worker::notify_progress();
          return;
        }
        ASSERT(status == wgpu::MapAsyncStatus::Success, "Buffer mapping failed: {} {}", magic_enum::enum_name(status),
               message);
        s_mappingStates[slot].store(BufferMapState::Mapped, std::memory_order_release);
        if (releaseSlotOnCompletion) {
          g_stagingSlots.release(slot);
        }
        render_worker::notify_progress();
      });
}

static void set_efb_targets(RenderPass& pass) {
  pass.colorView = webgpu::g_frameBuffer.view;
  pass.resolveView = webgpu::g_graphicsConfig.msaaSamples > 1 ? webgpu::g_frameBufferResolved.view : nullptr;
  pass.depthStencilView = webgpu::g_depthBuffer.view;
  pass.copySourceTexture =
      webgpu::g_graphicsConfig.msaaSamples > 1 ? webgpu::g_frameBufferResolved.texture : webgpu::g_frameBuffer.texture;
  pass.copySourceView =
      webgpu::g_graphicsConfig.msaaSamples > 1 ? webgpu::g_frameBufferResolved.view : webgpu::g_frameBuffer.view;
  pass.copySourceDepthView = webgpu::g_depthBuffer.view;
  pass.targetSize = webgpu::g_frameBuffer.size;
  pass.msaaSamples = webgpu::g_graphicsConfig.msaaSamples;
  pass.hasDepth = true;
  pass.hasStencil = false;
}

struct OffscreenCacheKey {
  uint32_t width;
  uint32_t height;

  bool operator==(const OffscreenCacheKey& rhs) const { return width == rhs.width && height == rhs.height; }
  template <typename H>
  friend H AbslHashValue(H h, const OffscreenCacheKey& key) {
    return H::combine(std::move(h), key.width, key.height);
  }
};
struct OffscreenCacheEntry {
  webgpu::TextureWithSampler color;
  webgpu::TextureWithSampler depth;
  webgpu::TextureWithSampler mask;
  // [MP6] LRU stamp for the bounded eviction in get_offscreen_textures().
  uint64_t lastUse = 0;
};
static absl::flat_hash_map<OffscreenCacheKey, OffscreenCacheEntry> g_offscreenCache;
// [MP6] Bound g_offscreenCache. It is keyed by (width,height) and was only
// ever cleared on surface resize (clear_caches) or shutdown, so any workload
// that renders offscreen passes at several distinct sizes over a run --
// notably cycling the Mods-page Shadow Quality, whose offscreen shadow pass
// resolves at (size*scale*2)^2 -- accreted a full-resolution color + depth
// target pair per distinct size for the entire process lifetime (hundreds of
// MiB of GPU memory, a device-loss risk). Retain two sizes: split-camera games
// such as M632 render 240- and 192-base maps in the SAME frame. A one-entry
// cache recreated both large targets every tick, retaining queued references
// while allocating replacements and eventually exhausting VRAM. This bounded
// two-size working set avoids that churn; LRU still retires older sizes, and
// shadow teardown explicitly clears both when quality or overlay changes.
static constexpr size_t MP6_OFFSCREEN_CACHE_MAX = 2;
static uint64_t g_offscreenClock = 0;

// resolve_pass views are valid for one frame. Only one frame records at a
// time, and its passes hold their own handles. The producer never writes
// these textures from the CPU. Like the EFB itself, their copies and draws
// run in frame order on the GPU queue, even when several frames are in flight.
// Keep distinct entries within a frame, then reuse them on the next frame.
struct PassSnapshotEntry {
  webgpu::TextureWithSampler color;
  webgpu::TextureWithSampler depth; // R32Float raw depth
  uint64_t colorFrame = 0, depthFrame = 0;

  // A split view can leave several full-size snapshots behind when it
  // closes. Color and depth at the same ordinal have independent lifetimes.
  void release_idle(uint64_t frame) {
    constexpr uint64_t keepFrames = 240;
    if (color.texture && frame - colorFrame >= keepFrames) {
      retire_texture(std::move(color.texture));
      color = {};
    }
    if (depth.texture && frame - depthFrame >= keepFrames) {
      retire_texture(std::move(depth.texture));
      depth = {};
    }
  }
};
struct PassSnapshotPool {
  std::vector<PassSnapshotEntry> entries;
  size_t used = 0;
  size_t consumed = 0;
};
static PassSnapshotPool g_passSnapshots;
// The seed reads its private R32 view in the very next pass, with no later
// consumers. Queue order permits one backing texture for all cameras/frames.
static PassSnapshotEntry g_coverageSeed;

static PassSnapshotEntry& acquire_pass_snapshot(uint32_t width, uint32_t height, bool wantColor, bool wantDepth,
                                               bool coverageSeed = false) {
  auto& pool = g_passSnapshots;
  if (!coverageSeed && pool.used == pool.entries.size()) {
    pool.entries.emplace_back();
  }
  auto& entry = coverageSeed ? g_coverageSeed : pool.entries[pool.used++];
  const wgpu::Extent3D size{width, height, 1};
  if (wantColor) entry.colorFrame = g_recordingFrame->frameId;
  if (wantDepth) entry.depthFrame = g_recordingFrame->frameId;
  if (wantColor && (!entry.color.texture || entry.color.size.width != width || entry.color.size.height != height ||
                    entry.color.format != webgpu::g_graphicsConfig.surfaceConfiguration.format)) {
    const auto format = webgpu::g_graphicsConfig.surfaceConfiguration.format;
    const wgpu::TextureDescriptor desc{
        .label = "Pass Snapshot Color",
        .usage = wgpu::TextureUsage::CopyDst | wgpu::TextureUsage::CopySrc |
                 wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::RenderAttachment,
        .dimension = wgpu::TextureDimension::e2D,
        .size = size,
        .format = format,
        .mipLevelCount = 1,
        .sampleCount = 1,
    };
    auto texture = g_device.CreateTexture(&desc);
    auto view = texture.CreateView();
    entry.color = webgpu::TextureWithSampler{
        .texture = std::move(texture),
        .view = std::move(view),
        .size = size,
        .format = format,
    };
  }
  if (wantDepth && (!entry.depth.texture || entry.depth.size.width != width || entry.depth.size.height != height)) {
    const wgpu::TextureDescriptor desc{
        .label = "Pass Snapshot Depth",
        .usage = wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::TextureBinding,
        .dimension = wgpu::TextureDimension::e2D,
        .size = size,
        .format = wgpu::TextureFormat::R32Float,
        .mipLevelCount = 1,
        .sampleCount = 1,
    };
    auto texture = g_device.CreateTexture(&desc);
    auto view = texture.CreateView();
    entry.depth = webgpu::TextureWithSampler{
        .texture = std::move(texture),
        .view = std::move(view),
        .size = size,
        .format = wgpu::TextureFormat::R32Float,
    };
  }
  return entry;
}

static FramePacket& current_frame_packet() {
  CHECK(g_recordingFrame != nullptr, "No active frame packet");
  return *g_recordingFrame;
}

static RenderPassList& current_render_passes() { return current_frame_packet().renderPasses; }

// [MP6] Retained replay (compat/aurora/windows/0006). One recorded GX region
// of a replay frame: the commands it pushed, the copy-clear pass boundaries it
// opened, and the vertex/index/storage/uniform bytes it appended. A later
// replay of the same stream re-emits all of it instead of re-decoding the FIFO.
// A recording is refused when the region did anything beyond plain EFB
// drawing: offscreen passes, copies, uploads, palette conversions, encoder
// tasks, custom draws or retained frame resources.
namespace {
struct RetainedOp {
  bool copyClear = false;
  bool foldClear = false; // [MP6] fold_into_pass_clear: clearColorValue, clearColor/clearAlpha the channels

  uint32_t pass = 0;
  uint32_t index = 0;
  CommandType type = CommandType::SetViewport;
  Command::Data data{};
  bool clearColor = false, clearAlpha = false, clearDepth = false;
  Vec4<float> clearColorValue{};
  float clearDepthValue = 0.f;
};
struct RetainedRegion {
  bool valid = false;
  uint32_t startPass = 0;
  size_t startPassCount = 0;
  size_t startCommandCount = 0;
  wgpu::Extent3D targetSize{};
  uint32_t msaaSamples = 0;
  bool materialPass = false; // [MP6] recorded with the material target in the pass
  bool motion = false;       // [MP6] recorded with motion vectors (their blocks are paired again on reuse)
  bool motionPass = false;   // [MP6] recorded with the motion target in the pass
  // [MP6] The vertex arrays the region uploaded: where each came from and
  // where it landed. Reuse reads them again, because frame interpolation
  // blends skinned and morphed arrays in place for every replay.
  struct Array {
    const uint8_t* data;
    uint32_t size;
    uint32_t offset;
    // Its bytes have differed from the recording's at some reuse since: the
    // boxes of draws that read positions from it may be stale.
    bool changed = false;
  };
  std::vector<Array> arrays;
  Viewport startViewport{}, endViewport{};
  ClipRect startScissor{}, endScissor{};
  StagingHighWater start{}, end{};
  size_t textureCopies = 0, encoderTasks = 0, paletteConvs = 0;
#ifndef AURORA_PLAYER_BUILD
  uint32_t drawCalls = 0, mergedDrawCalls = 0;
#else
  uint32_t drawCalls = 0;
#endif
  std::vector<RetainedOp> ops;
  std::vector<BindGroupRef> bindGroups;
  std::vector<uint8_t> verts, uniforms, indices, storage;
};
// [MP6] One recorded region per slot (aurora_gx_replay_segment).
constexpr size_t RetainedSlots = 16;
RetainedRegion g_retainedSlots[RetainedSlots];
RetainedRegion* g_retainedCur = &g_retainedSlots[0];
// While recording, the frame's byte buffers are swapped for these host-memory
// buffers: the staging buffer is write-combined mapped memory, and reading the
// recorded region back out of it costs far more than the decode it replaces.
std::array<ByteBuffer, 4> g_retainHost;
bool g_retainRecording = false;
bool g_retainTainted = false;
// [MP6] Set by aurora_gx_replay_stream_hooked while its region records: the
// hooks' custom draws (inline payloads only) are re-emitted in order on reuse.
bool g_retainAllowCustom = false;
int g_retainSuppress = 0;

void retained_note_command(CommandType type, uint32_t pass, size_t index) {
  if (!g_retainRecording || g_retainSuppress != 0) return;
  if (type == CommandType::CustomDraw && !g_retainAllowCustom) {
    g_retainTainted = true;
    return;
  }
  RetainedOp op;
  op.pass = pass;
  op.index = static_cast<uint32_t>(index);
  op.type = type;
  (*g_retainedCur).ops.push_back(op);
}
} // namespace
bool retained_motion_blocked() noexcept;
static bool retained_refuse(int why) noexcept;

static size_t frame_stream_size(const FrameStream& stream) noexcept {
#ifdef __EMSCRIPTEN__
  return stream.prefix.size();
#else
  // Retained recording's host scratch starts at the complete logical size.
  return stream.prefix.size() + (g_retainRecording ? 0 : stream.tail.size());
#endif
}

struct StreamReservation {
  Range range;
  uint8_t* data;
};

static ByteBuffer& frame_stream_target(FrameStream& stream, size_t aligned, size_t length, size_t nativeCapacity) {
  if (aligned > UINT32_MAX || length > UINT32_MAX - aligned) {
    Log.fatal("Frame staging stream exceeds the 32-bit draw range");
  }
#ifndef __EMSCRIPTEN__
  // A uniform writer may reserve more than it publishes. Keep all later
  // writes in the tail even if a smaller one would still fit in the prefix.
  if (!g_retainRecording && (!stream.tail.empty() || aligned + length > nativeCapacity)) {
    return stream.tail;
  }
#else
  (void)nativeCapacity;
#endif
  return stream.prefix;
}

static StreamReservation reserve_frame_stream(FrameStream& stream, size_t length, size_t alignment,
                                              size_t nativeCapacity) {
  const size_t begin = frame_stream_size(stream);
  const size_t aligned = alignment != 0 ? AURORA_ALIGN(begin, alignment) : begin;
  auto& target = frame_stream_target(stream, aligned, length, nativeCapacity);
  if (aligned > begin) target.append_zeroes(aligned - begin);
  return {{static_cast<uint32_t>(aligned), static_cast<uint32_t>(length)}, target.append_uninitialized(length)};
}

static Range append_frame_stream(FrameStream& stream, const uint8_t* data, size_t length, size_t alignment,
                                 size_t nativeCapacity) {
  const auto reservation = reserve_frame_stream(stream, length, alignment, nativeCapacity);
  if (length != 0) std::memcpy(reservation.data, data, length);
  return reservation.range;
}

static StagingHighWater current_high_water(const FramePacket& frame) noexcept {
  const auto indices = frame_stream_size(frame.indices);
  if (indices > UINT32_MAX) {
    Log.fatal("Frame index data exceeds the 32-bit draw range");
  }
  const auto storage = frame_stream_size(frame.storage);
  if (storage > UINT32_MAX) {
    Log.fatal("Frame storage data exceeds the 32-bit draw range");
  }
  return {
      .verts = static_cast<uint32_t>(frame_stream_size(frame.verts)),
      .uniforms = static_cast<uint32_t>(frame_stream_size(frame.uniforms)),
      .indices = static_cast<uint32_t>(indices),
      .storage = static_cast<uint32_t>(storage),
      .textureUpload = static_cast<uint32_t>(frame.textureUpload.size()),
      .textureUploadCount = frame.textureUploads.size(),
  };
}

static FrameOp capture_frame_op(FramePacket& frame, FrameOpType type, uint32_t index) {
  FrameOp op{
      .type = type,
      .index = index,
      .renderPass =
          type == FrameOpType::RenderPass && index < frame.renderPasses.size() ? &frame.renderPasses[index] : nullptr,
      .textureCopy = type == FrameOpType::TextureCopy && index < frame.textureCopies.size()
                         ? &frame.textureCopies[index]
                         : nullptr,
      .encoderTask =
          type == FrameOpType::EncoderTask && index < frame.encoderTasks.size() ? &frame.encoderTasks[index] : nullptr,
      .highWater = current_high_water(frame),
  };
  // Operations are encoded in order: snapshot only newly published uploads.
  // Recopying the complete prefix into every closure was quadratic at load.
  op.textureUploads.reserve(op.highWater.textureUploadCount - frame.capturedTextureUploads);
  for (size_t i = frame.capturedTextureUploads; i < op.highWater.textureUploadCount; ++i) {
    op.textureUploads.push_back(&frame.textureUploads[i]);
  }
  frame.capturedTextureUploads = op.highWater.textureUploadCount;
  return op;
}

// Enclose each shader dot product, with room for float rounding and
// contraction. The input position has an implicit homogeneous 1.
template <typename Box>
static std::pair<double, double> coordinate_range(const float* row, const Box& bounds) noexcept {
  double lo = row[3], hi = lo, magnitude = std::abs(lo);
  for (unsigned col = 0; col < 3; ++col) {
    const double a = double(row[col]) * bounds.min[col];
    const double b = double(row[col]) * bounds.max[col];
    lo += std::min(a, b);
    hi += std::max(a, b);
    magnitude += std::max(std::abs(a), std::abs(b));
  }
  const double error = magnitude * 2e-6;
  return {lo - error, hi + error};
}

struct ViewBounds {
  std::array<double, 4> min{0., 0., 0., 1.}, max{0., 0., 0., 1.};
};

static ViewBounds view_bounds(const gx::CertifiedPositionBounds& bounds,
                              const std::array<float, 28>& matrices) noexcept {
  ViewBounds view;
  for (unsigned row = 0; row < 3; ++row) {
    const auto range = coordinate_range(matrices.data() + 16 + row * 4, bounds);
    view.min[row] = range.first;
    view.max[row] = range.second;
  }
  return view;
}

// Bound the projection in normalized viewport coordinates. Leave the
// original clip intact if the box meets the eye plane or cannot be proven.
struct ProjectedBounds {
  double left, top, right, bottom;
};

static bool project_position_bounds(ProjectedBounds& out, const gx::CertifiedPositionBounds& bounds,
                                    const std::array<float, 28>& matrices) noexcept {
  if (!bounds.count) return false;
  const auto view = view_bounds(bounds, matrices);
  const auto [wMin, wMax] = coordinate_range(matrices.data() + 12, view);
  if (!(wMin > 1e-6 && wMax < 1e30)) return false;
  const auto [xMin, xMax] = coordinate_range(matrices.data(), view);
  const auto [yMin, yMax] = coordinate_range(matrices.data() + 4, view);
  if (!(xMin >= -1e30 && xMax <= 1e30 && yMin >= -1e30 && yMax <= 1e30)) return false;
  const auto lower = [&](double value) {
    return std::clamp(value / (value < 0. ? wMin : wMax), -1., 1.);
  };
  // Y points down in the viewport.
  out = {lower(xMin), lower(-yMax), -lower(-xMax), -lower(yMin)};
  return true;
}

static void clip_coverage_to_box(ClipRect& rect, const Viewport& viewport,
                                 const gx::CertifiedPositionBounds& bounds,
                                 const std::array<float, 28>& matrices) noexcept {
  ProjectedBounds ndc;
  if (!(viewport.width > 0.f && viewport.height > 0.f &&
        std::isfinite(viewport.width) && std::isfinite(viewport.height) &&
        std::isfinite(viewport.left) && std::isfinite(viewport.top)) ||
      !project_position_bounds(ndc, bounds, matrices)) return;

  // The seed is read at the raster pixel, without filtering. Allow for
  // viewport rounding and raster edge expansion before intersecting the
  // original scissor. Retain fractional viewport offsets until rounding.
  const auto trim = [](int32_t& start, int32_t& size, double origin, double span, double lo, double hi) {
    const double limit = double(start) + size;
    const double low = std::floor(origin + (1. + lo) * (span * .5)) - 3.;
    const double high = std::ceil(origin + (1. + hi) * (span * .5)) + 3.;
    start = int32_t(std::clamp(low, double(start), limit));
    size = int32_t(std::clamp(high, double(start), limit)) - start;
  };
  trim(rect.x, rect.width, viewport.left, viewport.width, ndc.left, ndc.right);
  trim(rect.y, rect.height, viewport.top, viewport.height, ndc.top, ndc.bottom);
}

// Project a caster into a full, square shadow viewport.
static bool include_shadow_caster(ClipRect& area, const gx::CertifiedPositionBounds& bounds,
                                  const std::array<float, 28>& matrices, int side, int border) noexcept {
  ProjectedBounds ndc;
  if (!project_position_bounds(ndc, bounds, matrices)) return false;
  const auto lower = [&](double edge) {
    return std::max(0, int((1. + edge) * (side * .5)) - border);
  };
  int left = lower(ndc.left), top = lower(ndc.top);
  int right = side - lower(-ndc.right), bottom = side - lower(-ndc.bottom);
  if (area.width) {
    left = std::min(left, area.x);
    top = std::min(top, area.y);
    right = std::max(right, area.x + area.width);
    bottom = std::max(bottom, area.y + area.height);
  }
  area = {left, top, right - left, bottom - top};
  return true;
}

// GX uses separate model-view and projection dot products. Reject in
// homogeneous coordinates without dividing by W.
static bool outside_certified_clip(const gx::CertifiedPositionBounds& bounds,
                                   const std::array<float, 28>& uniformMatrices,
                                   const std::array<double, 4>& edges, gx::RejectPlanes& planes) noexcept {
  planes.count = 0;
  const auto [low, high] = view_bounds(bounds, uniformMatrices);

  // A failed or ambiguous W test keeps the original primitive. The XY
  // half-spaces work with either reversed or normal depth.
  const auto minimum = [&](unsigned row, double threshold, double direction) {
    const float* clip = uniformMatrices.data() + row * 4;
    const float* w = uniformMatrices.data() + 12;
    double total = 0., magnitude = 0.;
    for (unsigned col = 0; col < 4; ++col) {
      const double x = clip[col], y = threshold * w[col];
      const double coefficient = direction * (x - y);
      total += std::min(coefficient * low[col], coefficient * high[col]);
      magnitude += (std::abs(x) + std::abs(y)) * std::max(std::abs(low[col]), std::abs(high[col]));
    }
    return total > 2e-6 * magnitude;
  };
  // [MP6] Wholly behind the eye (w < 0 everywhere): nothing of it survives
  // clipping. In front of it, the box is outside when it is past one of the
  // four sides. Depth is left alone: the row the shader's depth comes from
  // is not a plain 0..w range here (testing it rejected visible draws).
  // The same half-space as minimum(row, threshold, direction), carried back
  // through the model matrix: a plane in the box's own space.
  const auto plane = [&](unsigned row, double threshold, double direction) {
    const float* clip = uniformMatrices.data() + row * 4;
    const float* w = uniformMatrices.data() + 12;
    std::array<double, 4> view;
    for (unsigned col = 0; col < 4; ++col) view[col] = direction * (double(clip[col]) - threshold * w[col]);
    std::array<double, 4> out{0., 0., 0., view[3]};
    for (unsigned r = 0; r < 3; ++r) {
      const float* model = uniformMatrices.data() + 16 + r * 4;
      for (unsigned j = 0; j < 4; ++j) out[j] += view[r] * model[j];
    }
    return out;
  };
  if (minimum(3, 0., -1.)) {
    planes.plane[0] = plane(3, 0., -1.);
    planes.count = 1;
    return true;
  }
  if (!minimum(3, 0., 1.)) return false;
  const struct {
    unsigned row;
    double threshold, direction;
  } sides[] = {{0, edges[0], -1.}, {0, edges[1], 1.}, {1, edges[2], -1.}, {1, edges[3], 1.}};
  for (const auto& side : sides) {
    if (minimum(side.row, side.threshold, side.direction)) {
      planes.plane[0] = plane(3, 0., 1.);
      planes.plane[1] = plane(side.row, side.threshold, side.direction);
      planes.count = 2;
      return true;
    }
  }
  return false;
}

bool gx_box_beyond_planes(const gx::CertifiedPositionBounds& bounds, const gx::RejectPlanes& planes) noexcept {
  if (!bounds.count || planes.count == 0) return false;
  for (uint32_t i = 0; i < planes.count; ++i) {
    const auto& p = planes.plane[i];
    double total = p[3], magnitude = std::abs(p[3]);
    for (unsigned axis = 0; axis < 3; ++axis) {
      const double a = p[axis] * bounds.min[axis], b = p[axis] * bounds.max[axis];
      total += std::min(a, b);
      magnitude += std::max(std::abs(a), std::abs(b));
    }
    // Wider than the two-step test's allowance: the plane was folded through
    // the model matrix in one go.
    if (!(total > 1e-5 * magnitude)) return false;
  }
  return true;
}

bool gx_position_cull_enabled() noexcept {
  static const auto enabled = [] {
    const char* value = std::getenv("MP6_GX_POSITION_CULL");
    return !value || std::strcmp(value, "0") != 0;
  }();
  return enabled;
}

bool gx_certified_frustum_reject(const gx::CertifiedPositionBounds& bounds,
                                 const std::array<float, 28>& matrices, const Viewport& viewport,
                                 const ClipRect& scissor, gx::RejectPlanes* planesOut) noexcept {
  if (planesOut != nullptr) planesOut->count = 0;
  if (!bounds.count || !(viewport.width > 0.f && viewport.height > 0.f)) return false;
  // A tile often submits several material runs with the same rigid pose.
  struct LastTest {
    gx::CertifiedPositionBounds bounds;
    std::array<float, 28> matrices{};
    Viewport viewport{};
    ClipRect scissor{};
    bool outside = false;
    gx::RejectPlanes planes{};
  };
  static LastTest last;
  if (last.bounds == bounds && last.viewport == viewport && last.scissor == scissor &&
      std::memcmp(last.matrices.data(), matrices.data(), sizeof(matrices)) == 0) {
    if (planesOut != nullptr) *planesOut = last.planes;
    return last.outside;
  }
  for (float f : matrices) if (!std::isfinite(f)) return false;
  // [MP6] The part of the viewport the scissor leaves, in clip coordinates
  // (x right, y up), four pixels wider on every side. A split-screen camera
  // clips to its part of the picture with the scissor: what lies outside it
  // is as invisible as what lies outside the viewport.
  const double marginX = 4. / viewport.width, marginY = 4. / viewport.height;
  double left = -1., right = 1., bottom = -1., top = 1.;
  if (scissor.width > 0 && scissor.height > 0) {
    left = std::max(left, (double(scissor.x) - viewport.left) / viewport.width * 2. - 1.);
    right = std::min(right, (double(scissor.x) + scissor.width - viewport.left) / viewport.width * 2. - 1.);
    top = std::min(top, 1. - (double(scissor.y) - viewport.top) / viewport.height * 2.);
    bottom = std::max(bottom, 1. - (double(scissor.y) + scissor.height - viewport.top) / viewport.height * 2.);
  }
  gx::RejectPlanes planes{};
  const bool outside = left >= right || bottom >= top ||
                       outside_certified_clip(bounds, matrices,
                                              {left - 2. * marginX, right + 2. * marginX, bottom - 2. * marginY,
                                               top + 2. * marginY},
                                              planes);
  last = {bounds, matrices, viewport, scissor, outside, planes};
  if (planesOut != nullptr) *planesOut = planes;
  return last.outside;
}

static void seal_pass(FramePacket& frame, uint32_t passIndex) {
  if (passIndex >= frame.renderPasses.size()) {
    return;
  }
  auto& pass = frame.renderPasses[passIndex];
  if (pass.sealed) {
    return;
  }
  pass.sealed = true;
  pass.hiddenDroppable = frame.dropUnread;
}

// [MP6] An EFB pass's draws reach every later EFB pass of the frame, because
// each continuation loads the one before it. A hidden frame that copies or
// snapshots the EFB therefore needs all its earlier passes, not only the one
// carrying the copy: dropping them filled Odd Card Out's card texture (copied
// mid-frame, then shown by the interpolated frames) with an older picture.
// Passes are encoded as they seal, before a later copy is known, so a hidden
// frame drops nothing when the previous hidden frame read the EFB, and stops
// dropping from its own first read on.
// [MP6] The draws recorded before the frame's last EFB read (see
// tick_frame_read_milli): a hidden frame renders those whatever happens.
static uint32_t g_drawsAtLastRead = 0;
// [MP6] Of the last hidden or held frame's draws, the share recorded before its
// last EFB read, in thousandths (aurora_tick_frame_read_milli).
static std::atomic<uint32_t> g_tickFrameReadMilli{0};

static void note_efb_read() {
  if (g_recordingFrame == nullptr || g_inOffscreen) {
    return;
  }
  g_recordingFrame->efbRead = true;
  g_recordingFrame->dropUnread = false;
  g_drawsAtLastRead = g_drawCallCount;
}

uint32_t tick_frame_read_milli() noexcept { return g_tickFrameReadMilli.load(std::memory_order_relaxed); }

static void encode_op(wgpu::CommandEncoder& cmd, FramePacket& frame, const FrameOp& op);
static void render(wgpu::CommandEncoder& cmd, FramePacket& frame, RenderPass& passInfo, uint32_t passIndex);
static void render_pass(const wgpu::RenderPassEncoder& pass, FramePacket& frame, const RenderPass& passInfo);
// [MP6] Render worker: the pass being encoded also writes motion vectors.
static bool g_encodingMotionPass = false;
// [MP6] Render worker: the pass being encoded also has the material target.
static bool g_encodingMaterialPass = false;
// [MP6] Game thread: the material target and the copy the lighting pass reads.
static bool g_materialTargetWanted = false;
static struct {
  wgpu::Texture texture;
  wgpu::TextureView view;
  wgpu::Texture snapshot;
  wgpu::TextureView snapshotView;
  wgpu::Extent3D size{};
} g_materialTarget;
static void render_custom_draw(const CustomDrawCommand& draw, const wgpu::RenderPassEncoder& pass,
                               const RenderPass& passInfo);
static void execute_encoder_task(wgpu::CommandEncoder& cmd, const FramePacket& frame, const EncoderTask& task);
static void resume_efb_pass_loading(const RenderPass& prevPass);
static void expire_cached_bind_groups();
static void push_command(CommandType type, const Command::Data& data);

// [MP6] A hidden frame is never shown: of its passes only those that feed
// something read later matter (a GX copy, a snapshot, an effect's task). The
// rule so far could not know a pass's future when it was encoded, so one
// read anywhere kept the whole frame, and the frame after it. A board copies
// its shadow out of the EFB at the start of every tick and then draws the
// scene: at Quick Party speed half the ticks are hidden, and each drew that
// whole scene for nothing (on a phone 3.7 ms of render thread and a scene
// pass of GPU time per hidden tick). With the frame's passes held back to its
// end the last read is known: everything after it is dropped, everything up
// to it is kept. MP6_HIDDEN_TAIL_DROP=0 restores the old rule.
static bool hidden_tail_drop_enabled() {
  static const bool enabled = [] {
    const char* env = std::getenv("MP6_HIDDEN_TAIL_DROP");
    return !(env != nullptr && env[0] == '0');
  }();
  return enabled;
}

static void drop_hidden_tail(FramePacket& frame) {
  size_t afterLastRead = 0; // index one past the last operation something reads
  for (size_t i = 0; i < frame.deferredOps.size(); ++i) {
    const FrameOp& op = frame.deferredOps[i];
    // A texture copy or an encoder task reads what came before it, except an
    // effect that only changes this frame's picture (camera effects, ambient
    // occlusion): with effects on, they kept every hidden frame's whole scene.
    // A pass that may carry the frame's depth snapshot is read only while a
    // depth read-back is waiting for one; a request made after this point
    // waits for the next frame's, as it does after the encode-time check.
    bool reads;
    if (op.type == FrameOpType::RenderPass) {
      const RenderPass* pass = op.renderPass;
      reads = pass != nullptr &&
              (pass->resolveTarget ||
               ((pass->colorSnapshotExported || pass->snapshotColorDst || pass->snapshotDepthDst) &&
                !pass->outputSnapshot) ||
               (pass->captureDepthSnapshot && !frame.tailSkipped && depth_peek::needs_frame_snapshot()));
    } else {
      reads = !(op.type == FrameOpType::EncoderTask && op.encoderTask != nullptr && op.encoderTask->skipWhenHidden);
    }
    if (reads) afterLastRead = i + 1;
  }
  for (size_t i = 0; i < frame.deferredOps.size(); ++i) {
    const FrameOp& op = frame.deferredOps[i];
    if (op.type == FrameOpType::RenderPass && op.renderPass != nullptr) {
      op.renderPass->hiddenDroppable = false; // decided here, for the whole frame
      op.renderPass->hiddenTail = i >= afterLastRead;
    } else if (op.type == FrameOpType::EncoderTask && op.encoderTask != nullptr) {
      // After the last read its snapshot was never taken: it cannot run.
      op.encoderTask->skipped = op.encoderTask->skipWhenHidden && i >= afterLastRead;
    }
  }
}

static void enqueue_op(FramePacket& frame, size_t frameSlot, FrameOp op) {
  // An interop task may submit the encoder, whose staging copies are valid
  // only after end_frame unmaps the current upload buffer. The remaining ops
  // run in order after that unmap. Earlier passes still encode as they seal.
  bool defer = (op.encoderTask && op.encoderTask->interop) || frame.deferHidden;
#ifndef __EMSCRIPTEN__
  // Tail uploads happen after unmap. A retained region's final location is
  // known only when it is restored from its recording scratch.
  defer |= g_retainRecording || !frame.verts.tail.empty() || !frame.uniforms.tail.empty() ||
           !frame.indices.tail.empty() || !frame.storage.tail.empty();
#endif
  if (defer || !frame.deferredOps.empty()) {
    frame.deferredOps.push_back(std::move(op));
    return;
  }
  const auto opIndex = frame.nextOpIndex++;
  render_worker::enqueue_encode_pass(frame.frameId, opIndex, [frameSlot, op = std::move(op)] {
    if (op.renderPass == nullptr && op.textureCopy == nullptr && op.encoderTask == nullptr) {
      return;
    }
    auto& packet = g_framePackets[frameSlot];
    encode_op(packet.encoder, packet, op);
  });
}

static bool begin_shadow_candidate();
static void materialize_offscreen(RenderPass& pass);

static void enqueue_pass(FramePacket& frame, size_t frameSlot, uint32_t passIndex) {
  if (passIndex < frame.renderPasses.size() && frame.renderPasses[passIndex].deferredOffscreen)
    materialize_offscreen(frame.renderPasses[passIndex]);
  seal_pass(frame, passIndex);
  enqueue_op(frame, frameSlot, capture_frame_op(frame, FrameOpType::RenderPass, passIndex));
}

// [MP6] Uploads asked for while no frame records (the frame thread's texture
// prefetch at its hand-over, aurora_gx_prefetch_*): their bytes are copied
// now, and the next successfully admitted frame takes them first.
static std::mutex g_unframedUploadsMutex;
static std::vector<TextureUpload> g_unframedUploads;
static TextureUploadPage g_unframedPage;

void queue_texture_upload(TextureUpload upload) {
  if (g_recordingFrame == nullptr) {
    std::lock_guard lock{g_unframedUploadsMutex};
    g_unframedUploads.push_back(std::move(upload));
    return;
  }
  if (g_currentRenderPass != UINT32_MAX) {
    ASSERT(!current_render_passes()[g_currentRenderPass].sealed,
           "Attempted to append texture upload to sealed render pass {}", g_currentRenderPass);
  }
  current_frame_packet().textureUploads.emplace_back(std::move(upload));
}

bool texture_upload_fits_staging(uint32_t bytesPerRow, uint32_t rowsPerImage) {
#ifdef __EMSCRIPTEN__
  return true; // written directly, see queue_texture_upload_data
#endif
  const auto copyBytesPerRow = AURORA_ALIGN(bytesPerRow, 256);
  if (g_recordingFrame == nullptr) return false;
  return current_frame_packet().textureUpload.size() + uint64_t{copyBytesPerRow} * rowsPerImage <= TextureUploadSize;
}

void queue_texture_upload_data(const uint8_t* data, uint32_t bytesPerRow, uint32_t rowsPerImage,
                               wgpu::TexelCopyTextureInfo tex, wgpu::Extent3D size) {
#ifdef __EMSCRIPTEN__
  {
    // Every caller fills a texture it just created (static conversions, HD
    // replacements, UI images), so writing it now, ahead of this frame's
    // commands, is what a staged copy in the frame would have produced, and
    // the browser stages the bytes itself.
    const wgpu::TexelCopyBufferLayout layout{.offset = 0, .bytesPerRow = bytesPerRow, .rowsPerImage = rowsPerImage};
    const size_t bytes = size_t{bytesPerRow} * rowsPerImage * std::max(size.depthOrArrayLayers, 1u);
    g_queue.WriteTexture(&tex, data, bytes, &layout, &size);
    return;
  }
#endif
  const auto copyBytesPerRow = AURORA_ALIGN(bytesPerRow, 256);
  if (g_recordingFrame != nullptr &&
      g_recordingFrame->textureUpload.size() + uint64_t{copyBytesPerRow} * rowsPerImage <= TextureUploadSize) {
    const auto range = push_texture_data(data, bytesPerRow, rowsPerImage);
    const wgpu::TexelCopyBufferLayout layout{
        .offset = range.offset,
        .bytesPerRow = bytesPerRow,
        .rowsPerImage = rowsPerImage,
    };
    queue_texture_upload(TextureUpload{layout, std::move(tex), size});
    return;
  }

  if (g_recordingFrame == nullptr) {
    std::lock_guard lock{g_unframedUploadsMutex};
    g_unframedUploads.push_back(g_unframedPage.stage(data, bytesPerRow, rowsPerImage, std::move(tex), size));
    return;
  }
  queue_texture_upload(g_recordingFrame->textureOverflow.stage(data, bytesPerRow, rowsPerImage, std::move(tex), size));
}

void queue_texture_copy(wgpu::TexelCopyTextureInfo src, wgpu::TexelCopyTextureInfo dst, wgpu::Extent3D size) {
  ZoneScoped;
  auto& frame = current_frame_packet();
  frame.externalEfbRead = true;
  if (g_currentRenderPass != UINT32_MAX) {
    enqueue_pass(frame, g_recordingFrameSlot, g_currentRenderPass);
    g_currentRenderPass = UINT32_MAX;
  }

  const auto copyIndex = static_cast<uint32_t>(frame.textureCopies.size());
  frame.textureCopies.emplace_back(TextureCopy{
      .src = std::move(src),
      .dst = std::move(dst),
      .size = size,
  });
  enqueue_op(frame, g_recordingFrameSlot, capture_frame_op(frame, FrameOpType::TextureCopy, copyIndex));
}

void begin_color_pass(const ColorPassDescriptor& desc) {
  ZoneScoped;
  auto& frame = current_frame_packet();
  // Presentation UI targets are acquired after the final EFB. They do not
  // read it unless the UI records a backdrop filter.
  if (!frame.finalEfbSealed) frame.externalEfbRead = true;
  if (g_currentRenderPass != UINT32_MAX) {
    enqueue_pass(frame, g_recordingFrameSlot, g_currentRenderPass);
  }

  RenderPass pass{
#ifndef AURORA_PLAYER_BUILD
      .label = desc.label != nullptr ? desc.label : "",
#endif
      .colorView = desc.colorView,
      .resolveView = desc.resolveView,
      .depthStencilView = desc.depthStencilView,
      .targetSize = desc.targetSize,
      .msaaSamples = desc.sampleCount,
      .clearColorValue =
          {
              static_cast<float>(desc.clearColor.r),
              static_cast<float>(desc.clearColor.g),
              static_cast<float>(desc.clearColor.b),
              static_cast<float>(desc.clearColor.a),
          },
      .clearDepthValue = desc.depthClearValue,
      .colorLoadOp = desc.colorLoadOp,
      .colorStoreOp = desc.colorStoreOp,
      .depthLoadOp = desc.depthLoadOp,
      .depthStoreOp = desc.depthStoreOp,
      .stencilLoadOp = desc.stencilLoadOp,
      .stencilStoreOp = desc.stencilStoreOp,
      .stencilClearValue = desc.stencilClearValue,
      .clearColor = desc.colorLoadOp == wgpu::LoadOp::Clear,
      .clearDepth = desc.depthLoadOp == wgpu::LoadOp::Clear,
      .hasDepth = desc.hasDepth,
      .hasStencil = desc.hasStencil,
      .scenePass = !frame.finalEfbSealed,
  };
  frame.renderPasses.emplace_back(std::move(pass));
  g_currentRenderPass = static_cast<uint32_t>(frame.renderPasses.size() - 1);

  g_cachedViewport = {0.f, 0.f, static_cast<float>(desc.targetSize.width), static_cast<float>(desc.targetSize.height),
                      0.f, 1.f};
  g_cachedScissor = {0, 0, static_cast<int32_t>(desc.targetSize.width), static_cast<int32_t>(desc.targetSize.height)};
  push_command(CommandType::SetViewport, Command::Data{.setViewport = g_cachedViewport});
  push_command(CommandType::SetScissor, Command::Data{.setScissor = g_cachedScissor});
}

void end_color_pass(bool finalUse) {
  ZoneScoped;
  if (g_currentRenderPass == UINT32_MAX) {
    return;
  }
  auto& pass = current_render_passes()[g_currentRenderPass];
  if (finalUse) {
    if (pass.hasStencil) pass.stencilStoreOp = wgpu::StoreOp::Discard;
    if (pass.resolveView) pass.colorStoreOp = wgpu::StoreOp::Discard;
  }
  enqueue_pass(current_frame_packet(), g_recordingFrameSlot, g_currentRenderPass);
  g_currentRenderPass = UINT32_MAX;
}

static void push_command(CommandType type, const Command::Data& data) {
  if (g_currentRenderPass == UINT32_MAX)
    UNLIKELY {
      Log.warn("Dropping command {}", magic_enum::enum_name(type));
      return;
    }
  auto& renderPass = current_render_passes()[g_currentRenderPass];
  ASSERT(!renderPass.sealed, "Attempted to append command {} to sealed render pass {}", magic_enum::enum_name(type),
         g_currentRenderPass);
  auto& spare = current_frame_packet().recycledCommands;
  if (renderPass.commands.capacity() == 0 && !spare.empty()) {
    renderPass.commands = std::move(spare.back());
    spare.pop_back();
  }
  if (type == CommandType::Draw || type == CommandType::CustomDraw) {
    renderPass.hasDraws = true;
    // [MP6] MP6_EFB_UNIFORM_DEPTH: whether the depth may have changed. GX
    // draws say (compare and update on); clears say; anything else may.
    bool writesDepth = true;
    bool testsDepth = true;
    if (type == CommandType::Draw) {
      if (data.draw.type == ShaderType::GX) {
        writesDepth = data.draw.gx.depthWrite != 0;
        testsDepth = data.draw.gx.depthTest != 0;
      } else if (data.draw.type == ShaderType::Clear) {
        writesDepth = data.draw.clear.writesDepth;
        testsDepth = false;
      }
    } else {
      ++renderPass.customDraws; // depthTested: push_custom_draw
    }
    renderPass.depthWritten |= writesDepth;
    if (type == CommandType::Draw) {
      renderPass.depthTested |= testsDepth;
      renderPass.drawDepthWritten |= writesDepth;
    }
  }
  retained_note_command(type, g_currentRenderPass, renderPass.commands.size());
  renderPass.commands.push_back({
      .type = type,
#ifndef AURORA_PLAYER_BUILD
      .tag = g_drawTag,
#endif
#ifdef AURORA_GFX_DEBUG_GROUPS
      .debugGroupStack = g_debugGroupStack,
#endif
      .data = data,
  });
}

template <>
gx::DrawData* get_last_draw_command() {
  if (g_currentRenderPass >= current_render_passes().size()) {
    return nullptr;
  }
  auto& last = current_render_passes()[g_currentRenderPass].commands.back();
  if (last.type != CommandType::Draw || last.data.draw.type != ShaderType::GX) return nullptr;
#ifndef AURORA_PLAYER_BUILD
  if (last.tag != g_drawTag) return nullptr;
#endif
  return &last.data.draw.gx;
}

static void push_draw_command(ShaderDrawCommand data) {
  push_command(CommandType::Draw, Command::Data{.draw = data});
  ++g_drawCallCount;
}

Vec2<uint32_t> get_render_target_size() noexcept {
  if (g_currentRenderPass < current_render_passes().size()) {
    const auto& size = current_render_passes()[g_currentRenderPass].targetSize;
    return {size.width, size.height};
  }
  const auto windowSize = window::get_window_size();
  return {windowSize.fb_width, windowSize.fb_height};
}

void set_material_target(bool enabled) noexcept { g_materialTargetWanted = enabled; }

wgpu::TextureView material_snapshot_view(uint32_t& width, uint32_t& height) noexcept {
  if (g_recordingFrame == nullptr || !g_recordingFrame->materialView) {
    return {};
  }
  width = g_materialTarget.size.width;
  height = g_materialTarget.size.height;
  return g_materialTarget.snapshotView;
}

bool recording_material_pass() noexcept {
  if (g_inOffscreen || g_recordingFrame == nullptr || !g_recordingFrame->materialView ||
      g_currentRenderPass >= g_recordingFrame->renderPasses.size()) {
    return false;
  }
  return g_recordingFrame->renderPasses[g_currentRenderPass].colorView.Get() == webgpu::g_frameBuffer.view.Get();
}

// The frame's material target, made to match the EFB. Game thread.
static void begin_material_target(FramePacket& frame) {
  frame.materialView = nullptr;
  frame.materialTexture = nullptr;
  frame.materialSnapshot = nullptr;
  frame.materialCleared = false;
  if (!g_materialTargetWanted || webgpu::g_graphicsConfig.msaaSamples > 1) {
    g_materialTarget = {};
    return;
  }
  const auto size = webgpu::g_frameBuffer.size;
  if (!g_materialTarget.texture || g_materialTarget.size.width != size.width ||
      g_materialTarget.size.height != size.height) {
    const wgpu::TextureDescriptor target{
        .label = "MP6 material target",
        .usage = wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::CopySrc,
        .size = {size.width, size.height, 1},
        .format = MaterialFormat,
    };
    const wgpu::TextureDescriptor snapshot{
        .label = "MP6 material snapshot",
        .usage = wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::CopyDst,
        .size = {size.width, size.height, 1},
        .format = MaterialFormat,
    };
    g_materialTarget.texture = g_device.CreateTexture(&target);
    g_materialTarget.view = g_materialTarget.texture.CreateView();
    g_materialTarget.snapshot = g_device.CreateTexture(&snapshot);
    g_materialTarget.snapshotView = g_materialTarget.snapshot.CreateView();
    g_materialTarget.size = {size.width, size.height, 1};
  }
  frame.materialView = g_materialTarget.view;
  frame.materialTexture = g_materialTarget.texture;
  frame.materialSnapshot = g_materialTarget.snapshot;
  frame.efbView = webgpu::g_frameBuffer.view;
}

bool recording_motion_pass() noexcept {
  if (!upscale::frame_motion() || g_inOffscreen || g_recordingFrame == nullptr ||
      g_currentRenderPass >= g_recordingFrame->renderPasses.size() ||
      g_currentRenderPass >= g_recordingFrame->motionEndPass) {
    return false;
  }
  return g_recordingFrame->renderPasses[g_currentRenderPass].colorView.Get() == webgpu::g_frameBuffer.view.Get();
}

uint64_t recording_frame_id() noexcept { return g_recordingFrame ? g_recordingFrame->frameId : 0; }
uint64_t retired_frame_id() noexcept { return g_retiredFrameId.load(std::memory_order_acquire); }
Viewport current_viewport() noexcept { return g_cachedViewport; }
ClipRect current_scissor() noexcept { return g_cachedScissor; }

bool clip_viewport_to_target(Viewport& vp, float maxW, float maxH) noexcept {
  if (vp.left >= 0.f && vp.top >= 0.f && vp.left + vp.width <= maxW && vp.top + vp.height <= maxH) {
    return false;
  }
  const float right = std::min(vp.left + vp.width, maxW), bottom = std::min(vp.top + vp.height, maxH);
  vp.left = std::clamp(vp.left, 0.f, maxW);
  vp.top = std::clamp(vp.top, 0.f, maxH);
  vp.width = std::max(0.f, right - vp.left);
  vp.height = std::max(0.f, bottom - vp.top);
  return true;
}

void set_viewport(const Viewport& cmd) noexcept {
  if (cmd != g_cachedViewport) {
    push_command(CommandType::SetViewport, Command::Data{.setViewport = cmd});
    g_cachedViewport = cmd;
  }
}

void set_scissor(const ClipRect& cmd) noexcept {
  if (cmd != g_cachedScissor) {
    push_command(CommandType::SetScissor, Command::Data{.setScissor = cmd});
    g_cachedScissor = cmd;
  }
}

template <>
void push_draw_command(clear::DrawData data) {
  push_draw_command(ShaderDrawCommand{.type = ShaderType::Clear, .clear = data});
}

template <>
PipelineRef pipeline_ref(const clear::PipelineConfig& config) {
  return find_pipeline(ShaderType::Clear, config, clear::create_pipeline);
}

// [MP6] MP6_EFB_DEAD_STORES=0 turns this off. An EFB pass that a copy with
// clear (or its replay-only boundary) ends is followed by a pass that clears
// what it clears, so nothing ever loads those attachments again:
//  (1) single-sampled: the copy reads the colour attachment after the pass,
//      but depth is read by nothing (unless the copy is of depth, or a depth
//      snapshot or capture is taken) -> depth StoreOp::Discard. The
//      multisampled case below already discards both.
//  (2) the replay-only boundary (GX_AURORA_REPLAY_COPY_CLEAR: an Unlocked FPS
//      frame replays a copy-with-clear without making the copy) clearing
//      colour, alpha and depth: the pass before it has no reader at all (no
//      copy, snapshot, capture or export, no motion target that would carry
//      its draws on) -> the whole pass is dropped. MP6's party menu draws the
//      shadow map into the EFB that way on every interpolated frame.
//  (3) the same boundary clearing colour and alpha but not depth (GX clears
//      depth on a copy only while z updates are on): the next pass loads the
//      depth, but nothing reads the colour -> colour StoreOp::Discard. MP6's
//      party menu: its shadow pass's copy keeps the depth (z updates off),
//      so on interpolated frames only the colour store goes.
// On a tile GPU each avoided store is a full EFB-sized write to memory; (2)
// also avoids the pass's tile work. The picture cannot change: what is not
// stored is overwritten by the next pass's clear before anything reads it.
static bool efb_dead_stores_enabled() {
  static const bool enabled = [] {
    const char* env = std::getenv("MP6_EFB_DEAD_STORES");
    return !(env != nullptr && env[0] == '0');
  }();
  return enabled;
}

// [MP6] MP6_EFB_UNIFORM_DEPTH: 1 (default) on, 0 off, 2 check.
//
// A pass whose depth is the same value everywhere when it ends (it began with
// a clear, or loaded such a depth, and recorded nothing that may write depth:
// a GX draw with depth compare and update on, a depth clear, a custom draw)
// hands the next pass a depth it can make itself: the next pass's Load
// becomes a Clear to that value, and the depth the pass would store is read
// by nothing (the store-discard rules above then see a next pass that clears
// depth). MP6 shadow maps: Hu3DShadowExec draws its shadow models into the
// EFB without writing depth and copies with z updates off, so every frame
// with a shadow stored the EFB's depth (still the frame's clear value) and
// loaded it straight back. On a tile GPU both are full-size depth transfers.
//  - Only across a copy boundary (resolve_pass_into, replay_copy_clear):
//    nothing else can read the depth between the two passes. A pass begun
//    anywhere else loads, and knows nothing of its depth.
//  - Not with the RT material target, which follows the depth's clears.
#ifndef AURORA_PLAYER_BUILD
//  - 2 (check, with MP6_GPU_DRAW_TIMES=1): the load is kept, and each pass
//    that would have cleared starts with a draw that writes nothing and passes
//    a sample wherever the depth is not the value; the draw-time report counts
//    them ("uniform-depth check").
static int uniform_depth_mode() {
  static const int mode = [] {
    const char* env = std::getenv("MP6_EFB_UNIFORM_DEPTH");
    if (env == nullptr) return 1;
    return env[0] == '0' ? 0 : env[0] == '2' ? 2 : 1;
  }();
  return mode;
}
#else
static constexpr int uniform_depth_mode() { return 1; }
#endif

// Whether the pass after prev may take prev's depth as uniformly `value`.
static bool uniform_depth_continues(const FramePacket& frame, const RenderPass& prev, bool gxClearsDepth,
                                    float& value) {
  if (gxClearsDepth || uniform_depth_mode() == 0 || frame.materialView) return false;
  return prev.depth_uniform_at_end(value);
}

#ifndef AURORA_PLAYER_BUILD
// Check mode: the first command of the new pass compares its loaded depth.
static void push_uniform_depth_check(uint32_t msaaSamples, float value) {
  if (uniform_depth_mode() != 2 || !draw_times_enabled()) return;
  // MP6_EFB_UNIFORM_DEPTH_CHECK_CONTROL=1: compare with a value the depth is
  // not (a control: every check must then fail).
  static const bool control = [] {
    const char* env = std::getenv("MP6_EFB_UNIFORM_DEPTH_CHECK_CONTROL");
    return env != nullptr && env[0] == '1';
  }();
  if (control) value = 0.5f;
  const auto saved = g_drawTag;
  g_drawTag = UniformDepthCheckTag;
  push_draw_command(clear::DrawData{
      .pipeline = pipeline_ref(clear::PipelineConfig{
          .msaaSamples = msaaSamples,
          .clearColor = false,
          .clearAlpha = false,
          .clearDepth = false,
          .motionVectors = static_cast<uint8_t>(recording_motion_pass() ? 1 : 0),
          .materialTarget = static_cast<uint8_t>(recording_material_pass() ? 1 : 0),
          .depthCheck = 1,
      }),
      .color = wgpu::Color{},
      .depth = value,
      .writesDepth = false,
  });
  g_drawTag = saved;
}
#endif

// [MP6] (2) above: prevPass is an EFB pass nothing reads once the next pass
// has cleared colour, alpha and depth.
static bool efb_pass_unread_after_clear(const FramePacket& frame, const RenderPass& pass) {
  return efb_dead_stores_enabled() && pass.colorView && pass.colorView.Get() == webgpu::g_frameBuffer.view.Get() &&
         !pass.has_consumer() && !pass.captureDepthSnapshot && !pass.outputSnapshot && !pass.colorSnapshotTarget &&
         !pass.hasStencil && !pass.deferColorResolve && !frame.motionView;
}

// Two adjacent, identical RGB565 framebuffer grabs (water, for example)
// can sample a single image. Only the untouched continuation of the first
// copy qualifies. A clear, another target or any draw breaks the match.
const TextureRef* previous_efb_copy(ClipRect rect, const TextureRef& dst) noexcept {
  if (g_currentRenderPass == 0 || g_currentRenderPass == UINT32_MAX || g_inOffscreen) return nullptr;
  const auto& passes = current_render_passes();
  const auto& pass = passes[g_currentRenderPass];
  const auto& prev = passes[g_currentRenderPass - 1];
  if (pass.hasDraws || pass.clearColor || (pass.clearDepth && !pass.depthUniformClear) ||
      pass.has_consumer() || pass.captureDepthSnapshot || !pass.copySourceView ||
      pass.copySourceView.Get() != prev.copySourceView.Get() ||
      pass.colorView.Get() != prev.colorView.Get() || pass.colorView.Get() != webgpu::g_frameBuffer.view.Get() ||
      !prev.resolveTarget || prev.resolveFormat != GX_TF_RGB565 || prev.resolveSoften != 0.f ||
      prev.resolveRect != rect) return nullptr;
  const auto& src = *prev.resolveTarget;
  if (src.size.width != dst.size.width || src.size.height != dst.size.height ||
      src.format != dst.format || src.mipCount != 1 || dst.mipCount != 1) return nullptr;
  return &src;
}

void resolve_pass_into(TextureHandle texture, ClipRect rect, bool clearColor, bool clearAlpha, bool clearDepth,
                       Vec4<float> clearColorValue, float clearDepthValue, GXTexFmt resolveFormat,
                       float softenTexels) {
  note_efb_read();
  preserve_efb_output();
  // Resolve current render pass
  auto& prevPass = current_render_passes()[g_currentRenderPass];
  prevPass.resolveTarget = std::move(texture);
  prevPass.resolveRect = rect;
  prevPass.resolveFormat = resolveFormat;
  prevPass.resolveSoften = softenTexels;

  // Populate new render pass from previous
  const auto msaaSamples = prevPass.msaaSamples;
  const bool nextClearsColor = clearColor && clearAlpha;
  // [MP6] MP6_EFB_UNIFORM_DEPTH: a uniform depth is cleared, not loaded.
  float uniformDepth = 0.f;
  const bool depthUniform = uniform_depth_continues(current_frame_packet(), prevPass, clearDepth, uniformDepth);
  const bool depthFromUniform = depthUniform && uniform_depth_mode() == 1;
  const bool nextClearsDepth = clearDepth || depthFromUniform;

  // [MP6] aurora-patches/0020 -- cut the per-copy multisample cost on tilers.
  //
  // Every GXCopyTex splits the EFB pass here, and the EFB attachments are
  // sample-count-sized (color 4x + depth 4x at MSAA 4x). The split's real cost
  // is NOT the resolve (that runs on-tile and writes one 1x-sized texture); it
  // is that colorStoreOp/depthStoreOp default to Store, so the pass break
  // flushes both multisampled attachments to main memory, and the continuation
  // pass's loadOp: Load drags them straight back in. That is 8x the bytes of a
  // non-MSAA break, per break, and on a tile-based mobile GPU it is the frame.
  //
  // Two cases can be paid less:
  //
  // (1) Back-to-back copies. A screen that copies several sub-rects of one
  //     finished EFB image (MP6's file select copies four 320x168 quadrants
  //     with no draw between them) gets one pass per copy, and all but the
  //     first are EMPTY: no draws, no clears. An empty pass's resolve output is
  //     byte-identical to the previous pass's, which already landed in the very
  //     same resolve target (set_efb_targets hangs it off every EFB pass), so
  //     the whole render pass is dead work. Skip it: the copy alone is encoded,
  //     reading the still-current resolve target. 4 copies then cost 1 pass
  //     break instead of 4.
  //
  // (2) The continuation clears. GXCopyTex(dest, GX_TRUE) makes the next pass
  //     start with loadOp: Clear, so the samples this pass would store are
  //     overwritten before anything reads them. StoreOp::Discard lets the
  //     driver keep them in tile memory and never write them out; WebGPU still
  //     writes resolveTarget (the resolve is specified independently of
  //     storeOp), so the copy is unaffected.
  //
  // Both are gated on msaaSamples > 1: the non-multisampled path is untouched.
  if (msaaSamples > 1) {
    // A depth clear made from a uniform depth leaves the depth the load it
    // replaced would have, and the next pass clears from it again.
    if (prevPass.msResolveCurrent && !prevPass.hasDraws && !prevPass.clearColor &&
        (!prevPass.clearDepth || prevPass.depthUniformClear) &&
        !prevPass.captureDepthSnapshot && !prevPass.snapshotColorDst && !prevPass.snapshotDepthDst) {
      prevPass.skipRenderPass = true;
    } else {
      if (nextClearsColor) {
        prevPass.colorStoreOp = wgpu::StoreOp::Discard;
      }
      if (nextClearsDepth && !prevPass.captureDepthSnapshot && !prevPass.snapshotDepthDst) {
        prevPass.depthStoreOp = wgpu::StoreOp::Discard;
      }
    }
  } else if (efb_dead_stores_enabled() && nextClearsDepth && !prevPass.captureDepthSnapshot &&
             !prevPass.snapshotDepthDst && !gx::is_depth_format(resolveFormat)) {
    prevPass.depthStoreOp = wgpu::StoreOp::Discard; // (1) above
  }
  // No color or depth survives a full clear. The continuation can acquire
  // its own targets if it ever has a consumer (the shadow pass ends here).
  const bool independent = prevPass.deferredOffscreen && nextClearsColor && nextClearsDepth;
  if (prevPass.deferredOffscreen) {
    prevPass.independentCopy = independent;
    materialize_offscreen(prevPass);
  }
  if (!prevPass.directShadow) {
    const auto srcW = static_cast<float>(prevPass.targetSize.width);
    const auto srcH = static_cast<float>(prevPass.targetSize.height);
    const std::array uvTransform{
        static_cast<float>(rect.x) / srcW, static_cast<float>(rect.y) / srcH,
        static_cast<float>(rect.width) / srcW, static_cast<float>(rect.height) / srcH,
    };
    prevPass.resolveUniformRange = push_uniform(uvTransform);
  }
  enqueue_pass(current_frame_packet(), g_recordingFrameSlot, g_currentRenderPass);

  RenderPass newPass{
#ifndef AURORA_PLAYER_BUILD
      .label = pass_label("EFB"),
#endif
      .colorView = prevPass.colorView,
      .resolveView = prevPass.resolveView,
      .depthStencilView = prevPass.depthStencilView,
      .copySourceTexture = prevPass.copySourceTexture,
      .copySourceView = prevPass.copySourceView,
      .copySourceDepthView = prevPass.copySourceDepthView,
      .targetSize = prevPass.targetSize,
      .msaaSamples = msaaSamples,
      .clearColorValue = clearColorValue,
      .clearDepthValue = depthFromUniform ? uniformDepth : clearDepthValue,
      .clearColor = nextClearsColor,
      .clearDepth = nextClearsDepth,
      .hasDepth = prevPass.hasDepth,
      .hasStencil = prevPass.hasStencil,
  };
  newPass.depthUniformAtStart = depthUniform;
  newPass.depthUniformValue = uniformDepth;
  newPass.depthUniformClear = depthFromUniform;
  if (independent && !prevPass.hasDepth) {
    newPass.hasDepth = true;
    newPass.colorView = newPass.copySourceView = nullptr;
    newPass.copySourceTexture = nullptr;
    newPass.deferredOffscreen = begin_shadow_candidate();
  }
  // [MP6] prevPass carries a resolveTarget, so by the time this pass begins the
  // resolve target holds resolve(colorView) -- whether prevPass resolved for
  // real or was itself skipped because the value was already there. This is the
  // ONLY place the flag is set, which is what keeps the skip above confined to
  // consecutive GXCopyTex calls on an otherwise untouched EFB.
  newPass.msResolveCurrent = msaaSamples > 1;
  current_render_passes().emplace_back(std::move(newPass));
  ++g_currentRenderPass;
#ifndef AURORA_PLAYER_BUILD
  if (depthUniform && !depthFromUniform) push_uniform_depth_check(msaaSamples, uniformDepth);
#endif

  if (!newPass.clearColor && (clearColor || clearAlpha)) {
    // If we're only clearing color _or_ alpha, perform a clear draw
    push_draw_command(clear::DrawData{
        .pipeline = pipeline_ref(clear::PipelineConfig{
            .msaaSamples = msaaSamples,
            .clearColor = clearColor,
            .clearAlpha = clearAlpha,
            .clearDepth = false, // Depth cleared via render attachment
            .motionVectors = static_cast<uint8_t>(recording_motion_pass() ? 1 : 0),
            .materialTarget = static_cast<uint8_t>(recording_material_pass() ? 1 : 0),
        }),
        .color =
            wgpu::Color{
                .r = clearColorValue.x(),
                .g = clearColorValue.y(),
                .b = clearColorValue.z(),
                .a = clearColorValue.w(),
            },
        .writesDepth = false,
    });
  }
  push_command(CommandType::SetViewport, Command::Data{.setViewport = g_cachedViewport});
  push_command(CommandType::SetScissor, Command::Data{.setScissor = g_cachedScissor});
}

void replay_copy_clear(bool clearColor, bool clearAlpha, bool clearDepth, Vec4<float> clearColorValue,
                       float clearDepthValue) {
  if (!clearColor && !clearAlpha && !clearDepth) {
    return;
  }
  if (g_retainRecording && g_retainSuppress == 0) {
    RetainedOp op;
    op.copyClear = true;
    op.clearColor = clearColor;
    op.clearAlpha = clearAlpha;
    op.clearDepth = clearDepth;
    op.clearColorValue = clearColorValue;
    op.clearDepthValue = clearDepthValue;
    (*g_retainedCur).ops.push_back(op);
  }
  // The boundary is recorded as one op; the commands it pushes are its own.
  struct SuppressScope {
    SuppressScope() { ++g_retainSuppress; }
    ~SuppressScope() { --g_retainSuppress; }
  } suppress;

  /* Retained replay suppresses the copy destination, but GXCopyTex(clear=true)
   * is also an EFB pass boundary. Preserve that visible clear without creating
   * or revising a CPU-addressed texture cache entry. */
  auto& prevPass = current_render_passes()[g_currentRenderPass];
  const auto msaaSamples = prevPass.msaaSamples;
  const bool nextClearsColor = clearColor && clearAlpha;
  // [MP6] MP6_EFB_UNIFORM_DEPTH: a uniform depth is cleared, not loaded.
  float uniformDepth = 0.f;
  const bool depthUniform = uniform_depth_continues(current_frame_packet(), prevPass, clearDepth, uniformDepth);
  const bool depthFromUniform = depthUniform && uniform_depth_mode() == 1;
  const bool nextClearsDepth = clearDepth || depthFromUniform;
  if (msaaSamples > 1) {
    if (nextClearsColor) {
      prevPass.colorStoreOp = wgpu::StoreOp::Discard;
    }
    if (nextClearsDepth && !prevPass.captureDepthSnapshot && !prevPass.snapshotDepthDst) {
      prevPass.depthStoreOp = wgpu::StoreOp::Discard;
    }
  } else if (efb_dead_stores_enabled() && nextClearsDepth && !prevPass.captureDepthSnapshot &&
             !prevPass.snapshotDepthDst) {
    prevPass.depthStoreOp = wgpu::StoreOp::Discard; // (1) above
  }
  if (nextClearsColor && efb_pass_unread_after_clear(current_frame_packet(), prevPass)) {
    if (nextClearsDepth || !prevPass.hasDepth) {
      prevPass.discardable = true; // (2) above
    } else {
      prevPass.colorStoreOp = wgpu::StoreOp::Discard; // (3) above
    }
  }
#ifndef AURORA_PLAYER_BUILD
  else if (draw_times_enabled()) {
    static int reported = 0;
    if (reported < 8) {
      ++reported;
      const auto& f = current_frame_packet();
      std::fprintf(stderr,
                   "[MP6-GPU-DRAWS] replay copy clear kept pass %u: clears c%d a%d z%d efb %d consumer %d capture %d "
                   "outSnap %d snapTarget %d stencil %d deferResolve %d motion %d\n",
                   g_currentRenderPass, clearColor, clearAlpha, clearDepth,
                   prevPass.colorView.Get() == webgpu::g_frameBuffer.view.Get(), prevPass.has_consumer(),
                   prevPass.captureDepthSnapshot, prevPass.outputSnapshot, prevPass.colorSnapshotTarget,
                   prevPass.hasStencil, prevPass.deferColorResolve, f.motionView ? 1 : 0);
    }
  }
#endif
  enqueue_pass(current_frame_packet(), g_recordingFrameSlot, g_currentRenderPass);

  RenderPass newPass{
#ifndef AURORA_PLAYER_BUILD
      .label = pass_label("EFB replay-copy clear"),
#endif
      .colorView = prevPass.colorView,
      .resolveView = prevPass.resolveView,
      .depthStencilView = prevPass.depthStencilView,
      .copySourceTexture = prevPass.copySourceTexture,
      .copySourceView = prevPass.copySourceView,
      .copySourceDepthView = prevPass.copySourceDepthView,
      .targetSize = prevPass.targetSize,
      .msaaSamples = msaaSamples,
      .clearColorValue = clearColorValue,
      .clearDepthValue = depthFromUniform ? uniformDepth : clearDepthValue,
      .clearColor = nextClearsColor,
      .clearDepth = nextClearsDepth,
      .hasDepth = prevPass.hasDepth,
      .hasStencil = prevPass.hasStencil,
  };
  newPass.depthUniformAtStart = depthUniform;
  newPass.depthUniformValue = uniformDepth;
  newPass.depthUniformClear = depthFromUniform;
#ifndef AURORA_PLAYER_BUILD
  newPass.replayBoundary = true;
#endif
  current_render_passes().emplace_back(std::move(newPass));
  ++g_currentRenderPass;
#ifndef AURORA_PLAYER_BUILD
  if (depthUniform && !depthFromUniform) push_uniform_depth_check(msaaSamples, uniformDepth);
#endif

  if (!nextClearsColor && (clearColor || clearAlpha)) {
    push_draw_command(clear::DrawData{
        .pipeline = pipeline_ref(clear::PipelineConfig{
            .msaaSamples = msaaSamples,
            .clearColor = clearColor,
            .clearAlpha = clearAlpha,
            .clearDepth = false,
            .motionVectors = static_cast<uint8_t>(recording_motion_pass() ? 1 : 0),
            .materialTarget = static_cast<uint8_t>(recording_material_pass() ? 1 : 0),
        }),
        .color =
            wgpu::Color{
                .r = clearColorValue.x(),
                .g = clearColorValue.y(),
                .b = clearColorValue.z(),
                .a = clearColorValue.w(),
            },
        .writesDepth = false,
    });
  }
  push_command(CommandType::SetViewport, Command::Data{.setViewport = g_cachedViewport});
  push_command(CommandType::SetScissor, Command::Data{.setScissor = g_cachedScissor});
}

bool current_pass_clear_pending() noexcept {
  if (g_recordingFrame == nullptr || g_currentRenderPass >= g_recordingFrame->renderPasses.size()) return false;
  const auto& pass = g_recordingFrame->renderPasses[g_currentRenderPass];
  return !pass.sealed && pass.clearColor && pass.colorLoadOp == wgpu::LoadOp::Undefined && !pass.hasDraws;
}

void fold_into_pass_clear(const Vec4<float>& color, bool writeColor, bool writeAlpha) noexcept {
  if (!current_pass_clear_pending()) return;
  auto& pass = g_recordingFrame->renderPasses[g_currentRenderPass];
  if (writeColor) {
    pass.clearColorValue.x() = color.x();
    pass.clearColorValue.y() = color.y();
    pass.clearColorValue.z() = color.z();
  }
  if (writeAlpha) pass.clearColorValue.w() = color.w();
#ifndef AURORA_PLAYER_BUILD
  ++pass.clearFolds;
#endif
  if (g_retainRecording && g_retainSuppress == 0) {
    RetainedOp op;
    op.foldClear = true;
    op.clearColor = writeColor;
    op.clearAlpha = writeAlpha;
    op.clearColorValue = color;
    (*g_retainedCur).ops.push_back(op);
  }
}

static size_t count_palette_convs(const FramePacket& frame) {
  size_t n = 0;
  for (const auto& pass : frame.renderPasses) n += pass.paletteConvs.size() + pass.textureUpscales.size();
  return n;
}

void retained_invalidate() noexcept {
  for (auto& slot : g_retainedSlots) slot.valid = false;
}
void retained_select(size_t slot) noexcept { g_retainedCur = &g_retainedSlots[slot < RetainedSlots ? slot : 0]; }
void retained_note_external_state() noexcept {
  for (auto& slot : g_retainedSlots) slot.valid = false;
  if (g_retainRecording) g_retainTainted = true;
}

void retained_allow_custom_draws(bool allow) noexcept { g_retainAllowCustom = allow; }

bool retained_begin_record() noexcept {
  (*g_retainedCur).valid = false;
  g_retainRecording = false;
  // [MP6] Temporal upscalers: every replay has its own jitter and motion, so
  // reusing a recorded one would repeat stale projections.
  if (g_recordingFrame == nullptr || g_currentRenderPass == UINT32_MAX || g_inOffscreen || retained_motion_blocked())
    return retained_refuse(0);
  auto& frame = current_frame_packet();
  const auto& pass = frame.renderPasses[g_currentRenderPass];
  (*g_retainedCur).ops.clear();
  (*g_retainedCur).bindGroups.clear();
  (*g_retainedCur).arrays.clear();
  (*g_retainedCur).startPass = g_currentRenderPass;
  (*g_retainedCur).startPassCount = frame.renderPasses.size();
  (*g_retainedCur).startCommandCount = pass.commands.size();
  (*g_retainedCur).targetSize = pass.targetSize;
  (*g_retainedCur).msaaSamples = pass.msaaSamples;
  (*g_retainedCur).materialPass = recording_material_pass();
  (*g_retainedCur).motion = upscale::frame_motion();
  (*g_retainedCur).motionPass = recording_motion_pass();
  (*g_retainedCur).startViewport = g_cachedViewport;
  (*g_retainedCur).startScissor = g_cachedScissor;
  (*g_retainedCur).start = current_high_water(frame);
  (*g_retainedCur).textureCopies = frame.textureCopies.size();
  (*g_retainedCur).encoderTasks = frame.encoderTasks.size();
  (*g_retainedCur).paletteConvs = count_palette_convs(frame);
  (*g_retainedCur).drawCalls = g_drawCallCount;
#ifndef AURORA_PLAYER_BUILD
  (*g_retainedCur).mergedDrawCalls = g_mergedDrawCallCount;
#endif
  ByteBuffer* mapped[4] = {&frame.verts.prefix, &frame.uniforms.prefix, &frame.indices.prefix, &frame.storage.prefix};
  const uint32_t starts[] = {(*g_retainedCur).start.verts, (*g_retainedCur).start.uniforms,
                             (*g_retainedCur).start.indices, (*g_retainedCur).start.storage};
  for (size_t i = 0; i < 4; ++i) {
    // Same offsets as the mapped buffer; the bytes before the region are never read.
    auto& host = g_retainHost[i];
    host.clear();
    const size_t start = starts[i];
    if (start != 0) host.append_uninitialized(start);
    std::swap(host, *mapped[i]);
  }
  g_retainRecording = true;
  g_retainTainted = false;
  return true;
}

// Restore the frame buffers and append the region at its original offsets.
static void retained_restore_buffers(FramePacket& frame) {
  const auto restore_stream = [](FrameStream& stream, ByteBuffer& host, size_t nativeCapacity) {
    std::swap(host, stream.prefix);
    const size_t from = frame_stream_size(stream);
    if (host.size() > from) append_frame_stream(stream, host.data() + from, host.size() - from, 0, nativeCapacity);
  };
  restore_stream(frame.verts, g_retainHost[0], VertexStagingSize);
  restore_stream(frame.uniforms, g_retainHost[1], UniformStagingSize);
  restore_stream(frame.indices, g_retainHost[2], IndexBufferSize);
  restore_stream(frame.storage, g_retainHost[3], StorageBufferSize);
}

static void copy_region(std::vector<uint8_t>& out, const ByteBuffer& buf, uint32_t from, uint32_t to) {
  if (to <= from) {
    out.clear();
    return;
  }
  out.assign(buf.data() + from, buf.data() + to);
}

// MP6_RETAIN_WHY=1: why recordings are refused (diagnostics).
static bool retained_refuse(int why) noexcept {
#ifndef AURORA_PLAYER_BUILD
  static const bool on = [] {
    const char* env = std::getenv("MP6_RETAIN_WHY");
    return env != nullptr && env[0] == '1';
  }();
  if (!on) return false;
  static uint64_t counts[8]{}, total = 0;
  ++counts[why & 7];
  if (++total % 1000 == 0) {
    std::fprintf(stderr, "[MP6-RETAIN-WHY] begin=%llu taint=%llu work=%llu passes=%llu consumer=%llu ops=%llu\n",
                 (unsigned long long)counts[0], (unsigned long long)counts[1], (unsigned long long)counts[2],
                 (unsigned long long)counts[3], (unsigned long long)counts[4], (unsigned long long)counts[5]);
  }
#endif
  return false;
}

bool retained_end_record() noexcept {
  if (!g_retainRecording) return false;
  if (g_recordingFrame == nullptr) {
    g_retainRecording = false;
    return false;
  }
  auto& frame = current_frame_packet();
  const auto end = current_high_water(frame);
  g_retainRecording = false;
  retained_restore_buffers(frame);
  if (g_retainTainted || g_currentRenderPass == UINT32_MAX || g_inOffscreen) {
    return retained_refuse(1);
  }
  size_t copyClears = 0;
  for (const auto& op : (*g_retainedCur).ops) copyClears += op.copyClear ? 1 : 0;
  if (frame.textureCopies.size() != (*g_retainedCur).textureCopies ||
      frame.encoderTasks.size() != (*g_retainedCur).encoderTasks ||
      count_palette_convs(frame) != (*g_retainedCur).paletteConvs ||
      end.textureUpload != (*g_retainedCur).start.textureUpload ||
      end.textureUploadCount != (*g_retainedCur).start.textureUploadCount) {
    return retained_refuse(2);
  }
  if (frame.renderPasses.size() != (*g_retainedCur).startPassCount + copyClears ||
      g_currentRenderPass != (*g_retainedCur).startPass + copyClears) {
    return retained_refuse(3);
  }
  for (size_t i = (*g_retainedCur).startPass; i < frame.renderPasses.size(); ++i) {
    if (frame.renderPasses[i].has_consumer()) return retained_refuse(4);
  }
  for (auto& op : (*g_retainedCur).ops) {
    if (op.copyClear || op.foldClear) continue;
    if (op.pass >= frame.renderPasses.size() || op.index >= frame.renderPasses[op.pass].commands.size()) return retained_refuse(5);
    const auto& cmd = frame.renderPasses[op.pass].commands[op.index];
    if (cmd.type != op.type) return retained_refuse(5);
    // Copied now, not at push time: a later draw may have merged into it.
    op.data = cmd.data;
    if (cmd.type == CommandType::Draw && cmd.data.draw.type == ShaderType::GX &&
        cmd.data.draw.gx.bindGroups.textureBindGroup) {
      (*g_retainedCur).bindGroups.push_back(cmd.data.draw.gx.bindGroups.textureBindGroup);
    }
  }
  std::sort((*g_retainedCur).bindGroups.begin(), (*g_retainedCur).bindGroups.end());
  (*g_retainedCur).bindGroups.erase(std::unique((*g_retainedCur).bindGroups.begin(), (*g_retainedCur).bindGroups.end()),
                              (*g_retainedCur).bindGroups.end());
  (*g_retainedCur).end = end;
  (*g_retainedCur).endViewport = g_cachedViewport;
  (*g_retainedCur).endScissor = g_cachedScissor;
  (*g_retainedCur).drawCalls = g_drawCallCount - (*g_retainedCur).drawCalls;
#ifndef AURORA_PLAYER_BUILD
  (*g_retainedCur).mergedDrawCalls = g_mergedDrawCallCount - (*g_retainedCur).mergedDrawCalls;
#endif
  copy_region((*g_retainedCur).verts, g_retainHost[0], (*g_retainedCur).start.verts, end.verts);
  copy_region((*g_retainedCur).uniforms, g_retainHost[1], (*g_retainedCur).start.uniforms, end.uniforms);
  copy_region((*g_retainedCur).indices, g_retainHost[2], (*g_retainedCur).start.indices, end.indices);
  copy_region((*g_retainedCur).storage, g_retainHost[3], (*g_retainedCur).start.storage, end.storage);
  (*g_retainedCur).valid = true;
  return true;
}

// [MP6] A storage upload made while a region is recorded: reuse reads the
// same host bytes again (retained_reuse).
static bool g_retainSkipStorage = false;
static void retained_note_storage(const uint8_t* data, size_t length, const Range& range) {
  if (g_retainRecording && !g_retainSkipStorage && length != 0) {
    (*g_retainedCur).arrays.push_back({data, static_cast<uint32_t>(length), range.offset});
  }
}
void retained_skip_storage(bool skip) noexcept { g_retainSkipStorage = skip; }

uint8_t* retained_uniform_bytes(uint32_t& base, uint32_t& size) noexcept {
  base = (*g_retainedCur).start.uniforms;
  size = static_cast<uint32_t>((*g_retainedCur).uniforms.size());
  return (*g_retainedCur).uniforms.data();
}

uint8_t* retained_storage_bytes(uint32_t& base, uint32_t& size) noexcept {
  base = (*g_retainedCur).start.storage;
  size = static_cast<uint32_t>((*g_retainedCur).storage.size());
  return (*g_retainedCur).storage.data();
}

bool retained_motion() noexcept { return (*g_retainedCur).motion; }

// [MP6] MP6_FI_RETAINED_MOTION=0: no retained replay while motion vectors are
// written (as before reuse could pair them). Temporal upscalers never: every
// frame has its own jitter.
bool retained_motion_blocked() noexcept {
  static const bool allowed = [] {
    const char* env = std::getenv("MP6_FI_RETAINED_MOTION");
    return env == nullptr || env[0] != '0';
  }();
  return upscale::frame_temporal() || (upscale::frame_motion() && !allowed);
}

static RetainedRegion g_retainedSnapshot;

// The uploaded arrays as they are now, not as the recording saw them.
static bool retained_refresh_arrays() noexcept {
  for (auto& array : (*g_retainedCur).arrays) {
    const size_t at = size_t(array.offset) - (*g_retainedCur).start.storage;
    if (array.offset < (*g_retainedCur).start.storage || at > (*g_retainedCur).storage.size() ||
        array.size > (*g_retainedCur).storage.size() - at) {
      return false;
    }
    // Compared before it is copied: an array nobody rewrote (most are static
    // geometry) costs a read instead of a write, and keeps its draws' boxes.
    uint8_t* bytes = (*g_retainedCur).storage.data() + at;
    if (std::memcmp(bytes, array.data, array.size) != 0) {
      std::memcpy(bytes, array.data, array.size);
      array.changed = true;
    }
  }
  return true;
}

// What a reuse would emit now.
void retained_snapshot() noexcept {
  retained_refresh_arrays();
  g_retainedSnapshot = (*g_retainedCur);
}

// compareBounds: false when the region re-reads blended arrays on reuse; its
// boxes are then not used (retained_reuse) and may differ.
static bool same_command(const RetainedOp& a, const RetainedOp& b, bool compareBounds = true) {
  if (a.copyClear != b.copyClear) return false;
  if (a.copyClear) {
    return a.clearColor == b.clearColor && a.clearAlpha == b.clearAlpha && a.clearDepth == b.clearDepth &&
           std::memcmp(&a.clearColorValue, &b.clearColorValue, sizeof(a.clearColorValue)) == 0 &&
           a.clearDepthValue == b.clearDepthValue;
  }
  if (a.type != b.type) return false;
  switch (a.type) {
  case CommandType::SetViewport:
    return a.data.setViewport == b.data.setViewport;
  case CommandType::SetScissor:
    return a.data.setScissor == b.data.setScissor;
  case CommandType::Draw: {
    const auto& x = a.data.draw;
    const auto& y = b.data.draw;
    if (x.type != y.type) return false;
    if (x.type == ShaderType::GX) {
      const auto& p = x.gx;
      const auto& q = y.gx;
      return p.pipeline == q.pipeline && p.vertRange.offset == q.vertRange.offset &&
             p.vertRange.size == q.vertRange.size && p.idxRange.offset == q.idxRange.offset &&
             p.idxRange.size == q.idxRange.size && p.uniformRange.offset == q.uniformRange.offset &&
             p.uniformRange.size == q.uniformRange.size && p.vtxCount == q.vtxCount &&
             p.indexCount == q.indexCount && p.instanceCount == q.instanceCount &&
             p.bindGroups.textureBindGroup == q.bindGroups.textureBindGroup && p.dstAlpha == q.dstAlpha &&
             p.vtxFmt == q.vtxFmt && p.mergeable == q.mergeable &&
             // A draw keeps its box only while every piece so far was off
             // screen, so whether it has one follows the pose. Without one it
             // is drawn uncut on reuse, with one it is tested again there:
             // both are right. Boxes on both sides must match.
             (!compareBounds || !p.positionBounds.count || !q.positionBounds.count ||
              (p.positionBounds == q.positionBounds && p.clipMatrixOffset == q.clipMatrixOffset));
    }
    if (x.type == ShaderType::Clear) {
      return x.clear.pipeline == y.clear.pipeline &&
             std::memcmp(&x.clear.color, &y.clear.color, sizeof(x.clear.color)) == 0;
    }
    return false;
  }
  default:
    return false;
  }
}

uint32_t g_retainedFirstUniformDiff = UINT32_MAX;
uint32_t retained_first_uniform_diff() noexcept { return g_retainedFirstUniformDiff; }
bool retained_uniform_words(uint32_t at, uint32_t& reused, uint32_t& decoded) noexcept {
  const auto read = [at](const RetainedRegion& r, uint32_t& out) {
    if (at < r.start.uniforms || at - r.start.uniforms + 4 > r.uniforms.size()) return false;
    std::memcpy(&out, r.uniforms.data() + (at - r.start.uniforms), 4);
    return true;
  };
  return read(g_retainedSnapshot, reused) && read(*g_retainedCur, decoded);
}

const char* retained_compare_snapshot() noexcept {
  g_retainedFirstUniformDiff = UINT32_MAX;
  const auto& a = g_retainedSnapshot;
  const auto& b = (*g_retainedCur);
  if (!b.valid) return "fresh decode was not recordable";
  if (a.ops.size() != b.ops.size()) return "command count";
  for (size_t i = 0; i < a.ops.size(); ++i) {
    if (!same_command(a.ops[i], b.ops[i], b.arrays.empty())) {
      static char buf[256];
      const auto& x = a.ops[i];
      const auto& y = b.ops[i];
      if (!x.copyClear && !y.copyClear && x.type == CommandType::Draw && y.type == CommandType::Draw &&
          x.data.draw.type == ShaderType::GX && y.data.draw.type == ShaderType::GX) {
        const auto& p = x.data.draw.gx;
        const auto& q = y.data.draw.gx;
        std::snprintf(buf, sizeof buf,
                      "command contents (op %zu of %zu, GX draw: pipe %d vert %d/%d idx %d/%d uni %d/%d cnt %d/%d tex %d "
                      "bounds %d clip %d merge %d)",
                      i, a.ops.size(), p.pipeline != q.pipeline, p.vertRange.offset != q.vertRange.offset,
                      p.vertRange.size != q.vertRange.size, p.idxRange.offset != q.idxRange.offset,
                      p.idxRange.size != q.idxRange.size, p.uniformRange.offset != q.uniformRange.offset,
                      p.uniformRange.size != q.uniformRange.size, p.vtxCount != q.vtxCount,
                      p.indexCount != q.indexCount, p.bindGroups.textureBindGroup != q.bindGroups.textureBindGroup,
                      !(p.positionBounds == q.positionBounds), p.clipMatrixOffset != q.clipMatrixOffset,
                      p.mergeable != q.mergeable);
      } else {
        std::snprintf(buf, sizeof buf, "command contents (op %zu of %zu, type %d/%d copyClear %d/%d)", i,
                      a.ops.size(), int(x.type), int(y.type), int(x.copyClear), int(y.copyClear));
      }
      return buf;
    }
  }
  if (a.verts != b.verts) return "vertex bytes";
  if (a.indices != b.indices) return "index bytes";
  if (a.storage != b.storage) return "storage bytes";
  if (a.uniforms.size() != b.uniforms.size()) return "uniform size";
  if (a.uniforms != b.uniforms) {
    static char buf[160];
    size_t i = 0;
    while (a.uniforms[i] == b.uniforms[i]) ++i;
    g_retainedFirstUniformDiff = b.start.uniforms + static_cast<uint32_t>(i);
    std::snprintf(buf, sizeof(buf), "uniform bytes (first at region offset %zu of %zu)", i, a.uniforms.size());
    return buf;
  }
  if (!(a.endViewport == b.endViewport) || !(a.endScissor == b.endScissor)) return "end viewport/scissor";
#ifndef AURORA_PLAYER_BUILD
  if (a.drawCalls != b.drawCalls || a.mergedDrawCalls != b.mergedDrawCalls) return "draw counts";
#else
  if (a.drawCalls != b.drawCalls) return "draw counts";
#endif
  return nullptr;
}

bool retained_can_reuse() noexcept {
  if (!(*g_retainedCur).valid || g_recordingFrame == nullptr || g_inOffscreen || retained_motion_blocked() ||
      (*g_retainedCur).motion != upscale::frame_motion() || g_currentRenderPass != (*g_retainedCur).startPass) {
    return false;
  }
  const auto& frame = current_frame_packet();
  if (frame.renderPasses.size() != (*g_retainedCur).startPassCount) return false;
  const auto& pass = frame.renderPasses[g_currentRenderPass];
  const auto now = current_high_water(frame);
  return pass.commands.size() == (*g_retainedCur).startCommandCount && pass.msaaSamples == (*g_retainedCur).msaaSamples &&
         recording_material_pass() == (*g_retainedCur).materialPass &&
         recording_motion_pass() == (*g_retainedCur).motionPass &&
         pass.targetSize.width == (*g_retainedCur).targetSize.width &&
         pass.targetSize.height == (*g_retainedCur).targetSize.height && g_cachedViewport == (*g_retainedCur).startViewport &&
         g_cachedScissor == (*g_retainedCur).startScissor && now.verts == (*g_retainedCur).start.verts &&
         now.uniforms == (*g_retainedCur).start.uniforms && now.indices == (*g_retainedCur).start.indices &&
         now.storage == (*g_retainedCur).start.storage;
}

#ifndef AURORA_PLAYER_BUILD
// [MP6] MP6_RETAIN_SIZES=1: average bytes a reuse copies (diagnostics).
static void retained_size_census(const RetainedRegion& r) noexcept {
  static const bool on = [] {
    const char* env = std::getenv("MP6_RETAIN_SIZES");
    return env != nullptr && env[0] == '1';
  }();
  if (!on) return;
  static uint64_t n = 0, verts = 0, uniforms = 0, indices = 0, storage = 0, arrays = 0, ops = 0;
  ++n;
  verts += r.verts.size();
  uniforms += r.uniforms.size();
  indices += r.indices.size();
  storage += r.storage.size();
  for (const auto& a : r.arrays) arrays += a.size;
  ops += r.ops.size();
  if (n % 20000 == 0) {
    std::fprintf(stderr, "[MP6-RETAIN-SIZES] reuses=%llu avg bytes: verts %llu uniforms %llu indices %llu storage %llu "
                 "(arrays re-read %llu) ops %llu\n",
                 (unsigned long long)n, (unsigned long long)(verts / n), (unsigned long long)(uniforms / n),
                 (unsigned long long)(indices / n), (unsigned long long)(storage / n), (unsigned long long)(arrays / n),
                 (unsigned long long)(ops / n));
  }
}
#endif

bool retained_reuse() noexcept {
  if (!retained_can_reuse()) return false;
#ifndef AURORA_PLAYER_BUILD
  retained_size_census(*g_retainedCur);
#endif
  auto& frame = current_frame_packet();
  // Byte offsets match the recording exactly (checked above), so every Range
  // and every offset baked into the uniforms stays valid as recorded.
  if (!retained_refresh_arrays()) return false;
  append_frame_stream(frame.verts, (*g_retainedCur).verts.data(), (*g_retainedCur).verts.size(), 0, VertexStagingSize);
  append_frame_stream(frame.uniforms, (*g_retainedCur).uniforms.data(), (*g_retainedCur).uniforms.size(), 0, UniformStagingSize);
  append_frame_stream(frame.indices, (*g_retainedCur).indices.data(), (*g_retainedCur).indices.size(), 0, IndexBufferSize);
  append_frame_stream(frame.storage, (*g_retainedCur).storage.data(), (*g_retainedCur).storage.size(), 0, StorageBufferSize);
#ifndef AURORA_PLAYER_BUILD
  const auto drawCalls = g_drawCallCount, mergedDrawCalls = g_mergedDrawCallCount;
#else
  const auto drawCalls = g_drawCallCount;
#endif
  // [MP6] A region that re-reads arrays (frame interpolation blends skinned
  // and morphed ones for every frame) drew them at other positions when it
  // was recorded: its boxes may be stale, so its draws are not culled by them.
  // A draw's box is still exact when its positions did not move: all its
  // arrays are resident (DrawData::resident 2: static geometry), or its
  // position array is one of the region's that has not changed since the
  // recording (retained_refresh_arrays). The rule was per region: one skinned
  // character in a camera's region left that camera's whole scene unculled
  // (m606 split screen: ~830 of ~1190 draws a frame drew nothing; the board:
  // ~340 of ~560). MP6_RETAIN_RESIDENT_CULL=0: the old rule.
  static const bool residentCull = [] {
    const char* env = std::getenv("MP6_RETAIN_RESIDENT_CULL");
    return env == nullptr || env[0] != '0';
  }();
  const bool boxesCurrent = (*g_retainedCur).arrays.empty();
  const auto boxCurrent = [&](const gx::DrawData& draw) {
    if (boxesCurrent) return true;
    if (!residentCull) return false;
    if (draw.resident == 2) return true;
    // The position array's storage offset leads the uniform's array offsets.
    const size_t at = size_t(draw.uniformRange.offset) - (*g_retainedCur).start.uniforms + 32;
    uint32_t position = 0;
    if (draw.uniformRange.offset < (*g_retainedCur).start.uniforms || at > (*g_retainedCur).uniforms.size() ||
        (*g_retainedCur).uniforms.size() - at < sizeof(position))
      return false;
    std::memcpy(&position, (*g_retainedCur).uniforms.data() + at, sizeof(position));
    for (const auto& array : (*g_retainedCur).arrays) {
      if (position >= array.offset && position - array.offset < array.size) return !array.changed;
    }
    return false;
  };
  auto viewport = (*g_retainedCur).startViewport;
  auto scissor = (*g_retainedCur).startScissor;
  for (const auto& op : (*g_retainedCur).ops) {
    if (op.copyClear) {
      replay_copy_clear(op.clearColor, op.clearAlpha, op.clearDepth, op.clearColorValue, op.clearDepthValue);
    } else if (op.foldClear) {
      // The recording proved the fold; gx re-proved its geometry for this
      // stream's matrices before the region was reused (retained_folds_hold).
      fold_into_pass_clear(op.clearColorValue, op.clearColor, op.clearAlpha);
    } else if (op.type == CommandType::Draw && op.data.draw.type == ShaderType::GX &&
               op.data.draw.gx.positionBounds.count) {
      auto data = op.data;
      auto& draw = data.draw.gx;
      draw.clipRejected = false;
      // Retained replay has already patched the pose in this CPU buffer.
      const size_t base = size_t(draw.uniformRange.offset) + draw.clipMatrixOffset;
      std::array<float, 28> matrices;
      if (gx_position_cull_enabled() && base >= (*g_retainedCur).start.uniforms &&
          base - (*g_retainedCur).start.uniforms <= (*g_retainedCur).uniforms.size() &&
          sizeof(matrices) <= (*g_retainedCur).uniforms.size() - (base - (*g_retainedCur).start.uniforms) &&
          boxCurrent(draw)) {
        std::memcpy(matrices.data(), (*g_retainedCur).uniforms.data() + (base - (*g_retainedCur).start.uniforms), sizeof(matrices));
        draw.clipRejected = gx_certified_frustum_reject(draw.positionBounds, matrices, viewport, scissor, nullptr);
      }
      push_command(op.type, data);
    } else {
      if (op.type == CommandType::SetViewport) viewport = op.data.setViewport;
      if (op.type == CommandType::SetScissor) scissor = op.data.setScissor;
      push_command(op.type, op.data);
    }
  }
  g_drawCallCount = drawCalls + (*g_retainedCur).drawCalls;
#ifndef AURORA_PLAYER_BUILD
  g_mergedDrawCallCount = mergedDrawCalls + (*g_retainedCur).mergedDrawCalls;
#endif
  g_cachedViewport = (*g_retainedCur).endViewport;
  g_cachedScissor = (*g_retainedCur).endScissor;
  {
    // Keep the region's texture bind groups as fresh as the decode that
    // produced them would have (bind_group_ref refreshes lastUsedFrame).
    std::lock_guard lock{g_bindGroupCacheMutex};
    for (const auto id : (*g_retainedCur).bindGroups) {
      const auto it = g_cachedBindGroups.find(id);
      if (it != g_cachedBindGroups.end()) it->second.lastUsedFrame = g_frameIndex;
    }
  }
  return true;
}

void queue_palette_conv(tex_palette_conv::ConvRequest req) {
  auto& renderPass = current_render_passes()[g_currentRenderPass];
  ASSERT(!renderPass.sealed, "Attempted to append palette conversion to sealed render pass {}", g_currentRenderPass);
  renderPass.paletteConvs.push_back(std::move(req));
}

void queue_texture_upscale(tex_upscale::Request req) {
  auto& renderPass = current_render_passes()[g_currentRenderPass];
  ASSERT(!renderPass.sealed, "Attempted to append texture upscale to sealed render pass {}", g_currentRenderPass);
  renderPass.textureUpscales.push_back(std::move(req));
}

bool is_offscreen() noexcept { return g_inOffscreen; }

uint32_t get_sample_count() noexcept {
  CHECK(g_currentRenderPass != UINT32_MAX, "get_sample_count called outside of a frame");
  return current_render_passes()[g_currentRenderPass].msaaSamples;
}

void clear_offscreen_cache() { g_offscreenCache.clear(); }

void clear_caches() noexcept {
  clear_offscreen_cache();
  g_passSnapshots = {};
  g_snapshotPassDepth = {};
  g_coverageSeed = {};
  gx::clear_bind_group_memo();
  std::lock_guard lock{g_bindGroupCacheMutex};
  g_cachedBindGroups.clear();
}

wgpu::Device device() noexcept { return g_device; }

wgpu::Queue queue() noexcept { return g_queue; }

wgpu::TextureFormat color_format() noexcept { return webgpu::g_graphicsConfig.surfaceConfiguration.format; }

wgpu::TextureFormat depth_format() noexcept { return webgpu::g_graphicsConfig.depthFormat; }

uint32_t sample_count() noexcept { return webgpu::g_graphicsConfig.msaaSamples; }

bool uses_reversed_z() noexcept { return gx::UseReversedZ; }

DrawTypeId register_draw_type(const DrawTypeDescriptor& desc) {
  if (desc.draw == nullptr) {
    Log.warn("register_draw_type: draw callback is null");
    return InvalidDrawType;
  }

  std::lock_guard lock{g_runtimeDrawTypeMutex};
  uint32_t idx;
  if (!g_freeDrawTypeSlots.empty()) {
    idx = g_freeDrawTypeSlots.back();
    g_freeDrawTypeSlots.pop_back();
  } else {
    idx = static_cast<uint32_t>(g_runtimeDrawTypes.size());
    g_runtimeDrawTypes.emplace_back();
  }
  auto& slot = g_runtimeDrawTypes[idx];
#ifndef AURORA_PLAYER_BUILD
  slot.label = desc.label != nullptr ? desc.label : "";
#endif
  slot.draw = desc.draw;
  slot.userdata = desc.userdata;
  slot.depthFree = desc.depthFree;
  return make_draw_type_id(idx, slot.generation);
}

void unregister_draw_type(DrawTypeId type) noexcept {
  std::lock_guard lock{g_runtimeDrawTypeMutex};
  if (find_runtime_draw_type(type) == nullptr) {
    return;
  }
  const auto idx = draw_type_index(type);
  auto& slot = g_runtimeDrawTypes[idx];
#ifndef AURORA_PLAYER_BUILD
  slot.label.clear();
#endif
  slot.draw = nullptr;
  slot.userdata = nullptr;
  ++slot.generation;
  g_freeDrawTypeSlots.push_back(idx);
}

static bool push_custom_draw_impl(DrawTypeId type, const void* payload, size_t payloadSize, bool frameOutputOnly) {
  if (type == InvalidDrawType) {
    Log.warn("push_custom_draw: invalid draw type");
    return false;
  }
  if (payloadSize > InlineDrawPayloadSize) {
    Log.warn("push_custom_draw: payload size {} exceeds inline payload size {}", payloadSize, InlineDrawPayloadSize);
    return false;
  }
  if (payloadSize > 0 && payload == nullptr) {
    Log.warn("push_custom_draw: non-zero payload size with null payload");
    return false;
  }
  bool depthFree = false;
  {
    std::lock_guard lock{g_runtimeDrawTypeMutex};
    const auto* slot = find_runtime_draw_type(type);
    if (slot == nullptr) {
      Log.warn("push_custom_draw: unregistered draw type {:#x}", type);
      return false;
    }
    depthFree = slot->depthFree;
  }

  gx::fifo::drain();

  if (g_recordingFrame == nullptr || g_currentRenderPass == UINT32_MAX) {
    Log.warn("push_custom_draw: called outside an active render pass");
    return false;
  }
  if (!frameOutputOnly) preserve_efb_output();

  CustomDrawCommand draw{};
  draw.type = type;
  draw.payloadSize = static_cast<uint32_t>(payloadSize);
  if (payloadSize > 0) {
    std::memcpy(draw.payload.data(), payload, payloadSize);
  }
  push_command(CommandType::CustomDraw, Command::Data{.customDraw = draw});
  if (!depthFree) current_render_passes()[g_currentRenderPass].depthTested = true;
  ++g_drawCallCount;
  return true;
}

bool push_custom_draw(DrawTypeId type, const void* payload, size_t payloadSize) {
  return push_custom_draw_impl(type, payload, payloadSize, false);
}

bool push_frame_effect_draw(DrawTypeId type, const void* payload, size_t payloadSize) {
  return push_custom_draw_impl(type, payload, payloadSize, true);
}

static const OffscreenCacheEntry& get_offscreen_textures(uint32_t width, uint32_t height, bool maskOnly = false) {
  const OffscreenCacheKey key{width, height};
  if (!g_offscreenCache.contains(key) && g_offscreenCache.size() >= MP6_OFFSCREEN_CACHE_MAX) {
    auto lru = g_offscreenCache.begin();
    for (auto it = g_offscreenCache.begin(); it != g_offscreenCache.end(); ++it) {
      if (it->second.lastUse < lru->second.lastUse) lru = it;
    }
    g_offscreenCache.erase(lru);
  }
  auto& entry = g_offscreenCache[key];
  entry.lastUse = ++g_offscreenClock;
  if (maskOnly ? entry.mask.texture : entry.color.texture) return entry;

  const wgpu::Extent3D size{width, height, 1};
  const auto create = [&](const char* label, auto format, wgpu::TextureUsage usage) {
    const wgpu::TextureDescriptor desc{
        .label = label,
        .usage = wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::TextureBinding | usage,
        .dimension = wgpu::TextureDimension::e2D,
        .size = size,
        .format = format,
        .mipLevelCount = 1,
        .sampleCount = 1,
    };
    auto texture = g_device.CreateTexture(&desc);
    auto view = texture.CreateView();
    return webgpu::TextureWithSampler{
        .texture = std::move(texture), .view = std::move(view), .size = size, .format = format};
  };
  if (maskOnly) {
    entry.mask = create("Shadow red", wgpu::TextureFormat::R8Unorm, wgpu::TextureUsage::None);
  } else {
    entry.color = create("Offscreen Color", webgpu::g_graphicsConfig.surfaceConfiguration.format,
                         wgpu::TextureUsage::CopySrc | wgpu::TextureUsage::CopyDst);
    entry.depth = create("Offscreen Depth", webgpu::g_graphicsConfig.depthFormat, wgpu::TextureUsage::None);
  }
  return entry;
}

// The target size is known when GX opens a framebuffer, but the last draw
// and the copy determine which channels actually survive. Collect the GX
// configurations on the recording thread until we seal this pass. A hook,
// a depth read or a partial clear can still require the ordinary attachments.
struct OffscreenPipeline {
  gx::PipelineConfig config;
  bool uber;
  PipelineRef ordinary = 0;
  OffscreenPipeline(const gx::PipelineConfig& key, bool useUber) : config(key), uber(useUber) {}
};
static struct {
  bool recording = false;
  uint64_t id = 0;
  absl::flat_hash_map<PipelineRef, OffscreenPipeline> pipelines;
  std::vector<WGPUTexture> inputs;
} g_shadowPass;

static bool begin_shadow_candidate() {
  static const bool enabled = [] {
    const char* env = std::getenv("MP6_SHADOW_R8_TARGET");
    return env == nullptr || env[0] != '0';
  }();
  const auto format = webgpu::g_graphicsConfig.surfaceConfiguration.format;
  // R8 must have the same quantization and blend space as the red channel.
  g_shadowPass.recording = enabled && (format == wgpu::TextureFormat::BGRA8Unorm ||
                                      format == wgpu::TextureFormat::RGBA8Unorm);
  g_shadowPass.pipelines.clear();
  g_shadowPass.inputs.clear();
  if (g_shadowPass.recording) ++g_shadowPass.id;
  return g_shadowPass.recording;
}

uint64_t gx_mask_pass_id() noexcept {
  // Each candidate needs its own fallback map, even if it happens to
  // begin with exactly the same configuration as the preceding pass.
  return g_inOffscreen && g_shadowPass.recording ? g_shadowPass.id : 0;
}

void note_offscreen_input(WGPUTexture texture) {
  if (g_shadowPass.recording) g_shadowPass.inputs.push_back(texture);
}

static bool shadow_draw_supported(const gx::PipelineConfig& config) {
  // The source's shader alpha is available for blending into R8. Destination
  // alpha, depth and all other attachments must be irrelevant.
  return config.msaaSamples == 1 && !config.depthCompare && config.colorUpdate &&
         !config.shaderConfig.motionVectors && !config.shaderConfig.materialMode &&
         !config.shaderConfig.perPixelLighting && config.dstAlpha == UINT32_MAX &&
         (config.blendMode == GX_BM_NONE || (config.blendMode == GX_BM_BLEND &&
          config.blendFacSrc == GX_BL_SRCALPHA && config.blendFacDst == GX_BL_INVSRCALPHA));
}

PipelineRef offscreen_gx_pipeline(const gx::PipelineConfig& config, gx::ShaderInfo& info, bool& uber) {
  if (!g_shadowPass.recording || !shadow_draw_supported(config)) return find_gx_pipeline(config, info, uber);
  auto mask = config;
  mask.shadowMask = 1;
  const auto ref = find_gx_pipeline(mask, info, uber);
  g_shadowPass.pipelines.try_emplace(ref, config, uber);
  return ref;
}

static bool can_render_shadow_mask(const RenderPass& pass) {
  if (!g_shadowPass.recording || !pass.independentCopy || !pass.resolveTarget ||
      pass.resolveFormat != GX_CTF_R8 || pass.msaaSamples != 1 || !pass.clearColor || !pass.clearDepth ||
      pass.depthTested || pass.depthWritten || pass.hasStencil || pass.customDraws ||
      pass.captureDepthSnapshot || pass.snapshotColorDst || pass.snapshotDepthDst || pass.outputSnapshot ||
      pass.resolveView || pass.colorSnapshotTarget) return false;
  for (const auto& cmd : pass.commands) {
    if (cmd.type == CommandType::Draw && (cmd.data.draw.type != ShaderType::GX ||
        !g_shadowPass.pipelines.contains(cmd.data.draw.gx.pipeline))) return false;
  }
  return true;
}

static bool can_render_shadow_in_place(const RenderPass& pass) {
  const auto& target = *pass.resolveTarget;
  const auto& rect = pass.resolveRect;
  return target.generatedMips && target.format == wgpu::TextureFormat::R8Unorm &&
         !rect.x && !rect.y && rect.width == static_cast<int32_t>(pass.targetSize.width) &&
         rect.height == static_cast<int32_t>(pass.targetSize.height) &&
         target.size.width == pass.targetSize.width && target.size.height == pass.targetSize.height &&
         std::find(g_shadowPass.inputs.begin(), g_shadowPass.inputs.end(), target.texture.Get()) == g_shadowPass.inputs.end();
}

static uint8_t* frame_stream_data(FrameStream& stream, uint32_t offset, uint32_t size) noexcept;

// Every filter target is cleared to zero. For black-cleared R8 masks only
// the caster footprints and the filter's support can produce nonzero red.
// Keep the full-size textures, viewport and sampling coordinates throughout.
static ClipRect shadow_filter_area(const RenderPass& pass) {
  const auto& target = *pass.resolveTarget;
  const int side = int(target.size.width), src = int(pass.targetSize.width);
  if (!target.generatedMips || target.format != wgpu::TextureFormat::R8Unorm || pass.clearColorValue.x() != 0.f ||
      side <= 0 || target.size.height != target.size.width || pass.targetSize.height != pass.targetSize.width ||
      (src != side && src != side * 2) || pass.resolveRect != ClipRect{0, 0, src, src} ||
      !gx_position_cull_enabled()) return {};

  // Cover rasterization, the optional 2:1 bilinear reduction and both axes
  // of the separable blur. Resolve radii come from the integer GX command.
  const int border = 6 + int(std::clamp(pass.resolveSoften, 0.f, 64.f));
  Viewport viewport{};
  ClipRect area{};
  for (const auto& command : pass.commands) {
    if (command.type == CommandType::SetViewport) viewport = command.data.setViewport;
    if (command.type != CommandType::Draw) continue;
    const auto& draw = command.data.draw.gx; // can_render_shadow_mask verified the complete pass
    if (draw.clipRejected) continue;
    std::array<float, 28> matrices;
    if (viewport.left || viewport.top || viewport.width != src || viewport.height != src ||
        !draw.clipMatrixOffset || draw.clipMatrixOffset + sizeof(matrices) > draw.uniformRange.size) return {};
    const auto* data = frame_stream_data(current_frame_packet().uniforms, draw.uniformRange.offset + draw.clipMatrixOffset,
                                         sizeof(matrices));
    if (!data) return {};
    std::memcpy(matrices.data(), data, sizeof(matrices));
    if (!include_shadow_caster(area, draw.positionBounds, matrices, side, border)) return {};
    if (area.width == side && area.height == side) return {};
  }
  // Width zero requests full filtering. An empty shadow needs only a clear.
  return area.width ? area : ClipRect{0, 0, 1, 1};
}

static void materialize_offscreen(RenderPass& pass) {
  pass.deferredOffscreen = false;
  const bool compact = !pass.discardable && can_render_shadow_mask(pass);
  g_shadowPass.recording = false;
  if (pass.discardable) return;
  const auto w = pass.targetSize.width, h = pass.targetSize.height;
  if (compact) {
    pass.filterArea = shadow_filter_area(pass);
    pass.hasDepth = false;
    pass.clearDepth = false;
    if (can_render_shadow_in_place(pass)) {
      // Use only mip zero as an attachment. The ordinary soften and mip
      // passes still run after this pass, before any receiver samples it.
      pass.colorView = pass.resolveTarget->attachmentTextureView;
      pass.directShadow = true;
    } else {
      // Preserve the original supersampling positions and linear downsample.
      const auto& mask = get_offscreen_textures(w, h, true).mask;
      pass.colorView = pass.copySourceView = mask.view;
      pass.copySourceTexture = mask.texture;
    }
    return;
  }
  // A late command needed more than red. Keep each draw's chosen shader
  // layout even if specialization finished while the pass was recording.
  if (!g_shadowPass.pipelines.empty()) {
    for (auto& cmd : pass.commands) {
      if (cmd.type != CommandType::Draw || cmd.data.draw.type != ShaderType::GX) continue;
      auto& ref = cmd.data.draw.gx.pipeline;
      if (auto it = g_shadowPass.pipelines.find(ref); it != g_shadowPass.pipelines.end()) {
        auto& saved = it->second;
        if (!saved.ordinary) saved.ordinary = find_gx_masked_pipeline(saved.config, saved.uber);
        ref = saved.ordinary;
      }
    }
  }
  const auto& targets = get_offscreen_textures(w, h);
  pass.colorView = pass.copySourceView = targets.color.view;
  pass.copySourceTexture = targets.color.texture;
  pass.depthStencilView = pass.copySourceDepthView = targets.depth.view;
}

static void begin_offscreen_target(uint32_t width, uint32_t height, bool snapshotTarget,
                                   const wgpu::TextureView& readOnlyDepth = {}) {
  ZoneScoped;
  CHECK(g_currentRenderPass != UINT32_MAX, "begin_offscreen called outside of a frame");

  // If the current EFB pass has no resolve target, its output is unobservable.
  // Suspend it so that we can resume it after the offscreen pass.
  if (!g_inOffscreen) {
    auto& currentPass = current_render_passes()[g_currentRenderPass];
    if (!currentPass.resolveTarget) {
      g_suspendedEfbPass = std::move(currentPass);
      current_render_passes().pop_back();
      --g_currentRenderPass;
    } else {
      enqueue_pass(current_frame_packet(), g_recordingFrameSlot, g_currentRenderPass);
    }
    g_suspendedEfbViewport = g_cachedViewport;
    g_suspendedEfbScissor = g_cachedScissor;
  }

  // Snapshot targets are exported to the caller immediately. A private GX
  // framebuffer need not allocate anything until we know what reads it.
  const bool defer = !snapshotTarget && begin_shadow_candidate();
  if (snapshotTarget) {
    g_offscreenColor = acquire_pass_snapshot(width, height, true, false).color;
    const auto format = webgpu::g_graphicsConfig.depthFormat;
    if (!readOnlyDepth && (!g_snapshotPassDepth.texture || g_snapshotPassDepth.size.width != width ||
        g_snapshotPassDepth.size.height != height || g_snapshotPassDepth.format != format)) {
      const wgpu::TextureDescriptor desc{
          .label = "Snapshot Pass Depth",
          .usage = wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::TextureBinding,
          .size = {width, height, 1}, .format = format,
      };
      auto texture = g_device.CreateTexture(&desc);
      auto view = texture.CreateView();
      g_snapshotPassDepth = {.texture = std::move(texture), .view = std::move(view),
                             .size = {width, height, 1}, .format = format};
    }
    g_offscreenDepth = readOnlyDepth ? webgpu::TextureWithSampler{} : g_snapshotPassDepth;
  } else if (!defer) {
    auto offscreenEntry = get_offscreen_textures(width, height);
    g_offscreenColor = std::move(offscreenEntry.color);
    g_offscreenDepth = std::move(offscreenEntry.depth);
  }

  // Start a new pass with offscreen targets
  RenderPass newPass{
#ifndef AURORA_PLAYER_BUILD
      .label = pass_label("Offscreen"),
#endif
      .colorView = g_offscreenColor.view,
      .depthStencilView = readOnlyDepth ? readOnlyDepth : g_offscreenDepth.view,
      .copySourceTexture = g_offscreenColor.texture,
      .copySourceView = g_offscreenColor.view,
      .copySourceDepthView = readOnlyDepth ? readOnlyDepth : g_offscreenDepth.view,
      .targetSize = {width, height, 1},
      .msaaSamples = 1,
      .clearColorValue = {0.f, 0.f, 0.f, 0.f},
      .clearDepthValue = gx::UseReversedZ ? 0.f : 1.f,
      .clearColor = true,
      .clearDepth = !readOnlyDepth,
      .hasDepth = true,
      .hasStencil = false,
      .depthReadOnly = bool(readOnlyDepth),
  };
  newPass.colorSnapshotTarget = snapshotTarget;
  newPass.deferredOffscreen = defer;
  current_render_passes().emplace_back(std::move(newPass));
  ++g_currentRenderPass;

  g_inOffscreen = true;

  g_cachedViewport = {0.f, 0.f, static_cast<float>(width), static_cast<float>(height), 0.f, 1.f};
  g_cachedScissor = {0, 0, static_cast<int32_t>(width), static_cast<int32_t>(height)};
  push_command(CommandType::SetViewport, Command::Data{.setViewport = g_cachedViewport});
  push_command(CommandType::SetScissor, Command::Data{.setScissor = g_cachedScissor});
}

void begin_offscreen(uint32_t width, uint32_t height) {
  begin_offscreen_target(width, height, false);
}

void end_offscreen() {
  ZoneScoped;
  CHECK(g_inOffscreen, "end_offscreen called without begin_offscreen");

  // Mark current render pass as discardable if there is no consumer
  auto& offscreenPass = current_render_passes()[g_currentRenderPass];
  offscreenPass.discardable = !offscreenPass.has_consumer();

  // Offscreen depth is cleared on every reuse. Only a depth consumer needs a
  // store; AO's color-only coverage export and ordinary shadow color copies do
  // not. Never discard depth before a requested snapshot/peek/GX depth copy.
  if (!offscreenPass.depthReadOnly && !offscreenPass.snapshotDepthDst &&
      !offscreenPass.captureDepthSnapshot &&
      (!offscreenPass.resolveTarget || !gx::is_depth_format(offscreenPass.resolveFormat))) {
    offscreenPass.depthStoreOp = wgpu::StoreOp::Discard;
  }

  enqueue_pass(current_frame_packet(), g_recordingFrameSlot, g_currentRenderPass);

  g_inOffscreen = false;
  g_offscreenColor = {};
  g_offscreenDepth = {};

  // Resume suspended EFB pass, or start a new one (load existing content)
  if (g_suspendedEfbPass) {
    current_render_passes().emplace_back(std::move(*g_suspendedEfbPass));
    g_suspendedEfbPass.reset();
  } else {
    auto& pass = current_render_passes().emplace_back();
#ifndef AURORA_PLAYER_BUILD
    pass.label = pass_label("EFB");
#endif
    pass.clearColor = false;
    pass.clearDepth = false;
  }
  ++g_currentRenderPass;
  set_efb_targets(current_render_passes()[g_currentRenderPass]);

  g_cachedViewport = g_suspendedEfbViewport;
  g_cachedScissor = g_suspendedEfbScissor;
  push_command(CommandType::SetViewport, Command::Data{.setViewport = g_cachedViewport});
  push_command(CommandType::SetScissor, Command::Data{.setScissor = g_cachedScissor});
}

bool create_pass(uint32_t width, uint32_t height) {
  if (width == 0 || height == 0) {
    Log.warn("create_pass: invalid size {}x{}", width, height);
    return false;
  }

  gx::fifo::drain();

  if (g_recordingFrame == nullptr || g_currentRenderPass == UINT32_MAX) {
    Log.warn("create_pass: called outside an active render pass");
    return false;
  }
  if (g_inOffscreen) {
    Log.warn("create_pass: an offscreen pass is already active (nesting is unsupported)");
    return false;
  }

  begin_offscreen_target(width, height, true);
  return true;
}

bool create_pass_from_efb_depth(BorrowedPassDepth& out) {
  out = {};
  gx::fifo::drain();
  if (g_recordingFrame == nullptr || g_currentRenderPass == UINT32_MAX || g_inOffscreen) {
    return false;
  }
  const auto& pass = current_render_passes()[g_currentRenderPass];
  if (!pass.hasDepth || !pass.copySourceDepthView || !pass.targetSize.width ||
      !pass.targetSize.height || !pass.msaaSamples) {
    return false;
  }
  // Copy values before resolve_pass appends a continuation and invalidates
  // references into the pass vector. Queue order owns the attachment contents:
  // EFB writes, offscreen reads, then resumed EFB writes.
  BorrowedPassDepth source{pass.copySourceDepthView, pass.targetSize.width,
                           pass.targetSize.height, pass.msaaSamples};
  ResolvedTargets unused;
  if (!resolve_pass({.color = false, .depth = false}, unused) ||
      !create_pass(source.width, source.height)) {
    return false;
  }
  out = std::move(source);
  return true;
}

bool create_pass_with_readonly_efb_depth(uint32_t& width, uint32_t& height) {
  width = height = 0;
  gx::fifo::drain();
  if (g_recordingFrame == nullptr || g_currentRenderPass == UINT32_MAX || g_inOffscreen) {
    return false;
  }
  const auto& pass = current_render_passes()[g_currentRenderPass];
  if (!pass.hasDepth || !pass.depthStencilView || !pass.targetSize.width ||
      !pass.targetSize.height || pass.msaaSamples != 1) {
    return false;
  }
  const auto depth = pass.depthStencilView;
  const auto size = pass.targetSize;
  ResolvedTargets unused;
  if (!resolve_pass({.color = false, .depth = false}, unused)) return false;
  // Own the view across continuation creation; queue order preserves its
  // contents until this read-only bracket closes and EFB rendering resumes.
  begin_offscreen_target(size.width, size.height, true, depth);
  width = size.width; height = size.height;
  return true;
}

uint32_t efb_sample_count() noexcept { return webgpu::g_graphicsConfig.msaaSamples; }

void efb_size(uint32_t& width, uint32_t& height) noexcept {
  width = webgpu::g_frameBuffer.size.width;
  height = webgpu::g_frameBuffer.size.height;
}

bool ao_compatibility_mode() noexcept {
#ifdef __ANDROID__
  // 0.4.10 starts on the user's Qualcomm phone but fails with AO on Mali.
  // Keep unverified Android vendors on the previous schedule as well.
  return webgpu::g_adapterInfo.vendorID != 0x5143;
#else
  return false;
#endif
}

uint64_t efb_depth_write_serial() {
  gx::fifo::drain();
  return gx::fifo::efb_depth_write_serial();
}

static ClipRect snapshot_bounds(const ResolveRegion& region, uint32_t width, uint32_t height) {
  const float radius = region.filterRadiusOverTargetHeight;
  if (!std::isfinite(region.left) || !std::isfinite(region.top) ||
      !std::isfinite(region.right) || !std::isfinite(region.bottom) ||
      !std::isfinite(radius) || radius < 0.f ||
      region.right <= region.left || region.bottom <= region.top) {
    return {};
  }
  // Keep the existing filter's adjacent texel and round the edges outward.
  const float pad = std::min(float(std::max(width, height)), 2.f + std::ceil(float(height) * radius));
  const auto edge = [pad](float u, uint32_t extent, bool upper) {
    const float q = u * float(extent);
    return int32_t(std::clamp(upper ? std::ceil(q) + pad : std::floor(q) - pad,
                              0.f, float(extent)));
  };
  const auto x = edge(region.left, width, false);
  const auto y = edge(region.top, height, false);
  const auto w = edge(region.right, width, true) - x;
  const auto h = edge(region.bottom, height, true) - y;
  if (w <= 0 || h <= 0 || (uint32_t(w) == width && uint32_t(h) == height)) {
    return {};
  }
  return {x, y, w, h};
}

bool gx_keep_visible_bounds() noexcept {
  if (!g_inOffscreen) return false;
  if (g_shadowPass.recording) return true;
#ifndef __EMSCRIPTEN__
  const auto& pass = current_render_passes()[g_currentRenderPass];
  return pass.colorSnapshotTarget && pass.customDraws == 1 && !pass.depthReadOnly &&
         !g_retainRecording && gx_position_cull_enabled();
#else
  return false;
#endif
}

static DrawContext::Bounds gx_draw_bounds(const RenderPass& passInfo, FrameStream* uniforms = nullptr);

// Only the latest allocation can return to the pool early. The caller
// has queued the last read of every view from that allocation. An EFB
// continuation may still export its unchanged depth to another consumer.
void retire_effect_snapshot(const wgpu::TextureView& color) {
  auto& pool = g_passSnapshots;
  if (!color || !pool.used || !g_recordingFrame || g_currentRenderPass == UINT32_MAX || g_inOffscreen) return;
  const auto& entry = pool.entries[pool.used - 1];
  if (entry.color.view.Get() != color.Get()) return;
  const auto& pass = current_render_passes()[g_currentRenderPass];
  if (entry.depth.view && entry.depth.view.Get() == pass.unchangedDepthSnapshot.Get()) return;
  pool.consumed = pool.used;
}

static bool resolve_pass_impl(const ResolveDesc& desc, ResolvedTargets& out, const ResolveRegion* region,
                              bool frameOutputOnly, bool openCoverage = false) {
  out = {};
  gx::fifo::drain();

  if (g_recordingFrame == nullptr || g_currentRenderPass == UINT32_MAX) {
    Log.warn("resolve_pass: called outside an active render pass");
    return false;
  }

  bool wantDepth = desc.depth;
  if (wantDepth && !tex_copy_conv::snapshot_depth_supported()) {
    Log.warn("resolve_pass: depth snapshots are unsupported on this device");
    wantDepth = false;
  }

  auto& prevPass = current_render_passes()[g_currentRenderPass];
  const uint32_t width = prevPass.targetSize.width;
  const uint32_t height = prevPass.targetSize.height;
  if (openCoverage && (!ao_compatibility_mode() || !wantDepth || g_inOffscreen || !width || !height ||
                       !prevPass.hasDepth || !prevPass.copySourceDepthView)) return false;
  // The EFB pass reads its inputs before any requested copies or the
  // next coverage pass. A suspended EFB pass has no such guarantee.
  if (!g_inOffscreen && g_passSnapshots.consumed) {
    if (g_passSnapshots.consumed == g_passSnapshots.used) --g_passSnapshots.used;
    g_passSnapshots.consumed = 0;
  }
  const bool reuseDepth = !ao_compatibility_mode() && wantDepth && !g_inOffscreen && !prevPass.has_content() &&
                          prevPass.unchangedDepthSnapshot;
  if (reuseDepth) out.depth = prevPass.unchangedDepthSnapshot;
  const bool copyDepth = wantDepth && !reuseDepth;
  const bool directColor = desc.color && g_inOffscreen && prevPass.colorSnapshotTarget;
  if (directColor) {
    // On the web, apply_viewport also clips the projection to the
    // attachment. Retained command streams may patch the pose later.
#ifndef __EMSCRIPTEN__
    if (!g_shadowPass.recording && gx_keep_visible_bounds())
      prevPass.coverageBounds = gx_draw_bounds(prevPass, &current_frame_packet().uniforms);
#endif
    out.color = prevPass.copySourceView;
    out.colorFormat = g_offscreenColor.format;
    // A direct coverage view has the same lifetime as a copied snapshot.
    // If only this frame's effects use it, it need not keep an unseen
    // scene alive. A later non-effect read still keeps the entire prefix.
    prevPass.colorSnapshotExported = true;
    prevPass.outputSnapshot = frameOutputOnly;
  }
  // Requesting no snapshots is a plain pass break (or offscreen close, discarding its output).
  const bool copyColor = desc.color && !directColor;
  if (copyColor || copyDepth) note_efb_read();
  if (copyColor || copyDepth) {
    if (region && !g_inOffscreen) prevPass.snapshotRegion = snapshot_bounds(*region, width, height);
    auto& entry = acquire_pass_snapshot(width, height, copyColor, copyDepth, openCoverage);
    if (copyColor) {
      prevPass.snapshotColorDst = entry.color.texture;
      out.color = entry.color.view;
      out.colorFormat = entry.color.format;
    }
    if (copyDepth) {
      prevPass.snapshotDepthDst = entry.depth.view;
      out.depth = entry.depth.view;
    }
    prevPass.outputSnapshot = frameOutputOnly;
  }
  out.width = width;
  out.height = height;
  if (!frameOutputOnly && (out.color || out.depth)) preserve_efb_output();

  if (g_inOffscreen) {
    // Seal the offscreen pass and resume the EFB.
    end_offscreen();
    return true;
  }

  // Seal the current EFB pass and continue on a new one that loads the existing contents.
  // EFB writes persist into the loading continuation, so content keeps the pass alive even
  // without a consumer.
  prevPass.discardable = !prevPass.has_consumer() && !prevPass.has_content();
  // A depth-only consumer never reads resolved color. Preserve the MSAA
  // samples for the loading continuation; it still resolves normally for a
  // later color copy or presentation, including an empty final continuation.
  // The private coverage seed reads sample zero into R32, never color.
  // Store the original MSAA attachment for the loading EFB continuation.
  const bool depthSeed = openCoverage && prevPass.msaaSamples > 1 &&
                         prevPass.colorStoreOp == wgpu::StoreOp::Store && !prevPass.snapshotColorDst;
  prevPass.deferColorResolve = (!ao_compatibility_mode() || depthSeed) && !desc.color && !prevPass.resolveTarget;
  auto& frame = current_frame_packet();
  // [MP6] Only a temporal upscaler reads motion after the last camera effect.
  // Without one, the passes after it skip the motion target: on a tile GPU it
  // costs them bins, and the effect can then read the target directly.
  if (desc.lastMotionRead && frameOutputOnly && frame.motionView && !frame.motionTemporal) {
    frame.motionEndPass = std::min(frame.motionEndPass, g_currentRenderPass + 1);
  }
  RenderPass::CoverageDepth seed;
  if (openCoverage) {
    prevPass.snapshotForCoverage = true;
    seed = {prevPass.copySourceDepthView, out.depth, prevPass.msaaSamples};
  }
  enqueue_pass(frame, g_recordingFrameSlot, g_currentRenderPass);
  resume_efb_pass_loading(prevPass);
  if (openCoverage) {
    begin_offscreen_target(width, height, true);
    current_render_passes()[g_currentRenderPass].coverageDepth = std::move(seed);
  }
  return true;
}

bool create_coverage_pass(ResolvedTargets& out) {
  return resolve_pass_impl({.color = false, .depth = true}, out, nullptr, true, true);
}

bool resolve_pass(const ResolveDesc& desc, ResolvedTargets& out) {
  return resolve_pass_impl(desc, out, nullptr, false);
}

bool resolve_pass_region(const ResolveDesc& desc, ResolvedTargets& out, const ResolveRegion& region) {
  return resolve_pass_impl(desc, out, &region, false);
}

bool resolve_frame_effect(const ResolveDesc& desc, ResolvedTargets& out, const ResolveRegion* region) {
  return resolve_pass_impl(desc, out, region, true);
}

static void resume_efb_pass_loading(const RenderPass& prevPass) {
  RenderPass newPass{
#ifndef AURORA_PLAYER_BUILD
      .label = pass_label("EFB"),
#endif
      .colorView = prevPass.colorView,
      .resolveView = prevPass.resolveView,
      .depthStencilView = prevPass.depthStencilView,
      .copySourceTexture = prevPass.copySourceTexture,
      .copySourceView = prevPass.copySourceView,
      .copySourceDepthView = prevPass.copySourceDepthView,
      .targetSize = prevPass.targetSize,
      .msaaSamples = prevPass.msaaSamples,
      // A scissored seed is private and must never masquerade as a
      // complete snapshot. Its parent still stored the EFB attachments.
      .unchangedDepthSnapshot = ao_compatibility_mode() ? nullptr :
          (prevPass.snapshotDepthDst && !prevPass.snapshotRegion.width ? prevPass.snapshotDepthDst :
           (!prevPass.has_content() ? prevPass.unchangedDepthSnapshot : nullptr)),
      .storedDepth = (prevPass.snapshotDepthDst && !prevPass.snapshotRegion.width) ||
                     (!prevPass.has_content() && prevPass.storedDepth),
      .clearColor = false,
      .clearDepth = false,
      .hasDepth = prevPass.hasDepth,
      .hasStencil = prevPass.hasStencil,
  };
  current_render_passes().emplace_back(std::move(newPass));
  ++g_currentRenderPass;
  push_command(CommandType::SetViewport, Command::Data{.setViewport = g_cachedViewport});
  push_command(CommandType::SetScissor, Command::Data{.setScissor = g_cachedScissor});
}

EncoderTaskId register_encoder_task_type(const EncoderTaskDescriptor& desc) {
  if ((desc.callback == nullptr) == (desc.interopCallback == nullptr)) {
    Log.warn("register_encoder_task_type: expected exactly one callback");
    return InvalidEncoderTask;
  }

  std::lock_guard lock{g_runtimeDrawTypeMutex};
  uint32_t idx;
  if (!g_freeEncoderTaskTypeSlots.empty()) {
    idx = g_freeEncoderTaskTypeSlots.back();
    g_freeEncoderTaskTypeSlots.pop_back();
  } else {
    idx = static_cast<uint32_t>(g_runtimeEncoderTaskTypes.size());
    g_runtimeEncoderTaskTypes.emplace_back();
  }
  auto& slot = g_runtimeEncoderTaskTypes[idx];
#ifndef AURORA_PLAYER_BUILD
  slot.label = desc.label != nullptr ? desc.label : "";
#endif
  slot.callback = desc.callback;
  slot.interopCallback = desc.interopCallback;
  slot.userdata = desc.userdata;
  slot.readsDepth = desc.readsDepth;
  slot.skipWhenHidden = desc.skipWhenHidden;
  return make_draw_type_id(idx, slot.generation);
}

void unregister_encoder_task_type(EncoderTaskId type) noexcept {
  std::lock_guard lock{g_runtimeDrawTypeMutex};
  if (find_runtime_encoder_task_type(type) == nullptr) {
    return;
  }
  const auto idx = draw_type_index(type);
  auto& slot = g_runtimeEncoderTaskTypes[idx];
#ifndef AURORA_PLAYER_BUILD
  slot.label.clear();
#endif
  slot.callback = nullptr;
  slot.interopCallback = nullptr;
  slot.userdata = nullptr;
  ++slot.generation;
  g_freeEncoderTaskTypeSlots.push_back(idx);
}

static bool push_encoder_task_impl(EncoderTaskId type, const void* payload, size_t payloadSize, bool frameOutputOnly) {
  if (type == InvalidEncoderTask) {
    Log.warn("push_encoder_task: invalid encoder task type");
    return false;
  }
  if (payloadSize > InlineDrawPayloadSize) {
    Log.warn("push_encoder_task: payload size {} exceeds inline payload size {}", payloadSize, InlineDrawPayloadSize);
    return false;
  }
  if (payloadSize > 0 && payload == nullptr) {
    Log.warn("push_encoder_task: non-zero payload size with null payload");
    return false;
  }
  bool readsDepth = false;
  bool interop = false;
  bool skipWhenHidden = false;
  {
    std::lock_guard lock{g_runtimeDrawTypeMutex};
    const auto* slot = find_runtime_encoder_task_type(type);
    if (slot == nullptr) {
      Log.warn("push_encoder_task: unregistered encoder task type {:#x}", type);
      return false;
    }
    readsDepth = slot->readsDepth;
    interop = slot->interopCallback != nullptr;
    static const bool skipOff = [] {
      const char* env = std::getenv("MP6_HIDDEN_EFFECT_SKIP");
      return env != nullptr && env[0] == '0';
    }();
    skipWhenHidden = slot->skipWhenHidden && frameOutputOnly && !skipOff;
  }

  gx::fifo::drain();

  if (g_recordingFrame == nullptr || g_currentRenderPass == UINT32_MAX) {
    Log.warn("push_encoder_task: called outside an active render pass");
    return false;
  }
  if (g_inOffscreen) {
    Log.warn("push_encoder_task: unsupported while an offscreen pass is active");
    return false;
  }

  // Seal the current EFB pass, record the task between it and a continuation
  // pass that loads the existing contents. EFB writes persist into the continuation, so
  // content keeps the sealed pass alive even without a consumer.
  auto& frame = current_frame_packet();
  auto& prevPass = current_render_passes()[g_currentRenderPass];
  if (readsDepth && (!prevPass.hasDepth || !prevPass.copySourceDepthView)) return false;
  if (!frameOutputOnly) frame.externalEfbRead = true;
  frame.hasNativeFrameEffect |= frameOutputOnly && interop;
  // AO reads the stored depth attachment in order. The continuation
  // resolves color on demand. An empty segment after a coverage pass
  // already has the right depth and needs no load/store round trip.
  const bool depthOnly = readsDepth && frameOutputOnly && !interop && !ao_compatibility_mode() &&
                         !prevPass.has_consumer();
  // A loading continuation after a stored depth snapshot can be empty.
  // Keep both parent attachments and drop only the redundant continuation.
  const bool stored = readsDepth && frameOutputOnly && !interop && prevPass.storedDepth;
  prevPass.deferColorResolve = depthOnly;
  prevPass.discardable = (!readsDepth || depthOnly || stored) && !prevPass.captureDepthSnapshot &&
                         !prevPass.has_consumer() && !prevPass.has_content();
  if (readsDepth) prevPass.depthStoreOp = wgpu::StoreOp::Store;
  enqueue_pass(frame, g_recordingFrameSlot, g_currentRenderPass);

  const auto taskIndex = static_cast<uint32_t>(frame.encoderTasks.size());
  auto& task = frame.encoderTasks.emplace_back(
      EncoderTask{.interop = interop, .frameOutputOnly = frameOutputOnly, .skipWhenHidden = skipWhenHidden,
                  .motionFinal = frame.motionEndPass <= g_currentRenderPass, .type = type});
  if (readsDepth) {
    task.depth = prevPass.copySourceDepthView;
    task.targetSize = prevPass.targetSize;
    task.sampleCount = prevPass.msaaSamples;
  }
  task.payloadSize = static_cast<uint32_t>(payloadSize);
  if (payloadSize > 0) {
    std::memcpy(task.payload.data(), payload, payloadSize);
  }
  enqueue_op(frame, g_recordingFrameSlot, capture_frame_op(frame, FrameOpType::EncoderTask, taskIndex));

  resume_efb_pass_loading(prevPass);
  return true;
}

bool push_encoder_task(EncoderTaskId type, const void* payload, size_t payloadSize) {
  return push_encoder_task_impl(type, payload, payloadSize, false);
}

bool push_frame_effect_task(EncoderTaskId type, const void* payload, size_t payloadSize) {
  return push_encoder_task_impl(type, payload, payloadSize, true);
}

bool effect_output_unobserved() noexcept { return g_effectOutputUnobserved; }

void invalidate_recording_frame_output() noexcept {
  if (g_recordingFrame && !g_recordingFrame->hidden) {
    g_recordingFrame->output.rejected = true;
  }
}

void invalidate_worker_frame_output() noexcept {
  if (g_encodingFrame && !g_encodingFrame->hidden) {
    g_encodingFrame->workerOutputRejected = true;
  }
}

uint64_t recording_frame_output_recovery() noexcept {
  return g_recordingFrame && g_recordingFrame->output.recovery ? g_recordingFrame->output.generation : 0;
}

template <>
void push_draw_command(gx::DrawData data) {
  push_draw_command(ShaderDrawCommand{.type = ShaderType::GX, .gx = data});
}

#ifdef AURORA_ENABLE_RMLUI
template <>
void push_draw_command(rmlui::DrawData data) {
  push_draw_command(ShaderDrawCommand{.type = ShaderType::Rml, .rml = data});
}
#endif

template <>
PipelineRef pipeline_ref(const gx::PipelineConfig& config) {
  return find_pipeline(ShaderType::GX, config, gx::create_pipeline);
}

#ifdef AURORA_ENABLE_RMLUI
template <>
PipelineRef pipeline_ref(const rmlui::PipelineConfig& config) {
  return find_pipeline(ShaderType::Rml, config, rmlui::create_pipeline);
}
#endif

static wgpu::BindGroup create_static_bind_group(const wgpu::Buffer& storage) {
  const std::array entries{
      wgpu::BindGroupEntry{.binding = 0, .buffer = g_vertexBuffer},
      wgpu::BindGroupEntry{.binding = 1, .buffer = storage},
  };
  const wgpu::BindGroupDescriptor descriptor{
      .label = "Static bind group",
      .layout = g_staticBindGroupLayout,
      .entryCount = entries.size(),
      .entries = entries.data(),
  };
  return g_device.CreateBindGroup(&descriptor);
}

void initialize() {
  g_frameIndex = 0;
  g_processEventsQueued.store(false, std::memory_order_release);
  g_lastPresentNs.store(0, std::memory_order_release);
  g_presentPeriodNs.store(0, std::memory_order_release);
  g_cpuFrameTimeNs.store(0, std::memory_order_release);
  g_cpuFrameStart = {};
#ifndef AURORA_PLAYER_BUILD
  {
    std::lock_guard lock{g_presentStatsMutex};
    g_presentTimes.clear();
  }
#endif
  render_worker::initialize();
  // This appears to take a while and blocks the render thread for periods of time
  // render_worker::set_event_pump([] {
  //   if (g_instance) {
  //     g_instance.ProcessEvents();
  //   }
  // });
  depth_peek::initialize();
  tex_copy_conv::initialize();
  tex_palette_conv::initialize();
  tex_upscale::initialize();
  texture_replacement::initialize();

  // For uniform & storage buffer offset alignments
  g_device.GetLimits(&g_cachedLimits);

  const auto createBuffer = [](wgpu::Buffer& out, wgpu::BufferUsage usage, uint64_t size, const char* label) {
    if (size <= 0) {
      return;
    }
    const wgpu::BufferDescriptor descriptor{
        .label = label,
        .usage = usage,
        .size = size,
    };
    out = g_device.CreateBuffer(&descriptor);
  };
  createBuffer(g_uniformBuffer, wgpu::BufferUsage::Uniform | wgpu::BufferUsage::CopyDst, UniformBufferSize,
               "Shared Uniform Buffer");
  createBuffer(g_vertexBuffer, wgpu::BufferUsage::Storage | wgpu::BufferUsage::Vertex | wgpu::BufferUsage::CopyDst,
               VertexBufferSize, "Shared Vertex Buffer");
  createBuffer(g_indexBuffer, wgpu::BufferUsage::Index | wgpu::BufferUsage::CopyDst, IndexBufferSize,
               "Shared Index Buffer");
  createBuffer(g_storageBuffer, wgpu::BufferUsage::Storage | wgpu::BufferUsage::CopyDst, StorageBufferSize,
               "Shared Storage Buffer");
  for (size_t i = 0; i < g_stagingBuffers.size(); ++i) {
    const auto label = fmt::format("Staging Buffer {}", i);
    createBuffer(g_stagingBuffers[i],
#ifdef __EMSCRIPTEN__
                 wgpu::BufferUsage::CopyDst | wgpu::BufferUsage::CopySrc,
#else
                 wgpu::BufferUsage::MapWrite | wgpu::BufferUsage::CopySrc,
#endif
 StagingBufferSize,
                 label.c_str());
  }
  for (auto& state : s_mappingStates) {
    state.store(BufferMapState::Unmapped, std::memory_order_release);
  }
  for (size_t slot = 0; slot < g_stagingBuffers.size(); ++slot) {
    map_staging_buffer(slot);
  }

  {
    constexpr std::array layoutEntries{
        // Vertex data buffer
        wgpu::BindGroupLayoutEntry{
            .binding = 0,
            .visibility = wgpu::ShaderStage::Vertex,
            .buffer =
                wgpu::BufferBindingLayout{
                    .type = wgpu::BufferBindingType::ReadOnlyStorage,
                },
        },
        // Storage data buffer
        wgpu::BindGroupLayoutEntry{
            .binding = 1,
            .visibility = wgpu::ShaderStage::Vertex,
            .buffer =
                wgpu::BufferBindingLayout{
                    .type = wgpu::BufferBindingType::ReadOnlyStorage,
                },
        },
    };
    const wgpu::BindGroupLayoutDescriptor layoutDesc{
        .label = "Static bind group layout",
        .entryCount = layoutEntries.size(),
        .entries = layoutEntries.data(),
    };
    g_staticBindGroupLayout = g_device.CreateBindGroupLayout(&layoutDesc);
    g_staticBindGroup = create_static_bind_group(g_storageBuffer);
  }

  {
    constexpr std::array layoutEntries{
        // Uniform buffer (dynamic offset)
        wgpu::BindGroupLayoutEntry{
            .binding = 0,
            .visibility = wgpu::ShaderStage::Vertex | wgpu::ShaderStage::Fragment,
            .buffer =
                wgpu::BufferBindingLayout{
                    .type = wgpu::BufferBindingType::Uniform,
                    .hasDynamicOffset = true,
                },
        },
    };
    const wgpu::BindGroupLayoutDescriptor layoutDesc{
        .label = "Uniform bind group layout",
        .entryCount = layoutEntries.size(),
        .entries = layoutEntries.data(),
    };
    g_uniformBindGroupLayout = g_device.CreateBindGroupLayout(&layoutDesc);
    const std::array entries{
        wgpu::BindGroupEntry{
            .binding = 0,
            .buffer = g_uniformBuffer,
            .size = gx::MaxUniformSize,
        },
    };
    const wgpu::BindGroupDescriptor bindGroupDescriptor{
        .label = "Uniform bind group",
        .layout = g_uniformBindGroupLayout,
        .entryCount = entries.size(),
        .entries = entries.data(),
    };
    g_uniformBindGroup = g_device.CreateBindGroup(&bindGroupDescriptor);
  }

  gx::initialize();
#ifdef AURORA_ENABLE_RMLUI
  rmlui::initialize_pipeline();
#endif
  initialize_pipeline_cache();
}

#ifdef __EMSCRIPTEN__
// Replaces a shared buffer with one at least twice `needed` for the frames
// after this one (this frame's passes were encoded against the old one), and
// the bind group that names it. Cached bind groups that named the old buffer
// are keyed by it, so they are simply not found again and expire with the cache.
static void grow_web_buffer(WebRegion region, uint64_t needed) {
  static constexpr std::array<const char*, WebRegionCount> Labels{
      "Shared Vertex Buffer", "Shared Uniform Buffer", "Shared Index Buffer", "Shared Storage Buffer"};
  static constexpr std::array<wgpu::BufferUsage, WebRegionCount> Usages{
      wgpu::BufferUsage::Storage | wgpu::BufferUsage::Vertex | wgpu::BufferUsage::CopyDst,
      wgpu::BufferUsage::Uniform | wgpu::BufferUsage::CopyDst,
      wgpu::BufferUsage::Index | wgpu::BufferUsage::CopyDst,
      wgpu::BufferUsage::Storage | wgpu::BufferUsage::CopyDst,
  };
  auto& state = g_webRegions[region];
  uint64_t capacity = state.capacity;
  while (capacity < needed * 2) {
    capacity *= 2;
  }
  Log.warn("{}: a frame used {} bytes of {}; growing to {}", Labels[region], needed, state.capacity, capacity);
  const wgpu::BufferDescriptor descriptor{
      .label = Labels[region],
      .usage = Usages[region],
      .size = capacity,
  };
  auto buffer = g_device.CreateBuffer(&descriptor);
  state.capacity = capacity;
  switch (region) {
  case WebUniforms: {
    g_uniformBuffer = std::move(buffer);
    const std::array entries{
        wgpu::BindGroupEntry{
            .binding = 0,
            .buffer = g_uniformBuffer,
            .size = gx::MaxUniformSize,
        },
    };
    const wgpu::BindGroupDescriptor bindGroupDescriptor{
        .label = "Uniform bind group",
        .layout = g_uniformBindGroupLayout,
        .entryCount = entries.size(),
        .entries = entries.data(),
    };
    g_uniformBindGroup = g_device.CreateBindGroup(&bindGroupDescriptor);
    break;
  }
  case WebIndices:
    g_indexBuffer = std::move(buffer);
    break;
  case WebVerts:
  case WebStorage: {
    (region == WebVerts ? g_vertexBuffer : g_storageBuffer) = std::move(buffer);
    g_staticBindGroup = create_static_bind_group(g_storageBuffer);
    break;
  }
  default:
    break;
  }
}
#endif

void shutdown() {
  render_worker::synchronize();
  render_worker::shutdown();
  g_frameOutputRecovery.reset();
  g_processEventsQueued.store(false, std::memory_order_release);
  g_lastPresentNs.store(0, std::memory_order_release);
  g_presentPeriodNs.store(0, std::memory_order_release);
  g_cpuFrameTimeNs.store(0, std::memory_order_release);
  g_cpuFrameStart = {};
#ifndef AURORA_PLAYER_BUILD
  {
    std::lock_guard lock{g_presentStatsMutex};
    g_presentTimes.clear();
  }
#endif
  shutdown_pipeline_cache();
  depth_peek::shutdown();
  tex_copy_conv::shutdown();
  tex_palette_conv::shutdown();
  tex_upscale::shutdown();
  texture_replacement::shutdown();
  gx::shutdown();
#ifdef AURORA_ENABLE_RMLUI
  rmlui::shutdown_pipeline();
#endif

  {
    std::lock_guard lock{g_bindGroupCacheMutex};
    g_cachedBindGroups.clear();
  }
  {
    std::lock_guard lock{g_samplerCacheMutex};
    g_cachedSamplers.clear();
  }
  {
    std::lock_guard lock{g_runtimeDrawTypeMutex};
    g_runtimeDrawTypes.clear();
    g_freeDrawTypeSlots.clear();
  }
  g_passSnapshots = {};
  g_vertexBuffer = {};
  g_uniformBuffer = {};
  g_indexBuffer = {};
  g_storageBuffer = {};
#ifndef __EMSCRIPTEN__
  g_overflowIndices = {};
  g_overflowStorage = {};
#endif
  g_stagingBuffers.fill({});
  {
    std::lock_guard lock{g_unframedUploadsMutex};
    g_unframedPage.seal();
    g_unframedUploads.clear();
  }
  for (auto& packet : g_framePackets) {
    packet.textureOverflow.seal();
    packet = {};
  }
  g_recordingFrame = nullptr;
  g_currentRenderPass = UINT32_MAX;
  g_offscreenCache.clear();
  g_offscreenColor = {};
  g_offscreenDepth = {};
  g_snapshotPassDepth = {};
  g_coverageSeed = {};
  // [MP6] Resident heaps go with the device.
  s_residentGroup = {};
  s_residentGroupStorage = nullptr;
  s_residentFullGroup = {};
  s_residentVertex = {};
  s_residentIndex = {};
  g_staticBindGroup = {};
  g_staticBindGroupLayout = {};
  g_uniformBindGroup = {};
  g_uniformBindGroupLayout = {};
  g_inOffscreen = false;
  g_frameIndex = UINT32_MAX;
  g_frameSlots.reset();
  g_stagingSlots.reset();
  for (auto& state : s_mappingStates) {
    state.store(BufferMapState::Unmapped, std::memory_order_release);
  }
}

static bool wait_for_staging_buffer(size_t slot) {
  ZoneScopedN("Wait for buffer map");
  map_staging_buffer(slot);
  while (true) {
    const auto observed = render_worker::progress_version();
    const auto mappingState = s_mappingStates[slot].load(std::memory_order_acquire);
    if (mappingState == BufferMapState::Mapped) {
      return true;
    }
    if (mappingState == BufferMapState::Unmapped) {
      return false;
    }
    wait_for_gpu_progress(observed, std::chrono::milliseconds{1});
  }
}

static size_t acquire_frame_slot() {
  ZoneScopedN("Acquire frame slot");
  const auto waitStart = PresentClock::now();
  while (true) {
    const auto observed = render_worker::progress_version();
    if (const auto slot = try_acquire_frame_slot()) {
      const auto waitDuration = PresentClock::now() - waitStart;
      const double waitMs = std::chrono::duration<double, std::milli>{waitDuration}.count();
      TracyPlot("aurora: frameSlotWaitMs", waitMs);
      return *slot;
    }
    wait_for_gpu_progress(observed, std::chrono::microseconds{100});
  }
}

static std::optional<size_t> acquire_mapped_staging_buffer() {
  ZoneScopedN("Acquire mapped staging buffer");
  while (true) {
    const auto observed = render_worker::progress_version();
    if (auto slot = g_stagingSlots.try_acquire()) {
      if (wait_for_staging_buffer(*slot)) {
        return *slot;
      }
      g_stagingSlots.release(*slot);
      return std::nullopt;
    }
    wait_for_gpu_progress(observed, std::chrono::microseconds{100});
  }
}

static void recycle_frame_packet(FramePacket& frame) {
  // Only after its encoding work has finished, or before the frame is queued.
  // Retain bounded CPU command capacity, never handles/payloads or live draws.
  constexpr size_t MaxRetainedBytes = 2 * 1024 * 1024;
  constexpr size_t MaxRetainedLists = 32;
  auto spare = std::move(frame.recycledCommands);
  auto retainedResources = std::move(frame.retainedFrameResources);
  // Release resource pins but keep vector capacity so steady-state retained
  // geometry does not allocate once per frame.
  retainedResources.clear();
  size_t retainedBytes = 0;
  for (const auto& list : spare) retainedBytes += list.capacity() * sizeof(Command);
  for (auto& pass : frame.renderPasses) {
    const auto bytes = pass.commands.capacity() * sizeof(Command);
    if (bytes && retainedBytes + bytes <= MaxRetainedBytes && spare.size() < MaxRetainedLists) {
      pass.commands.clear();
      spare.push_back(std::move(pass.commands));
      retainedBytes += bytes;
    }
  }
  frame = {};
  frame.recycledCommands = std::move(spare);
  frame.retainedFrameResources = std::move(retainedResources);
}

bool begin_frame(uint64_t recoveryGeneration) {
  ZoneScoped;
  // pace_frame_start();
  size_t frameSlot;
  std::optional<size_t> stagingSlot;
  bool tryQueue = false;
  if (g_reservedFrameSlot && g_reservedStagingSlot) {
    frameSlot = *g_reservedFrameSlot;
    stagingSlot = *g_reservedStagingSlot;
    tryQueue = g_reservedTryQueue;
    g_reservedFrameSlot.reset();
    g_reservedStagingSlot.reset();
    g_reservedTryQueue = false;
  } else {
    frameSlot = acquire_frame_slot();
    stagingSlot = acquire_mapped_staging_buffer();
  }
  if (!stagingSlot) {
    g_frameSlots.release(frameSlot);
    return false;
  }

  auto& frame = g_framePackets[frameSlot];
  recycle_frame_packet(frame);
  frame.frameId = g_nextFrameId++;
  gx::fifo::expire_foreground_capture(frame.frameId);
  frame.frameIndex = g_frameIndex;
  frame.output = g_frameOutputRecovery.open(tryQueue ? 0 : recoveryGeneration);
  frame.hidden = std::exchange(g_hideNextFrame, false) && !frame.output.recovery;
  // [MP6] A replay (tryQueue) is never the held frame; hidden wins over held.
  frame.held = std::exchange(g_holdNextFrame, false) && !tryQueue && !frame.hidden && !frame.output.recovery;
  frame.dropUnread = frame.hidden && !g_hiddenEfbRead;
  frame.deferHidden = frame.hidden && hidden_tail_drop_enabled();
  frame.tailSkipped = false;
  frame.efbRead = false;
  if (frame.output.recovery) upscale::request_reset();
  upscale::begin_frame(frame.hidden);
  frame.jitter = upscale::frame_jitter();
  frame.motionTemporal = upscale::frame_temporal();
  if (upscale::frame_motion()) {
    frame.motionView = upscale::motion_view();
    frame.motionTexture = upscale::motion_texture();
    frame.efbView = webgpu::g_frameBuffer.view;
  }
  begin_material_target(frame);
  frame.stagingBuffer = *stagingSlot;
  g_recordingFrame = &frame;
  g_recordingFrameSlot = frameSlot;
  g_passSnapshots.used = 0;
  g_passSnapshots.consumed = 0;
  if ((frame.frameId & 31) == 0) {
    for (auto& entry : g_passSnapshots.entries) entry.release_idle(frame.frameId);
    g_coverageSeed.release_idle(frame.frameId);
  }

  size_t bufferOffset = 0;
  const auto& stagingBuf = g_stagingBuffers[*stagingSlot];
  const auto mapBuffer = [&](ByteBuffer& buf, uint64_t size, ByteBuffer::Storage storage = ByteBuffer::Storage::Borrowed) {
    if (size <= 0) {
      return;
    }
    buf = ByteBuffer{static_cast<u8*>(stagingBuf.GetMappedRange(bufferOffset, size)), static_cast<size_t>(size), storage};
    bufferOffset += size;
  };
#ifdef __EMSCRIPTEN__
  // A frame that outgrows a GPU buffer grows its host buffer instead of
  // aborting; end_frame then grows the GPU buffer.
  const auto hostBuffer = [](ByteBuffer& buf, WebRegion region) {
    auto& state = g_webRegions[region];
    buf = std::move(state.host);
    if (buf.data() == nullptr) {
      buf = ByteBuffer{static_cast<size_t>(state.capacity)};
    }
    buf.clear();
  };
  hostBuffer(frame.verts.prefix, WebVerts);
  hostBuffer(frame.uniforms.prefix, WebUniforms);
  hostBuffer(frame.indices.prefix, WebIndices);
  hostBuffer(frame.storage.prefix, WebStorage);
  (void)mapBuffer;
#else
  mapBuffer(frame.verts.prefix, VertexStagingSize);
  mapBuffer(frame.uniforms.prefix, UniformStagingSize);
  mapBuffer(frame.indices.prefix, IndexBufferSize);
  mapBuffer(frame.storage.prefix, StorageBufferSize);
#endif
  if constexpr (UseTextureBuffer) {
    mapBuffer(frame.textureUpload, FrameTextureUploadSize);
  }

  g_drawCallCount = 0;
  g_drawsAtLastRead = 0;
#ifndef AURORA_PLAYER_BUILD
  g_mergedDrawCallCount = 0;
#endif
  g_suspendedEfbPass.reset();

  current_render_passes().emplace_back();
  auto& pass = current_render_passes()[0];
#ifndef AURORA_PLAYER_BUILD
  pass.label = pass_label("EFB");
#endif
  set_efb_targets(pass);
  pass.clearColorValue = gx::g_gxState.clearColor;
  pass.clearDepthValue = gx::clear_depth_value();
  g_currentRenderPass = 0;
  // Refresh render viewport/scissor from logical in case FB size changed
  g_cachedViewport = gx::map_logical_viewport(gx::g_gxState.logicalViewport);
  g_cachedScissor = gx::map_logical_scissor(gx::g_gxState.logicalScissor);
  push_command(CommandType::SetViewport, Command::Data{.setViewport = g_cachedViewport});
  push_command(CommandType::SetScissor, Command::Data{.setScissor = g_cachedScissor});
  begin_pipeline_frame();
#ifndef AURORA_PLAYER_BUILD
  const auto timingGeneration = frame_timing_generation();
  auto beginWork = [frameSlot, timingGeneration] {
#else
  auto beginWork = [frameSlot] {
#endif
    static constexpr wgpu::CommandEncoderDescriptor EncoderDescriptor{.label = "Redraw encoder"};
    auto& packet = g_framePackets[frameSlot];
#ifndef AURORA_PLAYER_BUILD
    if (timingGeneration != 0 && timingGeneration == frame_timing_generation()) {
      packet.workerTiming = {timingGeneration, timestamp_ns(PresentClock::now())};
    }
    encodedDraws = packet.workerTiming.generation ? 0 : DrawCountUnavailable;
#endif
    packet.encoder = g_device.CreateCommandEncoder(&EncoderDescriptor);
    webgpu::gpu_prof::frame_begin(packet.encoder);
  };
  if (tryQueue) {
    if (!render_worker::try_enqueue_begin_frame(frame.frameId, std::move(beginWork))) {
      /* Nonblocking replay admission is all-or-nothing. Nothing observed this
       * packet, so return both permits and restore the between-frame state. */
      recycle_frame_packet(frame);
      g_recordingFrame = nullptr;
      g_currentRenderPass = UINT32_MAX;
      g_suspendedEfbPass.reset();
      g_cpuFrameStart = {};
      --g_nextFrameId;
      g_stagingSlots.release(*stagingSlot);
      g_frameSlots.release(frameSlot);
      return false;
    }
  } else {
    render_worker::enqueue_begin_frame(frame.frameId, std::move(beginWork));
  }
  // A refused replay never consumes or loses the pending prefetch.
  {
    std::lock_guard lock{g_unframedUploadsMutex};
    g_unframedPage.seal();
    for (auto& upload : g_unframedUploads) frame.textureUploads.emplace_back(std::move(upload));
    g_unframedUploads.clear();
  }
  g_cpuFrameStart = PresentClock::now();
  return true;
}

#if !defined(__ANDROID__) || !defined(AURORA_PLAYER_BUILD)
// [MP6] What a refused in-between frame was waiting for when its wait ran out
// (replay_refusals): frames still in flight, the worker's queue, or an upload
// buffer whose mapping the GPU has not released yet.
static std::atomic<uint32_t> g_replayRefusals[3];

void replay_refusals(uint32_t out[3]) noexcept {
  for (int i = 0; i < 3; ++i) out[i] = g_replayRefusals[i].load(std::memory_order_relaxed);
}
#endif

// [MP6] Frame slots a new frame may still take within the frames-ahead
// limit, and upload buffers that are free and mapped.
static size_t allowed_frame_slots() {
  const size_t inUse = FrameSlotCount - g_frameSlots.free_count();
  const size_t ahead = g_framesAhead.load(std::memory_order_relaxed);
  return ahead > inUse ? ahead - inUse : 0;
}

static size_t mapped_staging_buffers() {
  size_t mapped = 0;
  for (size_t i = 0; i < StagingBufferCount; ++i) {
    if (g_stagingSlots.is_free(i) && s_mappingStates[i].load(std::memory_order_acquire) == BufferMapState::Mapped)
      ++mapped;
  }
  return mapped;
}

bool renderer_room(size_t frames) noexcept {
  return allowed_frame_slots() >= frames && mapped_staging_buffers() >= frames;
}

// [MP6] keep: frames left for afterwards. An extra frame (an in-between one)
// that took the last slot or upload buffer made the game's next step wait
// for the GPU to hand one back: on a phone with effects on, the game ran at
// 42 steps a second. It now leaves room for the frames the next step needs.
bool wait_for_replay_resources(std::chrono::nanoseconds timeout, size_t keep) {
  int why = -1;
  const auto ready = [&why, keep] {
    why = -1;
    if (g_recordingFrame || g_reservedFrameSlot || g_reservedStagingSlot) return false;
    const size_t ahead = g_framesAhead.load(std::memory_order_relaxed);
    // Upload buffers come back only when the GPU is done with a frame: those
    // are kept. Frame slots come back when the render worker has handed a
    // frame over, which with vsync on a desktop waits for the display: kept
    // as well, frames were held back for nothing there (a 240 Hz display:
    // 85% -> 58% of frames one refresh of game time apart).
    // A phone or a browser never waits for the display there (no vsync
    // present that blocks), and the slot an in-between frame took was the one
    // the next step's own frame then waited for behind the GPU: an S22+ ran
    // m606 at 54-58 steps a second, the tick's frame waiting 2.2-2.9 ms for a
    // slot; keeping one, 59.7-60 and 0.4 ms (board: 1% low 43 -> 55-60 fps).
    // MP6_REPLAY_KEEP_SLOTS=0/1 overrides the platform's choice.
    static const size_t keepSlotsMax = [] {
      const char* env = std::getenv("MP6_REPLAY_KEEP_SLOTS");
      if (env != nullptr && (env[0] == '0' || env[0] == '1')) return env[0] == '1' ? size_t{1} : size_t{0};
#if defined(__ANDROID__) || defined(__EMSCRIPTEN__)
      return size_t{1};
#else
      return size_t{0};
#endif
    }();
    const size_t keepSlots = std::min<size_t>(std::min<size_t>(keep, keepSlotsMax), ahead > 1 ? ahead - 1 : 0);
    if (!frame_slot_allowed() || allowed_frame_slots() < 1 + keepSlots) {
      why = 0;
      return false;
    }
    if (!render_worker::can_enqueue()) {
      why = 1;
      return false;
    }
    const auto slot = g_stagingSlots.first_free();
    if (slot && s_mappingStates[*slot].load(std::memory_order_acquire) == BufferMapState::Mapped &&
        mapped_staging_buffers() >= 1 + keep)
      return true;
    why = 2;
    return false;
  };
  const auto refused = [&why] {
#if !defined(__ANDROID__) || !defined(AURORA_PLAYER_BUILD)
    if (why >= 0) g_replayRefusals[why].fetch_add(1, std::memory_order_relaxed);
#endif
    return false;
  };
  const auto observed = render_worker::progress_version();
  if (ready()) return true;
  if (timeout.count() <= 0) return refused();
  // Dispatch callbacks on an idle worker too; don't wait for a map callback
  // without giving backends that require ProcessEvents a chance to deliver it.
  if (render_worker::is_idle()) enqueue_process_events();
  render_worker::wait_for_progress(observed, timeout);
  return ready() || refused();
}

void hide_next_frame() noexcept { g_hideNextFrame = true; }

bool recording_frame_hidden() noexcept { return g_recordingFrame != nullptr && g_recordingFrame->hidden; }

void preserve_efb_output() noexcept {
  if (g_recordingFrame) g_recordingFrame->externalEfbRead = true;
}

void hold_next_frame() noexcept { g_holdNextFrame = true; }

void set_frames_ahead(size_t frames) noexcept {
  g_framesAhead.store(std::clamp<size_t>(frames, 2, FrameSlotCount), std::memory_order_relaxed);
}

bool recording_frame_held() noexcept { return g_recordingFrame != nullptr && g_recordingFrame->held; }

// [MP6] A hidden tick of Quick Party or of Smooth mode still decoded every
// draw of its scene (vertices placed, state resolved, uniforms built), about
// 1.5 ms of a 4.2 ms tick on a phone, for a pass drop_hidden_tail then threw
// away. A read made by a call (an encoder task, a query) decodes what was
// written before it; a read that is itself a command in the stream (a
// texture copy, an offscreen target) is marked by its writer, and the last
// decode steps over nothing up to the last of them (fifo::drain_frame_end).
// What comes after is read only through the last pass itself: by a consumer
// it already has, or by the depth snapshot a waiting read-back takes from
// it. With neither, the draws are stepped over. MP6_HIDDEN_DECODE_SKIP=0: off.
// (Stepping over the draws in front of a queued GXCopyTex turned every
// texture a hidden tick copied black: 40540.)
bool skip_hidden_tail_decode() noexcept {
  static const bool enabled = [] {
    const char* env = std::getenv("MP6_HIDDEN_DECODE_SKIP");
    return !(env != nullptr && env[0] == '0');
  }();
  if (!enabled || g_recordingFrame == nullptr || g_inOffscreen || g_currentRenderPass == UINT32_MAX) return false;
  auto& frame = *g_recordingFrame;
  if (!frame.deferHidden || frame.renderPasses[g_currentRenderPass].has_consumer() ||
      depth_peek::needs_frame_snapshot()) {
    return false;
  }
  frame.tailSkipped = true;
  return true;
}

bool try_begin_frame() {
  ZoneScopedN("Try begin replay frame");
  if (g_recordingFrame != nullptr || g_reservedFrameSlot || g_reservedStagingSlot) {
    return false;
  }
  const auto frameSlot = try_acquire_frame_slot();
  if (!frameSlot) {
    return false;
  }
  const auto stagingSlot = g_stagingSlots.try_acquire();
  if (!stagingSlot) {
    g_frameSlots.release(*frameSlot);
    return false;
  }
  if (s_mappingStates[*stagingSlot].load(std::memory_order_acquire) != BufferMapState::Mapped) {
    g_stagingSlots.release(*stagingSlot);
    g_frameSlots.release(*frameSlot);
    return false;
  }
  g_reservedFrameSlot = *frameSlot;
  g_reservedStagingSlot = *stagingSlot;
  g_reservedTryQueue = true;
  return begin_frame();
}

void finish() {
  ZoneScoped;
  if (g_recordingFrame == nullptr) {
    return;
  }
  ASSERT(!g_inOffscreen, "finish called while offscreen rendering is active");
  if (g_currentRenderPass != UINT32_MAX) {
    auto& frame = current_frame_packet();
    frame_stream_target(frame.uniforms, frame_stream_size(frame.uniforms), gx::MaxUniformSize, UniformStagingSize)
        .append_zeroes(gx::MaxUniformSize);
    auto& pass = frame.renderPasses[g_currentRenderPass];
    pass.captureDepthSnapshot = true;
    pass.finalEfb = true;
    frame.finalEfbSealed = true;
    enqueue_pass(frame, g_recordingFrameSlot, g_currentRenderPass);
    g_currentRenderPass = UINT32_MAX;
  }
}

static constexpr uint64_t VertexStagingOffset = 0;
static constexpr uint64_t UniformStagingOffset = VertexStagingOffset + VertexStagingSize;
static constexpr uint64_t IndexStagingOffset = UniformStagingOffset + UniformStagingSize;
static constexpr uint64_t StorageStagingOffset = IndexStagingOffset + IndexBufferSize;
#ifdef __EMSCRIPTEN__
static constexpr uint64_t TextureUploadStagingOffset = 0; // the web's staging holds only texture uploads
#else
static constexpr uint64_t TextureUploadStagingOffset = StorageStagingOffset + StorageBufferSize;
#endif

#ifndef __EMSCRIPTEN__
// Complete the last aligned copy word while staging is writable. Its new
// bytes come from the host tail. No bytes are read from the mapped prefix.
static uint64_t prepare_frame_overflow(FrameStream& stream) {
  if (stream.tail.empty()) return 0;
  const uint64_t covered = AURORA_ALIGN(stream.prefix.size(), uint64_t{4});
  const size_t overlap = covered - stream.prefix.size();
  const size_t used = stream.prefix.size() + stream.tail.size();
  const size_t pad = AURORA_ALIGN(used, 4) - used;
  if (pad != 0) std::memset(stream.tail.append_uninitialized(pad), 0, pad);
  if (overlap != 0) std::memcpy(stream.prefix.data() + stream.prefix.size(), stream.tail.data(), overlap);
  return covered;
}

// The worker submits each frame before encoding the next one. Queue order
// protects prior readers. The prefix stays write-only on the recording CPU.
static void upload_frame_tail(FramePacket& frame, const FrameStream& stream, const wgpu::Buffer& dst,
                              uint64_t stagingOffset, uint64_t prefix, uint32_t copied) {
  const uint64_t bytes = stream.prefix.size() + stream.tail.size();
  if (bytes > dst.GetSize()) Log.fatal("Frame upload exceeds buffer capacity: {} bytes", bytes);
  const size_t overlap = prefix - stream.prefix.size();
  if (bytes > prefix) g_queue.WriteBuffer(dst, prefix, stream.tail.data() + overlap, bytes - prefix);
  if (prefix > copied) {
    const uint64_t start = copied & ~3u;
    frame.encoder.CopyBufferToBuffer(g_stagingBuffers[frame.stagingBuffer], stagingOffset + start,
                                     dst, start, prefix - start);
  }
}

static void upload_frame_overflow(FramePacket& frame, const FrameStream& stream, OverflowBuffer& overflow,
                                  uint64_t stagingOffset, uint64_t prefix, uint64_t limit,
                                  wgpu::BufferUsage usage, const char* label) {
  const uint64_t bytes = stream.prefix.size() + stream.tail.size();
  if (bytes > limit) Log.fatal("{} needs {} bytes, device limit is {}", label, bytes, limit);
  if (!overflow.buffer || overflow.buffer.GetSize() < bytes) {
    const uint64_t capacity = std::min<uint64_t>(std::bit_ceil(bytes), limit & ~uint64_t{3});
    const wgpu::BufferDescriptor descriptor{
        .label = label,
        .usage = usage | wgpu::BufferUsage::CopyDst,
        .size = capacity,
    };
    overflow.buffer = g_device.CreateBuffer(&descriptor);
    if (!overflow.buffer) Log.fatal("Could not allocate {} bytes for {}", capacity, label);
    overflow.bindGroup = usage == wgpu::BufferUsage::Storage ? create_static_bind_group(overflow.buffer)
                                                            : wgpu::BindGroup{};
  }
  overflow.lastFrame = frame.frameId;
  upload_frame_tail(frame, stream, overflow.buffer, stagingOffset, prefix, 0);
}
#endif

#ifndef AURORA_PLAYER_BUILD
// [MP6] MP6_EFB_PASS_STATS=1: one line per frame on what became of its EFB
// passes (MP6_EFB_UNIFORM_DEPTH, MP6_EFB_DEAD_STORES, MP6_CLEAR_FOLD). The
// last tick tag (MP6_GPU_DRAW_TAGS) places the frame. Diagnostic only.
static void report_efb_pass_stats(const FramePacket& frame) {
  // 1: one line a frame. 2: also each EFB pass: its index, label, color and
  // depth load/store (C clear, L load, U undefined; S store, D discard), the
  // draws it holds and why it ended (copy, snapshot, depth capture, final).
  static const int enabled = [] {
    const char* env = std::getenv("MP6_EFB_PASS_STATS");
    return env != nullptr && (env[0] == '1' || env[0] == '2') ? env[0] - '0' : 0;
  }();
  if (!enabled) return;
  if (enabled == 2) {
    const auto load = [](wgpu::LoadOp op, bool clear) {
      return op == wgpu::LoadOp::Clear ? 'C' : op == wgpu::LoadOp::Load ? 'L' : (clear ? 'c' : 'l');
    };
    const auto store = [](wgpu::StoreOp op) { return op == wgpu::StoreOp::Discard ? 'D' : op == wgpu::StoreOp::Store ? 'S' : 'U'; };
    std::string line;
    uint32_t index = 0;
    for (const auto& pass : frame.renderPasses) {
      ++index;
      if (!pass.colorView || pass.colorView.Get() != webgpu::g_frameBuffer.view.Get()) {
        line += fmt::format(" #{}<{} {}x{}{}{}>", index - 1, pass.label.empty() ? "-" : pass.label, pass.targetSize.width,
                            pass.targetSize.height, pass.hasDraws ? " draws" : "", pass.discardable ? " dropped" : "");
        if (pass.resolveTarget && pass.resolveFormat == GX_CTF_R8 && !pass.hasDepth)
          line += pass.directShadow ? "+shadowDirect" : "+shadowRed";
        continue;
      }
      line += fmt::format(" #{}[{} c{}{} d{}{}{}{}{}{}{}{}{}{}]", index - 1, pass.label.empty() ? "-" : pass.label,
                          load(pass.colorLoadOp, pass.clearColor), store(pass.colorStoreOp),
                          pass.hasDepth ? load(pass.depthLoadOp, pass.clearDepth) : '-',
                          pass.hasDepth ? store(pass.depthStoreOp) : '-', pass.hasDraws ? " draws" : "",
                          pass.discardable ? " dropped" : "", pass.skipRenderPass ? " skip" : "",
                          pass.resolveTarget ? " copy" : "", pass.snapshotDepthDst || pass.snapshotColorDst ? " snap" : "",
                          pass.captureDepthSnapshot ? " depthcap" : "", pass.finalEfb ? " final" : "",
                          pass.depthReadOnly ? " ro" : "");
      line += fmt::format("<dt{} dw{} cu{}>", pass.depthTested ? 1 : 0, pass.drawDepthWritten ? 1 : 0, pass.customDraws);
      line += fmt::format("{{cl{} cd{} dl{} uc{} msaa{} hs{}}}", (int)pass.colorLoadOp, pass.clearDepth ? 1 : 0,
                          (int)pass.depthLoadOp, pass.depthUniformClear ? 1 : 0, pass.msaaSamples, pass.hasStencil ? 1 : 0);
      if (pass.colorSnapshotTarget) line += "+snapTarget";
      if (pass.outputSnapshot) line += "+outSnap";
      if (pass.deferColorResolve) line += "+deferResolve";
      if (pass.copySourceTexture) line += "+copySrc";
      if (!pass.paletteConvs.empty() || !pass.textureUpscales.empty()) line += "+conv";
      if (pass.replayBoundary) line += "+replayBoundary";
      if (pass.clearFolds) line += fmt::format("+folds{}", pass.clearFolds);
    }
    std::fprintf(stderr, "[MP6-EFB-PASSES2] frame %llu motion %d (ends #%d) material %d:%s\n",
                 (unsigned long long)frame.frameId, frame.motionView ? 1 : 0,
                 frame.motionEndPass == UINT32_MAX ? -1 : int(frame.motionEndPass), frame.materialView ? 1 : 0,
                 line.c_str());
  }
  static uint32_t lastTick = 0;
  if ((g_drawTag >> 16) == 0x05FFu) lastTick = g_drawTag & 0xFFFFu;
  uint32_t passes = 0, uniformClears = 0, dropped = 0, depthDiscards = 0, colorDiscards = 0, folds = 0;
  bool replay = false;
  for (const auto& pass : frame.renderPasses) {
    if (!pass.colorView || pass.colorView.Get() != webgpu::g_frameBuffer.view.Get()) continue;
    ++passes;
    replay |= pass.replayBoundary;
    uniformClears += pass.depthUniformClear ? 1 : 0;
    dropped += pass.discardable ? 1 : 0;
    depthDiscards += !pass.discardable && pass.depthStoreOp == wgpu::StoreOp::Discard ? 1 : 0;
    colorDiscards += !pass.discardable && pass.colorStoreOp == wgpu::StoreOp::Discard ? 1 : 0;
    folds += pass.clearFolds;
  }
  std::fprintf(stderr,
               "[MP6-EFB-PASSES] frame %llu tick %u %s%s efb %u uniformClear %u dropped %u depthDiscard %u "
               "colorDiscard %u folded %u\n",
               (unsigned long long)frame.frameId, lastTick, replay ? "replay" : "tick", frame.hidden ? " hidden" : "",
               passes, uniformClears, dropped, depthDiscards, colorDiscards, folds);
}
#endif

void end_frame(EndFrameCallback callback, uint64_t endSeq) {
  ZoneScoped;
  ASSERT(!g_inOffscreen, "end_frame called while offscreen rendering is active");
  ASSERT(g_currentRenderPass == UINT32_MAX, "end_frame called before finish finalized the current render pass");
  if (g_cpuFrameStart.time_since_epoch().count() != 0) {
    const auto cpuFrameTime = PresentClock::now() - g_cpuFrameStart;
    update_ema(g_cpuFrameTimeNs, duration_ns(cpuFrameTime));
    const double cpuFrameTimeMs = std::chrono::duration<double, std::milli>{cpuFrameTime}.count();
    TracyPlot("aurora: cpuFrameTimeMs", cpuFrameTimeMs);
  }
  auto& frame = current_frame_packet();
#ifndef AURORA_PLAYER_BUILD
  report_efb_pass_stats(frame);
#endif
  if (frame.hidden) g_hiddenEfbRead = frame.efbRead;
  if (frame.hidden || frame.held) {
    const uint32_t read = frame.efbRead ? std::min(g_drawsAtLastRead, g_drawCallCount) : 0;
    g_tickFrameReadMilli.store(g_drawCallCount != 0 ? static_cast<uint32_t>(uint64_t{read} * 1000 / g_drawCallCount) : 0,
                               std::memory_order_relaxed);
  }
#ifndef AURORA_PLAYER_BUILD
  frame.stats.drawCallCount = g_drawCallCount;
  frame.stats.mergedDrawCallCount = g_mergedDrawCallCount;
#endif
  frame.stats.lastVertSize = frame_stream_size(frame.verts);
  frame.stats.lastUniformSize = frame_stream_size(frame.uniforms);
  frame.stats.lastIndexSize = frame_stream_size(frame.indices);
  frame.stats.lastStorageSize = frame_stream_size(frame.storage);
#ifndef AURORA_PLAYER_BUILD
  frame.stats.lastTextureUploadSize = frame.textureUpload.size();
#endif

  const size_t frameSlot = g_recordingFrameSlot;
  const uint64_t frameId = frame.frameId;
  g_currentRenderPass = UINT32_MAX;
  for (auto& array : gx::g_gxState.arrays) {
    array.cachedRange = {};
  }
  gx::sweep_idle_textures();
  destroy_retired_textures();
  end_pipeline_frame();
  ++g_frameIndex;
  g_recordingFrame = nullptr;

#if defined(AURORA_GFX_DEBUG_GROUPS)
  if (!g_debugGroupStack.empty()) {
    for (auto& it : std::ranges::reverse_view(g_debugGroupStack)) {
      Log.warn("Debug group was not popped at end of frame: {}", it);
    }
    g_debugGroupStack.clear();
  }

  if (g_debugMarkers.size() > 0) {
    g_debugMarkers.clear();
  }
#endif

  const size_t stagingSlot = frame.stagingBuffer;
  render_worker::enqueue_end_frame(frameId, [frameId, frameSlot, stagingSlot, endSeq, callback = std::move(callback)]() mutable {
    auto& packet = g_framePackets[frameSlot];
    g_workerFrameSeq = endSeq;
#ifndef AURORA_PLAYER_BUILD
    g_workerFrameTiming = packet.workerTiming;
#endif
#ifdef __EMSCRIPTEN__
    {
      // This frame's passes bound the current buffers: its bytes go there.
      // Bytes past a buffer's end belong to draws whose ranges it cannot
      // hold; WebGPU drops that one frame (a validation error, not fatal on
      // the web), and a buffer more than half full is replaced by a larger
      // one for later frames.
      const auto upload = [&](ByteBuffer& host, WebRegion region, const wgpu::Buffer& dst) {
        auto& state = g_webRegions[region];
        const uint64_t needed = AURORA_ALIGN(host.size(), 4);
        if (needed > host.size()) {
          host.append_zeroes(needed - host.size());
        }
        const uint64_t used = std::min<uint64_t>(needed, state.capacity);
        if (used > 0) {
          g_queue.WriteBuffer(dst, 0, host.data(), used);
        }
        if (needed > state.capacity / 2) {
          grow_web_buffer(region, needed);
        }
        if (state.host.data() == nullptr) {
          state.host = std::move(host);
        }
      };
      upload(packet.verts.prefix, WebVerts, g_vertexBuffer);
      upload(packet.uniforms.prefix, WebUniforms, g_uniformBuffer);
      upload(packet.indices.prefix, WebIndices, g_indexBuffer);
      upload(packet.storage.prefix, WebStorage, g_storageBuffer);
      // Texture uploads were written with Queue::WriteTexture when queued.
    }
#else
    const uint64_t vertexPrefix = prepare_frame_overflow(packet.verts);
    const uint64_t uniformPrefix = prepare_frame_overflow(packet.uniforms);
    const uint64_t indexPrefix = prepare_frame_overflow(packet.indices);
    const uint64_t storagePrefix = prepare_frame_overflow(packet.storage);
    packet.textureOverflow.seal();
    g_stagingBuffers[stagingSlot].Unmap();
    // Vertex and uniform bindings stay valid across the spill. Earlier
    // passes already copied their ranges into the same GPU buffers.
    if (!packet.verts.tail.empty()) {
      upload_frame_tail(packet, packet.verts, g_vertexBuffer, VertexStagingOffset, vertexPrefix, packet.copied.verts);
      packet.copied.verts = packet.stats.lastVertSize;
    }
    if (!packet.uniforms.tail.empty()) {
      upload_frame_tail(packet, packet.uniforms, g_uniformBuffer, UniformStagingOffset, uniformPrefix, packet.copied.uniforms);
      packet.copied.uniforms = packet.stats.lastUniformSize;
    }
    // Earlier passes keep the shared buffers. The deferred suffix sees the
    // complete overflow streams at the same logical draw offsets.
    constexpr uint64_t overflowKeepFrames = 120;
    wgpu::Buffer sharedIndices;
    if (!packet.indices.tail.empty()) {
      upload_frame_overflow(packet, packet.indices, g_overflowIndices, IndexStagingOffset, indexPrefix,
                            g_cachedLimits.maxBufferSize, wgpu::BufferUsage::Index, "Frame Overflow Index Buffer");
      sharedIndices = std::exchange(g_indexBuffer, g_overflowIndices.buffer);
      packet.copied.indices = packet.stats.lastIndexSize;
    } else if (g_overflowIndices.buffer && packet.frameId - g_overflowIndices.lastFrame > overflowKeepFrames) {
      g_overflowIndices = {};
    }
    wgpu::Buffer sharedStorage;
    wgpu::BindGroup sharedStaticBindGroup;
    if (!packet.storage.tail.empty()) {
      const uint64_t limit = std::min(g_cachedLimits.maxBufferSize, g_cachedLimits.maxStorageBufferBindingSize);
      upload_frame_overflow(packet, packet.storage, g_overflowStorage, StorageStagingOffset, storagePrefix,
                            limit, wgpu::BufferUsage::Storage, "Frame Overflow Storage Buffer");
      sharedStorage = std::exchange(g_storageBuffer, g_overflowStorage.buffer);
      sharedStaticBindGroup = std::exchange(g_staticBindGroup, g_overflowStorage.bindGroup);
      packet.copied.storage = packet.stats.lastStorageSize;
    } else if (g_overflowStorage.buffer && packet.frameId - g_overflowStorage.lastFrame > overflowKeepFrames) {
      g_overflowStorage = {};
    }
#endif
    s_mappingStates[stagingSlot].store(BufferMapState::Unmapped, std::memory_order_release);
#ifdef _WIN32
#ifndef AURORA_PLAYER_BUILD
    static const bool readbackRequested = [] {
      const char* dump = std::getenv("MP6_FRAME_DUMP");
      return dump && *dump;
    }();
#else
    constexpr bool readbackRequested = false;
#endif
    // Native interop already defers these operations until the upload buffer
    // is unmapped. The complete EFB reader set is available at that point.
    // The next frame starts with a fresh EFB colour and depth clear.
    packet.unobservedEfbColor = packet.hidden && packet.hasNativeFrameEffect && !packet.externalEfbRead &&
                                !readbackRequested && !depth_peek::has_pending_snapshot();
#endif
    if (packet.deferHidden) drop_hidden_tail(packet);
    for (const auto& op : packet.deferredOps) {
      encode_op(packet.encoder, packet, op);
    }
#ifndef __EMSCRIPTEN__
    if (sharedIndices) g_indexBuffer = std::move(sharedIndices);
    if (sharedStorage) {
      g_staticBindGroup = std::move(sharedStaticBindGroup);
      g_storageBuffer = std::move(sharedStorage);
    }
#endif
    auto encoder = std::move(packet.encoder);
    const bool hiddenFrame = packet.hidden;
#ifndef AURORA_PLAYER_BUILD
    const auto stats = packet.stats;
#endif
    g_workerFrameOutput = packet.output;
    g_workerFrameOutput.rejected |= packet.workerOutputRejected;
    if (g_workerFrameOutput.rejected) {
      // A stale packet must not request another recovery after the native redraw.
      auto output = packet.output;
      output.rejected = false;
      if (frame_output_allows_present(output)) request_frame_output_recovery();
    }
    recycle_frame_packet(packet);
#ifndef AURORA_PLAYER_BUILD
    publish_completed_stats(stats);
#endif
    if (callback) {
      callback(encoder);
    }
#ifndef AURORA_PLAYER_BUILD
    {
      // MP6_TEST_GPU_SLOW_US=<n> (tests): a frame holds the renderer after it
      // is submitted, as a GPU that cannot keep up does: n microseconds for a
      // frame of 200 draws or more, less for fewer (measured only while a
      // capture counts the draws; otherwise every frame pays n).
      static const int64_t slowNs = [] {
        const char* env = std::getenv("MP6_TEST_GPU_SLOW_US");
        return env != nullptr && *env != 0 ? int64_t{std::atoll(env)} * 1000 : int64_t{0};
      }();
      if (slowNs > 0) {
        const uint32_t drawn = encodedDraws;
        const int64_t cost = drawn == DrawCountUnavailable ? slowNs
                             : slowNs * std::min<int64_t>(drawn, 200) / 200;
        (void)hiddenFrame;
        const auto until = std::chrono::steady_clock::now() + std::chrono::nanoseconds{cost};
        while (std::chrono::steady_clock::now() < until) {
        }
      }
    }
    encodedDraws = DrawCountUnavailable;
#endif
    raytracing::after_submit();
#ifndef AURORA_PLAYER_BUILD
    g_workerFrameTiming = {};
#endif
    g_workerFrameOutput = {};
    g_workerFrameSeq = 0;
    // End-frame commands retire in order, including frames with no visible
    // draw. Publish only after every callback has finished using its inputs.
    g_retiredFrameId.store(frameId, std::memory_order_release);
    g_frameSlots.release(frameSlot);
    render_worker::notify_progress();
    expire_cached_bind_groups();
    map_staging_buffer(stagingSlot, true);
    process_events();
  });
}

uint32_t current_frame() noexcept { return g_frameIndex; }

static void expire_cached_bind_groups() {
  std::lock_guard lock{g_bindGroupCacheMutex};
  const auto frameIndex = g_frameIndex.load(std::memory_order_relaxed);
  if (g_cachedBindGroups.empty() || frameIndex == UINT32_MAX || frameIndex % BindGroupCacheSweepPeriod != 0) {
    return;
  }

  ZoneScoped;
  for (auto it = g_cachedBindGroups.begin(); it != g_cachedBindGroups.end();) {
    if (frameIndex - it->second.lastUsedFrame > BindGroupCacheRetainFrames) {
      g_cachedBindGroups.erase(it++);
    } else {
      ++it;
    }
  }
}

static constexpr uint32_t align_down_copy_offset(uint32_t value) noexcept { return value & ~3u; }

static void copy_staging_buffer_range(wgpu::CommandEncoder& cmd, const FramePacket& frame, uint32_t& copied,
                                      uint32_t highWater, uint64_t stagingOffset, const wgpu::Buffer& dst) {
  if (highWater <= copied) {
    return;
  }
#ifdef __EMSCRIPTEN__
  // Already written to dst by Queue::WriteBuffer before the frame's commands.
  (void)cmd, (void)frame, (void)stagingOffset, (void)dst;
  copied = std::max(copied, highWater);
  return;
#endif
  const uint32_t copyStart = align_down_copy_offset(copied);
  const uint32_t copyEnd = AURORA_ALIGN(highWater, 4);
  cmd.CopyBufferToBuffer(g_stagingBuffers[frame.stagingBuffer], stagingOffset + copyStart, dst, copyStart,
                         copyEnd - copyStart);
  copied = highWater;
#ifndef AURORA_PLAYER_BUILD
  // [MP6] MP6_STAGING_STATS=1: bytes copied from staging per frame and copies
  // per frame, averaged and logged every 240 frames (diagnostic).
  static const bool stats = [] {
    const char* env = std::getenv("MP6_STAGING_STATS");
    return env != nullptr && env[0] == '1';
  }();
  if (stats) {
    static uint64_t bytes = 0, copies = 0, frames = 0, lastFrame = 0;
    if (frame.frameId != lastFrame) {
      lastFrame = frame.frameId;
      if (++frames == 240) {
        Log.info("[MP6-STAGING] {:.0f} KB in {:.1f} copies a frame", bytes / 1024.0 / frames, double(copies) / frames);
        bytes = copies = frames = 0;
      }
    }
    bytes += copyEnd - copyStart;
    ++copies;
  }
#endif
}

static bool needs_staging_copy(const FramePacket& frame, const FrameOp& op) {
  const auto& highWater = op.highWater;
  if (highWater.verts > frame.copied.verts || highWater.uniforms > frame.copied.uniforms ||
      highWater.indices > frame.copied.indices || highWater.storage > frame.copied.storage) {
    return true;
  }
  if constexpr (UseTextureBuffer) {
    return highWater.textureUploadCount > frame.copied.textureUploadCount;
  }
  return false;
}

// Queue writes can modify Dawn's pending command list. Issue them from
// the same worker that submits that list, before any pass can sample them.
static bool write_packed_texture(const TextureUpload& item) {
  if (item.packed.empty()) return false;
  g_queue.WriteTexture(&item.tex, item.packed.data(), item.packed.size(), &item.layout, &item.size);
  return true;
}

static void copy_staging_to_high_water(wgpu::CommandEncoder& cmd, FramePacket& frame, const FrameOp& op) {
  if (!needs_staging_copy(frame, op)) {
    return;
  }
  const webgpu::gpu_prof::Zone zone{cmd, "Staging copies"};
  const auto& highWater = op.highWater;
  copy_staging_buffer_range(cmd, frame, frame.copied.verts, highWater.verts, VertexStagingOffset, g_vertexBuffer);
  copy_staging_buffer_range(cmd, frame, frame.copied.uniforms, highWater.uniforms, UniformStagingOffset,
                            g_uniformBuffer);
  copy_staging_buffer_range(cmd, frame, frame.copied.indices, highWater.indices, IndexStagingOffset, g_indexBuffer);
  copy_staging_buffer_range(cmd, frame, frame.copied.storage, highWater.storage, StorageStagingOffset, g_storageBuffer);

  if constexpr (UseTextureBuffer) {
    for (const auto* upload : op.textureUploads) {
      const auto& item = *upload;
      if (write_packed_texture(item)) continue;
      const wgpu::TexelCopyBufferInfo buf{
          .layout =
              wgpu::TexelCopyBufferLayout{
                  .offset = item.buffer ? item.layout.offset : item.layout.offset + TextureUploadStagingOffset,
                  .bytesPerRow = AURORA_ALIGN(item.layout.bytesPerRow, 256),
                  .rowsPerImage = item.layout.rowsPerImage,
              },
          .buffer = item.buffer ? item.buffer : g_stagingBuffers[frame.stagingBuffer],
      };
      cmd.CopyBufferToTexture(&buf, &item.tex, &item.size);
    }
    frame.copied.textureUpload = highWater.textureUpload;
    frame.copied.textureUploadCount = highWater.textureUploadCount;
  }
}

static bool ensure_resident_heaps() {
  if (s_residentVertex) return true;
  const wgpu::BufferDescriptor vertex{
      .label = "Resident vertex heap",
      .usage = wgpu::BufferUsage::Storage | wgpu::BufferUsage::CopyDst,
      .size = gx::resident::VertexHeapBytes,
  };
  const wgpu::BufferDescriptor index{
      .label = "Resident index heap",
      .usage = wgpu::BufferUsage::Index | wgpu::BufferUsage::CopyDst,
      .size = gx::resident::IndexHeapBytes,
  };
  s_residentVertex = g_device.CreateBuffer(&vertex);
  s_residentIndex = g_device.CreateBuffer(&index);
  return s_residentVertex && s_residentIndex;
}

// Before anything a frame encodes: queue writes precede the frame's submit.
static void apply_resident_uploads() {
  auto uploads = gx::resident::take_uploads();
  if (uploads.empty() || !ensure_resident_heaps()) return;
  for (const auto& upload : uploads) {
    g_queue.WriteBuffer(upload.index ? s_residentIndex : s_residentVertex, upload.offset, upload.bytes.data(),
                        upload.bytes.size());
  }
}

const wgpu::BindGroup& resident_bind_group(bool residentArrays) {
  static const wgpu::BindGroup none;
  if (residentArrays) {
    if (!s_residentVertex) return none;
    if (!s_residentFullGroup) {
      const std::array entries{
          wgpu::BindGroupEntry{.binding = 0, .buffer = s_residentVertex},
          wgpu::BindGroupEntry{.binding = 1, .buffer = s_residentVertex},
      };
      const wgpu::BindGroupDescriptor descriptor{
          .label = "Resident bind group (arrays)",
          .layout = g_staticBindGroupLayout,
          .entryCount = entries.size(),
          .entries = entries.data(),
      };
      s_residentFullGroup = g_device.CreateBindGroup(&descriptor);
    }
    return s_residentFullGroup;
  }
  if (!s_residentVertex || !g_storageBuffer) return none;
  // The frame's storage buffer may be a larger overflow buffer this frame.
  if (!s_residentGroup || s_residentGroupStorage != g_storageBuffer.Get()) {
    const std::array entries{
        wgpu::BindGroupEntry{.binding = 0, .buffer = s_residentVertex},
        wgpu::BindGroupEntry{.binding = 1, .buffer = g_storageBuffer},
    };
    const wgpu::BindGroupDescriptor descriptor{
        .label = "Resident bind group",
        .layout = g_staticBindGroupLayout,
        .entryCount = entries.size(),
        .entries = entries.data(),
    };
    s_residentGroup = g_device.CreateBindGroup(&descriptor);
    s_residentGroupStorage = g_storageBuffer.Get();
  }
  return s_residentGroup;
}

const wgpu::Buffer& resident_index_buffer() { return s_residentIndex; }

static void encode_op(wgpu::CommandEncoder& cmd, FramePacket& frame, const FrameOp& op) {
  auto* previousFrame = std::exchange(g_encodingFrame, &frame);
  apply_resident_uploads();
  copy_staging_to_high_water(cmd, frame, op);
  switch (op.type) {
  case FrameOpType::RenderPass:
    if (op.renderPass != nullptr) {
      render(cmd, frame, *op.renderPass, op.index);
    }
    break;
  case FrameOpType::TextureCopy:
    if (op.textureCopy != nullptr) {
      const webgpu::gpu_prof::Zone zone{cmd, "Texture copy"};
      cmd.CopyTextureToTexture(&op.textureCopy->src, &op.textureCopy->dst, &op.textureCopy->size);
    }
    break;
  case FrameOpType::EncoderTask:
    if (op.encoderTask != nullptr && !op.encoderTask->skipped) {
      execute_encoder_task(cmd, frame, *op.encoderTask);
    }
    break;
  }
  g_encodingFrame = previousFrame;
}

static wgpu::StoreOp depth_store_op(const RenderPass& pass, bool captureDepthSnapshot) {
  // The next frame clears EFB depth. Only completed-frame depth readers need
  // its final store; intermediate AO/task/continuation dependencies still do.
  if (pass.finalEfb && !captureDepthSnapshot && !pass.snapshotDepthDst &&
      (!pass.resolveTarget || !gx::is_depth_format(pass.resolveFormat))) {
    return wgpu::StoreOp::Discard;
  }
  return pass.depthStoreOp;
}

#ifndef AURORA_PLAYER_BUILD
// [MP6] MP6_DRAW_VISIBILITY=1: which draws reach the picture. Every 120th
// frame each GX draw runs inside an occlusion query; the frame's results are
// read when the next sampled frame starts and printed as one report:
// draws, draws rejected before the GPU, and draws that passed no sample
// (behind something, off the target, or cut away by the alpha test), with
// the triangles they carried. Diagnostic only.
namespace vis {
struct Draw {
  uint32_t indices;
  uint32_t pass;
  PipelineRef pipeline;
  bool scene;
  bool rejected; // MP6_DRAW_VISIBILITY=2: rejected by the frustum test, drawn to check it
  bool bounded;  // the draw carried position bounds
};
constexpr uint32_t MaxQueries = 4096;
static wgpu::QuerySet g_set;
static wgpu::Buffer g_resolve, g_read;
static std::vector<Draw> g_draws, g_pending;
static std::vector<std::string> g_passLabels, g_pendingLabels;
static uint64_t g_frameId = UINT64_MAX;
static bool g_sampling = false, g_readPending = false;
static uint32_t g_passBase = 0, g_rejected = 0, g_pendingRejected = 0;
static uint64_t g_scenePixels = 0, g_pendingScenePixels = 0; // of the largest scene target
static uint64_t g_pendingFrame = 0;

// From MP6_DRAW_VISIBILITY, or aurora_gx_draw_visibility() at run time.
static std::atomic<int> g_mode{-1};
static int mode() {
  int value = g_mode.load(std::memory_order_relaxed);
  if (value < 0) {
    const char* env = std::getenv("MP6_DRAW_VISIBILITY");
    value = env != nullptr && (env[0] == '1' || env[0] == '2') ? env[0] - '0' : 0;
    g_mode.store(value, std::memory_order_relaxed);
  }
  return value;
}
static bool enabled() { return mode() != 0; }

static void report() {
  const uint64_t size = uint64_t{MaxQueries} * 8;
  wgpu::MapAsyncStatus mapStatus = wgpu::MapAsyncStatus::Error;
  const auto future = g_read.MapAsync(wgpu::MapMode::Read, 0, size, wgpu::CallbackMode::WaitAnyOnly,
                                      [&](wgpu::MapAsyncStatus status, wgpu::StringView) { mapStatus = status; });
  if (webgpu::g_instance.WaitAny(future, 2'000'000'000) != wgpu::WaitStatus::Success ||
      mapStatus != wgpu::MapAsyncStatus::Success) {
    return;
  }
  const auto* samples = static_cast<const uint64_t*>(g_read.GetConstMappedRange(0, size));
  if (samples != nullptr) {
    uint32_t sceneDraws = 0, sceneHidden = 0, otherDraws = 0, otherHidden = 0;
    uint64_t sceneIndices = 0, sceneHiddenIndices = 0;
    std::array<uint32_t, 5> hiddenBySize{}; // <=6, <=24, <=96, <=384, more indices
    std::vector<std::pair<uint32_t, uint32_t>> perPass(g_pendingLabels.size()); // draws, hidden
    uint32_t rejectedChecked = 0, rejectedVisible = 0;
    for (size_t i = 0; i < g_pending.size(); ++i) {
      const Draw& draw = g_pending[i];
      const bool hidden = samples[i] == 0;
      if (draw.rejected) {
        ++rejectedChecked;
        rejectedVisible += !hidden;
        continue;
      }
      if (draw.pass < perPass.size()) {
        ++perPass[draw.pass].first;
        perPass[draw.pass].second += hidden;
      }
      if (!draw.scene) {
        ++otherDraws;
        otherHidden += hidden;
        continue;
      }
      ++sceneDraws;
      sceneIndices += draw.indices;
      if (hidden) {
        ++sceneHidden;
        sceneHiddenIndices += draw.indices;
        ++hiddenBySize[draw.indices <= 6 ? 0 : draw.indices <= 24 ? 1 : draw.indices <= 96 ? 2 : draw.indices <= 384 ? 3 : 4];
      }
    }
    std::fprintf(stderr,
                 "[MP6-DRAW-VISIBILITY] frame %llu: scene draws %u, no sample passed %u (%.0f%%), indices %llu, in "
                 "hidden draws %llu (%.0f%%); rejected before the GPU %u; other passes %u draws, %u hidden\n",
                 (unsigned long long)g_pendingFrame, sceneDraws, sceneHidden,
                 sceneDraws ? 100.0 * sceneHidden / sceneDraws : 0.0, (unsigned long long)sceneIndices,
                 (unsigned long long)sceneHiddenIndices, sceneIndices ? 100.0 * sceneHiddenIndices / sceneIndices : 0.0,
                 g_pendingRejected, otherDraws, otherHidden);
    std::fprintf(stderr, "[MP6-DRAW-VISIBILITY]   hidden by size (indices <=6, <=24, <=96, <=384, more): %u %u %u %u %u; passes:",
                 hiddenBySize[0], hiddenBySize[1], hiddenBySize[2], hiddenBySize[3], hiddenBySize[4]);
    for (size_t i = 0; i < perPass.size(); ++i) {
      if (perPass[i].first != 0) {
        std::fprintf(stderr, " %s %u/%u", g_pendingLabels[i].empty() ? "Scene" : g_pendingLabels[i].c_str(),
                     perPass[i].second, perPass[i].first);
      }
    }
    std::fprintf(stderr, "\n");
    {
      // The hidden draws the frustum test had no say in (no bounds: skinned,
      // immediate vertices, lines) against those it kept (bounds on screen:
      // behind something, or cut away by the alpha test).
      uint32_t boundedHidden = 0, unboundedHidden = 0, unboundedDraws = 0;
      uint64_t boundedHiddenIndices = 0, unboundedHiddenIndices = 0;
      for (size_t i = 0; i < g_pending.size(); ++i) {
        const Draw& draw = g_pending[i];
        if (!draw.scene || draw.rejected) continue;
        unboundedDraws += !draw.bounded;
        if (samples[i] != 0) continue;
        if (draw.bounded) {
          ++boundedHidden;
          boundedHiddenIndices += draw.indices;
        } else {
          ++unboundedHidden;
          unboundedHiddenIndices += draw.indices;
        }
      }
      std::fprintf(stderr,
                   "[MP6-DRAW-VISIBILITY]   hidden with bounds on screen %u (%llu indices); hidden without bounds %u "
                   "(%llu indices) of %u draws without bounds\n",
                   boundedHidden, (unsigned long long)boundedHiddenIndices, unboundedHidden,
                   (unsigned long long)unboundedHiddenIndices, unboundedDraws);
    }
    if (mode() == 2) {
      std::fprintf(stderr, "[MP6-DRAW-VISIBILITY]   check: %u rejected draws drawn anyway, %u of them passed a sample%s\n",
                   rejectedChecked, rejectedVisible, rejectedVisible ? "  <-- WRONG REJECTION" : "");
    }
  }
  g_read.Unmap();
}

// Called for every render pass; true when its draws are to be queried.
static bool pass_begin(const FramePacket& frame, const RenderPass& passInfo) {
  if (!enabled()) {
    return false;
  }
  if (frame.frameId != g_frameId) {
    g_frameId = frame.frameId;
    const bool sample = frame.frameId % 120 == 0;
    if (sample) {
      if (g_readPending) {
        report();
        g_readPending = false;
      }
      if (!g_set) {
        const wgpu::QuerySetDescriptor setDesc{.label = "Draw visibility", .type = wgpu::QueryType::Occlusion, .count = MaxQueries};
        g_set = webgpu::g_device.CreateQuerySet(&setDesc);
        const wgpu::BufferDescriptor resolveDesc{.usage = wgpu::BufferUsage::QueryResolve | wgpu::BufferUsage::CopySrc,
                                                 .size = uint64_t{MaxQueries} * 8};
        g_resolve = webgpu::g_device.CreateBuffer(&resolveDesc);
        const wgpu::BufferDescriptor readDesc{.usage = wgpu::BufferUsage::MapRead | wgpu::BufferUsage::CopyDst,
                                              .size = uint64_t{MaxQueries} * 8};
        g_read = webgpu::g_device.CreateBuffer(&readDesc);
      }
      g_draws.clear();
      g_passLabels.clear();
      g_rejected = 0;
      g_scenePixels = 0;
    } else if (g_sampling) {
      // The sampled frame is complete: its results are read at the next one.
      g_pending = g_draws;
      g_pendingLabels = g_passLabels;
      g_pendingRejected = g_rejected;
      g_pendingScenePixels = g_scenePixels;
      g_readPending = true;
    }
    g_sampling = sample;
  }
  if (!g_sampling) {
    return false;
  }
  g_pendingFrame = frame.frameId;
  if (passInfo.scenePass) {
    g_scenePixels = std::max(g_scenePixels, uint64_t{passInfo.targetSize.width} * passInfo.targetSize.height);
  }
  g_passBase = static_cast<uint32_t>(g_draws.size());
  g_passLabels.push_back(passInfo.label);
  return true;
}

static void pass_end(wgpu::CommandEncoder& cmd) {
  const uint32_t count = static_cast<uint32_t>(g_draws.size()) - g_passBase;
  if (count == 0) {
    return;
  }
  cmd.ResolveQuerySet(g_set, g_passBase, count, g_resolve, uint64_t{g_passBase} * 8);
  cmd.CopyBufferToBuffer(g_resolve, uint64_t{g_passBase} * 8, g_read, uint64_t{g_passBase} * 8, uint64_t{count} * 8);
}
static bool g_passQueried = false;
static bool g_passScene = false;

// The three places render_pass meets the diagnostic.
static bool checks_rejected() { return g_passQueried && mode() == 2 && g_draws.size() < MaxQueries; }
static void note_rejected() {
  if (g_passQueried) ++g_rejected;
}
static bool begin_draw(const wgpu::RenderPassEncoder& pass, const gx::DrawData& draw, bool rejected) {
  if (!g_passQueried || g_draws.size() >= MaxQueries) return false;
  pass.BeginOcclusionQuery(static_cast<uint32_t>(g_draws.size()));
  g_draws.push_back({draw.indexCount != 0 ? draw.indexCount : draw.vtxCount,
                     static_cast<uint32_t>(g_passLabels.size() - 1), draw.pipeline, g_passScene, rejected,
                     draw.positionBounds.count != 0});
  return true;
}
} // namespace vis


// [MP6] MP6_GPU_DRAW_TIMES=1 (diagnostic): every 240th frame each render pass
// writes a GPU timestamp before each draw and at its end, and the next sampled
// frame prints the costliest draws: what a draw cost the GPU from the start of
// the one before it until its own start is the previous draw's time. On a tile
// GPU binning and resolve costs land on a pass's first and last draws.
// MP6_GPU_DRAW_TIMES_EVERY=<n> samples every nth frame instead (n >= 2: the
// read-back of one sample happens when the next one starts).
// MP6_GPU_DRAW_TIMES_ROWS=<n> prints the n costliest draws (default 40).
// Each row carries the draw's GX2_SET_DRAW_TAG (game-side identity, see
// GX2SetDrawTag) and its scissor share of the target. Each GX draw of a
// sampled pass also runs in an occlusion query ("px": samples that passed
// depth and alpha test, as a share of the target; 0 = the draw changed
// nothing) unless MP6_DRAW_VISIBILITY is querying that pass.
// Needs ChromiumExperimentalTimestampQueryInsidePasses.
namespace dt {
struct Draw {
  uint32_t pass = 0; // index into g_labels
  uint32_t indices = 0;
  uint64_t pipeline = 0;
  uint64_t textures = 0;
  uint32_t kind = 0; // 0 GX, 1 clear, 2 RmlUi, 3 pass end
  float area = 0.f;  // viewport share of the target (GX)
  uint32_t tag = 0;  // GX2_SET_DRAW_TAG of the command
  float scissor = 1.f; // scissor share of the target
  bool occluded = false; // ran inside an occlusion query (slot = its own index)
  float targetPixels = 1.f;
};
constexpr uint32_t MaxQueries = 8192;
static wgpu::QuerySet g_set, g_occSet;
static wgpu::Buffer g_resolve, g_read, g_occResolve, g_occRead;
static bool g_passOccluded = false;
static std::vector<Draw> g_draws, g_pending;
static std::vector<std::string> g_labels, g_pendingLabels;
static uint64_t g_frameId = UINT64_MAX, g_pendingFrame = 0;
static bool g_sampling = false, g_readPending = false, g_passTimed = false;
static uint32_t g_passBase = 0;

static bool enabled() {
  static const bool on = [] {
    const char* env = std::getenv("MP6_GPU_DRAW_TIMES");
    return env != nullptr && env[0] == '1' &&
           webgpu::g_device.HasFeature(wgpu::FeatureName::ChromiumExperimentalTimestampQueryInsidePasses);
  }();
  return on;
}

static uint64_t every() {
  static const uint64_t n = [] {
    const char* env = std::getenv("MP6_GPU_DRAW_TIMES_EVERY");
    const long v = env != nullptr ? std::strtol(env, nullptr, 10) : 0;
    return v >= 2 ? uint64_t(v) : uint64_t{240};
  }();
  return n;
}

static size_t rows_printed() {
  static const size_t n = [] {
    const char* env = std::getenv("MP6_GPU_DRAW_TIMES_ROWS");
    const long v = env != nullptr ? std::strtol(env, nullptr, 10) : 0;
    return v > 0 ? size_t(v) : size_t{40};
  }();
  return n;
}

static void report() {
  const uint64_t size = uint64_t{MaxQueries} * 8;
  wgpu::MapAsyncStatus mapStatus = wgpu::MapAsyncStatus::Error;
  const auto future = g_read.MapAsync(wgpu::MapMode::Read, 0, size, wgpu::CallbackMode::WaitAnyOnly,
                                      [&](wgpu::MapAsyncStatus status, wgpu::StringView) { mapStatus = status; });
  if (webgpu::g_instance.WaitAny(future, 2'000'000'000) != wgpu::WaitStatus::Success ||
      mapStatus != wgpu::MapAsyncStatus::Success) {
    return;
  }
  const auto* t = static_cast<const uint64_t*>(g_read.GetConstMappedRange(0, size));
  wgpu::MapAsyncStatus occStatus = wgpu::MapAsyncStatus::Error;
  const auto occFuture = g_occRead.MapAsync(wgpu::MapMode::Read, 0, size, wgpu::CallbackMode::WaitAnyOnly,
                                            [&](wgpu::MapAsyncStatus status, wgpu::StringView) { occStatus = status; });
  const bool occMapped = webgpu::g_instance.WaitAny(occFuture, 2'000'000'000) == wgpu::WaitStatus::Success &&
                         occStatus == wgpu::MapAsyncStatus::Success;
  const auto* occ = occMapped ? static_cast<const uint64_t*>(g_occRead.GetConstMappedRange(0, size)) : nullptr;
  if (t != nullptr && g_pending.size() > 1) {
    struct Row {
      double us;
      size_t i;
    };
    std::vector<Row> rows;
    std::vector<double> perPass(g_pendingLabels.size(), 0.0);
    double total = 0.0, smallUs = 0.0;
    uint32_t small = 0;
    for (size_t i = 0; i + 1 < g_pending.size(); ++i) {
      if (g_pending[i].kind == 3 || g_pending[i + 1].pass != g_pending[i].pass) continue;
      const double us = t[i + 1] >= t[i] ? double(t[i + 1] - t[i]) / 1000.0 : 0.0;
      rows.push_back({us, i});
      perPass[g_pending[i].pass] += us;
      total += us;
      if (us < 2.0) {
        ++small;
        smallUs += us;
      }
    }
    std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) { return a.us > b.us; });
    if (occ != nullptr) {
      // MP6_DRAW_ALPHA_DEAD=2: draws the alpha-dead test would drop were drawn
      // with this tag; any that passes a sample disproves the test.
      static uint64_t deadTotal = 0, deadVisible = 0;
      uint32_t dead = 0, visible = 0;
      for (size_t i = 0; i < g_pending.size(); ++i) {
        const Draw& d = g_pending[i];
        if (d.kind != 0 || d.tag != AlphaDeadCheckTag || !d.occluded) continue;
        ++dead;
        if (occ[i] != 0) ++visible;
      }
      // MP6_EFB_UNIFORM_DEPTH=2: a check that passed a sample found a depth
      // other than the one the tracking would have cleared to.
      static uint64_t depthTotal = 0, depthDiffer = 0;
      uint32_t checks = 0, differ = 0;
      for (size_t i = 0; i < g_pending.size(); ++i) {
        const Draw& d = g_pending[i];
        if (d.kind != 1 || d.tag != UniformDepthCheckTag || !d.occluded) continue;
        ++checks;
        if (occ[i] != 0) ++differ;
      }
      if (checks != 0) {
        depthTotal += checks;
        depthDiffer += differ;
        std::fprintf(stderr,
                     "[MP6-GPU-DRAWS] uniform-depth check: frame %llu: %u passes, %u not uniform (so far %llu passes, "
                     "%llu not uniform)\n",
                     (unsigned long long)g_pendingFrame, checks, differ, (unsigned long long)depthTotal,
                     (unsigned long long)depthDiffer);
      }
      if (dead != 0) {
        deadTotal += dead;
        deadVisible += visible;
        std::fprintf(stderr, "[MP6-GPU-DRAWS] alpha-dead check: frame %llu: %u draws, %u passed a sample (so far %llu draws, %llu passed)\n",
                     (unsigned long long)g_pendingFrame, dead, visible, (unsigned long long)deadTotal,
                     (unsigned long long)deadVisible);
      }
    }
    // The last tag of the frame (MP6: the game tick, see mp6_fi_model.c).
    uint32_t lastTag = 0;
    for (const Draw& d : g_pending) {
      if (d.kind != 3) lastTag = d.tag;
    }
    std::fprintf(stderr, "[MP6-GPU-DRAWS] frame %llu: %zu draws, %.1f us; %u draws under 2 us sum %.1f us; last tag %08x\n",
                 (unsigned long long)g_pendingFrame, rows.size(), total, small, smallUs, lastTag);
    for (size_t p = 0; p < perPass.size(); ++p) {
      if (perPass[p] > 0.0)
        std::fprintf(stderr, "[MP6-GPU-DRAWS]   pass %zu %s: %.1f us\n", p,
                     g_pendingLabels[p].empty() ? "Scene" : g_pendingLabels[p].c_str(), perPass[p]);
    }
    for (size_t r = 0; r < rows.size() && r < rows_printed(); ++r) {
      const Draw& d = g_pending[rows[r].i];
      std::fprintf(stderr, "[MP6-GPU-DRAWS]   %7.1f us  #%zu pass %u %s indices %u area %.0f%% sc %.0f%% tag %08x pipe %016llx tex %016llx  %s\n",
                   rows[r].us, rows[r].i, d.pass, d.kind == 0 ? "gx" : d.kind == 1 ? "clear" : "rml", d.indices,
                   d.area * 100.0, d.scissor * 100.0, d.tag, (unsigned long long)d.pipeline,
                   (unsigned long long)d.textures, d.kind == 0 ? gx_pipeline_name(d.pipeline).c_str() : "");
      if (occ != nullptr && d.occluded) {
        std::fprintf(stderr, "[MP6-GPU-DRAWS]            px %.1f%% (%llu)\n",
                     100.0 * double(occ[rows[r].i]) / std::max(1.f, d.targetPixels),
                     (unsigned long long)occ[rows[r].i]);
      }
    }
  }
  if (occMapped) g_occRead.Unmap();
  g_read.Unmap();
}

static bool pass_begin(const FramePacket& frame, const RenderPass& passInfo) {
  g_passTimed = false;
  if (!enabled()) return false;
  if (frame.frameId != g_frameId) {
    g_frameId = frame.frameId;
    const bool sample = frame.frameId % every() == 0;
    if (sample) {
      if (g_readPending) {
        report();
        g_readPending = false;
      }
      if (!g_set) {
        const wgpu::QuerySetDescriptor setDesc{.label = "Draw times", .type = wgpu::QueryType::Timestamp, .count = MaxQueries};
        g_set = webgpu::g_device.CreateQuerySet(&setDesc);
        const wgpu::BufferDescriptor resolveDesc{.usage = wgpu::BufferUsage::QueryResolve | wgpu::BufferUsage::CopySrc,
                                                 .size = uint64_t{MaxQueries} * 8};
        g_resolve = webgpu::g_device.CreateBuffer(&resolveDesc);
        const wgpu::BufferDescriptor readDesc{.usage = wgpu::BufferUsage::MapRead | wgpu::BufferUsage::CopyDst,
                                              .size = uint64_t{MaxQueries} * 8};
        g_read = webgpu::g_device.CreateBuffer(&readDesc);
        const wgpu::QuerySetDescriptor occDesc{.label = "Draw samples", .type = wgpu::QueryType::Occlusion, .count = MaxQueries};
        g_occSet = webgpu::g_device.CreateQuerySet(&occDesc);
        g_occResolve = webgpu::g_device.CreateBuffer(&resolveDesc);
        g_occRead = webgpu::g_device.CreateBuffer(&readDesc);
      }
      g_draws.clear();
      g_labels.clear();
    } else if (g_sampling) {
      g_pending = g_draws;
      g_pendingLabels = g_labels;
      g_readPending = true;
    }
    g_sampling = sample;
  }
  if (!g_sampling || g_draws.size() + 2 >= MaxQueries) return false;
  g_pendingFrame = frame.frameId;
  g_passBase = static_cast<uint32_t>(g_draws.size());
  g_labels.push_back(passInfo.label);
  g_passTimed = true;
  return true;
}

// The draw's slot, or UINT32_MAX when it is not timed.
static uint32_t stamp(const wgpu::RenderPassEncoder& pass, Draw draw) {
  if (!g_passTimed || g_draws.size() + 2 >= MaxQueries) return UINT32_MAX;
  draw.pass = static_cast<uint32_t>(g_labels.size() - 1);
  const auto slot = static_cast<uint32_t>(g_draws.size());
  pass.WriteTimestamp(g_set, slot);
  g_draws.push_back(draw);
  return slot;
}

// A GX draw's occlusion query (pass_begin attached g_occSet to the pass).
static bool begin_samples(const wgpu::RenderPassEncoder& pass, uint32_t slot, float targetPixels) {
  if (!g_passOccluded || slot == UINT32_MAX) return false;
  g_draws[slot].occluded = true;
  g_draws[slot].targetPixels = targetPixels;
  pass.BeginOcclusionQuery(slot);
  return true;
}

static void pass_end(const wgpu::RenderPassEncoder& pass) {
  if (!g_passTimed) return;
  Draw end{};
  end.kind = 3;
  stamp(pass, end);
}

static void resolve(wgpu::CommandEncoder& cmd) {
  if (!g_passTimed) return;
  g_passTimed = false;
  const uint32_t count = static_cast<uint32_t>(g_draws.size()) - g_passBase;
  if (count == 0) return;
  cmd.ResolveQuerySet(g_set, g_passBase, count, g_resolve, uint64_t{g_passBase} * 8);
  cmd.CopyBufferToBuffer(g_resolve, uint64_t{g_passBase} * 8, g_read, uint64_t{g_passBase} * 8, uint64_t{count} * 8);
  if (g_passOccluded) {
    g_passOccluded = false;
    // Unqueried slots resolve as zero; only rows marked occluded are printed.
    cmd.ResolveQuerySet(g_occSet, g_passBase, count, g_occResolve, uint64_t{g_passBase} * 8);
    cmd.CopyBufferToBuffer(g_occResolve, uint64_t{g_passBase} * 8, g_occRead, uint64_t{g_passBase} * 8,
                           uint64_t{count} * 8);
  }
}
} // namespace dt
#endif


static void render(wgpu::CommandEncoder& cmd, FramePacket& frame, RenderPass& passInfo, uint32_t passIndex) {
  ZoneScoped;
  if (!passInfo.sealed) {
    return;
  }

  for (const auto& conv : passInfo.paletteConvs) {
    tex_palette_conv::run(cmd, conv);
  }
  for (const auto& upscale : passInfo.textureUpscales) {
    tex_upscale::run(cmd, upscale);
  }
  if (passInfo.discardable) {
    // This pass has no effect and can be safely discarded (e.g. an empty EFB segment between two back-to-back pass
    // breaks, or an unresolved offscreen pass).
    return;
  }
  // [MP6] 0008: a hidden frame is never presented, so a pass whose output
  // nothing else reads (no GX copy, snapshot, export or depth peek) is dropped,
  // unless a later pass of the frame reads the EFB it feeds (note_efb_read).
  if (passInfo.hiddenDroppable && !passInfo.has_consumer() && !passInfo.captureDepthSnapshot) {
    return;
  }
  if (passInfo.hiddenTail) {
    return; // nothing in this hidden frame reads it or anything after it
  }

  if (const auto& seed = passInfo.coverageDepth; seed.src) {
    const auto area = gx_draw_bounds(passInfo);
    if (area.width && area.height) {
      ClipRect clip{};
      if (area.width != passInfo.targetSize.width || area.height != passInfo.targetSize.height)
        clip = {int32_t(area.x), int32_t(area.y), int32_t(area.width), int32_t(area.height)};
      tex_copy_conv::snapshot_depth(cmd, seed.src, seed.samples, seed.dst, clip);
    }
  }

  // Decide before encoding the attachment store. A request arriving after
  // this check remains pending for the next frame, never reads discarded depth.
  const bool captureDepthSnapshot = passInfo.captureDepthSnapshot && !frame.unobservedEfbColor &&
                                    depth_peek::needs_frame_snapshot();

  // [MP6] aurora-patches/0020: an empty back-to-back-copy segment contributes
  // nothing to the EFB and its resolve target is already current, so encoding
  // the render pass would only cost a store + reload of the multisampled
  // color+depth attachment and a redundant resolve. Fall straight through to
  // the copy. Never set when msaaSamples == 1.
  if (!passInfo.skipRenderPass) {
    // [MP6] EFB passes of a motion-vector frame write a second target. It
    // starts the frame at zero motion and accumulates across the EFB passes.
    const bool motion = frame.motionView && passIndex < frame.motionEndPass &&
                        passInfo.colorView.Get() == frame.efbView.Get();
    const bool clearMotion = motion && !std::exchange(frame.motionCleared, true);
    // [MP6] The material target follows the EFB's depth: a pass that clears
    // depth leaves no receiver behind.
    const bool material = frame.materialView && passInfo.msaaSamples == 1 &&
                          passInfo.colorView.Get() == frame.efbView.Get();
    const bool clearMaterial = material && (!std::exchange(frame.materialCleared, true) ||
                                            (passInfo.hasDepth && !passInfo.depthReadOnly && passInfo.clearDepth &&
                                             !passInfo.depthUniformClear));
    std::array attachments{
        wgpu::RenderPassColorAttachment{
            .view = passInfo.colorView,
            .resolveTarget = passInfo.deferColorResolve ? nullptr : passInfo.resolveView,
            .loadOp = passInfo.colorLoadOp != wgpu::LoadOp::Undefined
                          ? passInfo.colorLoadOp
                          : (passInfo.clearColor ? wgpu::LoadOp::Clear : wgpu::LoadOp::Load),
            .storeOp = passInfo.colorStoreOp,
            .clearValue =
                {
                    .r = passInfo.clearColorValue.x(),
                    .g = passInfo.clearColorValue.y(),
                    .b = passInfo.clearColorValue.z(),
                    .a = passInfo.clearColorValue.w(),
                },
        },
        wgpu::RenderPassColorAttachment{
            .view = motion ? frame.motionView : nullptr,
            .loadOp = clearMotion ? wgpu::LoadOp::Clear : wgpu::LoadOp::Load,
            // Motion blur copies what it reads before the last EFB pass; only
            // a temporal upscaler reads the final motion. On a tile GPU the
            // store writes the whole target out for nothing.
            .storeOp = passInfo.finalEfb && !frame.motionTemporal ? wgpu::StoreOp::Discard : wgpu::StoreOp::Store,
            .clearValue = {0.0, 0.0, 0.0, 0.0},
        },
        wgpu::RenderPassColorAttachment{},
    };
    uint32_t attachmentCount = motion ? 2u : 1u;
    if (material) {
      attachments[attachmentCount++] = wgpu::RenderPassColorAttachment{
          .view = frame.materialView,
          .loadOp = clearMaterial ? wgpu::LoadOp::Clear : wgpu::LoadOp::Load,
          .storeOp = wgpu::StoreOp::Store,
          .clearValue = {0.0, 0.0, 0.0, 0.0},
      };
    }
    wgpu::RenderPassDepthStencilAttachment depthStencilAttachment{};
    const wgpu::RenderPassDepthStencilAttachment* depthStencilAttachmentPtr = nullptr;
    if (passInfo.depthStencilView) {
      depthStencilAttachment = {
          .view = passInfo.depthStencilView,
          .depthLoadOp = passInfo.hasDepth && !passInfo.depthReadOnly ? (passInfo.depthLoadOp != wgpu::LoadOp::Undefined
                                                  ? passInfo.depthLoadOp
                                                  : (passInfo.clearDepth ? wgpu::LoadOp::Clear : wgpu::LoadOp::Load))
                                           : wgpu::LoadOp::Undefined,
          .depthStoreOp = passInfo.hasDepth && !passInfo.depthReadOnly
                              ? depth_store_op(passInfo, captureDepthSnapshot) : wgpu::StoreOp::Undefined,
          .depthClearValue = passInfo.clearDepthValue,
          .depthReadOnly = passInfo.depthReadOnly,
          .stencilLoadOp = passInfo.hasStencil && !passInfo.depthReadOnly ? passInfo.stencilLoadOp : wgpu::LoadOp::Undefined,
          .stencilStoreOp = passInfo.hasStencil && !passInfo.depthReadOnly ? passInfo.stencilStoreOp : wgpu::StoreOp::Undefined,
          .stencilClearValue = passInfo.stencilClearValue,
          .stencilReadOnly = passInfo.depthReadOnly,
      };
      depthStencilAttachmentPtr = &depthStencilAttachment;
      // [MP6] A temporal upscaler reads the final EFB depth after the frame.
      if (motion && frame.motionTemporal && depthStencilAttachment.depthStoreOp == wgpu::StoreOp::Discard) {
        depthStencilAttachment.depthStoreOp = wgpu::StoreOp::Store;
      }
    }
#ifndef AURORA_PLAYER_BUILD
    const auto label = passInfo.label.empty() ? fmt::format("Render pass {}", passIndex)
                                              : fmt::format("{} {}", passInfo.label, passIndex);
#endif
    wgpu::RenderPassDescriptor renderPassDescriptor{
#ifndef AURORA_PLAYER_BUILD
        .label = label.c_str(),
#endif
        .colorAttachmentCount = attachmentCount,
        .colorAttachments = attachments.data(),
        .depthStencilAttachment = depthStencilAttachmentPtr,
#ifndef AURORA_PLAYER_BUILD
        .timestampWrites = webgpu::gpu_prof::pass_writes(passInfo.label.empty() ? "Scene" : passInfo.label),
#endif
    };
#ifndef AURORA_PLAYER_BUILD
    vis::g_passQueried = vis::pass_begin(frame, passInfo);
    vis::g_passScene = passInfo.scenePass;
    if (vis::g_passQueried) {
      renderPassDescriptor.occlusionQuerySet = vis::g_set;
    }
#endif

    g_encodingMotionPass = motion;
    g_encodingMaterialPass = material;
#ifndef AURORA_PLAYER_BUILD
    if (dt::pass_begin(frame, passInfo) && !vis::g_passQueried) {
      renderPassDescriptor.occlusionQuerySet = dt::g_occSet;
      dt::g_passOccluded = true;
    }
#endif
    auto pass = cmd.BeginRenderPass(&renderPassDescriptor);
    render_pass(pass, frame, passInfo);
#ifndef AURORA_PLAYER_BUILD
    dt::pass_end(pass);
#endif
    pass.End();
#ifndef AURORA_PLAYER_BUILD
    dt::resolve(cmd);
    if (vis::g_passQueried) {
      vis::g_passQueried = false;
      vis::pass_end(cmd);
    }
#endif
    g_encodingMotionPass = false;
    g_encodingMaterialPass = false;
  }

  if (captureDepthSnapshot) {
    depth_peek::encode_frame_snapshot(cmd, passInfo.copySourceDepthView, passInfo.targetSize, passInfo.msaaSamples);
  }

  if (passInfo.resolveTarget && !passInfo.directShadow) {
    const auto& dstSize = passInfo.resolveTarget->size;
    const bool needsConversion = tex_copy_conv::needs_conversion(passInfo.resolveFormat);
    const bool needsScaling = dstSize.width != static_cast<uint32_t>(passInfo.resolveRect.width) ||
                              dstSize.height != static_cast<uint32_t>(passInfo.resolveRect.height);
    const bool isDepth = gx::is_depth_format(passInfo.resolveFormat);
    if (isDepth && passInfo.msaaSamples > 1) {
      Log.fatal("Depth tex copies from multisampled EFB targets are not supported");
    }
    const tex_copy_conv::ConvRequest convReq{
        .fmt = passInfo.resolveFormat,
        .srcView = isDepth ? passInfo.copySourceDepthView : passInfo.copySourceView,
        .uniformRange = passInfo.resolveUniformRange,
        .dst = passInfo.resolveTarget,
        .sampleFilter = needsScaling ? tex_copy_conv::SampleFilter::Linear : tex_copy_conv::SampleFilter::Nearest,
    };
    if (needsConversion) {
      tex_copy_conv::run(cmd, convReq, passInfo.filterArea);
    } else if (needsScaling) {
      tex_copy_conv::blit(cmd, convReq);
    } else {
      const webgpu::gpu_prof::Zone zone{cmd, "EFB copy"};
      const wgpu::TexelCopyTextureInfo src{
          .texture = passInfo.copySourceTexture,
          .origin =
              wgpu::Origin3D{
                  .x = static_cast<uint32_t>(passInfo.resolveRect.x),
                  .y = static_cast<uint32_t>(passInfo.resolveRect.y),
              },
      };
      const wgpu::TexelCopyTextureInfo dst{
          .texture = passInfo.resolveTarget->texture,
      };
      const wgpu::Extent3D size{
          .width = static_cast<uint32_t>(passInfo.resolveRect.width),
          .height = static_cast<uint32_t>(passInfo.resolveRect.height),
          .depthOrArrayLayers = 1,
      };
      cmd.CopyTextureToTexture(&src, &dst, &size);
    }
  }
  if (passInfo.resolveTarget) {
    if (passInfo.resolveSoften > 0.f && !gx::is_depth_format(passInfo.resolveFormat)) {
      tex_copy_conv::soften(cmd, *passInfo.resolveTarget, passInfo.resolveSoften, passInfo.resolveFormat,
                            passInfo.filterArea);
    }
    if (passInfo.resolveTarget->mipCount > 1) {
      // Renderer-generated mip chain (GX_AURORA_SET_COPY_MIP_GEN): refresh
      // levels 1..N from the just-resolved level 0. Single-level targets (the
      // default) never reach this.
      tex_copy_conv::generate_mips(cmd, *passInfo.resolveTarget, passInfo.filterArea);
    }
  }

  const auto& region = passInfo.snapshotRegion;
  if (passInfo.snapshotColorDst) {
    const webgpu::gpu_prof::Zone zone{cmd, "Pass snapshot"};
    const wgpu::Origin3D origin{uint32_t(region.x), uint32_t(region.y), 0};
    const wgpu::TexelCopyTextureInfo src{.texture = passInfo.copySourceTexture, .origin = origin};
    const wgpu::TexelCopyTextureInfo dst{.texture = passInfo.snapshotColorDst, .origin = origin};
    const wgpu::Extent3D size{
        .width = region.width ? uint32_t(region.width) : passInfo.targetSize.width,
        .height = region.height ? uint32_t(region.height) : passInfo.targetSize.height,
        .depthOrArrayLayers = 1,
    };
    cmd.CopyTextureToTexture(&src, &dst, &size);
  }
  if (passInfo.snapshotDepthDst && !passInfo.snapshotForCoverage) {
    tex_copy_conv::snapshot_depth(cmd, passInfo.copySourceDepthView, passInfo.msaaSamples,
                                  passInfo.snapshotDepthDst, region);
  }
}

void after_submit() noexcept { depth_peek::after_submit(); }

void gpu_synchronize() { render_worker::synchronize(); }

void synchronize() { render_worker::synchronize(); }

void after_present() noexcept {
  const auto now = PresentClock::now();
  const int64_t nowNs = timestamp_ns(now);
  const int64_t previousPresentNs = g_lastPresentNs.exchange(nowNs, std::memory_order_acq_rel);
  if (previousPresentNs != 0) {
    update_ema(g_presentPeriodNs, nowNs - previousPresentNs);
    const double presentPeriodMs = static_cast<double>(g_presentPeriodNs.load(std::memory_order_acquire)) / 1'000'000.0;
    TracyPlot("aurora: presentPeriodMs", presentPeriodMs);
  }
#ifndef AURORA_PLAYER_BUILD
  std::lock_guard lock{g_presentStatsMutex};
  g_presentTimes.push_back(now);
  prune_present_times(now);
#endif
}

#ifndef AURORA_PLAYER_BUILD
float calculate_fps() noexcept {
  const auto now = PresentClock::now();
  std::lock_guard lock{g_presentStatsMutex};
  prune_present_times(now);
  if (g_presentTimes.size() < 2) {
    return 0.f;
  }

  const auto elapsed = std::chrono::duration<float>(g_presentTimes.back() - g_presentTimes.front()).count();
  if (elapsed <= 0.f) {
    return 0.f;
  }
  return static_cast<float>(g_presentTimes.size() - 1) / elapsed;
}
#endif

static bool apply_viewport(const wgpu::RenderPassEncoder& pass, const Viewport& vp, const wgpu::Extent3D& size) {
  const float minDepth = gx::UseReversedZ ? 1.f - vp.zfar : vp.znear;
  const float maxDepth = gx::UseReversedZ ? 1.f - vp.znear : vp.zfar;
  Viewport clipped = vp;
#ifdef __EMSCRIPTEN__
  // [MP6] Safari still enforces the older WebGPU rule that the viewport lies
  // inside the attachments, and one call outside it invalidates the whole
  // command encoder (every later frame is dropped: the board's pause screen,
  // whose 640x481 viewport overhangs a 480-line target, froze the picture).
  // Chrome allows the overhang. Clip it to the target on the web; the GX
  // uniform writers fold the same clip into the projection
  // (gx::viewport_clip_projection), so the picture keeps its place and size.
  clip_viewport_to_target(clipped, static_cast<float>(size.width), static_cast<float>(size.height));
#else
  (void)size;
#endif
  pass.SetViewport(clipped.left, clipped.top, clipped.width, clipped.height, minDepth, maxDepth);
  return clipped.width != 0 && clipped.height != 0;
}

static bool apply_scissor(const wgpu::RenderPassEncoder& pass, const ClipRect& sc, const wgpu::Extent3D& size) {
  const auto x = std::clamp(static_cast<uint32_t>(sc.x), 0u, size.width);
  const auto y = std::clamp(static_cast<uint32_t>(sc.y), 0u, size.height);
  const auto w = std::clamp(static_cast<uint32_t>(sc.width), 0u, size.width - x);
  const auto h = std::clamp(static_cast<uint32_t>(sc.height), 0u, size.height - y);
  pass.SetScissorRect(x, y, w, h);
  return w != 0 && h != 0;
}

// Seal a coverage pass while the recording frame still owns its uniforms.
// The depth snapshot and seed both consume the same immutable rectangle.
// Without a certified box, keep that draw's entire effective scissor.
static DrawContext::Bounds gx_draw_bounds(const RenderPass& passInfo, FrameStream* uniforms) {
  const auto width = passInfo.targetSize.width, height = passInfo.targetSize.height;
  const DrawContext::Bounds full{0, 0, width, height};
  if (!passInfo.colorSnapshotTarget || passInfo.customDraws != 1 || passInfo.depthReadOnly) return full;
  if (passInfo.coverageBounds) return *passInfo.coverageBounds;

  Viewport viewport{};
  ClipRect clip{0, 0, static_cast<int32_t>(width), static_cast<int32_t>(height)};
  uint32_t left = width, top = height, right = 0, bottom = 0;
  for (const auto& cmd : passInfo.commands) {
    if (cmd.type == CommandType::SetViewport) {
      viewport = cmd.data.setViewport;
    } else if (cmd.type == CommandType::SetScissor) {
      clip = cmd.data.setScissor;
    } else if (cmd.type == CommandType::Draw) {
      if (cmd.data.draw.type != ShaderType::GX) return full;
      // Match apply_scissor's unsigned conversion and attachment clamp.
      const auto x = std::min(static_cast<uint32_t>(clip.x), width);
      const auto y = std::min(static_cast<uint32_t>(clip.y), height);
      const auto w = std::min(static_cast<uint32_t>(clip.width), width - x);
      const auto h = std::min(static_cast<uint32_t>(clip.height), height - y);
      if (!w || !h) continue;
      ClipRect area{int32_t(x), int32_t(y), int32_t(w), int32_t(h)};
      const auto& draw = cmd.data.draw.gx;
      std::array<float, 28> matrices;
      if (uniforms && draw.positionBounds.count && draw.clipMatrixOffset &&
          draw.clipMatrixOffset + sizeof(matrices) <= draw.uniformRange.size) {
        const auto offset = draw.uniformRange.offset + draw.clipMatrixOffset;
        if (const auto* data = frame_stream_data(*uniforms, offset, sizeof(matrices))) {
          std::memcpy(matrices.data(), data, sizeof(matrices));
          clip_coverage_to_box(area, viewport, draw.positionBounds, matrices);
        }
      }
      if (!area.width || !area.height) continue;
      left = std::min(left, uint32_t(area.x));
      top = std::min(top, uint32_t(area.y));
      right = std::max(right, uint32_t(area.x + area.width));
      bottom = std::max(bottom, uint32_t(area.y + area.height));
      if (!left && !top && right == width && bottom == height) return full;
    }
  }
  if (right <= left || bottom <= top) return {};
  return {left, top, right - left, bottom - top};
}

static DrawContext make_draw_context(const RenderPass& passInfo) {
  return {
      .device = g_device,
      .queue = g_queue,
      .vertexBuffer = g_vertexBuffer,
      .indexBuffer = g_indexBuffer,
      .uniformBuffer = g_uniformBuffer,
      .storageBuffer = g_storageBuffer,
      .colorFormat = webgpu::g_graphicsConfig.surfaceConfiguration.format,
      .depthFormat = webgpu::g_graphicsConfig.depthFormat,
      .sampleCount = passInfo.msaaSamples,
      .targetWidth = passInfo.targetSize.width,
      .targetHeight = passInfo.targetSize.height,
      .motionFormat = g_encodingMotionPass ? upscale::MotionFormat : wgpu::TextureFormat::Undefined,
      .materialFormat = g_encodingMaterialPass ? MaterialFormat : wgpu::TextureFormat::Undefined,
      .gxBounds = gx_draw_bounds(passInfo),
  };
}

static void render_custom_draw(const CustomDrawCommand& draw, const wgpu::RenderPassEncoder& pass,
                               const RenderPass& passInfo) {
  DrawCallback callback = nullptr;
  void* userdata = nullptr;
  {
    std::lock_guard lock{g_runtimeDrawTypeMutex};
    const auto* slot = find_runtime_draw_type(draw.type);
    if (slot == nullptr) {
      // Unregistered between record and replay; the command is a no-op.
      return;
    }
    callback = slot->draw;
    userdata = slot->userdata;
  }

  const auto context = make_draw_context(passInfo);
  callback(context, pass, draw.payload.data(), draw.payloadSize, userdata);
}

static void execute_encoder_task(wgpu::CommandEncoder& cmd, const FramePacket& frame, const EncoderTask& task) {
  EncoderTaskCallback callback = nullptr;
  InteropEncoderTaskCallback interopCallback = nullptr;
  void* userdata = nullptr;
  {
    std::lock_guard lock{g_runtimeDrawTypeMutex};
    const auto* slot = find_runtime_encoder_task_type(task.type);
    if (slot == nullptr) {
      // Unregistered between record and encode; the task is a no-op.
      return;
    }
    callback = slot->callback;
    interopCallback = slot->interopCallback;
    userdata = slot->userdata;
  }

  const EncoderTaskContext context{
      .device = g_device,
      .queue = g_queue,
      .vertexBuffer = g_vertexBuffer,
      .indexBuffer = g_indexBuffer,
      .uniformBuffer = g_uniformBuffer,
      .storageBuffer = g_storageBuffer,
      .depth = task.depth,
      .targetWidth = task.targetSize.width,
      .targetHeight = task.targetSize.height,
      .sampleCount = task.sampleCount,
      .motion = frame.motionTexture,
      .motionFinal = task.motionFinal,
      .material = frame.materialTexture,
      .materialSnapshot = frame.materialSnapshot,
      .jitter = {frame.jitter.x, frame.jitter.y},
  };
  const bool previous = std::exchange(g_effectOutputUnobserved, frame.unobservedEfbColor && task.frameOutputOnly);
  if (interopCallback) {
    interopCallback(context, cmd, task.payload.data(), task.payloadSize, userdata);
  } else {
    callback(context, cmd, task.payload.data(), task.payloadSize, userdata);
  }
  g_effectOutputUnobserved = previous;
}

// Give early depth testing the solid foreground before shading the water.
// Delay at most one draw, only across adjacent certified occluders. Any state
// change, other shader, blend, clear or pass boundary flushes the surface.
// Keep the original command indices intact for retained replay.
static const Command& next_water_command(const RenderPass& pass, size_t& index, const Command*& surface) {
  while (index < pass.commands.size()) {
    const auto& next = pass.commands[index];
    const auto role = next.type == CommandType::Draw && next.data.draw.type == ShaderType::GX
                          ? next.data.draw.gx.waterOrder
                          : gx::WaterOrder::Fixed;
    if (surface && role != gx::WaterOrder::Occluder) break;
    ++index;
    if (role != gx::WaterOrder::Surface) return next;
    surface = &next;
  }
  return *std::exchange(surface, nullptr);
}

static void render_pass(const wgpu::RenderPassEncoder& pass, FramePacket& frame, const RenderPass& passInfo) {
  ZoneScoped;
  const bool omitGX = frame.unobservedEfbColor && passInfo.scenePass;
  g_currentPipeline = UINTPTR_MAX;
#ifdef AURORA_GFX_DEBUG_GROUPS
  std::vector<std::string> lastDebugGroupStack;
#endif
  Viewport currentViewport{};
  ClipRect currentScissor{};
  bool hasViewport = false;
  bool hasScissor = false;
  bool viewportHasArea = true, scissorHasArea = true;
  gx::RenderState gxState{};
#ifdef AURORA_ENABLE_RMLUI
  rmlui::RmlPassBindingState rmlState{};
  // A successful Rml draw owns group 0 (and possibly group 2) until the
  // first following GX/custom transition restores the pass defaults. Clear
  // does not touch bind groups, so this remains true across Clear and also
  // covers a later Rml bind failure after an earlier successful Rml draw.
  bool rmlBindingsActive = false;
  const auto restore_non_rml_bindings = [&] {
    if (!rmlBindingsActive) {
      return;
    }
    pass.SetBindGroup(0, g_staticBindGroup);
    pass.SetBindGroup(2, gx::g_emptyTextureBindGroup);
    rmlBindingsActive = false;
  };
#endif

  // Bind static bind group for the whole pass
  pass.SetBindGroup(0, g_staticBindGroup);
  pass.SetBindGroup(2, gx::g_emptyTextureBindGroup);

  const Command* surface = nullptr;
  for (size_t index = 0; index < passInfo.commands.size() || surface;) {
    const auto& cmd = next_water_command(passInfo, index, surface);
#ifdef AURORA_GFX_DEBUG_GROUPS
    {
      size_t firstDiff = lastDebugGroupStack.size();
      for (size_t i = 0; i < lastDebugGroupStack.size(); ++i) {
        if (i >= cmd.debugGroupStack.size() || cmd.debugGroupStack[i] != lastDebugGroupStack[i]) {
          firstDiff = i;
          break;
        }
      }
      for (size_t i = firstDiff; i < lastDebugGroupStack.size(); ++i) {
        pass.PopDebugGroup();
      }
      for (size_t i = firstDiff; i < cmd.debugGroupStack.size(); ++i) {
        pass.PushDebugGroup(cmd.debugGroupStack[i].c_str());
      }
      lastDebugGroupStack = cmd.debugGroupStack;
    }
#endif
    switch (cmd.type) {
    case CommandType::SetViewport: {
      const auto& vp = cmd.data.setViewport;
      viewportHasArea = apply_viewport(pass, vp, passInfo.targetSize);
      currentViewport = vp;
      hasViewport = true;
    } break;
    case CommandType::SetScissor: {
      const auto& sc = cmd.data.setScissor;
      scissorHasArea = apply_scissor(pass, sc, passInfo.targetSize);
      currentScissor = sc;
      hasScissor = true;
    } break;
    case CommandType::Draw: {
      const auto& draw = cmd.data.draw;
      switch (draw.type) {
      case ShaderType::Clear:
        gxState = {};
#ifdef AURORA_ENABLE_RMLUI
        rmlState.invalidate();
#endif
      {
#ifndef AURORA_PLAYER_BUILD
        const uint32_t slot = dt::stamp(pass, {.kind = 1, .area = 1.f, .tag = cmd.tag});
        // MP6_EFB_UNIFORM_DEPTH=2: the depth check counts the samples it passes.
        const bool sampled = cmd.tag == UniformDepthCheckTag &&
                             dt::begin_samples(pass, slot,
                                               float(passInfo.targetSize.width) * float(passInfo.targetSize.height) *
                                                   float(std::max(1u, passInfo.msaaSamples)));
#endif
        clear::render(draw.clear, pass, passInfo.targetSize);
#ifndef AURORA_PLAYER_BUILD
        if (sampled) pass.EndOcclusionQuery();
#endif
      } break;
      case ShaderType::GX: {
        const bool drawable = !omitGX && viewportHasArea && scissorHasArea;
#ifndef AURORA_PLAYER_BUILD
        // MP6_DRAW_VISIBILITY=2 draws a rejected draw anyway, to check the rejection.
        const bool checked = drawable && draw.gx.clipRejected && vis::checks_rejected();
        if (!drawable || (draw.gx.clipRejected && !checked)) {
          vis::note_rejected();
          break;
        }
#else
        if (!drawable || draw.gx.clipRejected) break;
#endif
#ifdef AURORA_ENABLE_RMLUI
        restore_non_rml_bindings();
        rmlState.invalidate();
#endif
#ifndef AURORA_PLAYER_BUILD
        const bool queried = vis::begin_draw(pass, draw.gx, checked);
        const uint32_t timedSlot = dt::stamp(pass, {.indices = draw.gx.indexCount != 0 ? draw.gx.indexCount : draw.gx.vtxCount,
                         .pipeline = uint64_t(draw.gx.pipeline),
                         .textures = uint64_t(draw.gx.bindGroups.textureBindGroup),
                         .kind = 0,
                         .area = currentViewport.width * currentViewport.height /
                                 std::max(1.f, float(passInfo.targetSize.width) * float(passInfo.targetSize.height)),
                         .tag = cmd.tag,
                         .scissor = !hasScissor ? 1.f
                                                : float(currentScissor.width) * float(currentScissor.height) /
                                                      std::max(1.f, float(passInfo.targetSize.width) *
                                                                        float(passInfo.targetSize.height))});
        const bool sampled = !queried && dt::begin_samples(pass, timedSlot,
                                                           float(passInfo.targetSize.width) *
                                                               float(passInfo.targetSize.height) *
                                                               float(std::max(1u, passInfo.msaaSamples)));
#endif
        gx::render(draw.gx, pass, gxState);
#ifndef AURORA_PLAYER_BUILD
        if (queried || sampled) pass.EndOcclusionQuery();
#endif
      } break;
#ifdef AURORA_ENABLE_RMLUI
      case ShaderType::Rml:
        gxState = {};
#ifndef AURORA_PLAYER_BUILD
        dt::stamp(pass, {.kind = 2});
#endif
        rmlui::render(draw.rml, pass, rmlState);
        if (rmlState.pipelineValid) {
          rmlBindingsActive = true;
        }
        break;
#endif
      }
    } break;
    case CommandType::CustomDraw: {
      render_custom_draw(cmd.data.customDraw, pass, passInfo);
      g_currentPipeline = UINTPTR_MAX;
      gxState = {};
#ifdef AURORA_ENABLE_RMLUI
      rmlState.invalidate();
      rmlBindingsActive = false;
#endif
      pass.SetBindGroup(0, g_staticBindGroup);
      pass.SetBindGroup(2, gx::g_emptyTextureBindGroup);
      if (hasViewport) {
        apply_viewport(pass, currentViewport, passInfo.targetSize);
      }
      if (hasScissor) {
        apply_scissor(pass, currentScissor, passInfo.targetSize);
      }
    } break;
    case CommandType::DebugMarker: {
#if defined(AURORA_GFX_DEBUG_GROUPS)
      pass.InsertDebugMarker(wgpu::StringView(g_debugMarkers[cmd.data.debugMarkerIndex]));
#endif
    } break;
    }
  }

#ifdef AURORA_GFX_DEBUG_GROUPS
  for (size_t i = 0; i < lastDebugGroupStack.size(); ++i) {
    pass.PopDebugGroup();
  }
#endif
}

void render_pass(const wgpu::RenderPassEncoder& pass, u32 idx) {
  auto& frame = current_frame_packet();
  render_pass(pass, frame, frame.renderPasses[idx]);
}

bool bind_pipeline(PipelineRef ref, const wgpu::RenderPassEncoder& pass) {
  if (ref == g_currentPipeline) {
    return true;
  }
  wgpu::RenderPipeline pipeline;
  if (!get_pipeline(ref, pipeline)) {
    return false;
  }
  pass.SetPipeline(pipeline);
  g_currentPipeline = ref;
  return true;
}

static Range map(ByteBuffer& target, size_t length, size_t alignment) {
  if (alignment != 0) {
    const size_t begin = target.size();
    const size_t alignedBegin = AURORA_ALIGN(begin, alignment);
    if (alignedBegin > begin) {
      target.append_zeroes(alignedBegin - begin);
    }
  }
  auto begin = target.size();
  if (length > 0) {
    target.append_zeroes(length);
  }
  return {static_cast<uint32_t>(begin), static_cast<uint32_t>(length)};
}

// For our public API, warn instead of fatal-ing when called outside an active recording frame.
static bool check_recording(const char* name) {
  if (g_recordingFrame == nullptr)
    UNLIKELY {
      Log.warn("{}: called outside an active frame", name);
      return false;
    }
  return true;
}

void retain_frame_resource(std::shared_ptr<const void> resource) {
  if (!resource || !check_recording("retain_frame_resource")) {
    return;
  }
  // This vector is appended only while recording. The worker never reads it;
  // recycle_frame_packet clears it after all queued encoding operations have
  // completed, keeping raw pointers embedded in DrawData valid until then.
  if (g_retainRecording) g_retainTainted = true;
  current_frame_packet().retainedFrameResources.emplace_back(std::move(resource));
}

Range push_verts(const uint8_t* data, size_t length, size_t alignment) {
  ZoneScoped;
  if (!check_recording("push_verts")) {
    return {};
  }
  return append_frame_stream(current_frame_packet().verts, data, length, alignment, VertexStagingSize);
}

IndexReservation reserve_indices(size_t length, size_t alignment) {
  ZoneScoped;
  if (!check_recording("reserve_indices")) {
    return {};
  }
  const auto result = reserve_frame_stream(current_frame_packet().indices, length, alignment, IndexBufferSize);
  return {result.range, result.data};
}

Range push_indices(const uint8_t* data, size_t length, size_t alignment) {
  ZoneScoped;
  if (!check_recording("push_indices")) {
    return {};
  }
  return append_frame_stream(current_frame_packet().indices, data, length, alignment, IndexBufferSize);
}

UniformWriter begin_uniform(uint32_t capacity) {
  if (!check_recording("begin_uniform")) return {};
  auto& stream = current_frame_packet().uniforms;
  const auto alignment = g_cachedLimits.minUniformBufferOffsetAlignment;
  const size_t begin = frame_stream_size(stream);
  const size_t aligned = alignment != 0 ? AURORA_ALIGN(begin, alignment) : begin;
  auto& target = frame_stream_target(stream, aligned, capacity, UniformStagingSize);
  return UniformWriter(target, capacity, alignment, begin - target.size());
}

Range push_uniform(const uint8_t* data, size_t length) {
  ZoneScoped;
  if (!check_recording("push_uniform")) {
    return {};
  }
  return append_frame_stream(current_frame_packet().uniforms, data, length,
                             g_cachedLimits.minUniformBufferOffsetAlignment, UniformStagingSize);
}

uint32_t frame_vertex_end() noexcept {
  return static_cast<uint32_t>(frame_stream_size(current_frame_packet().verts));
}
uint32_t frame_index_end() noexcept {
  return static_cast<uint32_t>(frame_stream_size(current_frame_packet().indices));
}

static uint8_t* frame_stream_data(FrameStream& stream, uint32_t offset, uint32_t size) noexcept {
  ByteBuffer* buffer = &stream.prefix;
#ifndef __EMSCRIPTEN__
  if (!g_retainRecording && offset >= stream.prefix.size()) {
    offset -= static_cast<uint32_t>(stream.prefix.size());
    buffer = &stream.tail;
  }
#endif
  // A merged vertex range can straddle the split. Decline the optional
  // duplicate-draw check in that case. Individual writes are contiguous.
  return offset < buffer->size() && size <= buffer->size() - offset ? buffer->data() + offset : nullptr;
}

const uint8_t* frame_vertex_data(uint32_t offset, uint32_t size) noexcept {
  return frame_stream_data(current_frame_packet().verts, offset, size);
}

uint8_t* frame_uniform_data(uint32_t offset) noexcept {
  return frame_stream_data(current_frame_packet().uniforms, offset, sizeof(uint32_t));
}

Range push_storage(const uint8_t* data, size_t length) {
  ZoneScoped;
  if (!check_recording("push_storage")) {
    return {};
  }
  const auto range = append_frame_stream(current_frame_packet().storage, data, length,
                                         g_cachedLimits.minStorageBufferOffsetAlignment, StorageBufferSize);
  retained_note_storage(data, length, range);
  return range;
}

Range push_texture_data(const uint8_t* data, u32 bytesPerRow, u32 rowsPerImage) {
  // For CopyBufferToTexture, we need an alignment of 256 per row (see Dawn kTextureBytesPerRowAlignment)
  const auto copyBytesPerRow = AURORA_ALIGN(bytesPerRow, 256);
  const auto range = map(current_frame_packet().textureUpload, copyBytesPerRow * rowsPerImage, 0);
  u8* dst = current_frame_packet().textureUpload.data() + range.offset;
  copy_texture_rows(dst, data, bytesPerRow, rowsPerImage, copyBytesPerRow);
  return range;
}

BindGroupRef bind_group_ref(const WGPUBindGroupDescriptor& descriptor) {
  const auto id = xxh3_hash(descriptor);
  std::lock_guard lock{g_bindGroupCacheMutex};
  const auto it = g_cachedBindGroups.find(id);
  if (it == g_cachedBindGroups.end()) {
    auto bg = wgpu::BindGroup::Acquire(wgpuDeviceCreateBindGroup(g_device.Get(), &descriptor));
    [[maybe_unused]] auto& cached = g_cachedBindGroups.emplace(id, CachedBindGroup{
                                       .bindGroup = std::move(bg),
                                       .lastUsedFrame = g_frameIndex,
                                   }).first->second;
#ifdef __EMSCRIPTEN__
    hold_bind_group_entries(cached, descriptor);
#endif
  } else {
    it->second.lastUsedFrame = g_frameIndex;
  }
  return id;
}

wgpu::BindGroup find_bind_group(BindGroupRef id) {
  std::lock_guard lock{g_bindGroupCacheMutex};
  const auto it = g_cachedBindGroups.find(id);
  CHECK(it != g_cachedBindGroups.end(), "get_bind_group: failed to locate {:x}", id);
  return it->second.bindGroup;
}

wgpu::BindGroup cached_bind_group(const wgpu::BindGroupDescriptor& descriptor) {
  const auto& native = *reinterpret_cast<const WGPUBindGroupDescriptor*>(&descriptor);
  const auto id = xxh3_hash(native);
  std::lock_guard lock{g_bindGroupCacheMutex};
  auto it = g_cachedBindGroups.find(id);
  if (it == g_cachedBindGroups.end()) {
    it = g_cachedBindGroups.emplace(id, CachedBindGroup{
        .bindGroup = g_device.CreateBindGroup(&descriptor), .lastUsedFrame = g_frameIndex.load(),
    }).first;
#ifdef __EMSCRIPTEN__
    hold_bind_group_entries(it->second, native);
#endif
  } else {
    it->second.lastUsedFrame = g_frameIndex.load();
  }
  return it->second.bindGroup;
}

wgpu::Sampler sampler_ref(const wgpu::SamplerDescriptor& descriptor) {
  const auto id = xxh3_hash(descriptor);
  std::lock_guard lock{g_samplerCacheMutex};
  auto it = g_cachedSamplers.find(id);
  if (it == g_cachedSamplers.end()) {
    it = g_cachedSamplers.try_emplace(id, g_device.CreateSampler(&descriptor)).first;
  }
  return it->second;
}

uint32_t align_uniform(uint32_t value) { return AURORA_ALIGN(value, g_cachedLimits.minUniformBufferOffsetAlignment); }

#ifndef AURORA_PLAYER_BUILD
void set_draw_tag(uint32_t tag) noexcept { g_drawTag = tag; }
uint32_t draw_tag() noexcept { return g_drawTag; }
#endif

void insert_debug_marker(std::string label) {
#if defined(AURORA_GFX_DEBUG_GROUPS)
  auto idx = g_debugMarkers.size();
  g_debugMarkers.emplace_back(std::move(label));
  push_command(CommandType::DebugMarker, {.debugMarkerIndex = idx});
#endif
}

} // namespace aurora::gfx

void aurora::gfx::push_debug_group(std::string label) {
#if defined(AURORA_GFX_DEBUG_GROUPS)
  g_debugGroupStack.push_back(std::move(label));
#endif
}
void push_debug_group(const char* label) {
#ifdef AURORA_GFX_DEBUG_GROUPS
  aurora::gfx::g_debugGroupStack.emplace_back(label);
#endif
}
void pop_debug_group() {
#ifdef AURORA_GFX_DEBUG_GROUPS
  if (aurora::gfx::g_debugGroupStack.empty()) {
    aurora::gfx::Log.error("Debug group stack underflowed!");
    return;
  }

  aurora::gfx::g_debugGroupStack.pop_back();
#endif
}

#ifndef AURORA_PLAYER_BUILD
const AuroraStats* aurora_get_stats() {
  thread_local AuroraStats snapshot{};
  snapshot = aurora::gfx::read_completed_stats();
  return &snapshot;
}
float aurora_get_fps() { return aurora::gfx::calculate_fps(); }

// [MP6] The draw-visibility census (MP6_DRAW_VISIBILITY) switched at run
// time: 0 off, 1 census, 2 census and the check of rejected draws.
extern "C" void aurora_gx_draw_visibility(int mode) {
  aurora::gfx::vis::g_mode.store(mode < 0 ? 0 : mode > 2 ? 2 : mode, std::memory_order_relaxed);
}
#endif
