#include "mp6_build.h"
#include "mp6_frame_thread.h"
#include "mp6_raytracing.h"
#include <aurora/draw_count.hpp>

#ifdef _WIN32
#include <aurora/aurora.h>
#include <aurora/raytracing.hpp>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>
#include "mp6_enhancements.h"
#include "mp6_fi_model.h"
#include "mp6_rt_shadow_requirement.hpp"
#include "mp6_raytracing_render.hpp"
#include "mp6_raytracing_shader.hpp"
#include "mp6_rt_scene.h"
#include "mp6_rt_shared_scene.hpp"
#include "mp6_shadow_quality.h"
#endif

#include "mp6_host_section.h"

#ifdef _WIN32
extern "C" int omcurovl; /* game/objmain.c: the scene now loaded */

namespace mp6::rt {
namespace {
namespace gfx = aurora::gfx;
namespace native = gfx::raytracing;

struct DepthParams {
    float viewport[4], sampleOffset[2], clearDepth;
    uint32_t flags;
};
static_assert(sizeof(DepthParams) == 32);

enum : uint32_t {
    FilterSoftShadows = 1, PreserveAdditiveLight = 2, Msaa4 = 4, WhiteHighlights = 8,
    PadGlow = 16, ImpactFlash = 32, CharacterLayer = 64, CharacterLayerOverMarker = 128
};

struct CompositeParams {
    float viewport[4], projection[4], depthRange[3];
    uint32_t flags;
    float inverseDepth[4];
    AuroraGxFog fog;
    std::array<float, 4> shadowTint;
    int32_t rect[4]; // first and one-past-last pixel of the camera
};
static_assert(sizeof(CompositeParams) == 128);

enum : uint32_t {
    MaskInherited = 1, MaskDecal = 2, MaskFoliage = 4, MaskAuthored = 8, MaskRaisedSpace = 16,
    MaskConvex = 32, MaskCharacterLayer = 64
};
enum class Debug { None, Focus, Receivers };
enum class Composite { Ambient, Lighting, LightingAmbient, Focus, Coverage };
using Snapshot = std::unique_ptr<const Mp6RtSceneSnapshot, decltype(&mp6_rt_scene_release)>;
using PixelRect = std::array<uint32_t, 4>;

struct Job {
    std::atomic<bool> available{true};
    uint64_t frame = 0;
    Snapshot scene{nullptr, mp6_rt_scene_release};
    Mp6AoView view{};
    SceneMasks masks;
    AmbientResultRef ambientResult;
    bool shadows = false;
    int stockShadowRequired = 0;
    bool compositeRecorded = false;
    bool visible = false;
    bool softShadows = false;
    bool ambient = false;
    bool authoredShadows = false;
    bool preserveSampleColors = false;
    bool separateLighting = false;

    DepthParams depth{};
    PixelRect rect{};
    wgpu::Buffer depthUniform, compositeUniform;
    wgpu::TextureView visibility, preparedDepth, lighting, sampleCoverage;

    // The native job. It is described when the previous camera of the frame
    // has been dispatched, so the helper can record it ahead of its turn.
    enum class Described { No, Yes, Nothing };
    Described described = Described::No;
    native::RayDesc desc{};
    std::array<native::ShadowLight, MP6_RT_MAX_LIGHTS> lights{};

