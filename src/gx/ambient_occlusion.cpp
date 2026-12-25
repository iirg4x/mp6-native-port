/* Optional port-owned GTAO, using Aurora's public GPU extension API only.
 * All WebGPU work executes on Aurora's render worker. The game thread owns
 * camera values and retained-stream boundaries, never GPU command encoders. */
#include <aurora/gfx.hpp>
#include <aurora/draw_count.hpp>
#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#endif
#include <aurora/aurora.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <iterator>
#include <memory>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <vector>
#include <utility>
#include "mp6_frame_thread.h"
#include "mp6_ambient_occlusion.h"
#include "mp6_scene_post.h"
#include "mp6_display.h"
#include "mp6_enhancements.h"
#include "mp6_ao_resolution.h"
#include "mp6_ao_depth_epoch.h"
#include "mp6_raytracing.h"
#ifdef _WIN32
#include "mp6_raytracing_render.hpp"
#include "mp6_rt_scene.h"
#include "mp6_unlocked_fps.h"
#endif
#include "ambient_occlusion_shader.hpp"
#include "ao_uniform_upload_cache.hpp"
#include "ao_receiver_region.hpp"
#include "ao_tiles.hpp"
#include "xegtao/native.hpp"
#include "xegtao/composite_shader.hpp"
#include "mp6_host_section.h"

namespace {
using namespace aurora;
struct Params {
    float projection[4], viewport[4], scissor[4], depth[4], sizes[4];
    float origin[4]; // AO image origin (xy), XeGTAO depth unpack mul/add (zw) for the combined pass
};
static_assert(sizeof(Params) == 96);

// Frame-local textures used on the ordered render worker. Horizontal blur
// is consumed immediately. Visibility, normals and prepared depth have a
// reader until the camera's composite has been encoded. The job slots own
// these textures so idle eviction also releases the last allocation.
struct Job;
struct ScratchImage {
    wgpu::Texture texture;
    wgpu::TextureView view;
    const Job *reader = nullptr;
    uint64_t frame = 0;

    ScratchImage(const wgpu::Device &device, const wgpu::TextureDescriptor &desc)
        : texture(device.CreateTexture(&desc)), view(texture.CreateView()) {}
    ~ScratchImage() { gfx::retire_texture(std::move(texture)); }

    void finish(const Job &job) {
        if (reader == &job) reader = nullptr;
    }
};
using Image = std::shared_ptr<ScratchImage>;
struct ImageCache {
    std::weak_ptr<ScratchImage> last;

