#pragma once

#include <chrono>

#include "../internal.hpp"
#include "../webgpu/gpu.hpp"
#include "frame_output.hpp"

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <type_traits>
#include <utility>

#include <aurora/gfx.h>
#include <aurora/gfx.hpp>
#include <aurora/math.hpp>
#include <dolphin/gx/GXEnum.h>
#include <webgpu/webgpu_cpp.h>
#define XXH_STATIC_LINKING_ONLY
#include <xxhash.h>

namespace aurora {
#if INTPTR_MAX == INT32_MAX
using HashType = XXH32_hash_t;
#else
using HashType = XXH64_hash_t;
#endif
static inline HashType xxh3_hash_s(const void* input, size_t len, HashType seed = 0) {
  return static_cast<HashType>(XXH3_64bits_withSeed(input, len, seed));
}
template <typename T>
static inline HashType xxh3_hash(const T& input, HashType seed = 0) {
  // Validate that the type has no padding bytes, which can easily cause
  // hash mismatches. This also disallows floats, but that's okay for us.
  static_assert(std::has_unique_object_representations_v<T>);
  return xxh3_hash_s(&input, sizeof(T), seed);
}

class Hasher {
public:
  explicit Hasher(const XXH64_hash_t seed = 0) {
    XXH3_INITSTATE(&state);
    XXH3_64bits_reset_withSeed(&state, seed);
  }

  void update(const void* data, const size_t size) { XXH3_64bits_update(&state, data, size); }

  template <typename T>
  void update(const T& data) {
    static_assert(std::has_unique_object_representations_v<T>);
    update(&data, sizeof(T));
  }

  [[nodiscard]] XXH64_hash_t digest() const { return XXH3_64bits_digest(&state); }

private:
  XXH3_state_t state;
};

class ByteBuffer {
public:
  enum class Storage : uint8_t { Owned, Borrowed, BorrowedUntilFull };

  ByteBuffer() noexcept = default;
  explicit ByteBuffer(size_t size) noexcept
  : m_data(static_cast<uint8_t*>(calloc(1, size))), m_length(size), m_capacity(size) {}
  explicit ByteBuffer(uint8_t* data, size_t size, Storage storage = Storage::Borrowed) noexcept
  : m_data(data), m_capacity(size), m_storage(storage) {}
  ~ByteBuffer() noexcept {
    if (m_storage == Storage::Owned) {
      free(m_data);
    }
  }
  ByteBuffer(ByteBuffer&& rhs) noexcept
  : m_data(rhs.m_data), m_length(rhs.m_length), m_capacity(rhs.m_capacity), m_storage(rhs.m_storage) {
    rhs.m_data = nullptr;
    rhs.m_length = 0;
    rhs.m_capacity = 0;
    rhs.m_storage = Storage::Owned;
  }
  ByteBuffer& operator=(ByteBuffer&& rhs) noexcept {
    if (m_storage == Storage::Owned) {
      free(m_data);
    }
    m_data = rhs.m_data;
    m_length = rhs.m_length;
    m_capacity = rhs.m_capacity;
    m_storage = rhs.m_storage;
    rhs.m_data = nullptr;
    rhs.m_length = 0;
    rhs.m_capacity = 0;
    rhs.m_storage = Storage::Owned;
    return *this;
  }
  ByteBuffer(ByteBuffer const&) = delete;
  ByteBuffer& operator=(ByteBuffer const&) = delete;
  operator ArrayRef<uint8_t>() const noexcept { return {m_data, m_length}; }

  [[nodiscard]] uint8_t* data() noexcept { return m_data; }
  [[nodiscard]] const uint8_t* data() const noexcept { return m_data; }
  [[nodiscard]] size_t size() const noexcept { return m_length; }
  [[nodiscard]] bool empty() const noexcept { return m_length == 0; }

  void append(const void* data, size_t size) {
    resize(m_length + size, false);
    memcpy(m_data + m_length, data, size);
    m_length += size;
  }

  // Reserve a logical span for a caller that overwrites every byte before use.
  // Unlike append_zeroes, growth does not initialize bytes that will be replaced.
  uint8_t* append_uninitialized(size_t size) {
    if (size == 0) return m_data ? m_data + m_length : nullptr;
    if (size > SIZE_MAX - m_length) abort();
    resize(m_length + size, false);
    if (m_data == nullptr) abort();
    uint8_t* out = m_data + m_length;
    m_length += size;
    return out;
  }

