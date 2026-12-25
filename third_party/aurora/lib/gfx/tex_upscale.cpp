#include "tex_upscale.hpp"
#include <aurora/draw_count.hpp>

#include "../gx/gx.hpp"
#include "../internal.hpp"
#include "../webgpu/gpu.hpp"
#include "../webgpu/gpu_prof.hpp"
#include "texture.hpp"
#include "texture_convert.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>

namespace aurora::gfx::tex_upscale {
static Module Log("aurora::gfx::tex_upscale");

using webgpu::g_device;

namespace {
std::atomic<u32> g_anisotropy{1};
std::atomic<u32> g_upscale2d{1};

// Largest side of an upscaled copy. A 512x512 backdrop at 4x is 2048x2048
// (16 MB); phones and browsers get half of that.
#if defined(__ANDROID__) || defined(__EMSCRIPTEN__)
constexpr u32 MaxUpscaledSide = 1024;
#else
constexpr u32 MaxUpscaledSide = 2048;
#endif

// xBR level 2 edge-directed scaling, after Hyllian's xBR algorithm (MIT
// licence; see res/licenses/xBR.txt). One fragment per output texel: it finds
// which part of its source texel E it covers (fp), and blends E toward a
// neighbour where the 5x5 neighbourhood shows an edge crossing that corner.
// The four corners are evaluated at once in vec4s, ordered bottom-right,
// top-right, top-left, bottom-left. Edges are found on a luma key that also
// weighs alpha, so sprite outlines against transparency count as edges.
constexpr std::string_view Shader = R"(
struct VertexOutput {
    @builtin(position) pos: vec4f,
    @location(0) uv: vec2f,
};

var<private> positions: array<vec2f, 3> = array(
    vec2f(-1.0, 1.0),
    vec2f(-1.0, -3.0),
    vec2f(3.0, 1.0),
);
var<private> uvs: array<vec2f, 3> = array(
    vec2f(0.0, 0.0),
    vec2f(0.0, 2.0),
    vec2f(2.0, 0.0),
);

@vertex fn vs_main(@builtin(vertex_index) vi: u32) -> VertexOutput {
    var out: VertexOutput;
    out.pos = vec4f(positions[vi], 0.0, 1.0);
    out.uv = uvs[vi];
    return out;
}

@group(0) @binding(0) var src: texture_2d<f32>;

override WRAP_S: u32 = 0u; // 0 clamp, 1 repeat, 2 mirror (GXTexWrapMode)
override WRAP_T: u32 = 0u;

const Ao = vec4f(1.0, -1.0, -1.0, 1.0);
const Bo = vec4f(1.0, 1.0, -1.0, -1.0);
const Co = vec4f(1.5, 0.5, -0.5, 0.5);
const Ax = vec4f(1.0, -1.0, -1.0, 1.0);
const Bx = vec4f(0.5, 2.0, -0.5, -2.0);
const Cx = vec4f(1.0, 1.0, -0.5, 0.0);
const Ay = vec4f(1.0, -1.0, -1.0, 1.0);
const By = vec4f(2.0, 0.5, -2.0, -0.5);
const Cy = vec4f(2.0, 0.0, -1.0, 0.5);
const Ci = vec4f(0.25);
const KeyWeights = vec4f(14.352, 28.176, 5.472, 20.0);
const EqThreshold = 15.0;

fn wrap(c: i32, n: i32, mode: u32) -> i32 {
    if (mode == 1u) {
        return ((c % n) + n) % n;
    }
    if (mode == 2u) {
        let p = 2 * n;
        let m = ((c % p) + p) % p;
        return select(m, p - 1 - m, m >= n);
    }
    return clamp(c, 0, n - 1);
}

fn texel(base: vec2i, size: vec2i, dx: i32, dy: i32) -> vec4f {
    let p = vec2i(wrap(base.x + dx, size.x, WRAP_S), wrap(base.y + dy, size.y, WRAP_T));
    return textureLoad(src, p, 0);
}

fn key(c: vec4f) -> f32 {
    return dot(c, KeyWeights);
}

fn keys(a: vec4f, b: vec4f, c: vec4f, d: vec4f) -> vec4f {
    return vec4f(key(a), key(b), key(c), key(d));
}

fn eq(a: vec4f, b: vec4f) -> vec4<bool> {
    return abs(a - b) < vec4f(EqThreshold);
}

fn wd(a: vec4f, b: vec4f, c: vec4f, d: vec4f, e: vec4f, f: vec4f, g: vec4f, h: vec4f) -> vec4f {
    return abs(a - b) + abs(a - c) + abs(d - e) + abs(d - f) + 4.0 * abs(g - h);
}

fn weight(on: vec4<bool>, v: vec4f) -> vec4f {
    return select(vec4f(0.0), v, on);
}

// Blend straight-alpha colours so a transparent texel's hidden RGB does not
// bleed into an opaque one, while art drawn with alpha ignored still blends.
fn blend(a: vec4f, b: vec4f, t: f32) -> vec4f {
    let wa = a.a * (1.0 - t);
    let wb = b.a * t;
    let rgb = select(mix(a.rgb, b.rgb, t), (a.rgb * wa + b.rgb * wb) / max(wa + wb, 1e-6), wa + wb > 1e-4);
    return vec4f(rgb, mix(a.a, b.a, t));
}

@fragment fn fs_main(in: VertexOutput) -> @location(0) vec4f {
    let size = vec2i(textureDimensions(src));
    let s = in.uv * vec2f(size);
    // One output texel in source texels: the width of the anti-aliased edge.
    let delta = vec4f(clamp(abs(dpdx(s.x)), 0.05, 0.5));
    let base = vec2i(floor(s));
    let fp = fract(s);

    let A1 = texel(base, size, -1, -2);
    let B1 = texel(base, size, 0, -2);
    let C1 = texel(base, size, 1, -2);
    let A0 = texel(base, size, -2, -1);
    let A = texel(base, size, -1, -1);
    let B = texel(base, size, 0, -1);
    let C = texel(base, size, 1, -1);
    let C4 = texel(base, size, 2, -1);
    let D0 = texel(base, size, -2, 0);
    let D = texel(base, size, -1, 0);
    let E = texel(base, size, 0, 0);
    let F = texel(base, size, 1, 0);
    let F4 = texel(base, size, 2, 0);
    let G0 = texel(base, size, -2, 1);
    let G = texel(base, size, -1, 1);
    let H = texel(base, size, 0, 1);
    let I = texel(base, size, 1, 1);
    let I4 = texel(base, size, 2, 1);
    let G5 = texel(base, size, -1, 2);
    let H5 = texel(base, size, 0, 2);
    let I5 = texel(base, size, 1, 2);

    let b = keys(B, D, H, F);
    let c = keys(C, A, G, I);
    let e = vec4f(key(E));
    let d = b.yzwx;
    let f = b.wxyz;
    let g = c.zwxy;
    let h = b.zwxy;
    let i = c.wxyz;
    let i4 = keys(I4, C1, A0, G5);
    let i5 = keys(I5, C4, A1, G0);
    let h5 = keys(H5, F4, B1, D0);
    let f4 = h5.yzwx;

    let fx = Ao * fp.y + Bo * fp.x;
    let fxLeft = Ax * fp.y + Bx * fp.x;
    let fxUp = Ay * fp.y + By * fp.x;

    let lv0 = (e != f) & (e != h);
    let lv1 = lv0 & ((!eq(f, b) & !eq(h, d)) | (eq(e, i) & !eq(f, i4) & !eq(h, i5)) | eq(e, g) | eq(e, c));
    let lv2Left = (e != g) & (d != g);
    let lv2Up = (e != c) & (b != c);

    let wdEdge = wd(e, c, g, i, h5, f4, h, f);
    let wdCross = wd(h, d, i5, f, i4, b, e, i);
    let edri = (wdEdge <= wdCross) & lv0;
    let edr = (wdEdge < wdCross) & lv1;
    let edrLeft = (2.0 * abs(f - g) <= abs(h - c)) & lv2Left & edr;
    let edrUp = (abs(f - g) >= 2.0 * abs(h - c)) & lv2Up & edr;

    let fx45i = weight(edri, saturate((fx + delta - Co - Ci) / (2.0 * delta)));
    let fx45 = weight(edr, saturate((fx + delta - Co) / (2.0 * delta)));
    let fx30 = weight(edrLeft, saturate((fxLeft + delta - Cx) / (2.0 * delta)));
    let fx60 = weight(edrUp, saturate((fxUp + delta - Cy) / (2.0 * delta)));

    let px = abs(e - f) <= abs(e - h);
    let amount = max(max(fx30, fx60), max(fx45, fx45i));

    var res1 = E;
    res1 = blend(res1, select(H, F, px.x), amount.x);
    res1 = blend(res1, select(B, D, px.z), amount.z);
    var res2 = E;
    res2 = blend(res2, select(F, B, px.y), amount.y);
    res2 = blend(res2, select(D, H, px.w), amount.w);

    let d1 = dot(abs(E - res1), vec4f(1.0));
    let d2 = dot(abs(E - res2), vec4f(1.0));
    return select(res1, res2, d2 >= d1);
}
)"sv;

wgpu::BindGroupLayout g_bindGroupLayout;
wgpu::PipelineLayout g_pipelineLayout;
wgpu::ShaderModule g_module;
std::array<wgpu::RenderPipeline, 9> g_pipelines;

u32 wrap_mode(GXTexWrapMode mode) noexcept {
  switch (mode) {
  case GX_REPEAT:
    return 1;
  case GX_MIRROR:
    return 2;
  default:
    return 0;
  }
}

const wgpu::RenderPipeline& pipeline_for(u8 wrapS, u8 wrapT) {
  auto& pipeline = g_pipelines[wrapS * 3 + wrapT];
  if (pipeline) {
    return pipeline;
  }
  const std::array constants{
      wgpu::ConstantEntry{.key = "WRAP_S", .value = static_cast<double>(wrapS)},
      wgpu::ConstantEntry{.key = "WRAP_T", .value = static_cast<double>(wrapT)},
  };
  constexpr std::array colorTargets{wgpu::ColorTargetState{
      .format = wgpu::TextureFormat::RGBA8Unorm,
  }};
  const wgpu::FragmentState fragmentState{
      .module = g_module,
      .entryPoint = "fs_main",
      .constantCount = constants.size(),
      .constants = constants.data(),
      .targetCount = colorTargets.size(),
      .targets = colorTargets.data(),
  };
  const wgpu::RenderPipelineDescriptor descriptor{
      .label = "xBR 2D Texture",
      .layout = g_pipelineLayout,
      .vertex =
          wgpu::VertexState{
              .module = g_module,
              .entryPoint = "vs_main",
          },
      .primitive =
          wgpu::PrimitiveState{
              .topology = wgpu::PrimitiveTopology::TriangleList,
          },
      .fragment = &fragmentState,
  };
  pipeline = g_device.CreateRenderPipeline(&descriptor);
  return pipeline;
}

bool is_intensity_format(u32 gxFormat) noexcept {
  return gxFormat == GX_TF_I4 || gxFormat == GX_TF_I8 || gxFormat == GX_TF_IA4 || gxFormat == GX_TF_IA8;
}
} // namespace