    void acquire(Image &slot, const wgpu::Device &device, const wgpu::TextureDescriptor &desc,
                 const Job *reader = nullptr, uint64_t frame = 0) {
        const auto reusable = [&](const Image &image) {
            // A hidden frame may omit its composite. Subsequent frames are
            // encoded after every reader of that frame on the same queue.
            return image && (!image->reader || image->frame < frame) &&
                   image->texture.GetWidth() == desc.size.width && image->texture.GetHeight() == desc.size.height &&
                   image->texture.GetFormat() == desc.format;
        };
        if (auto cached = last.lock(); reusable(cached)) {
            slot = std::move(cached);
        } else {
            // Keep each camera's own size when split views alternate sizes.
            if (!reusable(slot)) slot = std::make_shared<ScratchImage>(device, desc);
            last = slot;
        }
        slot->reader = reader;
        slot->frame = frame;
    }
};
ImageCache g_signalScratch, g_blurScratch, g_filteredScratch, g_depthScratch;

struct Job {
    std::atomic<bool> available{true};
    uint64_t frame = UINT64_MAX; /* game-thread only */
    Params params{};
    wgpu::TextureView depth;
    wgpu::TextureView decalBefore, decalAfter, foliage;
    uint32_t decalWidth = 0, decalHeight = 0, foliageWidth = 0, foliageHeight = 0;
    // The depth at this camera's start, when an earlier camera left some.
    wgpu::TextureView inherited;
    uint32_t inheritedWidth = 0, inheritedHeight = 0;
    Image cleanDepth;
    wgpu::Buffer uniform;
    mp6::ao::UniformUploadCache<Params> uniformUpload;
    Image signal, blur, filtered;
    std::shared_ptr<mp6::ao::TileImages> tiles;
    // The grouped filters leave normals in the original signal.
    // Scalar filtering writes back over that image in the last pass.
    std::array<wgpu::TextureView, 3> ao;
    bool grouped = false;
    void release_inputs() {
        decalBefore = decalAfter = inherited = foliage = nullptr;
    }
    void release_signal() {
        ao = {};
        filtered.reset();
        blur.reset();
        tiles.reset();
        signal.reset();
    }
    wgpu::BindGroup composite;
    mp6::ao::ReceiverRegion compositeRegion;
    bool preparedDepth = false; /* render-worker only; private AO input */
    bool upstreamSignal = false; /* render-worker and composite callback */
    bool splitView = false;
#ifdef _WIN32
    mp6::rt::AmbientResultRef rayTracedAmbient;
#endif
    // A/B measurement variants, fixed when the job is queued.
    bool skipPasses = false, skipComposite = false;
    int camera = -1; /* game thread at queue time; read by the worker */
    unsigned cameraRevision = 0;
    uint64_t queuedFrame = 0; /* game thread at queue time; read by the worker */
    mp6::xegtao::Resources upstream;
};
// Bounded by the renderer's two in-flight frames and Hu3D's 16 cameras.
// Slots are reused only after the render worker has consumed their payload,
// and NEVER within the same frame. Aurora streams passes before end_frame:
// CPU callback completion does not mean the frame's command buffer was
// submitted. A second WriteBuffer in that frame would replace uniforms used
// by an earlier camera in the same command buffer.
// GPU commands retain the referenced bind groups/textures after encoding.
std::array<Job, 64> g_jobs;
struct DecalSnapshot {
    wgpu::TextureView before, after;
    uint32_t width = 0, height = 0;
};
std::array<DecalSnapshot, 16> g_decals; /* game thread; reset on every admitted frame */
// Cameras share the frame's depth buffer, and a camera does not always clear
// it: the instruction screen draws its characters through two cameras, one of
// whose images the backdrop then covers, and that camera's depth stays under
// the backdrop. A camera's AO uses only the depth it drew itself, so the depth
// is snapshotted at its start when an earlier camera wrote where it draws.
// Game thread; reset on every admitted frame.
std::array<DecalSnapshot, 16> g_inherited;
#ifdef _WIN32
std::array<mp6::rt::AmbientResultRef, 16> g_rayTracedAmbient; /* game-thread camera boundary */
#endif
struct DepthRect { float lo[2], hi[2]; };
std::array<DepthRect, 32> g_depthOwners; /* where earlier cameras wrote depth */
size_t g_depthOwnerCount = 0;
std::array<DepthRect, 16> g_cameraRect;
std::array<bool, 16> g_cameraRectValid{}, g_inheritChecked{};
int g_depthWriter = -1; /* the camera drawing now */
uint64_t g_depthWriterSerial = 0;
std::array<Mp6AoDepthEpoch, 16> g_depthEpochs;
struct FoliageSnapshot { wgpu::TextureView view; uint32_t width=0,height=0; };
std::array<FoliageSnapshot,16> g_foliage;
#ifdef _WIN32
std::array<mp6::rt::MaterialMask,16> g_material;
#endif
struct FoliageSeedJob {
    std::atomic<bool> available{true};
    uint64_t frame=UINT64_MAX;
    wgpu::TextureView depth;
    uint32_t sourceSamples=0; /* zero: R32 snapshot; otherwise borrowed attachment */
};
std::array<FoliageSeedJob,64> g_foliageSeeds;
struct CoveragePass {
    int camera = -1;
    uint32_t depthSamples = 0;
    bool material = false;
} g_coverage;
uint64_t g_frame = 0;
// Web GPU memory budget (index.html: live GPU bytes + wasm heap against the
// iPhone's kill line). 0 normal; 1 tight: idle slots and converted textures
// are given back after a few frames instead of seconds; 2 critical: AO is
// skipped and every idle slot's targets are freed, so scenes lose their soft
// shadows instead of iOS killing the page. Native builds stay at 0.
int g_budgetLevel = 0;
// Only the web build adapts AO resolution. Android always keeps the
// selected working grid, including under sustained GPU pressure.
#ifdef __EMSCRIPTEN__
constexpr unsigned kGovernorLimits[] = {0, 960, 720, 540};
#endif
std::atomic<unsigned> g_governorStep{0};
gfx::DrawTypeId g_drawType = gfx::InvalidDrawType;
gfx::EncoderTaskId g_taskType = gfx::InvalidEncoderTask;
gfx::DrawTypeId g_foliageSeedType = gfx::InvalidDrawType;
wgpu::BindGroupLayout g_aoLayout, g_compositeLayout, g_maskLayout,
                       g_upstreamCompositeLayout;
wgpu::BindGroupLayout g_stripeFilterLayout, g_stripeCompositeLayout;
wgpu::Texture g_emptyFoliageTexture;
wgpu::TextureView g_emptyFoliage;
wgpu::Texture g_noInheritedTexture; // 1x1 R32 -1: equals no depth
wgpu::TextureView g_noInherited;
wgpu::Buffer g_seedUniform;
wgpu::ShaderModule g_upstreamCompositeShader;
std::array<wgpu::RenderPipeline, 3> g_preparedPipelines[2]; // whole or clipped view
wgpu::Buffer g_fullscreenTile;
wgpu::ComputePipeline g_compareDepth;
struct AttachmentDepthPipeline { wgpu::BindGroupLayout layout; wgpu::RenderPipeline pipeline; };
AttachmentDepthPipeline g_attachmentDepthPipelines[2][2][2];
struct CompositePipeline {
    wgpu::TextureFormat color, depth;
    uint32_t samples;
    wgpu::TextureFormat motion; // [MP6] the EFB pass's motion-vector target, or Undefined
    wgpu::TextureFormat material; // [MP6] likewise its material target
    wgpu::RenderPipeline pipeline;
    bool preparedDepth = false;
    bool upstreamSignal = false;
    bool splitView = false;
    bool grouped = false;
};
std::vector<CompositePipeline> g_compositePipelines;
struct SeedPipeline {
    wgpu::TextureFormat color, depth;
    uint32_t samples, sourceSamples;
    wgpu::TextureFormat motion;
    wgpu::RenderPipeline pipeline;
};
std::vector<SeedPipeline> g_seedPipelines;
std::array<wgpu::BindGroupLayout,2> g_seedDepthLayouts;
// The player uses its platform's fixed shading path. Only developer
// builds switch implementations or change the reference quality.
constexpr bool g_xegtaoRequested = mp6::xegtao::default_enabled;
mp6::xegtao::Policy g_xegtaoPolicy;
mp6::xegtao::Pipeline g_xegtao;
int g_applyOrdinal = 0; /* number of AO applications queued in this frame */

// Only the decoder knows which applications succeeded. The game thread
// recording the next tick must keep all its markers, even when the frame
// currently being displayed has already spent its camera budget.
static bool ao_camera_budget_full() {
#ifdef __EMSCRIPTEN__
    return g_applyOrdinal >= 2;
#else
    return false;
#endif
}

// A tick that only records (mp6_ft_noting): what its draw code asks about
// the passes it opened is kept on the game side. Reset per frame.
int t_coverageCamera = -1;      // the cover or material pass now open
bool t_coverageMaterial = false;
std::array<bool, 16> t_materialTaken{}; // a material image exists for the camera
// Render worker only: XeGTAO scratch leases and the frame that took them. A
// lease ends at its composite, but a hidden frame drops passes nothing reads
// (Smooth Unlocked FPS hides tick frames), composite included. Keep lease
// cleanup on the worker even when a slot is reused. Frames encode in order, so
// once a later frame encodes, an earlier frame's lease has no reader left.
struct ScratchLease {
    Job *job;
    const mp6::xegtao::Scratch *scratch;
    uint64_t frame;
};
std::vector<ScratchLease> g_scratchLeases;

void release_earlier_leases(uint64_t frame) {
    if (!g_xegtaoRequested) return;
    std::erase_if(g_scratchLeases, [frame](const ScratchLease &lease) {
        if (lease.frame >= frame) return false;
        if (lease.job->upstream.scratch.get() == lease.scratch) lease.job->upstream.scratch.reset();
        return true;
    });
}

void end_lease(Job &job) {
    if (job.signal) job.signal->finish(job);
    if (job.filtered) job.filtered->finish(job);
    if (job.cleanDepth) job.cleanDepth->finish(job);
    if (!g_xegtaoRequested) return;
    std::erase_if(g_scratchLeases, [&](const ScratchLease &lease) { return lease.job == &job; });
    job.upstream.scratch.reset();
}

void warn(const char *) {}

bool tile_layout_enabled();

wgpu::BindGroupLayout make_layout(const wgpu::Device &device, int kind,
                                bool depthAttachment = false, bool multisampled = false,
                                bool waterDepthMask = false, bool signalNormals = false) {
    const uint32_t baseCount = kind >= 2 ? 4u : (kind ? 3u : 2u);
    // Ordered depth preparation also reads the camera's inherited depth (7).
    // Grouped denoising and upsampling use the raw normals at binding 8.
    assert(!signalNormals || (!waterDepthMask && !depthAttachment && (kind == 1 || kind == 3)));
    const uint32_t count = baseCount + (waterDepthMask ? 2u : 0u) + (signalNormals ? 1u : 0u);
    std::array<wgpu::BindGroupLayoutEntry, 6> entries{};
    entries[0].binding = 0;
    entries[0].visibility = wgpu::ShaderStage::Fragment;
    // The tile vertex stages use the same image dimensions as their
    // fragment stages. Keep cache-created and worker layouts equivalent.
    if (kind < 2 && !depthAttachment && !waterDepthMask && tile_layout_enabled())
        entries[0].visibility |= wgpu::ShaderStage::Vertex;
    entries[0].buffer.type = wgpu::BufferBindingType::Uniform;
    entries[0].buffer.minBindingSize = sizeof(Params);
    for (uint32_t i = 1; i < count; ++i) {
        entries[i].binding = kind == 2 && i >= 2 ? i + 1 : i;
        if ((kind == 3 || kind == 4) && i == 3) entries[i].binding = 5;
        // Only ordered depth preparation adds this input; AO, seed and
        // composite layouts keep their contracts.
        if (waterDepthMask && i == baseCount) entries[i].binding = 5;
        if (waterDepthMask && i == baseCount + 1) entries[i].binding = 7;
        if (signalNormals && i == baseCount) entries[i].binding = 8;
        entries[i].visibility = wgpu::ShaderStage::Fragment;
        entries[i].texture.sampleType = wgpu::TextureSampleType::UnfilterableFloat;
        entries[i].texture.viewDimension = wgpu::TextureViewDimension::e2D;
        if (kind == 4 && i == 2) entries[i].texture.sampleType = wgpu::TextureSampleType::Uint;
        if (i == 1 && depthAttachment) {
            entries[i].texture.sampleType = wgpu::TextureSampleType::Depth;
            entries[i].texture.multisampled = multisampled;
        }
    }
    const wgpu::BindGroupLayoutDescriptor desc{
        .label = "MP6 GTAO bindings",
        .entryCount = count, .entries = entries.data(),
    };
    return device.CreateBindGroupLayout(&desc);
}

// AO's pipelines live in Aurora's unified pipeline cache (docs/SHADER_CACHE.md):
// a scene's AO pipelines are recorded with it and built on the pipeline
// compile threads while it loads, instead of on its first AO frame. The create
// function is pure -- its own shader modules and layouts, group-equivalent to
// the ones AO's bind groups use -- so it can run on any thread. XeGTAO's
// validated composite keeps its own path below.
enum AoCachedEntry : uint32_t { AoEntryAo, AoEntryBlurX, AoEntryBlurY, AoEntryComposite, AoEntryFoliageSeed,
                                AoEntryDecalDepth, AoEntryCount };
constexpr std::array<const char *, AoEntryCount> kAoCachedEntries{
    "fs_ao", "fs_blur_x", "fs_blur_y", "fs_composite", "fs_foliage_seed", "fs_decal_depth"};
enum : uint32_t { AoKeyComposite = 1, AoKeyPreparedDepth = 2, AoKeyCompatibility = 4, AoKeyReducedDepth = 8,
                  AoKeyDebugView = 16, AoKeyTiles = 32, AoKeySplitView = 64, AoKeyGrouped = 128 };

// The prepared-depth shader variant must match how encode sizes the prepared
// depth: on mobile it is stored at the AO size (mp6_ao_reduced_depth), and a
// full-size shader reading it samples the wrong texels everywhere.
bool ao_debug_view() {
    // Read once: asked on every AO pipeline lookup.
  return false;
}
bool tile_layout_enabled() {
#ifdef __ANDROID__
    return mp6_ao_reduced_depth();
#else
    return false;
#endif
}

// Reuse four overlapping kernels only on the reduced full-view path.
// Clipped cameras have independent origins and keep their scalar targets.
bool grouped_filter(bool splitView) {
    return !splitView && tile_layout_enabled();
}

struct AoPipelineKey {
    uint32_t entry;
    uint32_t color, depth; // wgpu::TextureFormat
    uint32_t samples;
    uint32_t seedDepthSamples;
    uint32_t flags;
};
static_assert(std::has_unique_object_representations_v<AoPipelineKey>);
// [MP6] Set in AoPipelineKey::color when the EFB pass also writes motion
// vectors (temporal upscalers); formats never reach this bit.
constexpr uint32_t AoKeyMotionBit = 0x80000000u;
// [MP6] Likewise when the pass has the material target of ray-traced lighting.
constexpr uint32_t AoKeyMaterialBit = 0x40000000u;
constexpr uint32_t AoKeyTargetBits = AoKeyMotionBit | AoKeyMaterialBit;
constexpr wgpu::TextureFormat AoMotionFormat = wgpu::TextureFormat::RG16Float;
gfx::PipelineTypeId g_pipelineType = gfx::InvalidPipelineType;
bool g_requestedSignalPipelines = false;

wgpu::RenderPipeline build_pipeline(const wgpu::Device &device, const AoPipelineKey &key,
                                    const wgpu::BindGroupLayout &bindLayout, const wgpu::ShaderModule &shader) {
    const bool motion = key.color & AoKeyMotionBit;
    const bool material = key.color & AoKeyMaterialBit;
    const char *entry = kAoCachedEntries[key.entry];
    const bool composite = key.flags & AoKeyComposite;
    const bool seed = key.entry == AoEntryFoliageSeed;
    if ((key.flags & AoKeyTiles) && key.entry <= AoEntryBlurY) {
        constexpr const char *vertices[] = {"vs_ao", "vs_blur_x", "vs_blur_y"};
        constexpr const char *groups[] = {"vs_ao", "vs_group_x", "vs_group_y"};
        return mp6::ao::tile_pipeline(device, bindLayout, shader, entry,
                                      (key.flags & AoKeyGrouped ? groups : vertices)[key.entry]);
    }
    const wgpu::PipelineLayoutDescriptor layoutDesc{.bindGroupLayoutCount = 1, .bindGroupLayouts = &bindLayout};
    const auto layout = device.CreatePipelineLayout(&layoutDesc);
    // Restore premultiplied foreground above the shaded scene and keep scene alpha.
    wgpu::BlendState blend{};
    blend.color.srcFactor = wgpu::BlendFactor::One;
    blend.color.dstFactor = wgpu::BlendFactor::SrcAlpha;
    blend.alpha.srcFactor = wgpu::BlendFactor::Zero;
    blend.alpha.dstFactor = wgpu::BlendFactor::One;
    std::array<wgpu::ColorTargetState, 3> targets{
        wgpu::ColorTargetState{
            .format = static_cast<wgpu::TextureFormat>(key.color & ~AoKeyTargetBits),
            .blend = composite ? &blend : nullptr,
            .writeMask = composite ? wgpu::ColorWriteMask::Red | wgpu::ColorWriteMask::Green |
                                         wgpu::ColorWriteMask::Blue
                                   : wgpu::ColorWriteMask::All,
        },
    };
    // AO leaves the scene's motion vectors and material target as they are.
    uint32_t targetCount = 1;
    if (motion)
        targets[targetCount++] = {.format = AoMotionFormat, .writeMask = wgpu::ColorWriteMask::None};
    if (material)
        targets[targetCount++] = {.format = gfx::MaterialFormat, .writeMask = wgpu::ColorWriteMask::None};
    const wgpu::FragmentState fragment{.module = shader, .entryPoint = entry,
                                       .targetCount = targetCount, .targets = targets.data()};
    wgpu::DepthStencilState depthState{};
    depthState.format = static_cast<wgpu::TextureFormat>(key.depth);
    depthState.depthWriteEnabled = seed;
    depthState.depthCompare = wgpu::CompareFunction::Always;
    depthState.stencilReadMask = 0;
    depthState.stencilWriteMask = 0;
    const wgpu::RenderPipelineDescriptor desc{
        .label = entry,
        .layout = layout,
        .vertex = {.module = shader, .entryPoint = "vs_main"},
        .primitive = {.topology = wgpu::PrimitiveTopology::TriangleList},
        .depthStencil = composite || seed ? &depthState : nullptr,
        .multisample = {.count = key.samples},
        .fragment = &fragment,
    };
    return device.CreateRenderPipeline(&desc);
}

wgpu::RenderPipeline create_cached_pipeline(const void *data, size_t size) {
    AoPipelineKey key;
    if (size != sizeof(key)) return {};
    std::memcpy(&key, data, sizeof(key));
    if (key.entry >= AoEntryCount) return {};
    const auto device = gfx::device();
    const bool composite = key.flags & AoKeyComposite, preparedDepth = key.flags & AoKeyPreparedDepth;
    const bool compatibility = key.flags & AoKeyCompatibility;
    const bool seed = key.entry == AoEntryFoliageSeed;
    const bool grouped = key.flags & AoKeyGrouped;
    const auto module = [&](const std::string &code, const char *label) {
        const wgpu::ShaderSourceWGSL source{wgpu::ShaderSourceWGSL::Init{.code = code.c_str()}};
        const wgpu::ShaderModuleDescriptor desc{.nextInChain = &source, .label = label};
        return device.CreateShaderModule(&desc);
    };
    // Every variant includes the same vs_main. Avoid parsing a second,
    // unused copy of the base shader when warming prepared/borrowed keys.
    const auto shader =
        seed ? module(ao_depth_shader(false, key.seedDepthSamples != 0, key.seedDepthSamples > 1, false),
                      "MP6 foliage depth seed") :
        preparedDepth ? module(ambient_occlusion_shader(compatibility, true, false, false, true,
                                                        key.flags & AoKeyReducedDepth, key.flags & AoKeyDebugView,
                                                        false, (key.flags & AoKeyReducedDepth) && !(key.flags & AoKeySplitView), grouped),
                               "MP6 GTAO prepared R32 depth") :
        module(ambient_occlusion_shader(compatibility), "MP6 ambient occlusion");
    const auto bindLayout = key.seedDepthSamples ? make_layout(device, 0, true, key.seedDepthSamples > 1) :
                            key.entry == AoEntryDecalDepth ? make_layout(device, 2) :
                            seed || key.entry == AoEntryAo ? make_layout(device, 0) :
                            make_layout(device, composite ? 3 : 1, false, false, false, grouped);
    return build_pipeline(device, key, bindLayout, shader);
}

struct PipelineOptions {
    bool preparedDepth = false, tiled = false, upstreamComposite = false, splitView = false, grouped = false;
    uint32_t seedDepthSamples = 0;
    wgpu::TextureFormat motion = wgpu::TextureFormat::Undefined, material = wgpu::TextureFormat::Undefined;
};

wgpu::RenderPipeline make_pipeline(const wgpu::Device &device, AoCachedEntry entry,
                                  wgpu::TextureFormat color, wgpu::TextureFormat depth, uint32_t samples,
                                  const PipelineOptions &options) {
    const auto &[preparedDepth, tiled, upstreamComposite, splitView, grouped, seedDepthSamples, motion, material] = options;
    const size_t seedVariant = seedDepthSamples > 1 ? 1 : 0;
    if (seedDepthSamples && !g_seedDepthLayouts[seedVariant])
        g_seedDepthLayouts[seedVariant] = make_layout(device,0,true,seedDepthSamples>1);
    const AoPipelineKey key{
        .entry = entry,
        .color = static_cast<uint32_t>(color) |
                 (motion != wgpu::TextureFormat::Undefined ? AoKeyMotionBit : 0u) |
                 (material != wgpu::TextureFormat::Undefined ? AoKeyMaterialBit : 0u),
        .depth = static_cast<uint32_t>(depth),
        .samples = samples, .seedDepthSamples = seedDepthSamples,
        .flags = (entry == AoEntryComposite ? AoKeyComposite : 0u) | (preparedDepth ? AoKeyPreparedDepth : 0u) |
                 (gfx::ao_compatibility_mode() ? AoKeyCompatibility : 0u) |
                 (preparedDepth && mp6_ao_reduced_depth() ? AoKeyReducedDepth : 0u) |
                 (preparedDepth && ao_debug_view() ? AoKeyDebugView : 0u) | (tiled ? AoKeyTiles : 0u) |
                 (grouped ? AoKeyGrouped : 0u) |
                 (splitView ? AoKeySplitView : 0u),
    };
    if (upstreamComposite)
        return build_pipeline(device, key, g_upstreamCompositeLayout, g_upstreamCompositeShader);
    // Only the cache creator needs a shader module. On a hit the worker just
    // needs its own group-equivalent bindings, even for a borrowed seed.
    if (g_pipelineType != gfx::InvalidPipelineType) {
        if (auto pipeline = gfx::custom_pipeline(g_pipelineType, &key, sizeof(key))) return pipeline;
    }
    return create_cached_pipeline(&key, sizeof(key));
}

bool init_upstream_composite(const wgpu::Device &device) {
    if (!g_xegtaoRequested) return false;
    auto &shader = g_upstreamCompositeShader;
    if (shader) return true;
    if (!g_upstreamCompositeLayout) g_upstreamCompositeLayout = make_layout(device, 4);
    {
        auto code = mp6::xegtao::composite_shader();
        // MP6_AO_DEBUG_VIEW=1: output the AO term alone, as the legacy path does.
        if (ao_debug_view()) {
            for (const auto &[from, to] : {std::pair<std::string, std::string>{"return vec4f(0,0,0,1);", "return vec4f(1,1,1,0);"},
                                           {"return foliage_visibility(pixel.xy, visibility);", "return vec4f(vec3f(visibility),0.0);"}})
                for (size_t at = code.find(from); at != std::string::npos; at = code.find(from, at + to.size()))
                    code.replace(at, from.size(), to);
        }
        const wgpu::ShaderSourceWGSL upstreamCompositeSource{
            wgpu::ShaderSourceWGSL::Init{.code = code.c_str()}};
        const wgpu::ShaderModuleDescriptor upstreamCompositeDesc{
            .nextInChain = &upstreamCompositeSource,
            .label = "MP6 XeGTAO direct composite"};
        shader = device.CreateShaderModule(&upstreamCompositeDesc);
    }
    return shader && g_upstreamCompositeLayout;
}

void init_worker(const wgpu::Device &device) {
    if (g_aoLayout) return;
    g_aoLayout = make_layout(device, false);
    g_compositeLayout = make_layout(device, true);
    g_maskLayout = make_layout(device, 3);
    if (grouped_filter(false)) {
        g_stripeFilterLayout = make_layout(device, 1, false, false, false, true);
        g_stripeCompositeLayout = make_layout(device, 3, false, false, false, true);
    }
    const wgpu::TextureDescriptor emptyDesc{
        .label="MP6 AO no foliage", .usage=wgpu::TextureUsage::TextureBinding|wgpu::TextureUsage::CopyDst,
        .size={1,1,1}, .format=wgpu::TextureFormat::RGBA8Unorm,
    };
    g_emptyFoliageTexture=device.CreateTexture(&emptyDesc);
    g_emptyFoliage=g_emptyFoliageTexture.CreateView();
    const uint32_t emptyPixel=0;
    const wgpu::TexelCopyTextureInfo destination{.texture=g_emptyFoliageTexture};
    const wgpu::TexelCopyBufferLayout emptyLayout{.bytesPerRow=4,.rowsPerImage=1};
    const wgpu::Extent3D emptySize{1,1,1};
    gfx::queue().WriteTexture(&destination,&emptyPixel,4,&emptyLayout,&emptySize);
    const wgpu::TextureDescriptor noInheritedDesc{
        .label="MP6 AO no inherited depth", .usage=wgpu::TextureUsage::TextureBinding|wgpu::TextureUsage::CopyDst,
        .size={1,1,1}, .format=wgpu::TextureFormat::R32Float,
    };
    g_noInheritedTexture=device.CreateTexture(&noInheritedDesc);
    g_noInherited=g_noInheritedTexture.CreateView();
    const float noDepth=-1.0f;
    const wgpu::TexelCopyTextureInfo noInheritedDestination{.texture=g_noInheritedTexture};
    gfx::queue().WriteTexture(&noInheritedDestination,&noDepth,4,&emptyLayout,&emptySize);
    const wgpu::BufferDescriptor seedUniformDesc{.usage=wgpu::BufferUsage::Uniform,.size=sizeof(Params)};
    g_seedUniform=device.CreateBuffer(&seedUniformDesc);
}

void init_signal_pipelines(const wgpu::Device &device, bool splitView) {
    auto &pipelines = g_preparedPipelines[splitView];
    if (pipelines[0]) return;
    const bool tiled = tile_layout_enabled();
    if (tiled && !g_fullscreenTile) {
        // Only a full-view instance has X but no Y bits. It uses the same
        // three pipelines as changed tiles, including on a camera cut.
        constexpr uint32_t full = 1u;
        const wgpu::BufferDescriptor desc{
            .label = "MP6 AO full view",
            .usage = wgpu::BufferUsage::Vertex | wgpu::BufferUsage::CopyDst,
            .size = sizeof(full),
        };
        g_fullscreenTile = device.CreateBuffer(&desc);
        gfx::queue().WriteBuffer(g_fullscreenTile, 0, &full, sizeof(full));
    }
    constexpr std::array entries{AoEntryAo, AoEntryBlurX, AoEntryBlurY};
    for (size_t i = 0; i < entries.size(); ++i)
        pipelines[i] = make_pipeline(device, entries[i], wgpu::TextureFormat::RGBA16Float,
            wgpu::TextureFormat::Undefined, 1, {.preparedDepth = true, .tiled = tiled, .splitView = splitView,
                                               .grouped = grouped_filter(splitView)});
}

// A stationary full view tends to change only around the actors. Avoid
// comparison work on scrolling views, small cameras and diagnostic passes.
// This is a performance hint only. The GPU validates all inputs on every use.
struct TileSchedule {
    std::weak_ptr<mp6::ao::TileImages> images;
    uint64_t frame = UINT64_MAX;
    int camera = -1;
    unsigned revision = 0;
    unsigned still = 0;