    uint32_t sequence = 0; // order of the frame's cameras
    // The scene this camera shares with the frame's others, if they show one
    // world (mp6_rt_shared_scene.hpp). The description then points into it.
    std::shared_ptr<shared::Scene> sharedScene;
    bool preparedAhead = false; // the helper started on the description as it is
    // Per-triangle arrays the description points into. They keep their
    // capacity between frames.
    std::vector<native::MaskedTriangle> translucentCasterTriangles;
    std::vector<uint8_t> geometryGroups;
    // Batched: the camera's depth task queued the native job (render worker).
    bool queued = false;
    bool unobserved = false;
    // Batched: an earlier camera of the batch already wrote the depth target.
    bool keepDepth = false;
    // Batched: no batch task will ever own this job (game thread, before the
    // frame's tasks run).
    bool orphan = false;
};

// The cameras lit by one flush. Handed to the render worker with its task.
struct Batch {
    std::atomic<bool> available{true};
    std::array<Job *, 6> jobs{};
    size_t count = 0;
};

struct DepthPipeline {
    wgpu::BindGroupLayout layout;
    wgpu::RenderPipeline pipeline;
};

struct CompositePipeline {
    wgpu::TextureFormat color, depth, motion, material;
    uint32_t samples;
    Composite kind;
    wgpu::RenderPipeline pipeline;
};

std::array<Job, 64> g_jobs;
std::array<Batch, 32> g_batches;
// Game thread: cameras whose jobs are queued and not yet flushed.
std::vector<Job *> g_pending;
gfx::EncoderTaskId g_depthTask = gfx::InvalidEncoderTask;
gfx::EncoderTaskId g_batchTask = gfx::InvalidEncoderTask;
uint64_t g_frame = 0;
uint32_t g_sequence = 0;
bool g_lightingActive = false;
ShadowRequirements g_shadowRequirements;
std::atomic<int64_t> g_shadowRetryAfterNs{0};
// A scene whose stock shadows ray tracing cannot replace (party mode: the
// projector's receivers include a relit floor and a surface the scene leaves
// out): retried every 250 ms, every retry rejected a frame, and with Unlocked
// FPS each one handed a tick back to the game thread, a 37 ms hitch four times
// a second. Three failures in a row, each within 2 s of the last, with no
// replacement completed in between: no ray-traced lighting until the scene
// changes -- what was on screen between the retries anyway.
std::atomic<int> g_shadowFailStreak{0};
std::atomic<int64_t> g_shadowLastFailNs{0};
std::atomic<long> g_shadowBlockedScene{-1};

int64_t shadow_clock_ns() {
    using namespace std::chrono;
    return duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count();
}

void defer_shadow_retry(int camera, const char *reason) {
    // Malformed or missing coverage can persist for a whole scene. Do not
    // repeatedly reject frames while continuing to draw the native shadows.
    constexpr auto delay = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::milliseconds(250)).count();
    const int64_t now = shadow_clock_ns();
    g_shadowRetryAfterNs.store(now + delay, std::memory_order_release);
    {
        const int64_t last = g_shadowLastFailNs.exchange(now, std::memory_order_acq_rel);
        const int streak = now - last <= 2000000000ll ? g_shadowFailStreak.fetch_add(1) + 1
                                                       : (g_shadowFailStreak.store(1), 1);
        if (streak >= 3) g_shadowBlockedScene.store(omcurovl);
    }
    (void)camera;
    (void)reason;
}
gfx::DrawTypeId g_draw = gfx::InvalidDrawType;
gfx::EncoderTaskId g_task = gfx::InvalidEncoderTask;
std::array<DepthPipeline, 3> g_depthPipelines;
// Worker-owned. Its lifetime and regions follow the prepared depth
// target. Cameras sharing a batch have disjoint rectangles.
wgpu::Texture g_sampleCoverage;
std::vector<CompositePipeline> g_composites;
std::vector<Job *> g_awaitingComposite;
std::array<wgpu::BindGroupLayout, 8> g_compositeLayouts;
wgpu::Sampler g_visibilitySampler;
wgpu::TextureView g_empty;
constexpr Debug debug_view() { return Debug::None; }

bool uses_ambient(Composite kind) {
    return kind == Composite::Ambient || kind == Composite::LightingAmbient;
}

bool uses_lighting(Composite kind) {
    return kind == Composite::Lighting || kind == Composite::LightingAmbient || kind == Composite::Coverage;
}

bool mask_samples(Composite kind, uint32_t count) {
    return count == 4 && (uses_ambient(kind) || uses_lighting(kind));
}

size_t layout_index(Composite kind, uint32_t count) {
    return (uses_ambient(kind) ? 1u : 0u) | (uses_lighting(kind) ? 2u : 0u) |
           (mask_samples(kind, count) ? 4u : 0u);
}

bool valid_view(const Mp6AoView &view) {
    for (float value : view.projection) if (!std::isfinite(value) || value <= 0) return false;
    for (float value : view.viewport) if (!std::isfinite(value)) return false;
    for (float value : view.scissor) if (!std::isfinite(value)) return false;
    return view.projection[3] > view.projection[2] && view.viewport[2] > 0 &&
           view.viewport[3] > 0 && view.scissor[2] > 0 && view.scissor[3] > 0 &&
           view.depthRange[0] >= 0 && view.depthRange[1] <= 1 &&
           view.depthRange[1] > view.depthRange[0];
}

Job &payload_job(const void *payload) {
    Job *job;
    std::memcpy(&job, payload, sizeof(job));
    return *job;
}

wgpu::ShaderModule shader_module(const wgpu::Device &device, const std::string &code,
                                 const char *name) {
    const wgpu::ShaderSourceWGSL source{wgpu::ShaderSourceWGSL::Init{.code = code.c_str()}};
    const wgpu::ShaderModuleDescriptor desc{.nextInChain = &source, .label = name};
    return device.CreateShaderModule(&desc);
}

wgpu::BindGroupLayoutEntry texture_binding(uint32_t binding) {
    return {
        .binding = binding,
        .visibility = wgpu::ShaderStage::Fragment,
        .texture = {.sampleType = wgpu::TextureSampleType::UnfilterableFloat,
                    .viewDimension = wgpu::TextureViewDimension::e2D},
    };
}

wgpu::PipelineLayout pipeline_layout(const wgpu::Device &device,
                                     const wgpu::BindGroupLayout &layout) {
    const wgpu::PipelineLayoutDescriptor desc{.bindGroupLayoutCount = 1,
                                              .bindGroupLayouts = &layout};
    return device.CreatePipelineLayout(&desc);
}

const wgpu::TextureView &empty_texture(const wgpu::Device &device) {
    if (!g_empty) {
        const wgpu::TextureDescriptor desc{
            .label = "MP6 shadows: empty mask",
            .usage = wgpu::TextureUsage::TextureBinding,
            .size = {1, 1, 1},
            .format = wgpu::TextureFormat::RGBA8Unorm,
        };
        g_empty = device.CreateTexture(&desc).CreateView();
    }
    return g_empty;
}

const DepthPipeline &depth_pipeline(const wgpu::Device &device, uint32_t samples) {
    const bool msaa = samples > 1;
    const bool coverage = samples == 4;
    auto &cached = g_depthPipelines[coverage ? 2 : int(msaa)];
    if (cached.pipeline) return cached;
    const char *depth = msaa
        ? "@group(0) @binding(1) var sceneDepth: texture_depth_multisampled_2d;"
        : "@group(0) @binding(1) var sceneDepth: texture_depth_2d;";
    const auto shader = shader_module(device, std::string(kFullscreenVertex) + depth +
                                      kProjectedReceiverCoverage + kPrepareDepth +
                                      (coverage ? std::string(kSampleCoverage) + kDepthWithCoverage : ""),
                                      "MP6 shadow receiver depth");
    std::array entries{wgpu::BindGroupLayoutEntry{
        .binding = 0,
        .visibility = wgpu::ShaderStage::Fragment,
        .buffer = {.type = wgpu::BufferBindingType::Uniform, .minBindingSize = sizeof(DepthParams)},
    }, texture_binding(1), texture_binding(2), texture_binding(3), texture_binding(4), texture_binding(5),
       texture_binding(6)};
    entries[1].texture.sampleType = wgpu::TextureSampleType::Depth;
    entries[1].texture.multisampled = msaa;
    const wgpu::BindGroupLayoutDescriptor bgl{.entryCount = entries.size(), .entries = entries.data()};
    cached.layout = device.CreateBindGroupLayout(&bgl);
    const wgpu::ColorTargetState targets[] = {
        {.format = wgpu::TextureFormat::R32Float},
        {.format = wgpu::TextureFormat::R8Uint},
    };
    const wgpu::FragmentState fragment{
        .module = shader, .entryPoint = coverage ? "fs_depth_4x" : "fs_depth",
        .targetCount = coverage ? 2u : 1u, .targets = targets};
    const wgpu::RenderPipelineDescriptor desc{
        .label = "MP6 shadow receiver depth",
        .layout = pipeline_layout(device, cached.layout),
        .vertex = {.module = shader, .entryPoint = "vs_main"},
        .fragment = &fragment,
    };
    cached.pipeline = device.CreateRenderPipeline(&desc);
    return cached;
}

bool prepare_depth(const gfx::EncoderTaskContext &ctx, const wgpu::CommandEncoder &cmd,
                   const wgpu::TextureView &target, void *data) {
    auto &job = *static_cast<Job *>(data);
    const auto &pipeline = depth_pipeline(ctx.device, ctx.sampleCount);
    if (!pipeline.pipeline) return false;
    if (!job.depthUniform) {
        const wgpu::BufferDescriptor desc{
            .label = "MP6 shadow receiver parameters",
            .usage = wgpu::BufferUsage::Uniform | wgpu::BufferUsage::CopyDst,
            .size = sizeof(DepthParams),
        };
        job.depthUniform = ctx.device.CreateBuffer(&desc);
    }
    ctx.queue.WriteBuffer(job.depthUniform, 0, &job.depth, sizeof(DepthParams));
    const auto &empty = empty_texture(ctx.device);
    const auto flags = job.depth.flags;
    const std::array entries{
        wgpu::BindGroupEntry{.binding = 0, .buffer = job.depthUniform, .size = sizeof(DepthParams)},
        wgpu::BindGroupEntry{.binding = 1, .textureView = ctx.depth},
        wgpu::BindGroupEntry{.binding = 2, .textureView = flags & MaskInherited ? job.masks.inherited.view : empty},
        wgpu::BindGroupEntry{.binding = 3, .textureView = flags & MaskDecal ? job.masks.decalBefore.view : empty},
        wgpu::BindGroupEntry{.binding = 4, .textureView = flags & MaskDecal ? job.masks.decalAfter.view : empty},
        wgpu::BindGroupEntry{.binding = 5, .textureView = flags & MaskFoliage ? job.masks.foliage.view : empty},
        wgpu::BindGroupEntry{.binding = 6, .textureView = flags & (MaskAuthored | MaskCharacterLayer)
                                                            ? job.masks.material.albedo.view : empty},
    };
    const wgpu::BindGroupDescriptor bindings{
        .layout = pipeline.layout, .entryCount = entries.size(), .entries = entries.data()};
    const wgpu::RenderPassColorAttachment attachment{
        .view = target,
        .loadOp = job.keepDepth ? wgpu::LoadOp::Load : wgpu::LoadOp::Clear,
        .storeOp = wgpu::StoreOp::Store,
        .clearValue = {job.depth.clearDepth, 0, 0, 0},
    };
    wgpu::RenderPassColorAttachment attachments[] = {attachment, {}};
    job.sampleCoverage = nullptr;
    if (ctx.sampleCount == 4) {
        if (!g_sampleCoverage || g_sampleCoverage.GetWidth() != ctx.targetWidth ||
            g_sampleCoverage.GetHeight() != ctx.targetHeight) {
            const wgpu::TextureDescriptor desc{
                .label = "MP6 receiver sample coverage",
                .usage = wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::TextureBinding,
                .size = {ctx.targetWidth, ctx.targetHeight, 1},
                .format = wgpu::TextureFormat::R8Uint,
            };
            g_sampleCoverage = ctx.device.CreateTexture(&desc);
        }
        job.sampleCoverage = g_sampleCoverage.CreateView();
        attachments[1] = {
            .view = job.sampleCoverage,
            .loadOp = attachment.loadOp,
            .storeOp = wgpu::StoreOp::Store,
            .clearValue = {0, 0, 0, 0},
        };
    }
    const wgpu::RenderPassDescriptor passDesc{
        .label = "MP6 shadow receiver depth",
        .colorAttachmentCount = job.sampleCoverage ? 2u : 1u,
        .colorAttachments = attachments,
        .timestampWrites = gfx::gpu_pass_timestamps("MP6 shadow receiver depth"),
    };
    auto pass = cmd.BeginRenderPass(&passDesc);
    pass.SetScissorRect(job.rect[0], job.rect[1], job.rect[2], job.rect[3]);
    pass.SetPipeline(pipeline.pipeline);
    pass.SetBindGroup(0, ctx.device.CreateBindGroup(&bindings));
    aurora::gfx::draw(pass, 3);
    pass.End();
    return true;
}

const wgpu::RenderPipeline &composite_pipeline(const gfx::DrawContext &ctx, Composite kind) {
    for (const auto &p : g_composites) {
        if (p.color == ctx.colorFormat && p.depth == ctx.depthFormat &&
            p.motion == ctx.motionFormat && p.material == ctx.materialFormat &&
            p.samples == ctx.sampleCount && p.kind == kind) return p.pipeline;
    }
    const bool ambient = uses_ambient(kind);
    const bool lighting = uses_lighting(kind);
    auto &layout = g_compositeLayouts[layout_index(kind, ctx.sampleCount)];
    if (!layout) {
        std::array<wgpu::BindGroupLayoutEntry, 8> entries{texture_binding(0), texture_binding(1)};
        size_t count = 2;
        if (ambient || lighting) {
            entries[count++] = texture_binding(2);
            entries[count++] = {
                .binding = 3, .visibility = wgpu::ShaderStage::Fragment,
                .buffer = {.type = wgpu::BufferBindingType::Uniform, .minBindingSize = sizeof(CompositeParams)},
            };
        }
        if (lighting) {
            entries[count++] = texture_binding(4);
            entries[count] = texture_binding(5);
            entries[count++].texture.sampleType = wgpu::TextureSampleType::Uint;
        }
        if (ambient || lighting) {
            if (!g_visibilitySampler) {
                const wgpu::SamplerDescriptor nearestClamp{
                    .label = "MP6 visibility disk gather",
                    .addressModeU = wgpu::AddressMode::ClampToEdge,
                    .addressModeV = wgpu::AddressMode::ClampToEdge,
                    .magFilter = wgpu::FilterMode::Nearest,
                    .minFilter = wgpu::FilterMode::Nearest,
                };
                g_visibilitySampler = ctx.device.CreateSampler(&nearestClamp);
            }
            entries[count++] = {
                .binding = 6, .visibility = wgpu::ShaderStage::Fragment,
                .sampler = {.type = wgpu::SamplerBindingType::NonFiltering},
            };
        }
        if (mask_samples(kind, ctx.sampleCount)) {
            entries[count] = texture_binding(7);
            entries[count++].texture.sampleType = wgpu::TextureSampleType::Uint;
        }
        const wgpu::BindGroupLayoutDescriptor bgl{.entryCount = count, .entries = entries.data()};
        layout = ctx.device.CreateBindGroupLayout(&bgl);
    }
    std::string code = std::string(kFullscreenVertex) + kComposite;
    const bool shadeColor = kind != Composite::Focus && kind != Composite::Coverage;
    if (shadeColor) code += kCompositeVertex;
    if (ambient || lighting) code += mask_samples(kind, ctx.sampleCount) ? kMaskedComposite : kPlainComposite;
    if (ambient || lighting) code += kCompositeReceiverDepth;
    if (ambient || lighting) code += kVisibilityFilter;
    if (ambient) code += kAmbientComposite;
    if (lighting) {
        code += aurora::gx::kFogWeight;
        code += kProjectedReceiverCoverage;
        code += kLightingComposite;
    }
    if (ambient && lighting) code += kLightingWithAmbient;
    const auto shader = shader_module(ctx.device, code, "MP6 ray-traced lighting composite");
    const wgpu::BlendState blend{
        .color = {.srcFactor = wgpu::BlendFactor::One, .dstFactor = wgpu::BlendFactor::SrcAlpha},
    };
    std::array<wgpu::ColorTargetState, 3> targets{
        wgpu::ColorTargetState{
            .format = ctx.colorFormat,
            .blend = &blend,
            .writeMask = wgpu::ColorWriteMask::Red | wgpu::ColorWriteMask::Green | wgpu::ColorWriteMask::Blue},
    };
    const uint32_t targetCount = gfx::append_pass_targets(ctx, targets, 1);
    constexpr const char *entries[] = {
        "fs_ambient", "fs_lighting", "fs_lighting_with_ambient", "fs_debug", "fs_lighting_coverage"};
    const wgpu::FragmentState fragment{
        .module = shader, .entryPoint = entries[static_cast<size_t>(kind)],
        .targetCount = targetCount,
        .targets = targets.data(),
    };
    const wgpu::DepthStencilState depth{
        .format = ctx.depthFormat,
        .depthWriteEnabled = false,
        .depthCompare = wgpu::CompareFunction::Always,
        .stencilReadMask = 0,
        .stencilWriteMask = 0,
    };
    const wgpu::RenderPipelineDescriptor desc{
        .label = "MP6 ray-traced lighting composite",
        .layout = pipeline_layout(ctx.device, layout),
        .vertex = {.module = shader, .entryPoint = shadeColor ? "vs_composite" : "vs_main"},
        .depthStencil = ctx.depthFormat == wgpu::TextureFormat::Undefined ? nullptr : &depth,
        .multisample = {.count = ctx.sampleCount},
        .fragment = &fragment,
    };
    g_composites.push_back({ctx.colorFormat, ctx.depthFormat, ctx.motionFormat, ctx.materialFormat,
                            ctx.sampleCount, kind,
                            ctx.device.CreateRenderPipeline(&desc)});
    return g_composites.back().pipeline;
}

PixelRect scene_rect(const Mp6AoView &view, uint32_t width, uint32_t height) {
    PixelRect rect{};
    const float sizes[] = {float(width), float(height)};
    for (int axis = 0; axis < 2; ++axis) {
        const auto first = std::max(view.viewport[axis], view.scissor[axis]);
        const auto last = std::min(view.viewport[axis] + view.viewport[axis + 2],
                                   view.scissor[axis] + view.scissor[axis + 2]);
        if (first >= last) return {};
        const float lo = std::clamp(std::floor(first * sizes[axis]), 0.f, sizes[axis]);
        const float hi = std::clamp(std::ceil(last * sizes[axis]), lo, sizes[axis]);
        rect[axis] = uint32_t(lo);
        rect[axis + 2] = uint32_t(hi - lo);
    }
    return rect;
}

void describe_camera(Job &job, const gfx::EncoderTaskContext &ctx, native::RayDesc &desc) {
    const auto &view = job.view;
    if (view.camera >= 0) desc.cameraKey = static_cast<uint32_t>(view.camera) + 1;
    const bool reversed = gfx::uses_reversed_z();
    const float sizes[] = {float(ctx.targetWidth), float(ctx.targetHeight)};
    for (int axis = 0; axis < 2; ++axis) {
        desc.viewport[axis] = view.viewport[axis] * sizes[axis];
        desc.viewport[axis + 2] = view.viewport[axis + 2] * sizes[axis];
    }
    desc.viewport[4] = reversed ? 1.0f - view.depthRange[1] : view.depthRange[0];
    desc.viewport[5] = reversed ? 1.0f - view.depthRange[0] : view.depthRange[1];
    desc.clearDepth = reversed ? 0.0f : 1.0f;
    desc.rayBias = 0.55f;
    desc.maxDistance = view.projection[3] * MP6_RT_DIRECT_RANGE_SCALE;
    std::copy(job.rect.begin(), job.rect.end(), desc.rect);
    std::copy_n(desc.viewport, 4, job.depth.viewport);
    job.depth.clearDepth = desc.clearDepth;
    // The source is depth sample zero. D3D12's standard 4x pattern places
    // it 2/16 pixel left and 6/16 pixel up from the single-sample center.
    job.depth.sampleOffset[0] = ctx.sampleCount == 4 ? MP6_MSAA4_SAMPLE_ZERO_X : 0.0f;
    job.depth.sampleOffset[1] = ctx.sampleCount == 4 ? MP6_MSAA4_SAMPLE_ZERO_Y : 0.0f;
    const float texelX = 2.0f * (job.depth.sampleOffset[0] - ctx.jitter[0]) / desc.viewport[2];
    const float texelY = -2.0f * (job.depth.sampleOffset[1] - ctx.jitter[1]) / desc.viewport[3];
    const float tanHalf = view.projection[0];
    const float tanHalfX = tanHalf * view.projection[1];
    const float invNear = 1.0f / view.projection[2];
    const float invFar = 1.0f / view.projection[3];
    // Inverse of MTXPerspective after Aurora's conversion to WebGPU depth.
    // After homogeneous divide the third component is the negative depth.
    desc.inverseProjection[0][0] = tanHalfX;
    desc.inverseProjection[0][3] = tanHalfX * texelX;
    desc.inverseProjection[1][1] = tanHalf;
    desc.inverseProjection[1][3] = tanHalf * texelY;
    desc.inverseProjection[2][3] = -1.0f;
    desc.inverseProjection[3][2] = reversed ? invNear - invFar : invFar - invNear;
    desc.inverseProjection[3][3] = reversed ? invFar : invNear;
}


void write_composite_params(Job &job, const gfx::EncoderTaskContext &ctx, const native::RayDesc &desc) {
    if (!job.compositeUniform) {
        const wgpu::BufferDescriptor buffer{
            .label = "MP6 ray-traced composite parameters",
            .usage = wgpu::BufferUsage::Uniform | wgpu::BufferUsage::CopyDst,
            .size = sizeof(CompositeParams),
        };
        job.compositeUniform = ctx.device.CreateBuffer(&buffer);
    }
    CompositeParams params{
        .viewport = {desc.viewport[0], desc.viewport[1], desc.viewport[2], desc.viewport[3]},
        .projection = {desc.inverseProjection[0][0], desc.inverseProjection[1][1],
                       job.depth.sampleOffset[0] - ctx.jitter[0], job.depth.sampleOffset[1] - ctx.jitter[1]},
        .depthRange = {desc.clearDepth, desc.viewport[4], 1.0f / (desc.viewport[5] - desc.viewport[4])},
        .flags = (desc.directLighting && desc.softShadows ? FilterSoftShadows : 0u) |
                 (job.scene->preserve_additive_light ? PreserveAdditiveLight : 0u) |
                 (job.scene->white_highlights ? WhiteHighlights : 0u) |
                 (job.scene->pad_glow ? PadGlow : 0u) |
                 (job.scene->impact_flash ? ImpactFlash : 0u) |
                 (job.scene->character_layer != MP6_RT_LAYER_NONE ? CharacterLayer : 0u) |
                 (job.scene->character_layer == MP6_RT_LAYER_OVER_CHARACTER ? CharacterLayerOverMarker : 0u) |
                 // The batch callback can have a single-sample context.
                 // Keep the sample count from this camera's depth pass.
                 (job.sampleCoverage ? Msaa4 : 0u),
        .inverseDepth = {desc.inverseProjection[3][2], desc.inverseProjection[3][3]},
        .fog = job.masks.material.fog,
    };
    std::copy_n(job.scene->shadow_tint, 4, params.shadowTint.begin());
    params.rect[0] = int32_t(job.rect[0]);
    params.rect[1] = int32_t(job.rect[1]);
    params.rect[2] = int32_t(job.rect[0] + job.rect[2]);
    params.rect[3] = int32_t(job.rect[1] + job.rect[3]);
    ctx.queue.WriteBuffer(job.compositeUniform, 0, &params, sizeof(params));
}

bool describe_opacity(Job &job, const Mp6RtSceneSnapshot &scene, native::RayDesc &desc) {
    if (!scene.opacity_mask_count) return !scene.masked_triangles && scene.opacity_texel_count == 0;
    if (!scene.masked_triangles || !scene.opacity_masks || !scene.opacity_texels || !scene.opacity_texel_count)
        return false;

    (void)job;

    desc.triangleMasks = {scene.masked_triangles, scene.triangle_count};
    desc.opacityMasks = {scene.opacity_masks, scene.opacity_mask_count};
    desc.opacityTexels = {scene.opacity_texels, scene.opacity_texel_count};
    return true;
}

/* Receiver rays start at a raster depth sample minus at most two world
 * units along a perspective ray through the origin. For a near plane beyond
 * two units, the whole query segment remains in the forward cone. Test that
 * full cone using the actual dispatch projection (including the current
 * jitter, MSAA sample offset and any camera/raster replay). */
bool outside_receiver_cone(const Mp6RtSceneSnapshot &scene, const Mp6RtCaster &caster,
                           const native::RayDesc &desc) {
    const auto &inverse = desc.inverseProjection;
    const double nearReciprocal = std::max(double(inverse[3][3]),
                                          double(inverse[3][2]) + inverse[3][3]);
    if (!(nearReciprocal > 0.0 && nearReciprocal < 0.45) ||
        !(std::abs(inverse[3][2]) > 1e-9f) ||
        !(desc.viewport[2] >= 1.0f && desc.viewport[3] >= 1.0f)) return false;
    double minimum[2], maximum[2];
    for (int axis = 0; axis < 2; ++axis) {
        const double half = double(inverse[axis][axis]) * (1.0 + 4.0 / desc.viewport[axis + 2]);
        const double center = inverse[axis][3];
        if (!(half > 0.0) || !std::isfinite(half) || !std::isfinite(center)) return false;
        minimum[axis] = center - half;
        maximum[axis] = center + half;
    }
    unsigned separating = 0x0fu;
    const size_t end = caster.first_triangle +
        std::min(caster.triangle_count, scene.triangle_count - caster.first_triangle);
    for (size_t i = caster.first_triangle; i < end; ++i) {
        for (const auto &point : scene.triangles[i].position) {
            const double depth = -double(point[2]);
            if (!(depth > 0.0) || !std::isfinite(depth) ||
                !std::isfinite(point[0]) || !std::isfinite(point[1])) return false;
            const double x = point[0], y = point[1];
            separating &= (x < minimum[0] * depth ? 1u : 0u) |
                          (x > maximum[0] * depth ? 2u : 0u) |
                          (y < minimum[1] * depth ? 4u : 0u) |
                          (y > maximum[1] * depth ? 8u : 0u);
            if (!separating) return false;
        }
    }
    return end != caster.first_triangle;
}

void describe_geometry_groups(Job &job, const Mp6RtSceneSnapshot &scene, native::RayDesc &desc) {
    job.geometryGroups.clear();
    job.translucentCasterTriangles.clear();
    for (size_t i = 0; i < scene.caster_count; ++i) {
        const auto &caster = scene.casters[i];
        const bool receiverOnly = (caster.flags & (MP6_RT_CASTER_UI | MP6_RT_CASTER_AUTHORED_ONLY |
                                                   MP6_RT_CASTER_RECEIVER_ONLY)) != 0;
        const bool culledWorld = !receiverOnly && (caster.flags & MP6_RT_CASTER_CAMERA_CULLED);
        constexpr bool omit = false;
        const bool authored = caster.flags & MP6_RT_CASTER_AUTHORED_SHADOW;
        const bool aoOnly = !receiverOnly && (caster.flags & MP6_RT_CASTER_AO_ONLY);
        const bool nativeContact = !receiverOnly && !authored && (caster.flags & MP6_RT_CASTER_NATIVE_CONTACT);
        if ((!receiverOnly && !authored && !culledWorld && !aoOnly && !nativeContact) ||
            caster.first_triangle >= scene.triangle_count) continue;
        uint8_t group = receiverOnly ? MP6RT_GEOMETRY_AUTHORED_RECEIVER : MP6RT_GEOMETRY_WORLD;
        if (culledWorld && (authored || !(caster.flags & MP6_RT_CASTER_RASTER_EXCLUDED) ||
            !outside_receiver_cone(scene, caster, desc)))
            group = MP6RT_GEOMETRY_CULLED_WORLD_CASTER;
        const size_t count = std::min(caster.triangle_count, scene.triangle_count - caster.first_triangle);
        if (nativeContact)
            group = culledWorld ? MP6RT_GEOMETRY_CULLED_AO_CASTER : MP6RT_GEOMETRY_NATIVE_CONTACT;
        if (aoOnly) group = culledWorld ? MP6RT_GEOMETRY_CULLED_AO_CASTER : MP6RT_GEOMETRY_AO_ONLY;
        if (authored && !omit && caster.authored_opacity) {
            if (caster.authored_opacity == 255) {
                if (aoOnly) {
                    group = culledWorld ? MP6RT_GEOMETRY_CULLED_AO_AUTHORED_CASTER
                                        : MP6RT_GEOMETRY_AO_AUTHORED_CASTER;
                } else {
                    group = receiverOnly ? MP6RT_GEOMETRY_AUTHORED_CASTER : MP6RT_GEOMETRY_WORLD_AUTHORED_CASTER;
                    if (culledWorld) group = MP6RT_GEOMETRY_CULLED_WORLD_AUTHORED_CASTER;
                }
            } else {
                group = MP6RT_GEOMETRY_AUTHORED_TRANSLUCENT_CASTER;
                if (job.translucentCasterTriangles.empty()) {
                    if (desc.triangleMasks.empty()) {
                        native::MaskedTriangle opaque{};
                        opaque.maskIndex = MP6RT_OPAQUE_MASK;
                        job.translucentCasterTriangles.resize(scene.triangle_count, opaque);
                    } else {
                        job.translucentCasterTriangles.assign(desc.triangleMasks.begin(), desc.triangleMasks.end());
                    }
                }
                native::MaskedTriangle translucent{};
                translucent.maskIndex = MP6RT_OPAQUE_MASK;
                translucent.authoredOpacity = caster.authored_opacity;
                std::fill_n(job.translucentCasterTriangles.begin() + caster.first_triangle, count, translucent);
            }
        }
        if (group == MP6RT_GEOMETRY_WORLD) continue;
        if (job.geometryGroups.empty()) job.geometryGroups.resize(scene.triangle_count, MP6RT_GEOMETRY_WORLD);
        std::fill_n(job.geometryGroups.begin() + caster.first_triangle, count, group);
    }
    desc.triangleGroups = job.geometryGroups;
    if (!job.translucentCasterTriangles.empty()) desc.triangleMasks = job.translucentCasterTriangles;
}

// Everything the native job needs apart from the encoder. Nothing here reads
// the camera's depth, so it can run before the camera's own passes end.
bool describe(const gfx::EncoderTaskContext &ctx, Job &job) {
    job.desc = {};
    if (!ctx.targetWidth || !ctx.targetHeight || !job.scene) return false;
    job.rect = scene_rect(job.view, ctx.targetWidth, ctx.targetHeight);
    if (!job.rect[2] || !job.rect[3]) return false;
    if (job.masks.material.fromTarget &&
        (!ctx.material || !ctx.materialSnapshot || !job.masks.material.albedo.matches(ctx))) return false;
    const auto &scene = *job.scene;
    if (!scene.triangles) return false;
    auto &desc = job.desc;
    describe_camera(job, ctx, desc);
    desc.ambientOcclusion = job.ambient;
    desc.aoRadius = MP6_RT_AO_RADIUS;
    desc.aoBias = MP6_RT_AO_ORIGIN_BIAS;
    job.depth.flags = 0;
    if (job.masks.inherited.matches(ctx)) job.depth.flags |= MaskInherited;
    if (job.masks.decalBefore.matches(ctx) && job.masks.decalAfter.matches(ctx)) job.depth.flags |= MaskDecal;
    if (job.masks.foliage.matches(ctx)) job.depth.flags |= MaskFoliage;
    desc.prepareDepth = prepare_depth;
    desc.prepareDepthData = &job;

    const bool focus = debug_view() == Debug::Focus;
    const bool hasReceivers = job.masks.material.albedo.matches(ctx) && scene.receivers;
    job.authoredShadows = job.shadows && hasReceivers &&
                          scene.has_authored_shadow_receivers &&
                          std::all_of(std::begin(scene.authored_shadow_position),
                                      std::end(scene.authored_shadow_position),
                                      [](float value) { return std::isfinite(value); });
    if (job.authoredShadows) job.depth.flags |= MaskAuthored;
    auto &lights = job.lights;
    lights = {};
    size_t lightCount = 0;
    for (size_t i = 0; job.shadows && (hasReceivers || focus) &&
                        i < std::min(scene.light_count, lights.size()); ++i) {
        const auto &source = scene.lights[i];
        if (source.kind != MP6_RT_LIGHT_DIRECTIONAL && source.kind != MP6_RT_LIGHT_POINT) continue;
        if (!std::isfinite(source.weight) || source.weight <= 0 ||
            source.slot < 0 || source.slot >= MP6_RT_MAX_LIGHTS) continue;
        auto &light = lights[lightCount++];
        light.isPoint = source.kind == MP6_RT_LIGHT_POINT;
        light.intensity = source.weight;
        light.slot = uint32_t(source.slot);
        light.hasAttenuation = 1;
        std::copy_n(source.color, 3, light.color);
        std::copy_n(source.cos_atten, 3, light.cosAtten);
        std::copy_n(source.dist_atten, 3, light.distAtten);
        std::copy_n(source.direction, 3, light.spotDirection);
        for (int axis = 0; axis < 3; ++axis)
            light.positionOrDirection[axis] = light.isPoint ? source.position[axis] : -source.direction[axis];
    }
    job.shadows = lightCount != 0 || job.authoredShadows;
    desc.shadows = lightCount != 0 && focus;
    desc.directLighting = job.shadows && hasReceivers;
    if (desc.directLighting && scene.character_layer != MP6_RT_LAYER_NONE)
        job.depth.flags |= MaskCharacterLayer;
    desc.globalIllumination = desc.directLighting && scene.global_illumination && lightCount && !focus;
    if (desc.globalIllumination) job.depth.flags |= MaskConvex;
    desc.authoredShadows = job.authoredShadows;
    // Only the single directional board light applies to the unlit
    // space artwork. Keep normal depth restoration for AO-only jobs.
    if (scene.raised_board_spaces && (job.depth.flags & MaskDecal) && !desc.authoredShadows &&
        lightCount == 1 && !lights[0].isPoint && (desc.directLighting || desc.shadows))
        job.depth.flags |= MaskRaisedSpace;
    std::copy_n(scene.authored_shadow_position, 3, desc.authoredProjector.position);
    for (int axis = 0; axis < 3; ++axis)
        std::copy_n(scene.authored_shadow_axes[axis], 3, desc.authoredProjector.axes[axis]);
    std::copy_n(scene.authored_shadow_frustum, 4, desc.authoredProjector.frustum);
    desc.softShadows = job.softShadows && !focus;
    if (!desc.shadows && !desc.ambientOcclusion && !desc.directLighting) return false;
    desc.lights = {lights.data(), lightCount};
    // The camera snapshot owns the arrays until the native upload finishes.
    desc.triangles = {scene.triangles, scene.triangle_count};
    if (!describe_opacity(job, scene, desc)) return false;
    describe_geometry_groups(job, scene, desc);
    if (desc.directLighting) desc.triangleReceivers = {scene.receivers, scene.triangle_count};
    if (desc.globalIllumination) desc.diffuseBlocks = {scene.diffuse_blocks, scene.diffuse_block_count};
    return true;
}

constexpr bool shared_scene_enabled() { return true; }

std::array<std::shared_ptr<shared::Scene>, 6> g_sharedScenes;

// Describes the job and, with it, the other cameras of its frame that are
// still waiting: the frame is fully recorded by now, so they are all known.
// Cameras over one world then share a scene.
void describe_frame(const gfx::EncoderTaskContext &ctx, Job &job) {
    std::array<Job *, MP6RT_MAX_SCENE_CAMERAS> jobs{};
    size_t count = 0;
    bool every = shared_scene_enabled() && debug_view() == Debug::None;
    for (auto &other : g_jobs) {
        if (&other != &job && (other.available.load(std::memory_order_acquire) || other.frame != job.frame ||
                               !other.compositeRecorded || !other.scene ||
                               other.described != Job::Described::No)) continue;
        if (count == jobs.size()) {
            every = false;
            break;
        }
        jobs[count++] = &other;
    }
    if (!every || count < 2) {
        job.described = describe(ctx, job) ? Job::Described::Yes : Job::Described::Nothing;
        return;
    }
    std::sort(jobs.begin(), jobs.begin() + ptrdiff_t(count),
              [](const Job *a, const Job *b) { return a->sequence < b->sequence; });
    std::array<shared::Camera, MP6RT_MAX_SCENE_CAMERAS> cameras{};
    for (size_t i = 0; i < count; ++i) {
        Job &camera = *jobs[i];
        camera.described = describe(ctx, camera) ? Job::Described::Yes : Job::Described::Nothing;
        every &= camera.described == Job::Described::Yes;
        cameras[i] = {camera.scene.get(), &camera.desc, camera.lights.data()};
    }
    if (!every) return;
    auto free = std::find_if(g_sharedScenes.begin(), g_sharedScenes.end(),
                             [](const auto &scene) { return !scene || scene.use_count() == 1; });
    if (free == g_sharedScenes.end()) return;
    if (!*free) *free = std::make_shared<shared::Scene>();
    if (!shared::merge(**free, {cameras.data(), count})) return;
    for (size_t i = 0; i < count; ++i) jobs[i]->sharedScene = *free;
}

wgpu::TextureView dispatch(const gfx::EncoderTaskContext &ctx, wgpu::CommandEncoder &cmd,
                           Job &job) {
    if (job.described == Job::Described::No) describe_frame(ctx, job);
    if (job.described != Job::Described::Yes || !ctx.depth) {
        native::cancel_prepared(&job.desc);
        return {};
    }
    auto &desc = job.desc;
    // The first camera of a shared scene to get this far brings the geometry.
    if (job.sharedScene && !job.preparedAhead) desc.followPrevious = job.sharedScene->traced;
    if (job.masks.material.fromTarget) {
        // The pass that drew this camera has ended. Copy what its receivers
        // wrote: a later pass of this frame attaches the target again.
        const wgpu::Origin3D origin{job.rect[0], job.rect[1], 0};
        const wgpu::TexelCopyTextureInfo source{.texture = ctx.material, .origin = origin};
        const wgpu::TexelCopyTextureInfo destination{.texture = ctx.materialSnapshot, .origin = origin};
        const wgpu::Extent3D size{job.rect[2], job.rect[3], 1};
        cmd.CopyTextureToTexture(&source, &destination, &size);
    }
    const bool fog = desc.directLighting && job.masks.material.fog.type != 0;
    const bool filterSoftShadows = desc.directLighting && desc.softShadows;
    auto visibility = native::trace(ctx, cmd, desc, (job.ambient || fog || filterSoftShadows || desc.globalIllumination) ? &job.preparedDepth : nullptr,
                                    desc.directLighting ? &job.lighting : nullptr);
    if (visibility) {
        if (job.sharedScene) job.sharedScene->traced = true;
        if (job.preparedDepth || desc.directLighting) write_composite_params(job, ctx, desc);
    }
    return visibility;
}

// onWorker is false only for a job the render worker never saw.
void release_job(Job &job, bool onWorker = true) {
    // A recording started ahead of this job reads its description and scene.
    if (onWorker) native::cancel_prepared(&job.desc);
    job.described = Job::Described::No;
    job.sharedScene.reset();
    job.preparedAhead = false;
    job.scene.reset();
    job.masks = {};
    job.visibility = job.preparedDepth = job.lighting = job.sampleCoverage = nullptr;
    job.ambientResult.reset();
    job.available.store(true, std::memory_order_release);
}

// The frame is fully recorded before its interop tasks run, so the next
// camera's job is complete. Describe it now and let the helper record it
// while the render worker encodes that camera's passes.
void prepare_next(const gfx::EncoderTaskContext &ctx, const Job &current) {
    for (auto &next : g_jobs) {
        if (&next == &current || next.available.load(std::memory_order_acquire) ||
            next.frame != current.frame || next.sequence != current.sequence + 1 ||
            !next.compositeRecorded || !next.scene || next.preparedAhead) continue;
        // A camera of a shared scene was described with the frame's first.
        if (next.described == Job::Described::No) describe_frame(ctx, next);
        if (next.described == Job::Described::Yes) {
            if (next.sharedScene) next.desc.followPrevious = next.sharedScene->traced;
            next.preparedAhead = native::prepare(ctx, next.desc);
        }
        return;
    }
}

void encode(const gfx::EncoderTaskContext &ctx, wgpu::CommandEncoder &cmd,
            const void *payload, size_t, void *) {
    auto &job = payload_job(payload);
    // Interop tasks only run once recording has ended. No draw owns the job
    // if recording the continuation failed.
    if (!job.compositeRecorded) {
        release_job(job);
        return;
    }
    // A hidden frame can discard its final color pass. Once the worker
    // reaches a newer frame, that older job has no pending readers.
    std::erase_if(g_awaitingComposite, [&](Job *previous) {
        if (previous->frame == job.frame) return false;
        release_job(*previous);
        return true;
    });
    g_awaitingComposite.push_back(&job);
    const bool unobserved = gfx::effect_output_unobserved();
    if (unobserved) native::cancel_prepared(&job.desc);
    job.visibility = unobserved ? wgpu::TextureView{} : dispatch(ctx, cmd, job);
    if (!unobserved) prepare_next(ctx, job);
    job.scene.reset();
    job.masks.inherited = {};
    job.masks.decalBefore = {};
    job.masks.decalAfter = {};
}

// Batched, at the end of a camera: prepare its depth and let the helper
// record its job while the worker goes on with the next camera.
void encode_depth(const gfx::EncoderTaskContext &ctx, wgpu::CommandEncoder &cmd,
                  const void *payload, size_t, void *) {
    auto &job = payload_job(payload);
    if (job.orphan) {
        release_job(job);
        return;
    }
    job.queued = false;
    job.unobserved = gfx::effect_output_unobserved();
    if (!job.compositeRecorded || job.unobserved) return;
    job.described = describe(ctx, job) ? Job::Described::Yes : Job::Described::Nothing;
    if (job.described != Job::Described::Yes || !ctx.depth) return;
    if (job.masks.material.fromTarget) {
        // The pass that drew this camera has ended. Copy what its receivers
        // wrote: a later pass of this frame attaches the target again.
        const wgpu::Origin3D origin{job.rect[0], job.rect[1], 0};
        const wgpu::TexelCopyTextureInfo source{.texture = ctx.material, .origin = origin};
        const wgpu::TexelCopyTextureInfo destination{.texture = ctx.materialSnapshot, .origin = origin};
        const wgpu::Extent3D size{job.rect[2], job.rect[3], 1};
        cmd.CopyTextureToTexture(&source, &destination, &size);
    }
    job.queued = native::queue_job(ctx, cmd, job.desc);
}

// Batched, after the last camera: one submission for every queued job. The
// composites of all of them are drawn in the pass that follows.
void encode_batch(const gfx::EncoderTaskContext &ctx, wgpu::CommandEncoder &cmd,
                  const void *payload, size_t, void *) {
    Batch *batch;
    std::memcpy(&batch, payload, sizeof(batch));
    if (!batch->count) {
        batch->available.store(true, std::memory_order_release);
        return;
    }
    // A hidden frame can discard its final color pass. Once the worker
    // reaches a newer frame, that older job has no pending readers.
    const uint64_t frame = batch->jobs[0]->frame;
    std::erase_if(g_awaitingComposite, [&](Job *previous) {
        if (previous->frame == frame) return false;
        release_job(*previous);
        return true;
    });
    native::BatchOutputs outputs;
    const bool traced = native::flush_jobs(ctx, cmd, outputs);
    for (size_t i = 0; i < batch->count; ++i) {
        auto &job = *batch->jobs[i];
        if (!job.compositeRecorded) {
            release_job(job);
            continue;
        }
        g_awaitingComposite.push_back(&job);
        const auto &desc = job.desc;
        const int result = traced && job.queued ? native::job_traced(desc) : 0;
        job.visibility = result ? outputs.visibility : wgpu::TextureView{};
        job.preparedDepth = nullptr;
        job.lighting = nullptr;
        if (result) {
            const bool fog = desc.directLighting && job.masks.material.fog.type != 0;
            const bool filterSoftShadows = desc.directLighting && desc.softShadows;
            if (job.ambient || fog || filterSoftShadows || desc.globalIllumination) job.preparedDepth = outputs.preparedDepth;
            if (desc.directLighting && result == 2) job.lighting = outputs.lighting;
            if (job.preparedDepth || desc.directLighting) write_composite_params(job, ctx, desc);
        }
        job.scene.reset();
        job.masks.inherited = {};
        job.masks.decalBefore = {};
        job.masks.decalAfter = {};
    }
    batch->count = 0;
    batch->available.store(true, std::memory_order_release);
}

void draw(const gfx::DrawContext &ctx, const wgpu::RenderPassEncoder &pass,
          const void *payload, size_t, void *) {
    auto &job = payload_job(payload);
    const auto debug = debug_view();
    const bool focus = job.shadows && debug == Debug::Focus;
    const bool coverage = job.lighting && debug == Debug::Receivers;
    const bool ambient = job.ambient && job.preparedDepth && !focus && !coverage;
    const bool lighting = job.lighting && (!job.masks.material.fog.type || job.preparedDepth) && !focus;
    bool fulfilled = false;
    if (job.visibility && (focus || ambient || lighting)) {
        const auto kind = focus ? Composite::Focus : coverage ? Composite::Coverage :
            lighting ? (ambient ? Composite::LightingAmbient : Composite::Lighting) : Composite::Ambient;
        const auto &pipeline = composite_pipeline(ctx, kind);
        if (pipeline) {
            const auto &cover = job.depth.flags & MaskFoliage ? job.masks.foliage.view : empty_texture(ctx.device);
            std::array<wgpu::BindGroupEntry, 8> entries{
                wgpu::BindGroupEntry{.binding = 0, .textureView = job.visibility},
                wgpu::BindGroupEntry{.binding = 1, .textureView = cover},
            };
            size_t count = 2;
            if (uses_ambient(kind) || uses_lighting(kind)) {
                entries[count++] = {.binding = 2, .textureView = job.preparedDepth ? job.preparedDepth : empty_texture(ctx.device)};
                entries[count++] = {.binding = 3, .buffer = job.compositeUniform, .size = sizeof(CompositeParams)};
            }
            if (uses_lighting(kind)) {
                entries[count++] = {.binding = 4, .textureView = job.masks.material.albedo.view};
                entries[count++] = {.binding = 5, .textureView = job.lighting};
            }
            if (uses_ambient(kind) || uses_lighting(kind)) {
                entries[count++] = {.binding = 6, .sampler = g_visibilitySampler};
            }
            if (mask_samples(kind, ctx.sampleCount)) {
                entries[count++] = {.binding = 7, .textureView = job.sampleCoverage};
            }
            const wgpu::BindGroupDescriptor desc{
                .layout = g_compositeLayouts[layout_index(kind, ctx.sampleCount)], .entryCount = count,
                .entries = entries.data()};
            pass.SetViewport(0, 0, float(ctx.targetWidth), float(ctx.targetHeight), 0, 1);
            pass.SetScissorRect(job.rect[0], job.rect[1], job.rect[2], job.rect[3]);
            pass.SetPipeline(pipeline);
            pass.SetBindGroup(0, ctx.device.CreateBindGroup(&desc));
            // A full-mask blend can collapse distinct sample colors before a
            // subsequent additive draw. Two disjoint masks shade each sample
            // once, reusing the same traced result and coverage texture.
            const bool msaa = !focus && !coverage && ctx.sampleCount == 4;
            const bool split = msaa && job.preserveSampleColors;
            const bool separate = msaa && lighting && job.separateLighting;
            const unsigned first = separate ? 3u : split ? 1u : 0u;
            aurora::gfx::draw(pass, 3, first ? 2u : 1u, 0u, first);
            if (ambient) {
                if (job.ambientResult) job.ambientResult->composited = true;
            }
            fulfilled = focus || coverage || shadow_replacement_complete(job.stockShadowRequired,
                                                                          lighting, job.authoredShadows);
        }
    }
    if (job.stockShadowRequired && fulfilled) g_shadowFailStreak.store(0, std::memory_order_relaxed);
    if (job.stockShadowRequired && !fulfilled) {
        if (job.visible) {
            defer_shadow_retry(job.view.camera, nullptr);
        }
        gfx::invalidate_worker_frame_output();
    }
    std::erase(g_awaitingComposite, &job);
    release_job(job);
}
constexpr bool batch_enabled() { return false; }

// Adjacent viewports can share the last pixel of a fractional split.
// The shared depth and sample mask must survive through each composite.
bool regions_overlap(const PixelRect &a, const PixelRect &b) {
    return a[2] && a[3] && b[2] && b[3] &&
           a[0] < b[0] + b[2] && b[0] < a[0] + a[2] &&
           a[1] < b[1] + b[3] && b[1] < a[1] + a[3];
}

// Game thread. One batch task lights every queued camera, and their
// composites are drawn right after it, in camera order.
void flush_pending() {
    if (g_pending.empty()) return;
    const auto batch = std::find_if(g_batches.begin(), g_batches.end(), [](const Batch &candidate) {
        return candidate.available.load(std::memory_order_acquire);
    });
    Batch *owner = batch == g_batches.end() ? nullptr : &*batch;
    if (owner) {
        owner->available.store(false, std::memory_order_relaxed);
        owner->count = std::min(g_pending.size(), owner->jobs.size());
        std::copy_n(g_pending.begin(), owner->count, owner->jobs.begin());
        if (!gfx::push_frame_effect_task(g_batchTask, &owner, sizeof(owner))) {
            owner->count = 0;
            owner->available.store(true, std::memory_order_release);
            owner = nullptr;
        }
    }
    for (size_t i = 0; i < g_pending.size(); ++i) {
        Job *job = g_pending[i];
        const bool owned = owner && i < owner->count;
        job->compositeRecorded = owned && gfx::push_frame_effect_draw(g_draw, &job, sizeof(job));
        // Without a batch task the depth task is the job's last owner.
        job->orphan = !owned;
        if (!job->compositeRecorded && job->stockShadowRequired)
            mp6_rt_recording_shadow_failure(job->view.camera);
    }
    g_pending.clear();
    mp6_fi_note_rt_flush();
}
} // namespace

