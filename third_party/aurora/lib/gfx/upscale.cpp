#include "upscale.hpp"
#include <aurora/draw_count.hpp>

#include "../gx/motion.hpp"
#include "../internal.hpp"
#include "../window.hpp"
#include "render_worker.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <mutex>
#include <string>
#include <thread>
#include <type_traits>

#if defined(_WIN32) && !defined(__EMSCRIPTEN__)
#define MP6_UPSCALE_TEMPORAL 1
#define WIN32_LEAN_AND_MEAN 1
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include "upscale_helper_api.h"
#endif

// [MP6] Upscalers.
//
// FSR 1 renders the EFB at a fraction of the output size and upscales it in
// two passes: EASU (edge-adaptive upsampling, here) into a viewport-sized
// image, then RCAS sharpening inside the present pass (gpu.cpp). Pure WGSL,
// so it runs on every platform.
//
// DLSS, XeSS and FSR 3.1+ are temporal: each frame the projection is moved by
// a sub-pixel jitter, every EFB draw writes its motion into a second target
// (gx/motion.cpp), and after the frame's passes the color, depth and motion
// go to mp6_upscale.dll, which upscales them on its own D3D12 queue into a
// shared output texture the present pass then reads. The vendor SDKs need
// D3D12 resources Dawn's C API does not expose, hence the helper; the
// protocol is in upscale_helper_api.h.
namespace aurora::gfx::upscale {
namespace {
Module Log("aurora::upscale");

// Requested selection, packed kind | quality << 8 (any thread).
std::atomic<uint32_t> g_requested{0};
std::atomic<bool> g_resetRequested{false};
std::atomic<bool> g_motionWanted{false};

// --- Recording thread.
AuroraUpscaler g_kind = AURORA_UPSCALER_NONE;
AuroraUpscaleQuality g_quality = AURORA_UPSCALE_QUALITY;
uint32_t g_applied = 0;
bool g_scaleOwned = false;
float g_ratio = 1.f; // output / render, per axis
bool g_frameMotion = false;
bool g_frameTemporal = false; // motion for a temporal upscaler (jittered)
bool g_frameFsr1 = false;
bool g_reset = true;
uint32_t g_jitterIndex = 0;
Vec2<float> g_jitter{};
webgpu::TextureWithSampler g_motion;

bool is_temporal(AuroraUpscaler kind) noexcept {
  return kind == AURORA_UPSCALER_DLSS || kind == AURORA_UPSCALER_XESS || kind == AURORA_UPSCALER_FSR;
}

// Each vendor's own render-size ratio for a quality step.
float ratio_for(AuroraUpscaler kind, AuroraUpscaleQuality quality) noexcept {
  const auto q = static_cast<int>(quality);
  switch (kind) {
  case AURORA_UPSCALER_DLSS: {
    static constexpr float r[] = {1.f, 1.3f, 1.5f, 1.724f, 2.f, 3.f};
    return r[std::clamp(q, 0, 5)];
  }
  case AURORA_UPSCALER_XESS: {
    // XeSS 1.3+: Native AA, Ultra Quality, Quality, Balanced, Performance, Ultra Performance.
    static constexpr float r[] = {1.f, 1.5f, 1.7f, 2.f, 2.3f, 3.f};
    return r[std::clamp(q, 0, 5)];
  }
  case AURORA_UPSCALER_FSR:
  case AURORA_UPSCALER_FSR1: {
    static constexpr float r[] = {1.f, 1.3f, 1.5f, 1.7f, 2.f, 3.f};
    return r[std::clamp(q, 0, 5)];
  }
  default:
    return 1.f;
  }
}

float halton(uint32_t index, uint32_t base) noexcept {
  float f = 1.f, r = 0.f;
  while (index > 0) {
    f /= static_cast<float>(base);
    r += f * static_cast<float>(index % base);
    index /= base;
  }
  return r;
}

#ifdef MP6_UPSCALE_TEMPORAL
// --- The helper DLL. Loaded and probed on its own thread at GPU init; every
// later call comes from the render worker.
struct Helper {
  HMODULE dll = nullptr;
  PFN_mp6up_init init = nullptr;
  PFN_mp6up_supported supported = nullptr;
  PFN_mp6up_backend_name backendName = nullptr;
  PFN_mp6up_configure configure = nullptr;
  PFN_mp6up_evaluate evaluate = nullptr;
  PFN_mp6up_shutdown shutdown = nullptr;
  // The helper records on Dawn's own queue: its lists and Dawn's run in
  // submission order, so neither waits on a fence of the other.
  bool sharedQueue = false;
};
Helper g_helper;
std::thread g_probeThread;
std::atomic<bool> g_probed{false};
std::atomic<uint32_t> g_temporalMask{0}; // bit (1 << AuroraUpscaler)
std::mutex g_namesMutex;
std::string g_names[5];

int backend_of(AuroraUpscaler kind) noexcept {
  switch (kind) {
  case AURORA_UPSCALER_DLSS: return MP6UP_BACKEND_DLSS;
  case AURORA_UPSCALER_XESS: return MP6UP_BACKEND_XESS;
  case AURORA_UPSCALER_FSR: return MP6UP_BACKEND_FSR;
  default: return 0;
  }
}

void helper_log(int level, const char* message) {
  if (level >= 2) {
    Log.error("{}", message);
  } else if (level == 1) {
    Log.warn("{}", message);
  } else {
    Log.info("{}", message);
  }
}

void probe(uint32_t luidLow, int32_t luidHigh) {
  g_helper.dll = LoadLibraryW(L"mp6_upscale.dll");
  if (g_helper.dll == nullptr) {
    Log.info("Temporal upscalers unavailable: mp6_upscale.dll not found");
    return;
  }
  const auto load = [](auto& fn, const char* name) {
    fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(GetProcAddress(g_helper.dll, name));
    return fn != nullptr;
  };
  if (!load(g_helper.init, "mp6up_init") || !load(g_helper.supported, "mp6up_supported") ||
      !load(g_helper.backendName, "mp6up_backend_name") || !load(g_helper.configure, "mp6up_configure") ||
      !load(g_helper.evaluate, "mp6up_evaluate") || !load(g_helper.shutdown, "mp6up_shutdown")) {
    Log.warn("Temporal upscalers unavailable: mp6_upscale.dll is from another build");
    g_helper = {};
    return;
  }
  const mp6up_init_desc desc{
      .abi = MP6UP_ABI,
      .luidLowPart = luidLow,
      .luidHighPart = luidHigh,
      .dataPath = nullptr,
      .log = helper_log,
  };
  PFN_mp6up_init_dawn_queue initDawnQueue = nullptr;
  static const bool ownDevice = [] {
    const char* env = std::getenv("MP6_UPSCALE_OWN_DEVICE"); // comparison runs
    return env != nullptr && env[0] == '1';
  }();
  g_helper.sharedQueue = !ownDevice && webgpu::g_backendType == wgpu::BackendType::D3D12 &&
                         load(initDawnQueue, "mp6up_init_dawn_queue") &&
                         initDawnQueue(&desc, webgpu::g_device.Get()) == 0;
  if (!g_helper.sharedQueue) {
    if (const int r = g_helper.init(&desc); r != 0) {
      Log.warn("Temporal upscalers unavailable: helper init failed ({})", r);
      g_helper.shutdown();
      g_helper = {};
      return;
    }
  }
  const uint32_t backends = g_helper.supported();
  uint32_t mask = 0;
  std::lock_guard lock{g_namesMutex};
  for (const auto kind : {AURORA_UPSCALER_DLSS, AURORA_UPSCALER_XESS, AURORA_UPSCALER_FSR}) {
    if (backends & (1u << backend_of(kind))) {
      mask |= 1u << kind;
      g_names[kind] = g_helper.backendName(backend_of(kind));
    }
  }
  g_temporalMask.store(mask, std::memory_order_release);
}

bool helper_ready() noexcept {
  if (!g_probed.load(std::memory_order_acquire)) {
    return false;
  }
  if (g_probeThread.joinable()) {
    g_probeThread.join();
  }
  return g_helper.dll != nullptr;
}
#endif

// --- Render worker: FSR 1 EASU.
//
// Edge-adaptive spatial upsampling, the first pass of AMD FidelityFX Super
// Resolution 1 (ffx_fsr1.h, Copyright (c) 2021 Advanced Micro Devices, Inc.,
// MIT licence: see licenses/upscalers/AMD-FSR-LICENSE.md), ported to WGSL:
// 32-bit path, 12 taps fetched as four gathers per channel.
constexpr std::string_view EasuShader = R"(
struct Uniforms {
    // con0.xy: output pixel -> input pixel scale, con0.zw: offset.
    con0: vec4<f32>,
    // 1 / input size.
    rcp_in: vec2<f32>,
};
@group(0) @binding(0) var<uniform> u: Uniforms;
@group(0) @binding(1) var s: sampler;
@group(0) @binding(2) var t: texture_2d<f32>;

@vertex
fn vs_main(@builtin(vertex_index) i: u32) -> @builtin(position) vec4<f32> {
    let p = array<vec2<f32>, 3>(vec2(-1.0, 1.0), vec2(-1.0, -3.0), vec2(3.0, 1.0));
    return vec4<f32>(p[i], 0.0, 1.0);
}

fn rcp_safe(x: f32) -> f32 { return 1.0 / max(x, 1.0 / 32768.0); }

// Accumulate the edge direction and length of one of the four bilinear
// neighbours (a above, b left, c centre, d right, e below), weighted by w.
fn easu_set(dir: ptr<function, vec2<f32>>, len: ptr<function, f32>, w: f32,
            la: f32, lb: f32, lc: f32, ld: f32, le: f32) {
    let dir_x = ld - lb;
    let len_x = clamp(abs(dir_x) * rcp_safe(max(abs(ld - lc), abs(lc - lb))), 0.0, 1.0);
    let dir_y = le - la;
    let len_y = clamp(abs(dir_y) * rcp_safe(max(abs(le - lc), abs(lc - la))), 0.0, 1.0);
    *dir += vec2<f32>(dir_x, dir_y) * w;
    *len += (len_x * len_x + len_y * len_y) * w;
}

// Lanczos-2 approximation along the rotated, stretched offset.
fn easu_tap(ac: ptr<function, vec3<f32>>, aw: ptr<function, f32>, off: vec2<f32>, dir: vec2<f32>,
            len2: vec2<f32>, lob: f32, clp: f32, c: vec3<f32>) {
    let v = vec2<f32>(off.x * dir.x + off.y * dir.y, off.x * -dir.y + off.y * dir.x) * len2;
    let d2 = min(dot(v, v), clp);
    var wb = 0.4 * d2 - 1.0;
    var wa = lob * d2 - 1.0;
    wb = wb * wb;
    wa = wa * wa;
    wb = 1.5625 * wb - 0.5625;
    let w = wb * wa;
    *ac += c * w;
    *aw += w;
}

@fragment
fn fs_main(@builtin(position) frag: vec4<f32>) -> @location(0) vec4<f32> {
    var pp = floor(frag.xy) * u.con0.xy + u.con0.zw;
    let fp = floor(pp);
    pp -= fp;
    // Gather corners: (0) b c above f, (1) i j / f e, (2) k l / h g, (3) o n.
    let p0 = (fp + vec2<f32>(1.0, -1.0)) * u.rcp_in;
    let p1 = p0 + vec2<f32>(-1.0, 2.0) * u.rcp_in;
    let p2 = p0 + vec2<f32>(1.0, 2.0) * u.rcp_in;
    let p3 = p0 + vec2<f32>(0.0, 4.0) * u.rcp_in;
    let bczzR = textureGather(0, t, s, p0);
    let bczzG = textureGather(1, t, s, p0);
    let bczzB = textureGather(2, t, s, p0);
    let ijfeR = textureGather(0, t, s, p1);
    let ijfeG = textureGather(1, t, s, p1);
    let ijfeB = textureGather(2, t, s, p1);
    let klhgR = textureGather(0, t, s, p2);
    let klhgG = textureGather(1, t, s, p2);
    let klhgB = textureGather(2, t, s, p2);
    let zzonR = textureGather(0, t, s, p3);
    let zzonG = textureGather(1, t, s, p3);
    let zzonB = textureGather(2, t, s, p3);
    // Luma times two.
    let bczzL = bczzB * 0.5 + (bczzR * 0.5 + bczzG);
    let ijfeL = ijfeB * 0.5 + (ijfeR * 0.5 + ijfeG);
    let klhgL = klhgB * 0.5 + (klhgR * 0.5 + klhgG);
    let zzonL = zzonB * 0.5 + (zzonR * 0.5 + zzonG);
    let bL = bczzL.x; let cL = bczzL.y;
    let iL = ijfeL.x; let jL = ijfeL.y; let fL = ijfeL.z; let eL = ijfeL.w;
    let kL = klhgL.x; let lL = klhgL.y; let hL = klhgL.z; let gL = klhgL.w;
    let oL = zzonL.z; let nL = zzonL.w;
    var dir = vec2<f32>(0.0);
    var len = 0.0;
    easu_set(&dir, &len, (1.0 - pp.x) * (1.0 - pp.y), bL, eL, fL, gL, jL);
    easu_set(&dir, &len, pp.x * (1.0 - pp.y), cL, fL, gL, hL, kL);
    easu_set(&dir, &len, (1.0 - pp.x) * pp.y, fL, iL, jL, kL, nL);
    easu_set(&dir, &len, pp.x * pp.y, gL, jL, kL, lL, oL);
    let dir_r2 = dot(dir, dir);
    let flat_dir = dir_r2 < 1.0 / 32768.0;
    dir = select(dir * inverseSqrt(max(dir_r2, 1.0 / 32768.0)), vec2<f32>(1.0, 0.0), flat_dir);
    len = len * 0.5;
    len = len * len;
    let stretch = dot(dir, dir) * rcp_safe(max(abs(dir.x), abs(dir.y)));
    let len2 = vec2<f32>(1.0 + (stretch - 1.0) * len, 1.0 - 0.5 * len);
    let lob = 0.5 + ((1.0 / 4.0 - 0.04) - 0.5) * len;
    let clp = 1.0 / lob;
    let f = vec3<f32>(ijfeR.z, ijfeG.z, ijfeB.z);
    let g = vec3<f32>(klhgR.w, klhgG.w, klhgB.w);
    let j = vec3<f32>(ijfeR.y, ijfeG.y, ijfeB.y);
    let k = vec3<f32>(klhgR.x, klhgG.x, klhgB.x);
    let min4 = min(min(f, g), min(j, k));
    let max4 = max(max(f, g), max(j, k));
    var ac = vec3<f32>(0.0);
    var aw = 0.0;
    easu_tap(&ac, &aw, vec2<f32>(0.0, -1.0) - pp, dir, len2, lob, clp, vec3<f32>(bczzR.x, bczzG.x, bczzB.x));
    easu_tap(&ac, &aw, vec2<f32>(1.0, -1.0) - pp, dir, len2, lob, clp, vec3<f32>(bczzR.y, bczzG.y, bczzB.y));
    easu_tap(&ac, &aw, vec2<f32>(-1.0, 1.0) - pp, dir, len2, lob, clp, vec3<f32>(ijfeR.x, ijfeG.x, ijfeB.x));
    easu_tap(&ac, &aw, vec2<f32>(0.0, 1.0) - pp, dir, len2, lob, clp, j);
    easu_tap(&ac, &aw, vec2<f32>(0.0, 0.0) - pp, dir, len2, lob, clp, f);
    easu_tap(&ac, &aw, vec2<f32>(-1.0, 0.0) - pp, dir, len2, lob, clp, vec3<f32>(ijfeR.w, ijfeG.w, ijfeB.w));
    easu_tap(&ac, &aw, vec2<f32>(1.0, 1.0) - pp, dir, len2, lob, clp, k);
    easu_tap(&ac, &aw, vec2<f32>(2.0, 1.0) - pp, dir, len2, lob, clp, vec3<f32>(klhgR.y, klhgG.y, klhgB.y));
    easu_tap(&ac, &aw, vec2<f32>(2.0, 0.0) - pp, dir, len2, lob, clp, vec3<f32>(klhgR.z, klhgG.z, klhgB.z));
    easu_tap(&ac, &aw, vec2<f32>(1.0, 0.0) - pp, dir, len2, lob, clp, g);
    easu_tap(&ac, &aw, vec2<f32>(1.0, 2.0) - pp, dir, len2, lob, clp, vec3<f32>(zzonR.z, zzonG.z, zzonB.z));
    easu_tap(&ac, &aw, vec2<f32>(0.0, 2.0) - pp, dir, len2, lob, clp, vec3<f32>(zzonR.w, zzonG.w, zzonB.w));
    let c = min(max4, max(min4, ac / aw));
    return vec4<f32>(c, 1.0);
}
)";

struct EasuUniform {
  float con0[4];
  float rcpIn[2];
  float pad[2];
};
wgpu::RenderPipeline g_easuPipeline;
wgpu::Buffer g_easuUniform;
wgpu::Sampler g_easuSampler;
webgpu::TextureWithSampler g_fsr1Output;

void create_easu() {
  wgpu::ShaderSourceWGSL source{};
  source.code = EasuShader;
  const wgpu::ShaderModuleDescriptor moduleDesc{.nextInChain = &source, .label = "FSR 1 EASU"};
  const auto module = webgpu::g_device.CreateShaderModule(&moduleDesc);
  const wgpu::ColorTargetState target{.format = webgpu::g_graphicsConfig.surfaceConfiguration.format};
  const wgpu::FragmentState fragment{.module = module, .entryPoint = "fs_main", .targetCount = 1, .targets = &target};
  const wgpu::RenderPipelineDescriptor desc{
      .label = "FSR 1 EASU",
      .vertex = {.module = module, .entryPoint = "vs_main"},
      .primitive = {.topology = wgpu::PrimitiveTopology::TriangleList},
      .multisample = {.count = 1, .mask = UINT32_MAX},
      .fragment = &fragment,
  };
  g_easuPipeline = webgpu::g_device.CreateRenderPipeline(&desc);
  const wgpu::BufferDescriptor bufDesc{
      .label = "FSR 1 EASU uniforms",
      .usage = wgpu::BufferUsage::Uniform | wgpu::BufferUsage::CopyDst,
      .size = sizeof(EasuUniform),
  };
  g_easuUniform = webgpu::g_device.CreateBuffer(&bufDesc);
  const wgpu::SamplerDescriptor samplerDesc{
      .label = "FSR 1 EASU sampler",
      .addressModeU = wgpu::AddressMode::ClampToEdge,
      .addressModeV = wgpu::AddressMode::ClampToEdge,
      .magFilter = wgpu::FilterMode::Linear,
      .minFilter = wgpu::FilterMode::Linear,
  };
  g_easuSampler = webgpu::g_device.CreateSampler(&samplerDesc);
}

const webgpu::TextureWithSampler* run_easu(const wgpu::CommandEncoder& encoder, const Viewport& viewport) {
  const auto& source = webgpu::present_source();
  const uint32_t ow = std::max(1u, static_cast<uint32_t>(std::lround(viewport.width)));
  const uint32_t oh = std::max(1u, static_cast<uint32_t>(std::lround(viewport.height)));
  if (ow <= source.size.width && oh <= source.size.height) {
    return nullptr; // nothing to upscale (e.g. a tiny window)
  }
  if (!g_easuPipeline) {
    create_easu();
  }
  if (!g_fsr1Output.texture || g_fsr1Output.size.width != ow || g_fsr1Output.size.height != oh ||
      g_fsr1Output.format != source.format) {
    g_fsr1Output = webgpu::create_render_texture(ow, oh, false);
  }
  const float iw = static_cast<float>(source.size.width);
  const float ih = static_cast<float>(source.size.height);
  const EasuUniform uniform{
      .con0 = {iw / static_cast<float>(ow), ih / static_cast<float>(oh), 0.5f * iw / static_cast<float>(ow) - 0.5f,
               0.5f * ih / static_cast<float>(oh) - 0.5f},
      .rcpIn = {1.f / iw, 1.f / ih},
  };
  webgpu::g_queue.WriteBuffer(g_easuUniform, 0, &uniform, sizeof(uniform));
  const std::array entries{
      wgpu::BindGroupEntry{.binding = 0, .buffer = g_easuUniform, .size = sizeof(EasuUniform)},
      wgpu::BindGroupEntry{.binding = 1, .sampler = g_easuSampler},
      wgpu::BindGroupEntry{.binding = 2, .textureView = source.view},
  };
  const wgpu::BindGroupDescriptor bgDesc{
      .layout = g_easuPipeline.GetBindGroupLayout(0),
      .entryCount = entries.size(),
      .entries = entries.data(),
  };
  const auto bindGroup = webgpu::g_device.CreateBindGroup(&bgDesc);
  const wgpu::RenderPassColorAttachment attachment{
      .view = g_fsr1Output.view,
      .loadOp = wgpu::LoadOp::Clear,
      .storeOp = wgpu::StoreOp::Store,
  };
  const wgpu::RenderPassDescriptor passDesc{
      .label = "FSR 1 EASU",
      .colorAttachmentCount = 1,
      .colorAttachments = &attachment,
      .timestampWrites = gpu_pass_timestamps("FSR 1 EASU"),
  };
  const auto pass = encoder.BeginRenderPass(&passDesc);
  pass.SetPipeline(g_easuPipeline);
  pass.SetBindGroup(0, bindGroup);
  aurora::gfx::draw(pass, 3);
  pass.End();
  return &g_fsr1Output;
}

#ifdef MP6_UPSCALE_TEMPORAL
// --- Render worker: the temporal upscalers.
struct Shared {
  wgpu::SharedTextureMemory memory;
  webgpu::TextureWithSampler image;
  bool inAccess = false;
};
struct Temporal {
  int backend = 0;
  int quality = 0;
  uint32_t renderWidth = 0, renderHeight = 0, outputWidth = 0, outputHeight = 0;
  wgpu::TextureFormat colorFormat = wgpu::TextureFormat::Undefined;
  bool configured = false;
  bool failed = false; // this configuration failed: present the EFB instead
  Shared color, depth, motion, output;
  void* fenceHandle = nullptr;
  wgpu::SharedFence fence;   // the helper's
  uint64_t fenceValue = 0;   // last value it signaled
  LARGE_INTEGER lastEval{};
  wgpu::RenderPipeline depthCopy;
};
Temporal g_temporal;

uint32_t dxgi_format(wgpu::TextureFormat format) noexcept {
  switch (format) {
  case wgpu::TextureFormat::BGRA8Unorm: return 87; // DXGI_FORMAT_B8G8R8A8_UNORM
  case wgpu::TextureFormat::RGBA8Unorm: return 28; // DXGI_FORMAT_R8G8B8A8_UNORM
  default: return 0;
  }
}

bool import_texture(Shared& out, void* handle, const char* label) {
  wgpu::SharedTextureMemoryDXGISharedHandleDescriptor dxgi{};
  dxgi.handle = handle;
  dxgi.useKeyedMutex = false;
  const wgpu::SharedTextureMemoryDescriptor desc{.nextInChain = &dxgi, .label = label};
  out.memory = webgpu::g_device.ImportSharedTextureMemory(&desc);
  if (!out.memory) {
    return false;
  }
  auto texture = out.memory.CreateTexture();
  if (!texture) {
    return false;
  }
  const wgpu::SamplerDescriptor samplerDesc{
      .label = label,
      .addressModeU = wgpu::AddressMode::ClampToEdge,
      .addressModeV = wgpu::AddressMode::ClampToEdge,
      .magFilter = wgpu::FilterMode::Linear,
      .minFilter = wgpu::FilterMode::Linear,
  };
  out.image = webgpu::TextureWithSampler{
      .texture = texture,
      .view = texture.CreateView(),
      .size = {texture.GetWidth(), texture.GetHeight(), 1},
      .format = texture.GetFormat(),
      .sampler = webgpu::g_device.CreateSampler(&samplerDesc),
  };
  out.inAccess = false;
  return true;
}

void begin_access(Shared& s, bool initialized) {
  const wgpu::SharedFence fences[] = {g_temporal.fence};
  const uint64_t values[] = {g_temporal.fenceValue};
  // On the shared queue the helper's list already precedes every later Dawn
  // list. A fence wait there only parks the hardware queue for a round trip.
  const bool wait = g_temporal.fence && g_temporal.fenceValue != 0 && !g_helper.sharedQueue;
  const wgpu::SharedTextureMemoryBeginAccessDescriptor desc{
      .concurrentRead = false,
      .initialized = initialized,
      .fenceCount = wait ? 1u : 0u,
      .fences = wait ? fences : nullptr,
      .signaledValueCount = wait ? 1u : 0u,
      .signaledValues = wait ? values : nullptr,
  };
  s.inAccess = static_cast<bool>(s.memory.BeginAccess(s.image.texture, &desc));
  if (!s.inAccess) {
    Log.warn("BeginAccess failed on an upscaler texture");
  }
}

// Ends an access; returns the fence the helper must wait on (null if none).
void* end_access(Shared& s, uint64_t& value) {
  if (!s.inAccess) {
    return nullptr;
  }
  s.inAccess = false;
  wgpu::SharedTextureMemoryEndAccessState state{};
  if (!s.memory.EndAccess(s.image.texture, &state) || state.fenceCount == 0) {
    return nullptr;
  }
  void* handle = nullptr;
  for (size_t i = 0; i < state.fenceCount; ++i) {
    wgpu::SharedFenceDXGISharedHandleExportInfo dxgi{};
    wgpu::SharedFenceExportInfo info{.nextInChain = &dxgi};
    state.fences[i].ExportInfo(&info);
    if (dxgi.handle != nullptr) {
      handle = dxgi.handle;
      value = std::max(value, state.signaledValues[i]);
    }
  }
  return handle;
}

void release_temporal() {
  for (Shared* s : {&g_temporal.color, &g_temporal.depth, &g_temporal.motion, &g_temporal.output}) {
    uint64_t ignored = 0;
    end_access(*s, ignored);
    *s = {};
  }
  g_temporal.configured = false;
}

void create_depth_copy() {
  wgpu::ShaderSourceWGSL source{};
  source.code = R"(
@group(0) @binding(0) var d: texture_depth_2d;
@vertex
fn vs_main(@builtin(vertex_index) i: u32) -> @builtin(position) vec4<f32> {
    let p = array<vec2<f32>, 3>(vec2(-1.0, 1.0), vec2(-1.0, -3.0), vec2(3.0, 1.0));
    return vec4<f32>(p[i], 0.0, 1.0);
}
@fragment
fn fs_main(@builtin(position) frag: vec4<f32>) -> @location(0) vec4<f32> {
    return vec4<f32>(textureLoad(d, vec2<i32>(frag.xy), 0), 0.0, 0.0, 1.0);
}
)";
  const wgpu::ShaderModuleDescriptor moduleDesc{.nextInChain = &source, .label = "Upscaler depth copy"};
  const auto module = webgpu::g_device.CreateShaderModule(&moduleDesc);
  const wgpu::ColorTargetState target{.format = wgpu::TextureFormat::R32Float};
  const wgpu::FragmentState fragment{.module = module, .entryPoint = "fs_main", .targetCount = 1, .targets = &target};
  const wgpu::RenderPipelineDescriptor desc{
      .label = "Upscaler depth copy",
      .vertex = {.module = module, .entryPoint = "vs_main"},
      .primitive = {.topology = wgpu::PrimitiveTopology::TriangleList},
      .multisample = {.count = 1, .mask = UINT32_MAX},
      .fragment = &fragment,
  };
  g_temporal.depthCopy = webgpu::g_device.CreateRenderPipeline(&desc);
}

