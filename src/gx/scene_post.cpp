/* Optional camera effects: depth of field and motion blur.
 *
 * Both run at the end of each Hu3D camera, at the point ambient occlusion
 * shades (src/hsf/mp6_ambient_occlusion.c), so they blur the 3D scene and
 * never the sprites, text and windows the game draws after it. They work on
 * the EFB at render resolution, before any upscaler; bloom and HDR run after
 * it, in the present pass (third_party/aurora/lib/webgpu/post.cpp).
 *
 * - Depth of field softens what lies well beyond the camera's target (the
 *   distance between Hu3DCamera's position and target), never what is in
 *   front of it, so the player, the dice and close-up effects stay sharp.
 * - Motion blur streaks each pixel along its motion since the previous
 *   presented frame, from the motion vectors Aurora writes for the upscalers
 *   (aurora_set_motion_vectors). The streak covers half of that motion (a
 *   180 degree shutter), so it shrinks as the frame rate rises. Single-sample
 *   EFB only: with MSAA the frame has no motion target and nothing blurs.
 *
 * Public Aurora API only. All WebGPU work runs on Aurora's render worker. */
#include "mp6_frame_thread.h"
#include <aurora/gfx.hpp>
#include <aurora/draw_count.hpp>
#include <aurora/aurora.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#include <chrono>
#include <unordered_map>
#include "mp6_display.h"
extern "C" int omcurovl; /* game/objmain.c */
#include "mp6_ambient_occlusion.h"
#include "mp6_enhancements.h"
#include "mp6_scene_post.h"
#include "mp6_perf.h"
#include "mp6_boot.h"
#include "mp6_raytracing.h"
#include "mp6_host_section.h"

#ifdef _WIN32
#include "../../third_party/aurora/lib/webgpu/gpu.hpp"

extern "C" int mp6_surface_uses_fifo(void)
{
    return aurora::webgpu::g_graphicsConfig.surfaceConfiguration.presentMode == wgpu::PresentMode::Fifo;
}
#endif

namespace {
using namespace aurora;

struct Params {
    float projection[4]; /* tan(fov/2), aspect, near, far */
    float viewport[4];
    float scissor[4];
    float depth[4];      /* GX min, max, reversed Z, focus distance */
    float fx[4];         /* DoF radius (pixels), motion shutter, motion cap (pixels), flags */
    float size[4];       /* target width, height, 1/width, 1/height */
};
static_assert(sizeof(Params) == 96);

constexpr float FlagDepthOfField = 1.f;
constexpr float FlagMotionBlur = 2.f;
constexpr float DepthOfFieldRadius = 0.0045f; // fraction of the render target height

constexpr const char *kShader = R"wgsl(
struct Params {
    projection: vec4f,
    viewport: vec4f,
    scissor: vec4f,
    depth: vec4f,
    fx: vec4f,
    size: vec4f,
};
@group(0) @binding(0) var<uniform> p: Params;
@group(0) @binding(1) var color: texture_2d<f32>;
@group(0) @binding(2) var sceneDepth: texture_2d<f32>;
@group(0) @binding(3) var motion: texture_2d<f32>;
@group(0) @binding(4) var linearClamp: sampler;

@vertex fn vs_main(@builtin(vertex_index) i: u32) -> @builtin(position) vec4f {
    let xy = array<vec2f, 3>(vec2f(-1, 1), vec2f(-1, -3), vec2f(3, 1));
    return vec4f(xy[i], 0, 1);
}

fn inside(uv: vec2f) -> bool {
    let lo = max(p.viewport.xy, p.scissor.xy);
    let hi = min(p.viewport.xy + p.viewport.zw, p.scissor.xy + p.scissor.zw);
    return all(uv >= lo) && all(uv < hi);
}

// Clamped to the camera's own rectangle: neighbouring cameras (split screens,
// picture-in-picture) never bleed into each other.
fn clamp_uv(uv: vec2f) -> vec2f {
    let lo = max(p.viewport.xy, p.scissor.xy) + p.size.zw * 0.5;
    let hi = min(p.viewport.xy + p.viewport.zw, p.scissor.xy + p.scissor.zw) - p.size.zw * 0.5;
    return clamp(uv, lo, max(lo, hi));
}

fn tap(uv: vec2f) -> vec3f {
    return textureSampleLevel(color, linearClamp, clamp_uv(uv), 0.0).rgb;
}

// View distance of the surface at uv; the far plane where nothing was drawn.
fn view_distance(uv: vec2f) -> f32 {
    let at = clamp(vec2i(uv * p.size.xy), vec2i(0), vec2i(p.size.xy) - 1);
    let raw = textureLoad(sceneDepth, at, 0).r;
    let forward = select(raw, 1.0 - raw, p.depth.z > 0.5);
    let d = clamp((forward - p.depth.x) / max(p.depth.y - p.depth.x, 1e-6), 0.0, 1.0);
    let n = p.projection.z;
    let f = p.projection.w;
    return n * f / max(f - d * (f - n), 1e-6);
}

// Circle of confusion in pixels: zero up to three times the focus distance,
// growing to the full radius at twelve times it. The focus is where the camera
// aims, and a chase camera aims at the player while the course, obstacles and
// scenery the player reads sit a few focus lengths behind; only the far
// background blurs. Nearer surfaces stay sharp.
fn coc(uv: vec2f) -> f32 {
    let focus = p.depth.w;
    let z = view_distance(uv);
    return p.fx.x * smoothstep(focus * 3.0, focus * 12.0, z);
}

fn depth_of_field(uv: vec2f, center: vec3f, radius: f32) -> vec3f {
    if (radius < 0.5) {
        return center;
    }
    // Golden-angle spiral. A sample counts only as far as its own blur reaches
    // this pixel, so a sharp foreground does not smear over the background.
    var sum = center;
    var weight = 1.0;
    let count = 20;
    for (var i = 1; i <= count; i++) {
        let r = sqrt(f32(i) / f32(count)) * radius;
        let a = f32(i) * 2.39996323;
        let offset = vec2f(cos(a), sin(a)) * r;
        let suv = uv + offset * p.size.zw;
        let w = clamp(coc(suv) - r + 1.0, 0.0, 1.0);
        sum += tap(suv) * w;
        weight += w;
    }
    return sum / weight;
}

// Previous minus current position, in UV: the pixel came from there.
fn motion_travel(pixel: vec2f) -> vec2f {
    let at = clamp(vec2i(pixel), vec2i(0), vec2i(textureDimensions(motion)) - 1);
    return textureLoad(motion, at, 0).xy * p.fx.y;
}

fn motion_blur(uv: vec2f, base: vec3f, moved: vec2f) -> vec3f {
    var travel = moved;
    let pixels = length(travel * p.size.xy);
    if (pixels < 0.75) {
        return base;
    }
    if (pixels > p.fx.z) {
        travel *= p.fx.z / pixels;
    }
    // Centred on the pixel: half the streak behind it, half ahead.
    var sum = base;
    let count = 8;
    for (var i = 0; i < count; i++) {
        let t = (f32(i) + 0.5) / f32(count) - 0.5;
        sum += tap(uv + travel * t);
    }
    return sum / f32(count + 1);
}

@fragment fn fs_main(@builtin(position) pixel: vec4f) -> @location(0) vec4f {
    let uv = pixel.xy * p.size.zw;
    if (!inside(uv)) {
        discard;
    }
    let flags = u32(p.fx.w);
    var radius = 0.0;
    if ((flags & 1u) != 0u) {
        radius = coc(uv);
    }
    var travel = vec2f(0.0);
    if ((flags & 2u) != 0u) {
        travel = motion_travel(pixel.xy);
    }
    // A pixel neither effect changes is already in the target, which this
    // draw writes only the colour of: leave it. On a tile GPU the pass often
    // runs straight to memory, where writing the whole picture back costs
    // more than the blur.
    let unchanged = radius < 0.5 && length(travel * p.size.xy) < 0.75;
)wgsl"
R"wgsl(
    if (unchanged) { discard; }
)wgsl"
R"wgsl(
    let center = textureLoad(color, vec2i(pixel.xy), 0).rgb;
    var c = center;
    if ((flags & 1u) != 0u) {
        c = depth_of_field(uv, center, radius);
    }
    if ((flags & 2u) != 0u) {
        c = motion_blur(uv, c, travel);
    }
    return vec4f(c, 1.0);
}
)wgsl";

