#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#ifdef MP6RT_WITH_DAWN
#include <delayimp.h>
#include <dawn/native/D3D12Backend.h>
#endif

#include <algorithm>
#include <array>
#include <cinttypes>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <new>

#include "../../include/mp6_build.h"
#include "../../third_party/aurora/lib/gfx/rt_helper_api.h"
#include "planar_grid_dxil.h"
#include "raytracing_dxil.h"
#include "raytracing_no_wave_dxil.h"
#include "raytracing_planar_dxil.h"
#include "raytracing_planar_no_wave_dxil.h"

using Microsoft::WRL::ComPtr;

#ifdef MP6RT_WITH_DAWN
static FARPROC WINAPI use_loaded_dawn(unsigned event, PDelayLoadInfo info) {
    if (event != dliNotePreLoadLibrary || std::strcmp(info->szDll, "webgpu_dawn.dll") != 0) {
        return nullptr;
    }
    // The caller owns the loaded runtime for the entire helper lifetime.
    return reinterpret_cast<FARPROC>(GetModuleHandleW(L"webgpu_dawn.dll"));
}

extern "C" const PfnDliHook __pfnDliNotifyHook2 = use_loaded_dawn;
#endif

namespace {

// Twice the cameras of a four-view frame: a job recorded ahead of its turn must
// not wait for the GPU to finish the same camera of the previous frame.
constexpr uint32_t kFrames = 8;
// 64 uint4 rows and an invalid flag, padded to a constant-buffer boundary.
constexpr uint32_t kPlanarGridBytes = 1280;
constexpr unsigned kPlanarRetryJobs = 16;
constexpr uint32_t kMaxRefits = 8;
constexpr uint32_t kCachedViewCount = 6;
constexpr uint32_t kMaxViewCacheTriangles = 65536;
constexpr uint32_t kMaxRetainedViewTriangles = 2 * kMaxViewCacheTriangles;
constexpr uint32_t kStaticBlockTriangles = 128;
constexpr uint32_t kMaxStaticBlocks = (MP6RT_MAX_TRIANGLES + kStaticBlockTriangles - 1) / kStaticBlockTriangles;
constexpr uint8_t kStableComparisons = 4;
constexpr DWORD kFrameWaitTimeoutMs = 1000;
constexpr DWORD kDrainTimeoutMs = 5000;
constexpr uint64_t kDeviceRemoved = UINT64_MAX;
constexpr uint32_t kDirectEffects = MP6RT_EFFECT_SHADOWS | MP6RT_EFFECT_LIGHTING;
// Helper to shader only (kEffectSharedScene in raytracing.hlsl).
constexpr uint32_t kEffectSharedScene = 0x8000;
constexpr uint32_t kFastTraceMinPixels = 500'000;
enum : uint32_t {
    kWorldMoving, kWorldCached, kAuthoredCasters, kAuthoredReceivers,
    kWorldAuthoredCasters, kTranslucentAuthoredCasters, kCulledWorldCasters,
    kCulledWorldAuthoredCasters, kAoGeometry, kCulledAoCasters, kAoAuthoredCasters,
    kCulledAoAuthoredCasters, kNativeContact, kWorldAuthoredCached, kGeometryGroups
};
static_assert(kCulledAoAuthoredCasters == MP6RT_GEOMETRY_CULLED_AO_AUTHORED_CASTER + 1);
static_assert(kNativeContact == MP6RT_GEOMETRY_NATIVE_CONTACT + 1);
// Bit 16 selects the world casters that have no projector pass. Bit 1
// keeps visible world geometry eligible for primary receiver queries.
// Bit 128 adds ambient contact to a receiver (4) or projected caster (2).
// Bit 64 supplies both ambient and projector hits outside the camera,
// without making the geometry visible to ordinary world shadow rays.
constexpr uint8_t kInstanceMasks[kGeometryGroups] = {
    1 | 16, 1 | 16, 2, 4, 1 | 2, 8, 16, 32, 4 | 128, 128, 2 | 128, 64, 1, 1 | 2,
};
constexpr uint8_t kProjectorCasterMask = 2 | 8 | 32 | 64; // Includes authored transmission.
constexpr uint8_t kReceiverInstanceMask = 1 | 2 | 4; // Matches kAnyReceiver in raytracing.hlsl.

constexpr bool cached_group(uint32_t index) {
    return index == kWorldCached || index == kWorldAuthoredCached;
}

struct HandleCloser {
    void operator()(void* handle) const noexcept { CloseHandle(handle); }
};
using UniqueHandle = std::unique_ptr<void, HandleCloser>;

struct SharedTexture {
    ComPtr<ID3D12Resource> resource;
    UniqueHandle handle;
};

struct Targets {
    SharedTexture depth;
    SharedTexture visibility;
    SharedTexture lighting;
    uint32_t width = 0;
    uint32_t height = 0;
};

struct Frame {
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList4> list;
    ComPtr<ID3D12Resource> upload;
    ComPtr<ID3D12Resource> geometry;
    ComPtr<ID3D12Resource> followedGeometry; // a following job reads the first job's
    ComPtr<ID3D12Resource> scratch;
    ComPtr<ID3D12Resource> planarGrid;
    std::array<ComPtr<ID3D12Resource>, kGeometryGroups> blas;
    ComPtr<ID3D12Resource> tlas;
    std::array<ComPtr<ID3D12Fence>, MP6RT_MAX_WAIT_FENCES> waitFences;
    uint64_t value = 0;
    uint64_t planarVertexSubmission = 0;
    bool builtAcceleration = false;
    bool allowsRefit = false;
    bool refitted = false;
    bool fastTraceBlas = false;
    uint32_t maskedCount = 0;
};


struct ShaderLight {
    mp6rt_light light;
    float padding;
};

struct GeometryLayout {
    uint32_t firstTriangle, firstMask, opaqueCount, maskedCount;
    uint32_t firstReceiver;
    bool owned; // some of its masked triangles belong to single cameras
};

struct ShaderGeometryLayout {
    uint32_t firstTriangle, firstMask, opaqueCount, firstReceiver;
};

struct TriangleClasses {
    std::unique_ptr<uint8_t[]> data;
    uint32_t capacity = 0;

    bool reserve(uint32_t count) {
        if (count <= capacity) return true;
        auto classes = std::unique_ptr<uint8_t[]>(new (std::nothrow) uint8_t[count]);
        if (!classes) return false;
        data = std::move(classes);
        capacity = count;
        return true;
    }
};

struct ProjectorBounds {
    float slope[4]; // Minimum XY followed by maximum XY.
    float emitterAxisStretch[3];
    float minDepth; // Zero disables the bound. Negative denotes no casters.
    float coordinatePad;
    float padding[3];
};

struct ShaderParameters {
    float inverseProjection[4][4];
    float viewport[4];
    float depthMin, depthRange, clearDepth, rayBias;
    uint32_t width, height, lightCount, focusCasterId;
    uint32_t rect[4];
    float maxDistance, aoRadius, aoBias;
    uint32_t effects;
    float authoredShadowPosition[3];
    uint32_t maskedGroups;
    float authoredShadowAxes[3][4];
    float authoredShadowFrustum[4];
    ShaderGeometryLayout geometry[kGeometryGroups];
    ShaderLight lights[MP6RT_MAX_LIGHTS];
    uint32_t dispatchOrigin[2];
    uint32_t dispatchPadding[2];
    ProjectorBounds projectorBounds;
    float sceneFromView[3][4];
    uint32_t cameraBit;
    uint32_t ownedGroups;
    uint32_t tailPadding[2];
};

static_assert(sizeof(mp6rt_triangle) == 36);
static_assert(sizeof(mp6rt_receiver) == 68);
static_assert(sizeof(mp6rt_diffuse_block) == 16);
static_assert(sizeof(mp6rt_masked_triangle) == 32);
static_assert(sizeof(mp6rt_opacity_mask) == 44);
static_assert(sizeof(ShaderLight) == 80);
static_assert(sizeof(ShaderParameters) == 304 + sizeof(ProjectorBounds) + kGeometryGroups * sizeof(ShaderGeometryLayout)
    + MP6RT_MAX_LIGHTS * sizeof(ShaderLight));

#include "planar_visibility.hpp"
static_assert(kGeometryGroups <= sizeof(PlanarGridParameters::ranges) / sizeof(uint32_t));

struct StaticGeometry {
    struct Count {
        uint32_t opaque = 0;
        uint32_t masked = 0;
        uint32_t total() const { return opaque + masked; }
    };
    std::array<uint8_t, kMaxStaticBlocks> history{};
    std::array<bool, kMaxStaticBlocks> selected{};
    std::array<Count, 2> counts{};

    uint32_t count() const { return counts[0].total() + counts[1].total(); }
    bool contains(uint32_t triangle) const { return selected[triangle / kStaticBlockTriangles]; }
    bool update(const mp6rt_evaluate_desc& desc, const uint8_t* classes, const unsigned char* previous,
                bool sameLayout, bool& identical);
};

using Viewport = std::array<float, 4>;

struct SceneCache {
    std::array<ComPtr<ID3D12Resource>, kGeometryGroups> blas;
    ComPtr<ID3D12Resource> tlas;
    std::array<StaticGeometry, 2> staticLayouts;
    unsigned activeStaticLayout = 0;
    std::unique_ptr<unsigned char[]> geometry;
    size_t geometryCapacity = 0;
    // The submitted positions are copied here while the caller is still
    // busy, and exchanged with geometry once the job is on the queue.
    std::unique_ptr<unsigned char[]> stagedGeometry;
    size_t stagedCapacity = 0;
    bool staged = false;
    TriangleClasses classes;
    uint32_t triangleCount = 0, maskedCount = 0, refits = 0;
    bool refittable = false, hasTriangleGroups = false;
    bool fastTraceBlas = false;
    Viewport viewport{};
    uint32_t cameraKey = 0;
    uint32_t retainedTriangles = 0;
    uint32_t planarHint = UINT32_MAX;
    unsigned planarRetry = 0;
    uint64_t lastUse = 0;
    // Sizes depend only on the triangle counts and build flags, and asking
    // the driver for them on every camera job is a measurable CPU cost.
    struct Prebuild {
        uint32_t opaque = 0, masked = 0, flags = UINT32_MAX;
        D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO info{};
    };
    std::array<Prebuild, kGeometryGroups + 1> prebuild; // The last entry is the TLAS, keyed by instance count.

    bool same_layout(const mp6rt_evaluate_desc& desc, uint32_t maskCount, const TriangleClasses& pending) const;
    void stage(const mp6rt_evaluate_desc& desc);
    void remember(const mp6rt_evaluate_desc& desc, const Frame& frame, TriangleClasses& pending);
};

struct Context {
    explicit Context(mp6rt_log_fn) {}