bool configure_temporal(int backend, int quality, uint32_t rw, uint32_t rh, uint32_t ow, uint32_t oh,
                        wgpu::TextureFormat colorFormat) {
  auto& t = g_temporal;
  if (t.configured && t.backend == backend && t.quality == quality && t.renderWidth == rw && t.renderHeight == rh &&
      t.outputWidth == ow && t.outputHeight == oh && t.colorFormat == colorFormat) {
    return true;
  }
  if (!t.configured && t.failed && t.backend == backend && t.quality == quality && t.renderWidth == rw &&
      t.renderHeight == rh && t.outputWidth == ow && t.outputHeight == oh && t.colorFormat == colorFormat) {
    return false; // already failed with exactly these settings
  }
  release_temporal();
  t.backend = backend;
  t.quality = quality;
  t.renderWidth = rw;
  t.renderHeight = rh;
  t.outputWidth = ow;
  t.outputHeight = oh;
  t.colorFormat = colorFormat;
  t.failed = true;
  const uint32_t format = dxgi_format(colorFormat);
  if (format == 0) {
    Log.warn("Temporal upscaler: unsupported EFB format {}", static_cast<uint32_t>(colorFormat));
    return false;
  }
  mp6up_targets targets{
      .backend = backend,
      .quality = quality,
      .renderWidth = rw,
      .renderHeight = rh,
      .outputWidth = ow,
      .outputHeight = oh,
      .colorFormat = format,
      .depthInverted = gx::UseReversedZ ? 1 : 0,
  };
  if (const int r = g_helper.configure(&targets); r != 0) {
    Log.warn("Temporal upscaler: configure failed ({})", r);
    return false;
  }
  if (!import_texture(t.color, targets.color, "Upscaler color") ||
      !import_texture(t.depth, targets.depth, "Upscaler depth") ||
      !import_texture(t.motion, targets.motion, "Upscaler motion") ||
      !import_texture(t.output, targets.output, "Upscaler output")) {
    Log.warn("Temporal upscaler: Dawn could not import the shared textures");
    release_temporal();
    return false;
  }
  if (targets.fence != t.fenceHandle) {
    wgpu::SharedFenceDXGISharedHandleDescriptor dxgi{};
    dxgi.handle = targets.fence;
    const wgpu::SharedFenceDescriptor desc{.nextInChain = &dxgi, .label = "Upscaler fence"};
    t.fence = webgpu::g_device.ImportSharedFence(&desc);
    t.fenceHandle = targets.fence;
    t.fenceValue = 0;
  }
  if (!t.fence) {
    Log.warn("Temporal upscaler: Dawn could not import the helper's fence");
    release_temporal();
    return false;
  }
  if (!t.depthCopy) {
    create_depth_copy();
  }
  QueryPerformanceCounter(&t.lastEval);
  t.configured = true;
  t.failed = false;
  return true;
}