/* A camera-end request: recorded on the game thread, encoded on the render
 * worker. The slot is freed by its composite draw (or reclaimed once its
 * frame is long gone, if the draw never ran). */
struct PixelRegion {
    uint32_t x, y, width, height;
};

struct Job {
    PixelRegion region{};
    uint32_t targetWidth = 0, targetHeight = 0;
    std::atomic<bool> available{true};
    uint64_t frame = UINT64_MAX; /* game thread only */
    Params params{};
    gfx::Range uniform;
    wgpu::TextureView color, depth;
    bool motionWanted = false;
    wgpu::Texture motionCopy; /* render worker */
    wgpu::TextureView motionView;
};
std::array<Job, 32> g_jobs;

/* Screen areas (viewport within scissor, normalised) already given camera
 * effects this frame. Only the first 3D camera to draw an area is the world:
 * the cameras after it (board dice and items after a depth clear, the host
 * and other characters shown over dialogs, 3D parts of the HUD) draw on top
 * of a finished picture, and their depth says nothing about it. Running the
 * effects for them again read the cleared depth as "far away" and blurred
 * the whole screen, HUD included, or focused on the overlay. Split-screen
 * cameras do not overlap, so each still gets its own pass. */
struct Area {
    float left, top, right, bottom;
};
std::vector<Area> g_done;
std::vector<Area> t_done; // claimed by a tick that only records (game thread)

Area area_of(const Mp6AoView &view) {
    return {std::max(view.viewport[0], view.scissor[0]), std::max(view.viewport[1], view.scissor[1]),
            std::min(view.viewport[0] + view.viewport[2], view.scissor[0] + view.scissor[2]),
            std::min(view.viewport[1] + view.viewport[3], view.scissor[1] + view.scissor[3])};
}