    bool initialize(LUID luid);
    bool configure(uint32_t width, uint32_t height, bool withLighting);
    uint64_t evaluate(const mp6rt_evaluate_desc& desc, uint32_t cameraKey, uint32_t* timingStatus,
                      mp6rt_gate_fn gate = nullptr, void* gateContext = nullptr, bool deferred = false);
    // Submits the jobs recorded with deferred set, in order.
    bool flush_pending();
    bool drain();
    bool create_pipeline();
    bool create_texture(SharedTexture& texture, uint32_t width, uint32_t height, DXGI_FORMAT format,
                        D3D12_RESOURCE_FLAGS flags, const wchar_t* name);
    bool ensure_buffer(ComPtr<ID3D12Resource>& buffer, uint64_t size, D3D12_HEAP_TYPE heapType,
                       D3D12_RESOURCE_STATES state, D3D12_RESOURCE_FLAGS flags, const char* error);
    SceneCache& select_scene(const mp6rt_evaluate_desc& desc, uint32_t cameraKey);
    bool record_rays(Frame& frame, SceneCache& scene, const mp6rt_evaluate_desc& desc,
                     const ShaderParameters& parameters, bool timed, uint32_t cameraKey,
                     bool& recordedPlanarVertices);
    bool check(HRESULT hr, const char* operation) const;
    bool wait_for_value(uint64_t value, DWORD timeout);
    void warn(const char*) const {}
    ComPtr<ID3D12Device5> device;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12RootSignature> rootSignature;
    ComPtr<ID3D12PipelineState> pipeline;
    ComPtr<ID3D12PipelineState> planarGridPipeline;
    ComPtr<ID3D12PipelineState> planarRayPipeline;
    bool planarAvailable = false;
    ComPtr<ID3D12DescriptorHeap> descriptors;
    ComPtr<ID3D12DescriptorHeap> clearDescriptors;
    ComPtr<ID3D12Fence> fence;
    UniqueHandle sharedFence;
    UniqueHandle fenceEvent;
    Targets targets;
    std::array<Frame, kFrames> frames;
    // Small view histories are bounded together, with one fallback for large scenes.
    // In-flight frames retain their own references until their fences complete.
    std::array<SceneCache, kCachedViewCount> viewScenes;
    SceneCache largeScene;
    SceneCache sharedScene; // the frame's merged scene (mp6rt_evaluate_desc::sharedScene)
    // What the first job of a shared scene leaves for the jobs that follow it.
    struct Follow {
        bool valid = false;
        uint32_t materialEffects = 0;
        ComPtr<ID3D12Resource> geometry;
        ComPtr<ID3D12Resource> tlas;
        std::array<ComPtr<ID3D12Resource>, kGeometryGroups> blas;
        uint64_t idsOffset = 0, receiverOffset = 0, maskedOffset = 0, opacityMasksOffset = 0, opacityTexelsOffset = 0;
        uint64_t diffuseOffset = 0;
        std::array<GeometryLayout, kGeometryGroups> groups{};
        uint32_t maskedCount = 0;
    } follow;
    bool record_follow(Frame& frame, const mp6rt_evaluate_desc& desc, const ShaderParameters& parameters, bool timed);
    bool cacheViews = true;
    bool allocationPressure = false;
    TriangleClasses pendingClasses;
    uint32_t nextFrame = 0;
    uint64_t fenceValue = 0;
    // Command lists recorded but not yet on the queue. Their frames hold
    // fence values up to fenceValue, which is only signaled by the flush.
    std::array<ID3D12CommandList*, MP6RT_MAX_PENDING> pendingLists{};
    uint32_t pendingCount = 0;
    bool queueError = false;
    // The helper submits on Dawn's own queue. Its lists already run after
    // every Dawn submission made before evaluate(), so input fences add nothing.
    bool sharedQueue = false;
    bool frameWaitDeferred = false;
};

std::unique_ptr<Context> g_context;
bool g_shutdownTimedOut = false;

bool Context::check(HRESULT hr, [[maybe_unused]] const char* operation) const {
    return SUCCEEDED(hr);
}

bool Context::create_pipeline() {
    const D3D12_DESCRIPTOR_RANGE ranges[] = {
        {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 1, 0, 0},
        {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 2, 0, 0, 1},
    };
    D3D12_ROOT_PARAMETER params[13]{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    params[0].Descriptor.ShaderRegister = 0;
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
    params[1].Descriptor.ShaderRegister = 0;
    params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
    params[2].Descriptor.ShaderRegister = 2;
    params[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
    params[3].Descriptor.ShaderRegister = 3;
    for (UINT i = 4; i <= 6; ++i) {
        params[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
        params[i].Descriptor.ShaderRegister = i;
    }
    params[7].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[7].DescriptorTable = {2, ranges};
    params[8].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
    params[8].Descriptor.ShaderRegister = 7; // Grid builder's grouped vertices.
    params[9].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    params[9].Descriptor.ShaderRegister = 2; // Grid as a writable buffer.
    params[10].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    params[10].Descriptor.ShaderRegister = 1; // Plane parameters for both shaders.
    params[11].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    params[11].Descriptor.ShaderRegister = 2; // Completed grid for ray queries.
    params[12].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
    params[12].Descriptor.ShaderRegister = 8; // Filtered reflector colors and UVs.
    const D3D12_ROOT_SIGNATURE_DESC signature{13, params, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    ComPtr<ID3DBlob> serialized;
    if (!check(D3D12SerializeRootSignature(&signature, D3D_ROOT_SIGNATURE_VERSION_1,
                                           &serialized, nullptr), "DXR root signature serialization") ||
        !check(device->CreateRootSignature(0, serialized->GetBufferPointer(), serialized->GetBufferSize(),
                                           IID_PPV_ARGS(&rootSignature)), "DXR root signature creation")) {
        return false;
    }
    D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
    desc.pRootSignature = rootSignature.Get();
    D3D12_FEATURE_DATA_D3D12_OPTIONS1 options{};
    const bool waveOps = SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS1,
                                                                &options, sizeof(options))) && options.WaveOps;
    desc.CS = waveOps ? D3D12_SHADER_BYTECODE{kRaytracingDxil, sizeof(kRaytracingDxil)}
                      : D3D12_SHADER_BYTECODE{kRaytracingNoWaveDxil, sizeof(kRaytracingNoWaveDxil)};
    if (!check(device->CreateComputePipelineState(&desc, IID_PPV_ARGS(&pipeline)), "DXR pipeline creation")) {
        return false;
    }
    desc.CS = {kPlanarGridDxil, sizeof(kPlanarGridDxil)};
    if (check(device->CreateComputePipelineState(&desc, IID_PPV_ARGS(&planarGridPipeline)), "Planar visibility grid pipeline")) {
        desc.CS = waveOps ? D3D12_SHADER_BYTECODE{kRaytracingPlanarDxil, sizeof(kRaytracingPlanarDxil)}
                          : D3D12_SHADER_BYTECODE{kRaytracingPlanarNoWaveDxil, sizeof(kRaytracingPlanarNoWaveDxil)};
        planarAvailable = check(device->CreateComputePipelineState(&desc, IID_PPV_ARGS(&planarRayPipeline)),
                                "DXR planar visibility pipeline");
    }
    return true;
}

bool Context::initialize(LUID luid) {
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter1> adapter;
    DXGI_ADAPTER_DESC1 adapterDesc{};
    if (!check(CreateDXGIFactory1(IID_PPV_ARGS(&factory)), "DXGI factory creation") ||
        !check(factory->EnumAdapterByLuid(luid, IID_PPV_ARGS(&adapter)), "DXGI adapter lookup by LUID") ||
        !check(adapter->GetDesc1(&adapterDesc), "DXGI adapter description")) {
        return false;
    }
    if (adapterDesc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) {
        warn("DXR requires a hardware adapter");
        return false;
    }
    if (!device &&
        !check(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device)), "DXR device creation")) {
        return false;
    }
    D3D12_FEATURE_DATA_D3D12_OPTIONS5 options{};
    D3D12_FEATURE_DATA_SHADER_MODEL shaderModel{D3D_SHADER_MODEL_6_5};
    if (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &options, sizeof(options))) ||
        options.RaytracingTier < D3D12_RAYTRACING_TIER_1_1 ||
        FAILED(device->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &shaderModel, sizeof(shaderModel))) ||
        shaderModel.HighestShaderModel < D3D_SHADER_MODEL_6_5) {
        warn("Selected D3D12 adapter requires DXR tier 1.1 and Shader Model 6.5");
        return false;
    }

    const D3D12_COMMAND_QUEUE_DESC queueDesc{D3D12_COMMAND_LIST_TYPE_DIRECT, 0, D3D12_COMMAND_QUEUE_FLAG_NONE, 0};
    const D3D12_DESCRIPTOR_HEAP_DESC heapDesc{
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 3, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    const D3D12_DESCRIPTOR_HEAP_DESC clearHeapDesc{
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    const bool ownQueue = !queue;
    if ((ownQueue && !check(device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&queue)), "DXR command queue creation")) ||
        !check(device->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&fence)), "DXR fence creation") ||
        !check(device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&descriptors)), "DXR descriptor heap creation") ||
        !check(device->CreateDescriptorHeap(&clearHeapDesc, IID_PPV_ARGS(&clearDescriptors)),
               "DXR clear descriptor heap creation") ||
        !create_pipeline()) {
        return false;
    }
    if (ownQueue) {
        queue->SetName(L"MP6 ray tracing queue");
    }
    HANDLE handle = nullptr;
    if (!check(device->CreateSharedHandle(fence.Get(), nullptr, GENERIC_ALL, nullptr, &handle), "DXR fence sharing")) {
        return false;
    }
    sharedFence.reset(handle);
    fenceEvent.reset(CreateEventW(nullptr, FALSE, FALSE, nullptr));
    if (!fenceEvent) {
        warn("DXR fence event creation failed");
        return false;
    }

    for (auto& frame : frames) {
        if (!check(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&frame.allocator)),
                   "DXR command allocator creation") ||
            !check(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, frame.allocator.Get(),
                                             nullptr, IID_PPV_ARGS(&frame.list)), "DXR command list creation") ||
            !check(frame.list->Close(), "DXR command list close")) {
            return false;
        }
    }
    sharedQueue = !ownQueue;
    return true;
}

bool Context::wait_for_value(uint64_t value, DWORD timeout) {
    const auto deadline = GetTickCount64() + timeout;
    const uint64_t completed = fence->GetCompletedValue();
    if (completed >= value) {
        return completed != kDeviceRemoved;
    }
    ResetEvent(fenceEvent.get());
    if (!check(fence->SetEventOnCompletion(value, fenceEvent.get()), "DXR fence event")) {
        return false;
    }
    for (auto now = GetTickCount64(); now < deadline; now = GetTickCount64()) {
        if (WaitForSingleObject(fenceEvent.get(), static_cast<DWORD>(deadline - now)) != WAIT_OBJECT_0) {
            break;
        }
        const uint64_t ready = fence->GetCompletedValue();
        if (ready >= value) {
            return ready != kDeviceRemoved;
        }
    }
    // The fence may advance between the final timeout and this check.
    const uint64_t ready = fence->GetCompletedValue();
    return ready != kDeviceRemoved && ready >= value;
}

bool Context::flush_pending() {
    if (!pendingCount) {
        return true;
    }
    queue->ExecuteCommandLists(pendingCount, pendingLists.data());
    pendingCount = 0;
    const bool signaled = check(queue->Signal(fence.Get(), fenceValue), "DXR completion fence signal");
    if (!signaled) {
        queueError = true;
    }
    return signaled;
}

bool Context::drain() {
    if (fence->GetCompletedValue() == kDeviceRemoved || FAILED(device->GetDeviceRemovedReason())) {
        return true;
    }
    flush_pending();
    if (queueError) {
        // A failed submission signal may still have left commands in flight.
        const uint64_t retryValue = fenceValue + 1;
        if (!check(queue->Signal(fence.Get(), retryValue), "DXR drain fence signal")) {
            return FAILED(device->GetDeviceRemovedReason());
        }
        fenceValue = retryValue;
    }
    if (wait_for_value(fenceValue, kDrainTimeoutMs)) {
        return true;
    }
    warn("DXR queue drain timed out");
    return FAILED(device->GetDeviceRemovedReason());
}

bool Context::create_texture(SharedTexture& texture, uint32_t width, uint32_t height, DXGI_FORMAT format,
                             D3D12_RESOURCE_FLAGS flags, const wchar_t* name) {
    const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
                                     D3D12_MEMORY_POOL_UNKNOWN, 1, 1};
    const D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, width, height, 1, 1, format,
                                   {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN,
                                   flags | D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS};
    HANDLE handle = nullptr;
    if (!check(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_SHARED, &desc, D3D12_RESOURCE_STATE_COMMON,
                                                nullptr, IID_PPV_ARGS(&texture.resource)), "DXR texture creation") ||
        !check(device->CreateSharedHandle(texture.resource.Get(), nullptr, GENERIC_ALL, nullptr, &handle),
               "DXR texture sharing")) {
        return false;
    }
    texture.handle.reset(handle);
    texture.resource->SetName(name);
    return true;
}