u32 anisotropy() noexcept { return g_anisotropy.load(std::memory_order_relaxed); }
u32 upscale_2d() noexcept { return g_upscale2d.load(std::memory_order_relaxed); }

void set(u32 anisotropy, u32 upscale2d) noexcept {
  anisotropy = std::clamp<u32>(std::bit_floor(std::max<u32>(anisotropy, 1)), 1, 16);
  upscale2d = std::clamp<u32>(upscale2d, 1, 4);
  const u32 oldAnisotropy = g_anisotropy.exchange(anisotropy, std::memory_order_relaxed);
  g_upscale2d.store(upscale2d, std::memory_order_relaxed);
  // Generated mip chains are made at conversion: converting again is what
  // adds them to (or drops them from) textures already in the cache.
  if ((oldAnisotropy > 1) != (anisotropy > 1)) {
    gx::clear_static_texture_cache();
  }
}

u32 auto_mip_levels(u32 gxFormat, u32 width, u32 height, u32 mips, bool tlut) noexcept {
  // Intensity textures are mostly lookup ramps and patterns (shading,
  // gradients) where a filtered-down level would change the look.
  if (anisotropy() <= 1 || tlut || mips != 1 || is_intensity_format(gxFormat) ||
      to_wgpu(gxFormat) != wgpu::TextureFormat::RGBA8Unorm || width < 16 || height < 16) {
    return 0;
  }
  return static_cast<u32>(std::bit_width(std::max(width, height)));
}

