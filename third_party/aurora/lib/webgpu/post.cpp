#include "post.hpp"
#include <aurora/draw_count.hpp>

#include "../gfx/common.hpp"
#include "../internal.hpp"
#include "gpu_prof.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdlib>
#include <cstring>

// [MP6] Bloom for the present pass. The image the present pass reads (the EFB,
// or an upscaler's output) is filtered down a short chain of half-size
// RGBA16Float targets and back up (the 13-tap downsample / tent upsample of
// Jimenez, "Next Generation Post Processing in Call of Duty: Advanced
// Warfare", SIGGRAPH 2014). The present shader adds the result and rolls the
// highlights off (resampleShaderSource, finish()). Bloom runs after any
// upscaler, at the presented size, and before FXAA/RCAS read their neighbours.
//
// The chain keeps its levels in RGB10A2Unorm holding half the bloom value
// (BloomScale), and the upsample reads its 3x3 tent of bilinear taps as four
// bilinear taps (fs_up4). On a tile-based GPU the chain then moves half the
// bytes through every pass and filters at the rate of a 32-bit format (Mali
// filters 64-bit formats at half rate, the present pass's bloom tap
// included), and its largest pass after the prefilter does 4 texture
// fetches a pixel instead of 9. The picture stays the same: a stored value
// is quantized at 2/1023 of the bloom value, which the present shader
// scales by 0.12-0.22, a tenth of an 8-bit step; the four-tap upsample is the
// same weighted sum of the same texels. MP6_BLOOM_LEGACY=1 keeps the
// RGBA16Float, nine-tap chain for comparison.
namespace aurora::webgpu::post {
namespace {
std::atomic<int> g_bloomLevel{0};

constexpr uint32_t MaxLevels = 6;
// Levels hold BloomScale x the bloom value. A level holds at most about 1.1
// at Strong (four levels of at most 0.28 each), inside the unorm range.
constexpr float BloomScale = 0.5f;

// The chain asked for (set_bloom_chain): -1 the platform's own, 0 the RGB10A2
// four-tap chain, 1 the RGBA16Float nine-tap one. MP6_BLOOM_LEGACY=0/1 sets
// the platform's own. Android's is the RGBA16Float chain: a Mali-G720 tablet
// showed bloom flickering at both levels with the first build that had the
// RGB10A2 chain (APK 40860) and not with the build before it, while desktop
// frame dumps of the same scenes are steady with either chain, so the new one
// stays a test option there until it has been checked on the device.
// Adreno (vendor 0x5143) runs the RGB10A2 chain: on an S22+ in m620 it cut
// the prefilter from 1.33 to 1.01 ms, the second level from 0.11 to 0.04 ms
// and the present pass, which taps the chain, from 1.40 to 1.22 ms a frame
// (AGI render stages), about 0.6 ms of an 8.33 ms frame.
std::atomic<int> g_chainWanted{-1};
// Render worker: the chain the pipelines and levels were made for.
bool g_legacy = false;

bool wanted_legacy() {
  static const int platform = [] {
    const char* env = std::getenv("MP6_BLOOM_LEGACY");
    if (env != nullptr && (env[0] == '0' || env[0] == '1')) {
      return env[0] == '1' ? 1 : 0;
    }
#if defined(__ANDROID__)
    return g_adapterInfo.vendorID == 0x5143 ? 0 : 1;
#else
    return 0;
#endif
  }();
  const int wanted = g_chainWanted.load(std::memory_order_relaxed);
  return (wanted < 0 ? platform : wanted) != 0;
}

bool legacy_chain() { return g_legacy; }

wgpu::TextureFormat level_format() {
  return legacy_chain() ? wgpu::TextureFormat::RGBA16Float : wgpu::TextureFormat::RGB10A2Unorm;
}

#ifndef AURORA_PLAYER_BUILD
// MP6_BLOOM_PASS_LABELS=1 (diagnostic): GPU timings name each kind of pass
// instead of adding them all up as "Bloom".
bool pass_labels() {
  static const bool labels = [] {
    const char* env = std::getenv("MP6_BLOOM_PASS_LABELS");
    return env != nullptr && env[0] == '1';
  }();
  return labels;
}
#endif

struct Params {
  float threshold = 1.f;
  float knee = 0.f;
  float pad[2]{};
  float scale = 1.f;
  float pad1 = 0.f;
  float pad2[2]{};
};

constexpr std::string_view BloomShader = R"(
struct Params {
    threshold: f32,
    knee: f32,
    pad: vec2<f32>,
    scale: f32,
    pad1: f32,
    pad2: vec2<f32>,
};
@group(0) @binding(0) var<uniform> params: Params;
@group(0) @binding(1) var s: sampler;
@group(0) @binding(2) var t: texture_2d<f32>;

@vertex
fn vs_main(@builtin(vertex_index) i: u32) -> @builtin(position) vec4<f32> {
    let p = array<vec2<f32>, 3>(vec2(-1.0, 1.0), vec2(-1.0, -3.0), vec2(3.0, 1.0));
    return vec4<f32>(p[i], 0.0, 1.0);
}

fn luma(c: vec3<f32>) -> f32 {
    return dot(c, vec3<f32>(0.2126, 0.7152, 0.0722));
}

fn tap(uv: vec2<f32>) -> vec3<f32> {
    return textureSampleLevel(t, s, uv, 0.0).rgb;
}

// Only what rises above the threshold glows, with a soft knee so the edge of
// the glowing region does not show.
fn bright(c: vec3<f32>) -> vec3<f32> {
    let m = max(c.r, max(c.g, c.b));
    let soft = clamp(m - params.threshold + params.knee, 0.0, 2.0 * params.knee);
    let curve = soft * soft / (4.0 * params.knee + 1e-5);
    let w = max(curve, m - params.threshold) / max(m, 1e-5);
    return c * w;
}

// Karis average: weighs each 2x2 group by its inverse luma, so a few single
// bright texels (sparkles, specks) do not flicker into large blobs.
fn karis(a: vec3<f32>, b: vec3<f32>, c: vec3<f32>, d: vec3<f32>) -> vec3<f32> {
    let s = (a + b + c + d) * 0.25;
    return s / (1.0 + luma(s));
}

fn down13(uv: vec2<f32>, prefilter: bool) -> vec3<f32> {
    let px = 1.0 / vec2<f32>(textureDimensions(t));
    let a = tap(uv + px * vec2(-2.0, -2.0));
    let b = tap(uv + px * vec2(0.0, -2.0));
    let c = tap(uv + px * vec2(2.0, -2.0));
    let d = tap(uv + px * vec2(-1.0, -1.0));
    let e = tap(uv + px * vec2(1.0, -1.0));
    let f = tap(uv + px * vec2(-2.0, 0.0));
    let g = tap(uv);
    let h = tap(uv + px * vec2(2.0, 0.0));
    let i = tap(uv + px * vec2(-1.0, 1.0));
    let j = tap(uv + px * vec2(1.0, 1.0));
    let k = tap(uv + px * vec2(-2.0, 2.0));
    let l = tap(uv + px * vec2(0.0, 2.0));
    let m = tap(uv + px * vec2(2.0, 2.0));
    if (prefilter) {
        let center = karis(bright(d), bright(e), bright(i), bright(j));
        let tl = karis(bright(a), bright(b), bright(f), bright(g));
        let tr = karis(bright(b), bright(c), bright(g), bright(h));
        let bl = karis(bright(f), bright(g), bright(k), bright(l));
        let br = karis(bright(g), bright(h), bright(l), bright(m));
        return center * 0.5 + (tl + tr + bl + br) * 0.125;
    }
    return (d + e + i + j) * 0.125 + (a + c + k + m) * 0.03125 + (b + f + h + l) * 0.0625 + g * 0.125;
}

@fragment
fn fs_prefilter(@builtin(position) frag: vec4<f32>) -> @location(0) vec4<f32> {
    return vec4<f32>(down13(frag.xy * params.pad, true), 1.0);
}

@fragment
fn fs_down(@builtin(position) frag: vec4<f32>) -> @location(0) vec4<f32> {
    return vec4<f32>(down13(frag.xy * params.pad, false), 1.0);
}

// 3x3 tent over the smaller level, added onto this one.
@fragment
fn fs_up(@builtin(position) frag: vec4<f32>) -> @location(0) vec4<f32> {
    let uv = frag.xy * params.pad;
    let px = 1.0 / vec2<f32>(textureDimensions(t));
    var c = tap(uv) * 4.0;
    c += (tap(uv + vec2(-px.x, 0.0)) + tap(uv + vec2(px.x, 0.0)) + tap(uv + vec2(0.0, -px.y)) + tap(uv + vec2(0.0, px.y))) * 2.0;
    c += tap(uv - px) + tap(uv + px) + tap(uv + vec2(-px.x, px.y)) + tap(uv + vec2(px.x, -px.y));
    return vec4<f32>(c / 16.0, 1.0);
}

// fs_prefilter, scaled for storage. (A version thresholding each of the 13
// taps once, instead of down13's up to four times, was no faster on PC.)
@fragment
fn fs_prefilter_scaled(@builtin(position) frag: vec4<f32>) -> @location(0) vec4<f32> {
    return vec4<f32>(down13(frag.xy * params.pad, true) * params.scale, 1.0);
}

// fs_up's tent in four bilinear taps. fs_up adds nine bilinear taps (at the
// pixel and one smaller-level texel around it, weights 1 2 1 / 4 per axis).
// Along an axis those read texels i-1..i+2 with the weights w0..w3 below; a
// bilinear tap reads a pair of neighbours with any split, so one tap covers
// i-1/i (weight wa = w0 + w1) and one i+1/i+2 (wb = w2 + w3). Same texels,
// same weights, edge clamping included.
@fragment
fn fs_up4(@builtin(position) frag: vec4<f32>) -> @location(0) vec4<f32> {
    let dims = vec2<f32>(textureDimensions(t));
    let tc = frag.xy * params.pad * dims - 0.5;
    let i = floor(tc);
    let f = tc - i;
    let w1 = f * 0.25 + (1.0 - f) * 0.5;
    let w3 = f * 0.25;
    let wa = 0.75 - 0.5 * f;
    let wb = 0.25 + 0.5 * f;
    let pa = (i - 0.5 + w1 / wa) / dims;
    let pb = (i + 1.5 + w3 / wb) / dims;
    let c = tap(pa) * (wa.x * wa.y) + tap(vec2(pb.x, pa.y)) * (wb.x * wa.y) +
            tap(vec2(pa.x, pb.y)) * (wa.x * wb.y) + tap(pb) * (wb.x * wb.y);
    return vec4<f32>(c, 1.0);
}
)";

struct Level {
  wgpu::Texture texture;
  wgpu::TextureView view;
  wgpu::BindGroup input;
};

wgpu::BindGroupLayout g_layout;
wgpu::RenderPipeline g_prefilter, g_down, g_up;
wgpu::Sampler g_sampler;
// Down and up passes targeting the same level share the same dimensions.
// Only the prefilter reads the threshold and knee, so Strong needs one
// additional block at the end.
wgpu::Buffer g_uniforms;
constexpr uint64_t UniformStride = 256;
std::array<Level, MaxLevels> g_levels;
uint32_t g_levelCount = 0;
uint32_t g_sourceWidth = 0, g_sourceHeight = 0;
wgpu::Texture g_blackTexture;
wgpu::TextureView g_black;

void create_pipelines() {
  wgpu::ShaderSourceWGSL source{};
  source.code = BloomShader;
  const wgpu::ShaderModuleDescriptor moduleDesc{.nextInChain = &source, .label = "Bloom"};
  const auto module = g_device.CreateShaderModule(&moduleDesc);
  const std::array entries{
      wgpu::BindGroupLayoutEntry{
          .binding = 0,
          .visibility = wgpu::ShaderStage::Fragment,
          .buffer = {.type = wgpu::BufferBindingType::Uniform, .hasDynamicOffset = true, .minBindingSize = sizeof(Params)},
      },
      wgpu::BindGroupLayoutEntry{
          .binding = 1,
          .visibility = wgpu::ShaderStage::Fragment,
          .sampler = {.type = wgpu::SamplerBindingType::Filtering},
      },
      wgpu::BindGroupLayoutEntry{
          .binding = 2,
          .visibility = wgpu::ShaderStage::Fragment,
          .texture = {.sampleType = wgpu::TextureSampleType::Float, .viewDimension = wgpu::TextureViewDimension::e2D},
      },
  };
  const wgpu::BindGroupLayoutDescriptor layoutDesc{.entryCount = entries.size(), .entries = entries.data()};
  g_layout = g_device.CreateBindGroupLayout(&layoutDesc);
  const wgpu::PipelineLayoutDescriptor pipelineLayoutDesc{.bindGroupLayoutCount = 1, .bindGroupLayouts = &g_layout};
  const auto pipelineLayout = g_device.CreatePipelineLayout(&pipelineLayoutDesc);
  static constexpr wgpu::BlendState Add{
      .color = {.operation = wgpu::BlendOperation::Add, .srcFactor = wgpu::BlendFactor::One, .dstFactor = wgpu::BlendFactor::One},
      .alpha = {.operation = wgpu::BlendOperation::Add, .srcFactor = wgpu::BlendFactor::Zero, .dstFactor = wgpu::BlendFactor::One},
  };
  const auto make = [&](const char* entry, const wgpu::BlendState* blend) {
    const wgpu::ColorTargetState target{.format = level_format(), .blend = blend};
    const wgpu::FragmentState fragment{.module = module, .entryPoint = entry, .targetCount = 1, .targets = &target};
    const wgpu::RenderPipelineDescriptor desc{
        .label = entry,
        .layout = pipelineLayout,
        .vertex = {.module = module, .entryPoint = "vs_main"},
        .primitive = {.topology = wgpu::PrimitiveTopology::TriangleList},
        .multisample = {.count = 1, .mask = UINT32_MAX},
        .fragment = &fragment,
    };
    return g_device.CreateRenderPipeline(&desc);
  };
  const bool legacy = legacy_chain();
  g_prefilter = make(legacy ? "fs_prefilter" : "fs_prefilter_scaled", nullptr);
  g_down = make("fs_down", nullptr);
  g_up = make(legacy ? "fs_up" : "fs_up4", &Add);
  const wgpu::SamplerDescriptor samplerDesc{
      .label = "Bloom sampler",
      .addressModeU = wgpu::AddressMode::ClampToEdge,
      .addressModeV = wgpu::AddressMode::ClampToEdge,
      .magFilter = wgpu::FilterMode::Linear,
      .minFilter = wgpu::FilterMode::Linear,
  };
  g_sampler = g_device.CreateSampler(&samplerDesc);
}

// [MP6] Phones and the browser run a compact chain: it starts at a quarter of
// the picture instead of half and is four levels long. The two passes that
// cost (the prefilter, 13 taps of the full picture, and the last upsample)
// then cover a quarter of the pixels, and the chain is 7 passes, not 11: on a
// tile-based GPU every pass has a fixed price. On a desktop GPU the full chain
// took as long as drawing the scene (mode select: 35 us against 38 us), which
// on a phone is the difference between 120 FPS and not. The glow keeps its
// shape; only its tightest layer is gone. MP6_BLOOM_COMPACT=0/1 overrides.
bool compact_chain() {
  static const bool compact = [] {
    const char* env = std::getenv("MP6_BLOOM_COMPACT");
    if (env != nullptr && (env[0] == '0' || env[0] == '1')) {
      return env[0] == '1';
    }
#if defined(__ANDROID__) || defined(__EMSCRIPTEN__)
    return true;
#else
    return false;
#endif
  }();
  return compact;
}

wgpu::BindGroup bind(const wgpu::TextureView& view, bool rotating);

void ensure_levels(uint32_t width, uint32_t height) {
  if (width == g_sourceWidth && height == g_sourceHeight && g_levelCount != 0) {
    return;
  }
  g_sourceWidth = width;
  g_sourceHeight = height;
  g_levelCount = 0;
  const wgpu::BufferDescriptor bufferDesc{
      .label = "Bloom uniforms",
      .usage = wgpu::BufferUsage::Uniform,
      .size = UniformStride * (MaxLevels + 1),
      .mappedAtCreation = true,
  };
  g_uniforms = g_device.CreateBuffer(&bufferDesc);
  auto* slots = g_uniforms ? static_cast<uint8_t*>(g_uniforms.GetMappedRange(0, bufferDesc.size)) : nullptr;
  if (!slots) {
    g_levels = {};
    g_uniforms = {};
    return;
  }
  uint32_t w = width, h = height;
  const bool compact = compact_chain();
  if (compact) {
    w = std::max(1u, (w + 1) / 2);
    h = std::max(1u, (h + 1) / 2);
  }
  for (auto& level : g_levels) {
    if (compact && g_levelCount == 4) {
      break;
    }
    w = std::max(1u, (w + 1) / 2);
    h = std::max(1u, (h + 1) / 2);
    if (g_levelCount >= 2 && std::min(w, h) < 8) {
      break;
    }
    const wgpu::TextureDescriptor desc{
        .label = "Bloom level",
        .usage = wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::TextureBinding,
        .size = {w, h, 1},
        .format = level_format(),
    };
    level.texture = g_device.CreateTexture(&desc);
    level.view = level.texture.CreateView();
    Params params{0.82f, 0.12f, {1.f / float(w), 1.f / float(h)}, legacy_chain() ? 1.f : BloomScale};
    std::memcpy(slots + g_levelCount * UniformStride, &params, sizeof(Params));
    if (g_levelCount == 0) {
      params.threshold = 0.72f;
      params.knee = 0.2f;
      std::memcpy(slots + MaxLevels * UniformStride, &params, sizeof(Params));
    }
    ++g_levelCount;
  }
  g_uniforms.Unmap();
  for (uint32_t i = 0; i < g_levelCount; ++i) {
    g_levels[i].input = bind(g_levels[i].view, false);
  }
  for (uint32_t i = g_levelCount; i < MaxLevels; ++i) {
    g_levels[i] = {};
  }
}

wgpu::BindGroup bind(const wgpu::TextureView& view, bool rotating) {
  const std::array entries{
      wgpu::BindGroupEntry{.binding = 0, .buffer = g_uniforms, .size = sizeof(Params)},
      wgpu::BindGroupEntry{.binding = 1, .sampler = g_sampler},
      wgpu::BindGroupEntry{.binding = 2, .textureView = view},
  };
  const wgpu::BindGroupDescriptor desc{.layout = g_layout, .entryCount = entries.size(), .entries = entries.data()};
  // A level already owns its binding. Only rotating inputs need the shared cache.
  return rotating ? gfx::cached_bind_group(desc) : g_device.CreateBindGroup(&desc);
}

void run_pass(const wgpu::CommandEncoder& encoder, const Level& target, const wgpu::RenderPipeline& pipeline,
              const wgpu::BindGroup& input, uint32_t uniformIndex, bool load, [[maybe_unused]] const char* label) {
  const wgpu::RenderPassColorAttachment attachment{
      .view = target.view,
      .loadOp = load ? wgpu::LoadOp::Load : wgpu::LoadOp::Clear,
      .storeOp = wgpu::StoreOp::Store,
  };
  const wgpu::RenderPassDescriptor passDesc{
      .label = "Bloom",
      .colorAttachmentCount = 1,
      .colorAttachments = &attachment,
#ifndef AURORA_PLAYER_BUILD
      .timestampWrites = gpu_prof::pass_writes(pass_labels() ? label : "Bloom"),
#endif
  };
  const auto pass = encoder.BeginRenderPass(&passDesc);
  pass.SetPipeline(pipeline);
  const uint32_t offset = uniformIndex * UniformStride;
  pass.SetBindGroup(0, input, 1, &offset);
  aurora::gfx::draw(pass, 3);
  pass.End();
}
} // namespace