bool Context::configure(uint32_t width, uint32_t height, bool withLighting) {
    if (queueError || FAILED(device->GetDeviceRemovedReason())) {
        return false;
    }
    if (width == targets.width && height == targets.height && (!withLighting || targets.lighting.resource)) {
        return true;
    }
    if (!drain()) {
        return false;
    }
    Targets next{};
    if (!create_texture(next.depth, width, height, DXGI_FORMAT_R32_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
                        L"MP6 DXR shared raster depth") ||
        !create_texture(next.visibility, width, height, DXGI_FORMAT_R8G8B8A8_UNORM,
                        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, L"MP6 DXR shared visibility") ||
        (withLighting && !create_texture(next.lighting, width, height, DXGI_FORMAT_R16G16B16A16_UINT,
                         D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, L"MP6 DXR shared direct lighting"))) {
        return false;
    }
    next.width = width;
    next.height = height;
    auto descriptor = descriptors->GetCPUDescriptorHandleForHeapStart();
    device->CreateShaderResourceView(next.depth.resource.Get(), nullptr, descriptor);
    const auto increment = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    descriptor.ptr += increment;
    auto clearDescriptor = clearDescriptors->GetCPUDescriptorHandleForHeapStart();
    device->CreateUnorderedAccessView(next.visibility.resource.Get(), nullptr, nullptr,
                                      clearDescriptor);
    clearDescriptor.ptr += increment;
    D3D12_UNORDERED_ACCESS_VIEW_DESC lightingDesc{};
    lightingDesc.Format = DXGI_FORMAT_R16G16B16A16_UINT;
    lightingDesc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    device->CreateUnorderedAccessView(next.lighting.resource.Get(), nullptr, &lightingDesc, clearDescriptor);
    device->CopyDescriptorsSimple(2, descriptor, clearDescriptors->GetCPUDescriptorHandleForHeapStart(),
                                  D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    for (auto& frame : frames) frame.planarVertexSubmission = 0;
    targets = std::move(next);
    return true;
}

uint64_t align_up(uint64_t size, uint64_t alignment) {
    return (size + alignment - 1) & ~(alignment - 1);
}

bool Context::ensure_buffer(ComPtr<ID3D12Resource>& buffer, uint64_t size, D3D12_HEAP_TYPE heapType,
                            D3D12_RESOURCE_STATES state, D3D12_RESOURCE_FLAGS flags, const char* error) {
    if (buffer && buffer->GetDesc().Width >= size) {
        return true;
    }
    const D3D12_HEAP_PROPERTIES heap{heapType, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1, 1};
    const D3D12_RESOURCE_DESC desc{
        D3D12_RESOURCE_DIMENSION_BUFFER, 0, align_up(size, D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT), 1, 1, 1,
        DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, flags};
    ComPtr<ID3D12Resource> allocated;
    const HRESULT result = device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr,
                                                            IID_PPV_ARGS(&allocated));
    if (!check(result, error)) {
        allocationPressure = result == E_OUTOFMEMORY;
        return false;
    }
    buffer = std::move(allocated);
    return true;
}


D3D12_RESOURCE_BARRIER transition(ID3D12Resource* resource, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition = {resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, from, to};
    return barrier;
}

void uav_barrier(ID3D12GraphicsCommandList4* list, ID3D12Resource* resource) {
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    barrier.UAV.pResource = resource;
    list->ResourceBarrier(1, &barrier);
}

bool validate_opacity_atlas(const mp6rt_evaluate_desc& desc) {
    if (!desc.triangleMasks) {
        return desc.opacityMaskCount == 0 && desc.opacityTexelCount == 0;
    }
    if (desc.opacityMaskCount > MP6RT_MAX_OPACITY_MASKS || desc.opacityTexelCount > MP6RT_MAX_OPACITY_TEXELS ||
        (desc.opacityMaskCount && (!desc.opacityMasks || !desc.opacityTexels))) {
        return false;
    }
    for (uint32_t i = 0; i < desc.opacityMaskCount; ++i) {
        const auto& mask = desc.opacityMasks[i];
        if (mask.width == 0 || mask.height == 0 || mask.width > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
            mask.height > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
            uint64_t(mask.texelOffset) + uint64_t(mask.width) * mask.height > desc.opacityTexelCount ||
            mask.wrapS > 2 || mask.wrapT > 2 || mask.filter > 1 || mask.compare0 > 7 || mask.compare1 > 7 ||
            mask.reference0 > 255 || mask.reference1 > 255 || mask.operation > 3) {
            return false;
        }
    }
    return true;
}

bool classify_geometry(const mp6rt_evaluate_desc& desc, uint8_t* classes, GeometryLayout* groups,
                       uint32_t& maskedCount) {
    maskedCount = 0;
    if (!validate_opacity_atlas(desc)) return false;
    if (!classes) {
        groups[kWorldMoving].opaqueCount = desc.triangleCount;
        return true;
    }
    for (uint32_t i = 0; i < desc.triangleCount; ++i) {
        const uint8_t role = desc.triangleGroups ? desc.triangleGroups[i] : uint8_t{MP6RT_GEOMETRY_WORLD};
        if (role > MP6RT_GEOMETRY_NATIVE_CONTACT) return false;
        const bool translucent = role == MP6RT_GEOMETRY_AUTHORED_TRANSLUCENT_CASTER;
        bool masked = false;
        bool owned = false;
        if (desc.triangleMasks) {
            const auto& triangle = desc.triangleMasks[i];
            const uint32_t opacity = triangle.authoredOpacity & 255u;
            // Only its owners' rays may hit it: the shader decides per candidate.
            owned = desc.sharedScene && MP6RT_CAMERA_OWNERS(triangle) != 0;
            if (!desc.sharedScene && triangle.authoredOpacity > 255u) return false;
            if (translucent) {
                if (!opacity || opacity >= 255 || triangle.maskIndex != MP6RT_OPAQUE_MASK) return false;
                masked = true;
            } else if (opacity) {
                return false;
            } else if (triangle.maskIndex != MP6RT_OPAQUE_MASK) {
                if (triangle.maskIndex >= desc.opacityMaskCount) return false;
                for (const auto& uv : triangle.uv) {
                    if (!std::isfinite(uv[0]) || !std::isfinite(uv[1])) return false;
                }
                masked = true;
            } else if (owned) {
                masked = true;
            }
        } else if (translucent) {
            return false;
        }
        classes[i] = static_cast<uint8_t>(2 * role + masked);
        auto& count = groups[role ? role + 1u : kWorldMoving];
        count.owned |= owned;
        if (masked) {
            ++count.maskedCount;
            ++maskedCount;
        } else {
            ++count.opaqueCount;
        }
    }
    return true;
}

bool SceneCache::same_layout(const mp6rt_evaluate_desc& desc, uint32_t maskCount,
                             const TriangleClasses& pending) const {
    if (desc.triangleCount != triangleCount || maskCount != maskedCount ||
        bool(desc.triangleGroups) != hasTriangleGroups) {
        return false;
    }
    return (!maskCount && !desc.triangleGroups) ||
           std::memcmp(classes.data.get(), pending.data.get(), desc.triangleCount) == 0;
}

void SceneCache::stage(const mp6rt_evaluate_desc& desc) {
    staged = false;
    const size_t size = size_t(desc.triangleCount) * sizeof(mp6rt_triangle);
    if (size > stagedCapacity) {
        auto memory = std::unique_ptr<unsigned char[]>(new (std::nothrow) unsigned char[size]);
        if (!memory) return;
        stagedGeometry = std::move(memory);
        stagedCapacity = size;
    }
    std::memcpy(stagedGeometry.get(), desc.triangles, size);
    staged = true;
}

void SceneCache::remember(const mp6rt_evaluate_desc& desc, const Frame& frame, TriangleClasses& pending) {
    if (!staged) {
        // No history: the next job compares nothing and rebuilds.
        triangleCount = 0;
        return;
    }
    staged = false;
    std::swap(geometry, stagedGeometry);
    std::swap(geometryCapacity, stagedCapacity);
    std::swap(classes, pending);
    triangleCount = desc.triangleCount;
    maskedCount = frame.maskedCount;
    hasTriangleGroups = desc.triangleGroups != nullptr;
    refittable = frame.allowsRefit;
    refits = frame.refitted ? refits + 1 : 0;
    fastTraceBlas = frame.fastTraceBlas;
}

static Viewport scene_viewport(const mp6rt_evaluate_desc& desc) {
    return {desc.viewportX, desc.viewportY, desc.viewportWidth, desc.viewportHeight};
}

SceneCache& Context::select_scene(const mp6rt_evaluate_desc& desc, uint32_t cameraKey) {
    if (!cacheViews || desc.triangleCount > kMaxViewCacheTriangles) return largeScene;

    // The game's camera index distinguishes animated previews in the same
    // viewport. Keep distinct viewport bounds under a reused camera index.
    // Exact geometry and class checks still govern reuse.
    const auto viewport = scene_viewport(desc);
    auto* oldest = &viewScenes.front();
    SceneCache* matched = nullptr;
    uint32_t retained = 0;
    for (auto& scene : viewScenes) {
        retained += scene.retainedTriangles;
        if (scene.lastUse && scene.cameraKey == cameraKey && scene.viewport == viewport) matched = &scene;
        if (scene.lastUse < oldest->lastUse) oldest = &scene;
    }
    auto& selected = *(matched ? matched : oldest);
    // GPU allocations can retain their earlier capacity when a scene shrinks.
    const uint32_t growth = std::max(desc.triangleCount, selected.retainedTriangles) - selected.retainedTriangles;
    while (retained + growth > kMaxRetainedViewTriangles) {
        SceneCache* discard = nullptr;
        for (auto& scene : viewScenes) {
            if (&scene != &selected && scene.retainedTriangles && (!discard || scene.lastUse < discard->lastUse)) {
                discard = &scene;
            }
        }
        if (!discard) return largeScene;
        retained -= discard->retainedTriangles;
        *discard = {};
    }
    return selected;
}

bool StaticGeometry::update(const mp6rt_evaluate_desc& desc, const uint8_t* classes, const unsigned char* previous,
                            bool sameLayout, bool& identical) {
    const uint32_t oldCount = count();
    if (!sameLayout) {
        history.fill(0);
        selected.fill(false);
        counts = {};
        return oldCount != 0;
    }

    bool changed = false;
    const uint32_t total = desc.triangleCount;
    const uint32_t blockCount = (total + kStaticBlockTriangles - 1) / kStaticBlockTriangles;
    uint32_t candidateCount = 0;
    identical = true;
    for (uint32_t block = 0; block < blockCount; ++block) {
        const uint32_t first = block * kStaticBlockTriangles;
        const uint32_t size = std::min(total - first, kStaticBlockTriangles);
        const size_t byte = size_t(first) * sizeof(mp6rt_triangle);
        const bool blockIdentical = std::memcmp(previous + byte, desc.triangles + first,
                                                size * sizeof(mp6rt_triangle)) == 0;
        identical &= blockIdentical;
        // World geometry can stay in the cache even if it also casts with
        // the projector. Its geometry retains the original instance masks.
        const bool cacheable = !desc.triangleGroups || (blockIdentical &&
            std::all_of(desc.triangleGroups + first, desc.triangleGroups + first + size,
                        [](uint8_t role) {
                            return role == MP6RT_GEOMETRY_WORLD || role == MP6RT_GEOMETRY_WORLD_AUTHORED_CASTER;
                        }));
        history[block] = blockIdentical && cacheable ?
            std::min<uint8_t>(history[block] + 1, kStableComparisons) : 0;
        if (oldCount) {
            if (!blockIdentical && selected[block]) {
                selected[block] = false;
                changed = true;
            }
            candidateCount += selected[block] ? size : 0;
        } else {
            candidateCount += history[block] == kStableComparisons ? size : 0;
        }
    }

    if (candidateCount < std::max(1024u, total / 4) || candidateCount == total) {
        if (oldCount) selected.fill(false);
        counts = {};
        return oldCount != 0;
    }
    if (!oldCount) {
        for (uint32_t block = 0; block < blockCount; ++block) {
            selected[block] = history[block] == kStableComparisons;
        }
        changed = true;
    }
    if (changed) {
        counts = {};
        if (!classes) {
            counts[0].opaque = candidateCount;
        } else {
            for (uint32_t i = 0; i < total; ++i) {
                if (!contains(i)) continue;
                const uint8_t classification = classes[i];
                auto& count = counts[(classification >> 1) == MP6RT_GEOMETRY_WORLD_AUTHORED_CASTER];
                if (classification & 1) ++count.masked;
                else ++count.opaque;
            }
        }
    }
    return changed;
}

