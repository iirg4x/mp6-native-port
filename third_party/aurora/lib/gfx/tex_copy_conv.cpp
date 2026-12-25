#include "tex_copy_conv.hpp"
#include <aurora/draw_count.hpp>

#include "../internal.hpp"
#include "../gx/gx.hpp"
#include "../webgpu/gpu.hpp"
#include "../webgpu/gpu_prof.hpp"
#include <cstdlib>
#include "texture.hpp"
#include "../gx/gx_fmt.hpp"

#include <absl/container/flat_hash_map.h>

#include <algorithm>
#include <cmath>

#include "texture_convert.hpp"

using namespace std::string_literals;

namespace aurora::gfx::tex_copy_conv {
static Module Log("aurora::gfx::tex_copy_conv");

using webgpu::g_device;

static constexpr std::string_view ShaderPreamble = R"(
@group(0) @binding(0) var src_samp: sampler;
@group(0) @binding(1) var src: texture_2d<f32>;

struct UVTransform {
    offset: vec2f,
    scale: vec2f,
};
@group(0) @binding(2) var<uniform> uv_xf: UVTransform;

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
    out.uv = uvs[vi] * uv_xf.scale + uv_xf.offset;
    return out;
}

fn intensity(rgb: vec3f) -> f32 {
    // ITU-R BT.601 luma coefficients
    return dot(rgb, vec3f(0.257, 0.504, 0.098)) + 16.0 / 255.0;
}

fn quantize4(v: f32) -> f32 {
    return floor(v * 16.0) / 15.0;
}
)"sv;

static const std::string DepthShaderPreamble = R"(
@group(0) @binding(0) var src: texture_depth_2d;

struct UVTransform {
    offset: vec2f,
    scale: vec2f,
};
@group(0) @binding(1) var<uniform> uv_xf: UVTransform;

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
    out.uv = uvs[vi] * uv_xf.scale + uv_xf.offset;
    return out;
}
)"s + (gx::UseReversedZ ? R"(
fn gx_z24(uv: vec2f) -> u32 {
    let texSize = vec2i(textureDimensions(src));
    let coord = clamp(vec2i(floor(uv * vec2f(texSize))), vec2i(0), texSize - vec2i(1));
    let depth = textureLoad(src, coord, 0);
    return min(u32(clamp(1.0 - depth, 0.0, 1.0) * 16777215.0 + 0.5), 0x00ffffffu);
}
)"s
                        : R"(
fn gx_z24(uv: vec2f) -> u32 {
    let texSize = vec2i(textureDimensions(src));
    let coord = clamp(vec2i(floor(uv * vec2f(texSize))), vec2i(0), texSize - vec2i(1));
    let depth = textureLoad(src, coord, 0);
    return min(u32(clamp(depth, 0.0, 1.0) * 16777215.0 + 0.5), 0x00ffffffu);
}
)"s);

// Passthrough blit (for scaling)
static constexpr std::string_view FragPassthrough = R"(
@fragment fn fs_main(in: VertexOutput) -> @location(0) vec4f {
    return textureSample(src, src_samp, in.uv);
}
)"sv;

// GX_TF_I4: 4-bit intensity -> R8Unorm (quantized)
static constexpr std::string_view FragI4 = R"(
@fragment fn fs_main(in: VertexOutput) -> @location(0) vec4f {
    let rgb = textureSample(src, src_samp, in.uv).rgb;
    let i = quantize4(intensity(rgb));
    return vec4f(i, i, i, i);
}
)"sv;

// GX_TF_I8: 8-bit intensity -> R8Unorm
static constexpr std::string_view FragI8 = R"(
@fragment fn fs_main(in: VertexOutput) -> @location(0) vec4f {
    let rgb = textureSample(src, src_samp, in.uv).rgb;
    let i = intensity(rgb);
    return vec4f(i, i, i, i);
}
)"sv;

// GX_TF_IA4: 4-bit intensity + 4-bit alpha -> RG8Unorm
static constexpr std::string_view FragIA4 = R"(
@fragment fn fs_main(in: VertexOutput) -> @location(0) vec4f {
    let c = textureSample(src, src_samp, in.uv);
    let i = quantize4(intensity(c.rgb));
    let a = quantize4(c.a);
    return vec4f(i, i, i, a);
}
)"sv;

// GX_TF_IA8: 8-bit intensity + 8-bit alpha -> RG8Unorm
static constexpr std::string_view FragIA8 = R"(
@fragment fn fs_main(in: VertexOutput) -> @location(0) vec4f {
    let c = textureSample(src, src_samp, in.uv);
    let i = intensity(c.rgb);
    return vec4f(i, i, i, c.a);
}
)"sv;

// GX_TF_RGB565: Blit alpha to 1.0
static constexpr std::string_view FragRGB565 = R"(
@fragment fn fs_main(in: VertexOutput) -> @location(0) vec4f {
    let c = textureSample(src, src_samp, in.uv);
    return vec4f(c.rgb, 1.0);
}
)"sv;

// GX_CTF_R4: 4-bit red -> R8Unorm
static constexpr std::string_view FragR4 = R"(
@fragment fn fs_main(in: VertexOutput) -> @location(0) vec4f {
    let r = quantize4(textureSample(src, src_samp, in.uv).r);
    return vec4f(r, r, r, r);
}
)"sv;

// GX_CTF_RA4: 4-bit red + 4-bit alpha -> RG8Unorm
static constexpr std::string_view FragRA4 = R"(
@fragment fn fs_main(in: VertexOutput) -> @location(0) vec4f {
    let c = textureSample(src, src_samp, in.uv);
    let r = quantize4(c.r);
    return vec4f(r, r, r, quantize4(c.a));
}
)"sv;

// GX_CTF_RA8: 8-bit red + 8-bit alpha -> RG8Unorm
static constexpr std::string_view FragRA8 = R"(
@fragment fn fs_main(in: VertexOutput) -> @location(0) vec4f {
    let c = textureSample(src, src_samp, in.uv);
    return vec4f(c.r, c.r, c.r, c.a);
}
)"sv;

// GX_CTF_A8: 8-bit alpha -> R8Unorm
static constexpr std::string_view FragA8 = R"(
@fragment fn fs_main(in: VertexOutput) -> @location(0) vec4f {
    let a = textureSample(src, src_samp, in.uv).a;
    return vec4f(a, a, a, a);
}
)"sv;

// GX_CTF_R8: 8-bit red -> R8Unorm
static constexpr std::string_view FragR8 = R"(
@fragment fn fs_main(in: VertexOutput) -> @location(0) vec4f {
    let r = textureSample(src, src_samp, in.uv).r;
    return vec4f(r, r, r, r);
}
)"sv;