PixelRegion pixel_region(const Area &area, uint32_t width, uint32_t height) {
    if (!std::isfinite(area.left) || !std::isfinite(area.top) ||
        !std::isfinite(area.right) || !std::isfinite(area.bottom)) {
        return {0, 0, width, height};
    }
    // Keep the shader's discard authoritative at fractional boundaries. This
    // extra pixel margin covers both directions of center/UV rounding.
    const auto begin = [](float u, uint32_t extent) {
        return uint32_t(std::clamp(std::floor(u * float(extent)) - 2.f, 0.f, float(extent)));
    };
    const auto end = [](float u, uint32_t extent) {
        return uint32_t(std::clamp(std::ceil(u * float(extent)) + 2.f, 0.f, float(extent)));
    };
    const uint32_t x = begin(area.left, width), y = begin(area.top, height);
    return {x, y, end(area.right, width) - x, end(area.bottom, height) - y};
}

bool overlaps_done(const Area &a) {
    for (const auto &d : g_done) {
        if (std::min(a.right, d.right) > std::max(a.left, d.left) + 1e-4f &&
            std::min(a.bottom, d.bottom) > std::max(a.top, d.top) + 1e-4f)
            return true;
    }
    return false;
}

gfx::DrawTypeId g_drawType = gfx::InvalidDrawType;
gfx::EncoderTaskId g_taskType = gfx::InvalidEncoderTask;

/* Render worker. */
wgpu::BindGroupLayout g_layout;
wgpu::ShaderModule g_module;
wgpu::Sampler g_sampler;
wgpu::Texture g_blankDepthTexture, g_blankMotionTexture;
wgpu::TextureView g_blankDepth, g_blankMotion;
struct PipelineEntry {
    wgpu::TextureFormat color, depth, motion, material;
    uint32_t samples;
    wgpu::RenderPipeline pipeline;
};
std::vector<PipelineEntry> g_pipelines;
void warn(const char *) {}

Job &payload_job(const void *payload) {
    Job *job;
    std::memcpy(&job, payload, sizeof(job));
    return *job;
}

wgpu::Texture blank_texture(const wgpu::Device &device, wgpu::TextureFormat format, const char *label) {
    const wgpu::TextureDescriptor desc{
        .label = label,
        .usage = wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::CopyDst,
        .size = {1, 1, 1},
        .format = format,
    };
    return device.CreateTexture(&desc);
}

void init_worker(const wgpu::Device &device) {
    if (g_layout) return;
    const std::array entries{
        wgpu::BindGroupLayoutEntry{
            .binding = 0, .visibility = wgpu::ShaderStage::Fragment,
            .buffer = {.type = wgpu::BufferBindingType::Uniform, .minBindingSize = sizeof(Params)}},
        wgpu::BindGroupLayoutEntry{
            .binding = 1, .visibility = wgpu::ShaderStage::Fragment,
            .texture = {.sampleType = wgpu::TextureSampleType::Float, .viewDimension = wgpu::TextureViewDimension::e2D}},
        wgpu::BindGroupLayoutEntry{
            .binding = 2, .visibility = wgpu::ShaderStage::Fragment,
            .texture = {.sampleType = wgpu::TextureSampleType::UnfilterableFloat,
                        .viewDimension = wgpu::TextureViewDimension::e2D}},
        wgpu::BindGroupLayoutEntry{
            .binding = 3, .visibility = wgpu::ShaderStage::Fragment,
            .texture = {.sampleType = wgpu::TextureSampleType::UnfilterableFloat,
                        .viewDimension = wgpu::TextureViewDimension::e2D}},
        wgpu::BindGroupLayoutEntry{
            .binding = 4, .visibility = wgpu::ShaderStage::Fragment,
            .sampler = {.type = wgpu::SamplerBindingType::Filtering}},
    };
    const wgpu::BindGroupLayoutDescriptor layoutDesc{.entryCount = entries.size(), .entries = entries.data()};
    g_layout = device.CreateBindGroupLayout(&layoutDesc);
    const wgpu::ShaderSourceWGSL source{wgpu::ShaderSourceWGSL::Init{.code = kShader}};
    const wgpu::ShaderModuleDescriptor moduleDesc{.nextInChain = &source, .label = "MP6 camera effects"};
    g_module = device.CreateShaderModule(&moduleDesc);
    const wgpu::SamplerDescriptor samplerDesc{
        .label = "MP6 camera effects",
        .addressModeU = wgpu::AddressMode::ClampToEdge,
        .addressModeV = wgpu::AddressMode::ClampToEdge,
        .magFilter = wgpu::FilterMode::Linear,
        .minFilter = wgpu::FilterMode::Linear,
    };
    g_sampler = device.CreateSampler(&samplerDesc);
    g_blankDepthTexture = blank_texture(device, wgpu::TextureFormat::R32Float, "MP6 camera effects: no depth");
    g_blankDepth = g_blankDepthTexture.CreateView();
    g_blankMotionTexture = blank_texture(device, wgpu::TextureFormat::RG16Float, "MP6 camera effects: no motion");
    g_blankMotion = g_blankMotionTexture.CreateView();
    // Zero motion; depth 0 is never read (DoF is off whenever it is bound).
    const std::array<uint16_t, 2> zero{0, 0};
    const wgpu::TexelCopyTextureInfo dst{.texture = g_blankMotionTexture};
    const wgpu::TexelCopyBufferLayout layout{.bytesPerRow = 4, .rowsPerImage = 1};
    const wgpu::Extent3D size{1, 1, 1};
    gfx::queue().WriteTexture(&dst, zero.data(), sizeof(zero), &layout, &size);
}

