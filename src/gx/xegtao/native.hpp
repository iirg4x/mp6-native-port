#pragma once

#include "mp6_build.h"
#include <aurora/gfx.hpp>
#include <aurora/draw_count.hpp>
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <memory>
#include <vector>
#include "adapter_shader.hpp"
#include "generated_shaders.hpp"
#include "dispatch_region.hpp"
#include "parameters.hpp"
#include "initialization_guard.hpp"
#include "../ao_serial_scratch_pool.hpp"
#include "../ao_uniform_upload_cache.hpp"

namespace mp6::xegtao {

struct AdapterParams {
    float depth[4], viewport[4], scissor[4];
    float origin[4]; // the AO image's top-left in target pixels (xy)
};
static_assert(sizeof(AdapterParams) == 64);

// A serially leased bundle of the four physical textures used by the native
// XeGTAO passes. The aliases below intentionally preserve the disjoint
// producer/consumer plan: edges aliases raw depth and AO1 aliases normals.
struct Scratch {
    uint32_t width = 0, height = 0;
    wgpu::Texture rawDepth, depthMips, normals, edges;
    std::array<wgpu::Texture, 2> ao;
    wgpu::TextureView rawView, depthView, normalView, edgeView;
    std::array<wgpu::TextureView, 5> mipViews;
    std::array<wgpu::TextureView, 2> aoViews;
    wgpu::BindGroup prefilter, normal, main;
    std::array<wgpu::BindGroup, 2> denoise;
};

// Per-job state. The parent does not reuse a Job within the same frame, so
// queue writes cannot overwrite another camera's uniforms. Scratch textures
// are leased separately and are never used for per-job uniform state.
struct Resources {
    uint32_t finalAoIndex = 0;
    wgpu::Buffer constants, adapter;
    mp6::ao::UniformUploadCache<XeGTAO::GTAOConstants> constantsUpload;
    mp6::ao::UniformUploadCache<AdapterParams> adapterUpload;
    wgpu::BindGroup common;
    std::shared_ptr<Scratch> scratch;
};

class Pipeline {
    bool checked = false, supported = false;
    std::shared_ptr<std::atomic<unsigned>> pendingVerdict;
    Policy policy{};
    wgpu::BindGroupLayout emptyLayout, commonLayout, prefilterLayout, normalLayout,
                          mainLayout, denoiseLayout, canonicalLayout;
    wgpu::BindGroup emptyGroup;
    wgpu::Sampler pointClamp;
    wgpu::Texture hilbertLut;
    wgpu::TextureView hilbertView;
    bool hilbertUploaded = false;
    // One bundle per size a frame uses: each camera's AO image covers only its
    // own rectangle, so a screen of small views (Mini-game Tour's portraits,
    // previews and backdrop) asks for several sizes every frame. A fixed four
    // made a fifth size evict one in use each frame, and creating textures
    // during play stalls the render thread. A bundle is dropped once idle for
    // a while, or when the bundles outgrow twice the target and it is not
    // used in the current frame.
    struct PooledScratch {
        mp6::ao::SerialScratchPool<Scratch> pool;
        uint64_t usedFrame = 0;
    };
    std::vector<PooledScratch> scratchPools;
    uint64_t scratchFrame = 0, scratchTargetArea = 0;
    static constexpr uint64_t kScratchIdleFrames = 600;
    std::array<wgpu::ComputePipeline, 5> stages;
    wgpu::RenderPipeline canonical;

    static wgpu::BindGroupLayoutEntry uniform(uint32_t binding, uint64_t size,
                                             wgpu::ShaderStage visibility) {
        wgpu::BindGroupLayoutEntry entry{};
        entry.binding = binding;
        entry.visibility = visibility;
        entry.buffer.type = wgpu::BufferBindingType::Uniform;
        entry.buffer.minBindingSize = size;
        return entry;
    }

    static wgpu::BindGroupLayoutEntry texture(uint32_t binding, wgpu::TextureSampleType type,
                                             wgpu::ShaderStage visibility = wgpu::ShaderStage::Compute) {
        wgpu::BindGroupLayoutEntry entry{};
        entry.binding = binding;
        entry.visibility = visibility;
        entry.texture.sampleType = type;
        entry.texture.viewDimension = wgpu::TextureViewDimension::e2D;
        return entry;
    }