// GX_CTF_G8: 8-bit green -> R8Unorm
static constexpr std::string_view FragG8 = R"(
@fragment fn fs_main(in: VertexOutput) -> @location(0) vec4f {
    let g = textureSample(src, src_samp, in.uv).g;
    return vec4f(g, g, g, g);
}
)"sv;

// GX_CTF_B8: 8-bit blue -> R8Unorm
static constexpr std::string_view FragB8 = R"(
@fragment fn fs_main(in: VertexOutput) -> @location(0) vec4f {
    let b = textureSample(src, src_samp, in.uv).b;
    return vec4f(b, b, b, b);
}
)"sv;

// GX_CTF_RG8: 8-bit red + 8-bit green -> RG8Unorm
static constexpr std::string_view FragRG8 = R"(
@fragment fn fs_main(in: VertexOutput) -> @location(0) vec4f {
    let c = textureSample(src, src_samp, in.uv);
    return vec4f(c.r, c.r, c.r, c.g);
}
)"sv;

// GX_CTF_GB8: 8-bit green + 8-bit blue -> RG8Unorm
static constexpr std::string_view FragGB8 = R"(
@fragment fn fs_main(in: VertexOutput) -> @location(0) vec4f {
    let c = textureSample(src, src_samp, in.uv);
    return vec4f(c.g, c.g, c.g, c.b);
}
)"sv;

// GX_TF_Z16: Upper 16-bits depth -> IA8
static constexpr std::string_view FragZ16 = R"(
@fragment fn fs_main(in: VertexOutput) -> @location(0) vec4f {
    let z16 = gx_z24(in.uv) >> 8u;
    let i = f32((z16 >> 8u) & 0xFFu) / 255.0;
    let a = f32(z16 & 0xFFu) / 255.0;
    return vec4f(i, i, i, a);
}
)"sv;

// Depth -> R32Float (no scaling)
static constexpr std::string_view DepthSnapshotShader = R"(
@group(0) @binding(0) var src: texture_depth_2d;

var<private> positions: array<vec2f, 3> = array(
    vec2f(-1.0, 1.0),
    vec2f(-1.0, -3.0),
    vec2f(3.0, 1.0),
);

@vertex fn vs_main(@builtin(vertex_index) vi: u32) -> @builtin(position) vec4f {
    return vec4f(positions[vi], 0.0, 1.0);
}

@fragment fn fs_main(@builtin(position) pos: vec4f) -> @location(0) vec4f {
    let depth = textureLoad(src, vec2i(pos.xy), 0);
    return vec4f(depth, 0.0, 0.0, 1.0);
}
)"sv;

static constexpr std::string_view DepthSnapshotShaderMS = R"(
@group(0) @binding(0) var src: texture_depth_multisampled_2d;

var<private> positions: array<vec2f, 3> = array(
    vec2f(-1.0, 1.0),
    vec2f(-1.0, -3.0),
    vec2f(3.0, 1.0),
);

@vertex fn vs_main(@builtin(vertex_index) vi: u32) -> @builtin(position) vec4f {
    return vec4f(positions[vi], 0.0, 1.0);
}

@fragment fn fs_main(@builtin(position) pos: vec4f) -> @location(0) vec4f {
    let depth = textureLoad(src, vec2i(pos.xy), 0);
    return vec4f(depth, 0.0, 0.0, 1.0);
}
)"sv;

struct ConvPipeline {
  GXTexFmt fmt;
  std::string_view fragShader;
  wgpu::TextureFormat outputFormat;
  const char* label;
};

static constexpr std::array ConvPipelines{
    ConvPipeline{GX_TF_I4, FragI4, wgpu::TextureFormat::RGBA8Unorm, "TexCopyConv I4"},
    ConvPipeline{GX_TF_I8, FragI8, wgpu::TextureFormat::RGBA8Unorm, "TexCopyConv I8"},
    ConvPipeline{GX_TF_IA4, FragIA4, wgpu::TextureFormat::RGBA8Unorm, "TexCopyConv IA4"},
    ConvPipeline{GX_TF_IA8, FragIA8, wgpu::TextureFormat::RGBA8Unorm, "TexCopyConv IA8"},
    ConvPipeline{GX_TF_RGB565, FragRGB565, wgpu::TextureFormat::RGBA8Unorm, "TexCopyConv RGB565"},
    ConvPipeline{GX_CTF_R4, FragR4, wgpu::TextureFormat::RGBA8Unorm, "TexCopyConv R4"},
    ConvPipeline{GX_CTF_RA4, FragRA4, wgpu::TextureFormat::RGBA8Unorm, "TexCopyConv RA4"},
    ConvPipeline{GX_CTF_RA8, FragRA8, wgpu::TextureFormat::RGBA8Unorm, "TexCopyConv RA8"},
    ConvPipeline{GX_CTF_A8, FragA8, wgpu::TextureFormat::RGBA8Unorm, "TexCopyConv A8"},
    ConvPipeline{GX_CTF_R8, FragR8, wgpu::TextureFormat::RGBA8Unorm, "TexCopyConv R8"},
    ConvPipeline{GX_CTF_G8, FragG8, wgpu::TextureFormat::RGBA8Unorm, "TexCopyConv G8"},
    ConvPipeline{GX_CTF_B8, FragB8, wgpu::TextureFormat::RGBA8Unorm, "TexCopyConv B8"},
    ConvPipeline{GX_CTF_RG8, FragRG8, wgpu::TextureFormat::RGBA8Unorm, "TexCopyConv RG8"},
    ConvPipeline{GX_CTF_GB8, FragGB8, wgpu::TextureFormat::RGBA8Unorm, "TexCopyConv GB8"},
};

static constexpr std::array DepthConvPipelines{
    ConvPipeline{GX_TF_Z16, FragZ16, wgpu::TextureFormat::RGBA8Unorm, "TexCopyConv Z16"},
};

static wgpu::BindGroupLayout g_bindGroupLayout;
static wgpu::BindGroupLayout g_depthBindGroupLayout;
static wgpu::Sampler g_nearestSampler;
static wgpu::Sampler g_linearSampler;
static absl::flat_hash_map<GXTexFmt, wgpu::RenderPipeline> g_pipelines;
// [MP6] The same conversions into R8 copies (single_value_copy_r8).
static absl::flat_hash_map<GXTexFmt, wgpu::RenderPipeline> g_pipelinesR8;
static wgpu::RenderPipeline g_blitPipeline;
static wgpu::BindGroupLayout g_depthSnapshotBindGroupLayout;
static wgpu::BindGroupLayout g_depthSnapshotBindGroupLayoutMS;
static wgpu::RenderPipeline g_depthSnapshotPipeline;
static wgpu::RenderPipeline g_depthSnapshotPipelineMS;
static wgpu::BindGroupLayout g_mipBindGroupLayout;
static absl::flat_hash_map<wgpu::TextureFormat, wgpu::RenderPipeline> g_mipPipelines;