#ifndef AURORA_PLAYER_BUILD
// MP6_UPSCALE_SHOW_MOTION=1 (diagnosis): present the motion vectors instead of
// the upscaled frame. Grey is still; red/green grow with motion to the
// left/up of the previous position (x, y of previous minus current).
wgpu::RenderPipeline g_motionViewPipeline;
webgpu::TextureWithSampler g_motionView;

const webgpu::TextureWithSampler* show_motion(const wgpu::CommandEncoder& encoder, const Viewport& viewport) {
  const uint32_t ow = std::max(1u, static_cast<uint32_t>(std::lround(viewport.width)));
  const uint32_t oh = std::max(1u, static_cast<uint32_t>(std::lround(viewport.height)));
  if (!g_motionView.texture || g_motionView.size.width != ow || g_motionView.size.height != oh) {
    g_motionView = webgpu::create_render_texture(ow, oh, false);
    g_motionViewPipeline = {};
  }
  if (!g_motionViewPipeline) {
    std::string code = R"(
@group(0) @binding(0) var m: texture_2d<f32>;
@vertex
fn vs_main(@builtin(vertex_index) i: u32) -> @builtin(position) vec4<f32> {
    let p = array<vec2<f32>, 3>(vec2(-1.0, 1.0), vec2(-1.0, -3.0), vec2(3.0, 1.0));
    return vec4<f32>(p[i], 0.0, 1.0);
}
@fragment
fn fs_main(@builtin(position) frag: vec4<f32>) -> @location(0) vec4<f32> {
    let size = vec2<f32>(textureDimensions(m));
    let texel = textureLoad(m, vec2<i32>(frag.xy * size / vec2<f32>(OUT_SIZE)), 0);
    let mv = texel.xy * size;
    // Blue: how much of the pixel a surface reported motion for (alpha).
    return vec4<f32>(clamp(vec3<f32>(0.5 + mv.x * 0.05, 0.5 + mv.y * 0.05, texel.w), vec3<f32>(0.0), vec3<f32>(1.0)), 1.0);
}
)";
    code.replace(code.find("OUT_SIZE"), 8, fmt::format("{}.0, {}.0", ow, oh));
    wgpu::ShaderSourceWGSL source{};
    source.code = code.c_str();
    const wgpu::ShaderModuleDescriptor moduleDesc{.nextInChain = &source, .label = "Motion view"};
    const auto module = webgpu::g_device.CreateShaderModule(&moduleDesc);
    const wgpu::ColorTargetState target{.format = g_motionView.format};
    const wgpu::FragmentState fragment{.module = module, .entryPoint = "fs_main", .targetCount = 1, .targets = &target};
    const wgpu::RenderPipelineDescriptor desc{
        .label = "Motion view",
        .vertex = {.module = module, .entryPoint = "vs_main"},
        .primitive = {.topology = wgpu::PrimitiveTopology::TriangleList},
        .multisample = {.count = 1, .mask = UINT32_MAX},
        .fragment = &fragment,
    };
    g_motionViewPipeline = webgpu::g_device.CreateRenderPipeline(&desc);
  }
  const wgpu::BindGroupEntry entry{.binding = 0, .textureView = g_motion.view};
  const wgpu::BindGroupDescriptor bgDesc{
      .layout = g_motionViewPipeline.GetBindGroupLayout(0), .entryCount = 1, .entries = &entry};
  const auto bindGroup = webgpu::g_device.CreateBindGroup(&bgDesc);
  const wgpu::RenderPassColorAttachment attachment{
      .view = g_motionView.view, .loadOp = wgpu::LoadOp::Clear, .storeOp = wgpu::StoreOp::Store};
  const wgpu::RenderPassDescriptor passDesc{
      .label = "Motion view",
      .colorAttachmentCount = 1,
      .colorAttachments = &attachment,
      .timestampWrites = gpu_pass_timestamps("Motion view"),
  };
  const auto pass = encoder.BeginRenderPass(&passDesc);
  pass.SetPipeline(g_motionViewPipeline);
  pass.SetBindGroup(0, bindGroup);
  aurora::gfx::draw(pass, 3);
  pass.End();
  return &g_motionView;
}
#endif