AmbientResultRef submit(const Mp6AoView *view, const Mp6RtSceneSnapshot *scene, SceneMasks masks,
                        bool record, int shadowRequired) {
    Snapshot owned(scene, mp6_rt_scene_release);
    const bool shadows = g_lightingActive && scene &&
                         (scene->light_count || scene->has_authored_shadow_receivers) &&
                         (masks.material.albedo.view || debug_view() == Debug::Focus);
    const bool ambient = mp6_rt_ao_enabled();
    const int camera = view ? view->camera : -1;
    if (!scene || !view || scene->camera != camera || !scene->triangle_count ||
        (shadowRequired && !shadows) || (!shadows && !ambient) || !native::ready() ||
        !valid_view(*view) || gfx::is_offscreen()) {
        if (shadowRequired) mp6_rt_recording_shadow_failure(camera);
        return {};
    }
    if (g_task == gfx::InvalidEncoderTask) {
        g_task = gfx::register_encoder_task_type({
            .label = "MP6 ray-traced lighting", .readsDepth = true, .interopCallback = encode});
        g_depthTask = gfx::register_encoder_task_type({
            .label = "MP6 ray-traced lighting depth", .readsDepth = true, .interopCallback = encode_depth});
        g_batchTask = gfx::register_encoder_task_type({
            .label = "MP6 ray-traced lighting batch", .interopCallback = encode_batch});
        g_draw = gfx::register_draw_type({.label = "MP6 ray-traced lighting", .draw = draw});
    }
    const bool batched = batch_enabled();
    const auto candidate = std::find_if(g_jobs.begin(), g_jobs.end(), [](const Job &job) {
        // Each uniform WriteBuffer must follow its prior use on the queue.
        return job.frame != g_frame && job.available.load(std::memory_order_acquire);
    });
    if (candidate == g_jobs.end()) {
        if (shadowRequired) mp6_rt_recording_shadow_failure(camera);
        return {};
    }
    auto *job = &*candidate;
    AmbientResultRef result;
    if (ambient && mp6_enh_ambient_occlusion()) result = std::make_shared<AmbientResult>();
    job->frame = g_frame;
    job->sequence = g_sequence++;
    job->described = Job::Described::No;
    // Pushing the task can wake the worker before the replay marker is
    // recorded. Keep the caller's reference until recording is complete.
    mp6_rt_scene_retain(scene);
    job->scene.reset(scene);
    job->preserveSampleColors = scene->preserve_sample_colors != 0;
    job->separateLighting = scene->separate_lighting != 0;
    job->view = *view;
    job->masks = std::move(masks);
    job->shadows = shadows;
    job->stockShadowRequired = shadowRequired;
    job->compositeRecorded = false;
    job->visible = !aurora_frame_hidden();
    job->softShadows = shadows && mp6_shadow_soft_edges();
    job->ambient = ambient;
    job->ambientResult = result;
    job->queued = job->unobserved = job->orphan = false;
    job->keepDepth = batched && !g_pending.empty();
    job->available.store(false, std::memory_order_relaxed);
    if (batched) {
        if (!gfx::push_frame_effect_task(g_depthTask, &job, sizeof(job))) {
            release_job(*job, false);
            if (shadowRequired) mp6_rt_recording_shadow_failure(camera);
            return {};
        }
        g_pending.push_back(job);
        // Screen-space AO runs right after this call. With ray-traced AO it
        // steps aside; without, it must shade the lit color, so the composite
        // cannot wait for the other cameras.
        if (result) result->pending = true;
        if (record) mp6_fi_note_rt(view, scene, shadowRequired);
        if ((!ambient && mp6_enh_ambient_occlusion()) || g_pending.size() == Batch{}.jobs.size())
            flush_pending();
        return result;
    }
    if (!gfx::push_frame_effect_task(g_task, &job, sizeof(job))) {
        release_job(*job, false);
        if (shadowRequired) mp6_rt_recording_shadow_failure(camera);
        return {};
    }
    job->compositeRecorded = gfx::push_frame_effect_draw(g_draw, &job, sizeof(job));
    if (!job->compositeRecorded) {
        if (shadowRequired) mp6_rt_recording_shadow_failure(camera);
        return {};
    }
    if (record) mp6_fi_note_rt(view, scene, shadowRequired);
    return result;
}
} // namespace mp6::rt