    bool use(const Job &job, unsigned width, unsigned height) {
#ifdef __ANDROID__
        if (!tile_layout_enabled() ||
            mp6_enh_ao_ab_variant() > MP6_AO_AB_FULL || job.skipComposite || job.skipPasses ||
            width > 1200 || height > 1200 || width > job.params.sizes[0] || height > job.params.sizes[1])
            return false;
        if (frame == job.queuedFrame) return false;
        if (job.splitView) return false;
        if (camera != job.camera || revision != job.cameraRevision) {
            camera = job.camera;
            revision = job.cameraRevision;
            still = 0;
        }
        // A later frame is encoded after all readers of the earlier frame,
        // including on the streaming worker. Never alias two jobs in one frame.
        frame = job.queuedFrame;
        if (still < 6) { ++still; return false; }
        return true;
#else
        return false;
#endif
    }
};
TileSchedule g_tileSchedule;
mp6::ao::CameraWindows g_cameraWindows;

wgpu::BindGroup make_bind_group(const wgpu::Device &device, Job &job, wgpu::TextureView input = nullptr, bool composite=false) {
    std::array<wgpu::BindGroupEntry, 5> entries{};
    entries[0] = {.binding = 0, .buffer = job.uniform, .size = sizeof(Params)};
    entries[1] = {.binding = 1, .textureView = job.depth};
    uint32_t count = 2;
    if (input) entries[count++] = {.binding = 2, .textureView = input};
    if (composite) entries[count++] = {.binding = 5, .textureView = job.foliage ? job.foliage : g_emptyFoliage};
    const auto *layout = composite ? &g_maskLayout : (input ? &g_compositeLayout : &g_aoLayout);
    if (job.grouped && input) {
        entries[count++] = {.binding = 8, .textureView = job.ao[0]};
        layout = composite ? &g_stripeCompositeLayout : &g_stripeFilterLayout;
    }
    const wgpu::BindGroupDescriptor desc{
        .label = "MP6 AO frame bindings", .layout = *layout,
        .entryCount = count, .entries = entries.data(),
    };
    return gfx::cached_bind_group(desc);
}

wgpu::BindGroup make_upstream_composite_bind_group(const wgpu::Device &device, Job &job) {
    init_upstream_composite(device);
    const std::array entries{
        wgpu::BindGroupEntry{.binding = 0, .buffer = job.uniform, .size = sizeof(Params)},
        wgpu::BindGroupEntry{.binding = 1, .textureView = job.depth},
        wgpu::BindGroupEntry{.binding = 2, .textureView = job.upstream.scratch->aoViews[job.upstream.finalAoIndex]},
        wgpu::BindGroupEntry{.binding = 5, .textureView = job.foliage ? job.foliage : g_emptyFoliage},
    };
    const wgpu::BindGroupDescriptor desc{
        .label = "MP6 XeGTAO direct composite", .layout = g_upstreamCompositeLayout,
        .entryCount = entries.size(), .entries = entries.data(),
    };
    return gfx::cached_bind_group(desc);
}

Job &payload_job(const void *payload) {
    Job *job;
    std::memcpy(&job, payload, sizeof(job));
    return *job;
}

const AttachmentDepthPipeline &attachment_depth_pipeline(const wgpu::Device &device, bool msaa,
                                                          bool decals, bool xegtaoDepth) {
    auto &cached = g_attachmentDepthPipelines[xegtaoDepth][msaa][decals];
    if (cached.pipeline) return cached;
    const auto code = ambient_occlusion_shader(gfx::ao_compatibility_mode(), true, true, msaa, decals,
                                               mp6_ao_reduced_depth(), false, xegtaoDepth);
    const wgpu::ShaderSourceWGSL source{wgpu::ShaderSourceWGSL::Init{.code = code.c_str()}};
    const wgpu::ShaderModuleDescriptor desc{.nextInChain = &source, .label = "MP6 ordered depth preparation"};
    const auto shader = device.CreateShaderModule(&desc);
    cached.layout = make_layout(device, decals ? 2 : 0, true, msaa, true);
    const wgpu::PipelineLayoutDescriptor layoutDesc{.bindGroupLayoutCount = 1, .bindGroupLayouts = &cached.layout};
    const auto layout = device.CreatePipelineLayout(&layoutDesc);
    const wgpu::ColorTargetState targets[2]{
        {.format = xegtaoDepth ? wgpu::TextureFormat::R8Unorm : wgpu::TextureFormat::R32Float},
        {.format = wgpu::TextureFormat::R32Float},
    };
    const wgpu::FragmentState fragment{
        .module = shader, .entryPoint = xegtaoDepth ? "fs_prepare_xegtao" : "fs_decal_depth",
        .targetCount = xegtaoDepth ? 2u : 1u, .targets = targets,
    };
    const wgpu::RenderPipelineDescriptor pipelineDesc{
        .label = "MP6 ordered depth preparation", .layout = layout,
        .vertex = {.module = shader, .entryPoint = "vs_main"},
        .primitive = {.topology = wgpu::PrimitiveTopology::TriangleList}, .fragment = &fragment,
    };
    cached.pipeline = device.CreateRenderPipeline(&pipelineDesc);
    return cached;
}

// XeGTAO works only on the part of the target a camera can shade (viewport
// cut by scissor); split-screen cameras each ran it over the whole target.
// The image starts on a multiple of 64 so XeGTAO's 64x64 noise tile and its
// 16-pixel depth MIP blocks fall where they did on the full-target image, and
// it keeps 16 empty pixels (one MIP-4 texel) past the rectangle, so samples
// beyond the rectangle still read empty depth. Sizes are multiples of 64.
struct UpstreamRegion {
    uint32_t x = 0, y = 0, width = 0, height = 0; // AO image in target pixels
    uint32_t scissor[4] = {};                       // depth preparation: x, y, width, height
    float viewport[4] = {};                         // camera viewport, normalised to the AO image
};

void region_axis(uint32_t size, float viewportLo, float viewportExtent, float scissorLo, float scissorExtent,
                 uint32_t &origin, uint32_t &extent, uint32_t &first, uint32_t &last) {
    mp6::ao::receiver_axis(size, viewportLo, viewportExtent, scissorLo, scissorExtent, first, last);
    origin = first > 16 ? (first - 16) / 64 * 64 : 0;
    const uint32_t end = size - last > 16 ? last + 16 : size;
    extent = (end - origin + 63) / 64 * 64;
    // A whole axis keeps exactly the old image size.
    if (origin == 0 && extent >= size) extent = size;
}

// Render worker only: how long each camera's AO size has stayed the same.
struct RegionHistory { uint32_t width = 0, height = 0, frames = 0; };
std::array<RegionHistory, 16> g_regionHistory;

bool full_target() {
    return false;
}

UpstreamRegion upstream_region(const gfx::EncoderTaskContext &ctx, const Job &job) {
    const uint32_t targetWidth = std::max(ctx.targetWidth, 1u), targetHeight = std::max(ctx.targetHeight, 1u);
    UpstreamRegion region{.width = targetWidth, .height = targetHeight,
                          .scissor = {0, 0, targetWidth, targetHeight}};
    std::copy_n(job.params.viewport, 4, region.viewport);
    if (full_target()) return region;
    uint32_t first[2], last[2];
    region_axis(targetWidth, job.params.viewport[0], job.params.viewport[2], job.params.scissor[0],
                job.params.scissor[2], region.x, region.width, first[0], last[0]);
    region_axis(targetHeight, job.params.viewport[1], job.params.viewport[3], job.params.scissor[1],
                job.params.scissor[3], region.y, region.height, first[1], last[1]);
    region.scissor[0] = first[0];
    region.scissor[1] = first[1];
    region.scissor[2] = last[0] - first[0];
    region.scissor[3] = last[1] - first[1];
    // A settled camera takes a cached image near its own size, or makes one.
    // A camera whose size keeps changing (split-screen transitions) takes any
    // cached image that fits, else a full-target one, instead of creating
    // textures every frame; it gets its own size once it settles.
    bool settled = true;
    if (job.camera >= 0 && job.camera < int(g_regionHistory.size())) {
        auto &history = g_regionHistory[job.camera];
        if (history.width != region.width || history.height != region.height)
            history = {region.width, region.height, history.width ? 0u : 60u};        settled = ++history.frames > 60;
    }
    const uint64_t area = uint64_t(region.width) * region.height;
    if (!g_xegtao.fit_idle_scratch(region.width, region.height, settled ? area * 5 / 4 : UINT64_MAX) && !settled) {
        region.x = region.y = 0;
        region.width = targetWidth;
        region.height = targetHeight;
    }
    // The XeGTAO constants map the image's pixels through the viewport.
    for (int axis = 0; axis < 2; ++axis) {
        const float size = float(axis ? targetHeight : targetWidth);
        const float extent = float(axis ? region.height : region.width);
        region.viewport[axis] = (job.params.viewport[axis] * size - float(axis ? region.y : region.x)) / extent;
        region.viewport[axis + 2] = job.params.viewport[axis + 2] * size / extent;
    }
    return region;
}

void encode(const gfx::EncoderTaskContext &ctx, const wgpu::CommandEncoder &encoder,
            const void *payload, size_t, void *) {
    auto &job = payload_job(payload);
    release_earlier_leases(job.queuedFrame);
    bool skip = gfx::effect_output_unobserved();
#ifdef _WIN32
    const auto rayTracedAmbient = std::move(job.rayTracedAmbient);
    skip |= rayTracedAmbient && (rayTracedAmbient->composited || rayTracedAmbient->pending);
#endif
    if (skip) {
        job.composite = nullptr;
        job.release_inputs();
        if (job.skipComposite) job.available.store(true, std::memory_order_release);
        return;
    }
    init_worker(ctx.device);
    // The attachment is borrowed ONLY for this ordered task. Produce the same
    // R32 input before the EFB continuation can write it; no retained alias.
    unsigned aoWidth, aoHeight;
        mp6_ao_working_size(ctx.targetWidth, ctx.targetHeight, &aoWidth, &aoHeight);
#ifdef __EMSCRIPTEN__
    if (const unsigned step = g_governorStep.load(std::memory_order_relaxed))
        if (std::max(aoWidth, aoHeight) > kGovernorLimits[step])
            mp6_ao_working_size_with_limit(ctx.targetWidth, ctx.targetHeight, kGovernorLimits[step], &aoWidth, &aoHeight);
#endif
    if (g_xegtaoRequested) g_xegtao.note_frame(job.queuedFrame, ctx.targetWidth, ctx.targetHeight);
    // AO_UPSTREAM_PREPARATION_BEGIN
    bool upstream = false;
    uint32_t upstreamWidth = 0, upstreamHeight = 0;
    UpstreamRegion region;
    std::optional<XeGTAO::GTAOConstants> upstreamConstants;
    if (g_xegtaoRequested && !g_xegtao.unavailable()) {
        region = upstream_region(ctx, job);
        upstreamWidth = region.width;
        upstreamHeight = region.height;
        // Five upstream depth MIPs require a longest side of at least 16;
        // tinier views use the legacy path.
        if (std::max(upstreamWidth, upstreamHeight) >= 16) {
            upstreamConstants.emplace();
            if (mp6::xegtao::fill_parameters(upstreamWidth, upstreamHeight,
                    job.params.projection[0], job.params.projection[1],
                    job.params.projection[2], job.params.projection[3],
                    region.viewport, *upstreamConstants, 64.0f, g_xegtaoPolicy))
                upstream = g_xegtao.initialize(ctx.device, g_xegtaoPolicy);
        }
    }
    // AO_UPSTREAM_PREPARATION_END
    const bool previousUpstream = job.upstreamSignal;
    job.upstreamSignal = upstream;
    // Release idle upstream scratch on fallback. Outstanding worker leases and
    // encoded GPU commands retain their references; no texture is destroyed.
    // Per-job uniforms are still retired if this slot changes implementation.
    if (!upstream && previousUpstream) job.upstream = {};
    if (g_xegtaoRequested && !upstream) g_xegtao.release_idle_scratch();
    // XeGTAO shades at full resolution; the legacy path keeps its own policy.
    if (upstream) {
        aoWidth = upstreamWidth;
        aoHeight = upstreamHeight;
    }
    job.params.sizes[0] = float(ctx.targetWidth);
    job.params.sizes[1] = float(ctx.targetHeight);
    job.params.sizes[2] = float(aoWidth);
    job.params.sizes[3] = float(aoHeight);
    job.params.origin[0] = upstream ? float(region.x) : 0.0f;
    job.params.origin[1] = upstream ? float(region.y) : 0.0f;
    job.params.origin[2] = upstream ? upstreamConstants->DepthUnpackConsts.x : 0.0f;
    job.params.origin[3] = upstream ? upstreamConstants->DepthUnpackConsts.y : 0.0f;
    if (job.foliageWidth != ctx.targetWidth || job.foliageHeight != ctx.targetHeight) job.foliage = nullptr;
    const auto width = static_cast<uint32_t>(job.params.sizes[2]);
    const auto height = static_cast<uint32_t>(job.params.sizes[3]);
    if (!job.uniform) {
        const wgpu::BufferDescriptor desc{
            .label = "MP6 AO frame parameters", .usage = wgpu::BufferUsage::Uniform | wgpu::BufferUsage::CopyDst,
            .size = sizeof(Params),
        };
        job.uniformUpload.reset();
        job.uniform = ctx.device.CreateBuffer(&desc);
    }
    const bool reduced = !upstream && mp6_ao_reduced_depth();
    mp6::ao::ReceiverRegion shadingRegion;
    job.compositeRegion = {};
    if (reduced && !ao_debug_view() && !full_target()) {
        // Keep the original grids and sampling phase. Outside inside(uv)
        // the signal and both blur results are exactly the attachment clear.
        // The reduced depth grid also feeds full-size reconstruction, so
        // include the texel either side of a fractional viewport boundary.
        shadingRegion = mp6::ao::receiver_region(width, height, job.params.viewport, job.params.scissor);
        job.compositeRegion = mp6::ao::receiver_region(ctx.targetWidth, ctx.targetHeight,
                                                       job.params.viewport, job.params.scissor);
    }
    const auto image = reduced ? g_cameraWindows.select(job.queuedFrame, width, height, shadingRegion)
                               : mp6::ao::CameraImage{0, 0, width, height};
    if (reduced) {
        job.params.origin[0] = float(image.x);
        job.params.origin[1] = float(image.y);
    }
    // Even a subpixel crop can change which horizon probes are valid.
    // Select the simpler full-view shaders only for exact unit rectangles.
    job.splitView = reduced && !mp6::ao::whole_view(job.params.viewport, job.params.scissor);
    // The no-blur diagnostic reads the original full-height image. Select
    // its scalar composite once here, outside the per-pixel reconstruction.
    const bool noBlur = !upstream && mp6_enh_ao_ab_variant() == MP6_AO_AB_NO_BLUR;
    job.grouped = reduced && !noBlur && grouped_filter(job.splitView);
    assert(!job.grouped || !shadingRegion.clipped(width, height));
    const bool tiled = !upstream && g_tileSchedule.use(job, width, height);
    if (tiled) {
        auto images = g_tileSchedule.images.lock();
        if (!images || images->width != width || images->height != height) {
            images = std::make_shared<mp6::ao::TileImages>(ctx.device, width, height, job.grouped);
            g_tileSchedule.images = images;
        }
        if (job.tiles != images) {
            job.release_signal();
            job.tiles = std::move(images);
            job.ao = job.tiles->views;
        }
    } else if (upstream) {
        if (job.signal || job.blur || job.tiles) job.release_signal();
    } else {
        job.tiles.reset();
        wgpu::TextureDescriptor desc{
            .label = "MP6 AO visibility and normal",
            .usage = wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::TextureBinding,
            .size = {image.width, image.height, 1}, .format = wgpu::TextureFormat::RGBA16Float,
        };
        g_signalScratch.acquire(job.signal, ctx.device, desc, &job, job.queuedFrame);
        if (job.grouped) {
            desc.label = "MP6 AO horizontal visibility";
            desc.size.width = (image.width + 3u) / 4u;
        }
        g_blurScratch.acquire(job.blur, ctx.device, desc);
        if (job.grouped) {
            desc.label = "MP6 AO vertical visibility";
            desc.size = {image.width, (image.height + 3u) / 4u, 1};
            g_filteredScratch.acquire(job.filtered, ctx.device, desc, &job, job.queuedFrame);
        } else {
            job.filtered.reset();
        }
        job.ao = {job.signal->view, job.blur->view, job.grouped ? job.filtered->view : job.signal->view};
    }
    bool combineDepth = false;
    mp6::xegtao::AdapterParams adapter{};
    if (upstream) {
        // Both targets cover the AO region. The preparation shader maps
        // each pixel to the original target, including replicated edge texels.
        constexpr bool separateDepth = false;
        combineDepth = !separateDepth && !job.skipPasses && !mp6_ao_reduced_depth() &&
                       !gfx::ao_compatibility_mode() && job.params.origin[2] != 0.0f;
        adapter.depth[0] = job.params.origin[2];
        adapter.depth[1] = job.params.origin[3];
        adapter.depth[2] = job.params.depth[3];
        std::copy_n(job.params.viewport, 4, adapter.viewport);
        std::copy_n(job.params.scissor, 4, adapter.scissor);
        std::copy_n(job.params.origin, 4, adapter.origin);
    }
    // A nonzero unpack multiplier identifies a local receiver mask to
    // the composite. The separate adapter has its own copy of the constants.
    if (!combineDepth) job.params.origin[2] = 0.0f;
    job.uniformUpload.upload_if_changed(job.params, [&](const void *bytes, size_t size) {
        ctx.queue.WriteBuffer(job.uniform, 0, bytes, size);
    });
    job.preparedDepth = true;
    {
        const auto fullWidth = uint32_t(job.params.sizes[0]);
        const auto fullHeight = uint32_t(job.params.sizes[1]);
        // Mobile stores the prepared depth at the shading size (see
        // mp6_ao_reduced_depth); XeGTAO always consumes full resolution.
        // With canonical depth already in R32, only the receiver's yes/no
        // decision survives to composite. One normalized byte stores it exactly.
        const auto depthWidth = reduced || combineDepth ? image.width : fullWidth;
        const auto depthHeight = reduced || combineDepth ? image.height : fullHeight;
        const auto format = combineDepth ? wgpu::TextureFormat::R8Unorm : wgpu::TextureFormat::R32Float;
        const wgpu::TextureDescriptor depthDesc{
            .label = combineDepth ? "MP6 XeGTAO receiver mask" : "MP6 GTAO decal-free depth",
            .usage = wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::TextureBinding,
            .size = {depthWidth, depthHeight, 1}, .format = format,
        };
        g_depthScratch.acquire(job.cleanDepth, ctx.device, depthDesc, &job, job.queuedFrame);
        job.depth = job.cleanDepth->view;
        const bool decals = job.decalBefore && job.decalAfter &&
                            job.decalWidth == fullWidth && job.decalHeight == fullHeight;
        const bool inherited = job.inherited && job.inheritedWidth == fullWidth &&
                               job.inheritedHeight == fullHeight;
        const auto &pipeline = attachment_depth_pipeline(ctx.device, ctx.sampleCount > 1, decals, combineDepth);
        std::array<wgpu::BindGroupEntry, 6> entries{};
        entries[0] = {.binding = 0, .buffer = job.uniform, .size = sizeof(Params)};
        entries[1] = {.binding = 1, .textureView = ctx.depth};
        entries[2] = {.binding = 5, .textureView = job.foliage ? job.foliage : g_emptyFoliage};
        entries[3] = {.binding = 7, .textureView = inherited ? job.inherited : g_noInherited};
        uint32_t entryCount = 4;
        if (decals) {
            entries[entryCount++] = {.binding = 3, .textureView = job.decalBefore};
            entries[entryCount++] = {.binding = 4, .textureView = job.decalAfter};
        }
        const wgpu::BindGroupDescriptor bindingsDesc{
            .label = "MP6 GTAO exact decal coverage", .layout = pipeline.layout,
            .entryCount = entryCount, .entries = entries.data(),
        };
        auto bindings = gfx::cached_bind_group(bindingsDesc);
        wgpu::RenderPassColorAttachment colors[2]{
            {.view = job.depth, .loadOp = wgpu::LoadOp::Clear, .storeOp = wgpu::StoreOp::Store,
             .clearValue = {0.0, 0, 0, 0}},
        };
        if (combineDepth) {
            colors[1] = {
                .view = g_xegtao.canonical_depth_target(ctx.device, job.upstream, width, height),
                .loadOp = wgpu::LoadOp::Clear, .storeOp = wgpu::StoreOp::Store,
                .clearValue = {1.0, 0, 0, 0},
            };
        }
        const wgpu::RenderPassDescriptor desc{
            .label = "MP6 GTAO decal depth", .colorAttachmentCount = combineDepth ? 2u : 1u,
            .colorAttachments = colors,
#ifdef AURORA_GPU_STAT_ROWS
            .timestampWrites = gfx::gpu_pass_timestamps("AO depth preparation"),
#endif
        };
        if (!job.skipPasses) {
            auto pass = encoder.BeginRenderPass(&desc);
            pass.SetPipeline(pipeline.pipeline);
            pass.SetBindGroup(0, bindings);
            // The separate path stores full-target depth. The combined one
            // writes the local AO image, including its clamped border.
            if (upstream && !combineDepth) {
                pass.SetScissorRect(region.scissor[0], region.scissor[1], region.scissor[2], region.scissor[3]);
            } else if (combineDepth) {
                // Match the shader's clamp on replicated right/bottom texels.
                const auto *r = region.scissor;
                const uint32_t x = r[0] - region.x, y = r[1] - region.y;
                const uint32_t w = r[0] + r[2] == ctx.targetWidth ? width - x : r[2];
                const uint32_t h = r[1] + r[3] == ctx.targetHeight ? height - y : r[3];
                pass.SetScissorRect(x, y, w, h);
            } else if (shadingRegion.clipped(width, height)) {
                pass.SetScissorRect(shadingRegion.x - image.x, shadingRegion.y - image.y,
                                    shadingRegion.width, shadingRegion.height);
            }
            aurora::gfx::draw(pass, 3);
            pass.End();
        }
    }
    if (upstream) {
        const auto work = gfx::ao_compatibility_mode()
            ? mp6::xegtao::DispatchRegion{0, 0, width, height}
            : mp6::xegtao::dispatch_region(width, height, region.x, region.y, region.scissor);
        g_xegtao.encode(ctx.device, ctx.queue, encoder, job.upstream, job.depth, *upstreamConstants, adapter,
                        combineDepth, work);
        g_scratchLeases.push_back({&job, job.upstream.scratch.get(), job.queuedFrame});
    } else {
        if (tiled) {
            if (!g_compareDepth) g_compareDepth = mp6::ao::comparison_pipeline(ctx.device);
            job.tiles->mark(encoder, g_compareDepth, job.uniform, job.depth);
        }
        if (!job.skipPasses) init_signal_pipelines(ctx.device, job.splitView);
        const auto &pipelines = g_preparedPipelines[job.splitView];
        // The no-blur measurement uses the original signal. Otherwise
        // the third view holds the final result, even for partial updates.
        const size_t passCount = job.skipPasses ? 0 : (noBlur ? 1 : pipelines.size());
        for (size_t i = 0; i < passCount; ++i) {
            auto bindings = make_bind_group(ctx.device, job, i ? job.ao[i - 1] : nullptr);
            const bool grouped = job.grouped && i != 0;
            const wgpu::RenderPassColorAttachment color{
                .view = job.ao[i], .loadOp = tiled ? wgpu::LoadOp::Load : wgpu::LoadOp::Clear, .storeOp = wgpu::StoreOp::Store,
                .clearValue = grouped ? wgpu::Color{1, 1, 1, 1} : wgpu::Color{1, 0, 0, 0},
            };
            const wgpu::RenderPassDescriptor passDesc{
                .label = "MP6 ambient occlusion / denoise", .colorAttachmentCount = 1, .colorAttachments = &color,
#ifdef AURORA_GPU_STAT_ROWS
                .timestampWrites = gfx::gpu_pass_timestamps(i == 0 ? "GTAO" : (i == 1 ? "AO blur X" : "AO blur Y")),
#endif
            };
            auto pass = encoder.BeginRenderPass(&passDesc);
            pass.SetPipeline(pipelines[i]);
            pass.SetBindGroup(0, bindings);
            if (shadingRegion.clipped(width, height))
                pass.SetScissorRect(shadingRegion.x - image.x, shadingRegion.y - image.y,
                                    shadingRegion.width, shadingRegion.height);
            if (g_fullscreenTile) {
                pass.SetVertexBuffer(0, tiled ? job.tiles->tiles : g_fullscreenTile);
                aurora::gfx::draw(pass, 4, tiled ? job.tiles->columns * job.tiles->rows : 1);
            } else {
                aurora::gfx::draw(pass, 3);
            }
            pass.End();
        }
    }
    job.composite = upstream ? make_upstream_composite_bind_group(ctx.device, job) :
                    make_bind_group(ctx.device, job, job.ao[noBlur ? 0 : 2], true);
    // Encoded commands and the composite bindings own the remaining reads.
    // An idle job must not pin old full-resolution snapshot views.
    job.release_inputs();
    if (job.skipComposite) {
        // No composite draw was queued: release the slot here instead.
        job.composite = nullptr;
        end_lease(job);
        job.available.store(true, std::memory_order_release);
    }
}

void draw_composite(const gfx::DrawContext &ctx, const wgpu::RenderPassEncoder &pass,
                    const wgpu::BindGroup &bindings, bool preparedDepth, bool upstreamSignal,
                    bool splitView, bool grouped, const mp6::ao::ReceiverRegion &region) {
    if (upstreamSignal) init_upstream_composite(ctx.device);
    auto found = std::find_if(g_compositePipelines.begin(), g_compositePipelines.end(), [&](const auto &p) {
        return p.color == ctx.colorFormat && p.depth == ctx.depthFormat && p.samples == ctx.sampleCount &&
               p.motion == ctx.motionFormat && p.material == ctx.materialFormat &&
               p.preparedDepth == preparedDepth && p.upstreamSignal == upstreamSignal &&
               p.splitView == splitView && p.grouped == grouped;
    });
    if (found == g_compositePipelines.end()) {
        g_compositePipelines.push_back({ctx.colorFormat, ctx.depthFormat, ctx.sampleCount, ctx.motionFormat,
            ctx.materialFormat,
            make_pipeline(ctx.device, AoEntryComposite, ctx.colorFormat, ctx.depthFormat, ctx.sampleCount,
                          {.preparedDepth = preparedDepth, .upstreamComposite = upstreamSignal,
                           .splitView = splitView, .grouped = grouped,
                           .motion = ctx.motionFormat, .material = ctx.materialFormat}),
            preparedDepth, upstreamSignal, splitView, grouped});
        found = g_compositePipelines.end() - 1;
    }
    pass.SetViewport(0, 0, float(ctx.targetWidth), float(ctx.targetHeight), 0, 1);
    if (region.clipped(ctx.targetWidth, ctx.targetHeight))
        pass.SetScissorRect(region.x, region.y, region.width, region.height);
    else
        pass.SetScissorRect(0, 0, ctx.targetWidth, ctx.targetHeight);
    pass.SetPipeline(found->pipeline);
    pass.SetBindGroup(0, bindings);
    aurora::gfx::draw(pass, 3);
}

void composite(const gfx::DrawContext &ctx, const wgpu::RenderPassEncoder &pass,
               const void *payload, size_t, void *) {
    auto &job = payload_job(payload);
    if (job.composite) {
        draw_composite(ctx, pass, job.composite, job.preparedDepth, job.upstreamSignal,
                       job.splitView, job.grouped, job.compositeRegion);
    }
    // Aurora restores the GX viewport, scissor and pipeline state afterwards.
    // The next encoder task seals/enqueues this EFB pass before it can acquire
    // scratch. Same-queue command order, not available/GPU completion, makes
    // its texture writes follow this final read. A rejected composite never
    // releases its lease, so a later encode allocates a separate bundle.
    job.composite = nullptr;
    end_lease(job);
    job.available.store(true, std::memory_order_release);
}

void foliage_seed(const gfx::DrawContext &ctx, const wgpu::RenderPassEncoder &pass,
                  const void *payload, size_t, void *) {
    FoliageSeedJob *job;
    std::memcpy(&job,payload,sizeof(job));
    // Only subsequent GX coverage draws read this private depth attachment.
    // Their scissor union bounds both the MSAA and R32 snapshot seeds.
    const auto area = ctx.gxBounds;
    if (!area.width || !area.height) {
        job->available.store(true, std::memory_order_release);
        return;
    }
    init_worker(ctx.device);
    auto found=std::find_if(g_seedPipelines.begin(),g_seedPipelines.end(),[&](const auto &p) {
        return p.color==ctx.colorFormat && p.depth==ctx.depthFormat && p.samples==ctx.sampleCount &&
               p.sourceSamples==job->sourceSamples && p.motion==ctx.motionFormat;
    });
    if (found==g_seedPipelines.end()) {
        g_seedPipelines.push_back({ctx.colorFormat,ctx.depthFormat,ctx.sampleCount,job->sourceSamples,
            ctx.motionFormat,
            make_pipeline(ctx.device, AoEntryFoliageSeed, ctx.colorFormat, ctx.depthFormat, ctx.sampleCount,
                          {.seedDepthSamples = job->sourceSamples, .motion = ctx.motionFormat})});
        found=g_seedPipelines.end()-1;
    }
    // The seed entry only reads binding 1, but the explicit AO layout also
    // declares an unused uniform. Supply a small immutable zero buffer.
    const std::array entries{
        wgpu::BindGroupEntry{.binding=0,.buffer=g_seedUniform,.size=sizeof(Params)},
        wgpu::BindGroupEntry{.binding=1,.textureView=job->depth},
    };
    const auto &layout = job->sourceSamples ? g_seedDepthLayouts[job->sourceSamples>1 ? 1 : 0] : g_aoLayout;
    const wgpu::BindGroupDescriptor desc{.layout=layout,.entryCount=entries.size(),.entries=entries.data()};
    auto bindings=gfx::cached_bind_group(desc);
    pass.SetViewport(0,0,float(ctx.targetWidth),float(ctx.targetHeight),0,1);
    pass.SetScissorRect(area.x, area.y, area.width, area.height);
    pass.SetPipeline(found->pipeline); pass.SetBindGroup(0,bindings); aurora::gfx::draw(pass, 3);
    job->available.store(true,std::memory_order_release);
}
} // namespace