void initialize() {
  const std::array entries{
      wgpu::BindGroupLayoutEntry{
          .binding = 0,
          .visibility = wgpu::ShaderStage::Fragment,
          .texture =
              wgpu::TextureBindingLayout{
                  .sampleType = wgpu::TextureSampleType::Float,
                  .viewDimension = wgpu::TextureViewDimension::e2D,
              },
      },
  };
  const wgpu::BindGroupLayoutDescriptor layoutDescriptor{
      .label = "xBR 2D Texture Bind Group Layout",
      .entryCount = entries.size(),
      .entries = entries.data(),
  };
  g_bindGroupLayout = g_device.CreateBindGroupLayout(&layoutDescriptor);
  const wgpu::PipelineLayoutDescriptor pipelineLayoutDescriptor{
      .bindGroupLayoutCount = 1,
      .bindGroupLayouts = &g_bindGroupLayout,
  };
  g_pipelineLayout = g_device.CreatePipelineLayout(&pipelineLayoutDescriptor);
  wgpu::ShaderSourceWGSL source{};
  source.code = Shader.data();
  const wgpu::ShaderModuleDescriptor moduleDescriptor{
      .nextInChain = &source,
      .label = "xBR 2D Texture",
  };
  g_module = g_device.CreateShaderModule(&moduleDescriptor);
}