bool active_triangles(const mp6rt_evaluate_desc& desc) {
    for (uint32_t i = 0; i < desc.triangleCount; ++i) {
        for (const auto& vertex : desc.triangles[i].position) {
            // A NaN X coordinate deactivates this primitive in DXR. Updates
            // may move active primitives but must preserve their active state.
            if (std::isnan(vertex[0])) {
                return false;
            }
        }
    }
    return true;
}

ProjectorBounds build_projector_bounds(const mp6rt_evaluate_desc& desc, const GeometryLayout* groups) {
    ProjectorBounds bounds{};
    uint32_t casterCount = 0;
    for (uint32_t group = 0; group < kGeometryGroups; ++group) {
        if (kInstanceMasks[group] & kProjectorCasterMask) {
            casterCount += groups[group].opaqueCount + groups[group].maskedCount;
        }
    }
    if (!casterCount) {
        bounds.minDepth = -1;
        return bounds;
    }
    if (!desc.triangleGroups) return {};

    const auto& projector = desc.authoredProjector;
    for (const auto& row : projector.axes) {
        double lengthSquared = 0;
        for (float axis : row) lengthSquared += double(axis) * axis;
        if (!(lengthSquared > 0.99 && lengthSquared < 1.01)) return {};
    }
    double scale = 1;
    for (float axis : projector.position) {
        if (!std::isfinite(axis) || std::abs(axis) > 1.e8f) return {};
        scale = std::max(scale, std::abs(double(axis)));
    }

    double minSlope[2]{HUGE_VAL, HUGE_VAL}, maxSlope[2]{-HUGE_VAL, -HUGE_VAL};
    double minDepth = HUGE_VAL;
    for (uint32_t i = 0; i < desc.triangleCount; ++i) {
        const uint32_t role = desc.triangleGroups[i];
        if (!(kInstanceMasks[role ? role + 1 : kWorldMoving] & kProjectorCasterMask)) continue;
        for (const auto& vertex : desc.triangles[i].position) {
            double fromLight[3], projected[3]{};
            for (unsigned axis = 0; axis < 3; ++axis) {
                if (!std::isfinite(vertex[axis]) || std::abs(vertex[axis]) > 1.e8f) return {};
                scale = std::max(scale, std::abs(double(vertex[axis])));
                fromLight[axis] = double(vertex[axis]) - projector.position[axis];
            }
            for (unsigned row = 0; row < 3; ++row) {
                for (unsigned axis = 0; axis < 3; ++axis) {
                    projected[row] += projector.axes[row][axis] * fromLight[axis];
                }
            }
            const double depth = -projected[2];
            // At positive depths the slopes inside a triangle lie inside
            // the extrema of its three vertex slopes.
            if (!(depth > 0)) return {};
            minDepth = std::min(minDepth, depth);
            for (unsigned axis = 0; axis < 2; ++axis) {
                const double slope = projected[axis] / depth;
                minSlope[axis] = std::min(minSlope[axis], slope);
                maxSlope[axis] = std::max(maxSlope[axis], slope);
            }
        }
    }

    // Pad transformed intersections for floating-point arithmetic. Very
    // shallow casters fall back to traversal.
    bounds.coordinatePad = float(0.005 + scale * 2.e-5);
    bounds.minDepth = std::nextafter(float(minDepth), 0.0f);
    if (!(bounds.minDepth > bounds.coordinatePad)) return {};
    for (unsigned axis = 0; axis < 2; ++axis) {
        bounds.slope[axis] = std::nextafter(float(minSlope[axis]), -HUGE_VALF);
        bounds.slope[axis + 2] = std::nextafter(float(maxSlope[axis]), HUGE_VALF);
    }
    for (unsigned axis = 0; axis < 3; ++axis) {
        double x = 0, y = 0;
        for (unsigned i = 0; i < 3; ++i) {
            x += double(projector.axes[axis][i]) * projector.axes[0][i];
            y += double(projector.axes[axis][i]) * projector.axes[1][i];
        }
        // Bound how much the emitter disk projects onto each axis, including
        // depth when the first two rows are slightly skewed.
        bounds.emitterAxisStretch[axis] = float(std::hypot(x, y) * 1.00001);
    }
    return bounds;
}