// [MP6] Soft copy edges (soften() below).
struct SoftenKey {
  wgpu::TextureFormat format;
  uint32_t quarterTexels;
  bool vertical;
  bool operator==(const SoftenKey&) const = default;
  template <typename H>
  friend H AbslHashValue(H h, const SoftenKey& k) {
    return H::combine(std::move(h), k.format, k.quarterTexels, k.vertical);
  }
};
struct SoftenScratchKey {
  wgpu::TextureFormat format;
  uint32_t width;
  uint32_t height;
  bool operator==(const SoftenScratchKey&) const = default;
  template <typename H>
  friend H AbslHashValue(H h, const SoftenScratchKey& k) {
    return H::combine(std::move(h), k.format, k.width, k.height);
  }
};
struct SoftenScratch {
  wgpu::Texture texture;
  wgpu::TextureView view;
};
static absl::flat_hash_map<SoftenKey, wgpu::RenderPipeline> g_softenPipelines;
static absl::flat_hash_map<SoftenScratchKey, SoftenScratch> g_softenScratch;

// Mip downsample blit: fullscreen triangle, linear sample of the previous
// level, no uniforms (identity UV). Self-contained so it needs no per-frame
// uniform range, unlike the resolve shaders above.
static constexpr std::string_view MipGenShader = R"(
@group(0) @binding(0) var src_samp: sampler;
@group(0) @binding(1) var src: texture_2d<f32>;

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

@fragment fn fs_main(in: VertexOutput) -> @location(0) vec4f {
    return textureSample(src, src_samp, in.uv);
}
)"sv;

static const wgpu::RenderPipeline& get_mip_pipeline(wgpu::TextureFormat format) {
  if (const auto it = g_mipPipelines.find(format); it != g_mipPipelines.end()) {
    return it->second;
  }
  if (!g_mipBindGroupLayout) {
    static constexpr std::array mipBindGroupLayoutEntries{
        wgpu::BindGroupLayoutEntry{
            .binding = 0,
            .visibility = wgpu::ShaderStage::Fragment,
            .sampler =
                wgpu::SamplerBindingLayout{
                    .type = wgpu::SamplerBindingType::Filtering,
                },
        },
        wgpu::BindGroupLayoutEntry{
            .binding = 1,
            .visibility = wgpu::ShaderStage::Fragment,
            .texture =
                wgpu::TextureBindingLayout{
                    .sampleType = wgpu::TextureSampleType::Float,
                    .viewDimension = wgpu::TextureViewDimension::e2D,
                },
        },
    };
    static constexpr wgpu::BindGroupLayoutDescriptor mipBindGroupLayoutDescriptor{
        .label = "TexCopyConv MipGen Bind Group Layout",
        .entryCount = mipBindGroupLayoutEntries.size(),
        .entries = mipBindGroupLayoutEntries.data(),
    };
    g_mipBindGroupLayout = g_device.CreateBindGroupLayout(&mipBindGroupLayoutDescriptor);
  }

  const wgpu::ShaderSourceWGSL wgslSource{wgpu::ShaderSourceWGSL::Init{
      .code = MipGenShader.data(),
  }};
  const wgpu::ShaderModuleDescriptor moduleDescriptor{
      .nextInChain = &wgslSource,
      .label = "TexCopyConv MipGen",
  };
  const auto module = g_device.CreateShaderModule(&moduleDescriptor);

  const std::array colorTargets{wgpu::ColorTargetState{
      .format = format,
  }};
  const wgpu::FragmentState fragmentState{
      .module = module,
      .entryPoint = "fs_main",
      .targetCount = colorTargets.size(),
      .targets = colorTargets.data(),
  };
  const wgpu::PipelineLayoutDescriptor layoutDescriptor{
      .bindGroupLayoutCount = 1,
      .bindGroupLayouts = &g_mipBindGroupLayout,
  };
  const auto pipelineLayout = g_device.CreatePipelineLayout(&layoutDescriptor);
  const wgpu::RenderPipelineDescriptor pipelineDescriptor{
      .label = "TexCopyConv MipGen",
      .layout = pipelineLayout,
      .vertex =
          wgpu::VertexState{
              .module = module,
              .entryPoint = "vs_main",
          },
      .primitive =
          wgpu::PrimitiveState{
              .topology = wgpu::PrimitiveTopology::TriangleList,
          },
      .fragment = &fragmentState,
  };
  auto [insertIt, _] = g_mipPipelines.emplace(format, g_device.CreateRenderPipeline(&pipelineDescriptor));
  return insertIt->second;
}

static wgpu::BindGroupLayout create_depth_snapshot_layout(bool multisampled, const char* label) {
  const std::array entries{
      wgpu::BindGroupLayoutEntry{
          .binding = 0,
          .visibility = wgpu::ShaderStage::Fragment,
          .texture =
              wgpu::TextureBindingLayout{
                  .sampleType = wgpu::TextureSampleType::Depth,
                  .viewDimension = wgpu::TextureViewDimension::e2D,
                  .multisampled = multisampled,
              },
      },
  };
  const wgpu::BindGroupLayoutDescriptor descriptor{
      .label = label,
      .entryCount = entries.size(),
      .entries = entries.data(),
  };
  return g_device.CreateBindGroupLayout(&descriptor);
}

static wgpu::RenderPipeline create_depth_snapshot_pipeline(const std::string_view shaderSource,
                                                           const wgpu::BindGroupLayout& bindGroupLayout,
                                                           const char* label) {
  const std::string source{shaderSource};
  const wgpu::ShaderSourceWGSL wgslSource{wgpu::ShaderSourceWGSL::Init{
      .code = source.c_str(),
  }};
  const wgpu::ShaderModuleDescriptor moduleDescriptor{
      .nextInChain = &wgslSource,
      .label = label,
  };
  const auto module = g_device.CreateShaderModule(&moduleDescriptor);

  const std::array colorTargets{wgpu::ColorTargetState{
      .format = wgpu::TextureFormat::R32Float,
  }};
  const wgpu::FragmentState fragmentState{
      .module = module,
      .entryPoint = "fs_main",
      .targetCount = colorTargets.size(),
      .targets = colorTargets.data(),
  };
  const wgpu::PipelineLayoutDescriptor layoutDescriptor{
      .bindGroupLayoutCount = 1,
      .bindGroupLayouts = &bindGroupLayout,
  };
  const auto pipelineLayout = g_device.CreatePipelineLayout(&layoutDescriptor);
  const wgpu::RenderPipelineDescriptor pipelineDescriptor{
      .label = label,
      .layout = pipelineLayout,
      .vertex =
          wgpu::VertexState{
              .module = module,
              .entryPoint = "vs_main",
          },
      .primitive =
          wgpu::PrimitiveState{
              .topology = wgpu::PrimitiveTopology::TriangleList,
          },
      .fragment = &fragmentState,
  };
  return g_device.CreateRenderPipeline(&pipelineDescriptor);
}