void set_bloom(int level) noexcept { g_bloomLevel.store(std::clamp(level, 0, 2), std::memory_order_relaxed); }

int bloom_level() noexcept { return g_bloomLevel.load(std::memory_order_relaxed); }

void set_bloom_chain(int chain) noexcept {
  g_chainWanted.store(chain < 0 ? -1 : chain != 0 ? 1 : 0, std::memory_order_relaxed);
}

float bloom_strength() noexcept {
  // The chain stores BloomScale x the bloom value (legacy: the value).
  const float unscale = legacy_chain() ? 1.f : 1.f / BloomScale;
  switch (bloom_level()) {
  case 1:
    return 0.12f * unscale;
  case 2:
    return 0.22f * unscale;
  default:
    return 0.f;
  }
}

const wgpu::TextureView& black_view() {
  if (!g_black) {
    const wgpu::TextureDescriptor desc{
        .label = "Bloom off",
        .usage = wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::CopyDst,
        .size = {1, 1, 1},
        .format = wgpu::TextureFormat::RGBA16Float,
    };
    g_blackTexture = g_device.CreateTexture(&desc);
    const std::array<uint16_t, 4> zero{0, 0, 0, 0x3C00};
    const wgpu::TexelCopyTextureInfo dst{.texture = g_blackTexture};
    const wgpu::TexelCopyBufferLayout layout{.bytesPerRow = 8, .rowsPerImage = 1};
    const wgpu::Extent3D size{1, 1, 1};
    g_queue.WriteTexture(&dst, zero.data(), sizeof(zero), &layout, &size);
    g_black = g_blackTexture.CreateView();
  }
  return g_black;
}