/* A recorded AO key (the bundled seed is recorded on a PC) asks for this
 * device's variant: its target formats and sample count for the passes that
 * draw into the scene, and the platform's shader variants (WebGPU
 * compatibility mode, the phones' reduced-resolution depth), which the PC
 * recording never uses. */
static bool replay_cached_pipeline(void *data, size_t size) {
    if (size != sizeof(AoPipelineKey)) return false;
    AoPipelineKey key;
    std::memcpy(&key, data, sizeof(key));
    if (key.entry >= AoEntryCount) return false;
    if (key.entry == AoEntryComposite || key.entry == AoEntryFoliageSeed) {
        key.color = static_cast<uint32_t>(gfx::color_format()) | (key.color & AoKeyTargetBits);
        key.depth = static_cast<uint32_t>(gfx::depth_format());
        key.samples = gfx::sample_count();
        if (key.seedDepthSamples) key.seedDepthSamples = gfx::sample_count();
    }
    const bool preparedDepth = key.flags & AoKeyPreparedDepth;
    const bool reduced = preparedDepth && mp6_ao_reduced_depth();
    // Remap PC and older mobile recordings to the device's one layout for
    // both whole-image and partial updates.
    const bool tiled = reduced && key.entry <= AoEntryBlurY && tile_layout_enabled();
    key.flags = (key.flags & (AoKeyComposite | AoKeyPreparedDepth)) |
                (gfx::ao_compatibility_mode() ? AoKeyCompatibility : 0u) |
                (tiled ? AoKeyTiles : 0u) | (reduced ? AoKeyReducedDepth : 0u) |
                (reduced && grouped_filter(key.flags & AoKeySplitView) ? AoKeyGrouped : 0u) |
                (reduced && (key.flags & AoKeySplitView) ? AoKeySplitView : 0u) |
                (preparedDepth && ao_debug_view() ? AoKeyDebugView : 0u);
    std::memcpy(data, &key, sizeof(key));
    return true;
}