extern "C" int mp6_rt_active(void) {
    return mp6_rt_lighting_active() || mp6_rt_ao_active();
}

extern "C" int mp6_rt_ao_active(void) {
    return mp6_rt_ao_enabled() && aurora::gfx::raytracing::ready();
}

extern "C" int mp6_rt_lighting_active(void) {
    return mp6::rt::g_lightingActive;
}


static int replace_stock_shadow(uint8_t required) {
    using namespace mp6::rt;
    if (!g_lightingActive) return 0;
    const int camera = mp6_fi_capture_camera_id();
    // Split-screen cameras can draw before their pane opens. No pixels can
    // lose a shadow here. Leave any earlier visible draws' requirements intact.
    if (mp6_rt_camera_empty_scissor(camera)) return 1;
    // Drawn after the camera's lighting: the stock shadow (mp6_shadow_native_active).
    if (g_shadowRequirements.lit(camera) && mp6_rt_stock_map()) {
        return 0;
    }
    if (!g_shadowRequirements.require(camera, required)) {
        mp6_rt_recording_shadow_failure(camera);
    }
    return 1;
}

extern "C" int mp6_rt_replace_authored_shadow(void) {
    return replace_stock_shadow(MP6_RT_STOCK_SHADOW_DECAL);
}

extern "C" int mp6_rt_replace_projected_shadow(void) {
    return replace_stock_shadow(MP6_RT_STOCK_SHADOW_PROJECTOR);
}