const wgpu::RenderPipeline &pipeline_for(const gfx::DrawContext &ctx) {
    for (const auto &entry : g_pipelines) {
        if (entry.color == ctx.colorFormat && entry.depth == ctx.depthFormat && entry.motion == ctx.motionFormat &&
            entry.material == ctx.materialFormat && entry.samples == ctx.sampleCount)
            return entry.pipeline;
    }
    const wgpu::PipelineLayoutDescriptor layoutDesc{.bindGroupLayoutCount = 1, .bindGroupLayouts = &g_layout};
    const auto layout = ctx.device.CreatePipelineLayout(&layoutDesc);
    // Colour only: the scene's alpha, depth, stencil and motion stay as drawn.
    std::array<wgpu::ColorTargetState, 3> targets{
        wgpu::ColorTargetState{
            .format = ctx.colorFormat,
            .writeMask = wgpu::ColorWriteMask::Red | wgpu::ColorWriteMask::Green | wgpu::ColorWriteMask::Blue},
    };
    const uint32_t targetCount = gfx::append_pass_targets(ctx, targets, 1);
    const wgpu::FragmentState fragment{
        .module = g_module, .entryPoint = "fs_main", .targetCount = targetCount, .targets = targets.data()};
    wgpu::DepthStencilState depthState{};
    depthState.format = ctx.depthFormat;
    depthState.depthWriteEnabled = false;
    depthState.depthCompare = wgpu::CompareFunction::Always;
    depthState.stencilReadMask = 0;
    depthState.stencilWriteMask = 0;
    const wgpu::RenderPipelineDescriptor desc{
        .label = "MP6 camera effects",
        .layout = layout,
        .vertex = {.module = g_module, .entryPoint = "vs_main"},
        .primitive = {.topology = wgpu::PrimitiveTopology::TriangleList},
        .depthStencil = ctx.depthFormat != wgpu::TextureFormat::Undefined ? &depthState : nullptr,
        .multisample = {.count = ctx.sampleCount},
        .fragment = &fragment,
    };
    g_pipelines.push_back({ctx.colorFormat, ctx.depthFormat, ctx.motionFormat, ctx.materialFormat, ctx.sampleCount,
                           ctx.device.CreateRenderPipeline(&desc)});
    return g_pipelines.back().pipeline;
}

/* Between EFB passes: keep a copy of the motion the scene drew so far. While
 * the EFB passes after this one still write the motion target, the composite
 * cannot sample it directly; once none does (motionFinal), it reads it as is. */
void copy_motion(const gfx::EncoderTaskContext &ctx, const wgpu::CommandEncoder &encoder, const void *payload,
                 size_t, void *) {
    auto &job = payload_job(payload);
    if (!ctx.motion) return;
    constexpr bool alwaysCopy = false;
    if (ctx.motionFinal && !alwaysCopy) {
        job.motionView = ctx.motion.CreateView();
        return;
    }
    const uint32_t width = ctx.motion.GetWidth(), height = ctx.motion.GetHeight();
    if (!job.motionCopy || job.motionCopy.GetWidth() != width || job.motionCopy.GetHeight() != height ||
        job.motionCopy.GetFormat() != ctx.motion.GetFormat()) {
        const wgpu::TextureDescriptor desc{
            .label = "MP6 camera effects: motion",
            .usage = wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::CopyDst,
            .size = {width, height, 1},
            .format = ctx.motion.GetFormat(),
        };
        job.motionCopy = ctx.device.CreateTexture(&desc);
    }
    // Motion is loaded only at the output pixel; no neighbourhood is needed.
    const PixelRegion region = width == job.targetWidth && height == job.targetHeight
                                 ? job.region : PixelRegion{0, 0, width, height};
    if (!region.width || !region.height) return;
    const wgpu::Origin3D origin{region.x, region.y, 0};
    const wgpu::TexelCopyTextureInfo src{.texture = ctx.motion, .origin = origin};
    const wgpu::TexelCopyTextureInfo dst{.texture = job.motionCopy, .origin = origin};
    const wgpu::Extent3D size{region.width, region.height, 1};
    encoder.CopyTextureToTexture(&src, &dst, &size);
    job.motionView = job.motionCopy.CreateView();
}

void composite(const gfx::DrawContext &ctx, const wgpu::RenderPassEncoder &pass, const void *payload, size_t,
               void *) {
    auto &job = payload_job(payload);
    init_worker(ctx.device);
    // Without a motion copy (MSAA, or the task was rejected) the blank motion
    // texture reads as still, and motion blur leaves every pixel alone.
    const bool motion = job.motionWanted && job.motionView;
    const PixelRegion region = ctx.targetWidth == job.targetWidth && ctx.targetHeight == job.targetHeight
                                 ? job.region : PixelRegion{0, 0, ctx.targetWidth, ctx.targetHeight};
    if (job.params.fx[3] != 0.f && job.color && job.uniform.size != 0 && region.width && region.height) {
        const std::array entries{
            wgpu::BindGroupEntry{.binding = 0, .buffer = ctx.uniformBuffer, .offset = job.uniform.offset,
                                 .size = sizeof(Params)},
            wgpu::BindGroupEntry{.binding = 1, .textureView = job.color},
            wgpu::BindGroupEntry{.binding = 2, .textureView = job.depth ? job.depth : g_blankDepth},
            wgpu::BindGroupEntry{.binding = 3, .textureView = motion ? job.motionView : g_blankMotion},
            wgpu::BindGroupEntry{.binding = 4, .sampler = g_sampler},
        };
        const wgpu::BindGroupDescriptor desc{.layout = g_layout, .entryCount = entries.size(), .entries = entries.data()};
        const auto bindings = ctx.device.CreateBindGroup(&desc);
        pass.SetViewport(0, 0, float(ctx.targetWidth), float(ctx.targetHeight), 0, 1);
        pass.SetScissorRect(region.x, region.y, region.width, region.height);
        pass.SetPipeline(pipeline_for(ctx));
        pass.SetBindGroup(0, bindings);
        aurora::gfx::draw(pass, 3);
    }
    job.color = nullptr;
    job.depth = nullptr;
    job.motionView = nullptr;
    job.available.store(true, std::memory_order_release);
}
} // namespace