    static wgpu::BindGroupLayoutEntry storage(uint32_t binding, wgpu::TextureFormat format) {
        wgpu::BindGroupLayoutEntry entry{};
        entry.binding = binding;
        entry.visibility = wgpu::ShaderStage::Compute;
        entry.storageTexture.access = wgpu::StorageTextureAccess::WriteOnly;
        entry.storageTexture.format = format;
        entry.storageTexture.viewDimension = wgpu::TextureViewDimension::e2D;
        return entry;
    }

    static wgpu::BindGroupLayout layout(const wgpu::Device &device, const char *label,
                                        std::initializer_list<wgpu::BindGroupLayoutEntry> entries) {
        const wgpu::BindGroupLayoutDescriptor desc{
            .label = label, .entryCount = entries.size(), .entries = entries.begin(),
        };
        return device.CreateBindGroupLayout(&desc);
    }

    static wgpu::BindGroup bindings(const wgpu::Device &device, const wgpu::BindGroupLayout &layout,
                                    std::initializer_list<wgpu::BindGroupEntry> entries) {
        const wgpu::BindGroupDescriptor desc{
            .label = "MP6 XeGTAO resources", .layout = layout,
            .entryCount = entries.size(), .entries = entries.begin(),
        };
        return device.CreateBindGroup(&desc);
    }

    static wgpu::ShaderModule module(const wgpu::Device &device, const char *code, const char *label) {
        const wgpu::ShaderSourceWGSL source{wgpu::ShaderSourceWGSL::Init{.code = code}};
        const wgpu::ShaderModuleDescriptor desc{.nextInChain = &source, .label = label};
        return device.CreateShaderModule(&desc);
    }

    wgpu::ComputePipeline compute_pipeline(const wgpu::Device &device, const char *code,
                                           const char *entry, uint32_t group,
                                           const wgpu::BindGroupLayout &stageLayout) {
        std::array<wgpu::BindGroupLayout, 4> layouts{commonLayout, emptyLayout, emptyLayout, emptyLayout};
        layouts[group] = stageLayout;
        const wgpu::PipelineLayoutDescriptor layoutDesc{
            .bindGroupLayoutCount = group + 1, .bindGroupLayouts = layouts.data(),
        };
        const auto pipelineLayout = device.CreatePipelineLayout(&layoutDesc);
        const wgpu::ComputePipelineDescriptor desc{
            .label = entry, .layout = pipelineLayout,
            .compute = {.module = module(device, code, entry), .entryPoint = entry},
        };
        return device.CreateComputePipeline(&desc);
    }

    static wgpu::RenderPipeline raster_pipeline(const wgpu::Device &device, const wgpu::ShaderModule &shader,
                                                const wgpu::BindGroupLayout &layout, const char *entry,
                                                wgpu::TextureFormat format) {
        const wgpu::PipelineLayoutDescriptor layoutDesc{.bindGroupLayoutCount = 1, .bindGroupLayouts = &layout};
        const auto pipelineLayout = device.CreatePipelineLayout(&layoutDesc);
        const wgpu::ColorTargetState target{.format = format};
        const wgpu::FragmentState fragment{.module = shader, .entryPoint = entry, .targetCount = 1, .targets = &target};
        const wgpu::RenderPipelineDescriptor desc{
            .label = entry, .layout = pipelineLayout,
            .vertex = {.module = shader, .entryPoint = "vs_main"},
            .primitive = {.topology = wgpu::PrimitiveTopology::TriangleList}, .fragment = &fragment,
        };
        return device.CreateRenderPipeline(&desc);
    }

    static wgpu::Texture image(const wgpu::Device &device, const char *label, uint32_t width,
                               uint32_t height, wgpu::TextureFormat format,
                               wgpu::TextureUsage usage, uint32_t mips = 1) {
        const wgpu::TextureDescriptor desc{
            .label = label, .usage = usage, .size = {width, height, 1}, .format = format, .mipLevelCount = mips,
        };
        return device.CreateTexture(&desc);
    }