/* AO's pipelines go through the unified pipeline cache as their own type.
 * Registered before the first-launch shader build (main_native.c), so the
 * recorded AO pipelines are part of it, and again here for safety. */
extern "C" void mp6_ao_register_pipeline_type(void) {
    if (g_pipelineType == gfx::InvalidPipelineType)
        g_pipelineType = gfx::register_pipeline_type({.name = "mp6.ambient_occlusion", .version = 1,
                                                       .create = create_cached_pipeline,
                                                       .replay = replay_cached_pipeline});
}

// A frame begins in two halves. The tick half is what the game's draw code
// keeps about its own cameras; the frame half is what decoding a frame uses
// (snapshots, jobs). With a frame thread they run on different threads, the
// tick half when a tick starts recording and the frame half for every frame
// that thread decodes.
extern "C" void mp6_ao_begin_tick(void) {
    mp6_rt_begin_tick();
    t_coverageCamera = -1;
    t_coverageMaterial = false;
    t_materialTaken = {};
    for (auto &epoch:g_depthEpochs) epoch={};
    g_depthOwnerCount = 0;
    g_cameraRectValid = {};
    g_inheritChecked = {};
    g_depthWriter = -1;
}

extern "C" void mp6_ao_begin_frame(void) {
    mp6_ao_begin_tick();
    mp6_ao_begin_frame_decode();
}