extern "C" const char *mp6_event_ovl_name(long ovlNo);

/* Depth of field belongs to places: the boards (w01dll...) and the minigames
 * (m601dll...). Menus, results, the bus and other screens are built from 3D
 * models too, but they are flat cards laid out as a picture; blurring the ones
 * behind the characters only smears the menu. Motion blur stays everywhere:
 * a still menu has no motion to blur. */
// The tick asks about the scene now loaded; a replay shows the tick's frame
// again and takes the tick's answer (the game may already be loading another).
static bool g_dofScene = false;
static bool depth_of_field_scene(bool tick) {
    if (!tick) return g_dofScene;
    const char *name = mp6_event_ovl_name(omcurovl);
    const auto digit = [](char c) { return c >= '0' && c <= '9'; };
    g_dofScene = name != nullptr &&
                 ((name[0] == 'w' && digit(name[1]) && digit(name[2])) ||
                  (name[0] == 'm' && digit(name[1]) && digit(name[2]) && digit(name[3])));
    return g_dofScene;
}

/* Depth of field focuses on the camera's target, so the target has to be a
 * place in the scene. A camera aimed by direction has none: the C++ minigame
 * framework turns a position and a rotation into a target one unit in front
 * of the eye, Clean Team does the same for its two panes, and m603's photo
 * views aim at a point on their near plane. A target within twice the near
 * plane says which way the camera looks, not how far away its subject is;
 * focusing there blurred the whole picture (m603, m645, m654, m681). Such a
 * camera gets no depth of field. */
static bool has_subject(const Mp6AoView &view) {
    return view.focus > view.projection[2] * 2.f;
}

/* The camera's screen area, when its view is usable and no camera has had
 * the effects there yet this frame. */
static bool unclaimed_area(const Mp6AoView &view, Area &area) {
    for (float value : view.projection) if (!std::isfinite(value) || value <= 0) return false;
    if (view.projection[3] <= view.projection[2] || view.viewport[2] <= 0 || view.viewport[3] <= 0 ||
        view.depthRange[1] <= view.depthRange[0])
        return false;
    area = area_of(view);
    return area.right > area.left && area.bottom > area.top && !overlaps_done(area);
}

// The same question while a tick only records: against the areas the tick's
// own draw code has claimed so far (t_done), which decoding never touches.
static bool unclaimed_area_recording(const Mp6AoView &view, Area &area) {
    for (float value : view.projection) if (!std::isfinite(value) || value <= 0) return false;
    if (view.projection[3] <= view.projection[2] || view.viewport[2] <= 0 || view.viewport[3] <= 0 ||
        view.depthRange[1] <= view.depthRange[0])
        return false;
    area = area_of(view);
    if (!(area.right > area.left && area.bottom > area.top)) return false;
    for (const Area &done : t_done)
        if (area.left < done.right && done.left < area.right && area.top < done.bottom && done.top < area.bottom)
            return false;
    return true;
}



#ifndef __ANDROID__
/* Effect governor. When the frames shown fall short of the display's
 * refresh, the effects step down to lighter forms, one level per reading. The
 * player's settings stay as chosen. Level 1 drops motion blur (on an S22+ at
 * 2340x1080 its motion target, copies and taps took ~3 of a frame's 8.3 ms),
 * 2 also bloom, 3 also depth of field. Only while the GPU holds the frames
 * up (see gpuBound below). A step that does not raise the frame rate by 5%
 * is undone and steps down rest for 30 s: something else limits the frame
 * then. Readings are two seconds long. Ten seconds at 97% steps back up; a step up that drops
 * the frame rate again is undone and the next one waits three times longer
 * (up to two minutes), so effects do not come and go. Each scene keeps the
 * level it settled on. On by default on the web, optional on desktop. */