    bool ensure_hilbert_lut(const wgpu::Device &device, const wgpu::Queue &queue) {
        if (!hilbertLut) {
            hilbertLut = image(device, "XeGTAO Hilbert LUT", XE_HILBERT_WIDTH, XE_HILBERT_WIDTH,
                               wgpu::TextureFormat::R32Uint,
                               wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::CopyDst);
            if (!hilbertLut) return false;
            hilbertView = hilbertLut.CreateView();
        }
        if (!hilbertView || !queue) return false;
        if (hilbertUploaded) return true;

        std::array<uint32_t, XE_HILBERT_AREA> values{};
        for (uint32_t y = 0; y < XE_HILBERT_WIDTH; ++y)
            for (uint32_t x = 0; x < XE_HILBERT_WIDTH; ++x)
                values[y * XE_HILBERT_WIDTH + x] = XeGTAO::HilbertIndex(x, y);
        const wgpu::TexelCopyTextureInfo destination{.texture = hilbertLut};
        const wgpu::TexelCopyBufferLayout layout{
            .bytesPerRow = XE_HILBERT_WIDTH * sizeof(uint32_t), .rowsPerImage = XE_HILBERT_WIDTH,
        };
        const wgpu::Extent3D size{XE_HILBERT_WIDTH, XE_HILBERT_WIDTH, 1};
        queue.WriteTexture(&destination, values.data(), values.size() * sizeof(uint32_t), &layout, &size);
        hilbertUploaded = true;
        return true;
    }

    // Keep per-job uniform storage private. Recreating either buffer also
    // invalidates only that job's byte snapshots; scratch textures are leased
    // independently and must not be reset here.
    void allocate(const wgpu::Device &device, Resources &r) {
        if (r.constants && r.adapter && r.common) return;
        const wgpu::BufferDescriptor constantsDesc{
            .label = "XeGTAO constants", .usage = wgpu::BufferUsage::Uniform | wgpu::BufferUsage::CopyDst,
            .size = sizeof(XeGTAO::GTAOConstants),
        };
        const wgpu::BufferDescriptor adapterDesc{
            .label = "XeGTAO adapter parameters", .usage = wgpu::BufferUsage::Uniform | wgpu::BufferUsage::CopyDst,
            .size = sizeof(AdapterParams),
        };
        if (!r.constants) {
            r.constants = device.CreateBuffer(&constantsDesc);
            r.constantsUpload.reset();
        }
        if (!r.adapter) {
            r.adapter = device.CreateBuffer(&adapterDesc);
            r.adapterUpload.reset();
        }
        if (r.common) return;
        r.common = bindings(device, commonLayout, {
            {.binding = 0, .buffer = r.constants, .size = sizeof(XeGTAO::GTAOConstants)},
            {.binding = 1, .sampler = pointClamp},
        });
    }

    std::shared_ptr<Scratch> create_scratch(const wgpu::Device &device,
                                            uint32_t width, uint32_t height) {
        auto scratch = std::make_shared<Scratch>();
        scratch->width = width;
        scratch->height = height;
        const auto computeUsage = wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::StorageBinding;
        scratch->rawDepth = image(device, "XeGTAO canonical depth / edges", width, height,
                                  wgpu::TextureFormat::R32Float,
                                  computeUsage | wgpu::TextureUsage::RenderAttachment);
        scratch->rawView = scratch->rawDepth.CreateView();
        scratch->depthMips = image(device, "XeGTAO depth MIPs", width, height,
                                    wgpu::TextureFormat::R32Float, computeUsage, 5);
        scratch->depthView = scratch->depthMips.CreateView();
        for (uint32_t i = 0; i < scratch->mipViews.size(); ++i) {
            const wgpu::TextureViewDescriptor view{.baseMipLevel = i, .mipLevelCount = 1};
            scratch->mipViews[i] = scratch->depthMips.CreateView(&view);
        }
        scratch->normals = image(device, "XeGTAO packed normals / AO1", width, height,
                                  wgpu::TextureFormat::R32Uint, computeUsage);
        scratch->normalView = scratch->normals.CreateView();
        // Separate passes make these lifetimes disjoint: normals is the last
        // raw-depth reader before main writes edges; main is the last normal
        // reader before denoise writes AO1. Bind only each pass's current role.
        // The composite consumes clean depth and final AO, not normals.
        scratch->edges = scratch->rawDepth;
        scratch->edgeView = scratch->rawView;
        scratch->ao[0] = image(device, "XeGTAO scalar AO0", width, height,
                               wgpu::TextureFormat::R32Uint, computeUsage);
        scratch->aoViews[0] = scratch->ao[0].CreateView();
        scratch->ao[1] = scratch->normals;
        scratch->aoViews[1] = scratch->normalView;
        scratch->prefilter = bindings(device, prefilterLayout, {
            {.binding = 0, .textureView = scratch->rawView},
            {.binding = 1, .textureView = scratch->mipViews[0]}, {.binding = 2, .textureView = scratch->mipViews[1]},
            {.binding = 3, .textureView = scratch->mipViews[2]}, {.binding = 4, .textureView = scratch->mipViews[3]},
            {.binding = 5, .textureView = scratch->mipViews[4]},
        });
        scratch->normal = bindings(device, normalLayout, {
            {.binding = 0, .textureView = scratch->rawView}, {.binding = 1, .textureView = scratch->normalView},
        });
        scratch->main = bindings(device, mainLayout, {
            {.binding = 0, .textureView = scratch->depthView}, {.binding = 1, .textureView = scratch->normalView},
            {.binding = 2, .textureView = hilbertView},
            {.binding = 3, .textureView = scratch->aoViews[0]}, {.binding = 4, .textureView = scratch->edgeView},
        });
        for (size_t i = 0; i < scratch->denoise.size(); ++i) {
            scratch->denoise[i] = bindings(device, denoiseLayout, {
                {.binding = 2, .textureView = scratch->aoViews[i]}, {.binding = 3, .textureView = scratch->edgeView},
                {.binding = 4, .textureView = scratch->aoViews[1 - i]},
            });
        }
        return scratch;
    }