extern "C" void mp6_rt_camera_epoch_begin(int camera) {
    mp6::rt::g_shadowRequirements.epoch_begin(camera);
}

extern "C" int mp6_rt_take_shadow_requirement(int camera) {
    using namespace mp6::rt;
    return g_shadowRequirements.take(camera);
}


extern "C" void mp6_rt_recording_shadow_failure(int camera) {
    if (mp6_ft_on_frame_thread()) {
        // A frame decoded from a recording: the tick that asked is over, and
        // the game thread owns the requirements of the one being recorded.
        mp6::rt::defer_shadow_retry(camera, "lighting was unavailable while decoding");
        mp6::rt::gfx::invalidate_recording_frame_output();
        return;
    }
    if (!mp6::rt::g_shadowRequirements.reject()) return;
    if (!aurora_frame_hidden()) mp6::rt::defer_shadow_retry(camera, "lighting was unavailable while recording");
    mp6::rt::gfx::invalidate_recording_frame_output();
    mp6_fi_reject_rt_source();
}

extern "C" void mp6_rt_flush(void) {
    if (mp6_ft_noting()) return; // one job a camera there: nothing is ever queued
    mp6::rt::flush_pending();
}

extern "C" void mp6_rt_camera_configured(const Mp6AoView *view) {
    using namespace mp6::rt;
    if (mp6_ft_noting() || g_pending.empty()) return;
    uint32_t width = 0, height = 0;
    aurora::gfx::efb_size(width, height);
    if (!view || !width || !height) return flush_pending();
    const auto next = scene_rect(*view, width, height);
    for (const Job *job : g_pending) {
        if (regions_overlap(next, scene_rect(job->view, width, height))) return flush_pending();
    }
}