static wgpu::RenderPipeline create_pipeline(const ConvPipeline& conv, const std::string_view shaderPreamble,
                                            const wgpu::BindGroupLayout& bindGroupLayout) {
  std::string shaderSource;
  shaderSource.reserve(shaderPreamble.size() + conv.fragShader.size());
  shaderSource += shaderPreamble;
  shaderSource += conv.fragShader;

  const wgpu::ShaderSourceWGSL wgslSource{wgpu::ShaderSourceWGSL::Init{
      .code = shaderSource.c_str(),
  }};
  const wgpu::ShaderModuleDescriptor moduleDescriptor{
      .nextInChain = &wgslSource,
      .label = conv.label,
  };
  const auto module = g_device.CreateShaderModule(&moduleDescriptor);

  const std::array colorTargets{wgpu::ColorTargetState{
      .format = conv.outputFormat,
  }};
  const wgpu::FragmentState fragmentState{
      .module = module,
      .entryPoint = "fs_main",
      .targetCount = colorTargets.size(),
      .targets = colorTargets.data(),
  };

  const wgpu::PipelineLayoutDescriptor layoutDescriptor{
      .bindGroupLayoutCount = 1,
      .bindGroupLayouts = &bindGroupLayout,
  };
  const auto pipelineLayout = g_device.CreatePipelineLayout(&layoutDescriptor);

  const wgpu::RenderPipelineDescriptor pipelineDescriptor{
      .label = conv.label,
      .layout = pipelineLayout,
      .vertex =
          wgpu::VertexState{
              .module = module,
              .entryPoint = "vs_main",
          },
      .primitive =
          wgpu::PrimitiveState{
              .topology = wgpu::PrimitiveTopology::TriangleList,
          },
      .fragment = &fragmentState,
  };
  return g_device.CreateRenderPipeline(&pipelineDescriptor);
}

bool needs_conversion(const GXTexFmt fmt) { return g_pipelines.contains(fmt); }

void initialize() {
  static constexpr std::array bindGroupLayoutEntries{
      wgpu::BindGroupLayoutEntry{
          .binding = 0,
          .visibility = wgpu::ShaderStage::Fragment,
          .sampler =
              wgpu::SamplerBindingLayout{
                  .type = wgpu::SamplerBindingType::Filtering,
              },
      },
      wgpu::BindGroupLayoutEntry{
          .binding = 1,
          .visibility = wgpu::ShaderStage::Fragment,
          .texture =
              wgpu::TextureBindingLayout{
                  .sampleType = wgpu::TextureSampleType::Float,
                  .viewDimension = wgpu::TextureViewDimension::e2D,
              },
      },
      wgpu::BindGroupLayoutEntry{
          .binding = 2,
          .visibility = wgpu::ShaderStage::Vertex,
          .buffer =
              wgpu::BufferBindingLayout{
                  .type = wgpu::BufferBindingType::Uniform,
              },
      },
  };
  static constexpr wgpu::BindGroupLayoutDescriptor bindGroupLayoutDescriptor{
      .label = "TexCopyConv Bind Group Layout",
      .entryCount = bindGroupLayoutEntries.size(),
      .entries = bindGroupLayoutEntries.data(),
  };
  g_bindGroupLayout = g_device.CreateBindGroupLayout(&bindGroupLayoutDescriptor);

  static constexpr std::array depthBindGroupLayoutEntries{
      wgpu::BindGroupLayoutEntry{
          .binding = 0,
          .visibility = wgpu::ShaderStage::Fragment,
          .texture =
              wgpu::TextureBindingLayout{
                  .sampleType = wgpu::TextureSampleType::Depth,
                  .viewDimension = wgpu::TextureViewDimension::e2D,
              },
      },
      wgpu::BindGroupLayoutEntry{
          .binding = 1,
          .visibility = wgpu::ShaderStage::Vertex,
          .buffer =
              wgpu::BufferBindingLayout{
                  .type = wgpu::BufferBindingType::Uniform,
              },
      },
  };
  static constexpr wgpu::BindGroupLayoutDescriptor depthBindGroupLayoutDescriptor{
      .label = "TexCopyConv Depth Bind Group Layout",
      .entryCount = depthBindGroupLayoutEntries.size(),
      .entries = depthBindGroupLayoutEntries.data(),
  };
  g_depthBindGroupLayout = g_device.CreateBindGroupLayout(&depthBindGroupLayoutDescriptor);

  g_blitPipeline = create_pipeline(
      {GX_TF_RGBA8, FragPassthrough, webgpu::g_graphicsConfig.surfaceConfiguration.format, "TexCopyConv Blit"},
      ShaderPreamble, g_bindGroupLayout);
  for (const auto& conv : ConvPipelines) {
    g_pipelines[conv.fmt] = create_pipeline(conv, ShaderPreamble, g_bindGroupLayout);
    if (conv.outputFormat != to_wgpu(conv.fmt)) {
      Log.fatal("Output format mismatch for {}", conv.fmt);
    }
    if (single_value_copy_r8(conv.fmt)) {
      ConvPipeline r8 = conv;
      r8.outputFormat = wgpu::TextureFormat::R8Unorm;
      g_pipelinesR8[conv.fmt] = create_pipeline(r8, ShaderPreamble, g_bindGroupLayout);
    }
  }
  // Skip depth copies in compatibility mode
  if (webgpu::g_hasCoreFeatures) {
    for (const auto& conv : DepthConvPipelines) {
      g_pipelines[conv.fmt] = create_pipeline(conv, DepthShaderPreamble, g_depthBindGroupLayout);
      if (conv.outputFormat != to_wgpu(conv.fmt)) {
        Log.fatal("Output format mismatch for {}", conv.fmt);
      }
    }
    g_depthSnapshotBindGroupLayout = create_depth_snapshot_layout(false, "Depth Snapshot Bind Group Layout");
    g_depthSnapshotBindGroupLayoutMS = create_depth_snapshot_layout(true, "Depth Snapshot MS Bind Group Layout");
    g_depthSnapshotPipeline =
        create_depth_snapshot_pipeline(DepthSnapshotShader, g_depthSnapshotBindGroupLayout, "Depth Snapshot");
    g_depthSnapshotPipelineMS =
        create_depth_snapshot_pipeline(DepthSnapshotShaderMS, g_depthSnapshotBindGroupLayoutMS, "Depth Snapshot MS");
  }

  static constexpr wgpu::SamplerDescriptor nearestSamplerDescriptor{
      .label = "TexCopyConv Nearest Sampler",
      .magFilter = wgpu::FilterMode::Nearest,
      .minFilter = wgpu::FilterMode::Nearest,
  };
  g_nearestSampler = g_device.CreateSampler(&nearestSamplerDescriptor);

  static constexpr wgpu::SamplerDescriptor linearSamplerDescriptor{
      .label = "TexCopyConv Linear Sampler",
      .magFilter = wgpu::FilterMode::Linear,
      .minFilter = wgpu::FilterMode::Linear,
  };
  g_linearSampler = g_device.CreateSampler(&linearSamplerDescriptor);
}