    static uint64_t scratch_area(const Scratch &scratch) {
        return uint64_t(scratch.width) * scratch.height;
    }

    // Drop idle bundles: long unused ones, then, while the bundles exceed
    // twice the target, the least recently used one not used this frame.
    void trim_scratch() {
        std::erase_if(scratchPools, [&](const PooledScratch &entry) {
            const auto &cached = entry.pool.retained();
            return !cached || (cached.use_count() == 1 && scratchFrame - entry.usedFrame > kScratchIdleFrames);
        });
        for (;;) {
            uint64_t area = 0;
            PooledScratch *oldest = nullptr;
            for (auto &entry : scratchPools) {
                const auto &cached = entry.pool.retained();
                area += scratch_area(*cached);
                if (cached.use_count() == 1 && entry.usedFrame != scratchFrame &&
                    (!oldest || entry.usedFrame < oldest->usedFrame))
                    oldest = &entry;
            }
            if (!oldest || area <= 2 * scratchTargetArea) return;
            oldest->pool.reset();
            std::erase_if(scratchPools, [](const PooledScratch &entry) { return !entry.pool.retained(); });
        }
    }

    std::shared_ptr<Scratch> acquire_scratch(const wgpu::Device &device,
                                             uint32_t width, uint32_t height) {
        // Take the idle bundle of this size, else make one. A leased bundle
        // is never handed out twice; its lease keeps it alive.
        PooledScratch *slot = nullptr;
        for (auto &entry : scratchPools) {
            const auto &cached = entry.pool.retained();
            if (cached && cached.use_count() == 1 && cached->width == width && cached->height == height) {
                slot = &entry;
                break;
            }
        }
        if (!slot) {
            trim_scratch();
            slot = &scratchPools.emplace_back();
        }
        slot->usedFrame = scratchFrame;
        return slot->pool.acquire(
            [width, height](const Scratch &scratch) {
                return scratch.width == width && scratch.height == height;
            },
            [&] {
                return create_scratch(device, width, height);
            });
    }

    static void raster(const wgpu::CommandEncoder &encoder, const wgpu::RenderPipeline &pipeline,
                       const wgpu::BindGroup &group, const wgpu::TextureView &destination, const char *label) {
        const wgpu::RenderPassColorAttachment color{
            .view = destination, .loadOp = wgpu::LoadOp::Clear, .storeOp = wgpu::StoreOp::Store,
            .clearValue = {1, 0, 0, 0},
        };
        const wgpu::RenderPassDescriptor desc{
            .label = label, .colorAttachmentCount = 1, .colorAttachments = &color,
#ifdef AURORA_GPU_STAT_ROWS
            .timestampWrites = aurora::gfx::gpu_pass_timestamps(label),
#endif
        };
        auto pass = encoder.BeginRenderPass(&desc);
        pass.SetPipeline(pipeline);
        pass.SetBindGroup(0, group);
        aurora::gfx::draw(pass, 3);
        pass.End();
    }