  template <typename T>
  void append(const T& obj) {
    append(&obj, sizeof(T));
  }

  void append_zeroes(size_t size) {
    resize(m_length + size, true);
    m_length += size;
  }

  void release() {
    if (m_storage == Storage::Owned) {
      free(m_data);
    }
    m_data = nullptr;
    m_length = 0;
    m_capacity = 0;
    m_storage = Storage::Owned;
  }

  void clear() {
    m_length = 0;
  }

  void reserve_extra(size_t size) { resize(m_length + size, true); }

  ByteBuffer clone() const {
    ByteBuffer clone{m_length};
    std::memcpy(clone.data(), m_data, m_length);
    return clone;
  }

private:
  uint8_t* m_data = nullptr;
  size_t m_length = 0;
  size_t m_capacity = 0;
  Storage m_storage = Storage::Owned;

  void resize(size_t size, bool zeroed) {
    if (size == 0) {
      clear();
    } else if (m_data == nullptr) {
      if (zeroed) {
        m_data = static_cast<uint8_t*>(calloc(1, size));
      } else {
        m_data = static_cast<uint8_t*>(malloc(size));
      }
      m_storage = Storage::Owned;
    } else if (size > m_capacity) {
      if (m_storage == Storage::Borrowed) {
        abort();
      }
      // Exponential expansion to avoid O(n^2) time complexity.
      if (m_capacity <= SIZE_MAX / 2 && size < m_capacity * 2) {
        size = m_capacity * 2;
      }
      if (m_storage == Storage::BorrowedUntilFull) {
        // The mapped prefix remains valid for passes sealed before the spill.
        auto* host = static_cast<uint8_t*>(malloc(size));
        if (!host) abort();
        memcpy(host, m_data, m_length);
        m_data = host;
        m_capacity = m_length;
        m_storage = Storage::Owned;
      } else {
        m_data = static_cast<uint8_t*>(realloc(m_data, size));
        if (!m_data) abort();
      }
      if (zeroed) {
        memset(m_data + m_capacity, 0, size - m_capacity);
      }
    } else {
      return;
    }
    m_capacity = size;
  }
};
} // namespace aurora

namespace aurora::gfx {
inline constexpr bool UseTextureBuffer = true;
#ifdef __EMSCRIPTEN__
// The web counts every GPU and heap byte against the iPhone's page limit, and
// its buffers grow when a frame needs more (common.cpp, grow_web_buffer), so
// they start at about twice the most a measured scene wrote in a frame
// (2026-10-23, w01 board and m649: 0.5 MB vertices, 0.85 MB uniforms,
// 0.21 MB indices, 1.5 MB storage).
inline constexpr uint64_t UniformBufferSize = 2097152;   // 2mb
inline constexpr uint64_t VertexBufferSize = 1048576;    // 1mb
inline constexpr uint64_t IndexBufferSize = 524288;      // 512kb
inline constexpr uint64_t StorageBufferSize = 4194304;   // 4mb
#else
inline constexpr uint64_t UniformBufferSize = 25165824;  // 24mb
inline constexpr uint64_t VertexBufferSize = 5242880;    // 5mb
// Larger frames use the frame-local index/storage overflow buffers.
inline constexpr uint64_t IndexBufferSize = 256 * 1024;
inline constexpr uint64_t StorageBufferSize = 3 * 1024 * 1024;
#endif
// Native staging reserves this per in-flight slot. Bursts share mapped
// overflow pages. Web sends uploads directly to the queue.
inline constexpr uint64_t TextureUploadSize = 1024 * 1024;

void read_pipeline_stats(AuroraStats& stats) noexcept;
extern uint32_t g_drawCallCount;
#ifndef AURORA_PLAYER_BUILD
extern uint32_t g_mergedDrawCallCount;
#endif
extern wgpu::Buffer g_vertexBuffer;
extern wgpu::Buffer g_uniformBuffer;
extern wgpu::Buffer g_indexBuffer;
extern wgpu::Buffer g_storageBuffer;
extern wgpu::BindGroupLayout g_staticBindGroupLayout;
extern wgpu::BindGroup g_staticBindGroup;
extern wgpu::BindGroupLayout g_uniformBindGroupLayout;
extern wgpu::BindGroup g_uniformBindGroup;
// [MP6] Resident geometry (gx/resident.hpp): group 0 with the resident vertex
// heap and the frame's storage buffer, and the resident u32 index heap. Render
// worker only; null before the first upload.
const wgpu::BindGroup& resident_bind_group(bool residentArrays);
const wgpu::Buffer& resident_index_buffer();

using BindGroupRef = HashType;
using PipelineRef = HashType;
using SamplerRef = HashType;
using ShaderRef = HashType;

struct ClipRect {
  int32_t x;
  int32_t y;
  int32_t width;
  int32_t height;