const webgpu::TextureWithSampler* run_temporal(wgpu::CommandEncoder& encoder, const FrameParams& params,
                                               const Viewport& viewport, AuroraUpscaler kind, int quality) {
#ifndef AURORA_PLAYER_BUILD
  static const bool showMotion = [] {
    const char* env = std::getenv("MP6_UPSCALE_SHOW_MOTION");
    return env != nullptr && env[0] == '1';
  }();
  if (showMotion && g_motion.texture) {
    return show_motion(encoder, viewport);
  }
#endif
  if (!helper_ready() || !webgpu::g_sharedHandleInterop) {
    return nullptr;
  }
  const auto& efb = webgpu::present_source();
  if (efb.texture.GetSampleCount() != 1 || !webgpu::g_depthBuffer.texture || !g_motion.texture) {
    return nullptr;
  }
  const uint32_t rw = efb.size.width;
  const uint32_t rh = efb.size.height;
  const uint32_t ow = std::max(1u, static_cast<uint32_t>(std::lround(viewport.width)));
  const uint32_t oh = std::max(1u, static_cast<uint32_t>(std::lround(viewport.height)));
  if (g_motion.size.width != rw || g_motion.size.height != rh) {
    return nullptr; // resized this frame; the next frame has a matching target
  }
  const bool fresh = !g_temporal.configured;
  if (!configure_temporal(backend_of(kind), quality, rw, rh, ow, oh, efb.format)) {
    return nullptr;
  }
  auto& t = g_temporal;
  begin_access(t.color, false);
  begin_access(t.depth, false);
  begin_access(t.motion, false);
  if (!t.color.inAccess || !t.depth.inAccess || !t.motion.inAccess) {
    release_temporal();
    t.failed = true;
    return nullptr;
  }
  const wgpu::Extent3D size{rw, rh, 1};
  {
    const wgpu::TexelCopyTextureInfo src{.texture = efb.texture};
    const wgpu::TexelCopyTextureInfo dst{.texture = t.color.image.texture};
    encoder.CopyTextureToTexture(&src, &dst, &size);
  }
  {
    const wgpu::TexelCopyTextureInfo src{.texture = g_motion.texture};
    const wgpu::TexelCopyTextureInfo dst{.texture = t.motion.image.texture};
    encoder.CopyTextureToTexture(&src, &dst, &size);
  }
  {
    const wgpu::TextureViewDescriptor depthViewDesc{.aspect = wgpu::TextureAspect::DepthOnly};
    const wgpu::BindGroupEntry entry{.binding = 0, .textureView = webgpu::g_depthBuffer.texture.CreateView(&depthViewDesc)};
    const wgpu::BindGroupDescriptor bgDesc{
        .layout = t.depthCopy.GetBindGroupLayout(0),
        .entryCount = 1,
        .entries = &entry,
    };
    const auto bindGroup = webgpu::g_device.CreateBindGroup(&bgDesc);
    const wgpu::RenderPassColorAttachment attachment{
        .view = t.depth.image.view,
        .loadOp = wgpu::LoadOp::Clear,
        .storeOp = wgpu::StoreOp::Store,
    };
    const wgpu::RenderPassDescriptor passDesc{
        .label = "Upscaler depth copy",
        .colorAttachmentCount = 1,
        .colorAttachments = &attachment,
        .timestampWrites = gpu_pass_timestamps("Upscaler depth copy"),
    };
    const auto pass = encoder.BeginRenderPass(&passDesc);
    pass.SetPipeline(t.depthCopy);
    pass.SetBindGroup(0, bindGroup);
    aurora::gfx::draw(pass, 3);
    pass.End();
  }
  {
    const wgpu::CommandBufferDescriptor cmdDesc{.label = "Frame before upscale"};
    const auto buffer = encoder.Finish(&cmdDesc);
    webgpu::g_queue.Submit(1, &buffer);
  }
  uint64_t waitValue = 0;
  void* waitFence = end_access(t.color, waitValue);
  if (void* f = end_access(t.depth, waitValue)) waitFence = f;
  if (void* f = end_access(t.motion, waitValue)) waitFence = f;

  LARGE_INTEGER now, freq;
  QueryPerformanceCounter(&now);
  QueryPerformanceFrequency(&freq);
  const float frameMs = static_cast<float>(static_cast<double>(now.QuadPart - t.lastEval.QuadPart) * 1000.0 /
                                           static_cast<double>(freq.QuadPart));
  t.lastEval = now;
  const mp6up_eval eval{
      .waitFence = g_helper.sharedQueue ? nullptr : waitFence,
      .waitValue = waitValue,
      .jitterX = params.jitterX,
      .jitterY = params.jitterY,
      .reset = (params.reset || fresh) ? 1 : 0,
      .frameTimeMs = frameMs,
  };
  const uint64_t value = g_helper.evaluate(&eval);
  static constexpr wgpu::CommandEncoderDescriptor EncoderDesc{.label = "Present encoder"};
  encoder = webgpu::g_device.CreateCommandEncoder(&EncoderDesc);
  if (value == 0) {
    return nullptr;
  }
  t.fenceValue = value;
  begin_access(t.output, true);
  return t.output.inAccess ? &t.output.image : nullptr;
}
#endif
} // namespace