// A frame's end in two halves, like its begin: what decoding left queued, and
// what the tick's draw code asked for and never got.
extern "C" void mp6_rt_end_frame_decode(void) {
    mp6::rt::flush_pending();
}

extern "C" void mp6_rt_end_tick(void) {
    using namespace mp6::rt;
    const int camera = g_shadowRequirements.pending_camera();
    if (camera >= 0) mp6_rt_recording_shadow_failure(camera);
}

extern "C" void mp6_rt_end_frame(void) {
    mp6_rt_end_frame_decode();
    mp6_rt_end_tick();
}

// MP6_RT_SINGLE_DRAW=0 keeps the separate unlit material pass (A/B lever).
static constexpr bool single_draw_enabled() { return true; }

// Whether the frame being recorded was begun with a material target: the
// request made before it began (mp6_rt_begin_frame runs right after).
static bool g_materialTargetRequested = false, g_materialTargetThisFrame = false;

extern "C" void mp6_rt_prepare_pipelines(void) {
    using namespace mp6::rt;
    const bool lighting = mp6_rt_shadows_enabled() && aurora_rt_shadows_supported();
    const bool ambient = mp6_rt_ao_enabled() && native::supported();
    if (!lighting && !ambient) return;

    // These passes live outside the GX cache. Use the same factories and
    // formats as draw(), before frame recording can race their first use.
    gfx::DrawContext ctx{};
    ctx.device = gfx::device();
    ctx.colorFormat = gfx::color_format();
    ctx.depthFormat = gfx::depth_format();
    ctx.sampleCount = gfx::efb_sample_count();
    if (lighting && single_draw_enabled() && ctx.sampleCount == 1) ctx.materialFormat = gfx::MaterialFormat;
    depth_pipeline(ctx.device, ctx.sampleCount);
    const auto motion = gfx::warmup_motion_format();
    for (bool presented : {false, true}) {
        if (presented && motion == wgpu::TextureFormat::Undefined) break;
        ctx.motionFormat = presented ? motion : wgpu::TextureFormat::Undefined;
        if (lighting) composite_pipeline(ctx, ambient ? Composite::LightingAmbient : Composite::Lighting);
        if (ambient) composite_pipeline(ctx, Composite::Ambient);
    }
}