void shutdown() {
  g_pipelines.clear();
  g_pipelinesR8.clear();
  g_blitPipeline = {};
  g_bindGroupLayout = {};
  g_depthBindGroupLayout = {};
  g_nearestSampler = {};
  g_linearSampler = {};
  g_depthSnapshotBindGroupLayout = {};
  g_depthSnapshotBindGroupLayoutMS = {};
  g_depthSnapshotPipeline = {};
  g_depthSnapshotPipelineMS = {};
  g_mipBindGroupLayout = {};
  g_mipPipelines.clear();
  g_softenPipelines.clear();
  g_softenScratch.clear();
}

static void execute(const wgpu::CommandEncoder& cmd, const ConvRequest& req, const wgpu::RenderPipeline& pipeline,
                    ClipRect area = {}) {
  if (!pipeline) {
    return;
  }
  wgpu::BindGroup bindGroup;
  if (gx::is_depth_format(req.fmt)) {
    // Skip depth copies in compatibility mode
    if (!webgpu::g_hasCoreFeatures) {
      return;
    }
    const std::array bindGroupEntries{
        wgpu::BindGroupEntry{
            .binding = 0,
            .textureView = req.srcView,
        },
        wgpu::BindGroupEntry{
            .binding = 1,
            .buffer = g_uniformBuffer,
            .offset = req.uniformRange.offset,
            .size = req.uniformRange.size,
        },
    };
    const wgpu::BindGroupDescriptor bindGroupDescriptor{
        .layout = g_depthBindGroupLayout,
        .entryCount = bindGroupEntries.size(),
        .entries = bindGroupEntries.data(),
    };
    bindGroup = cached_bind_group(bindGroupDescriptor);
  } else {
    const auto& sampler = req.sampleFilter == SampleFilter::Linear ? g_linearSampler : g_nearestSampler;
    const std::array bindGroupEntries{
        wgpu::BindGroupEntry{
            .binding = 0,
            .sampler = sampler,
        },
        wgpu::BindGroupEntry{
            .binding = 1,
            .textureView = req.srcView,
        },
        wgpu::BindGroupEntry{
            .binding = 2,
            .buffer = g_uniformBuffer,
            .offset = req.uniformRange.offset,
            .size = req.uniformRange.size,
        },
    };
    const wgpu::BindGroupDescriptor bindGroupDescriptor{
        .layout = g_bindGroupLayout,
        .entryCount = bindGroupEntries.size(),
        .entries = bindGroupEntries.data(),
    };
    bindGroup = cached_bind_group(bindGroupDescriptor);
  }

  const std::array colorAttachments{
      wgpu::RenderPassColorAttachment{
          .view = req.dst->attachmentTextureView,
          .loadOp = wgpu::LoadOp::Clear,
          .storeOp = wgpu::StoreOp::Store,
          .clearValue = {0.0, 0.0, 0.0, 0.0},
      },
  };
  const wgpu::RenderPassDescriptor renderPassDescriptor{
      .label = "TexCopyConv Pass",
      .colorAttachmentCount = colorAttachments.size(),
      .colorAttachments = colorAttachments.data(),
      .timestampWrites = webgpu::gpu_prof::pass_writes("EFB copy convert"),
  };
  const auto pass = cmd.BeginRenderPass(&renderPassDescriptor);
  pass.SetPipeline(pipeline);
  pass.SetBindGroup(0, bindGroup);
  if (area.width) pass.SetScissorRect(area.x, area.y, area.width, area.height);
  aurora::gfx::draw(pass, 3);
  pass.End();
}

void run(const wgpu::CommandEncoder& cmd, const ConvRequest& req, ClipRect area) {
  const auto& pipelines =
      req.dst && req.dst->format == wgpu::TextureFormat::R8Unorm ? g_pipelinesR8 : g_pipelines;
  const auto it = pipelines.find(req.fmt);
  if (it == pipelines.end()) {
    Log.fatal("No copy conversion pipeline for format {}", static_cast<int>(req.fmt));
  }
  execute(cmd, req, it->second, area);
}

void blit(const wgpu::CommandEncoder& cmd, const ConvRequest& req) { execute(cmd, req, g_blitPipeline); }

static void ensure_mip_views(const TextureRef& ref);