bool Context::record_rays(Frame& frame, SceneCache& scene, const mp6rt_evaluate_desc& desc,
                          const ShaderParameters& parameters, [[maybe_unused]] bool timed, uint32_t cameraKey,
                          bool& recordedPlanarVertices) {
    const bool samePlanarSlot = frame.planarVertexSubmission && frame.planarVertexSubmission == frame.value &&
                                frame.value == scene.lastUse && cameraKey && cameraKey == scene.cameraKey &&
                                scene.viewport == scene_viewport(desc);
    frame.planarVertexSubmission = 0;
    uint8_t* classes = nullptr;
    if (desc.triangleMasks || desc.triangleGroups) {
        if (!pendingClasses.reserve(desc.triangleCount)) {
            allocationPressure = true;
            warn("DXR triangle classification allocation failed");
            return false;
        }
        classes = pendingClasses.data.get();
    }
    GeometryLayout groups[kGeometryGroups]{};
    uint32_t maskedCount;
    if (!classify_geometry(desc, classes, groups, maskedCount)) {
        warn("DXR rejected triangle classes, opacity masks or triangle UVs");
        return false;
    }
    const uint64_t vertexBytes = uint64_t(desc.triangleCount) * sizeof(mp6rt_triangle);
    const bool sameLayout = scene.same_layout(desc, maskedCount, pendingClasses);
    // Keep the last submitted partition intact until this list is submitted.
    auto& staticGeometry = scene.staticLayouts[scene.activeStaticLayout ^ 1];
    staticGeometry = scene.staticLayouts[scene.activeStaticLayout];
    bool identical = false;
    const bool staticChanged = staticGeometry.update(desc, classes, scene.geometry.get(), sameLayout, identical);
    const bool reuse = identical && !staticChanged;
    const bool split = staticGeometry.count() != 0;
    const bool buildStatic = split && staticChanged;
    for (uint32_t index = 0; index < staticGeometry.counts.size(); ++index) {
        auto& cached = groups[index == 0 ? kWorldCached : kWorldAuthoredCached];
        auto& active = groups[index == 0 ? kWorldMoving : kWorldAuthoredCasters];
        cached.opaqueCount = staticGeometry.counts[index].opaque;
        cached.maskedCount = staticGeometry.counts[index].masked;
        active.opaqueCount -= cached.opaqueCount;
        active.maskedCount -= cached.maskedCount;
    }
    PlanarGridParameters planar{};
    if (planarAvailable && !desc.sharedScene) {
        if (scene.planarRetry) {
            --scene.planarRetry;
        } else {
            planar = plan_visibility_grid(desc, parameters, scene.planarHint);
            if (!planar.enabled[0] && !planar.enabled[1]) scene.planarRetry = kPlanarRetryJobs;
        }
    }
    bool buildPlanarGrid = planar.enabled[0] || planar.enabled[1];
    planar.enabled[2] = desc.triangleCount;

    // Keep every moving vertex contiguous so the old static BLAS can avoid
    // all vertex uploads on unchanged blocks, even in a mixed scene.
    // Secondary hits also read materials on off-camera world and AO geometry.
    // Translucent projector geometry (bit 8) is never a diffuse surface.
    const uint8_t materialMask = (parameters.effects & MP6RT_EFFECT_GI)
        ? uint8_t(kReceiverInstanceMask | 16 | 32 | 64 | 128) : kReceiverInstanceMask;
    uint32_t firstTriangle = 0, firstMask = 0, receiverCount = 0, instanceCount = 0;
    unsigned planarRange = 0;
    for (uint32_t index : {kWorldMoving, kAuthoredCasters, kAuthoredReceivers, kWorldAuthoredCasters,
                           kTranslucentAuthoredCasters, kCulledWorldCasters, kCulledWorldAuthoredCasters,
                           kAoGeometry, kCulledAoCasters, kAoAuthoredCasters, kCulledAoAuthoredCasters,
                           kNativeContact, kWorldCached, kWorldAuthoredCached}) {
        auto& group = groups[index];
        group.firstTriangle = firstTriangle;
        group.firstMask = firstMask;
        const uint32_t count = group.opaqueCount + group.maskedCount;
        // Keep the BLAS vertices in their original order. Receiver metadata
        // has separate offsets so caster-only geometry never occupies it.
        if (kInstanceMasks[index] & materialMask) {
            group.firstReceiver = receiverCount;
            receiverCount += count;
        } else {
            // Caster-only groups cannot carry a convex receiver identity.
            group.firstReceiver = UINT32_MAX;
        }
        firstTriangle += count;
        if (buildPlanarGrid) {
            planar.ranges[planarRange / 4][planarRange % 4] = firstTriangle | (uint32_t(kInstanceMasks[index]) << 24);
            ++planarRange;
        }
        firstMask += group.maskedCount;
        instanceCount += count != 0;
    }
    // Both AO and soft shadows issue multiple rays per pixel. On large views
    // their traversal savings can offset the extra moving BLAS build cost.
    const uint64_t pixels = uint64_t(parameters.rect[2] - parameters.rect[0]) *
                            (parameters.rect[3] - parameters.rect[1]);
    constexpr uint32_t kMultiRayEffects = MP6RT_EFFECT_AO | MP6RT_EFFECT_SOFT_SHADOWS;
    const bool fastTraceBlas = pixels >= kFastTraceMinPixels &&
                               (parameters.effects & kMultiRayEffects) == kMultiRayEffects;
    const bool refittable = !reuse && active_triangles(desc);
    // DXR updates must use the preference flags that built the moving BLAS.
    bool refit = sameLayout && !staticChanged && scene.refittable && refittable && scene.refits < kMaxRefits &&
                 scene.fastTraceBlas == fastTraceBlas;
    const uint64_t dynamicVertexBytes = uint64_t(groups[kWorldCached].firstTriangle) * sizeof(mp6rt_triangle);
    const uint64_t idsOffset = align_up(vertexBytes, D3D12_RAW_UAV_SRV_BYTE_ALIGNMENT);
    const uint64_t idBytes = parameters.focusCasterId ? uint64_t(desc.triangleCount) * sizeof(uint32_t) : sizeof(uint32_t);
    const bool hasReceivers = parameters.effects & MP6RT_EFFECT_LIGHTING;
    const uint64_t receiverOffset = align_up(idsOffset + idBytes, D3D12_RAW_UAV_SRV_BYTE_ALIGNMENT);
    const uint64_t receiverBytes = uint64_t(std::max(hasReceivers ? receiverCount : 0u, 1u)) * sizeof(mp6rt_receiver);
    const uint64_t maskedOffset = align_up(receiverOffset + receiverBytes, D3D12_RAW_UAV_SRV_BYTE_ALIGNMENT);
    const uint64_t maskedBytes = uint64_t(std::max(maskedCount, 1u)) * sizeof(mp6rt_masked_triangle);
    const uint64_t opacityMasksOffset = align_up(maskedOffset + maskedBytes, D3D12_RAW_UAV_SRV_BYTE_ALIGNMENT);
    const uint64_t opacityMasksBytes = uint64_t(std::max(desc.opacityMaskCount, 1u)) * sizeof(mp6rt_opacity_mask);
    const uint64_t opacityTexelsOffset = align_up(opacityMasksOffset + opacityMasksBytes, D3D12_RAW_UAV_SRV_BYTE_ALIGNMENT);
    const uint64_t opacityTexelsBytes = align_up(std::max(desc.opacityTexelCount, 1u), sizeof(uint32_t));
    const uint64_t diffuseOffset = align_up(opacityTexelsOffset + opacityTexelsBytes, D3D12_RAW_UAV_SRV_BYTE_ALIGNMENT);
    // The root SRV has no length. Supply the bounds before the one-based data.
    const uint32_t diffuseCount = (parameters.effects & MP6RT_EFFECT_GI) ? desc.diffuseBlockCount : 0;
    const uint64_t geometryBytes = diffuseOffset + (1ull + diffuseCount) * sizeof(mp6rt_diffuse_block);
    const uint64_t instanceOffset = align_up(geometryBytes, D3D12_RAYTRACING_INSTANCE_DESCS_BYTE_ALIGNMENT);
    const uint64_t constantsOffset = align_up(instanceOffset + instanceCount * sizeof(D3D12_RAYTRACING_INSTANCE_DESC),
                                              D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);
    const uint64_t baseUploadBytes = constantsOffset + sizeof(parameters);
    const uint64_t planarOffset = align_up(baseUploadBytes, D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);
    const uint64_t planarClearOffset = planarOffset + sizeof(planar);
    const uint64_t planarUploadBytes = planarClearOffset + kPlanarGridBytes;

    constexpr auto kDefault = D3D12_HEAP_TYPE_DEFAULT;
    constexpr auto kNone = D3D12_RESOURCE_FLAG_NONE;
    constexpr auto kUav = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    constexpr auto kAsState = D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE;
    constexpr auto kCommon = D3D12_RESOURCE_STATE_COMMON;
    constexpr auto kUpload = D3D12_HEAP_TYPE_UPLOAD;
    constexpr auto kUploadRead = D3D12_RESOURCE_STATE_GENERIC_READ;
    constexpr auto kPlanarWrite = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    constexpr auto kPlanarRead = D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER;
    if (buildPlanarGrid &&
        (!ensure_buffer(frame.planarGrid, kPlanarGridBytes, kDefault, kCommon, kUav, "Planar grid allocation") ||
         !ensure_buffer(frame.upload, planarUploadBytes, kUpload, kUploadRead, kNone, "Planar upload allocation"))) {
        planarAvailable = false;
        buildPlanarGrid = false;
    }
    // The prior slot has all current positions for the unchanged static
    // groups only while its geometry allocation remains intact.
    const bool retainPlanarVertices = buildPlanarGrid && samePlanarSlot && sameLayout && !staticChanged &&
                                      frame.geometry && frame.geometry->GetDesc().Width >= geometryBytes;
    if ((!buildPlanarGrid &&
         !ensure_buffer(frame.upload, baseUploadBytes, kUpload, kUploadRead, kNone, "DXR frame upload allocation")) ||
        (!retainPlanarVertices &&
         !ensure_buffer(frame.geometry, geometryBytes, kDefault, kCommon, kNone, "DXR geometry allocation"))) {
        return false;
    }
    const bool copyAllVertices = buildStatic || (buildPlanarGrid && !retainPlanarVertices);
    const uint64_t copiedVertices = copyAllVertices ? vertexBytes : (reuse ? 0 : dynamicVertexBytes);
    const auto uploadAddress = frame.upload->GetGPUVirtualAddress();
    const auto geometryAddress = frame.geometry->GetGPUVirtualAddress();

    // Each instance stores its opaque and masked triangles consecutively. The
    // instance ID and geometry index identify the matching shader side data.
    D3D12_RAYTRACING_GEOMETRY_DESC geometries[kGeometryGroups][2]{};
    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC blasBuilds[kGeometryGroups]{};
    D3D12_RAYTRACING_INSTANCE_DESC instances[kGeometryGroups]{};
    for (uint32_t instanceId = 0; instanceId < kGeometryGroups; ++instanceId) {
        const auto& group = groups[instanceId];
        if (!group.opaqueCount && !group.maskedCount) continue;
        auto& inputs = blasBuilds[instanceId].Inputs;
        inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
        inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
        inputs.pGeometryDescs = geometries[instanceId];
        inputs.Flags = cached_group(instanceId) || fastTraceBlas
            ? D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE
            : D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD;
        if (!cached_group(instanceId) && refittable)
            inputs.Flags |= D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_UPDATE;
        const auto appendGeometry = [&](uint32_t count, uint32_t first, D3D12_RAYTRACING_GEOMETRY_FLAGS flags) {
            if (!count) return;
            auto& geometry = geometries[instanceId][inputs.NumDescs++];
            geometry.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
            geometry.Flags = flags;
            geometry.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
            geometry.Triangles.VertexCount = count * 3;
            geometry.Triangles.VertexBuffer.StartAddress = geometryAddress + uint64_t(first) * sizeof(mp6rt_triangle);
            geometry.Triangles.VertexBuffer.StrideInBytes = 3 * sizeof(float);
        };
        appendGeometry(group.opaqueCount, group.firstTriangle, D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE);
        // Opacity is multiplied for every translucent hit. An implementation
        // may otherwise return the same primitive more than once.
        const auto maskedFlags = instanceId == kTranslucentAuthoredCasters
            ? D3D12_RAYTRACING_GEOMETRY_FLAG_NO_DUPLICATE_ANYHIT_INVOCATION
            : D3D12_RAYTRACING_GEOMETRY_FLAG_NONE;
        appendGeometry(group.maskedCount, group.firstTriangle + group.opaqueCount, maskedFlags);
        auto& instance = instances[instanceId];
        instance.Transform[0][0] = instance.Transform[1][1] = instance.Transform[2][2] = 1.0f;
        instance.InstanceID = instanceId;
        instance.InstanceMask = kInstanceMasks[instanceId];
    }

    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC tlasBuild{};
    tlasBuild.Inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
    tlasBuild.Inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD;
    tlasBuild.Inputs.NumDescs = instanceCount;
    tlasBuild.Inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
    tlasBuild.Inputs.InstanceDescs = uploadAddress + instanceOffset;

    for (uint32_t index = 0; index < kGeometryGroups; ++index) {
        frame.blas[index] = blasBuilds[index].Inputs.NumDescs ? scene.blas[index] : nullptr;
    }
    frame.tlas = scene.tlas;
    // Where each BLAS build keeps its scratch data. Builds that share no
    // memory run without a barrier between them.
    uint64_t scratchOffsets[kGeometryGroups]{};
    if (!reuse) {
        uint64_t scratchBytes = 0;
        for (uint32_t index = 0; index < kGeometryGroups; ++index) {
            if (!blasBuilds[index].Inputs.NumDescs || (cached_group(index) && !buildStatic)) continue;
            auto& known = scene.prebuild[index];
            const auto flags = static_cast<uint32_t>(blasBuilds[index].Inputs.Flags);
            if (known.opaque != groups[index].opaqueCount || known.masked != groups[index].maskedCount ||
                known.flags != flags) {
                known = {groups[index].opaqueCount, groups[index].maskedCount, flags, {}};
                device->GetRaytracingAccelerationStructurePrebuildInfo(&blasBuilds[index].Inputs, &known.info);
            }
            const auto size = known.info;
            auto& resource = frame.blas[index];
            bool update = refit && !cached_group(index);
            if (update && (!resource || resource->GetDesc().Width < size.ResultDataMaxSizeInBytes)) {
                // A refit requires all of the moving groups to retain their allocation.
                refit = update = false;
            }
            scratchOffsets[index] = scratchBytes;
            scratchBytes += align_up(std::max(size.ScratchDataSizeInBytes, size.UpdateScratchDataSizeInBytes),
                                     D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT);
            if (!size.ResultDataMaxSizeInBytes ||
                !ensure_buffer(resource, size.ResultDataMaxSizeInBytes, kDefault, kAsState, kUav,
                               "DXR BLAS allocation")) return false;
        }
        auto& knownTlas = scene.prebuild[kGeometryGroups];
        if (knownTlas.opaque != instanceCount || knownTlas.flags != 0) {
            knownTlas = {instanceCount, 0, 0, {}};
            device->GetRaytracingAccelerationStructurePrebuildInfo(&tlasBuild.Inputs, &knownTlas.info);
        }
        const auto tlasSize = knownTlas.info;
        scratchBytes = std::max(scratchBytes, tlasSize.ScratchDataSizeInBytes);
        if (!tlasSize.ResultDataMaxSizeInBytes ||
            !ensure_buffer(frame.scratch, scratchBytes, kDefault, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kUav,
                           "DXR scratch allocation") ||
            !ensure_buffer(frame.tlas, tlasSize.ResultDataMaxSizeInBytes, kDefault, kAsState, kUav, "DXR TLAS allocation")) {
            return false;
        }
    }
    uint32_t nextInstance = 0;
    for (uint32_t index = 0; index < kGeometryGroups; ++index) {
        if (!frame.blas[index]) continue;
        instances[index].AccelerationStructure = frame.blas[index]->GetGPUVirtualAddress();
        instances[nextInstance++] = instances[index];
    }
    void* mapped = nullptr;
    const D3D12_RANGE noRead{0, 0};
    if (!check(frame.upload->Map(0, &noRead, &mapped), "DXR frame upload map")) {
        return false;
    }
    auto* bytes = static_cast<unsigned char*>(mapped);
    if (!parameters.focusCasterId) {
        std::memset(bytes + idsOffset, 0, idBytes);
    }
    if (!hasReceivers || !receiverCount) {
        std::memset(bytes + receiverOffset, 0, receiverBytes);
    }
    const bool grouped = maskedCount || desc.triangleGroups;
    if (split || grouped) {
        uint32_t vertexIndices[kGeometryGroups][2];
        uint32_t maskIndices[kGeometryGroups];
        for (uint32_t i = 0; i < kGeometryGroups; ++i) {
            vertexIndices[i][0] = groups[i].firstTriangle;
            vertexIndices[i][1] = groups[i].firstTriangle + groups[i].opaqueCount;
            maskIndices[i] = groups[i].firstMask;
        }
        uint32_t cacheRunEnd = 0;
        bool cached = false;
        for (uint32_t i = 0; i < desc.triangleCount;) {
            if (i == cacheRunEnd) {
                cacheRunEnd = desc.triangleCount;
                if (split) {
                    cached = staticGeometry.contains(i);
                    cacheRunEnd = std::min(cacheRunEnd, i + kStaticBlockTriangles);
                    while (cacheRunEnd < desc.triangleCount && staticGeometry.contains(cacheRunEnd) == cached) {
                        cacheRunEnd = std::min(desc.triangleCount, cacheRunEnd + kStaticBlockTriangles);
                    }
                }
            }
            const auto* triangleMask = maskedCount ? desc.triangleMasks + i : nullptr;
            const uint8_t classification = grouped ? classes[i] : 0;
            const bool masked = (classification & 1) != 0;
            const uint32_t role = classification >> 1;
            const uint32_t group = cached ? (role ? kWorldAuthoredCached : kWorldCached) :
                                            (role ? role + 1 : kWorldMoving);
            uint32_t end = cacheRunEnd;
            if (grouped) {
                uint32_t next = i + 1;
                while (next < end && classes[next] == classification) ++next;
                end = next;
            }
            const uint32_t count = end - i;
            auto& cursor = vertexIndices[group][masked];
            const uint32_t index = cursor;
            cursor += count;
            if (masked) {
                auto& maskIndex = maskIndices[group];
                std::memcpy(bytes + maskedOffset + size_t(maskIndex) * sizeof(*triangleMask),
                            triangleMask, count * sizeof(*triangleMask));
                maskIndex += count;
            }
            const size_t vertexOffset = size_t(index) * sizeof(mp6rt_triangle);
            if (vertexOffset < copiedVertices) {
                std::memcpy(bytes + vertexOffset, desc.triangles + i, count * sizeof(mp6rt_triangle));
            }
            if (parameters.focusCasterId) {
                std::memcpy(bytes + idsOffset + size_t(index) * sizeof(uint32_t),
                            desc.triangleCasterIds + i, count * sizeof(uint32_t));
            }
            if (hasReceivers && groups[group].firstReceiver != UINT32_MAX) {
                const uint32_t receiverIndex = groups[group].firstReceiver + (index - groups[group].firstTriangle);
                std::memcpy(bytes + receiverOffset + size_t(receiverIndex) * sizeof(mp6rt_receiver),
                            desc.triangleReceivers + i, count * sizeof(mp6rt_receiver));
            }
            i = end;
        }
    } else {
        if (copiedVertices) std::memcpy(bytes, desc.triangles, copiedVertices);
        if (parameters.focusCasterId) std::memcpy(bytes + idsOffset, desc.triangleCasterIds, idBytes);
        if (hasReceivers) std::memcpy(bytes + receiverOffset, desc.triangleReceivers, receiverBytes);
    }
    if (desc.opacityMaskCount) {
        std::memcpy(bytes + opacityMasksOffset, desc.opacityMasks, opacityMasksBytes);
        std::memcpy(bytes + opacityTexelsOffset, desc.opacityTexels, desc.opacityTexelCount);
        std::memset(bytes + opacityTexelsOffset + desc.opacityTexelCount, 0, opacityTexelsBytes - desc.opacityTexelCount);
    } else {
        const uint64_t clearOffset = maskedCount ? opacityMasksOffset : maskedOffset;
        std::memset(bytes + clearOffset, 0, diffuseOffset - clearOffset);
    }
    const mp6rt_diffuse_block diffuseHeader{{diffuseCount, 0, 0, 0}};
    std::memcpy(bytes + diffuseOffset, &diffuseHeader, sizeof(diffuseHeader));
    if (diffuseCount)
        std::memcpy(bytes + diffuseOffset + sizeof(diffuseHeader), desc.diffuseBlocks,
                    size_t(diffuseCount) * sizeof(mp6rt_diffuse_block));
    if (!reuse) std::memcpy(bytes + instanceOffset, instances, instanceCount * sizeof(instances[0]));
    ShaderParameters shaderParams = parameters;
    if ((parameters.effects & MP6RT_EFFECT_AUTHORED_SHADOWS) && !parameters.focusCasterId) {
        shaderParams.projectorBounds = build_projector_bounds(desc, groups);
    }
    // Keep the original 8x8 pixel grid so wave-based ray refinement is identical
    // at split-screen edges. The composite reads up to two texels outside its scissor.
    constexpr uint32_t groupSize = 8, filterRadius = 2;
    const uint32_t extent[] = {targets.width, targets.height};
    uint32_t groupCount[2];
    for (unsigned axis = 0; axis < 2; ++axis) {
        const uint32_t first = std::max(parameters.rect[axis], filterRadius) - filterRadius;
        const uint32_t end = std::min(parameters.rect[axis + 2] + filterRadius, extent[axis]);
        shaderParams.dispatchOrigin[axis] = (first / groupSize) * groupSize;
        groupCount[axis] = (end - shaderParams.dispatchOrigin[axis] + groupSize - 1) / groupSize;
    }
    for (uint32_t index = 0; index < kGeometryGroups; ++index) {
        const auto& group = groups[index];
        if (group.maskedCount) shaderParams.maskedGroups |= kInstanceMasks[index];
        if (group.owned) shaderParams.ownedGroups |= kInstanceMasks[index];
        shaderParams.geometry[index] = {group.firstTriangle, group.firstMask, group.opaqueCount, group.firstReceiver};
    }
    std::memcpy(bytes + constantsOffset, &shaderParams, sizeof(shaderParams));
    if (desc.sharedScene) {
        // Valid once this job is submitted (evaluate): the jobs that follow
        // read this slot's side tables and trace its structures.
        follow.materialEffects = parameters.effects & (MP6RT_EFFECT_LIGHTING | MP6RT_EFFECT_GI);
        follow.geometry = frame.geometry;
        follow.idsOffset = idsOffset;
        follow.receiverOffset = receiverOffset;
        follow.maskedOffset = maskedOffset;
        follow.opacityMasksOffset = opacityMasksOffset;
        follow.opacityTexelsOffset = opacityTexelsOffset;
        follow.diffuseOffset = diffuseOffset;
        std::copy_n(groups, kGeometryGroups, follow.groups.begin());
        follow.maskedCount = maskedCount;
    }
    if (buildPlanarGrid) {
        std::memcpy(bytes + planarOffset, &planar, sizeof(planar));
        std::memset(bytes + planarClearOffset, 0, kPlanarGridBytes);
    }
    const D3D12_RANGE written{copiedVertices ? 0 : idsOffset,
                              buildPlanarGrid ? planarUploadBytes : baseUploadBytes};
    frame.upload->Unmap(0, &written);

    auto* list = frame.list.Get();
    constexpr auto kCopyDest = D3D12_RESOURCE_STATE_COPY_DEST;
    constexpr auto kShaderRead = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    auto toCopy = transition(frame.geometry.Get(), kCommon, kCopyDest);
    list->ResourceBarrier(1, &toCopy);
    if (copiedVertices == vertexBytes) {
        list->CopyBufferRegion(frame.geometry.Get(), 0, frame.upload.Get(), 0, geometryBytes);
    } else {
        if (copiedVertices) list->CopyBufferRegion(frame.geometry.Get(), 0, frame.upload.Get(), 0, copiedVertices);
        list->CopyBufferRegion(frame.geometry.Get(), idsOffset, frame.upload.Get(), idsOffset, geometryBytes - idsOffset);
    }
    auto toRead = transition(frame.geometry.Get(), kCopyDest, kShaderRead);
    list->ResourceBarrier(1, &toRead);

    tlasBuild.DestAccelerationStructureData = frame.tlas->GetGPUVirtualAddress();
    if (!reuse) {
        // Older in-flight lists on this queue may still be traversing either structure.
        bool sharesAcceleration = frame.tlas == scene.tlas;
        for (uint32_t index = 0; index < kGeometryGroups; ++index) {
            sharesAcceleration |= frame.blas[index] && frame.blas[index] == scene.blas[index];
        }
        if (sharesAcceleration) uav_barrier(list, nullptr);
        const auto scratchAddress = frame.scratch->GetGPUVirtualAddress();
        for (uint32_t index = 0; index < kGeometryGroups; ++index) {
            auto& build = blasBuilds[index];
            if (!build.Inputs.NumDescs || (cached_group(index) && !buildStatic)) continue;
            build.DestAccelerationStructureData = frame.blas[index]->GetGPUVirtualAddress();
            build.ScratchAccelerationStructureData = scratchAddress + scratchOffsets[index];
            if (refit && !cached_group(index)) {
                build.Inputs.Flags |= D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE;
                build.SourceAccelerationStructureData = build.DestAccelerationStructureData;
            }
            list->BuildRaytracingAccelerationStructure(&build, 0, nullptr);
        }
        // The TLAS reads every BLAS, and reuses their scratch space.
        uav_barrier(list, nullptr);
        tlasBuild.ScratchAccelerationStructureData = scratchAddress;
        list->BuildRaytracingAccelerationStructure(&tlasBuild, 0, nullptr);
        uav_barrier(list, frame.tlas.Get());
    }
    if (buildPlanarGrid) {
        auto* grid = frame.planarGrid.Get();
        auto copyGrid = transition(grid, kCommon, kCopyDest);
        list->ResourceBarrier(1, &copyGrid);
        list->CopyBufferRegion(grid, 0, frame.upload.Get(), planarClearOffset, kPlanarGridBytes);
        auto writeGrid = transition(grid, kCopyDest, kPlanarWrite);
        list->ResourceBarrier(1, &writeGrid);
        list->SetComputeRootSignature(rootSignature.Get());
        list->SetPipelineState(planarGridPipeline.Get());
        list->SetComputeRootShaderResourceView(8, geometryAddress);
        list->SetComputeRootUnorderedAccessView(9, grid->GetGPUVirtualAddress());
        list->SetComputeRootConstantBufferView(10, uploadAddress + planarOffset);
        list->Dispatch((desc.triangleCount + 63) / 64, 1, 1);
        auto readGrid = transition(grid, kPlanarWrite, kPlanarRead);
        list->ResourceBarrier(1, &readGrid);
    }

    const D3D12_RESOURCE_BARRIER startDepth =
        transition(targets.depth.resource.Get(), kCommon, kShaderRead);
    list->ResourceBarrier(1, &startDepth);
    list->SetPipelineState(buildPlanarGrid ? planarRayPipeline.Get() : pipeline.Get());
    list->SetComputeRootSignature(rootSignature.Get());
    list->SetComputeRootConstantBufferView(0, uploadAddress + constantsOffset);
    list->SetComputeRootShaderResourceView(1, tlasBuild.DestAccelerationStructureData);
    list->SetComputeRootShaderResourceView(2, geometryAddress + idsOffset);
    list->SetComputeRootShaderResourceView(3, geometryAddress + receiverOffset);
    list->SetComputeRootShaderResourceView(4, geometryAddress + maskedOffset);
    list->SetComputeRootShaderResourceView(5, geometryAddress + opacityMasksOffset);
    list->SetComputeRootShaderResourceView(6, geometryAddress + opacityTexelsOffset);
    list->SetComputeRootShaderResourceView(12, geometryAddress + diffuseOffset);
    list->SetComputeRootDescriptorTable(7, descriptors->GetGPUDescriptorHandleForHeapStart());
    if (buildPlanarGrid) {
        list->SetComputeRootConstantBufferView(10, uploadAddress + planarOffset);
        list->SetComputeRootConstantBufferView(11, frame.planarGrid->GetGPUVirtualAddress());
    }
    list->Dispatch(groupCount[0], groupCount[1], 1);
    const D3D12_RESOURCE_BARRIER finish[] = {
        transition(targets.depth.resource.Get(), kShaderRead, kCommon),
        transition(frame.geometry.Get(), kShaderRead, kCommon),
    };
    list->ResourceBarrier(2, finish);
    if (buildPlanarGrid) {
        auto releaseGrid = transition(frame.planarGrid.Get(), kPlanarRead, kCommon);
        list->ResourceBarrier(1, &releaseGrid);
    }
    frame.builtAcceleration = !reuse;
    frame.allowsRefit = refittable;
    frame.refitted = refit;
    frame.fastTraceBlas = fastTraceBlas;
    frame.maskedCount = maskedCount;
    if (desc.sharedScene) {
        follow.tlas = frame.tlas;
        follow.blas = frame.blas;
    }
    recordedPlanarVertices = buildPlanarGrid;
    return true;
}