namespace {
constexpr int GovernorLevels = 3;
std::atomic<int> g_governorLevel{0};

bool governor_enabled() {
    static const int on = [] {
        const char *env = std::getenv("MP6_EFFECT_GOVERNOR");
        if (env != nullptr && env[0] != '\0') return env[0] == '1' ? 1 : 0;
#ifdef __EMSCRIPTEN__
        return 1;
#else
        return 0;
#endif
    }();
    return on != 0;
}

int governed_motion_blur() { return mp6_enh_motion_blur() && g_governorLevel.load(std::memory_order_relaxed) < 1; }
// The bloom level (1 Subtle, 2 Strong), not just whether it is on.
int governed_bloom() { return g_governorLevel.load(std::memory_order_relaxed) < 2 ? mp6_enh_bloom() : 0; }
int governed_depth_of_field() { return mp6_enh_depth_of_field() && g_governorLevel.load(std::memory_order_relaxed) < 3; }

/* The effects this level would still drop: a level above what the settings
 * turn on has nothing left to gain. */
int governor_ceiling() {
    if (mp6_enh_depth_of_field()) return 3;
    if (mp6_enh_bloom()) return 2;
    if (mp6_enh_motion_blur()) return 1;
    return 0;
}

/* Whether a level drops an effect the settings have on. A level that drops
 * nothing must not be a step of its own: it cannot change the frame rate, so
 * its reading was noise, and a reading 5% up by chance let the next step turn
 * bloom off for a gain that was never measured. */
bool governor_level_drops(int level) {
    switch (level) {
    case 1: return mp6_enh_motion_blur() != 0;
    case 2: return mp6_enh_bloom() != 0;
    case 3: return mp6_enh_depth_of_field() != 0;
    default: return false;
    }
}

/* The next level down (lighter) or up (fuller) that changes the picture. */
int governor_level_after(int level) {
    for (int l = level + 1; l <= GovernorLevels; ++l)
        if (governor_level_drops(l)) return l;
    return level;
}
int governor_level_before(int level) {
    for (int l = level - 1; l > 0; --l)
        if (governor_level_drops(l)) return l;
    return 0;
}
} // namespace

extern "C" void mp6_effect_governor_tick(void) {
    using Clock = std::chrono::steady_clock;
    static Clock::time_point start = Clock::now();
    static uint64_t presentedBase = 0, refusedBase = 0;
    static double target = 0.0, beforeStep = 0.0, beforeUp = 0.0;
    static int hold = 0, good = 0, upWait = 5, settle = 0; // in readings
    // How long steps down rest after one that gained nothing: 30 s, then four
    // times longer each time (up to half an hour) and carried into the next
    // scene, until a step does gain. Where the GPU's own clock governor takes
    // up whatever an effect frees (a MediaTek tablet: frames take ~6 ms at any
    // load), every trial is two seconds of a missing effect for nothing.
    static int rest = 0;
    static long scene = -1;
    static std::unordered_map<long, int> sceneLevel;
    if (!governor_enabled()) {
        g_governorLevel.store(0, std::memory_order_relaxed);
        return;
    }
    if (omcurovl != scene) {
        // Another scene: start from the level it settled on before.
        if (scene >= 0) sceneLevel[scene] = g_governorLevel.load(std::memory_order_relaxed);
        scene = omcurovl;
        const auto it = sceneLevel.find(scene);
        g_governorLevel.store(it != sceneLevel.end() ? it->second : 0, std::memory_order_relaxed);
        beforeStep = beforeUp = 0.0;
        good = 0;
        hold = rest;
        upWait = 5;
        // A scene's first seconds load models and build shaders: no step
        // from those (a board stepped down at 32 frames a second while loading).
        settle = 3;
        start = Clock::now();
        presentedBase = aurora_presented_frames();
        return;
    }
    // Two seconds a reading: one second of a phone's frame rate swings too
    // far for a 5% gain to mean anything.
    const double seconds = std::chrono::duration<double>(Clock::now() - start).count();
    if (seconds < 2.0) return;
    const uint64_t presented = aurora_presented_frames();
    const double fps = double(presented - presentedBase) / seconds;
    presentedBase = presented;
    // The GPU holds the frames up when in-between frames are refused for want
    // of a frame slot or an upload buffer it has not handed back (a phone with
    // camera effects: 100+ a second). Without such refusals something else
    // limits the frame, and lighter effects would gain nothing. A tick that
    // shows its own frame (no frame thread) has no such count.
    uint32_t refusedNow[3];
    aurora_replay_refusals(refusedNow);
    const uint64_t refused = uint64_t(refusedNow[0]) + refusedNow[1] + refusedNow[2];
    const bool gpuBound = !mp6_ft_active() || double(refused - refusedBase) / seconds >= 20.0;
    refusedBase = refused;
    start = Clock::now();
    if (target == 0.0) {
        Mp6DisplayInfo display{};
        const int hz = mp6_display_info_get(&display) && display.refreshHz > 0 ? display.refreshHz : 60;
        target = hz < 30 ? 30 : hz > 240 ? 240 : hz;
    }
    const int level = g_governorLevel.load(std::memory_order_relaxed);
    const int ceiling = governor_ceiling();
    struct Report {
        int from;
        double fps, target;
        ~Report() {
            const int to = g_governorLevel.load(std::memory_order_relaxed);
            if (to != from) {
                std::fprintf(stderr, "[MP6-EFFECTS] governor level %d -> %d (%.1f of %.0f frames a second, scene %ld)\n",
                             from, to, fps, target, long(omcurovl));
                // In a diagnostic too: the log keeps only its last minute.
                if (mp6_perf_on)
                    mp6_perf_line("Y %ld %d %d %d %d", mp6_tick_count, from, to, int(fps * 10.0), int(target));
            }
        }
    } report{level, fps, target};
    if (hold) --hold;
    if (settle > 0) {
        --settle;
        good = 0;
    } else if (fps < std::min(target * 0.5, 30.0)) {
        good = 0; // loading, or in the background
    } else if (beforeStep > 0.0) {
        if (fps < beforeStep * 1.05 && fps < target * 0.97) {
            g_governorLevel.store(governor_level_before(level), std::memory_order_relaxed);
            rest = rest ? std::min(rest * 4, 900) : 15;
            hold = rest;
        } else {
            rest = 0;
        }
        beforeStep = 0.0;
    } else if (beforeUp > 0.0) {
        if (fps < target * 0.92) {
            g_governorLevel.store(governor_level_after(level), std::memory_order_relaxed);
            upWait = std::min(upWait * 3, 60);
        }
        beforeUp = 0.0;
        good = 0;
    } else if (!hold && gpuBound && fps < target * 0.92 && level < ceiling) {
        g_governorLevel.store(governor_level_after(level), std::memory_order_relaxed);
        beforeStep = fps;
        good = 0;
    } else if (fps >= target * 0.97 && level > 0) {
        if (++good >= upWait) {
            g_governorLevel.store(governor_level_before(level), std::memory_order_relaxed);
            beforeUp = fps;
            good = 0;
        }
    } else {
        good = 0;
    }
}