extern "C" void mp6_ao_begin_frame_decode(void) {
    ++g_frame;
    mp6_rt_begin_frame_decode();
#ifdef __EMSCRIPTEN__
    {
        const int level = EM_ASM_INT({ return (Module.mp6GpuLevel | 0); });
        if (level != g_budgetLevel) {
            g_budgetLevel = level;
            gfx::set_texture_idle_seconds(level >= 1 ? 1 : 0);
        }
    }
#endif
    // A skipped composite cannot release its slot. Reclaim it when the
    // worker retires that frame. Submitted GPU commands own their references.
    // Retain the idle textures separately to avoid reallocating a 15 MB
    // depth copy whenever the renderer falls a frame behind.
#if defined(__ANDROID__) || defined(__EMSCRIPTEN__)
    constexpr uint64_t idleFrames = 120;
#else
    constexpr uint64_t idleFrames = 14400;
#endif
    // A four-camera scene can consume eight coverage seeds per frame.
    // Use the worker's actual progress even when hidden draws were skipped.
    const uint64_t retired = gfx::retired_frame_id();
    for (auto &seed : g_foliageSeeds) {
        if (seed.frame > retired) continue;
        seed.depth = nullptr;
        seed.frame = UINT64_MAX;
        seed.available.store(true, std::memory_order_release);
    }
    for (auto &job : g_jobs) {
        if (job.frame == UINT64_MAX) continue;
        if (!job.available.load(std::memory_order_acquire)) {
            if (job.queuedFrame > retired) continue;
            job.composite = nullptr;
            job.release_inputs();
            // Only the render worker touches the XeGTAO scratch pointer.
            // release_earlier_leases() runs before its next encode.
            job.available.store(true, std::memory_order_release);
        }
        if (g_frame - job.frame < (g_budgetLevel >= 2 ? 2u : g_budgetLevel >= 1 ? 10u : idleFrames)) continue;
        if (!job.signal && !job.blur && !job.tiles && !job.cleanDepth) continue;
        job.release_signal();
        job.cleanDepth.reset();
        job.composite = nullptr;
        job.depth = nullptr;
    }
#ifdef __EMSCRIPTEN__
    {
        // Frame-rate feedback stands in for GPU timers, which Safari cannot
        // read safely. The target is the display's refresh.
        // Below 92% of it with AO in most frames, AO steps
        // down once per second; a step that does not raise the frame rate by
        // 3% is undone and step-downs pause for 30 s (the frame is limited by
        // something else). Five seconds at 97%+ steps back up. Windows under
        // 30 FPS (loading, backgrounding) are ignored.
        using Clock = std::chrono::steady_clock;
        static Clock::time_point start = Clock::now();
        static unsigned frames = 0, aoFrames = 0, good = 0, hold = 0;
        static double target = 0, beforeStep = 0;
        // Only frames that reach the screen make the frame rate. Smooth
        // mode records every tick frame hidden and shows the frames
        // around it: counted too, 71 shown frames a second read as 131,
        // above a 120 Hz target, and AO never stepped down.
        if (!aurora_frame_hidden()) ++frames;
        if (g_applyOrdinal > 0) ++aoFrames;
        const double seconds = std::chrono::duration<double>(Clock::now() - start).count();
        if (seconds >= 1.0) {
            Mp6DisplayInfo display{};
            if (!target || !(frames & 7)) {
                const int hz = mp6_display_info_get(&display) && display.refreshHz > 0 ? display.refreshHz : 60;
                target = hz < 30 ? 30 : hz > 240 ? 240 : hz;
            }
            const double fps = frames / seconds;
            const unsigned step = g_governorStep.load(std::memory_order_relaxed);
            if (hold) --hold;
            // Loading and backgrounding show a handful of frames. Half the
            // target was that floor at 60 Hz; on a 120 Hz panel it also
            // ignored a phone held at 50-59 FPS by AO itself.
            if (fps < std::min(target * 0.5, 30.0)) {
                good = 0;
            } else if (beforeStep > 0) {
                if (fps < beforeStep * 1.03) {
                    g_governorStep.store(step - 1, std::memory_order_relaxed);
                    hold = 30;
                }
                beforeStep = 0;
            } else if (!hold && aoFrames * 2 >= frames && fps < target * 0.92 &&
                       step + 1 < std::size(kGovernorLimits)) {
                g_governorStep.store(step + 1, std::memory_order_relaxed);
                beforeStep = fps;
                good = 0;
            } else if (fps >= target * 0.97 && step > 0) {
                if (++good >= 5) { g_governorStep.store(step - 1, std::memory_order_relaxed); good = 0; }
            } else {
                good = 0;
            }
            start = Clock::now();
            frames = aoFrames = 0;
        }
    }
#endif
    g_applyOrdinal = 0;
    for (auto &decal : g_decals) decal = {};
    for (auto &inherited : g_inherited) inherited = {};
#ifdef _WIN32
    g_rayTracedAmbient = {};
    g_material = {};
#endif
    for (auto &foliage:g_foliage) foliage={};
    g_coverage = {};

    // Registered before the first scene loads, so recorded AO pipelines are
    // prewarmed with their scene (create_cached_pipeline).
    mp6_ao_register_pipeline_type();
#ifdef __ANDROID__
    // The bundled scene sets need not contain AO. Start its fixed passes
    // while the menu is up, using exactly the keys a cached scene replays.
    constexpr bool useXeGtao = mp6::xegtao::default_enabled;
    if (!g_requestedSignalPipelines && g_pipelineType != gfx::InvalidPipelineType &&
        mp6_ao_reduced_depth() && mp6_enh_ambient_occlusion() && !useXeGtao) {
        g_requestedSignalPipelines = true;
        for (const auto entry : {AoEntryAo, AoEntryBlurX, AoEntryBlurY, AoEntryComposite}) {
            AoPipelineKey key{
                .entry = entry,
                .color = static_cast<uint32_t>(wgpu::TextureFormat::RGBA16Float),
                .depth = static_cast<uint32_t>(wgpu::TextureFormat::Undefined),
                .samples = 1,
                .flags = AoKeyPreparedDepth | (entry == AoEntryComposite ? AoKeyComposite : 0u),
            };
            if (replay_cached_pipeline(&key, sizeof(key)))
                gfx::prewarm_custom_pipeline(g_pipelineType, &key, sizeof(key));
        }
    }
#endif
}

extern "C" int mp6_ao_camera_tracking(void) {
    return mp6_enh_ambient_occlusion() || mp6_scene_post_active() || mp6_rt_active();
}

// Inherited depth bookkeeping for mp6_ao_camera_begin / mp6_ao_depth_cleared.
void inherited_camera_begin(int camera, uint64_t serial) {
    g_inheritChecked[camera]=false;
    // The camera that drew until now leaves its depth to the ones after it.
    if (g_depthWriter>=0 && g_cameraRectValid[g_depthWriter] && serial!=g_depthWriterSerial) {
        if (g_depthOwnerCount<g_depthOwners.size()) g_depthOwners[g_depthOwnerCount++]=g_cameraRect[g_depthWriter];
        else g_depthOwners.back()={{0,0},{1,1}};
    }
    g_depthWriter=camera;
    g_depthWriterSerial=serial;
}

// Nothing an earlier camera left survives inside the cleared viewport, and
// the clear itself is not this camera's scene.
// The decoder's count of EFB depth writes. MP6_FT_VERIFY=1 also reads the
// same fact from the stream captured so far (frame_interp.c) and counts how
// often the two disagree about "did depth change since the last question";
// that is the only thing this count is ever used for.
extern "C" int mp6_fi_scan_depth_serial(uint64_t *serial, uint32_t *frame);

// ---- A tick that only records (mp6_ft_noting, include/mp6_frame_thread.h) ----
// The hooks below then note a marker and return what they would have returned;
// their real work runs when the tick's frame is decoded from the recording
// (mp6_ft_tick_decode), each at its marker. What the tick's own draw code asks
// about the passes it opened is kept here, on the game side.

static void reset_camera_resources(int camera) {
    // A deferred camera must drop its previous inherited view at the
    // reset marker, after the preceding camera has consumed its own view.
    g_inherited[camera] = {};
    g_decals[camera] = {};
    g_foliage[camera] = {};
#ifdef _WIN32
    g_material[camera] = {};
#endif
}

// The camera's snapshots stop being its own from this point of the stream on.
static void camera_resources_end(int camera) {
    t_materialTaken[camera] = false;
    if (mp6_ft_noting()) mp6_fi_note_ao_reset(camera);
    else reset_camera_resources(camera);
}

extern "C" void mp6_ao_camera_reset_recorded(int camera) {
    if (camera < 0 || camera >= int(g_decals.size())) return;
    reset_camera_resources(camera);
}

// What each hook does in a recording tick: the marker its real work will be
// run at, and the answer the tick's draw code gets.
static int record_cover_begin(int camera) {
    if (mp6_enh_ao_ab_variant()==MP6_AO_AB_NO_FOLIAGE || camera < 0 || camera >= int(g_foliage.size()) ||
        t_coverageCamera != -1) return 0;
    t_coverageCamera = camera;
    t_coverageMaterial = false;
    mp6_fi_note_ao_foliage(camera,0);
    return 1;
}

static void record_cover_end(int camera) {
    if (camera < 0 || camera != t_coverageCamera || t_coverageMaterial) return;
    mp6_fi_note_ao_foliage(camera,1);
    t_coverageCamera = -1;
}

#ifdef _WIN32
static int record_material_begin(int camera) {
    if (!mp6_rt_lighting_active() || camera < 0 || camera >= int(g_foliage.size()) ||
        t_coverageCamera != -1) return 0;
    t_coverageCamera = camera;
    t_coverageMaterial = true;
    mp6_fi_note_rt_material(camera, 0);
    return 1;
}

static int record_material_from_target(int camera) {
    if (camera < 0 || camera >= int(g_material.size()) || !mp6_rt_lighting_active() ||
        t_coverageCamera != -1 || !mp6_rt_single_draw()) return 0;
    t_materialTaken[camera] = true;
    mp6_fi_note_rt_material_target(camera);
    return 1;
}

static void record_material_end(int camera) {
    if (!t_coverageMaterial || camera != t_coverageCamera) return;
    t_materialTaken[camera] = true;
    mp6_fi_note_rt_material(camera, 1);
    t_coverageCamera = -1;
    t_coverageMaterial = false;
}
#endif

// What can be told without the renderer; the rest is checked when the marker
// is run.
static void record_apply(const Mp6AoView *view) {
    if (!mp6_enh_ambient_occlusion() || !view || mp6_enh_ao_ab_variant() == MP6_AO_AB_NO_APPLY) return;
    for (float value : view->projection) if (!std::isfinite(value) || value <= 0) return;
    if (view->projection[3] <= view->projection[2] || view->viewport[2] <= 0 || view->viewport[3] <= 0 ||
        view->depthRange[1] <= view->depthRange[0]) return;
    mp6_fi_note_ao(view);
}

// Single-sample coverage can read the EFB directly. The compatibility
// schedule only matters when ambient occlusion actually runs.
extern "C" int mp6_ft_defer_supported(int threaded) {
    if (gfx::efb_sample_count() == 1)
        return (!gfx::ao_compatibility_mode() || !mp6_enh_ambient_occlusion()) && !mp6_rt_batch_enabled();
#ifdef _WIN32
    // Immediate depth queries decode all native shadow maps at the first
    // camera, before later cameras animate their players. Let the game
    // thread decode the tick after every view has finished posing. MSAA
    // still needs the separate material and sample-zero depth passes.
    return !threaded && gfx::efb_sample_count() == 4 && mp6_rt_active() &&
           !gfx::ao_compatibility_mode() && !mp6_rt_batch_enabled();
#else
    (void)threaded;
    return 0;
#endif
}