void generate_mips(const wgpu::CommandEncoder& cmd, const TextureRef& ref, ClipRect area) {
  if (ref.mipCount <= 1) {
    return;
  }
  const auto& pipeline = get_mip_pipeline(ref.format);
  if (!pipeline) {
    return;
  }
  const webgpu::gpu_prof::Zone zone{cmd, "EFB copy mipgen"};
  if (ref.generatedMipViews.empty()) {
    ensure_mip_views(ref);
  }
  for (uint32_t mip = 1; mip < ref.mipCount; ++mip) {
    if (area.width) {
      // Include a bilinear footprint on both sides and allow for the
      // half-texel shift when the previous level has an odd extent.
      const int x = std::max(0, area.x / 2 - 2), y = std::max(0, area.y / 2 - 2);
      const int r = std::min(int(ref.size.width >> mip), (area.x + area.width + 1) / 2 + 2);
      const int b = std::min(int(ref.size.height >> mip), (area.y + area.height + 1) / 2 + 2);
      area = {x, y, r - x, b - y};
    }
    const auto& srcView = ref.generatedMipViews[mip - 1];
    const auto& dstView = ref.generatedMipViews[mip];

    const std::array bindGroupEntries{
        wgpu::BindGroupEntry{
            .binding = 0,
            .sampler = g_linearSampler,
        },
        wgpu::BindGroupEntry{
            .binding = 1,
            .textureView = srcView,
        },
    };
    const wgpu::BindGroupDescriptor bindGroupDescriptor{
        .layout = g_mipBindGroupLayout,
        .entryCount = bindGroupEntries.size(),
        .entries = bindGroupEntries.data(),
    };
    const auto bindGroup = cached_bind_group(bindGroupDescriptor);

    const std::array colorAttachments{
        wgpu::RenderPassColorAttachment{
            .view = dstView,
            .loadOp = wgpu::LoadOp::Clear,
            .storeOp = wgpu::StoreOp::Store,
            .clearValue = {0.0, 0.0, 0.0, 0.0},
        },
    };
    const wgpu::RenderPassDescriptor renderPassDescriptor{
        .label = "TexCopyConv MipGen Pass",
        .colorAttachmentCount = colorAttachments.size(),
        .colorAttachments = colorAttachments.data(),
        .timestampWrites = webgpu::gpu_prof::pass_writes("EFB copy mipgen"),
    };
    const auto pass = cmd.BeginRenderPass(&renderPassDescriptor);
    pass.SetPipeline(pipeline);
    pass.SetBindGroup(0, bindGroup);
    if (area.width) pass.SetScissorRect(area.x, area.y, area.width, area.height);
    aurora::gfx::draw(pass, 3);
    pass.End();
  }
}

// [MP6] Soft copy edges (GXSetTexCopyFilter): a separable 9-tap Gaussian over
// level 0 of a resolved copy, before its mip chain is rebuilt. The tap spacing
// is baked into each pipeline (in texels, quantized to 1/4), so the shader
// needs no uniforms; level 0 -> scratch (horizontal) -> level 0 (vertical).

static std::string soften_shader_source(float stepTexels, bool vertical) {
  return fmt::format(R"(
@group(0) @binding(0) var src_samp: sampler;
@group(0) @binding(1) var src: texture_2d<f32>;

struct VertexOutput {{
    @builtin(position) pos: vec4f,
    @location(0) uv: vec2f,
}};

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

@vertex fn vs_main(@builtin(vertex_index) vi: u32) -> VertexOutput {{
    var out: VertexOutput;
    out.pos = vec4f(positions[vi], 0.0, 1.0);
    out.uv = uvs[vi];
    return out;
}}

// Sigma of two taps: the outer taps still carry ~1/8 weight.
const WEIGHTS = array<f32, 5>(0.2042, 0.1802, 0.1238, 0.0663, 0.0276);

@fragment fn fs_main(in: VertexOutput) -> @location(0) vec4f {{
    let step = vec2f({0}, {1}) / vec2f(textureDimensions(src, 0));
    var sum = textureSampleLevel(src, src_samp, in.uv, 0.0) * WEIGHTS[0];
    for (var i = 1; i < 5; i++) {{
        let offset = step * f32(i);
        sum += (textureSampleLevel(src, src_samp, in.uv + offset, 0.0) +
                textureSampleLevel(src, src_samp, in.uv - offset, 0.0)) * WEIGHTS[i];
    }}
    return sum;
}}
)",
                     vertical ? 0.0f : stepTexels, vertical ? stepTexels : 0.0f);
}

static const wgpu::RenderPipeline& get_soften_pipeline(wgpu::TextureFormat format, uint32_t quarterTexels,
                                                       bool vertical) {
  const SoftenKey key{format, quarterTexels, vertical};
  if (const auto it = g_softenPipelines.find(key); it != g_softenPipelines.end()) {
    return it->second;
  }
  // Shares the mip downsample's layout (sampler + texture); make sure it exists.
  (void)get_mip_pipeline(format);
  const auto source = soften_shader_source(static_cast<float>(quarterTexels) / 4.0f, vertical);
  const wgpu::ShaderSourceWGSL wgslSource{wgpu::ShaderSourceWGSL::Init{
      .code = source.c_str(),
  }};
  const wgpu::ShaderModuleDescriptor moduleDescriptor{
      .nextInChain = &wgslSource,
      .label = "TexCopyConv Soften",
  };
  const auto module = g_device.CreateShaderModule(&moduleDescriptor);
  const std::array colorTargets{wgpu::ColorTargetState{
      .format = format,
  }};
  const wgpu::FragmentState fragmentState{
      .module = module,
      .entryPoint = "fs_main",
      .targetCount = colorTargets.size(),
      .targets = colorTargets.data(),
  };
  const wgpu::PipelineLayoutDescriptor layoutDescriptor{
      .bindGroupLayoutCount = 1,
      .bindGroupLayouts = &g_mipBindGroupLayout,
  };
  const auto pipelineLayout = g_device.CreatePipelineLayout(&layoutDescriptor);
  const wgpu::RenderPipelineDescriptor pipelineDescriptor{
      .label = "TexCopyConv Soften",
      .layout = pipelineLayout,
      .vertex =
          wgpu::VertexState{
              .module = module,
              .entryPoint = "vs_main",
          },
      .primitive =
          wgpu::PrimitiveState{
              .topology = wgpu::PrimitiveTopology::TriangleList,
          },
      .fragment = &fragmentState,
  };
  auto [insertIt, _] = g_softenPipelines.emplace(key, g_device.CreateRenderPipeline(&pipelineDescriptor));
  return insertIt->second;
}