extern "C" int mp6_effect_governor_level(void) { return g_governorLevel.load(std::memory_order_relaxed); }
#else
// Keep the selected Android effects even during a slow frame or scene change.
namespace {
int governed_motion_blur() { return mp6_enh_motion_blur(); }
int governed_bloom() { return mp6_enh_bloom(); }
int governed_depth_of_field() { return mp6_enh_depth_of_field(); }
} // namespace
extern "C" void mp6_effect_governor_tick(void) {}
extern "C" int mp6_effect_governor_level(void) { return 0; }
#endif

// The frame's motion vectors reach back to the frame drawn before it, which
// with a held tick frame (Unlocked FPS) is not the frame shown before it: the
// scale turns them into the motion since the one that is.
static float g_motionScale = 1.0f;

extern "C" void mp6_scene_post_motion_scale(float scale) { g_motionScale = scale; }

extern "C" int mp6_scene_post_active(void) {
    return mp6_enh_camera_effects() != MP6_ENH_CAMERA_OFF;
}

extern "C" int mp6_scene_post_reads_depth(const Mp6AoView *view) {
    Area area;
    return view && governed_depth_of_field() && depth_of_field_scene(true) && has_subject(*view) &&
           (mp6_ft_noting() ? unclaimed_area_recording(*view, area) : unclaimed_area(*view, area));
}

extern "C" void mp6_scene_post_begin_tick(void) {
    t_done.clear();
}

extern "C" void mp6_scene_post_begin_frame(void) {
    mp6_scene_post_begin_tick();
    mp6_scene_post_begin_frame_decode();
}

extern "C" void mp6_scene_post_begin_frame_decode(void) {
    g_done.clear();
    aurora_set_bloom(governed_bloom());
    aurora_set_motion_vectors(governed_motion_blur());
    extern int mp6_launcher_cfg_hdr(void);
    aurora_set_hdr(mp6_launcher_cfg_hdr() > 0);
    // A hidden frame can drop all four views. Retire their snapshots
    // even when the corresponding composite callback never ran.
    const auto retired = gfx::retired_frame_id();
    for (auto &job : g_jobs) {
        if (job.frame > retired || job.available.load(std::memory_order_acquire)) continue;
        job.color = job.depth = job.motionView = nullptr;
        job.available.store(true, std::memory_order_release);
    }
}

// The frame decoded from a recording claims its areas as each effect is run.
extern "C" void mp6_scene_post_begin_decode(void) { g_done.clear(); }