  bool operator==(const ClipRect& rhs) const { return memcmp(this, &rhs, sizeof(*this)) == 0; }
  bool operator!=(const ClipRect& rhs) const { return !(*this == rhs); }
};

using webgpu::Viewport;

struct TextureRef;
using TextureHandle = std::shared_ptr<TextureRef>;
using EndFrameCallback = std::function<void(wgpu::CommandEncoder&)>;

enum class ShaderType : uint8_t {
  Clear = 0,
  GX = 1,
  Rml = 2,
  Custom = 3, // register_pipeline_type
  GXUber = 4, // gx ubershader pipelines (fixed-function state only)
};

void initialize();
void shutdown();

bool begin_frame(uint64_t recoveryGeneration = 0);
bool try_begin_frame();
uint64_t request_frame_output_recovery() noexcept;
uint64_t frame_output_recovery_pending() noexcept;
FrameOutput worker_frame_output() noexcept;
bool frame_output_allows_present(const FrameOutput& output) noexcept;
void frame_output_presented(const FrameOutput& output) noexcept;
// [MP6] 0008 hidden frame: see aurora_hide_next_frame().
void hide_next_frame() noexcept;
bool recording_frame_hidden() noexcept;
// [MP6] aurora_tick_frame_read_milli().
uint32_t tick_frame_read_milli() noexcept;
// [MP6] Held frame: see aurora_hold_next_frame().
void hold_next_frame() noexcept;
bool recording_frame_held() noexcept;
#if !defined(__ANDROID__) || !defined(AURORA_PLAYER_BUILD)
// [MP6] Refused in-between frames so far, by what was missing: [0] a frame
// slot (too many frames in flight), [1] room in the worker's queue, [2] a
// mapped upload buffer.
void replay_refusals(uint32_t out[3]) noexcept;
#endif
// [MP6] The renderer can take `frames` more frames now without waiting: as
// many frame slots within the frames-ahead limit and mapped upload buffers.
bool renderer_room(size_t frames) noexcept;
// [MP6] The frame being recorded is hidden and nothing reads what is drawn
// from here to its end: the caller may leave those draws undecoded. Asked
// once, right before the frame's last decode; the answer is then final.
bool skip_hidden_tail_decode() noexcept;
bool wait_for_replay_resources(std::chrono::nanoseconds timeout, size_t keep = 0);
// [MP6] How many frames may exist at once: the one being recorded plus those
// with the render worker (2 up to the platform's frame slots).
void set_frames_ahead(size_t frames) noexcept;
void finish();
void end_frame(EndFrameCallback callback, uint64_t endSeq = 0);
// The public end-frame sequence during deferred encoding and submission.
uint64_t worker_frame_seq() noexcept;
#ifndef AURORA_PLAYER_BUILD
struct WorkerFrameTiming {
  uint64_t generation;
  int64_t startNs;
};
WorkerFrameTiming worker_frame_timing() noexcept;
uint64_t frame_timing_generation() noexcept;
#endif
uint32_t current_frame() noexcept;
void render_pass(const wgpu::RenderPassEncoder& pass, uint32_t idx);
void after_submit() noexcept;
void gpu_synchronize();
void after_present() noexcept;
#ifndef AURORA_PLAYER_BUILD
float calculate_fps() noexcept;
#endif
const TextureRef* previous_efb_copy(ClipRect rect, const TextureRef& dst) noexcept;
// softenTexels: [MP6] blur level 0 of the resolve (tex_copy_conv::soften).
void resolve_pass_into(TextureHandle texture, ClipRect rect, bool clearColor, bool clearAlpha, bool clearDepth,
                       Vec4<float> clearColorValue, float clearDepthValue, GXTexFmt resolveFormat = GX_TF_RGBA8,
                       float softenTexels = 0.f);

struct ColorPassDescriptor {
  const char* label = nullptr;
  wgpu::TextureView colorView;
  wgpu::TextureView resolveView;
  wgpu::TextureView depthStencilView;
  wgpu::Extent3D targetSize;
  uint32_t sampleCount = 1;
  wgpu::LoadOp colorLoadOp = wgpu::LoadOp::Clear;
  wgpu::StoreOp colorStoreOp = wgpu::StoreOp::Store;
  wgpu::Color clearColor{0.f, 0.f, 0.f, 0.f};
  bool hasDepth = false;
  wgpu::LoadOp depthLoadOp = wgpu::LoadOp::Undefined;
  wgpu::StoreOp depthStoreOp = wgpu::StoreOp::Undefined;
  float depthClearValue = 0.f;
  bool hasStencil = false;
  wgpu::LoadOp stencilLoadOp = wgpu::LoadOp::Undefined;
  wgpu::StoreOp stencilStoreOp = wgpu::StoreOp::Undefined;
  uint32_t stencilClearValue = 0;
};

void begin_color_pass(const ColorPassDescriptor& desc);
void end_color_pass(bool finalUse = false);
void queue_texture_copy(wgpu::TexelCopyTextureInfo src, wgpu::TexelCopyTextureInfo dst, wgpu::Extent3D size);

void begin_offscreen(uint32_t width, uint32_t height);
void end_offscreen();
void clear_offscreen_cache();
// [MP6] Retained replay (compat/aurora/windows/0006): record one GX region of a
// replay frame and re-emit it into a later replay frame. See common.cpp.
bool retained_begin_record() noexcept;
bool retained_end_record() noexcept;
bool retained_can_reuse() noexcept;
// [MP6] MP6_CLEAR_FOLD (gx command_processor): the current pass began by
// clearing colour and alpha and has drawn nothing since.
bool current_pass_clear_pending() noexcept;
// [MP6] A draw that would fill the whole target with this constant becomes
// the pending clear's value (only the channels it writes). A retained region
// records it as one of its ops.
void fold_into_pass_clear(const Vec4<float>& color, bool writeColor, bool writeAlpha) noexcept;
bool retained_reuse() noexcept;
void retained_invalidate() noexcept;
// [MP6] Which recorded region the next record or reuse uses (aurora_gx_replay_segment).
void retained_select(size_t slot) noexcept;
void retained_note_external_state() noexcept;
// [MP6] Hooked replay: custom draws pushed while recording become recorded ops.
void retained_allow_custom_draws(bool allow) noexcept;
uint8_t* retained_uniform_bytes(uint32_t& base, uint32_t& size) noexcept;
// [MP6] The recorded storage bytes (motion vectors write last frame's
// positions there on reuse), and a storage push that is not a re-read array.
uint8_t* retained_storage_bytes(uint32_t& base, uint32_t& size) noexcept;
void retained_skip_storage(bool skip) noexcept;
// Whether the recording was made with motion vectors.
bool retained_motion() noexcept;
// Verification only: save the current recording, then compare a fresh one to it.
void retained_snapshot() noexcept;
const char* retained_compare_snapshot() noexcept;
// Absolute uniform offset of the first byte the last compare found different (UINT32_MAX: none).
uint32_t retained_first_uniform_diff() noexcept;
bool retained_uniform_words(uint32_t at, uint32_t& reused, uint32_t& decoded) noexcept;
void replay_copy_clear(bool clearColor, bool clearAlpha, bool clearDepth, Vec4<float> clearColorValue,
                       float clearDepthValue);
bool is_offscreen() noexcept;
void note_offscreen_input(WGPUTexture texture);
uint32_t get_sample_count() noexcept;
void clear_caches() noexcept;

namespace tex_palette_conv {
struct ConvRequest;
} // namespace tex_palette_conv
void queue_palette_conv(tex_palette_conv::ConvRequest req);
namespace tex_upscale {
struct Request;
} // namespace tex_upscale
// [MP6] Runs before the current render pass, like a palette conversion.
void queue_texture_upscale(tex_upscale::Request req);

Range push_verts(const uint8_t* data, size_t length, size_t alignment);
template <typename T>
static Range push_verts(ArrayRef<T> data, size_t alignment) {
  return push_verts(reinterpret_cast<const uint8_t*>(data.data()), data.size() * sizeof(T), alignment);
}
struct IndexReservation {
  Range range;
  uint8_t* data = nullptr;
};
// `data` is valid only until the next append to the current frame packet.
IndexReservation reserve_indices(size_t length, size_t alignment);
Range push_indices(const uint8_t* data, size_t length, size_t alignment);
template <typename T>
static Range push_indices(ArrayRef<T> data, size_t alignment) {
  return push_indices(reinterpret_cast<const uint8_t*>(data.data()), data.size() * sizeof(T), alignment);
}
Range push_uniform(const uint8_t* data, size_t length);
template <typename T>
static Range push_uniform(const T& data) {
  return push_uniform(reinterpret_cast<const uint8_t*>(&data), sizeof(T));
}
Range push_storage(const uint8_t* data, size_t length);
// [MP6] Where this frame's vertex and index streams end now.
uint32_t frame_vertex_end() noexcept;
uint32_t frame_index_end() noexcept;
// [MP6] This frame's uniform bytes at a Range offset.
uint8_t* frame_uniform_data(uint32_t offset) noexcept;
// [MP6] The frame's vertex bytes at offset (nullptr when out of range).
const uint8_t* frame_vertex_data(uint32_t offset, uint32_t size) noexcept;
template <typename T>
static Range push_storage(ArrayRef<T> data) {
  return push_storage(reinterpret_cast<const uint8_t*>(data.data()), data.size() * sizeof(T));
}
template <typename T>
static Range push_storage(const T& data) {
  return push_storage(reinterpret_cast<const uint8_t*>(&data), sizeof(T));
}
Range push_texture_data(const uint8_t* data, uint32_t bytesPerRow, uint32_t rowsPerImage);

// Keep immutable backend resources alive until the asynchronous frame packet
// has finished encoding. The command payload may carry a raw resource pointer,
// but never owns or destroys the resource itself.
void retain_frame_resource(std::shared_ptr<const void> resource);
template <typename T>
static void retain_frame_resource(const std::shared_ptr<T>& resource) {
  retain_frame_resource(std::shared_ptr<const void>(resource));
}

template <typename State>
const State& get_state();
template <typename DrawData>
void push_draw_command(DrawData data);
template <typename DrawData>
DrawData* get_last_draw_command();

template <typename PipelineConfig>
PipelineRef pipeline_ref(const PipelineConfig& config);
bool bind_pipeline(PipelineRef ref, const wgpu::RenderPassEncoder& pass);

BindGroupRef bind_group_ref(const WGPUBindGroupDescriptor& descriptor);
wgpu::BindGroup find_bind_group(BindGroupRef id);

wgpu::Sampler sampler_ref(const wgpu::SamplerDescriptor& descriptor);

uint32_t align_uniform(uint32_t value);

Vec2<uint32_t> get_render_target_size() noexcept;
// [MP6] The pass being recorded is an EFB pass of a frame that writes motion
// vectors (temporal upscalers): its draws need the two-target pipelines.
bool recording_motion_pass() noexcept;
#ifndef AURORA_PLAYER_BUILD
// [MP6] MP6_GPU_DRAW_TIMES=1: the description of a GX pipeline (pipeline_cache.cpp).
bool draw_times_enabled() noexcept;
std::string gx_pipeline_name(PipelineRef hash);
#else
inline constexpr bool draw_times_enabled() noexcept { return false; }
#endif
// [MP6] Declared in aurora/gfx.hpp: set_material_target, recording_material_pass.
Viewport current_viewport() noexcept;
ClipRect current_scissor() noexcept;
// [MP6] Clips a viewport to a width x height target; true when it overhung.
bool clip_viewport_to_target(Viewport& viewport, float width, float height) noexcept;
void set_viewport(const Viewport& viewport) noexcept;
void set_scissor(const ClipRect& scissor) noexcept;

void push_debug_group(std::string label);
void insert_debug_marker(std::string label);
#ifndef AURORA_PLAYER_BUILD
// [MP6] GX2_SET_DRAW_TAG: the tag recorded with the commands that follow.
void set_draw_tag(uint32_t tag) noexcept;
uint32_t draw_tag() noexcept;
// [MP6] MP6_DRAW_ALPHA_DEAD=2 (check): the tag put on a draw the alpha-dead
// test would have dropped; MP6_GPU_DRAW_TIMES counts the pixels such draws pass.
inline constexpr uint32_t AlphaDeadCheckTag = 0xDEADA1FAu;
// [MP6] MP6_EFB_UNIFORM_DEPTH=2 (check): the tag of the draw that compares a
// loaded depth the tracking calls uniform with its value (any sample passed
// disproves it).
inline constexpr uint32_t UniformDepthCheckTag = 0xDEADDE97u;
#endif
} // namespace aurora::gfx