const wgpu::TextureView* bloom(const wgpu::CommandEncoder& encoder, const TextureWithSampler& source) {
  const int level = bloom_level();
  if (level == 0 && g_levelCount != 0) {
    g_levels = {};
    g_levelCount = 0;
    g_uniforms = {};
  }
  if (level == 0 || !source.view) {
    return nullptr;
  }
  if (const bool legacy = wanted_legacy(); !g_prefilter || legacy != g_legacy) {
    // The other chain: its own pipelines and level format.
    g_legacy = legacy;
    g_levels = {};
    g_levelCount = 0;
    g_sourceWidth = g_sourceHeight = 0;
    create_pipelines();
  }
  ensure_levels(source.size.width, source.size.height);
  if (g_levelCount == 0) {
    return nullptr;
  }
  // The source may rotate or come from an upscaler. All other inputs and
  // all parameter blocks live as long as the levels, even across strength changes.
  run_pass(encoder, g_levels[0], g_prefilter, bind(source.view, true), level == 2 ? MaxLevels : 0, false, "Bloom prefilter");
  for (uint32_t i = 1; i < g_levelCount; ++i) {
    run_pass(encoder, g_levels[i], g_down, g_levels[i - 1].input, i, false, "Bloom down");
  }
  for (uint32_t i = g_levelCount - 1; i > 0; --i) {
    run_pass(encoder, g_levels[i - 1], g_up, g_levels[i].input, i - 1, true,
             i == 1 ? "Bloom up last" : "Bloom up");
  }
  return &g_levels[0].view;
}

void shutdown() noexcept {
  g_levels = {};
  g_levelCount = 0;
  g_sourceWidth = g_sourceHeight = 0;
  g_prefilter = g_down = g_up = {};
  g_layout = {};
  g_sampler = {};
  g_uniforms = {};
  g_blackTexture = {};
  g_black = {};
}
} // namespace aurora::webgpu::post