// A job that follows the first of a shared scene: its own constants, the
// first job's side tables and structures, and one dispatch.
bool Context::record_follow(Frame& frame, const mp6rt_evaluate_desc& desc, const ShaderParameters& parameters,
                            [[maybe_unused]] bool timed) {
    constexpr auto kCommon = D3D12_RESOURCE_STATE_COMMON;
    constexpr auto kShaderRead = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    if (!ensure_buffer(frame.upload, sizeof(ShaderParameters), D3D12_HEAP_TYPE_UPLOAD,
                       D3D12_RESOURCE_STATE_GENERIC_READ, D3D12_RESOURCE_FLAG_NONE, "DXR frame upload allocation")) {
        return false;
    }
    ShaderParameters shaderParams = parameters;
    if ((parameters.effects & MP6RT_EFFECT_AUTHORED_SHADOWS) && !parameters.focusCasterId) {
        shaderParams.projectorBounds = build_projector_bounds(desc, follow.groups.data());
    }
    // The same 8x8 grid and filter margin as record_rays.
    constexpr uint32_t groupSize = 8, filterRadius = 2;
    const uint32_t extent[] = {targets.width, targets.height};
    uint32_t groupCount[2];
    for (unsigned axis = 0; axis < 2; ++axis) {
        const uint32_t first = std::max(parameters.rect[axis], filterRadius) - filterRadius;
        const uint32_t end = std::min(parameters.rect[axis + 2] + filterRadius, extent[axis]);
        shaderParams.dispatchOrigin[axis] = (first / groupSize) * groupSize;
        groupCount[axis] = (end - shaderParams.dispatchOrigin[axis] + groupSize - 1) / groupSize;
    }
    for (uint32_t index = 0; index < kGeometryGroups; ++index) {
        const auto& group = follow.groups[index];
        if (group.maskedCount) shaderParams.maskedGroups |= kInstanceMasks[index];
        if (group.owned) shaderParams.ownedGroups |= kInstanceMasks[index];
        shaderParams.geometry[index] = {group.firstTriangle, group.firstMask, group.opaqueCount, group.firstReceiver};
    }
    void* mapped = nullptr;
    const D3D12_RANGE noRead{0, 0};
    if (!check(frame.upload->Map(0, &noRead, &mapped), "DXR frame upload map")) {
        return false;
    }
    std::memcpy(mapped, &shaderParams, sizeof(shaderParams));
    const D3D12_RANGE written{0, sizeof(shaderParams)};
    frame.upload->Unmap(0, &written);

    frame.followedGeometry = follow.geometry;
    frame.blas = follow.blas;
    frame.tlas = follow.tlas;
    auto* list = frame.list.Get();
    const D3D12_RESOURCE_BARRIER start[] = {
        transition(follow.geometry.Get(), kCommon, kShaderRead),
        transition(targets.depth.resource.Get(), kCommon, kShaderRead),
    };
    list->ResourceBarrier(2, start);
    const auto geometryAddress = follow.geometry->GetGPUVirtualAddress();
    list->SetPipelineState(pipeline.Get());
    list->SetComputeRootSignature(rootSignature.Get());
    list->SetComputeRootConstantBufferView(0, frame.upload->GetGPUVirtualAddress());
    list->SetComputeRootShaderResourceView(1, follow.tlas->GetGPUVirtualAddress());
    list->SetComputeRootShaderResourceView(2, geometryAddress + follow.idsOffset);
    list->SetComputeRootShaderResourceView(3, geometryAddress + follow.receiverOffset);
    list->SetComputeRootShaderResourceView(4, geometryAddress + follow.maskedOffset);
    list->SetComputeRootShaderResourceView(5, geometryAddress + follow.opacityMasksOffset);
    list->SetComputeRootShaderResourceView(6, geometryAddress + follow.opacityTexelsOffset);
    list->SetComputeRootShaderResourceView(12, geometryAddress + follow.diffuseOffset);
    list->SetComputeRootDescriptorTable(7, descriptors->GetGPUDescriptorHandleForHeapStart());
    list->Dispatch(groupCount[0], groupCount[1], 1);
    const D3D12_RESOURCE_BARRIER finish[] = {
        transition(follow.geometry.Get(), kShaderRead, kCommon),
        transition(targets.depth.resource.Get(), kShaderRead, kCommon),
    };
    list->ResourceBarrier(2, finish);
    frame.builtAcceleration = false;
    frame.allowsRefit = false;
    frame.refitted = false;
    frame.maskedCount = follow.maskedCount;
    return true;
}