extern "C" void mp6_scene_post_apply(const Mp6AoView *view, int noteMarker) {
    int dof = governed_depth_of_field() && depth_of_field_scene(noteMarker != 0);
    int blur = governed_motion_blur();
    Area area;
    if (mp6_ft_noting()) {
        // Record the effect where the tick asked for it; it runs at the marker.
        if ((!dof && !blur) || !view || !unclaimed_area_recording(*view, area)) return;
        t_done.push_back(area);
        if (!has_subject(*view)) dof = 0;
        if (dof || blur) mp6_fi_note_post(view);
        return;
    }
    if ((!dof && !blur) || !view || !unclaimed_area(*view, area)) return;
    mp6_rt_flush(); // the effect reads this camera's lit color
    constexpr bool showMotion = false;
    constexpr bool writeAll = false;
    g_done.push_back(area);
    // A camera that covers the whole screen is the last to get the effects
    // this frame (every later area overlaps it): nothing after it reads motion.
    const bool wholeScreen = area.left <= 1e-4f && area.top <= 1e-4f && area.right >= 1.f - 1e-4f &&
                             area.bottom >= 1.f - 1e-4f;
    // Without a subject the camera is still the world of its area: the
    // cameras drawn over it are not blurred in its place.
    if (!has_subject(*view)) dof = 0;
    if (!dof && !blur) return;
    // MSAA has no motion target. Skip the empty blur on a full-screen
    // camera. Keep pane draws: omitting them can change the rounding of
    // multisample edges where split-screen cameras meet (m650).
    const bool msaaBlur = blur && gfx::sample_count() > 1;
    if (msaaBlur && wholeScreen && !showMotion && !writeAll) {
        blur = 0;
        if (!dof) {
            // Preserve the camera boundary and replay marker, without
            // resolving the color or taking a snapshot.
            gfx::ResolvedTargets unused;
            if (gfx::resolve_frame_effect({.color = false}, unused) && noteMarker) mp6_fi_note_post(view);
            return;
        }
    }
    if (g_drawType == gfx::InvalidDrawType) {
        // Depth compare Always, no depth write: it leaves the depth attachment alone.
        g_drawType = gfx::register_draw_type({.label = "MP6 camera effects", .draw = composite, .depthFree = true});
        g_taskType = gfx::register_encoder_task_type(
            {.label = "MP6 camera effects: motion", .callback = copy_motion, .skipWhenHidden = true});
    }
    Job *job = nullptr;
    const auto frame = gfx::recording_frame_id();
    for (auto &candidate : g_jobs) {
        if (candidate.frame != frame && candidate.available.load(std::memory_order_acquire)) {
            job = &candidate;
            break;
        }
    }
    if (!job) { warn("job slots exhausted"); return; }

    gfx::ResolvedTargets targets;
    // Keep the DoF depth halo outside the pane while clamping colour to it.
    const gfx::ResolveRegion region{area.left, area.top, area.right, area.bottom,
                                    dof ? DepthOfFieldRadius : 0.f};
    constexpr bool keepMotion = false;
    if (!gfx::resolve_frame_effect({.color = true, .depth = dof != 0, .lastMotionRead = wholeScreen && !keepMotion},
                                   targets, &region) ||
        !targets.color) {
        warn("scene snapshot rejected");
        return;
    }
    // resolve_pass drained GX: this is the boundary interpolated frames replay
    // the effects at. Their own boundary, not ambient occlusion's: the depth
    // of translucent surfaces is drawn between the two.
    if (noteMarker) mp6_fi_note_post(view);
    job->available.store(false, std::memory_order_relaxed);
    job->frame = frame;
    job->color = targets.color;
    job->depth = targets.depth;
    job->motionWanted = blur != 0;
    job->targetWidth = targets.width;
    job->targetHeight = targets.height;
    job->region = pixel_region(area, targets.width, targets.height);
    if (job->motionWanted && !msaaBlur && !gfx::push_frame_effect_task(g_taskType, &job, sizeof(job)))
        job->motionWanted = false;

    const float width = float(targets.width), height = float(targets.height);
    auto &p = job->params;
    std::copy_n(view->projection, 4, p.projection);
    std::copy_n(view->viewport, 4, p.viewport);
    std::copy_n(view->scissor, 4, p.scissor);
    p.depth[0] = view->depthRange[0];
    p.depth[1] = view->depthRange[1];
    p.depth[2] = gfx::uses_reversed_z() ? 1.f : 0.f;
    p.depth[3] = view->focus;
    // Blur radius and streak cap scale with the picture, so they look the
    // same at any resolution or SSAA factor.
    p.fx[0] = dof && targets.depth ? height * DepthOfFieldRadius : 0.f;
    p.fx[1] = 0.5f * g_motionScale; // shutter: half of the frame's motion
    p.fx[2] = height * 0.04f; // longest streak
    p.fx[3] = (p.fx[0] > 0.f ? FlagDepthOfField : 0.f) + (job->motionWanted ? FlagMotionBlur : 0.f);
    p.size[0] = width;
    p.size[1] = height;
    p.size[2] = 1.f / std::max(width, 1.f);
    p.size[3] = 1.f / std::max(height, 1.f);
    job->uniform = gfx::push_uniform(reinterpret_cast<const uint8_t *>(&p), sizeof(p));
    if (!gfx::push_frame_effect_draw(g_drawType, &job, sizeof(job))) {
        warn("composite rejected");
        // The slot is reclaimed by begin_frame once this frame has passed.
    } else {
        gfx::retire_effect_snapshot(targets.color);
    }
}

extern "C" void mp6_scene_post_shutdown(void) {
    if (g_drawType != gfx::InvalidDrawType || g_taskType != gfx::InvalidEncoderTask) gfx::synchronize();
    if (g_drawType != gfx::InvalidDrawType) gfx::unregister_draw_type(g_drawType);
    if (g_taskType != gfx::InvalidEncoderTask) gfx::unregister_encoder_task_type(g_taskType);
    g_drawType = gfx::InvalidDrawType;
    g_taskType = gfx::InvalidEncoderTask;
    for (auto &job : g_jobs) {
        job.color = job.depth = job.motionView = nullptr;
        job.motionCopy = nullptr;
    }
    g_pipelines.clear();
    g_layout = nullptr;
    g_module = nullptr;
    g_sampler = nullptr;
    g_blankDepth = g_blankMotion = nullptr;
    g_blankDepthTexture = g_blankMotionTexture = nullptr;
}

// [MP6] The party star transition's trail (mdpartydll stage.c fn_1_400E0,
// compat patch): its four blended layers drawn as one (on by default).
// MP6_TRAIL_MERGE=0 draws the original four.
extern "C" int mp6_trail_merge_enabled(void) {
  static const int enabled = [] {
    const char* env = std::getenv("MP6_TRAIL_MERGE");
    return env == nullptr || env[0] != '0' ? 1 : 0;
  }();
  return enabled;
}