// [MP6] The same blur for a copy whose four channels hold one value (I4, I8,
// R4, R8, G8, B8, A8: a shadow map is an R8 copy), at a one-texel tap step
// (soften radius 4, the 4x soft-shadow map): each pass reads the one channel
// with textureGather (two neighbouring texels a fetch, 5 fetches instead of
// 9) and the horizontal pass writes an R8 scratch, so the two passes move
// about 37% fewer bytes (a 1920x1920 map: 59 -> 37 MB a tick; on an S22+ the
// passes are bound by memory bandwidth, 0.92 ms a frame in m611). Same taps,
// same weights, same sums in the same order, and the scratch rounds to 8 bits
// exactly as the RGBA8 scratch did, so the result is the same.
// MP6_SOFTEN_GATHER=0 uses the 9-tap passes.
static std::string soften_gather_shader_source(bool vertical) {
  static constexpr std::string_view Horizontal = R"(    // Row pair y, y+1 (w and z are row y): columns x-4..x+5.
    let a = quad(p + vec2f(-4.0, 0.0), inv);
    let b = quad(p + vec2f(-2.0, 0.0), inv);
    let c = quad(p, inv);
    let d = quad(p + vec2f(2.0, 0.0), inv);
    let e = quad(p + vec2f(4.0, 0.0), inv);
    s[0] = a.w; s[1] = a.z; s[2] = b.w; s[3] = b.z; s[4] = c.w;
    s[5] = c.z; s[6] = d.w; s[7] = d.z; s[8] = e.w;)";
  static constexpr std::string_view Vertical = R"(    // Column pair x, x+1 (w and x are column x): rows y-4..y+5.
    let a = quad(p + vec2f(0.0, -4.0), inv);
    let b = quad(p + vec2f(0.0, -2.0), inv);
    let c = quad(p, inv);
    let d = quad(p + vec2f(0.0, 2.0), inv);
    let e = quad(p + vec2f(0.0, 4.0), inv);
    s[0] = a.w; s[1] = a.x; s[2] = b.w; s[3] = b.x; s[4] = c.w;
    s[5] = c.x; s[6] = d.w; s[7] = d.x; s[8] = e.w;)";
  return fmt::format(R"(
@group(0) @binding(0) var src_samp: sampler;
@group(0) @binding(1) var src: texture_2d<f32>;

var<private> positions: array<vec2f, 3> = array(
    vec2f(-1.0, 1.0),
    vec2f(-1.0, -3.0),
    vec2f(3.0, 1.0),
);

@vertex fn vs_main(@builtin(vertex_index) vi: u32) -> @builtin(position) vec4f {{
    return vec4f(positions[vi], 0.0, 1.0);
}}

const WEIGHTS = array<f32, 5>(0.2042, 0.1802, 0.1238, 0.0663, 0.0276);

// The 2x2 texels whose top-left one is t: w = t, z = t + (1, 0), x = t + (0, 1).
fn quad(t: vec2f, inv: vec2f) -> vec4f {{
    return textureGather(0, src, src_samp, (t + vec2f(1.0, 1.0)) * inv);
}}

@fragment fn fs_main(@builtin(position) frag: vec4f) -> @location(0) vec4f {{
    let inv = 1.0 / vec2f(textureDimensions(src, 0));
    let p = floor(frag.xy);
    var s: array<f32, 9>; // s[4 + i]: the texel i steps along the axis
{0}
    var sum = s[4] * WEIGHTS[0];
    for (var i = 1; i < 5; i++) {{
        sum += (s[4 + i] + s[4 - i]) * WEIGHTS[i];
    }}
    return vec4f(sum, sum, sum, sum);
}}
)",
                     vertical ? Vertical : Horizontal);
}

static const wgpu::RenderPipeline& get_soften_gather_pipeline(wgpu::TextureFormat target, bool vertical) {
  // Keyed like the 9-tap pipelines; quarterTexels 0 marks the gather form.
  const SoftenKey key{target, 0, vertical};
  if (const auto it = g_softenPipelines.find(key); it != g_softenPipelines.end()) {
    return it->second;
  }
  (void)get_mip_pipeline(wgpu::TextureFormat::RGBA8Unorm);
  const auto source = soften_gather_shader_source(vertical);
  const wgpu::ShaderSourceWGSL wgslSource{wgpu::ShaderSourceWGSL::Init{
      .code = source.c_str(),
  }};
  const wgpu::ShaderModuleDescriptor moduleDescriptor{
      .nextInChain = &wgslSource,
      .label = "TexCopyConv Soften Gather",
  };
  const auto module = g_device.CreateShaderModule(&moduleDescriptor);
  const std::array colorTargets{wgpu::ColorTargetState{
      .format = target,
  }};
  const wgpu::FragmentState fragmentState{
      .module = module,
      .entryPoint = "fs_main",
      .targetCount = colorTargets.size(),
      .targets = colorTargets.data(),
  };
  const wgpu::PipelineLayoutDescriptor layoutDescriptor{
      .bindGroupLayoutCount = 1,
      .bindGroupLayouts = &g_mipBindGroupLayout,
  };
  const auto pipelineLayout = g_device.CreatePipelineLayout(&layoutDescriptor);
  const wgpu::RenderPipelineDescriptor pipelineDescriptor{
      .label = "TexCopyConv Soften Gather",
      .layout = pipelineLayout,
      .vertex =
          wgpu::VertexState{
              .module = module,
              .entryPoint = "vs_main",
          },
      .primitive =
          wgpu::PrimitiveState{
              .topology = wgpu::PrimitiveTopology::TriangleList,
          },
      .fragment = &fragmentState,
  };
  auto [insertIt, _] = g_softenPipelines.emplace(key, g_device.CreateRenderPipeline(&pipelineDescriptor));
  return insertIt->second;
}