bool valid_evaluation(const mp6rt_evaluate_desc& desc) {
    if (desc.triangleCount > MP6RT_MAX_TRIANGLES || (desc.triangleCount && !desc.triangles) ||
        desc.diffuseBlockCount > MP6RT_MAX_DIFFUSE_BLOCKS || (desc.diffuseBlockCount && !desc.diffuseBlocks) ||
        desc.lightCount > MP6RT_MAX_LIGHTS || (desc.lightCount && !desc.lights) ||
        desc.waitCount > MP6RT_MAX_WAIT_FENCES || (desc.waitCount && !desc.waits) ||
        (desc.effects & ~(kDirectEffects | MP6RT_EFFECT_AO | MP6RT_EFFECT_SOFT_SHADOWS |
                          MP6RT_EFFECT_AUTHORED_SHADOWS | MP6RT_EFFECT_GI)) ||
        ((desc.effects & MP6RT_EFFECT_GI) &&
         (!(desc.effects & MP6RT_EFFECT_LIGHTING) || !desc.triangleReceivers || !desc.lightCount)) ||
        !(desc.viewportWidth > 0 && desc.viewportHeight > 0) ||
        !(desc.viewportMaxDepth > desc.viewportMinDepth)) {
        return false;
    }
    if ((desc.effects & kDirectEffects) &&
        (!(desc.rayBias >= 0 && desc.maxDistance > desc.rayBias) || !std::isfinite(desc.maxDistance))) {
        return false;
    }
    if ((desc.effects & MP6RT_EFFECT_AO) &&
        (!(desc.aoBias >= 0 && desc.aoRadius > desc.aoBias) || !std::isfinite(desc.aoRadius))) {
        return false;
    }
    if (desc.effects & MP6RT_EFFECT_AUTHORED_SHADOWS) {
        // A null group array means all triangles are ordinary world geometry.
        // An authored receiver can still be visible with no projector casters.
        if (!(desc.effects & MP6RT_EFFECT_LIGHTING) || !desc.triangleReceivers) {
            return false;
        }
        for (float value : desc.authoredProjector.position) {
            if (!std::isfinite(value)) return false;
        }
        for (const auto& row : desc.authoredProjector.axes) {
            for (float value : row) {
                if (!std::isfinite(value)) return false;
            }
        }
        for (float value : desc.authoredProjector.frustum) {
            if (!(value > 0) || !std::isfinite(value)) return false;
        }
        if (desc.authoredProjector.frustum[2] >= desc.authoredProjector.frustum[3]) return false;
    }
    const float cameraValues[] = {
        desc.viewportX, desc.viewportY, desc.viewportWidth, desc.viewportHeight,
        desc.viewportMinDepth, desc.viewportMaxDepth, desc.clearDepth,
    };
    for (float value : cameraValues) {
        if (!std::isfinite(value)) {
            return false;
        }
    }
    for (const auto& row : desc.inverseProjection) {
        for (float value : row) {
            if (!std::isfinite(value)) {
                return false;
            }
        }
    }
    return true;
}

ShaderParameters shader_parameters(const mp6rt_evaluate_desc& desc, const Targets& targets) {
    ShaderParameters p{};
    std::memcpy(p.inverseProjection, desc.inverseProjection, sizeof(p.inverseProjection));
    p.viewport[0] = desc.viewportX;
    p.viewport[1] = desc.viewportY;
    p.viewport[2] = desc.viewportWidth;
    p.viewport[3] = desc.viewportHeight;
    p.depthMin = desc.viewportMinDepth;
    p.depthRange = desc.viewportMaxDepth - desc.viewportMinDepth;
    p.clearDepth = desc.clearDepth;
    p.rayBias = desc.rayBias;
    p.width = targets.width;
    p.height = targets.height;
    p.rect[2] = targets.width;
    p.rect[3] = targets.height;
    if (desc.rectWidth && desc.rectHeight) {
        p.rect[0] = std::min(desc.rectX, targets.width);
        p.rect[1] = std::min(desc.rectY, targets.height);
        p.rect[2] = p.rect[0] + std::min(desc.rectWidth, targets.width - p.rect[0]);
        p.rect[3] = p.rect[1] + std::min(desc.rectHeight, targets.height - p.rect[1]);
    }
    p.maxDistance = desc.maxDistance;
    p.aoRadius = desc.aoRadius;
    p.aoBias = desc.aoBias;
    p.effects = desc.effects;
    for (unsigned axis = 0; axis < 3; ++axis) p.sceneFromView[axis][axis] = 1.0f;
    if (desc.sharedScene) {
        std::memcpy(p.sceneFromView, desc.sceneFromView, sizeof(p.sceneFromView));
        p.cameraBit = desc.cameraBit;
    }
    std::copy_n(desc.authoredProjector.position, 3, p.authoredShadowPosition);
    for (uint32_t axis = 0; axis < 3; ++axis)
        std::copy_n(desc.authoredProjector.axes[axis], 3, p.authoredShadowAxes[axis]);
    std::copy_n(desc.authoredProjector.frustum, 4, p.authoredShadowFrustum);
    if (!desc.triangleReceivers) {
        p.effects &= ~(MP6RT_EFFECT_LIGHTING | MP6RT_EFFECT_GI);
    }
    if (!(p.effects & kDirectEffects)) {
        p.effects &= ~MP6RT_EFFECT_SOFT_SHADOWS;
        return p;
    }
    float maxLightIntensity = 0;
    for (uint32_t i = 0; i < desc.lightCount; ++i) {
        const auto& light = desc.lights[i];
        if (light.intensity > 0 && std::isfinite(light.intensity) &&
            std::isfinite(light.positionOrDirection[0]) && std::isfinite(light.positionOrDirection[1]) &&
            std::isfinite(light.positionOrDirection[2])) {
            p.lights[p.lightCount++].light = light;
            maxLightIntensity = std::max(maxLightIntensity, light.intensity);
        }
    }
    for (uint32_t i = 0; i < p.lightCount; ++i) {
        p.lights[i].light.intensity /= maxLightIntensity;
    }
    if (p.lightCount == 0) {
        p.effects &= ~(MP6RT_EFFECT_SHADOWS | MP6RT_EFFECT_GI);
        if (!(p.effects & MP6RT_EFFECT_AUTHORED_SHADOWS)) {
            p.effects &= ~(MP6RT_EFFECT_LIGHTING | MP6RT_EFFECT_SOFT_SHADOWS);
        }
    }
    if (desc.triangleCasterIds) {
        p.focusCasterId = desc.focusCasterId;
    }
    return p;
}