void shutdown() {
  g_pipelines = {};
  g_module = {};
  g_pipelineLayout = {};
  g_bindGroupLayout = {};
}

void run(const wgpu::CommandEncoder& cmd, const Request& req) {
  // Multiple frames can be recorded before the ordered worker sees the first.
  if (req.dst->upscaleEncoded.load(std::memory_order_relaxed)) {
    return;
  }
  const auto& pipeline = pipeline_for(req.wrapS, req.wrapT);
  const wgpu::BindGroupEntry entry{
      .binding = 0,
      .textureView = req.src->sampleTextureView,
  };
  const wgpu::BindGroupDescriptor bindGroupDescriptor{
      .layout = g_bindGroupLayout,
      .entryCount = 1,
      .entries = &entry,
  };
  const auto bindGroup = g_device.CreateBindGroup(&bindGroupDescriptor);
  const wgpu::RenderPassColorAttachment colorAttachment{
      .view = req.dst->attachmentTextureView,
      .loadOp = wgpu::LoadOp::Clear,
      .storeOp = wgpu::StoreOp::Store,
      .clearValue = {0.0, 0.0, 0.0, 0.0},
  };
  const wgpu::RenderPassDescriptor renderPassDescriptor{
      .label = "xBR 2D Texture Pass",
      .colorAttachmentCount = 1,
      .colorAttachments = &colorAttachment,
      .timestampWrites = webgpu::gpu_prof::pass_writes("xBR 2D texture"),
  };
  const auto pass = cmd.BeginRenderPass(&renderPassDescriptor);
  pass.SetPipeline(pipeline);
  pass.SetBindGroup(0, bindGroup);
  aurora::gfx::draw(pass, 3);
  pass.End();
  req.dst->upscaleEncoded.store(true, std::memory_order_relaxed);
}

WGPUTextureView view_for_2d(const TextureBind& tex) noexcept {
  const auto& ref = *tex.ref;
  const u32 scale = upscale_2d();
  // Point-sampled 2D textures are left alone: MP6 uses them for patterns
  // and masks laid texel-for-texel on screen (a 256x32 repeat in the message
  // window), where any smoothing shows as a grid of dots.
  if (scale <= 1 || !ref.staticImage || ref.isReplacement || tex.texObj.mag_filter() != GX_LINEAR ||
      ref.size.width > MaxUpscaledSide / 2 || ref.size.height > MaxUpscaledSide / 2) {
    return ref.sampleTextureView.Get();
  }
  u32 factor = scale;
  while (factor > 1 && std::max(ref.size.width, ref.size.height) * factor > MaxUpscaledSide) {
    --factor;
  }
  const u8 wrapS = static_cast<u8>(wrap_mode(tex.texObj.wrap_s()));
  const u8 wrapT = static_cast<u8>(wrap_mode(tex.texObj.wrap_t()));
  const u32 key = factor | wrapS << 8 | wrapT << 16;
  if (!ref.upscaled || ref.upscaledKey != key) {
    ref.upscaled = new_conv_texture(ref.size.width * factor, ref.size.height * factor, GX_TF_RGBA8, "xBR 2D Texture");
    ref.upscaledKey = key;
  } else if (ref.upscaled->upscaleEncoded.load(std::memory_order_relaxed) ||
             ref.upscaleQueuedFrame == current_frame()) {
    return ref.upscaled->sampleTextureView.Get();
  }
  // A cached view alone does not guarantee the original request ran. Retry
  // an unencoded request on its next frame of use, sharing the same target.
  ref.upscaleQueuedFrame = current_frame();
  queue_texture_upscale({
      .src = tex.ref,
      .dst = ref.upscaled,
      .wrapS = wrapS,
      .wrapT = wrapT,
  });
  return ref.upscaled->sampleTextureView.Get();
}

} // namespace aurora::gfx::tex_upscale