extern "C" int mp6_rt_batch_enabled(void) { return mp6::rt::batch_enabled(); }

extern "C" int mp6_rt_material_target_recorded(void) { return g_materialTargetThisFrame; }
extern "C" void mp6_rt_use_material_target(int enabled) { aurora::gfx::set_material_target(enabled != 0); }

extern "C" int mp6_rt_single_draw(void) {
    if (mp6_ft_noting()) {
        // From the recording: the frame has the target and the stream is on the EFB.
        Mp6FiScanState recorded;
        return single_draw_enabled() && g_materialTargetThisFrame && mp6_fi_scan_state(&recorded) &&
               !recorded.offscreen;
    }
    const int decoded = single_draw_enabled() && aurora::gfx::recording_material_pass();
    if (mp6_ft_verify()) {
        // The same from the game side: the frame has the target, and the
        // stream is drawing to the EFB.
        Mp6FiScanState recorded;
        if (mp6_fi_scan_state(&recorded))
            mp6_ft_check(MP6_FT_SINGLE_DRAW,
                         decoded == (single_draw_enabled() && g_materialTargetThisFrame && !recorded.offscreen));
    }
    return decoded;
}

extern "C" void mp6_rt_begin_frame_decode(void) {
    ++mp6::rt::g_frame;
    mp6::rt::g_sequence = 0;
}

