#include "clear.hpp"
#include <aurora/draw_count.hpp>

#include "../webgpu/gpu.hpp"
#include "upscale.hpp"
#include "tracy/Tracy.hpp"

namespace {
wgpu::ColorWriteMask clear_write_mask(bool clearColor, bool clearAlpha) {
  auto writeMask = wgpu::ColorWriteMask::None;
  if (clearColor) {
    writeMask |= wgpu::ColorWriteMask::Red | wgpu::ColorWriteMask::Green | wgpu::ColorWriteMask::Blue;
  }
  if (clearAlpha) {
    writeMask |= wgpu::ColorWriteMask::Alpha;
  }
  return writeMask;
}
} // namespace

namespace aurora::gfx::clear {

using webgpu::g_device;
using webgpu::g_graphicsConfig;

wgpu::RenderPipeline create_pipeline(const PipelineConfig& config) {
  ZoneScoped;
  wgpu::ShaderSourceWGSL sourceDescriptor{};
  sourceDescriptor.code = R"""(
struct VertexOutput {
    @builtin(position) pos: vec4<f32>,
};

var<private> pos: array<vec2<f32>, 3> = array<vec2<f32>, 3>(
    vec2(-1.0, 1.0),
    vec2(-1.0, -3.0),
    vec2(3.0, 1.0),
);

@vertex
fn vs_main(@builtin(vertex_index) vtxIdx: u32) -> VertexOutput {
    var out: VertexOutput;
    out.pos = vec4<f32>(pos[vtxIdx], 0.0, 1.0);
    return out;
}

@fragment
fn fs_main() -> @location(0) vec4<f32> {
    return vec4<f32>(1.0);
}

struct MotionOutput {
    @location(0) color: vec4<f32>,
    @location(1) motion: vec4<f32>,
};

@fragment
fn fs_motion() -> MotionOutput {
    return MotionOutput(vec4<f32>(1.0), vec4<f32>(0.0));
}

struct MaterialOutput {
    @location(0) color: vec4<f32>,
    @location(1) material: vec4<f32>,
};

@fragment
fn fs_material() -> MaterialOutput {
    return MaterialOutput(vec4<f32>(1.0), vec4<f32>(0.0));
}

struct MotionMaterialOutput {
    @location(0) color: vec4<f32>,
    @location(1) motion: vec4<f32>,
    @location(2) material: vec4<f32>,
};

@fragment
fn fs_motion_material() -> MotionMaterialOutput {
    return MotionMaterialOutput(vec4<f32>(1.0), vec4<f32>(0.0), vec4<f32>(0.0));
}
)""";
  const wgpu::ShaderModuleDescriptor moduleDescriptor{
      .nextInChain = &sourceDescriptor,
      .label = "EFB Clear Module",
  };
  auto module = g_device.CreateShaderModule(&moduleDescriptor);
  constexpr wgpu::PipelineLayoutDescriptor layoutDescriptor{
      .bindGroupLayoutCount = 0,
      .bindGroupLayouts = nullptr,
  };
  auto pipelineLayout = g_device.CreatePipelineLayout(&layoutDescriptor);
  constexpr wgpu::BlendState blendState{
      .color =
          wgpu::BlendComponent{
              .operation = wgpu::BlendOperation::Add,
              .srcFactor = wgpu::BlendFactor::Constant,
              .dstFactor = wgpu::BlendFactor::Zero,
          },
      .alpha =
          wgpu::BlendComponent{
              .operation = wgpu::BlendOperation::Add,
              .srcFactor = wgpu::BlendFactor::Constant,
              .dstFactor = wgpu::BlendFactor::Zero,
          },
  };
  // [MP6] In a motion-vector EFB pass a color clear also zeroes the motion.
  std::array<wgpu::ColorTargetState, 3> colorTargets{
      wgpu::ColorTargetState{
          .format = g_graphicsConfig.surfaceConfiguration.format,
          .blend = &blendState,
          .writeMask = clear_write_mask(config.clearColor, config.clearAlpha),
      },
  };
  uint32_t targetCount = 1;
  if (config.motionVectors) {
    colorTargets[targetCount++] = wgpu::ColorTargetState{
        .format = upscale::MotionFormat,
        .writeMask = config.clearColor ? wgpu::ColorWriteMask::All : wgpu::ColorWriteMask::None,
    };
  }
  if (config.materialTarget) {
    colorTargets[targetCount++] =
        wgpu::ColorTargetState{.format = MaterialFormat, .writeMask = wgpu::ColorWriteMask::None};
  }
  const wgpu::FragmentState fragmentState{
      .module = module,
      .entryPoint = config.motionVectors ? (config.materialTarget ? "fs_motion_material" : "fs_motion")
                                         : (config.materialTarget ? "fs_material" : "fs_main"),
      .targetCount = targetCount,
      .targets = colorTargets.data(),
  };
  const wgpu::DepthStencilState depthStencil{
      .format = g_graphicsConfig.depthFormat,
      .depthWriteEnabled = config.clearDepth && !config.depthCheck,
      .depthCompare = config.depthCheck ? wgpu::CompareFunction::NotEqual : wgpu::CompareFunction::Always,
  };
  const auto label = fmt::format("EFB Clear Pipeline (color {}, alpha {}, depth {}{})", config.clearColor,
                                 config.clearAlpha, config.clearDepth, config.depthCheck ? ", depth check" : "");
  const wgpu::RenderPipelineDescriptor pipelineDescriptor{
      .label = label.c_str(),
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
      .depthStencil = &depthStencil,
      .multisample =
          wgpu::MultisampleState{
              .count = config.msaaSamples,
          },
      .fragment = &fragmentState,
  };
  return webgpu::create_render_pipeline(pipelineDescriptor);
}

void render(const DrawData& data, const wgpu::RenderPassEncoder& pass, const wgpu::Extent3D& targetSize) {
  if (!bind_pipeline(data.pipeline, pass)) {
    return;
  }

  pass.SetBlendConstant(&data.color);
  pass.SetViewport(0.f, 0.f, static_cast<float>(targetSize.width), static_cast<float>(targetSize.height), data.depth,
                   data.depth);
  pass.SetScissorRect(0, 0, targetSize.width, targetSize.height);
  aurora::gfx::draw(pass, 3);
}
} // namespace aurora::gfx::clear