static uint64_t depth_write_serial() {
    if (mp6_ft_noting()) {
        uint64_t recorded = 0;
        uint32_t frame = 0;
        return mp6_fi_scan_depth_serial(&recorded, &frame) ? recorded : 0;
    }
    const uint64_t decoded=gfx::efb_depth_write_serial();
    return decoded;
}

void inherited_depth_cleared(int camera) {
    g_inheritChecked[camera]=true;
    g_depthWriterSerial=depth_write_serial();
    if (!g_cameraRectValid[camera]) return;
    const auto &clear=g_cameraRect[camera];
    size_t kept=0;
    for (size_t i=0; i<g_depthOwnerCount; ++i) {
        const auto &owner=g_depthOwners[i];
        if (!(owner.lo[0]>=clear.lo[0] && owner.lo[1]>=clear.lo[1] &&
              owner.hi[0]<=clear.hi[0] && owner.hi[1]<=clear.hi[1])) g_depthOwners[kept++]=owner;
    }
    g_depthOwnerCount=kept;
}

#ifdef _WIN32
extern "C" void mp6_rt_camera_epoch_begin(int camera);
#endif

#ifdef __ANDROID__
static bool defer_hidden_camera() {
    return g_depthWriter < 0 && !mp6_ft_noting() && gfx::efb_sample_count() == 4 &&
           mp6_enh_ambient_occlusion() && !mp6_rt_batch_enabled() && !mp6_rt_active() &&
           aurora_frame_hidden() && !gfx::is_offscreen();
}
#endif

extern "C" void mp6_ao_camera_begin(int camera) {
    if (camera<0 || camera>=int(g_depthEpochs.size())) return;
#ifdef _WIN32
    mp6_rt_camera_epoch_begin(camera);
#endif
    // The game may mutate Hu3DCamera after this boundary.  The HSF adapter
    // records the immutable values immediately after each Hu3DCameraSet;
    // invalidate any previous scope before the new camera starts.
    mp6_ao_camera_snapshot_reset(camera);
    camera_resources_end(camera);
    auto &epoch=g_depthEpochs[camera];
    epoch={};
    if (mp6_ao_camera_tracking()) {
        const uint64_t serial=depth_write_serial();
#ifdef __ANDROID__
        if (defer_hidden_camera()) mp6_ft_defer_hidden_scene(serial);
#endif
        inherited_camera_begin(camera,serial);
        mp6_ao_depth_epoch_reset(&epoch,serial);
    }
}

extern "C" void mp6_ao_camera_consume(int camera) {
    if (camera<0 || camera>=int(g_depthEpochs.size())) return;
    mp6_ao_depth_epoch_consume(&g_depthEpochs[camera]);
}

extern "C" void mp6_ao_camera_exclude(int camera) {
    if (camera<0 || camera>=int(g_depthEpochs.size())) return;
#ifdef _WIN32
    mp6_rt_flush(); // 2D or copy work follows: the cameras so far must be lit
#endif
    if (!mp6_ao_camera_tracking()) return;
    // This is a semantic boundary supplied by selector code: subsequent
    // commands are orthographic/UI/copy work and must never shade the 3D
    // receiver.  It does not drain GX or touch unrelated cameras.
    mp6_ao_depth_epoch_exclude(&g_depthEpochs[camera]);
    mp6_ao_camera_snapshot_reset(camera);
    mp6_ao_foliage_render(camera,0);
#ifdef _WIN32
    mp6_rt_material_render(camera, 0);
#endif
    camera_resources_end(camera);
}

extern "C" void mp6_ao_depth_cleared(int camera) {
    if (camera<0 || camera>=int(g_depthEpochs.size())) return;
    if (!mp6_ao_camera_tracking()) return;
    // The clear quad itself writes depth, but leaves no scene geometry for AO.
    mp6_ao_camera_begin(camera);
    inherited_depth_cleared(camera);
    // A camera can render a texture, clear, then draw an unrelated scene with
    // a different projection in the same tick (the opening book does this).
    // The old foreground list survived that boundary and replayed its cutouts
    // over the finished book at the new FOV, producing displaced silhouettes.
    // Retire all receiver-dependent data with its depth, not just the epoch.
    mp6_ao_foliage_render(camera,0);
#ifdef _WIN32
    mp6_rt_material_render(camera, 0);
#endif
    camera_resources_end(camera);
}

extern "C" int mp6_ao_camera_depth_open(int camera) {
    if (camera<0 || camera>=int(g_depthEpochs.size())) return 0;
    const auto &epoch=g_depthEpochs[camera];
    // Consumed, excluded, and not-yet-admitted scopes cannot use the serial;
    // avoid touching the bridge/FIFO for duplicate ends and UI boundaries.
    return epoch.valid && !epoch.consumed && !epoch.excluded;
}

extern "C" int mp6_ao_camera_has_depth(int camera) {
    if (!mp6_ao_camera_tracking() || !mp6_ao_camera_depth_open(camera)) return 0;
    return mp6_ao_depth_epoch_has_writes(&g_depthEpochs[camera],depth_write_serial());
}

#ifdef _WIN32
extern "C" void mp6_ao_full_efb_depth_cleared(int camera) {
    mp6_ao_depth_cleared(camera);
    g_depthOwnerCount=0;
}
#endif

static bool begin_scene_depth_pass(int camera) {
    if (camera < 0 || camera >= int(g_foliage.size()) || g_coverage.camera != -1) return false;
    // Coverage draws only test depth. Read the original single-sample EFB
    // attachment directly instead of copying it into a private depth target.
    // MSAA retains its explicit sample-zero seed; Mali retains its tested path.
    unsigned width=0, height=0;
    if (!gfx::ao_compatibility_mode() && gfx::create_pass_with_readonly_efb_depth(width,height)) {
        g_coverage = {.camera = camera};
        return 1;
    }
    FoliageSeedJob *job=nullptr;
    const auto frame = gfx::recording_frame_id();
    for (auto &candidate:g_foliageSeeds)
        if (candidate.frame!=frame && candidate.available.load(std::memory_order_acquire)) { job=&candidate; break; }
    if (!job) return 0;
    gfx::ResolvedTargets targets;
    gfx::BorrowedPassDepth source;
    // The seed executes before the offscreen bracket ends, hence before any
    // resumed EFB writes. Sample zero is identical to the old R32 snapshot.
    // Keep the verified Mali schedule until it can be tested on that device.
    if (!gfx::ao_compatibility_mode() && gfx::create_pass_from_efb_depth(source)) {
        targets.depth=std::move(source.view);
        targets.width=source.width; targets.height=source.height;
    } else if (!gfx::create_coverage_pass(targets)) {
        if (!gfx::resolve_frame_effect({.color=false,.depth=true},targets) || !targets.depth || !targets.width || !targets.height) return 0;
        if (!gfx::create_pass(targets.width,targets.height)) return 0;
    }
    if (g_foliageSeedType==gfx::InvalidDrawType)
        g_foliageSeedType=gfx::register_draw_type({.label="MP6 foliage receiver coverage",.draw=foliage_seed});
    job->frame=frame; job->depth=targets.depth;
    job->sourceSamples=source.sampleCount;
    job->available.store(false,std::memory_order_relaxed);
    if (!gfx::push_frame_effect_draw(g_foliageSeedType,&job,sizeof(job))) {
        gfx::ResolvedTargets discarded; gfx::resolve_pass({.color=false,.depth=false},discarded);
        job->available.store(true,std::memory_order_release); return 0;
    }
    g_coverage = {.camera = camera, .depthSamples = source.sampleCount};
    return 1;
}

extern "C" int mp6_ao_foliage_begin(int camera) {
    if (mp6_ft_noting()) return record_cover_begin(camera);
    if (ao_camera_budget_full()) return 0;
    if (mp6_enh_ao_ab_variant()==MP6_AO_AB_NO_FOLIAGE || !begin_scene_depth_pass(camera)) return 0;
    mp6_fi_note_ao_foliage(camera,0);
    return 1;
}

#ifdef _WIN32
extern "C" uint32_t mp6_rt_material_fog_revision(void) {
    return aurora_gx_fog_revision();
}

extern "C" int mp6_rt_material_begin(int camera) {
    if (mp6_ft_noting()) return record_material_begin(camera);
    if (!mp6_rt_lighting_active() || !begin_scene_depth_pass(camera)) return 0;
    g_coverage.material = true;
    g_material[camera] = {};
    g_material[camera].fog = aurora_gx_suspend_fog();
    mp6_fi_note_rt_material(camera, 0);
    return 1;
}

// The receivers of this camera wrote the material target from their own
// draws. Take the fog they used, as the separate pass did when it began.
extern "C" int mp6_rt_material_from_target(int camera) {
    if (mp6_ft_noting()) return record_material_from_target(camera);
    if (camera < 0 || camera >= int(g_material.size()) || !mp6_rt_lighting_active() ||
        g_coverage.camera != -1) return 0;
    uint32_t width = 0, height = 0;
    auto view = gfx::material_snapshot_view(width, height);
    if (!view || !gfx::recording_material_pass()) return 0;
    auto &material = g_material[camera];
    material = {};
    material.fog = aurora_gx_suspend_fog();
    aurora_gx_restore_fog(material.fog.type);
    material.albedo = {std::move(view), width, height};
    material.fromTarget = true;
    mp6_fi_note_rt_material_target(camera);
    return 1;
}

extern "C" void mp6_rt_material_end(int camera) {
    if (mp6_ft_noting()) { record_material_end(camera); return; }
    if (!g_coverage.material || camera != g_coverage.camera) return;
    gfx::ResolvedTargets targets;
    const bool resolved = gfx::resolve_frame_effect({.color=true,.depth=false}, targets);
    auto &material = g_material[camera];
    aurora_gx_restore_fog(material.fog.type);
    if (resolved && targets.color)
        material.albedo = {std::move(targets.color), targets.width, targets.height};
    else
        material = {};
    mp6_fi_note_rt_material(camera, 1);
    g_coverage = {};
}

#endif
extern "C" unsigned mp6_coverage_depth_samples(void) {
    // Record the same sample offset and depth test as the later seed
    // pass. Single-sample coverage reads the EFB without a seed.
#ifdef __ANDROID__
    // Only a coverage bracket borrowing the MSAA depth attachment needs
    // sample-zero alignment. Compatibility mode seeds from single-sample R32.
    if (mp6_ft_noting())
        return !mp6_ft_recorded() && t_coverageCamera >= 0 && !gfx::ao_compatibility_mode() &&
               gfx::efb_sample_count() == 4 ? 4u : 0u;
#else
    if (mp6_ft_noting()) return !mp6_ft_recorded() && gfx::efb_sample_count() == 4 ? 4u : 0u;
#endif
#ifdef _WIN32
    // A character can need a silhouette before we begin the coverage
    // pass. Predict its seed from the EFB during immediate draws too.
    if (g_coverage.camera < 0)
        return !gfx::ao_compatibility_mode() && gfx::efb_sample_count() == 4 ? 4u : 0u;
#endif
    return g_coverage.depthSamples;
}

extern "C" void mp6_ao_foliage_end(int camera) {
    if (mp6_ft_noting()) { record_cover_end(camera); return; }
    if (camera < 0 || camera != g_coverage.camera || g_coverage.material) return;
    gfx::ResolvedTargets targets;
    if (gfx::resolve_frame_effect({.color=true,.depth=false},targets) && targets.color)
        g_foliage[camera]={targets.color,targets.width,targets.height};
    mp6_fi_note_ao_foliage(camera,1);
    g_coverage = {};
}

extern "C" void mp6_ao_capture_inherited(int camera) {
    if ((!mp6_enh_ambient_occlusion() && !mp6_rt_active()) ||
        camera<0 || camera>=int(g_inherited.size())) return;
    if (mp6_ft_noting()) { mp6_fi_note_ao_inherited(camera); return; }
    if (ao_camera_budget_full()) return;
    gfx::ResolvedTargets targets;
    if (!gfx::resolve_frame_effect({.color = false, .depth = true}, targets) || !targets.depth) {
        g_inherited[camera]={};
        return;
    }
    // After resolve_pass drained GX: replays take the snapshot at this point too.
    mp6_fi_note_ao_inherited(camera);
    g_inherited[camera]={targets.depth,{},targets.width,targets.height};
}