extern "C" void mp6_rt_begin_frame(void) {
    mp6_rt_begin_frame_decode();
    mp6_rt_begin_tick();
}

extern "C" void mp6_rt_begin_tick(void) {
    // Relit receivers write their unlit color from their own draw into this
    // target. It takes effect on the next frame Aurora begins.
    // Aurora omits the extra color target on multisampled frames. Match
    // it when recording, including the first tick after an AA change.
    const bool singleSample = aurora::gfx::efb_sample_count() == 1;
    g_materialTargetThisFrame = singleSample && g_materialTargetRequested;
    g_materialTargetRequested = singleSample && single_draw_enabled() && mp6_rt_shadows_enabled() &&
                                aurora::gfx::raytracing::lighting_supported();
    if (mp6_ft_recorded()) {
        // The frame thread begins this tick's frames, with the target the
        // tick was drawn for (mp6_rt_use_material_target).
        g_materialTargetThisFrame = g_materialTargetRequested;
    } else {
        aurora::gfx::set_material_target(g_materialTargetRequested);
    }
    mp6::rt::g_shadowRequirements = {};
    // The game records shadow-texture binding, caster capture and receiver
    // replay together. An interop change takes effect on the next frame.
    mp6::rt::g_lightingActive = mp6_rt_shadows_enabled() && aurora::gfx::raytracing::lighting_supported() &&
        aurora_has_presented_frame() && !aurora_frame_output_recovery_pending() &&
        !aurora::gfx::recording_frame_output_recovery() &&
        mp6::rt::shadow_clock_ns() >= mp6::rt::g_shadowRetryAfterNs.load(std::memory_order_acquire) &&
        mp6::rt::g_shadowBlockedScene.load(std::memory_order_relaxed) != omcurovl;
}

extern "C" void mp6_rt_shutdown(void) {
    using namespace mp6::rt;
    g_lightingActive = false;
    g_shadowRequirements = {};
    g_shadowRetryAfterNs.store(0, std::memory_order_release);
    // Prelaunch may have populated the pipelines before any scene registered
    // a draw. Always release those device objects on a shutdown or reset.
    if (g_task != gfx::InvalidEncoderTask) {
        gfx::synchronize();
        gfx::unregister_encoder_task_type(g_task);
        gfx::unregister_encoder_task_type(g_depthTask);
        gfx::unregister_encoder_task_type(g_batchTask);
        g_depthTask = g_batchTask = gfx::InvalidEncoderTask;
        g_pending.clear();
        gfx::unregister_draw_type(g_draw);
        g_task = gfx::InvalidEncoderTask;
        g_draw = gfx::InvalidDrawType;
        for (auto &job : g_jobs) {
            release_job(job);
            job.depthUniform = job.compositeUniform = nullptr;
        }
    }
    g_awaitingComposite.clear();
    g_composites.clear();
    g_depthPipelines = {};
    g_sampleCoverage = nullptr;
    g_empty = nullptr;
    g_visibilitySampler = nullptr;
    g_compositeLayouts = {};
    for (auto &job : g_jobs) {
        std::vector<native::MaskedTriangle>().swap(job.translucentCasterTriangles);
        std::vector<uint8_t>().swap(job.geometryGroups);
    }
}
#else
extern "C" int mp6_rt_active(void) { return 0; }
extern "C" int mp6_rt_ao_active(void) { return 0; }
extern "C" int mp6_rt_lighting_active(void) { return 0; }
extern "C" void mp6_rt_begin_frame(void) {}
extern "C" void mp6_rt_begin_tick(void) {}
extern "C" void mp6_rt_begin_frame_decode(void) {}
// The frame thread's other hooks (include/mp6_frame_thread.h): nothing is ray
// traced here, so no batch, no material target and nothing to end.
extern "C" void mp6_rt_end_frame_decode(void) {}
extern "C" void mp6_rt_end_tick(void) {}
extern "C" int mp6_rt_batch_enabled(void) { return 0; }
extern "C" int mp6_rt_material_target_recorded(void) { return 0; }
extern "C" void mp6_rt_use_material_target(int enabled) { (void)enabled; }
extern "C" void mp6_rt_shutdown(void) {}
#endif