void select(AuroraUpscaler kind, AuroraUpscaleQuality quality) noexcept {
  g_requested.store(static_cast<uint32_t>(kind) | static_cast<uint32_t>(quality) << 8, std::memory_order_relaxed);
}

uint32_t supported() noexcept {
  uint32_t mask = 1u << AURORA_UPSCALER_FSR1;
#ifdef MP6_UPSCALE_TEMPORAL
  mask |= g_temporalMask.load(std::memory_order_acquire);
#endif
  return mask;
}

const char* name(AuroraUpscaler kind) noexcept {
  if (kind == AURORA_UPSCALER_FSR1) {
    return "FSR 1";
  }
#ifdef MP6_UPSCALE_TEMPORAL
  if (is_temporal(kind) && (g_temporalMask.load(std::memory_order_acquire) & (1u << kind))) {
    std::lock_guard lock{g_namesMutex};
    return g_names[kind].c_str();
  }
#endif
  return "";
}

void request_reset() noexcept { g_resetRequested.store(true, std::memory_order_relaxed); }

void set_motion_wanted(bool wanted) noexcept { g_motionWanted.store(wanted, std::memory_order_relaxed); }

// begin_frame's g_frameMotion for a presented frame, from the selection
// rather than the applied state (a temporal upscaler applies after its probe).
bool motion_expected() noexcept {
  if (webgpu::g_graphicsConfig.msaaSamples != 1) {
    return false;
  }
  if (g_motionWanted.load(std::memory_order_relaxed)) {
    return true;
  }
#ifdef MP6_UPSCALE_TEMPORAL
  const auto kind = static_cast<AuroraUpscaler>(g_requested.load(std::memory_order_relaxed) & 0xFF);
  return is_temporal(kind) && webgpu::g_sharedHandleInterop;
#else
  return false;
#endif
}