extern "C" void mp6_ao_camera_view(const Mp6AoView *view) {
    if (!view || view->camera<0 || view->camera>=int(g_cameraRect.size())) return;
    const int camera=view->camera;
    // Where the camera draws: its viewport cut by its scissor.
    DepthRect rect;
    for (int axis=0; axis<2; ++axis) {
        rect.lo[axis]=std::max(view->viewport[axis],view->scissor[axis]);
        rect.hi[axis]=std::min(view->viewport[axis]+view->viewport[axis+2],view->scissor[axis]+view->scissor[axis+2]);
    }
    g_cameraRect[camera]=rect;
    g_cameraRectValid[camera]=true;
    if (g_inheritChecked[camera] || camera!=g_depthWriter) return;
    g_inheritChecked[camera]=true;
    if (!mp6_enh_ambient_occlusion() && !mp6_rt_active()) return;
#ifdef __EMSCRIPTEN__
    if (view->viewport[2]*view->viewport[3]<0.2f) return; /* mp6_ao_apply skips it */
#endif
    for (size_t i=0; i<g_depthOwnerCount; ++i) {
        const auto &owner=g_depthOwners[i];
        if (std::min(owner.hi[0],rect.hi[0])>std::max(owner.lo[0],rect.lo[0]) &&
            std::min(owner.hi[1],rect.hi[1])>std::max(owner.lo[1],rect.lo[1])) {
            mp6_ao_capture_inherited(camera);
            return;
        }
    }
}

extern "C" void mp6_ao_capture_decals(int camera, int after) {
    if ((!mp6_enh_ambient_occlusion() && !mp6_rt_active()) ||
        camera < 0 || camera >= int(g_decals.size())) return;
    if (mp6_enh_ao_ab_variant() == MP6_AO_AB_NO_DECALS) return;
    if (mp6_ft_noting()) { mp6_fi_note_ao_decals(camera, after); return; }
    if (ao_camera_budget_full()) return;
    auto &decal = g_decals[camera];
    if (!after) decal = {};
    if (after && !decal.before) return;
    gfx::ResolvedTargets targets;
    if (!gfx::resolve_frame_effect({.color = false, .depth = true}, targets) || !targets.depth) {
        decal = {};
        return;
    }
    // Record only after resolve_pass drains the GX FIFO. The exact bracket,
    // not a stale game's depth snapshot, is repeated on interpolated frames.
    mp6_fi_note_ao_decals(camera, after);
    if (!after) {
        decal.before = targets.depth;
        decal.width = targets.width;
        decal.height = targets.height;
    } else if (decal.width == targets.width && decal.height == targets.height) {
        decal.after = targets.depth;
    } else decal = {};
}

#ifdef _WIN32
static void submit_raytraced_lighting(const Mp6AoView *view, const Mp6RtSceneSnapshot *scene,
                                      bool record, int shadowRequired) {
    mp6::rt::SceneMasks masks;
    if (view && view->camera >= 0 && view->camera < int(g_inherited.size())) {
        const auto &inherited = g_inherited[view->camera];
        const auto &decal = g_decals[view->camera];
        const auto &foliage = g_foliage[view->camera];
        masks.inherited = {inherited.before, inherited.width, inherited.height};
        masks.decalBefore = {decal.before, decal.width, decal.height};
        masks.decalAfter = {decal.after, decal.width, decal.height};
        masks.foliage = {foliage.view, foliage.width, foliage.height};
        masks.material = std::exchange(g_material[view->camera], {});
        g_rayTracedAmbient[view->camera] = mp6::rt::submit(view, scene, std::move(masks), record, shadowRequired);
    } else {
        mp6_rt_scene_release(scene);
        if (shadowRequired) mp6_rt_recording_shadow_failure(view ? view->camera : -1);
    }
}

extern "C" void mp6_rt_apply(const Mp6AoView *view, const Mp6RtSceneSnapshot *scene,
                             int shadowRequired) {
    submit_raytraced_lighting(view, scene, false, shadowRequired);
}

// The tick's own lighting, run from its recording: the scene the tick
// captured, which the stream keeps a reference to.
extern "C" void mp6_rt_apply_recorded(const Mp6AoView *view, const Mp6RtSceneSnapshot *scene,
                                      int shadowRequired) {
    mp6_rt_scene_retain(scene);
    submit_raytraced_lighting(view, scene, true, shadowRequired);
}
#endif

extern "C" void mp6_rt_apply_real(const Mp6AoView *view) {
#ifdef _WIN32
    if (view && mp6_rt_active()) {
        unsigned width = 0, height = 0;
        /* Unlocked FPS retains the complete scene for its other camera poses. */
        if (!mp6_unlocked_fps_enabled() && view->camera >= 0 && view->camera < int(g_material.size())) {
            const auto &material = g_material[view->camera].albedo;
            if (material.view) {
                width = material.width;
                height = material.height;
            }
        }
        const int shadowRequired = mp6_rt_take_shadow_requirement(view->camera);
        if (mp6_ft_noting()) {
            // The material image, when the camera has one, is the size of the EFB.
            if (!mp6_unlocked_fps_enabled() && view->camera >= 0 && view->camera < int(t_materialTaken.size()) &&
                t_materialTaken[view->camera]) {
                gfx::efb_size(width, height);
            }
            if (view->camera >= 0 && view->camera < int(t_materialTaken.size())) t_materialTaken[view->camera] = false;
            const Mp6RtSceneSnapshot *scene = mp6_rt_scene_take(view, width, height);
            if (scene) {
                mp6_fi_note_rt(view, scene, shadowRequired);
                mp6_rt_scene_release(scene);
            } else if (shadowRequired) {
                mp6_rt_recording_shadow_failure(view->camera);
            }
            return;
        }
        submit_raytraced_lighting(view, mp6_rt_scene_take(view, width, height), true, shadowRequired);
    }
#else
    (void)view;
#endif
}

extern "C" void mp6_ao_apply(const Mp6AoView *view) {
    if (mp6_ft_noting()) { record_apply(view); return; }
    DecalSnapshot decal;
#ifdef _WIN32
    mp6::rt::AmbientResultRef rayTracedAmbient;
#endif
    if (view && view->camera >= 0 && view->camera < int(g_decals.size())) {
        decal = std::move(g_decals[view->camera]);
        g_decals[view->camera] = {};
#ifdef _WIN32
        rayTracedAmbient = std::move(g_rayTracedAmbient[view->camera]);
#endif
    }
    const int level = mp6_enh_ambient_occlusion();
    if (!level || !view) return;
    if (g_budgetLevel >= 2) return; /* GPU memory critical: no AO this frame */
#ifdef __EMSCRIPTEN__
    // Keep the web budget for preview screens on iPhone. Android
    // shades every player's camera, including four-way splits.
    if (view->viewport[2] * view->viewport[3] < 0.2f || ao_camera_budget_full()) return;
#endif
    if (mp6_enh_ao_ab_variant() == MP6_AO_AB_NO_APPLY) return;
    for (float value : view->projection) if (!std::isfinite(value) || value <= 0) return;
    if (view->projection[3] <= view->projection[2] ||
        view->viewport[2] <= 0 || view->viewport[3] <= 0 ||
        view->depthRange[1] <= view->depthRange[0]) return;
    if (g_drawType == gfx::InvalidDrawType) {
        g_drawType = gfx::register_draw_type({.label = "MP6 ambient occlusion", .draw = composite});
        g_taskType = gfx::register_encoder_task_type(
            {.label = "MP6 ambient occlusion", .callback = encode, .readsDepth = true, .skipWhenHidden = true});
    }
    Job *job = nullptr;
    for (auto &candidate : g_jobs) {
        if (candidate.frame != g_frame && candidate.available.load(std::memory_order_acquire)) {
            job = &candidate;
            break;
        }
    }
    if (!job) { warn("GPU frame slot capacity exceeded"); return; }
    job->available.store(false, std::memory_order_relaxed);
    job->frame = g_frame;
    job->camera = view->camera;
    job->cameraRevision = view->cameraRevision;
    job->queuedFrame = gfx::recording_frame_id();
#ifdef _WIN32
    job->rayTracedAmbient = std::move(rayTracedAmbient);
#endif
    job->skipPasses = mp6_enh_ao_ab_variant() == MP6_AO_AB_NO_PASSES;
    job->skipComposite = mp6_enh_ao_ab_variant() == MP6_AO_AB_NO_COMPOSITE;
    job->foliage=nullptr;
    if (view->camera>=0 && view->camera<int(g_foliage.size())) {
        auto &mask=g_foliage[view->camera];
        job->foliage=std::move(mask.view);
        job->foliageWidth=mask.width; job->foliageHeight=mask.height;
        mask={};
    }
    job->decalBefore = job->decalAfter = nullptr;
    job->decalWidth=decal.width; job->decalHeight=decal.height;
    job->inherited = nullptr;
    job->inheritedWidth = job->inheritedHeight = 0;
    if (view->camera>=0 && view->camera<int(g_inherited.size())) {
        auto &inherited=g_inherited[view->camera];
        job->inherited=std::move(inherited.before);
        job->inheritedWidth=inherited.width; job->inheritedHeight=inherited.height;
        inherited={};
    }
    if (decal.before && decal.after) {
        job->decalBefore = std::move(decal.before);
        job->decalAfter = std::move(decal.after);
    }
    auto &p = job->params;
    std::copy_n(view->projection, 4, p.projection);
    std::copy_n(view->viewport, 4, p.viewport);
    std::copy_n(view->scissor, 4, p.scissor);
    p.depth[0] = view->depthRange[0];
    p.depth[1] = view->depthRange[1];
    p.depth[2] = gfx::uses_reversed_z() ? 1.0f : 0.0f;
    // Maximum darkening for Strong/Subtle. MP6's open boards produce little
    // obscurance outside contacts; 0.35/0.20 was hard to see, 0.8/0.5 and
    // 0.55/0.35 too dark on the iPhone.
    p.depth[3] = level == 2 ? 0.45f : 0.25f;
    // The worker may move the inputs as soon as the task is queued.
    // Ray tracing can batch its own reads until a later camera.
    const auto coverage = mp6_rt_active() ? wgpu::TextureView{} : job->foliage;
    const bool skipComposite = job->skipComposite;
    if (!gfx::push_frame_effect_task(g_taskType, &job, sizeof(job))) {
        job->available.store(true, std::memory_order_release);
        warn("scene encoder task rejected");
        return;
    }
    // push_encoder_task drains GX before sealing; record that exact boundary.
    mp6_fi_note_ao(view);
    ++g_applyOrdinal;
    // If a draw is rejected, the encoder task can still be pending. The
    // retirement sweep reclaims the slot when that frame has finished.
    if (skipComposite) return; /* A/B variant: encode releases the slot */
    if (!gfx::push_frame_effect_draw(g_drawType, &job, sizeof(job))) warn("scene composite rejected");
    else if (coverage) gfx::retire_effect_snapshot(coverage);
}


extern "C" void mp6_ao_shutdown(void) {
    mp6_rt_shutdown();
    g_coverage = {};
#ifdef _WIN32
    mp6_rt_scene_drop_storage();
    g_rayTracedAmbient = {};
    g_material = {};
#endif
    const bool initialized = g_drawType != gfx::InvalidDrawType || g_foliageSeedType != gfx::InvalidDrawType;
    if (initialized) gfx::synchronize();
    if (!initialized) return;
    gfx::unregister_draw_type(g_drawType);
    gfx::unregister_encoder_task_type(g_taskType);
    gfx::unregister_draw_type(g_foliageSeedType);
    g_foliageSeedType=gfx::InvalidDrawType;
    g_signalScratch = {};
    g_blurScratch = {};
    g_filteredScratch = {};
    g_depthScratch = {};
    g_tileSchedule = {};
    g_cameraWindows = {};
    g_compareDepth = nullptr;
    g_fullscreenTile = nullptr;
    g_drawType = gfx::InvalidDrawType;
    g_taskType = gfx::InvalidEncoderTask;
    g_requestedSignalPipelines = false;
    for (auto &job : g_jobs) {
        job.composite = nullptr;
        job.depth = nullptr;
        job.release_inputs();
        job.cleanDepth.reset();
        job.release_signal();
        job.uniform = nullptr;
        job.uniformUpload.reset();
        job.preparedDepth = false;
        job.upstreamSignal = false;
        job.upstream = {};
#ifdef _WIN32
        job.rayTracedAmbient.reset();
#endif
        job.available.store(true, std::memory_order_release);
    }
    g_compositePipelines.clear();
    g_scratchLeases.clear();
    if (g_xegtaoRequested) g_xegtao.reset();
    g_seedPipelines.clear();
    for (auto &layout:g_seedDepthLayouts) layout=nullptr;
    for (auto &seed:g_foliageSeeds) { seed.depth=nullptr; seed.available.store(true); }
    for (auto &foliage:g_foliage) foliage={};
    g_emptyFoliage=nullptr; g_emptyFoliageTexture=nullptr;
    g_maskLayout = g_upstreamCompositeLayout = nullptr;
    g_upstreamCompositeShader = nullptr;
    g_seedUniform=nullptr;
    for (auto &pipelines : g_preparedPipelines) pipelines = {};
    for (auto &depth : g_attachmentDepthPipelines)
        for (auto &samples : depth)
            for (auto &pipeline : samples) pipeline = {};
    g_stripeFilterLayout = g_stripeCompositeLayout = nullptr;
    g_aoLayout = g_compositeLayout = nullptr;
    for (auto &decal : g_decals) decal = {};
}