    void dispatch(const wgpu::CommandEncoder &encoder, size_t stage, const Resources &r,
                  DispatchRegion work, const wgpu::BindGroup &group, uint32_t groupIndex,
                  uint32_t tileWidth, uint32_t tileHeight, const char *label) {
        const wgpu::ComputePassDescriptor desc{
            .label = label,
#ifdef AURORA_GPU_STAT_ROWS
            .timestampWrites = aurora::gfx::gpu_pass_timestamps(label),
#endif
        };
        auto pass = encoder.BeginComputePass(&desc);
        pass.SetPipeline(stages[stage]);
        pass.SetBindGroup(0, r.common);
        for (uint32_t gap = 1; gap < groupIndex; ++gap) pass.SetBindGroup(gap, emptyGroup);
        pass.SetBindGroup(groupIndex, group);
        // WGSL textureStore discards invalid texel coordinates. Keep all
        // prefilter lanes alive, including the ones participating in barriers.
        pass.DispatchWorkgroups((work.width + tileWidth - 1) / tileWidth,
                                (work.height + tileHeight - 1) / tileHeight);
        pass.End();
    }

    bool initialization_failed([[maybe_unused]] const char *reason) {
        // Drop partial resources but cache the failure: no retries every frame.
        *this = Pipeline{};
        checked = true;
        return false;
    }

    // Browser validation verdicts arrive after initialize() returns; the
    // legacy path keeps drawing until the device accepts every object.
    bool accept_deferred() {
        if (!pendingVerdict) return true;
        const unsigned verdict = pendingVerdict->load(std::memory_order_acquire);
        if (verdict == 0) return false;
        pendingVerdict.reset();
        if (verdict != 1) return initialization_failed("GPU initialization rejected");
        return true;
    }

public:
    bool unavailable() const noexcept { return checked && !supported; }

    void release_idle_scratch() {
        scratchPools.clear();
    }

    // Render worker: the frame the next encodes belong to (frames encode in
    // order) and the target they shade, which bounds the retained bundles.
    void note_frame(uint64_t frame, uint32_t targetWidth, uint32_t targetHeight) {
        scratchFrame = frame;
        scratchTargetArea = uint64_t(targetWidth) * targetHeight;
    }


    // The smallest idle cached bundle of at least width x height and at most
    // maxArea texels: its size is written back and the next encode of that
    // size takes it. False leaves the size unchanged.
    bool fit_idle_scratch(uint32_t &width, uint32_t &height, uint64_t maxArea) const {
        const Scratch *best = nullptr;
        for (const auto &entry : scratchPools) {
            const auto &cached = entry.pool.retained();
            if (!cached || cached.use_count() != 1 || cached->width < width || cached->height < height) continue;
            const uint64_t area = uint64_t(cached->width) * cached->height;
            if (area <= maxArea && (!best || area < uint64_t(best->width) * best->height)) best = cached.get();
        }
        if (!best) return false;
        width = best->width;
        height = best->height;
        return true;
    }