void initialize() noexcept {
#ifdef MP6_UPSCALE_TEMPORAL
  uint32_t low = 0;
  int32_t high = 0;
  if (!webgpu::g_sharedHandleInterop || !webgpu::adapter_luid(low, high)) {
    g_probed.store(true, std::memory_order_release);
    return;
  }
  // NGX, XeSS and FSR each take tens of milliseconds to probe: keep it off
  // the startup path. The options appear in the menu once it finishes.
  g_probeThread = std::thread([low, high] {
    probe(low, high);
    g_probed.store(true, std::memory_order_release);
  });
#endif
}

void shutdown() noexcept {
  g_easuPipeline = {};
  g_easuUniform = {};
  g_easuSampler = {};
  g_fsr1Output = {};
  g_motion = {};
#ifdef MP6_UPSCALE_TEMPORAL
  if (g_probeThread.joinable()) {
    g_probeThread.join();
  }
  release_temporal();
  g_temporal = {};
  if (g_helper.dll != nullptr) {
    g_helper.shutdown();
    g_helper = {};
  }
  g_temporalMask.store(0, std::memory_order_release);
#endif
}

void apply_pending() noexcept {
  const uint32_t requested = g_requested.load(std::memory_order_relaxed);
  if (requested == g_applied) {
    return;
  }
  auto kind = static_cast<AuroraUpscaler>(requested & 0xFF);
  const auto quality = static_cast<AuroraUpscaleQuality>(requested >> 8 & 0xFF);
#ifdef MP6_UPSCALE_TEMPORAL
  // A temporal selection waits for the probe; the game keeps its current
  // mode for those few frames.
  if (is_temporal(kind) && !g_probed.load(std::memory_order_acquire)) {
    return;
  }
#endif
  if ((supported() & (1u << kind)) == 0) {
    if (kind != AURORA_UPSCALER_NONE) {
      Log.warn("Upscaler {} is not available here; rendering at full resolution", static_cast<int>(kind));
    }
    kind = AURORA_UPSCALER_NONE;
  }
  g_applied = requested;
  g_kind = kind;
  g_quality = quality;
  g_ratio = ratio_for(kind, quality);
  g_reset = true;
  g_jitterIndex = 0;
  const float scale = 1.f / g_ratio;
  if (kind != AURORA_UPSCALER_NONE || g_scaleOwned) {
    // Rebuilds the EFB at the new size (waits for the GPU once).
    const float before = webgpu::render_scale();
    webgpu::set_render_scale(scale);
    if (webgpu::render_scale() != before) {
      const auto size = window::get_window_size();
      webgpu::resize_swapchain(size.fb_width, size.fb_height, size.native_fb_width, size.native_fb_height);
    }
    g_scaleOwned = kind != AURORA_UPSCALER_NONE;
  }
  Log.info("Upscaler: {} quality {} (render scale {:.3f})", kind == AURORA_UPSCALER_NONE ? "off" : name(kind),
           static_cast<int>(quality), scale);
}