static bool single_value_copy(GXTexFmt fmt) {
  switch (fmt) {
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

static bool soften_gather_enabled() {
  static const bool enabled = [] {
    const char* env = std::getenv("MP6_SOFTEN_GATHER");
    return env == nullptr || env[0] != '0';
  }();
  return enabled;
}

static void ensure_mip_views(const TextureRef& ref) {
  if (!ref.generatedMipViews.empty()) {
    return;
  }
  ref.generatedMipViews.reserve(ref.mipCount);
  for (uint32_t mip = 0; mip < ref.mipCount; ++mip) {
    const wgpu::TextureViewDescriptor viewDesc{
        .label = "MipGen level view", .format = ref.format,
        .dimension = wgpu::TextureViewDimension::e2D,
        .baseMipLevel = mip, .mipLevelCount = 1,
    };
    ref.generatedMipViews.push_back(ref.texture.CreateView(&viewDesc));
  }
}

static void soften_pass(const wgpu::CommandEncoder& cmd, const wgpu::RenderPipeline& pipeline,
                        const wgpu::TextureView& srcView, const wgpu::TextureView& dstView, ClipRect area) {
  const std::array bindGroupEntries{
      wgpu::BindGroupEntry{
          .binding = 0,
          .sampler = g_linearSampler,
      },
      wgpu::BindGroupEntry{
          .binding = 1,
          .textureView = srcView,
      },
  };
  const wgpu::BindGroupDescriptor bindGroupDescriptor{
      .layout = g_mipBindGroupLayout,
      .entryCount = bindGroupEntries.size(),
      .entries = bindGroupEntries.data(),
  };
  const auto bindGroup = cached_bind_group(bindGroupDescriptor);
  const std::array colorAttachments{
      wgpu::RenderPassColorAttachment{
          .view = dstView,
          .loadOp = wgpu::LoadOp::Clear,
          .storeOp = wgpu::StoreOp::Store,
          .clearValue = {0.0, 0.0, 0.0, 0.0},
      },
  };
  const wgpu::RenderPassDescriptor renderPassDescriptor{
      .label = "TexCopyConv Soften Pass",
      .colorAttachmentCount = colorAttachments.size(),
      .colorAttachments = colorAttachments.data(),
      .timestampWrites = webgpu::gpu_prof::pass_writes("EFB copy soften"),
  };
  const auto pass = cmd.BeginRenderPass(&renderPassDescriptor);
  pass.SetPipeline(pipeline);
  pass.SetBindGroup(0, bindGroup);
  if (area.width) pass.SetScissorRect(area.x, area.y, area.width, area.height);
  aurora::gfx::draw(pass, 3);
  pass.End();
}

void soften(const wgpu::CommandEncoder& cmd, const TextureRef& ref, float radiusTexels, GXTexFmt copyFormat,
            ClipRect area) {
  // Taps reach +-4 steps, i.e. +-2 sigma: radius r spreads over ~r texels.
  const auto quarterTexels = static_cast<uint32_t>(std::lround(std::clamp(radiusTexels, 0.0f, 64.0f)));
  if (quarterTexels == 0 || ref.size.width < 2 || ref.size.height < 2) {
    return;
  }
  if (quarterTexels == 4 &&
      (ref.format == wgpu::TextureFormat::RGBA8Unorm || ref.format == wgpu::TextureFormat::R8Unorm) &&
      single_value_copy(copyFormat) &&
      soften_gather_enabled()) {
    const auto& horizontal = get_soften_gather_pipeline(wgpu::TextureFormat::R8Unorm, false);
    const auto& vertical = get_soften_gather_pipeline(ref.format, true);
    if (horizontal && vertical) {
      const SoftenScratchKey scratchKey{wgpu::TextureFormat::R8Unorm, ref.size.width, ref.size.height};
      auto it = g_softenScratch.find(scratchKey);
      if (it == g_softenScratch.end()) {
        if (g_softenScratch.size() >= 2) {
          g_softenScratch.clear();
        }
        const wgpu::TextureDescriptor desc{
            .label = "TexCopyConv Soften Scratch R8",
            .usage = wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::RenderAttachment,
            .size = {ref.size.width, ref.size.height, 1},
            .format = wgpu::TextureFormat::R8Unorm,
        };
        SoftenScratch scratch;
        scratch.texture = g_device.CreateTexture(&desc);
        scratch.view = scratch.texture.CreateView();
        it = g_softenScratch.emplace(scratchKey, std::move(scratch)).first;
      }
      ensure_mip_views(ref);
      soften_pass(cmd, horizontal, ref.generatedMipViews[0], it->second.view, area);
      soften_pass(cmd, vertical, it->second.view, ref.generatedMipViews[0], area);
      return;
    }
  }
  const auto& horizontal = get_soften_pipeline(ref.format, quarterTexels, false);
  const auto& vertical = get_soften_pipeline(ref.format, quarterTexels, true);
  if (!horizontal || !vertical) {
    return;
  }
  const SoftenScratchKey scratchKey{ref.format, ref.size.width, ref.size.height};
  auto it = g_softenScratch.find(scratchKey);
  if (it == g_softenScratch.end()) {
    // Shadow maps change size with the quality setting; keep only a couple.
    if (g_softenScratch.size() >= 2) {
      g_softenScratch.clear();
    }
    const wgpu::TextureDescriptor desc{
        .label = "TexCopyConv Soften Scratch",
        .usage = wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::RenderAttachment,
        .size = {ref.size.width, ref.size.height, 1},
        .format = ref.format,
    };
    SoftenScratch scratch;
    scratch.texture = g_device.CreateTexture(&desc);
    scratch.view = scratch.texture.CreateView();
    it = g_softenScratch.emplace(scratchKey, std::move(scratch)).first;
  }
  ensure_mip_views(ref);
#ifndef AURORA_PLAYER_BUILD
  if (std::getenv("MP6_STAGING_STATS") != nullptr) {
    static uint32_t loggedWidth = 0, loggedHeight = 0;
    if (loggedWidth != ref.size.width || loggedHeight != ref.size.height) {
      loggedWidth = ref.size.width;
      loggedHeight = ref.size.height;
      Log.info("[MP6-STAGING] soften {}x{} mips {} radius {}", ref.size.width, ref.size.height, ref.mipCount,
               radiusTexels);
    }
  }
#endif
  const webgpu::gpu_prof::Zone zone{cmd, "EFB copy soften"};
  soften_pass(cmd, horizontal, ref.generatedMipViews[0], it->second.view, area);
  soften_pass(cmd, vertical, it->second.view, ref.generatedMipViews[0], area);
}

bool snapshot_depth_supported() noexcept { return static_cast<bool>(g_depthSnapshotPipeline); }

void snapshot_depth(const wgpu::CommandEncoder& cmd, const wgpu::TextureView& srcDepth, uint32_t msaaSamples,
                    const wgpu::TextureView& dst, const ClipRect& region) {
  const bool multisampled = msaaSamples > 1;
  const auto& pipeline = multisampled ? g_depthSnapshotPipelineMS : g_depthSnapshotPipeline;
  if (!pipeline) {
    return;
  }
  const std::array bindGroupEntries{
      wgpu::BindGroupEntry{
          .binding = 0,
          .textureView = srcDepth,
      },
  };
  const wgpu::BindGroupDescriptor bindGroupDescriptor{
      .layout = multisampled ? g_depthSnapshotBindGroupLayoutMS : g_depthSnapshotBindGroupLayout,
      .entryCount = bindGroupEntries.size(),
      .entries = bindGroupEntries.data(),
  };
  const auto bindGroup = cached_bind_group(bindGroupDescriptor);

  const std::array colorAttachments{
      wgpu::RenderPassColorAttachment{
          .view = dst,
          .loadOp = region.width ? wgpu::LoadOp::Load : wgpu::LoadOp::Clear,
          .storeOp = wgpu::StoreOp::Store,
          .clearValue = {0.0, 0.0, 0.0, 0.0},
      },
  };
  const wgpu::RenderPassDescriptor renderPassDescriptor{
      .label = "Depth Snapshot Pass",
      .colorAttachmentCount = colorAttachments.size(),
      .colorAttachments = colorAttachments.data(),
      .timestampWrites = webgpu::gpu_prof::pass_writes("Depth snapshot"),
  };
  const auto pass = cmd.BeginRenderPass(&renderPassDescriptor);
  pass.SetPipeline(pipeline);
  pass.SetBindGroup(0, bindGroup);
  if (region.width) {
    pass.SetScissorRect(uint32_t(region.x), uint32_t(region.y), uint32_t(region.width), uint32_t(region.height));
  }
  aurora::gfx::draw(pass, 3);
  pass.End();
}

} // namespace aurora::gfx::tex_copy_conv