uint64_t Context::evaluate(const mp6rt_evaluate_desc& desc, uint32_t cameraKey, uint32_t* timingStatus,
                           mp6rt_gate_fn gate, void* gateContext, bool deferred) {
    const bool writeLighting = desc.effects & MP6RT_EFFECT_LIGHTING;
    const bool following = desc.sharedScene && desc.followPrevious;
    // Any other job ends the scene the followers could trace.
    if (!following) follow.valid = false;
    if (queueError || !targets.width || (writeLighting && !targets.lighting.resource) || !valid_evaluation(desc) ||
        (following && (!follow.valid ||
                       ((desc.effects & (MP6RT_EFFECT_LIGHTING | MP6RT_EFFECT_GI)) & ~follow.materialEffects)))) {
        return 0;
    }
    if (deferred) {
        // The next slot must not be one whose list is still waiting.
        if (!sharedQueue || pendingCount >= MP6RT_MAX_PENDING || pendingCount + 1 >= kFrames) {
            return 0;
        }
    } else if (!flush_pending()) {
        return 0;
    }
    const uint64_t completed = fence->GetCompletedValue();
    if (completed == kDeviceRemoved) {
        queueError = true;
        warn("DXR device removed");
        return 0;
    }
    auto& frame = frames[nextFrame];
    if (frame.value > completed) {
        if (frameWaitDeferred) {
            return 0;
        }
        const bool ready = wait_for_value(frame.value, kFrameWaitTimeoutMs);
        if (!ready) {
            if (fence->GetCompletedValue() == kDeviceRemoved || FAILED(device->GetDeviceRemovedReason())) {
                queueError = true;
                warn("DXR device removed while waiting for a frame");
            } else {
                // Keep this slot intact and poll the fence on subsequent
                // frames. Once it completes, normal submissions resume.
                frameWaitDeferred = true;
                warn("DXR frame fence wait timed out; deferring until the frame completes");
            }
            return 0;
        }
    }
    frameWaitDeferred = false;

    std::array<ComPtr<ID3D12Fence>, MP6RT_MAX_WAIT_FENCES> waits;
    // A queue wait parks the hardware queue until the scheduler sees the fence,
    // which idles the GPU between Dawn's list and ours on every camera.
    const uint32_t waitCount = sharedQueue ? 0 : desc.waitCount;
    for (uint32_t i = 0; i < waitCount; ++i) {
        if (!desc.waits[i].value) continue;
        if (!check(device->OpenSharedHandle(desc.waits[i].handle, IID_PPV_ARGS(&waits[i])), "DXR input fence import")) {
            return 0;
        }
    }
    if (!check(frame.allocator->Reset(), "DXR command allocator reset") ||
        !check(frame.list->Reset(frame.allocator.Get(), nullptr), "DXR command list reset")) {
        return 0;
    }
    auto* list = frame.list.Get();
    ID3D12DescriptorHeap* heaps[] = {descriptors.Get()};
    list->SetDescriptorHeaps(1, heaps);
    constexpr auto kCommon = D3D12_RESOURCE_STATE_COMMON;
    constexpr auto kUavState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    auto* visibility = targets.visibility.resource.Get();
    const auto start = transition(visibility, kCommon, kUavState);
    list->ResourceBarrier(1, &start);
    auto* lighting = targets.lighting.resource.Get();
    if (writeLighting) {
        const auto startLighting = transition(lighting, kCommon, kUavState);
        list->ResourceBarrier(1, &startLighting);
    }

    ShaderParameters parameters = shader_parameters(desc, targets);
    const auto increment = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    const bool rayWork = desc.triangleCount && parameters.effects;
    if (desc.sharedScene) parameters.effects |= kEffectSharedScene;
    constexpr bool timed = false;
    bool recorded = true;
    bool recordedPlanarVertices = false;
    SceneCache* scene = nullptr;
    if (rayWork && following) {
        recorded = record_follow(frame, desc, parameters, timed);
    } else if (rayWork) {
        allocationPressure = false;
        scene = desc.sharedScene ? &sharedScene : &select_scene(desc, cameraKey);
        recorded = record_rays(frame, *scene, desc, parameters, timed, cameraKey, recordedPlanarVertices);
        if (!recorded && cacheViews && allocationPressure) {
            // Allocation happens before recording any AS or ray commands.
            // Relinquish the optional histories and retry with one cache.
            cacheViews = false;
            for (auto& cached : viewScenes) cached = {};
            const uint64_t available = fence->GetCompletedValue();
            if (available != kDeviceRemoved) {
                for (auto& submitted : frames) {
                    if (submitted.value <= available) {
                        submitted.blas = {};
                        submitted.tlas.Reset();
                    }
                }
            }
            scene = &largeScene;
            recorded = record_rays(frame, *scene, desc, parameters, timed, cameraKey, recordedPlanarVertices);
        }
    } else {
        auto gpuHandle = descriptors->GetGPUDescriptorHandleForHeapStart();
        gpuHandle.ptr += increment;
        const float lit[4] = {1, 0, 1, 1};
        list->ClearUnorderedAccessViewFloat(gpuHandle, clearDescriptors->GetCPUDescriptorHandleForHeapStart(),
                                            visibility, lit, 0, nullptr);
    }
    const auto finish = transition(visibility, kUavState, kCommon);
    list->ResourceBarrier(1, &finish);
    if (writeLighting) {
        if (!desc.triangleCount || !(parameters.effects & MP6RT_EFFECT_LIGHTING)) {
            auto gpu = descriptors->GetGPUDescriptorHandleForHeapStart();
            auto cpu = clearDescriptors->GetCPUDescriptorHandleForHeapStart();
            gpu.ptr += 2 * increment;
            cpu.ptr += increment;
            const uint32_t invalid[4] = {};
            list->ClearUnorderedAccessViewUint(gpu, cpu, lighting, invalid, 0, nullptr);
        }
        const auto finishLighting = transition(lighting, kUavState, kCommon);
        list->ResourceBarrier(1, &finishLighting);
    }
    const bool closed = check(list->Close(), "DXR command list close");
    if (!closed) {
        return 0;
    }
    if (!recorded) {
        return 0;
    }

    if (scene && frame.builtAcceleration) {
        scene->stage(desc);
    }
    if (gate) {
        // The caller's own earlier commands reach the queue before ours.
        const int abandoned = gate(gateContext);
        if (abandoned) {
            return 0;
        }
    }
    if (deferred) {
        pendingLists[pendingCount++] = list;
    }
    frame.waitFences = std::move(waits);
    for (uint32_t i = 0; i < waitCount && !deferred; ++i) {
        if (!frame.waitFences[i]) continue;
        if (!check(queue->Wait(frame.waitFences[i].Get(), desc.waits[i].value), "DXR input fence wait")) {
            queueError = true;
            return 0;
        }
    }
    const uint64_t value = fenceValue + 1;
    if (!deferred) {
        ID3D12CommandList* lists[] = {list};
        queue->ExecuteCommandLists(1, lists);
        const bool signaled = check(queue->Signal(fence.Get(), value), "DXR completion fence signal");
        if (!signaled) {
            queueError = true;
            return 0;
        }
    }
    // A deferred job reserves its value: flush_pending signals the last one.
    fenceValue = frame.value = value;
    if (desc.sharedScene && !following && rayWork && recorded) follow.valid = true;
    frame.planarVertexSubmission = recordedPlanarVertices ? value : 0;
    if (scene) {
        scene->blas = frame.blas;
        scene->tlas = frame.tlas;
        scene->activeStaticLayout ^= 1;
        if (frame.builtAcceleration) {
            scene->remember(desc, frame, pendingClasses);
        }
        scene->viewport = scene_viewport(desc);
        scene->cameraKey = cameraKey;
        scene->retainedTriangles = std::max(scene->retainedTriangles, desc.triangleCount);
        scene->lastUse = value;
    }
    if (timingStatus && rayWork) {
        *timingStatus = timed ? MP6RT_TIMING_RECORDED : MP6RT_TIMING_UNAVAILABLE;
    }
    nextFrame = (nextFrame + 1) % kFrames;
    return value;
}

} // namespace

extern "C" {


static int init_context(const mp6rt_init_desc* desc, ComPtr<ID3D12Device5> device = {},
                        ComPtr<ID3D12CommandQueue> queue = {}) {
    if (!desc || desc->abi != MP6RT_ABI || g_context || g_shutdownTimedOut) {
        return 1;
    }
    auto context = std::unique_ptr<Context>(new (std::nothrow) Context(desc->log));
    if (!context) {
        return 2;
    }
    context->device = std::move(device);
    context->queue = std::move(queue);
    if (!context->initialize({desc->luidLowPart, desc->luidHighPart})) {
        return 2;
    }
    g_context = std::move(context);
    return 0;
}

__declspec(dllexport) int mp6rt_init(const mp6rt_init_desc* desc) {
    return init_context(desc);
}

#ifdef MP6RT_WITH_DAWN
static bool bind_dawn_exports() {
    if (!GetModuleHandleW(L"webgpu_dawn.dll")) {
        return false;
    }
    __try {
        return SUCCEEDED(__HrLoadAllImportsForDll("webgpu_dawn.dll"));
    } __except (GetExceptionCode() == VcppException(ERROR_SEVERITY_ERROR, ERROR_MOD_NOT_FOUND) ||
                GetExceptionCode() == VcppException(ERROR_SEVERITY_ERROR, ERROR_PROC_NOT_FOUND)
                    ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        return false;
    }
}

__declspec(dllexport) int mp6rt_init_dawn_queue(const mp6rt_init_desc* desc, void* dawnDevice) {
    if (!desc || desc->abi != MP6RT_ABI || !dawnDevice || !bind_dawn_exports()) {
        return 1;
    }

    const auto webgpuDevice = static_cast<WGPUDevice>(dawnDevice);
    auto parentDevice = dawn::native::d3d12::GetD3D12Device(webgpuDevice);
    auto queue = dawn::native::d3d12::GetD3D12CommandQueue(webgpuDevice);
    ComPtr<ID3D12Device5> device;
    ComPtr<IUnknown> deviceIdentity, queueDeviceIdentity;
    if (!parentDevice || !queue || queue->GetDesc().Type != D3D12_COMMAND_LIST_TYPE_DIRECT ||
        FAILED(parentDevice.As(&device)) || FAILED(parentDevice.As(&deviceIdentity)) ||
        FAILED(queue->GetDevice(IID_PPV_ARGS(&queueDeviceIdentity))) ||
        deviceIdentity.Get() != queueDeviceIdentity.Get()) {
        return 2;
    }
    const LUID luid = device->GetAdapterLuid();
    if (luid.LowPart != desc->luidLowPart || luid.HighPart != desc->luidHighPart) {
        return 2;
    }
    const int result = init_context(desc, std::move(device), std::move(queue));
    return result;
}
#endif

__declspec(dllexport) int mp6rt_configure(mp6rt_targets* targets) {
    if (!targets || !g_context || !targets->width || !targets->height ||
        targets->width > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
        targets->height > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION) {
        return 1;
    }
    if (!g_context->configure(targets->width, targets->height, targets->withLighting != 0)) {
        return 2;
    }
    targets->depth = g_context->targets.depth.handle.get();
    targets->visibility = g_context->targets.visibility.handle.get();
    targets->fence = g_context->sharedFence.get();
    targets->lighting = g_context->targets.lighting.handle.get();
    return 0;
}

__declspec(dllexport) uint32_t mp6rt_get_status(void) {
    if (!g_context || g_context->queueError || g_context->fence->GetCompletedValue() == kDeviceRemoved ||
        FAILED(g_context->device->GetDeviceRemovedReason())) {
        return MP6RT_STATUS_TERMINAL;
    }
    return MP6RT_STATUS_READY;
}

__declspec(dllexport) uint64_t mp6rt_evaluate_view(const mp6rt_evaluate_desc* desc, uint32_t cameraKey,
                                                 uint32_t* timingStatus) {
    if (timingStatus) {
        *timingStatus = MP6RT_TIMING_NO_RAYS;
    }
    return g_context && desc ? g_context->evaluate(*desc, cameraKey, timingStatus) : 0;
}

__declspec(dllexport) uint64_t mp6rt_evaluate_gated(const mp6rt_evaluate_desc* desc, uint32_t cameraKey,
                                                  uint32_t* timingStatus, mp6rt_gate_fn gate, void* gateContext) {
    if (timingStatus) {
        *timingStatus = MP6RT_TIMING_NO_RAYS;
    }
    // Input fences are only known once the caller has submitted, so a gated
    // job needs the ordering a shared queue gives.
    if (!g_context || !desc || !gate || !g_context->sharedQueue) {
        return 0;
    }
    return g_context->evaluate(*desc, cameraKey, timingStatus, gate, gateContext);
}

__declspec(dllexport) uint64_t mp6rt_record_view(const mp6rt_evaluate_desc* desc, uint32_t cameraKey,
                                               uint32_t* timingStatus) {
    if (timingStatus) {
        *timingStatus = MP6RT_TIMING_NO_RAYS;
    }
    if (!g_context || !desc) {
        return 0;
    }
    return g_context->evaluate(*desc, cameraKey, timingStatus, nullptr, nullptr, true);
}

__declspec(dllexport) uint64_t mp6rt_flush(void) {
    if (!g_context || !g_context->pendingCount) {
        return 0;
    }
    return g_context->flush_pending() ? g_context->fenceValue : 0;
}

__declspec(dllexport) uint64_t mp6rt_evaluate(const mp6rt_evaluate_desc* desc) {
    return mp6rt_evaluate_view(desc, 0, nullptr);
}


__declspec(dllexport) void mp6rt_shutdown() {
    if (g_context && !g_context->drain()) {
        // Process teardown will reclaim the device and resources. Releasing them
        // here could race a blocked queue still referencing the frame data.
        g_shutdownTimedOut = true;
        g_context.release();
    }
    g_context.reset();
}

} // extern "C"