void begin_frame(bool hidden) noexcept {
  g_frameFsr1 = g_kind == AURORA_UPSCALER_FSR1 && !hidden;
  g_frameMotion = false;
  g_frameTemporal = false;
  g_jitter = {};
#ifdef MP6_UPSCALE_TEMPORAL
  // A hidden frame is never presented, so it neither upscales nor moves the
  // jitter sequence; its draws pair against the last presented frame's.
  g_frameTemporal = is_temporal(g_kind) && !hidden && webgpu::g_graphicsConfig.msaaSamples == 1 &&
                    webgpu::g_sharedHandleInterop;
#endif
  // The motion target is single-sample: MSAA frames have none.
  g_frameMotion = g_frameTemporal || (g_motionWanted.load(std::memory_order_relaxed) && !hidden &&
                                      webgpu::g_graphicsConfig.msaaSamples == 1);
  if (g_frameMotion) {
    const auto& efb = webgpu::g_frameBuffer;
    if (!g_motion.texture || g_motion.size.width != efb.size.width || g_motion.size.height != efb.size.height) {
      const wgpu::TextureDescriptor desc{
          .label = "Motion vectors",
          .usage = wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::CopySrc |
                   wgpu::TextureUsage::TextureBinding,
          .dimension = wgpu::TextureDimension::e2D,
          .size = {efb.size.width, efb.size.height, 1},
          .format = MotionFormat,
      };
      auto texture = webgpu::g_device.CreateTexture(&desc);
      g_motion = webgpu::TextureWithSampler{
          .texture = texture,
          .view = texture.CreateView(),
          .size = desc.size,
          .format = MotionFormat,
      };
      g_reset = true;
    }
  }
  if (g_frameTemporal) {
    // Halton(2, 3), long enough to cover every output pixel a render pixel
    // spans: 8 x the squared upscale ratio, as AMD and NVIDIA recommend.
    const uint32_t phases = std::max(8u, static_cast<uint32_t>(std::ceil(8.f * g_ratio * g_ratio)));
    g_jitterIndex = g_jitterIndex % phases + 1;
    g_jitter = {halton(g_jitterIndex, 2) - 0.5f, halton(g_jitterIndex, 3) - 0.5f};
  }
  if (g_resetRequested.exchange(false, std::memory_order_relaxed)) {
    g_reset = true;
  }
  // A hidden frame (Smooth mode's tick frame) records no motion and must not
  // disturb the pairing: the next presented replay pairs with the last
  // presented frame, not with an empty table.
  if (!hidden) {
    gx::motion::begin_frame(g_frameMotion);
    if (g_frameMotion && g_reset) {
      gx::motion::reset();
    }
  }
}