    bool initialize(const wgpu::Device &device, const Policy &selectedPolicy = {}) {
        if (checked) return supported && accept_deferred();
        assert(valid_policy(selectedPolicy));
        checked = true;
        if (!device) return initialization_failed("missing device");
        policy = selectedPolicy;
        wgpu::Limits limits{};
        if (!device.GetLimits(&limits) || limits.maxStorageTexturesPerShaderStage == WGPU_LIMIT_U32_UNDEFINED ||
            limits.maxStorageTexturesPerShaderStage < 5 || limits.maxBindGroups == WGPU_LIMIT_U32_UNDEFINED ||
            limits.maxBindGroups < 4 || limits.maxSampledTexturesPerShaderStage == WGPU_LIMIT_U32_UNDEFINED ||
            limits.maxSampledTexturesPerShaderStage < 3) {
            return false;
        }
        InitializationGuard validation(device);
        if (!validation.ready()) return initialization_failed("provider cannot validate initialization");
        if (!ensure_hilbert_lut(device, device.GetQueue())) {
            validation.finish();
            return initialization_failed("failed to initialize the Hilbert LUT");
        }
        using ST = wgpu::TextureSampleType;
        using TF = wgpu::TextureFormat;
        constexpr auto CS = wgpu::ShaderStage::Compute;
        constexpr auto FS = wgpu::ShaderStage::Fragment;
        emptyLayout = layout(device, "XeGTAO empty group", {});
        emptyGroup = bindings(device, emptyLayout, {});
        wgpu::BindGroupLayoutEntry samplerEntry{};
        samplerEntry.binding = 1;
        samplerEntry.visibility = CS;
        samplerEntry.sampler.type = wgpu::SamplerBindingType::NonFiltering;
        commonLayout = layout(device, "XeGTAO common", {uniform(0, sizeof(XeGTAO::GTAOConstants), CS), samplerEntry});
        prefilterLayout = layout(device, "XeGTAO prefilter", {
            texture(0, ST::UnfilterableFloat), storage(1, TF::R32Float), storage(2, TF::R32Float),
            storage(3, TF::R32Float), storage(4, TF::R32Float), storage(5, TF::R32Float),
        });
        normalLayout = layout(device, "XeGTAO normals", {texture(0, ST::UnfilterableFloat), storage(1, TF::R32Uint)});
        mainLayout = layout(device, "XeGTAO main", {
            texture(0, ST::UnfilterableFloat), texture(1, ST::Uint), texture(2, ST::Uint),
            storage(3, TF::R32Uint), storage(4, TF::R32Float),
        });
        denoiseLayout = layout(device, "XeGTAO denoise", {
            texture(2, ST::Uint), texture(3, ST::UnfilterableFloat), storage(4, TF::R32Uint),
        });
        canonicalLayout = layout(device, "XeGTAO canonical adapter", {
            uniform(0, sizeof(AdapterParams), FS), texture(1, ST::UnfilterableFloat, FS),
        });
        const wgpu::SamplerDescriptor samplerDesc{
            .label = "XeGTAO nearest clamp", .addressModeU = wgpu::AddressMode::ClampToEdge,
            .addressModeV = wgpu::AddressMode::ClampToEdge, .addressModeW = wgpu::AddressMode::ClampToEdge,
            .magFilter = wgpu::FilterMode::Nearest, .minFilter = wgpu::FilterMode::Nearest,
            .mipmapFilter = wgpu::MipmapFilterMode::Nearest,
        };
        pointClamp = device.CreateSampler(&samplerDesc);
        stages[0] = compute_pipeline(device, shaders::CSPrefilterDepths16x16, "CSPrefilterDepths16x16", 1,
                                     prefilterLayout);
        stages[1] = compute_pipeline(device, shaders::CSGenerateNormals, "CSGenerateNormals", 3, normalLayout);
        const char *mainCode = shaders::CSGTAOHigh;
        if (policy.quality == Quality::Low) mainCode = shaders::CSGTAOLow;
        else if (policy.quality == Quality::Medium) mainCode = shaders::CSGTAOMedium;
        else if (policy.quality == Quality::Ultra) mainCode = shaders::CSGTAOUltra;
        stages[2] = compute_pipeline(device, mainCode, main_entry_point(policy.quality), 2, mainLayout);
        if (policy.denoisePasses > 1)
            stages[3] = compute_pipeline(device, shaders::CSDenoisePass, "CSDenoisePass", 3, denoiseLayout);
        stages[4] = compute_pipeline(device, shaders::CSDenoiseLastPass, "CSDenoiseLastPass", 3, denoiseLayout);
        const auto adapter = module(device, AdapterShader, "MP6 XeGTAO adapters");
        canonical = raster_pipeline(device, adapter, canonicalLayout, "fs_canonical_depth", TF::R32Float);
        const bool handlesValid = emptyLayout && emptyGroup && commonLayout && prefilterLayout &&
            normalLayout && mainLayout && denoiseLayout && canonicalLayout && pointClamp &&
            stages[0] && stages[1] && stages[2] && (policy.denoisePasses == 1 || stages[3]) &&
            stages[4] && canonical;
        // Error handles can propagate through creation inside these scopes.
        // Drain them before accepting the handles or publishing ready.
        if (!validation.finish() || !handlesValid)
            return initialization_failed("GPU initialization rejected or validation wait failed");
        supported = true;
        pendingVerdict = validation.deferred();
        return accept_deferred();
    }