bool frame_motion() noexcept { return g_frameMotion; }

bool frame_temporal() noexcept { return g_frameTemporal; }

Vec2<float> frame_jitter() noexcept { return g_jitter; }

const wgpu::TextureView& motion_view() noexcept { return g_motion.view; }

const wgpu::Texture& motion_texture() noexcept { return g_motion.texture; }

FrameParams end_frame(bool scene) noexcept {
  FrameParams params{
      .temporal = g_frameTemporal,
      .motion = g_frameMotion,
      .fsr1 = g_frameFsr1,
      .reset = g_frameTemporal && g_reset,
      .jitterX = g_jitter.x,
      .jitterY = g_jitter.y,
  };
  // Motion without an upscaler consumes the reset too: left set, it would
  // drop last frame's pairing every frame and every vector would read zero.
  if (g_frameMotion) {
    g_reset = false;
  }
  // A frame with no scene is not upscaled: the upscaler is neither set up
  // (tens of milliseconds, once) nor run for the launcher menu, and its
  // history restarts with the next frame that has one.
  if (!scene) {
    g_reset = g_reset || params.temporal;
    params.temporal = params.fsr1 = params.reset = false;
  }
  return params;
}

const webgpu::TextureWithSampler* evaluate(wgpu::CommandEncoder& encoder, const FrameParams& params,
                                           const Viewport& viewport) noexcept {
  if (params.fsr1) {
    return run_easu(encoder, viewport);
  }
#ifdef MP6_UPSCALE_TEMPORAL
#ifndef AURORA_PLAYER_BUILD
  // MP6_UPSCALE_SHOW_MOTION=1 also shows the motion the port's motion blur reads.
  static const bool showMotion = [] {
    const char* env = std::getenv("MP6_UPSCALE_SHOW_MOTION");
    return env != nullptr && env[0] == '1';
  }();
  if (showMotion && params.motion && !params.temporal && g_motion.texture) {
    return show_motion(encoder, viewport);
  }
#endif
  if (params.temporal) {
    return run_temporal(encoder, params, viewport, g_kind, static_cast<int>(g_quality));
  }
#endif
  (void)encoder, (void)viewport;
  return nullptr;
}

void after_submit(const FrameParams& params) noexcept {
#ifdef MP6_UPSCALE_TEMPORAL
  if (params.temporal) {
    uint64_t ignored = 0;
    // Later Dawn work (the next frame's inputs) is ordered after this read
    // on Dawn's queue, so the helper's next wait covers it.
    end_access(g_temporal.output, ignored);
  }
#else
  (void)params;
#endif
}
} // namespace aurora::gfx::upscale