    void reset() { *this = {}; }

    // A Job is never reused within its frame, so this write cannot replace
    // another queued camera's adapter parameters.
    void prepare_adapter(const wgpu::Device &device, const wgpu::Queue &queue,
                         Resources &r, const AdapterParams &adapter) {
        assert(supported);
        allocate(device, r);
        r.adapterUpload.upload_if_changed(adapter, [&](const void *bytes, size_t size) {
            queue.WriteBuffer(r.adapter, 0, bytes, size);
        });
    }

    // Parent validates dimensions/constants and initialize() before dispatch.
    // A combined AO job writes its canonical input alongside the local
    // receiver mask before the compute stages consume the same scratch view.
    wgpu::TextureView canonical_depth_target(const wgpu::Device &device, Resources &r,
                                            uint32_t width, uint32_t height) {
        assert(supported && !r.scratch);
        r.scratch = acquire_scratch(device, width, height);
        return r.scratch->rawView;
    }

    // Only the separate adapter reads cleanDepth, in target coordinates.
    // The AO image starts at adapter.origin in both paths. The original game
    // depth attachment is never retained here or written to.
    void encode(const wgpu::Device &device, const wgpu::Queue &queue, const wgpu::CommandEncoder &encoder,
                Resources &r, const wgpu::TextureView &cleanDepth,
                XeGTAO::GTAOConstants constants, const AdapterParams &adapter,
                bool canonicalPrepared, DispatchRegion work) {
        assert(supported && constants.ViewportSize.x > 0 && constants.ViewportSize.y > 0 &&
               std::max(constants.ViewportSize.x, constants.ViewportSize.y) >= 16 &&
               hilbertLut && hilbertView && hilbertUploaded);
        const uint32_t width = uint32_t(constants.ViewportSize.x);
        const uint32_t height = uint32_t(constants.ViewportSize.y);
        allocate(device, r);
        assert(r.constants && r.adapter && r.common);
        if (!canonicalPrepared) r.scratch = acquire_scratch(device, width, height);
        assert(r.scratch && r.scratch->width == width && r.scratch->height == height);
        const Scratch &s = *r.scratch;
        r.finalAoIndex = final_ao_index(policy);
        constants.Padding0 = work.packed_origin();
        r.constantsUpload.upload_if_changed(constants, [&](const void *bytes, size_t size) {
            queue.WriteBuffer(r.constants, 0, bytes, size);
        });
        if (!canonicalPrepared) {
            prepare_adapter(device, queue, r, adapter);
            // Clean depth can change without an AO size change. The cache
            // key includes its view identity.
            const std::array canonicalEntries{
                wgpu::BindGroupEntry{.binding = 0, .buffer = r.adapter, .size = sizeof(AdapterParams)},
                wgpu::BindGroupEntry{.binding = 1, .textureView = cleanDepth},
            };
            const wgpu::BindGroupDescriptor canonicalDesc{
                .label = "XeGTAO depth adapter", .layout = canonicalLayout,
                .entryCount = canonicalEntries.size(), .entries = canonicalEntries.data(),
            };
            const auto canonicalGroup = aurora::gfx::cached_bind_group(canonicalDesc);
            raster(encoder, canonical, canonicalGroup, s.rawView, "XeGTAO canonical depth");
        }
        // Horizon taps can reach any depth mip. Keep the complete pyramid,
        // including the empty border around a camera's receiver rectangle.
        dispatch(encoder, 0, r, {0, 0, width, height}, s.prefilter, 1, 16, 16, "XeGTAO depth MIPs");
        dispatch(encoder, 1, r, work, s.normal, 3, 8, 8, "XeGTAO normals");
        dispatch(encoder, 2, r, work, s.main, 2, 8, 8, "XeGTAO main");
        for (uint32_t i = 0; i + 1 < policy.denoisePasses; ++i)
            dispatch(encoder, 3, r, work, s.denoise[i % 2], 3, 16, 8, "XeGTAO denoise");
        dispatch(encoder, 4, r, work, s.denoise[1 - r.finalAoIndex], 3, 16, 8, "XeGTAO final denoise");
    }
};

} // namespace mp6::xegtao
