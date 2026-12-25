// Run with python tools/build_rt_helper.py --out build/rt-helper --smoke-test
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d12.h>
#include <d3d12sdklayers.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <vector>
#include "../../third_party/aurora/lib/gfx/raytracing_failure.hpp"
#include "../../third_party/aurora/lib/gfx/rt_helper_api.h"

using Microsoft::WRL::ComPtr;

void check(bool condition, const char* label) {
    if (!condition) {
        std::fprintf(stderr, "Failed: %s\n", label);
        std::exit(1);
    }
}
void hr(HRESULT result, const char* label) {
    if (FAILED(result)) {
        std::fprintf(stderr, "Error 0x%08lx: %s\n", static_cast<unsigned long>(result), label);
        std::exit(1);
    }
}
void log(int, const char* message) { std::puts(message); }

ComPtr<ID3D12Resource> buffer(ID3D12Device* device, UINT64 size, D3D12_HEAP_TYPE type, D3D12_RESOURCE_STATES state) {
    D3D12_HEAP_PROPERTIES properties{type, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1, 1};
    D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_BUFFER, 0, size, 1, 1, 1, DXGI_FORMAT_UNKNOWN,
                             {1,0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
    ComPtr<ID3D12Resource> resource;
    hr(device->CreateCommittedResource(&properties,D3D12_HEAP_FLAG_NONE,&desc,state,nullptr,IID_PPV_ARGS(&resource)),
       "buffer");
    return resource;
}

void transition(ID3D12GraphicsCommandList* list, ID3D12Resource* r,
                D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition = {r, 0, from, to};
    list->ResourceBarrier(1, &barrier);
}

void check_submission_fallback() {
    using aurora::gfx::raytracing::helper_terminal;
    using aurora::gfx::raytracing::SubmissionRetry;
    using namespace std::chrono_literals;
    check(!helper_terminal(nullptr), "older ABI 9 helper with no status gets retry probes");
    check(!helper_terminal([]() -> uint32_t { return MP6RT_STATUS_READY; }),
          "a ready helper stays eligible for retry after a zero fence");
    check(helper_terminal([]() -> uint32_t { return MP6RT_STATUS_TERMINAL; }),
          "terminal helper status suppresses future submissions");
    check(!helper_terminal([]() -> uint32_t { return 99; }), "unknown status allows a bounded retry");
    SubmissionRetry failures;
    const SubmissionRetry::Clock::time_point start{};
    check(!failures.failed(start) && !failures.failed(start + 1ms) &&
          !failures.failed(start + 100ms) && !failures.failed(start + 499ms) &&
          !failures.cooling_down(start + 499ms),
          "transient native queue failures retain lighting");
    check(failures.failed(start + 500ms) && failures.cooling_down(start + 999ms) &&
          !failures.cooling_down(start + 1s), "persistent queue failures defer the next probe");
    check(!failures.failed(start + 1s) && failures.cooling_down(start + 1499ms) &&
          !failures.cooling_down(start + 1500ms), "failed probe immediately renews the cooldown");
    failures.reset();
    check(!failures.cooling_down(start + 1499ms) && !failures.failed(start + 3s) &&
          !failures.failed(start + 3100ms) && !failures.failed(start + 3200ms) && !failures.failed(start + 3499ms),
          "success or renderer reset restarts the full recovery window");
    check(failures.failed(start + 3500ms), "a new sustained failure starts a new cooldown");
    SubmissionRetry configureRetry;
    configureRetry.defer(start + 4s);
    check(configureRetry.cooling_down(start + 4s) && !configureRetry.cooling_down(start + 4500ms),
          "a transient target configure failure delays just the next probe");
}

int main(int argc, char** argv) {
    check_submission_fallback();
    HMODULE dll = LoadLibraryExW(L"mp6_rt.dll", nullptr, LOAD_LIBRARY_SEARCH_APPLICATION_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
    check(dll != nullptr, "load DLL");
    auto init = reinterpret_cast<PFN_mp6rt_init>(GetProcAddress(dll, "mp6rt_init"));
    auto configure = reinterpret_cast<PFN_mp6rt_configure>(GetProcAddress(dll, "mp6rt_configure"));
    auto evaluate = reinterpret_cast<PFN_mp6rt_evaluate>(GetProcAddress(dll, "mp6rt_evaluate"));
    auto shutdown = reinterpret_cast<PFN_mp6rt_shutdown>(GetProcAddress(dll, "mp6rt_shutdown"));
    auto evaluateTimed = reinterpret_cast<PFN_mp6rt_evaluate_timed>(GetProcAddress(dll, "mp6rt_evaluate_timed"));
    auto evaluateView = reinterpret_cast<PFN_mp6rt_evaluate_view>(GetProcAddress(dll, "mp6rt_evaluate_view"));
    auto evaluateGated = reinterpret_cast<PFN_mp6rt_evaluate_gated>(GetProcAddress(dll, "mp6rt_evaluate_gated"));
    auto getTiming = reinterpret_cast<PFN_mp6rt_get_timing>(GetProcAddress(dll, "mp6rt_get_timing"));
    auto getStatus = reinterpret_cast<PFN_mp6rt_get_status>(GetProcAddress(dll, "mp6rt_get_status"));
    check(init && configure && evaluate && shutdown && evaluateView && getStatus, "resolve exports");
#ifdef MP6RT_TEST_PLAYER
    constexpr bool verifyTiming = false;
#else
    constexpr bool verifyTiming = true;
#endif
    check(bool(evaluateTimed) == verifyTiming && bool(getTiming) == verifyTiming,
          "only the developer helper exports timestamp functions");
    check(evaluateGated && evaluateGated(nullptr, 0, nullptr, nullptr, nullptr) == 0,
          "gated evaluate rejects a missing job");
    check(configure(nullptr) != 0 && evaluate(nullptr) == 0 && getStatus() == MP6RT_STATUS_TERMINAL,
          "failed submissions without an initialized context report terminal health");
    if (argc == 2 && std::strcmp(argv[1], "--submission-policy-only") == 0) {
        FreeLibrary(dll);
        std::puts("DXR submission retry policy and uninitialized helper status passed");
        return 0;
    }
    ComPtr<ID3D12Debug> debug;
    if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug)))) {
        debug->EnableDebugLayer();
    }
    ComPtr<IDXGIFactory4> factory;
    hr(CreateDXGIFactory1(IID_PPV_ARGS(&factory)), "factory");
    ComPtr<IDXGIAdapter1> adapter;
    ComPtr<ID3D12Device> device;
    for (UINT i = 0; SUCCEEDED(factory->EnumAdapters1(i, adapter.ReleaseAndGetAddressOf())); ++i) {
        DXGI_ADAPTER_DESC1 desc{};
        hr(adapter->GetDesc1(&desc), "adapter desc");
        if (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) {
            continue;
        }
        const mp6rt_init_desc initDesc{MP6RT_ABI, desc.AdapterLuid.LowPart, desc.AdapterLuid.HighPart, log};
        if (!init(&initDesc)) {
            hr(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device)), "receiver device");
            break;
        }
    }
    check(device != nullptr, "find hardware tier 1.1 adapter");
    check(configure(nullptr) != 0 && evaluate(nullptr) == 0 && getStatus() == MP6RT_STATUS_READY,
          "a rejected request leaves the initialized helper healthy");
    ComPtr<ID3D12CommandQueue> queue;
    D3D12_COMMAND_QUEUE_DESC queueDesc{};
    hr(device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&queue)), "queue");
    ComPtr<ID3D12CommandAllocator> allocator;
    hr(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)), "allocator");
    ComPtr<ID3D12GraphicsCommandList> list;
    hr(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list)), "list");
    ComPtr<ID3D12Fence> nativeFence;
    hr(device->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&nativeFence)), "native fence");
    HANDLE externalHandle = nullptr;
    hr(device->CreateSharedHandle(nativeFence.Get(), nullptr, GENERIC_ALL, nullptr, &externalHandle), "share native fence");
    HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    check(event != nullptr, "event");
    auto cpuWait = [&](UINT64 signal) {
        hr(nativeFence->SetEventOnCompletion(signal, event), "CPU event");
        check(WaitForSingleObject(event, 5000) == WAIT_OBJECT_0, "GPU fence not reached");
    };

    constexpr UINT width = 32, height = 32;
    mp6rt_targets targets{width, height};
    check(configure(&targets) == 0 && !targets.lighting, "configure without optional lighting");
    targets.withLighting = 1;
    check(configure(&targets) == 0 && targets.lighting, "configure with optional lighting");
    ComPtr<ID3D12Resource> depth, output, lighting;
    ComPtr<ID3D12Fence> helperFence;
    hr(device->OpenSharedHandle(targets.depth, IID_PPV_ARGS(&depth)), "open depth");
    hr(device->OpenSharedHandle(targets.visibility, IID_PPV_ARGS(&output)), "open output");
    hr(device->OpenSharedHandle(targets.lighting, IID_PPV_ARGS(&lighting)), "open lighting output");
    hr(device->OpenSharedHandle(targets.fence, IID_PPV_ARGS(&helperFence)), "open helper fence");
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT depthLayout{}, outputLayout{}, lightingLayout{};
    UINT64 depthSize = 0, outputSize = 0, lightingSize = 0;
    const auto depthDesc = depth->GetDesc();
    const auto outputDesc = output->GetDesc();
    const auto lightingDesc = lighting->GetDesc();
    device->GetCopyableFootprints(&depthDesc, 0, 1, 0, &depthLayout, nullptr, nullptr, &depthSize);
    device->GetCopyableFootprints(&outputDesc, 0, 1, 0, &outputLayout, nullptr, nullptr, &outputSize);
    device->GetCopyableFootprints(&lightingDesc, 0, 1, 0, &lightingLayout, nullptr, nullptr, &lightingSize);
    ComPtr<ID3D12Resource> upload = buffer(device.Get(), depthSize, D3D12_HEAP_TYPE_UPLOAD,
                                          D3D12_RESOURCE_STATE_GENERIC_READ);
    ComPtr<ID3D12Resource> readback = buffer(device.Get(), outputSize, D3D12_HEAP_TYPE_READBACK,
                                            D3D12_RESOURCE_STATE_COPY_DEST);
    ComPtr<ID3D12Resource> lightingReadback = buffer(device.Get(), lightingSize, D3D12_HEAP_TYPE_READBACK,
                                                    D3D12_RESOURCE_STATE_COPY_DEST);
    void* mapped = nullptr;
    D3D12_TEXTURE_COPY_LOCATION src{}, dst{};
    ID3D12CommandList* lists[] = {list.Get()};
    auto writeDepth = [&](UINT64 inputValue, bool boardDecal) {
        hr(upload->Map(0, nullptr, &mapped), "map depth upload");
        for (UINT y = 0; y < height; ++y) {
            auto* row = reinterpret_cast<float*>(static_cast<char*>(mapped) + y * depthLayout.Footprint.RowPitch);
            for (UINT x = 0; x < width; ++x) {
                row[x] = boardDecal && x >= 8 && x < 12 ? -0.3f : 0.3f;
            }
        }
        upload->Unmap(0, nullptr);
        src = {};
        src.pResource = upload.Get();
        src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        src.PlacedFootprint = depthLayout;
        dst = {};
        dst.pResource = depth.Get();
        dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        transition(list.Get(), depth.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
        list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        transition(list.Get(), depth.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
        hr(list->Close(), "close depth list");
        queue->ExecuteCommandLists(1, lists);
        hr(queue->Signal(nativeFence.Get(), inputValue), "depth written");
    };
    writeDepth(1, false);

    const mp6rt_triangle triangles[] = {
        {{{-1,-1,0}, {-0.1f,-1,0}, {-1,1,0}}},
        {{{-1,1,0}, {-0.1f,-1,0}, {-0.1f,1,0}}},
    };
    const uint32_t ids[] = {7, 7};
    const mp6rt_light lights[] = {{{0,0,1}, 0, 1}, {{0.6f,0,0.8f}, 0, 0.5f}};
    mp6rt_wait_fence wait{externalHandle, 1};
    mp6rt_evaluate_desc desc{};
    desc.waits = &wait;
    desc.waitCount = 1;
    desc.triangles = triangles;
    desc.triangleCount = 2;
    desc.triangleCasterIds = ids;
    desc.focusCasterId = 7;
    desc.lightCount = 2;
    desc.lights = lights;
    desc.inverseProjection[0][0] = desc.inverseProjection[1][1] = desc.inverseProjection[3][3] = 1;
    desc.inverseProjection[2][2] = -4;
    desc.viewportWidth = width;
    desc.viewportHeight = height;
    desc.viewportMinDepth = 0.2f;
    desc.viewportMaxDepth = 0.6f;
    desc.rectX = 1;
    desc.rectY = 2;
    desc.rectWidth = 28;
    desc.rectHeight = 28;
    desc.clearDepth = 1;
    desc.rayBias = 0.001f;
    desc.maxDistance = 20;
    desc.effects = MP6RT_EFFECT_SHADOWS;

    constexpr unsigned sampleX[] = {1, 9, 25, 0};
    using LightingProbes = std::array<std::array<uint16_t, 4>, 4>;
    using VisibilityRow = std::array<std::array<uint8_t, 4>, width>;
    uint32_t cameraKey = 0;
    auto resolve = [&](UINT64 inputValue, UINT64 resultValue, unsigned rBoth, unsigned rFirst, unsigned focus,
                       unsigned bMin = 255, unsigned bMax = 255, bool fullShadow = false,
                       unsigned rightR = 255, unsigned rightFocus = 0,
                       VisibilityRow* visibilityRow = nullptr, mp6rt_timing* stageTiming = nullptr,
                       VisibilityRow* adjacentRow = nullptr) {
        wait.value = inputValue;
        if (!verifyTiming) stageTiming = nullptr;
        uint32_t timingStatus = MP6RT_TIMING_NO_RAYS;
        UINT64 completion = cameraKey ? evaluateView(&desc, cameraKey, stageTiming ? &timingStatus : nullptr) :
                            stageTiming ? evaluateTimed(&desc, &timingStatus) : evaluate(&desc);
        check(completion != 0, "evaluate native helper");
        cpuWait(inputValue);
        hr(allocator->Reset(), "reset receiver allocator");
        hr(list->Reset(allocator.Get(), nullptr), "reset receiver list");
        hr(queue->Wait(helperFence.Get(), completion), "receiver waits on helper");
        src.pResource = output.Get();
        src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        src.SubresourceIndex = 0;
        dst.pResource = readback.Get();
        dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dst.PlacedFootprint = outputLayout;
        transition(list.Get(), output.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
        list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        transition(list.Get(), output.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
        const bool withLighting = desc.effects & MP6RT_EFFECT_LIGHTING;
        if (withLighting) {
            src.pResource = lighting.Get();
            dst.pResource = lightingReadback.Get();
            dst.PlacedFootprint = lightingLayout;
            transition(list.Get(), lighting.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
            list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
            transition(list.Get(), lighting.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
        }
        hr(list->Close(), "close readback list");
        queue->ExecuteCommandLists(1, lists);
        hr(queue->Signal(nativeFence.Get(), resultValue), "visibility read");
        cpuWait(resultValue);
        if (stageTiming) {
            check(timingStatus == MP6RT_TIMING_RECORDED && getTiming(completion, stageTiming) == 1 &&
                  stageTiming->dispatchTicks && stageTiming->ticksPerSecond, "timed native shadow dispatch");
        }
        hr(device->GetDeviceRemovedReason(), "receiver still active");
        LightingProbes probes{};
        if (withLighting) {
            hr(lightingReadback->Map(0, nullptr, &mapped), "map lighting readback");
            const auto* row = reinterpret_cast<const uint16_t*>(
                static_cast<const unsigned char*>(mapped) + 16 * lightingLayout.Footprint.RowPitch);
            for (size_t i = 0; i < probes.size(); ++i) {
                std::copy_n(row + sampleX[i] * 4, probes[i].size(), probes[i].begin());
            }
            lightingReadback->Unmap(0, nullptr);
        }
        hr(readback->Map(0, nullptr, &mapped), "map visibility readback");
        auto sample = [&](unsigned index, unsigned expectedR, unsigned expectedG, bool inView) {
            const unsigned x = sampleX[index];
            const auto* p = static_cast<const unsigned char*>(mapped) + 16 * outputLayout.Footprint.RowPitch + x * 4;
            unsigned lowerB = inView ? bMin : 255;
            unsigned upperB = inView ? bMax : 255;
            check(p[2] >= lowerB && p[2] <= upperB, "visibility AO byte");
            const auto& material = probes[index];
            if ((material[3] & 7u) == 1 && !(desc.effects & MP6RT_EFFECT_SHADOWS) &&
                !(desc.focusCasterId && desc.triangleCasterIds)) {
                check(p[3] < 255 && p[0] >= (material[0] & 255) && p[1] >= (material[1] & 255) &&
                      std::lround(p[3] * (255.0 / 254)) + 1 >= (material[2] & 255),
                      "unoccluded direct RGB contains shaded direct RGB");
            } else if (p[0] != expectedR || p[1] != expectedG || p[3] != 255) {
                std::fprintf(stderr, "(%u,16) => (%u,%u,%u,%u) expected (%u,%u,%u..%u,255)\n",
                             x, p[0], p[1], p[2], p[3], expectedR, expectedG, lowerB, upperB);
                check(false, "legacy visibility mismatch");
            }
        };
        if (visibilityRow) {
            auto copyRow = [&](VisibilityRow& target, size_t y) {
                const auto* row = static_cast<const uint8_t*>(mapped) + y * outputLayout.Footprint.RowPitch;
                for (size_t i = 0; i < width; ++i) std::copy_n(row + 4 * i, 4, target[i].begin());
            };
            copyRow(*visibilityRow, 16);
            if (adjacentRow) copyRow(*adjacentRow, 17);
        } else {
            sample(0, rBoth, focus, true);
            sample(1, rFirst, focus, true);
            sample(2, fullShadow ? rBoth : rightR, fullShadow ? focus : rightFocus, true);
        }
        sample(3, 255, 0, false);
        readback->Unmap(0, nullptr);
        return probes;
    };
    // Both directional lights blocked, only the primary blocked, lit, and outside scissor.
    resolve(1, 2, 0, 73, 255);
    desc.triangleCount = 0;
    desc.triangles = nullptr;
    desc.triangleCasterIds = nullptr;
    resolve(2, 3, 255, 255, 0);
    desc.triangleCount = 2;
    desc.triangles = triangles;
    desc.triangleCasterIds = ids;
    const mp6rt_light point = {{0, 0, -0.5f}, 1, 1};
    desc.lightCount = 1;
    desc.lights = &point;
    // The same blocker is now beyond the point light.
    resolve(3, 4, 255, 255, 0);
    desc.lightCount = 2;
    desc.lights = lights;
    desc.focusCasterId = 0;
    resolve(4, 5, 0, 73, 0);

    // Queue a refit, then grow the BLAS while the old allocation is still in
    // flight. Returning to the original geometry rebuilds once and reuses it
    // on the fourth submission. A fifth pass wraps the timestamp ring.
    mp6rt_triangle movedTriangles[] = {triangles[0], triangles[1]};
    for (auto& triangle : movedTriangles) {
        for (auto& vertex : triangle.position) vertex[0] += 0.125f;
    }
    const mp6rt_triangle offscreen{{{100, 100, 0}, {101, 100, 0}, {100, 101, 0}}};
    std::vector<mp6rt_triangle> moreTriangles(4096, offscreen);
    moreTriangles[0] = triangles[0];
    moreTriangles[1] = triangles[1];
    wait.value = 6;
    std::array<uint64_t, 4> timedFences{};
    const mp6rt_triangle* queuedGeometry[] = {movedTriangles, moreTriangles.data(), triangles, triangles};
    for (size_t i = 0; i < timedFences.size(); ++i) {
        desc.triangles = queuedGeometry[i];
        desc.triangleCount = i == 1 ? static_cast<uint32_t>(moreTriangles.size()) : 2;
        uint32_t timingStatus = MP6RT_TIMING_NO_RAYS;
        const uint64_t completion = timedFences[i] = verifyTiming ? evaluateTimed(&desc, &timingStatus)
                                                                 : evaluate(&desc);
        check(completion != 0, "queue ring slot");
        if (!verifyTiming) continue;
        check(timingStatus == MP6RT_TIMING_RECORDED, "queue timed ring slot");
        mp6rt_timing timing{};
        check(getTiming(completion, &timing) == 0 && timing.ticksPerSecond == 0,
              "timing polls an incomplete fence without waiting");
    }
    std::thread unblock([&] {
        Sleep(30);
        hr(nativeFence->Signal(6), "release queued frames");
    });
    resolve(6, 7, 0, 73, 0);
    unblock.join();
    if (verifyTiming) {
        uint64_t timestampFrequency = 0;
        for (size_t i = 0; i < timedFences.size(); ++i) {
            mp6rt_timing timing{};
            check(getTiming(timedFences[i], &timing) == 1, "read each camera timing after slot reuse");
            check(timing.dispatchTicks > 0 && timing.ticksPerSecond > 0,
                  "native stage durations and queue frequency");
            check((timing.accelerationTicks != 0) == (i + 1 < timedFences.size()),
                  "unchanged scene dispatch skips acceleration building");
            if (timestampFrequency) {
                check(timing.ticksPerSecond == timestampFrequency, "same clock for every native stage");
            }
            timestampFrequency = timing.ticksPerSecond;
        }
        mp6rt_timing legacyTiming{};
        check(getTiming(timedFences.back() + 1, &legacyTiming) == -1, "legacy evaluate skips timestamps");
    }
    auto clearDesc = desc;
    clearDesc.triangleCount = 0;
    if (verifyTiming) {
        uint32_t clearStatus = MP6RT_TIMING_RECORDED;
        check(evaluateTimed(&clearDesc, &clearStatus) != 0 && clearStatus == MP6RT_TIMING_NO_RAYS,
              "clear-only submission skips timestamps");
    } else {
        check(evaluate(&clearDesc) != 0, "clear-only submission");
    }

    // A broad parallel occluder hits each hemisphere sample at the gap
    // divided by its normal component. The receiver plane is at view z = -1.
    mp6rt_triangle plane[] = {
        {{{-10, -10, 0}, {10, -10, 0}, {-10, 10, 0}}},
        {{{-10, 10, 0}, {10, -10, 0}, {10, 10, 0}}},
    };
    auto placePlane = [&](float z) {
        for (auto& triangle : plane) {
            for (auto& vertex : triangle.position) {
                vertex[2] = z;
            }
        }
    };
    desc.triangles = plane;
    desc.lightCount = 0;
    desc.lights = nullptr;
    desc.focusCasterId = 7;
    desc.maxDistance = 0;
    desc.effects = MP6RT_EFFECT_AO;
    desc.aoRadius = 4;
    desc.aoBias = 0.05f;
    placePlane(-0.75f);
    resolve(7, 8, 255, 255, 0, 42, 44);
    placePlane(1.5f);
    resolve(8, 9, 255, 255, 0, 243, 245);
    placePlane(4);
    resolve(9, 10, 255, 255, 0);

    desc.lightCount = 2;
    desc.lights = lights;
    desc.maxDistance = 20;
    desc.effects = MP6RT_EFFECT_SHADOWS | MP6RT_EFFECT_AO;
    placePlane(-0.75f);
    resolve(10, 11, 0, 0, 255, 42, 44, true);
    desc.effects = 0;
    resolve(11, 12, 255, 255, 0);

    // The depth sheet supplies real barycentric receiver material to DXR.
    // Two colored lights contribute, while a third is rejected by the GX mask.
    mp6rt_triangle lightingScene[] = {
        triangles[0], triangles[1],
        {{{-1, -1, -1}, {1, -1, -1}, {-1, 1, -1}}},
        {{{-1, 1, -1}, {1, -1, -1}, {1, 1, -1}}},
    };
    mp6rt_receiver receivers[4]{};
    for (size_t i = 2; i < 4; ++i) {
        receivers[i].lightMask = 3;
        receivers[i].ambient[0] = 64.f / 255;
        receivers[i].ambient[1] = 32.f / 255;
        receivers[i].ambient[2] = 12.f / 255;
        for (auto& corner : receivers[i].normal) {
            corner[2] = 1;
        }
    }
    const uint32_t lightingIds[] = {7, 7, 0, 0};
    mp6rt_light rgbLights[] = {
        {{0, 0, 1}, 0, 1, {0.8f, 0, 0}, 0},
        {{0.6f, 0, 0.8f}, 0, 1, {0, 0, 0.5f}, 1},
        {{0, 0, 1}, 0, 1, {0, 1, 0}, 2},
    };
    desc.triangles = lightingScene;
    desc.triangleCount = 4;
    desc.triangleReceivers = receivers;
    desc.triangleCasterIds = lightingIds;
    desc.lightCount = 3;
    desc.lights = rgbLights;
    desc.effects = MP6RT_EFFECT_LIGHTING;
    auto probes = resolve(12, 13, 255, 255, 255);
    auto expectLight = [&](size_t index, unsigned r, unsigned g, unsigned b) {
        const auto& sample = probes[index];
        if (sample[0] != (64 << 8 | r) || sample[1] != (32 << 8 | g) ||
            sample[2] != (12 << 8 | b) || sample[3] != 1) {
            std::fprintf(stderr, "Lighting at x=%u: packed=(%u,%u,%u,%u), expected direct=(%u,%u,%u)\n",
                         sampleX[index], sample[0], sample[1], sample[2], sample[3], r, g, b);
            check(false, "packed direct/ambient mismatch");
        }
    };
    expectLight(0, 0, 0, 0);
    expectLight(1, 0, 0, 102);
    expectLight(2, 191, 0, 102);
    check(probes[3][3] == 0, "unlit scissor pixel has invalid material");

    // Vary authored normals from +X on the left to +Z on the right.
    // Removing the blockers isolates the barycentric Lambert factor.
    desc.triangles = lightingScene + 2;
    desc.triangleCount = 2;
    desc.triangleReceivers = receivers + 2;
    desc.triangleCasterIds = nullptr;
    desc.lightCount = 1;
    for (size_t i = 2; i < 4; ++i) {
        for (size_t corner = 0; corner < 3; ++corner) {
            if (lightingScene[i].position[corner][0] < 0) {
                receivers[i].normal[corner][0] = 1;
                receivers[i].normal[corner][2] = 0;
            }
        }
    }
    probes = resolve(13, 14, 255, 255, 0);
    for (size_t i = 0; i < 3; ++i) {
        const float u = (sampleX[i] + 0.5f) / width;
        const unsigned red = std::min(191u, static_cast<unsigned>(std::lround(204 * u / std::hypot(1 - u, u))));
        expectLight(i, red, 0, 0);
    }

    // The spot cosine and distance attenuation both affect the direct term.
    mp6rt_light spot{
        .positionOrDirection = {0, 0, 0.5f}, .isPoint = 1, .intensity = 1,
        .color = {0, 0.8f, 0}, .slot = 0, .spotDirection = {0, 0, -1},
        .cosAtten = {0, 1, 0}, .hasAttenuation = 1, .distAtten = {2, 0, 0},
    };
    desc.lights = &spot;
    for (size_t i = 2; i < 4; ++i) {
        receivers[i].attenuation = 1;
        for (auto& corner : receivers[i].normal) {
            corner[0] = 0;
            corner[2] = 1;
        }
    }
    probes = resolve(14, 15, 255, 255, 0);
    for (size_t i = 0; i < 3; ++i) {
        const float x = (sampleX[i] + 0.5f) * (2.0f / width) - 1.0f;
        const float y = 1.0f - 16.5f * (2.0f / height);
        const float cosineSquared = 2.25f / (2.25f + x * x + y * y);
        expectLight(i, 0, static_cast<unsigned>(std::lround(102 * cosineSquared)), 0);
    }

    // A depth mismatch keeps the main raster color, even if the nearest
    // plane is otherwise eligible for relighting.
    for (size_t i = 2; i < 4; ++i) {
        for (auto& corner : lightingScene[i].position) {
            corner[2] = -1.6f;
        }
    }
    probes = resolve(15, 16, 255, 255, 0);
    for (const auto& probe : probes) {
        check(probe[3] == 0, "depth mismatch has invalid material");
    }

    // An unaligned two-texel atlas slice covers the left half of the front
    // panel, and leaves the right half transparent. Input ordering places
    // masked primitives first to exercise the native index remap.
    uint8_t alphaAtlas[] = {17, 255, 0};
    mp6rt_opacity_mask opacity{
        .texelOffset = 1, .width = 2, .height = 1,
        .compare0 = 6, .reference0 = 128, .compare1 = 7,
    };
    const mp6rt_masked_triangle mappedLeft{ {{0, 0}, {1, 0}, {0, 1}}, 0 };
    const mp6rt_masked_triangle mappedRight{ {{0, 1}, {1, 0}, {1, 1}}, 0 };
    const mp6rt_masked_triangle opaque{ {}, MP6RT_OPAQUE_MASK };
    mp6rt_masked_triangle cutoutMapping[] = {mappedLeft, mappedRight, opaque, opaque};
    auto panel = [](float z, float range) -> std::array<mp6rt_triangle, 2> {
        return {{
            {{{-range, -range, z}, {range, -range, z}, {-range, range, z}}},
            {{{-range, range, z}, {range, -range, z}, {range, range, z}}},
        }};
    };
    auto front = panel(0, 1);
    auto rear = panel(1, 1);
    std::array<mp6rt_triangle, 4> cutouts{front[0], front[1], rear[0], rear[1]};
    const uint32_t cutoutIds[] = {7, 7, 9, 9};
    desc.triangles = cutouts.data();
    desc.triangleCount = 2;
    desc.triangleReceivers = nullptr;
    desc.triangleCasterIds = cutoutIds;
    desc.triangleMasks = cutoutMapping;
    desc.opacityMasks = &opacity;
    desc.opacityMaskCount = 1;
    desc.opacityTexels = alphaAtlas;
    desc.opacityTexelCount = sizeof(alphaAtlas);
    desc.lights = rgbLights;
    desc.focusCasterId = 7;
    desc.effects = MP6RT_EFFECT_SHADOWS;
    UINT64 value = 16;
    auto readVisibility = [&](mp6rt_timing* timing = nullptr, LightingProbes* packed = nullptr,
                              VisibilityRow* adjacentRow = nullptr) {
        VisibilityRow row{};
        const auto previous = value++;
        const auto probes = resolve(previous, value, 255, 255, 0, 255, 255, false, 255, 0,
                                    &row, timing, adjacentRow);
        if (packed) *packed = probes;
        return row;
    };
    auto maskFrame = [&](unsigned leftR, unsigned leftG, unsigned rightR, unsigned rightG,
                         unsigned bMin = 255, unsigned bMax = 255, mp6rt_timing* timing = nullptr) {
        const auto previous = value++;
        return resolve(previous, value, leftR, leftR, leftG, bMin, bMax, false, rightR, rightG, nullptr, timing);
    };
    // Parallel sheets give a known cosine integral. A large red panel at
    // z=0 faces the receiver at -1 and a white light toward -Z. Only the
    // panel sees the light. The primary sheet accepts material rays but
    // does not itself block this test emitter. A wall at -2 can shadow the
    // secondary surface without intersecting the outgoing hemisphere.
    {
        const auto saved = desc;
        const auto base = panel(-1, 2), reflector = panel(0, 40), wall = panel(-2, 40);
        mp6rt_triangle geometry[] = {reflector[0], reflector[1], base[0], base[1], wall[0], wall[1]};
        mp6rt_receiver surface[6]{};
        for (int i = 0; i < 2; ++i) {
            surface[i].diffuse = 0x010000ff; // Slot 0 and linear red.
            for (auto& n : surface[i].normal) n[2] = -1;
            surface[i + 2].lightMask = 1;
            for (auto& n : surface[i + 2].normal) n[2] = 1;
        }
        uint8_t roles[] = {MP6RT_GEOMETRY_CULLED_WORLD_CASTER, MP6RT_GEOMETRY_CULLED_WORLD_CASTER,
                           MP6RT_GEOMETRY_AO_ONLY, MP6RT_GEOMETRY_AO_ONLY, 0, 0};
        mp6rt_light emitter{{0, 0, -1}, 0, 1, {1, 1, 1}, 0};
        desc.triangles = geometry;
        desc.triangleCount = 4;
        desc.triangleGroups = roles;
        desc.triangleReceivers = surface;
        desc.triangleCasterIds = nullptr;
        desc.focusCasterId = 0;
        desc.triangleMasks = nullptr;
        desc.opacityMasks = nullptr;
        desc.opacityTexels = nullptr;
        desc.opacityMaskCount = desc.opacityTexelCount = 0;
        desc.lightCount = 1;
        desc.lights = &emitter;
        desc.effects = MP6RT_EFFECT_LIGHTING;
        LightingProbes original{};
        const auto visibility = readVisibility(nullptr, &original);
        for (unsigned i = 0; i < 3; ++i)
            check(original[i] == LightingProbes::value_type{0, 0, 0, 1}, "no direct or ambient illumination");
        desc.effects = MP6RT_EFFECT_GI;
        check(evaluate(&desc) == 0, "GI requires the relighting pass");
        desc.effects |= MP6RT_EFFECT_LIGHTING;
        desc.triangleReceivers = nullptr;
        check(evaluate(&desc) == 0, "GI requires material data");
        desc.triangleReceivers = surface;
        desc.lightCount = 0;
        check(evaluate(&desc) == 0, "GI requires a light");
        desc.lightCount = 1;
        auto bounce = [&](const char* label, int r, int g, int b) {
            LightingProbes result{};
            check(readVisibility(nullptr, &result) == visibility, "GI preserves direct light and visibility");
            check(result[3] == original[3], "GI stays inside the camera scissor");
            for (unsigned i = 0; i < 3; ++i) {
                const auto& sample = result[i];
                unsigned bits = sample[3];
                check(sample[0] == 0 && sample[1] == 0 && sample[2] == 0 && (bits & 0x8007) == 0x8001,
                      "indirect light never changes direct or ambient terms or the receiver role");
                int rgb[] = {int((bits >> 3) & 15), int((bits >> 7) & 15), int((bits >> 11) & 15)};
                auto matches = [](int value, int target) { return target ? std::abs(value - target) <= 1 : value == 0; };
                if (!matches(rgb[0], r) || !matches(rgb[1], g) || !matches(rgb[2], b)) {
                    std::fprintf(stderr, "Bounce at x=%u: (%d,%d,%d) expected (%d,%d,%d)\n",
                                 sampleX[i], rgb[0], rgb[1], rgb[2], r, g, b);
                    check(false, label);
                }
            }
            return result;
        };
        const auto red = bounce("off-camera red reflector", 15, 0, 0);
        // The panel is entirely outside the display. A dielectric sees
        // both its diffuse red and the independent glossy reflection.
        {
            const auto diffuseScene = desc;
            constexpr uint32_t pbr = MP6RT_MATERIAL_PBR;
            surface[2].pbr = surface[3].pbr = pbr | 64u;
            LightingProbes result{};
            const auto glossy = readVisibility(nullptr, &result);
            check(result[3] == original[3] && glossy[0] == visibility[0], "PBR stays inside the camera");
            for (unsigned i = 0; i < 3; ++i) {
                const auto& reflect = glossy[sampleX[i]];
                check((result[i][3] & 0x8007u) == 6u && (result[i][3] >> 3) >= 14u &&
                      (result[i][3] >> 3) <= 15u, "offscreen red panel returns red diffuse light");
                check(reflect[0] >= 45 && reflect[0] <= 60 && reflect[1] == 0 && reflect[3] == 0 &&
                      reflect[2] == 255, "dielectric red reflection, independent AO channel");
            }
            desc.triangleCount = 6;
            const auto occluded = readVisibility(nullptr, &result);
            check(result[1][3] == 6 && occluded[9] == VisibilityRow::value_type{0, 0, 255, 0},
                  "blocking the emitter at the secondary hit removes both lobes");
            desc.triangleCount = 4;
            surface[0].pbr = surface[1].pbr = pbr | MP6RT_MATERIAL_METAL | 255u;
            const auto reflectedMetal = readVisibility(nullptr, &result);
            check(((result[1][3] >> 3) & 15u) < 12 && reflectedMetal[9][0] < glossy[9][0],
                  "secondary hits evaluate the metal's own BRDF");
            surface[0].pbr = surface[1].pbr = 0;

            // Normal incidence, white illumination, no geometry in front.
            // Fully rough GGX has pi*D*V = 1/4. Dielectrics contribute
            // 4% of this as a white highlight and the rest of the energy
            // stays in the diffuse term. A conductor tints the whole lobe.
            desc.triangles = geometry + 2;
            desc.triangleGroups = roles + 2;
            desc.triangleReceivers = surface + 2;
            desc.triangleCount = 2;
            emitter.positionOrDirection[2] = 1;
            surface[2].pbr = surface[3].pbr = pbr | 255u;
            const auto rough = readVisibility(nullptr, &result);
            auto decode = [](unsigned word) {
                const double d = (word & 255u) / 255.0;
                return d * d / (1 - d * d);
            };
            check(result[1][3] == 6 && std::abs(decode(result[1][0]) - 0.96) < 0.015 &&
                  rough[9][0] >= 25 && rough[9][0] <= 26 && rough[9][0] == rough[9][3],
                  "dielectric at normal incidence conserves the diffuse fraction");
            // The same facing patch in full key, backlight and under a brim.
            // Only actors should receive camera fill. Light masks, specular,
            // baked artwork, and a saturated front light remain independent.
            {
                const auto open = desc;
                const uint32_t actor = MP6RT_RECEIVER_CHARACTER_FILL;
                surface[2].attenuation = surface[3].attenuation = actor;
                const auto facing = readVisibility(nullptr, &result);
                check(facing == rough && std::abs(decode(result[1][0]) - 0.96) < 0.015,
                      "character fill preserves a lit face and its original highlight");
                emitter.positionOrDirection[2] = -1;
                const auto backlit = readVisibility(nullptr, &result);
                const double front = decode(result[1][0]);
                check(front > 0.45 && front < 0.51 && result[1][3] == 6 &&
                      backlit[9] == VisibilityRow::value_type{0, 0, 255, 0},
                      "backlit face receives soft diffuse camera fill without a new highlight");
                emitter.color[1] = 0.5f;
                emitter.color[2] = 0;
                readVisibility(nullptr, &result);
                check(std::abs(decode(result[1][1]) - 0.25 * front) < 0.01 && result[1][2] == 0,
                      "fill preserves colored stage lighting");
                emitter.color[1] = emitter.color[2] = 1;
                for (int i = 2; i < 4; ++i)
                    for (auto& n : surface[i].normal) { n[0] = 1; n[2] = 0; }
                readVisibility(nullptr, &result);
                check(decode(result[1][0]) < 0.06, "face contours stay darker than the front");
                for (int i = 2; i < 4; ++i)
                    for (auto& n : surface[i].normal) { n[0] = 0; n[2] = 1; }
                surface[2].pbr = surface[3].pbr = pbr | MP6RT_MATERIAL_METAL | 255u;
                readVisibility(nullptr, &result);
                check(result[1][0] == 0 && result[1][3] == 7, "no diffuse fill on metal");
                surface[2].pbr = surface[3].pbr = pbr | 255u;
                desc = diffuseScene;
                emitter.positionOrDirection[2] = 1;
                desc.effects |= MP6RT_EFFECT_SOFT_SHADOWS;
                readVisibility(nullptr, &result);
                check(std::abs(decode(result[1][0]) - front) < 0.01,
                      "a fully occluded key still leaves the face readable");
                desc.effects = MP6RT_EFFECT_LIGHTING;
                readVisibility(nullptr, &result);
                check(result[1][0] >= 173 && result[1][0] <= 180 && result[1][3] == 1,
                      "ordinary direct lighting has the same linear fill");
                surface[2].attenuation = surface[3].attenuation = actor | MP6RT_RECEIVER_SHADOW_ONLY;
                const auto painted = readVisibility(nullptr, &result);
                check(painted[9][0] >= 155 && painted[9][0] <= 161 && result[1][3] == 2,
                      "baked eye paint retains a partial shadow");
                surface[2].attenuation = surface[3].attenuation = 0;
                desc = open;
                std::puts("DXR actor fill passed: backlight, brim, contours, color, metal, GX, eye paint");
            }
            surface[2].pbr = surface[3].pbr = pbr | 64u;
            const auto polished = readVisibility(nullptr, &result);
            check(polished[9][0] == 255 && polished[9][1] == 255 && polished[9][3] == 255,
                  "smooth finish concentrates light into the reflection");
            emitter.positionOrDirection[0] = 1;
            const auto offAxis = readVisibility(nullptr, &result);
            check(offAxis[9][0] < rough[9][0], "the smooth highlight follows the incident direction");
            emitter.positionOrDirection[0] = 0;
            surface[2].pbr = surface[3].pbr = pbr | MP6RT_MATERIAL_METAL | 255u;
            const auto metal = readVisibility(nullptr, &result);
            check(result[1][3] == 7 && std::abs(decode(result[1][0]) - 0.25) < 0.005 &&
                  metal[9] == VisibilityRow::value_type{0, 0, 255, 0}, "a metal reflects through base color");
            surface[2].attenuation = surface[3].attenuation = 1u << MP6RT_RECEIVER_CONVEX_OWNER_SHIFT;
            readVisibility(nullptr, &result);
            check(result[1][3] == 0x8007u, "smooth convex MSAA coverage is separate from the material role");
            surface[2].attenuation = surface[3].attenuation = 0;
            emitter.positionOrDirection[2] = -1;
            desc = diffuseScene;
            desc.effects = MP6RT_EFFECT_LIGHTING;
            check(readVisibility(nullptr, &result) == visibility && result == original,
                  "disabling GI keeps ordinary lighting even if the geometry holds material flags");
            desc = diffuseScene;
            surface[2].pbr = surface[3].pbr = 0;
            std::puts("DXR PBR passed: GGX, material response, offscreen reflections, shadowing and MSAA roles");
        }
        check(bounce("repeat", 15, 0, 0) == red, "GI is repeatable without frame history");
        surface[2].attenuation = surface[3].attenuation = MP6RT_RECEIVER_COLOR_SCALE_2;
        for (unsigned gi = 0; gi <= 1; ++gi) {
            desc.effects = MP6RT_EFFECT_LIGHTING | (gi ? MP6RT_EFFECT_GI : 0);
            LightingProbes scaled{};
            check(readVisibility(nullptr, &scaled) == visibility, "GX color scale preserves visibility");
            auto expected = gi ? red : original;
            for (unsigned i = 0; i < 3; ++i) expected[i][3] |= 4;
            check(scaled == expected, "GX color scale preserves light and diffuse bounce data");
        }
        surface[2].attenuation = surface[3].attenuation = 0;
        surface[0].diffuse = surface[1].diffuse = 0x01004000;
        bounce("material change on the same geometry", 0, 8, 0);
        surface[0].diffuse = surface[1].diffuse = 0x01ffffff;
        // The same geometry and RGB multiplier now sample a two-color
        // texture. Its average (purple) is correct only on the seam.
        mp6rt_diffuse_block colors[MP6RT_DIFFUSE_TILE_BLOCKS + 1]{};
        for (int i = 0; i < 256; ++i)
            colors[1 + i / 4].word[i & 3] = (i & 15) < 8 ? 0x0000ffu : 0xff0000u;
        desc.diffuseBlocks = colors;
        desc.diffuseBlockCount = MP6RT_DIFFUSE_TILE_BLOCKS + 1;
        auto samplePatch = [&](int u, uint32_t wrap) {
            auto* record = colors[MP6RT_DIFFUSE_TILE_BLOCKS].word;
            record[0] = record[1] = record[2] = uint16_t(u) | (512u << 16);
            record[3] = MP6RT_DIFFUSE_TILE_BLOCKS | wrap;
            surface[0].diffuseMap = surface[1].diffuseMap = desc.diffuseBlockCount;
        };
        samplePatch(256, 0);
        bounce("red side of the reflector", 15, 0, 0);
        samplePatch(768, 0);
        bounce("blue side of the same reflector", 0, 0, 15);
        samplePatch(512, 0);
        bounce("bilinear seam in linear light", 11, 0, 11);
        samplePatch(-256, 0);
        bounce("negative coordinate clamps", 15, 0, 0);
        samplePatch(-256, MP6RT_DIFFUSE_REPEAT_S);
        bounce("negative coordinate wraps", 0, 0, 15);
        --desc.diffuseBlockCount;
        bounce("invalid mapping cannot read past the atlas", 0, 0, 0);
        surface[0].diffuseMap = surface[1].diffuseMap = 0;
        desc.diffuseBlocks = nullptr;
        desc.diffuseBlockCount = 0;
        emitter.color[0] = emitter.color[1] = 0;
        bounce("blue light on white", 0, 0, 15);
        desc.triangleCount = 6;
        bounce("shadow on secondary hit", 0, 0, 0);
        const auto halfway = panel(-0.5f, 40);
        geometry[4] = halfway[0];
        geometry[5] = halfway[1];
        roles[4] = roles[5] = MP6RT_GEOMETRY_CULLED_AO_CASTER;
        bounce("nearest absorbing surface hides a brighter surface behind it", 0, 0, 0);
        const uint32_t convex = 7u << MP6RT_RECEIVER_CONVEX_OWNER_SHIFT;
        surface[2].attenuation = surface[3].attenuation = convex;
        surface[4].attenuation = surface[5].attenuation = convex;
        bounce("ignore facets belonging to the same convex receiver", 0, 0, 15);
        surface[2].attenuation = surface[3].attenuation = 0;
        desc.triangleCount = 4;
        const auto directional = emitter;
        emitter.isPoint = emitter.hasAttenuation = 1;
        emitter.positionOrDirection[2] = -16;
        emitter.distAtten[0] = 4;
        emitter.spotDirection[2] = 1;
        emitter.cosAtten[1] = 1;
        bounce("spot cone and distance attenuation on the secondary hit", 0, 0, 7);
        emitter.spotDirection[2] = -1;
        bounce("outside the spotlight cone", 0, 0, 0);
        emitter.hasAttenuation = 0;
        bounce("unattenuated point light", 0, 0, 15);
        emitter = directional;
        emitter.slot = 1;
        surface[2].lightMask = surface[3].lightMask = 2;
        bounce("secondary light mask excludes emitter", 0, 0, 0);
        emitter.slot = 0;
        surface[2].lightMask = surface[3].lightMask = 1;
        for (int i = 0; i < 2; ++i)
            for (auto& n : surface[i].normal) n[2] = 1;
        bounce("back face cannot return light", 0, 0, 0);
        for (int i = 0; i < 2; ++i)
            for (auto& n : surface[i].normal) n[2] = -1;

        mp6rt_masked_triangle masks[] = {mappedLeft, mappedRight, opaque, opaque};
        uint8_t texels[] = {0, 0, 0};
        desc.triangleMasks = masks;
        desc.opacityMasks = &opacity;
        desc.opacityMaskCount = 1;
        desc.opacityTexels = texels;
        desc.opacityTexelCount = sizeof(texels);
        bounce("cutout transmits all diffuse rays", 0, 0, 0);
        texels[1] = texels[2] = 255;
        bounce("opaque cutout restores reflector", 0, 0, 15);
        roles[0] = roles[1] = MP6RT_GEOMETRY_AUTHORED_CASTER;
        bounce("projector-only artwork never reflects", 0, 0, 0);
        roles[0] = roles[1] = MP6RT_GEOMETRY_CULLED_WORLD_CASTER;

        desc.sharedScene = 1;
        desc.cameraBit = 1;
        for (int i = 0; i < 3; ++i) desc.sceneFromView[i][i] = 1;
        masks[0].authoredOpacity = masks[1].authoredOpacity = 1u << MP6RT_CAMERA_OWNER_SHIFT;
        bounce("camera that owns the reflector", 0, 0, 15);
        desc.followPrevious = 1;
        desc.cameraBit = 2;
        bounce("following camera cannot see another camera's reflector", 0, 0, 0);
        desc.followPrevious = 0;
        desc.effects = MP6RT_EFFECT_LIGHTING;
        readVisibility();
        desc.followPrevious = 1;
        desc.effects |= MP6RT_EFFECT_GI;
        check(evaluate(&desc) == 0, "a follower cannot read GI materials omitted by the lead camera");
        desc.followPrevious = desc.sharedScene = desc.cameraBit = 0;
        masks[0].authoredOpacity = masks[1].authoredOpacity = 0;
        surface[2].attenuation = surface[3].attenuation = MP6RT_RECEIVER_SHADOW_ONLY;
        LightingProbes baked{};
        readVisibility(nullptr, &baked);
        check(baked[0][3] == 2 && baked[1][3] == 2 && baked[2][3] == 2, "baked color excludes GI");
        desc = saved;
        std::puts("DXR diffuse bounce passed: albedo, lighting, occlusion, cutouts, roles and camera ownership");
    }

    maskFrame(0, 255, 255, 0);
    desc.triangleCount = 4;
    maskFrame(0, 255, 0, 0); // Closest focus is the leaf only where its mask passed.
    desc.focusCasterId = 9;
    mp6rt_timing maskTiming{};
    maskFrame(0, 0, 0, 255, 255, 255, &maskTiming); // The hole reaches the opaque panel behind it.
    check(!verifyTiming || maskTiming.accelerationTicks == 0, "caster metadata changes preserve the hierarchy");
    std::swap(alphaAtlas[1], alphaAtlas[2]);
    maskFrame(0, 255, 0, 0, 255, 255, &maskTiming);
    check(!verifyTiming || maskTiming.accelerationTicks == 0, "updated opacity texels preserve the hierarchy");
    std::swap(alphaAtlas[1], alphaAtlas[2]);
    std::swap(cutoutMapping[0], cutoutMapping[2]);
    std::swap(cutoutMapping[1], cutoutMapping[3]);
    maskFrame(0, 0, 0, 0, 255, 255, &maskTiming); // The front panel is now opaque.
    check(!verifyTiming || maskTiming.accelerationTicks != 0, "changing the masked partition rebuilds the hierarchy");
    std::swap(cutoutMapping[0], cutoutMapping[2]);
    std::swap(cutoutMapping[1], cutoutMapping[3]);
    desc.focusCasterId = 0;
    maskFrame(0, 0, 0, 0); // Early-out rays also continue through holes.

    // Keep a large region still while a changing primitive shares the frame.
    // The front masked panel sits in stable geometry and the rear opaque panel
    // sits in changing geometry. An offscreen dynamic mask exercises the UV base.
    constexpr size_t staticFront = 1024;
    std::vector<mp6rt_triangle> splitScene(2048, offscreen);
    splitScene[1] = rear[0];
    splitScene[2] = rear[1];
    splitScene[staticFront] = front[0];
    splitScene[staticFront + 1] = front[1];
    std::vector<uint32_t> splitIds(splitScene.size(), 0);
    splitIds[1] = splitIds[2] = 9;
    splitIds[staticFront] = splitIds[staticFront + 1] = 7;
    std::vector<mp6rt_masked_triangle> splitMasks(splitScene.size(), opaque);
    splitMasks[3] = mappedLeft;
    splitMasks[staticFront] = mappedLeft;
    splitMasks[staticFront + 1] = mappedRight;
    desc.triangles = splitScene.data();
    desc.triangleCount = static_cast<uint32_t>(splitScene.size());
    desc.triangleCasterIds = splitIds.data();
    desc.triangleMasks = splitMasks.data();
    desc.focusCasterId = 7;
    for (int step = 0; step != 7; ++step) {
        splitScene[0].position[0][1] += 0.125f;
        maskFrame(0, 255, 0, 0);
    }
    for (size_t i = staticFront; i < staticFront + 2; ++i) {
        for (auto& uv : splitMasks[i].uv) uv[0] = 0.75f;
    }
    desc.focusCasterId = 9;
    maskFrame(0, 255, 0, 255); // A fresh opacity map changes hits without a new BLAS.
    for (size_t i = staticFront; i < staticFront + 2; ++i) {
        for (auto& vertex : splitScene[i].position) vertex[0] += 100;
        for (auto& uv : splitMasks[i].uv) uv[0] = 0.25f;
    }
    maskFrame(0, 255, 0, 255); // A moved stable block must disappear from the cached BLAS.
    splitMasks[3] = opaque;
    maskFrame(0, 255, 0, 255); // Changed opacity class forces a new geometry layout.
    desc.triangles = cutouts.data();
    desc.triangleCount = 4;
    desc.triangleCasterIds = cutoutIds;
    desc.triangleMasks = cutoutMapping;
    desc.focusCasterId = 0;

    auto constantUv = [&](float u) {
        for (size_t i = 0; i < 2; ++i) {
            for (auto& corner : cutoutMapping[i].uv) {
                corner[0] = u;
            }
        }
    };
    desc.triangleCount = 2;
    constantUv(1.25f);
    opacity.wrapS = 1;
    maskFrame(0, 0, 0, 0);
    opacity.wrapS = 2;
    maskFrame(255, 0, 255, 0);
    constantUv(-0.25f);
    maskFrame(0, 0, 0, 0, 255, 255, &maskTiming);
    check(!verifyTiming || maskTiming.accelerationTicks == 0, "updated triangle UVs preserve the hierarchy");
    opacity.wrapS = 0;
    opacity.compare1 = 1;
    opacity.reference1 = 200;
    constantUv(0.25f);
    maskFrame(255, 0, 255, 0); // The upper alpha comparison rejects fully opaque samples.
    constantUv(0.5f);
    opacity.filter = 1;
    maskFrame(0, 0, 0, 0); // Bilinear alpha rounds to 128 and passes both comparisons.
    opacity.operation = 2;
    maskFrame(255, 0, 255, 0); // The same two predicates fail XOR.
    opacity.compare1 = 7;
    opacity.operation = 0;
    opacity.filter = 0;

    // Ambient rays distance-weight the nearest qualified hit. In this
    // fixture all eight rays encounter the same uniform section of the mask.
    front = panel(-0.75f, 10);
    rear = panel(1.5f, 10);
    cutouts = {front[0], front[1], rear[0], rear[1]};
    desc.effects = MP6RT_EFFECT_AO;
    desc.lightCount = 0;
    constantUv(0.25f);
    maskFrame(255, 0, 255, 0, 42, 44);
    constantUv(0.75f);
    maskFrame(255, 0, 255, 0);
    desc.triangleCount = 4;
    maskFrame(255, 0, 255, 0, 243, 245);

    // The camera ray opens the same cutout. When the raster depth agrees
    // with a surface behind it, recover that surface's authored ambient.
    front = panel(-1, 1);
    rear = panel(-1.2f, 1);
    cutouts = {front[0], front[1], rear[0], rear[1]};
    cutoutMapping[0] = mappedLeft;
    cutoutMapping[1] = mappedRight;
    mp6rt_receiver leafReceivers[] = {receivers[2], receivers[3], receivers[2], receivers[3]};
    leafReceivers[2].ambient[0] = leafReceivers[3].ambient[0] = 13.f / 255;
    desc.triangleReceivers = leafReceivers;
    desc.triangleCount = 2;
    desc.lightCount = 1;
    desc.effects = MP6RT_EFFECT_LIGHTING;
    probes = maskFrame(255, 0, 255, 0);
    expectLight(0, 191, 0, 0);
    check(probes[2][3] == 0, "masked receiver hole has zero coverage");
    desc.triangleCount = 4;
    probes = maskFrame(255, 0, 255, 0);
    expectLight(0, 191, 0, 0);
    check(probes[2][0] == (13 << 8 | 204) && probes[2][3] == 1,
          "receiver and relighting ray both continue through the alpha hole");

    // A smooth convex object can have several materials. Ignore a
    // masked facet only for its own receiver, including after reordering.
    constexpr uint32_t rock = 3u << MP6RT_RECEIVER_CONVEX_OWNER_SHIFT;
    constexpr uint32_t otherRock = 4u << MP6RT_RECEIVER_CONVEX_OWNER_SHIFT;
    front = panel(0, 1);
    rear = panel(-1, 1);
    cutouts = {front[0], front[1], rear[0], rear[1]};
    leafReceivers[2].attenuation = leafReceivers[3].attenuation = rock | MP6RT_RECEIVER_SHADOW_ONLY;
    leafReceivers[0].attenuation = leafReceivers[1].attenuation = rock;
    maskFrame(255, 0, 255, 0);
    leafReceivers[0].attenuation = leafReceivers[1].attenuation = otherRock;
    maskFrame(0, 0, 255, 0);

    // Two bright lights fill red and green in the unoccluded GX result.
    // Blocking one must still reduce its portion, while blue keeps its
    // unsaturated response and blocking both leaves the authored ambient.
    const mp6rt_light saturatedLights[] = {
        {{0, 0, 1}, 0, 1, {1, 0.8f, 0.1f}, 0},
        {{0.6f, 0, 0.8f}, 0, 1, {1, 0.6f, 0.9f}, 1},
    };
    for (size_t i = 2; i < 4; ++i) {
        for (auto& corner : lightingScene[i].position) corner[2] = -1;
    }
    desc.triangles = lightingScene;
    desc.triangleReceivers = receivers;
    desc.triangleCasterIds = nullptr;
    desc.triangleMasks = nullptr;
    desc.opacityMasks = nullptr;
    desc.opacityMaskCount = 0;
    desc.opacityTexels = nullptr;
    desc.opacityTexelCount = 0;
    desc.lights = saturatedLights;
    desc.lightCount = 2;
    const auto saturatedSharp = readVisibility(nullptr, &probes);
    expectLight(0, 0, 0, 0);
    expectLight(1, 85, 84, 184);
    expectLight(2, 191, 223, 209);
    for (size_t i = 0; i < 3; ++i) {
        check(saturatedSharp[sampleX[i]] == VisibilityRow::value_type{191, 223, 255, 208},
              "sharp guide keeps the same capped colored direct light in lit and blocked regions");
    }

    // A local fill keeps its own contribution even behind both blockers.
    // The other light still casts on the same receiver.
    const auto withFill = [&] {
        const auto previous = receivers[2].attenuation;
        receivers[2].attenuation = receivers[3].attenuation = previous | (2u << MP6RT_RECEIVER_FILL_SHIFT);
        readVisibility(nullptr, &probes);
        expectLight(0, 85, 84, 184);
        expectLight(1, 85, 84, 184);
        expectLight(2, 191, 223, 209);
        receivers[2].attenuation = receivers[3].attenuation = previous;
    };
    withFill();

    // Keep these three samples outside the two emitters' penumbrae. Each
    // Soft probe fully blocks two, one, or zero lights, respectively.
    for (size_t i = 0; i < 2; ++i) {
        for (auto& vertex : lightingScene[i].position) vertex[2] = -0.2f;
    }
    desc.effects = MP6RT_EFFECT_AO;
    const auto saturatedAo = readVisibility();
    check(saturatedAo[sampleX[0]][2] < 255, "saturated-light fixture also produces world AO");
    desc.effects |= MP6RT_EFFECT_LIGHTING | MP6RT_EFFECT_SOFT_SHADOWS;
    withFill();
    const auto saturatedSoft = readVisibility(nullptr, &probes);
    expectLight(0, 0, 0, 0);
    expectLight(1, 85, 84, 184);
    expectLight(2, 191, 223, 209);
    const std::array<int, 3> expectedLoss[] = {{191, 223, 209}, {106, 139, 25}, {0, 0, 0}};
    for (size_t i = 0; i < 3; ++i) {
        const auto& guide = saturatedSoft[sampleX[i]];
        check(guide[0] == 191 && guide[1] == 223 && guide[3] == 208,
              "soft relighting carries the unoccluded capped RGB guide even in full umbra");
        // Red and green occupy full UNORM bytes. Alpha reserves 255, so
        // the shader recovers blue from 254 intervals instead of 255.
        const std::array<int, 3> unoccluded = {guide[0], guide[1],
                                             static_cast<int>(std::lround(guide[3] * (255.0 / 254)))};
        for (size_t channel = 0; channel < unoccluded.size(); ++channel) {
            check(unoccluded[channel] - (probes[i][channel] & 255) == expectedLoss[i][channel],
                  "soft guide recovers the shadowed portion of each saturated light channel");
        }
    }
    for (size_t i = 0; i < width; ++i) {
        check(saturatedSoft[i][2] == saturatedAo[i][2], "soft RGB guide preserves the AO byte");
    }
    check(probes[3][3] == 0 && saturatedSoft[sampleX[3]][3] == 255,
          "outside the scissor the guide is absent");

    desc.focusCasterId = 7;
    desc.triangleCasterIds = lightingIds;
    const auto saturatedFocus = readVisibility();
    check(saturatedFocus[sampleX[0]][1] == 255 && saturatedFocus[sampleX[1]][1] == 255 &&
          saturatedFocus[sampleX[2]][1] == 0, "soft relighting preserves the caster focus diagnostic");
    for (size_t i = 0; i < width; ++i) {
        check(saturatedFocus[i][2] == saturatedAo[i][2] && saturatedFocus[i][3] == 255,
              "caster focus uses the legacy visibility layout and preserves AO");
    }
    desc.focusCasterId = 0;
    desc.triangleCasterIds = nullptr;

    uint8_t aoGroups[] = {MP6RT_GEOMETRY_AO_ONLY, MP6RT_GEOMETRY_AO_ONLY,
                          MP6RT_GEOMETRY_AO_ONLY, MP6RT_GEOMETRY_AO_ONLY};
    desc.triangleGroups = aoGroups;
    const auto ambientOnly = readVisibility(nullptr, &probes);
    for (size_t i = 0; i < 3; ++i) {
        expectLight(i, 191, 223, 209);
        check(probes[i][3] == 1, "an ambient-only surface stays visible to receiver rays");
    }
    for (size_t x = 0; x < width; ++x) {
        check(ambientOnly[x][2] == saturatedAo[x][2], "ambient-only geometry keeps the original AO visibility");
    }
    aoGroups[0] = aoGroups[1] = MP6RT_GEOMETRY_CULLED_AO_CASTER;
    LightingProbes culledAmbientProbes{};
    check(readVisibility(nullptr, &culledAmbientProbes) == ambientOnly && culledAmbientProbes == probes,
          "a culled ambient occluder keeps AO and stays out of direct lighting");
    for (uint8_t role : {MP6RT_GEOMETRY_AO_AUTHORED_CASTER, MP6RT_GEOMETRY_CULLED_AO_AUTHORED_CASTER}) {
        aoGroups[0] = aoGroups[1] = role;
        check(readVisibility(nullptr, &culledAmbientProbes) == ambientOnly && culledAmbientProbes == probes,
              "a projected ambient occluder keeps contact without a second direct shadow");
    }
    desc.triangleGroups = nullptr;

    const mp6rt_light blueLight = {{0, 0, 1}, 0, 1, {0, 0, 1}, 0};
    desc.lights = &blueLight;
    desc.lightCount = 1;
    receivers[2].ambient[2] = receivers[3].ambient[2] = 0;
    const auto fullBlue = readVisibility(nullptr, &probes);
    check(probes[2][2] == 255 && fullBlue[sampleX[2]][3] == 254,
          "full unoccluded blue uses byte 254 and leaves the legacy sentinel reserved");
    receivers[2].ambient[2] = receivers[3].ambient[2] = 12.f / 255;
    desc.lights = saturatedLights;
    desc.lightCount = 2;
    desc.effects = MP6RT_EFFECT_LIGHTING;
    for (size_t i = 0; i < 2; ++i) {
        for (auto& vertex : lightingScene[i].position) vertex[2] = 0;
    }

    // Baked raster surfaces keep their original color. Only a matched
    // world receiver exports shadow coverage and direct-light visibility.
    const auto relitProbes = maskFrame(255, 0, 255, 0);
    const auto receiverAttenuation = receivers[2].attenuation;
    receivers[2].attenuation = receivers[3].attenuation = MP6RT_RECEIVER_SHADOW_ONLY;
    const auto bakedInput = value++;
    probes = resolve(bakedInput, value, 0, 106, 0);
    for (size_t i = 0; i < 3; ++i) {
        check(probes[i] == LightingProbes::value_type{0, 0, 0, 2}, "baked surface has shadow-only coverage");
    }
    check(probes[3][3] == 0, "outside baked receiver scissor has no coverage");

    // A raised board-space decal arrives as marked backing depth. It reuses
    // backing visibility while its neighboring world pixels remain relit.
    receivers[2].attenuation = receivers[3].attenuation = receiverAttenuation;
    hr(allocator->Reset(), "reset board depth allocator");
    hr(list->Reset(allocator.Get(), nullptr), "reset board depth list");
    writeDepth(++value, true);
    const auto decalInput = value++;
    probes = resolve(decalInput, value, 255, 106, 0);
    check(relitProbes[1][3] == 1 && probes[1] == LightingProbes::value_type{0, 1, 0, 2},
          "board decal on a relit receiver exports shadow-only coverage from its backing surface");
    for (size_t i : {0, 2, 3}) {
        check(probes[i] == relitProbes[i], "board decal leaves nearby relit and scissored pixels unchanged");
    }
    hr(allocator->Reset(), "reset ordinary depth allocator");
    hr(list->Reset(allocator.Get(), nullptr), "reset ordinary depth list");
    writeDepth(++value, false);
    receivers[2].attenuation = receivers[3].attenuation = MP6RT_RECEIVER_SHADOW_ONLY;
    for (size_t i = 2; i < 4; ++i) {
        for (auto& corner : lightingScene[i].position) corner[2] = -1.6f;
    }
    probes = maskFrame(255, 0, 255, 0);
    for (const auto& probe : probes) {
        check(probe[3] == 0, "unmatched raster depth has no baked shadow coverage");
    }

    // A straight blocker edge above the receiver makes contact sharpening
    // measurable on one readback row, with umbra and full illumination at
    // the endpoints. The point-light fixture also tests the sampled ray end.
    mp6rt_triangle edge[] = {
        {{{-128, -128, 0}, {0, -128, 0}, {-128, 128, 0}}},
        {{{-128, 128, 0}, {0, -128, 0}, {0, 128, 0}}},
    };
    auto setGap = [&](float gap) {
        for (auto& triangle : edge) {
            for (auto& vertex : triangle.position) vertex[2] = -1 + gap;
        }
    };
    auto expectSharpEdge = [](const VisibilityRow& row) {
        for (size_t x = 1; x <= 28; ++x) {
            check(row[x][0] == (x < width / 2 ? 0 : 255), "sharp shadow follows the blocker edge");
        }
    };
    auto penumbraWidth = [](const VisibilityRow& row) {
        return std::count_if(row.begin() + 1, row.begin() + 29, [](const auto& pixel) {
            return pixel[0] > 0 && pixel[0] < 255;
        });
    };
    constexpr double pi = 3.14159265358979323846;
    constexpr float directionalGap = 15.0f;
    constexpr float pointGap = 3.25f;
    constexpr float pointDistance = 50.0f;
    constexpr float pointRadius = 7.0f;
    const double angularRadius = std::tan(2.5 * pi / 180.0);
    auto expectDiskEdge = [&](const VisibilityRow& row, float gap, bool pointLight) {
        double sumError = 0;
        unsigned transitionSamples = 0;
        bool oddStratumCount = false;
        bool partialFarFromEdge = false;
        for (size_t x = 1; x <= 28; ++x) {
            const auto& pixel = row[x];
            check(pixel[1] == 0 && pixel[2] == 255 && pixel[3] == 255,
                  "non-lighting soft shadow keeps the diagnostic and AO channels");
            const double worldX = 2.0 * (x + 0.5) / width - 1;
            // Perspective contracts the point emitter's footprint at the
            // blocker plane. The slight off-axis tilt and cosine weighting
            // are small relative to noise from an eight-sample quadrature.
            const double diskX = pointLight ? worldX * (pointDistance - gap) / (gap * pointRadius)
                                            : worldX / (gap * angularRadius);
            if (std::abs(diskX) > 1.02) {
                check(pixel[0] == (diskX < 0 ? 0 : 255), "outside the emitter envelope is fully lit or blocked");
                continue;
            }
            const double u = std::clamp(diskX, -1.0, 1.0);
            const double area = 0.5 + (std::asin(u) + u * std::sqrt(1 - u * u)) / pi;
            const double error = std::abs(pixel[0] / 255.0 - area);
            check(error < 0.24, "individual disk sample stays within quadrature error of the analytic edge");
            sumError += error;
            ++transitionSamples;
            if (!pointLight) {
                const int visibleStrata = std::lround(pixel[0] * (8.0 / 255));
                check(std::abs(pixel[0] - std::lround(visibleStrata * (255.0 / 8))) <= 1,
                      "directional cone integrates eight near-equal cosine-weighted strata");
                oddStratumCount |= (visibleStrata & 1) != 0;
                partialFarFromEdge |= std::abs(worldX) > 0.42 && pixel[0] > 0 && pixel[0] < 255;
            }
        }
        check(transitionSamples != 0 && sumError / transitionSamples < 0.10,
              "the finite emitter follows the analytic disk edge after averaging samples");
        check(pointLight || (oddStratumCount && partialFarFromEdge),
              "2.5-degree directional emitter shows individual strata across the penumbra");
    };
    const mp6rt_light areaLights[] = {
        {{0, 0, 1}, 0, 1, {1, 1, 1}, 0},
        {{0, 0, 49}, 1, 1, {1, 1, 1}, 0},
    };
    desc.triangleReceivers = nullptr;
    desc.triangles = edge;
    desc.triangleCount = 2;
    desc.lightCount = 1;
    desc.maxDistance = 100;
    D3D12_FEATURE_DATA_D3D12_OPTIONS1 options{};
    const bool waveOps = SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS1,
                                                              &options, sizeof(options))) && options.WaveOps;
    for (const auto& light : areaLights) {
        desc.lights = &light;
        const float gap = light.isPoint ? pointGap : directionalGap;
        setGap(gap);
        desc.effects = MP6RT_EFFECT_SHADOWS;
        mp6rt_timing hardTiming{}, softTiming{};
        expectSharpEdge(readVisibility(&hardTiming));
        desc.effects |= MP6RT_EFFECT_SOFT_SHADOWS;
        VisibilityRow adjacent, repeatAdjacent;
        const auto farRow = readVisibility(&softTiming, nullptr, &adjacent);
        check(farRow == readVisibility(nullptr, nullptr, &repeatAdjacent) && adjacent == repeatAdjacent,
              "soft samples repeat exactly with no frame seed");
        expectDiskEdge(farRow, gap, light.isPoint != 0);
        expectDiskEdge(adjacent, gap, light.isPoint != 0);
        if (!light.isPoint) {
            check(farRow != adjacent, "the same directional edge uses different strata in adjacent pixel rows");
            // Leave just one lane active. At x=8 the first four samples all
            // miss the lit side, even though one of the remaining four is lit.
            const std::array rect = {desc.rectX, desc.rectY, desc.rectWidth, desc.rectHeight};
            desc.rectY = 16;
            desc.rectWidth = desc.rectHeight = 1;
            desc.rectX = 8;
            const auto cropped = readVisibility();
            check(cropped[8][0] == (waveOps ? 0 : 32), "unanimous blocked stratum may stop after four rays");
            check(farRow[6][0] < 255 && cropped[6][0] == 255 && cropped[7][0] == 255 &&
                  cropped[9][0] == 255 && cropped[10][0] == 255,
                  "a cropped dispatch clears the two filter texels on each side of its scissor");
            for (auto& triangle : edge) {
                for (auto& vertex : triangle.position) vertex[0] = -vertex[0];
            }
            check(readVisibility()[8][0] == (waveOps ? 255 : 223), "unanimous lit stratum may stop after four rays");
            for (auto& triangle : edge) {
                for (auto& vertex : triangle.position) vertex[0] = -vertex[0];
            }
            desc.rectX = 12;
            check(readVisibility()[12][0] == 96, "mixed first stratum retains all eight rays");
            desc.rectX = rect[0];
            desc.rectY = rect[1];
            desc.rectWidth = rect[2];
            desc.rectHeight = rect[3];
            desc.triangleCasterIds = ids;
            desc.focusCasterId = 7;
            const auto focusRow = readVisibility();
            expectSharpEdge(focusRow);
            check(focusRow[1][1] == 255 && focusRow[28][1] == 0,
                  "caster diagnostic retains exact center-ray identity in soft mode");
            desc.focusCasterId = 0;
            desc.triangleCasterIds = nullptr;
        }
        setGap(0.25f);
        const auto nearRow = readVisibility();
        const unsigned nearWidth = penumbraWidth(nearRow);
        const unsigned farWidth = penumbraWidth(farRow);
        check(nearRow[1][0] == 0 && nearRow[28][0] == 255 && nearWidth <= 2 && farWidth >= nearWidth + 6,
              "finite emitter retains full umbra and widens the penumbra away from contact");
        if (verifyTiming) {
            std::printf("%s penumbra: near %u pixels, far %u pixels (hard/soft dispatch %llu/%llu ticks)\n",
                        light.isPoint ? "Positional" : "Directional", nearWidth, farWidth,
                        static_cast<unsigned long long>(hardTiming.dispatchTicks),
                        static_cast<unsigned long long>(softTiming.dispatchTicks));
        }
    }
    setGap(55);
    const auto pastEmitter = readVisibility();
    check(std::all_of(pastEmitter.begin(), pastEmitter.end(), [](const auto& pixel) { return pixel[0] == 255; }),
          "point-light samples cannot hit blockers beyond the emitter disk");

    setGap(0.25f);
    desc.effects = MP6RT_EFFECT_AO;
    const auto aoOnly = readVisibility();
    check(aoOnly[1][2] < 255, "AO fixture has real occlusion");
    // At (19,16) only the eighth direction sees the edge. Isolate a 3x3
    // receiver so derivatives stay valid but fewer than 16 lanes contribute.
    const std::array aoRect = {desc.rectX, desc.rectY, desc.rectWidth, desc.rectHeight};
    desc.rectX = 18;
    desc.rectY = 15;
    desc.rectWidth = desc.rectHeight = 3;
    check(readVisibility()[19][2] == 235, "isolated AO contact retains all eight rays");
    desc.rectX = aoRect[0];
    desc.rectY = aoRect[1];
    desc.rectWidth = aoRect[2];
    desc.rectHeight = aoRect[3];
    desc.effects |= MP6RT_EFFECT_SOFT_SHADOWS;
    check(aoOnly == readVisibility(), "soft shadow profile does not affect AO-only dispatch");
    desc.effects |= MP6RT_EFFECT_SHADOWS;
    const auto aoAndSoft = readVisibility();
    for (size_t i = 0; i < width; ++i) {
        check(aoOnly[i][2] == aoAndSoft[i][2], "soft-shadow traversal does not alter combined AO");
    }

    // Normal packed lighting and baked receiver visibility use the same
    // penumbra. The ambient floor and fully lit GX output still match sharp.
    setGap(directionalGap);
    // Place the edge so x=9 is sampled in the penumbra while x=1 and
    // x=25 stay safely beyond the emitter footprint.
    for (auto& triangle : edge) {
        for (auto& vertex : triangle.position) {
            if (vertex[0] == 0) vertex[0] = -0.25f;
        }
    }
    desc.lights = &areaLights[0];
    desc.effects = MP6RT_EFFECT_SHADOWS | MP6RT_EFFECT_SOFT_SHADOWS;
    const auto referencePenumbra = readVisibility();
    check(referencePenumbra[sampleX[1]][0] > 0 && referencePenumbra[sampleX[1]][0] < 255,
          "packed lighting test samples a real penumbra");
    lightingScene[0] = edge[0];
    lightingScene[1] = edge[1];
    for (size_t i = 2; i < 4; ++i) {
        for (auto& corner : lightingScene[i].position) corner[2] = -1;
    }
    desc.triangles = lightingScene;
    desc.triangleReceivers = receivers;
    desc.triangleCount = 4;
    desc.effects = MP6RT_EFFECT_LIGHTING | MP6RT_EFFECT_SOFT_SHADOWS;
    check(referencePenumbra == readVisibility(nullptr, &probes),
          "baked receiver collects the exact direct-only scalar visibility");
    for (size_t i = 0; i < 3; ++i) {
        check(probes[i] == LightingProbes::value_type{static_cast<uint16_t>(receivers[2].lightMask), 0, 0, 2},
              "soft baked receiver exports its light mask for the scalar filter");
    }
    check(probes[3][3] == 0, "outside soft baked receiver scissor has no coverage");
    // A tangent directional light rounded a little above the surface
    // must not turn a baked color into a full-strength shadow. A dim
    // light arriving head-on must still cast that shadow.
    auto dimLight = areaLights[0];
    for (float& channel : dimLight.color) channel = 1e-6f;
    for (bool soft : {false, true}) {
        desc.effects = MP6RT_EFFECT_LIGHTING | (soft ? MP6RT_EFFECT_SOFT_SHADOWS : 0);
        for (auto* receiver : {&receivers[2], &receivers[3]}) {
            for (auto& normal : receiver->normal) {
                normal[0] = 1.0f;
                normal[2] = 1e-7f;
            }
        }
        const auto tangent = readVisibility(nullptr, &probes);
        check(tangent[1][0] == 255 && probes[0][3] == 2,
              "a tangent light leaves the baked receiver fully lit");
        for (auto* receiver : {&receivers[2], &receivers[3]}) {
            for (auto& normal : receiver->normal) {
                normal[0] = 0;
                normal[2] = 1;
            }
        }
        desc.lights = &dimLight;
        const auto dim = readVisibility();
        check(dim[1][0] == 0 && dim[25][0] == 255,
              "a dim light still casts a shadow on the baked receiver");
        desc.lights = &areaLights[0];
    }
    // A grazing ray from the raster plane crosses a nearly coincident
    // triangle after TMin. Distinguish rounding from a nearby blocker.
    const uint8_t grazingGroups[] = {
        MP6RT_GEOMETRY_CULLED_WORLD_CASTER, MP6RT_GEOMETRY_CULLED_WORLD_CASTER,
        MP6RT_GEOMETRY_WORLD, MP6RT_GEOMETRY_WORLD,
    };
    const mp6rt_light lowSun = {{1, 0, 0.001f}, 0, 1, {1, 1, 1}, 0};
    desc.triangleGroups = grazingGroups;
    desc.lights = &lowSun;
    for (uint32_t effect : {MP6RT_EFFECT_SHADOWS, MP6RT_EFFECT_LIGHTING}) {
        desc.effects = effect;
        auto lowShadow = [&](float gap) {
            for (size_t i = 0; i < 2; ++i) {
                for (auto& vertex : lightingScene[i].position) vertex[2] = -1 + gap;
            }
            return readVisibility()[1][0];
        };
        check(lowShadow(4e-6f) == 255 && lowShadow(0.0003f) == 0,
              "grazing rays clear the surface but still hit nearby geometry");
        // The player uses a 0.55-unit bias. A thin caster closer than that
        // must still meet the ground, with AO disabled in both shadow paths.
        desc.rayBias = 0.55f;
        desc.lights = &areaLights[0];
        check(lowShadow(4e-6f) == 255 && lowShadow(0.12f) == 0,
              "short direct rays separate surface rounding from foot contact");
        desc.lights = &lowSun;
        desc.rayBias = 0.001f;
    }
    lightingScene[0] = edge[0];
    lightingScene[1] = edge[1];
    desc.triangleGroups = nullptr;
    desc.lights = &areaLights[0];
    // The front facets belong to the receiver. A separate blocker
    // behind them still casts, even when it has no receiver metadata.
    const auto wall = panel(18, 8);
    const mp6rt_triangle convexScene[] = {edge[0], edge[1], lightingScene[2], lightingScene[3], wall[0], wall[1]};
    mp6rt_receiver surfaces[] = {{}, {}, receivers[2], receivers[3], {}, {}};
    const uint8_t withWall[] = {0, 0, 0, 0, MP6RT_GEOMETRY_CULLED_WORLD_CASTER, MP6RT_GEOMETRY_CULLED_WORLD_CASTER};
    surfaces[0].attenuation = surfaces[1].attenuation = rock;
    surfaces[2].attenuation |= rock;
    surfaces[3].attenuation |= rock;
    desc.triangles = convexScene;
    desc.triangleReceivers = surfaces;
    desc.triangleGroups = withWall;
    for (bool soft : {false, true}) {
        desc.effects = MP6RT_EFFECT_LIGHTING | (soft ? MP6RT_EFFECT_SOFT_SHADOWS : 0);
        desc.triangleCount = 4;
        check(readVisibility()[1][0] == 255, "smooth object ignores its own facets");
        desc.triangleCount = 6;
        check(readVisibility()[1][0] == 0, "caster behind a rejected facet stays visible to shadow rays");
    }
    desc.triangleGroups = nullptr;
    desc.triangles = lightingScene;
    desc.triangleReceivers = receivers;
    desc.triangleCount = 4;
    desc.effects = MP6RT_EFFECT_LIGHTING | MP6RT_EFFECT_SOFT_SHADOWS;
    receivers[2].attenuation = receivers[3].attenuation = 0;
    readVisibility(nullptr, &probes);
    expectLight(0, 0, 0, 0);
    expectLight(2, 191, 223, 243);
    const unsigned partial = referencePenumbra[sampleX[1]][0];
    const unsigned ambient[] = {64, 32, 12};
    for (size_t channel = 0; channel < 3; ++channel) {
        const int expected = std::lround((255 - ambient[channel]) * (partial / 255.f));
        check(probes[1][channel] >> 8 == ambient[channel] &&
              std::abs(int(probes[1][channel] & 255) - expected) <= 1, "packed light tracks emitter coverage");
    }

    // At a grazing angle some disk samples fall below the receiver's
    // normal. Unoccluded rays still retain the same low authored exposure.
    desc.triangles = lightingScene + 2;
    desc.triangleReceivers = receivers + 2;
    desc.triangleCount = 2;
    for (auto* receiver : {&receivers[2], &receivers[3]}) {
        for (auto& normal : receiver->normal) {
            normal[0] = 1.0f;
            normal[2] = 0.01f;
        }
    }
    readVisibility(nullptr, &probes);
    LightingProbes hardGrazing{};
    desc.effects = MP6RT_EFFECT_LIGHTING;
    readVisibility(nullptr, &hardGrazing);
    check(probes == hardGrazing && (probes[0][0] & 255) == 3,
          "fully lit grazing sample keeps the authored center exposure");

    for (auto& triangle : edge) {
        for (auto& vertex : triangle.position) {
            if (vertex[0] == -0.25f) vertex[0] = 0;
        }
    }
    // The DXR ABI permits inactive primitives. They can reappear at the same
    // index, requiring a fresh build even when all triangle counts are equal.
    desc.effects = MP6RT_EFFECT_SHADOWS;
    desc.triangles = edge;
    desc.triangleReceivers = nullptr;
    setGap(0.25f);
    const auto activeEdge = readVisibility();
    const float savedLeft = edge[0].position[0][0];
    const float savedRight = edge[1].position[0][0];
    edge[0].position[0][0] = edge[1].position[0][0] = NAN;
    const auto inactiveEdge = readVisibility();
    check(activeEdge[1][0] == 0 && inactiveEdge[1][0] == 255, "inactive triangles cannot cast shadows");
    edge[0].position[0][0] = savedLeft;
    edge[1].position[0][0] = savedRight;
    check(readVisibility() == activeEdge, "reactivating triangles restores the original shadow");

    // One depth sheet spans an authored receiver on the left and a world
    // receiver on the right. A masked UI caster overlays both. The stock
    // projector treats it as opaque while receiver matching uses its alpha.
    const auto sheet = panel(-1, 1);
    const auto uiCaster = panel(-0.7f, 1);
    const auto worldCaster = panel(0, 1);
    mp6rt_triangle mixed[] = {
        uiCaster[0], uiCaster[1], sheet[0], sheet[1], sheet[0], sheet[1], worldCaster[0], worldCaster[1],
    };
    for (size_t i = 2; i < std::size(mixed); ++i) {
        for (auto& vert : mixed[i].position) {
            vert[0] = (i < 4 || i >= 6) ? std::min(0.f, vert[0]) : std::max(0.f, vert[0]);
        }
    }
    uint8_t group[] = {
        MP6RT_GEOMETRY_AUTHORED_CASTER, MP6RT_GEOMETRY_AUTHORED_CASTER,
        MP6RT_GEOMETRY_AUTHORED_RECEIVER, MP6RT_GEOMETRY_AUTHORED_RECEIVER,
        MP6RT_GEOMETRY_WORLD, MP6RT_GEOMETRY_WORLD, MP6RT_GEOMETRY_WORLD, MP6RT_GEOMETRY_WORLD,
    };
    mp6rt_receiver mixedReceivers[std::size(mixed)]{};
    for (size_t i = 2; i < 6; ++i) {
        mixedReceivers[i].lightMask = 1;
        if (i < 4) {
            mixedReceivers[i].attenuation = MP6RT_RECEIVER_SHADOW_ONLY | MP6RT_RECEIVER_AUTHORED_SHADOW;
            mixedReceivers[i].ambient[0] = 0.5f;
            mixedReceivers[i].ambient[1] = 0.25f;
        } else {
            for (auto& normal : mixedReceivers[i].normal) normal[2] = 1;
        }
    }
    const uint32_t mixedIds[] = {7, 7, 0, 0, 0, 0, 9, 9};
    mp6rt_masked_triangle mixedMasks[] = {
        mappedLeft, mappedRight, opaque, opaque, opaque, opaque, opaque, opaque,
    };
    for (size_t i = 0; i < 2; ++i) {
        for (auto& uv : mixedMasks[i].uv) uv[0] = 0.75f;
    }
    desc.triangles = mixed;
    desc.triangleCount = std::size(mixed);
    desc.triangleGroups = group;
    desc.triangleCasterIds = mixedIds;
    desc.triangleReceivers = mixedReceivers;
    desc.triangleMasks = mixedMasks;
    desc.opacityMasks = &opacity;
    desc.opacityMaskCount = 1;
    desc.opacityTexels = alphaAtlas;
    desc.opacityTexelCount = sizeof(alphaAtlas);
    desc.authoredProjector = {{0, 0, 49}, {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}}, {0.1f, 0.1f, 1, 99}};
    desc.effects = MP6RT_EFFECT_LIGHTING | MP6RT_EFFECT_AUTHORED_SHADOWS;
    desc.lightCount = 0;
    desc.lights = nullptr;
    desc.focusCasterId = 7;
    const auto authoredOnly = readVisibility(nullptr, &probes);
    check(std::abs(int(authoredOnly[9][0]) - 128) <= 1 && authoredOnly[9][1] == 255 && probes[1][3] == 3,
          "texture-free authored caster and receiver tint work without any world light");
    check(probes[2][3] == 0 && probes[3][3] == 0, "no authored shadow coverage spills from the UI sheet");
    {
        const auto saved = desc;
        desc.authoredProjector.position[2] = -51;
        desc.authoredProjector.axes[2][2] = -1;
        check(readVisibility()[9][0] == 255, "ordinary projector stops at its receiver");
        // The caster is 0.3 units behind the surface. A raised receiver
        // extends its ray only as far as the underlying player plane.
        mixedReceivers[2].ambient[1] = mixedReceivers[3].ambient[1] = -0.1f;
        check(readVisibility()[9][0] == 255, "raised receiver skips casters below its player plane");
        mixedReceivers[2].ambient[1] = mixedReceivers[3].ambient[1] = -0.6f;
        check(readVisibility(nullptr, &probes)[9][0] == authoredOnly[9][0] && probes[1][3] == 4,
              "raised ice includes contacts inside its surface as world coverage");
        desc.focusCasterId = 0;
        desc.effects |= MP6RT_EFFECT_SOFT_SHADOWS;
        check(std::abs(int(readVisibility()[9][0]) - 128) <= 1, "soft rays also reach the player plane");
        desc.effects = saved.effects;
        desc.focusCasterId = saved.focusCasterId;
        mixedReceivers[2].ambient[1] = mixedReceivers[3].ambient[1] = 0.25f;
        for (size_t i = 2; i < 4; ++i) mixedReceivers[i].attenuation |= MP6RT_RECEIVER_PROJECTED_REVERSE;
        check(readVisibility()[9] == authoredOnly[9], "upward projection reaches a caster above the floor");
        desc.focusCasterId = 0;
        desc.effects |= MP6RT_EFFECT_SOFT_SHADOWS;
        check(std::abs(int(readVisibility()[9][0]) - 128) <= 1, "upward projection extends soft rays past the floor");
        desc.authoredProjector.frustum[3] = 50.1f;
        check(readVisibility()[9][0] == 255, "upward projection still respects the far clip plane");
        for (size_t i = 2; i < 4; ++i) mixedReceivers[i].attenuation &= ~MP6RT_RECEIVER_PROJECTED_REVERSE;
        desc = saved;
    }
    for (uint8_t role : {MP6RT_GEOMETRY_AO_AUTHORED_CASTER, MP6RT_GEOMETRY_CULLED_AO_AUTHORED_CASTER}) {
        group[0] = group[1] = role;
        check(readVisibility() == authoredOnly, "ambient casters keep the projected warning inside and outside the view");
    }
    group[0] = group[1] = MP6RT_GEOMETRY_AUTHORED_CASTER;

    desc.lights = &areaLights[0];
    desc.lightCount = 1;
    desc.effects |= MP6RT_EFFECT_AO;
    desc.aoRadius = 0.5f;
    const auto combined = readVisibility(nullptr, &probes);
    check(combined[9] == authoredOnly[9], "combined world AO leaves the authored shadow unchanged");
    check(probes[2] == LightingProbes::value_type{255, 255, 255, 1} && combined[25][2] == 255,
          "world direct and ambient rays skip the authored caster");

    desc.authoredProjector.frustum[0] = 0.01f;
    const auto inset = readVisibility();
    check(inset[1][0] == 255 && inset[9][0] == authoredOnly[9][0],
          "authored screen edge follows the GX projector inset");
    desc.focusCasterId = 0;
    desc.effects |= MP6RT_EFFECT_SOFT_SHADOWS;
    readVisibility(nullptr, &probes);
    check(probes[0][0] == 0 && probes[0][3] == 3 && probes[1][0] == 128 && probes[1][3] == 3,
          "soft reconstruction gets the receiver opacity only inside the projector footprint");
    desc.effects &= ~MP6RT_EFFECT_SOFT_SHADOWS;
    desc.focusCasterId = 7;
    desc.authoredProjector.frustum[0] = 0.1f;
    desc.authoredProjector.frustum[2] = 49.8f;
    check(readVisibility()[9][0] == 255, "projector near plane clips the caster");
    desc.authoredProjector.frustum[2] = 1;
    desc.authoredProjector.frustum[3] = 49.6f;
    check(readVisibility()[9][0] == 255, "projector far plane clips the caster");
    desc.authoredProjector.frustum[3] = 99;

    group[0] = group[1] = MP6RT_GEOMETRY_AUTHORED_RECEIVER;
    const auto omitted = readVisibility(&maskTiming, &probes);
    check(omitted[9][0] == 255 && omitted[9][1] == 0 && probes[1][3] == 3,
          "authored rays skip world and receiver-only geometry");
    check((!verifyTiming || maskTiming.accelerationTicks != 0) && omitted == readVisibility(&maskTiming) &&
          (!verifyTiming || maskTiming.accelerationTicks == 0), "caster membership changes rebuild before hierarchy reuse");

    {
        const auto savedDesc = desc;
        const uint8_t worldGroups[] = {MP6RT_GEOMETRY_WORLD, MP6RT_GEOMETRY_WORLD,
                                      MP6RT_GEOMETRY_WORLD, MP6RT_GEOMETRY_WORLD};
        desc.triangles = mixed + 2;
        desc.triangleCount = std::size(worldGroups);
        desc.triangleReceivers = mixedReceivers + 2;
        desc.triangleCasterIds = nullptr;
        desc.focusCasterId = 0;
        desc.triangleMasks = nullptr;
        desc.opacityMaskCount = desc.opacityTexelCount = 0;
        desc.lights = nullptr;
        desc.lightCount = 0;
        desc.effects |= MP6RT_EFFECT_SOFT_SHADOWS;
        desc.triangleGroups = worldGroups;
        LightingProbes explicitGroups{};
        const auto noCasters = readVisibility(nullptr, &explicitGroups);
        desc.triangleGroups = nullptr;
        check(readVisibility(nullptr, &probes) == noCasters && probes == explicitGroups &&
              noCasters[9][0] == 255 && probes[1][3] == 3,
              "authored receiver without projector casters accepts implicit world roles and stays lit");
        desc = savedDesc;
    }

    group[0] = group[1] = MP6RT_GEOMETRY_WORLD_AUTHORED_CASTER;
    mixedReceivers[2].ambient[1] = mixedReceivers[3].ambient[1] = 0;
    const auto worldProjector = readVisibility(nullptr, &probes);
    check(worldProjector[9] == authoredOnly[9] && probes[1][3] == 4 &&
          probes[2] == LightingProbes::value_type{255, 255, 255, 1},
          "world caster projects an authored shadow while keeping its cutout for world rays");
    mixedReceivers[2].ambient[1] = mixedReceivers[3].ambient[1] = 0.25f;

    // The blocker lies within the depth tolerance of both receivers. A
    // camera-culled blocker remains visible to shadow rays through the same
    // alpha test, but cannot substitute for either primary raster surface.
    const auto savedLeftMask = mixedMasks[0], savedRightMask = mixedMasks[1];
    mixedMasks[0] = mixedMasks[1] = opaque;
    readVisibility(nullptr, &probes);
    check(probes[1][3] == 0 && probes[2][3] == 0, "visible blocker is the nearest primary hit");
    group[0] = group[1] = MP6RT_GEOMETRY_CULLED_WORLD_AUTHORED_CASTER;
    const auto culledBoth = readVisibility(nullptr, &probes);
    check(culledBoth[9][0] == authoredOnly[9][0] && culledBoth[9][1] == authoredOnly[9][1] && probes[1][3] == 3 &&
          probes[2] == LightingProbes::value_type{0, 0, 0, 1},
          "camera-culled caster leaves primary surfaces intact and casts with both lights");
    group[0] = group[1] = MP6RT_GEOMETRY_CULLED_WORLD_CASTER;
    const auto culledWorld = readVisibility(nullptr, &probes);
    check(culledWorld[9][0] == 255 && probes[1][3] == 3 &&
          probes[2] == LightingProbes::value_type{0, 0, 0, 1},
          "world-only culled caster stays out of authored projector rays");
    for (size_t i = 2; i < 4; ++i) {
        mixedReceivers[i].ambient[1] = 0;
        mixedReceivers[i].attenuation |= MP6RT_RECEIVER_PROJECTED_WORLD_SHADOW;
    }
    const auto mixedWorld = readVisibility(nullptr, &probes);
    check(mixedWorld[9][0] == 0 && probes[1] == LightingProbes::value_type{0, 0, 1, 4},
          "a projected world receiver also sees geometry blocking its world light");
    for (size_t i = 2; i < 4; ++i) mixedReceivers[i].attenuation |= MP6RT_RECEIVER_PROJECTED_FILL;
    const auto filledWorld = readVisibility(nullptr, &probes);
    check(filledWorld[9][0] >= 127 && filledWorld[9][0] <= 128 && probes[1] == LightingProbes::value_type{0, 0, 1, 4},
          "fill retains half the independent world shadow on the snow");
    group[0] = group[1] = MP6RT_GEOMETRY_CULLED_WORLD_AUTHORED_CASTER;
    check(readVisibility()[9][0] == std::min(filledWorld[9][0], authoredOnly[9][0]),
          "fill keeps the projected contact visible without multiplying the two shadows");
    for (size_t i = 2; i < 4; ++i) {
        mixedReceivers[i].attenuation |= MP6RT_RECEIVER_PROJECTED_OVER_SHADE;
        mixedReceivers[i].ambient[0] = 0.3f;
    }
    const auto shadedWarning = readVisibility();
    check(std::abs(int(shadedWarning[9][0]) - 89) <= 1,
          "a 30 percent night warning still attenuates the half-lit road under a building");
    for (size_t i = 2; i < 4; ++i) {
        mixedReceivers[i].attenuation &= ~MP6RT_RECEIVER_PROJECTED_OVER_SHADE;
        mixedReceivers[i].ambient[0] = 0.5f;
    }
    for (size_t i = 2; i < 4; ++i) mixedReceivers[i].attenuation &= ~MP6RT_RECEIVER_PROJECTED_FILL;
    check(readVisibility()[9][0] == 0, "a second, independent blocker still shades the projected floor");
    group[6] = group[7] = MP6RT_GEOMETRY_CULLED_AO_CASTER;
    const auto singleFootprint = readVisibility(nullptr, &probes);
    check(singleFootprint[9][0] == authoredOnly[9][0] && singleFootprint[9][1] == 255 &&
          probes[2] == LightingProbes::value_type{0, 0, 0, 1},
          "dual-role geometry casts once on the projected floor and still shadows the adjacent world surface");
    desc.authoredProjector.frustum[0] = 0.001f;
    const auto outsideFootprint = readVisibility(nullptr, &probes);
    check(outsideFootprint[9][0] == 255 && outsideFootprint[9][1] == 0 && probes[1][3] == 4,
          "the edge of the moving projector does not reveal a displaced copy on the same surface");
    for (size_t i = 2; i < 4; ++i) mixedReceivers[i].attenuation &= ~MP6RT_RECEIVER_PROJECTED_WORLD_SHADOW;
    desc.effects |= MP6RT_EFFECT_SHADOWS;
    const auto focusedProjection = readVisibility();
    check(focusedProjection[9][0] == 255 && focusedProjection[9][1] == 0,
          "the caster diagnostic ignores unused world rays on a projector-only receiver");
    desc.effects &= ~MP6RT_EFFECT_SHADOWS;
    for (size_t i = 2; i < 4; ++i) mixedReceivers[i].attenuation |= MP6RT_RECEIVER_PROJECTED_WORLD_SHADOW;
    desc.authoredProjector.frustum[0] = 0.1f;
    group[6] = group[7] = MP6RT_GEOMETRY_WORLD;
    // A rounded ridge receives the projector and a separate world light.
    // Reject its own facet without erasing the moving contact.
    for (size_t i = 2; i < 4; ++i) mixedReceivers[i].attenuation |= rock;
    for (size_t i = 6; i < 8; ++i) mixedReceivers[i].attenuation = rock;
    check(readVisibility()[9][0] == authoredOnly[9][0], "the projected ridge ignores its own facet");
    for (size_t i = 6; i < 8; ++i) mixedReceivers[i].attenuation = otherRock;
    check(readVisibility()[9][0] == 0, "a separate facet still shades the projected ridge");
    group[6] = group[7] = MP6RT_GEOMETRY_NATIVE_CONTACT;
    check(readVisibility()[9][0] == authoredOnly[9][0], "the native contact does not double up on the floor");
    {
        const auto saved = mixedReceivers[2];
        group[0] = group[1] = MP6RT_GEOMETRY_CULLED_AO_CASTER;
        for (size_t i = 2; i < 4; ++i) {
            mixedReceivers[i].attenuation = MP6RT_RECEIVER_SHADOW_ONLY;
            for (auto& normal : mixedReceivers[i].normal) normal[2] = 1;
        }
        check(readVisibility()[9][0] == 0, "a moving object shades an ordinary world surface");
        for (size_t i = 2; i < 4; ++i) mixedReceivers[i].attenuation |= MP6RT_RECEIVER_NATIVE_CONTACT;
        check(readVisibility()[9][0] == 255, "a painted contact replaces the moving object's floor shadow");
        group[6] = group[7] = MP6RT_GEOMETRY_WORLD;
        check(readVisibility()[9][0] == 0, "other geometry still shades the painted floor");
        group[0] = group[1] = MP6RT_GEOMETRY_CULLED_WORLD_AUTHORED_CASTER;
        mixedReceivers[2] = mixedReceivers[3] = saved;
    }
    group[6] = group[7] = MP6RT_GEOMETRY_WORLD;
    for (size_t i = 2; i < 4; ++i) mixedReceivers[i].attenuation &= ~rock;
    for (size_t i = 6; i < 8; ++i) mixedReceivers[i].attenuation = 0;
    mixedReceivers[2].lightMask = mixedReceivers[3].lightMask = 2;
    const auto maskedLight = readVisibility(nullptr, &probes);
    check(maskedLight[9][0] == authoredOnly[9][0] && probes[1][2] == 2,
          "an unbound world light leaves the authored footprint intact");
    for (size_t i = 2; i < 4; ++i) {
        mixedReceivers[i].ambient[1] = 0.25f;
        mixedReceivers[i].lightMask = 1;
        mixedReceivers[i].attenuation &= ~MP6RT_RECEIVER_PROJECTED_WORLD_SHADOW;
    }
    group[0] = group[1] = MP6RT_GEOMETRY_CULLED_WORLD_CASTER;
    check(readVisibility() == culledWorld, "restoring UI receivers excludes world shadow coverage");
    group[0] = UINT8_MAX;
    wait.value = value;
    check(evaluate(&desc) == 0, "reject unknown triangle group before replacing the scene");
    group[0] = MP6RT_GEOMETRY_CULLED_WORLD_CASTER;
    check(readVisibility(&maskTiming) == culledWorld && (!verifyTiming || maskTiming.accelerationTicks == 0),
          "rejected classification preserves acceleration and receiver metadata for the last scene");
    group[0] = group[1] = MP6RT_GEOMETRY_WORLD_AUTHORED_CASTER;
    mixedMasks[0] = savedLeftMask;
    mixedMasks[1] = savedRightMask;

    // A stable mixed block needs two cached BLASes with distinct instance
    // masks. The cached receiver's metadata is packed past a caster-only group.
    {
        LightingProbes expectedPacked;
        check(readVisibility(nullptr, &expectedPacked) == combined && expectedPacked[2][3] == 1,
              "directly lit receiver before static partition");
        constexpr size_t cachedAt = 1024;
        std::vector<mp6rt_triangle> cacheTest(cachedAt + cachedAt, offscreen);
        std::vector<uint8_t> cacheGroup(cacheTest.size(), MP6RT_GEOMETRY_WORLD);
        std::vector<mp6rt_masked_triangle> cacheMasks(cacheTest.size(), opaque);
        std::vector<mp6rt_receiver> cacheReceivers(cacheTest.size());
        std::vector<uint32_t> cacheIds(cacheTest.size(), 0);
        cacheGroup[0] = MP6RT_GEOMETRY_CULLED_WORLD_CASTER;
        std::copy_n(mixed, 2, cacheTest.begin() + cachedAt);
        std::copy_n(group, 2, cacheGroup.begin() + cachedAt);
        std::copy_n(mixedMasks, 2, cacheMasks.begin() + cachedAt);
        std::copy_n(mixedIds, 2, cacheIds.begin() + cachedAt);
        std::copy_n(mixed + 2, 2, cacheTest.begin() + 1);
        std::copy_n(group + 2, 2, cacheGroup.begin() + 1);
        std::copy_n(mixedReceivers + 2, 2, cacheReceivers.begin() + 1);
        std::copy_n(mixed + 4, 4, cacheTest.begin() + cachedAt + 2);
        std::copy_n(mixedReceivers + 4, 4, cacheReceivers.begin() + cachedAt + 2);
        const auto savedDesc = desc;
        desc.triangles = cacheTest.data();
        desc.triangleCount = static_cast<uint32_t>(cacheTest.size());
        desc.triangleGroups = cacheGroup.data();
        desc.triangleMasks = cacheMasks.data();
        desc.triangleReceivers = cacheReceivers.data();
        desc.triangleCasterIds = cacheIds.data();
        for (int step = 0; step != 7; ++step) {
            cacheTest[0].position[0][1] += 0.125f;
            check(readVisibility(nullptr, &probes) == combined && probes == expectedPacked,
                  "cached projector and receiver preserve visibility and packed lighting with caster-only gaps");
        }
        desc = savedDesc;
    }

    group[0] = group[1] = MP6RT_GEOMETRY_AUTHORED_TRANSLUCENT_CASTER;
    const auto beforeTranslucency = std::array{mixedMasks[0], mixedMasks[1]};
    mixedMasks[0] = mixedMasks[1] = opaque;
    mixedMasks[0].authoredOpacity = mixedMasks[1].authoredOpacity = 160;
    const auto partialUi = readVisibility(nullptr, &probes);
    check(partialUi[9][0] == 175 && partialUi[9][1] == 255 && probes[1][3] == 3,
          "fractional authored opacity combines with receiver opacity while skipping world rays");
    check(partialUi[25][2] == 255 && probes[2][0] == 255, "fractional projector casters stay invisible to world rays");
    mixedMasks[0] = beforeTranslucency[0];
    mixedMasks[1] = beforeTranslucency[1];

    group[0] = group[1] = MP6RT_GEOMETRY_AUTHORED_CASTER;
    desc.focusCasterId = 0;
    mixedReceivers[2].ambient[0] = mixedReceivers[3].ambient[0] = 1;
    mixedReceivers[2].ambient[2] = mixedReceivers[3].ambient[2] = 50; // projector to receiver plane
    for (size_t i = 0; i < 2; ++i) {
        for (auto& vert : mixed[i].position) vert[0] = std::min(vert[0], -0.5f);
    }
    const auto sharpUi = readVisibility();
    desc.effects |= MP6RT_EFFECT_SOFT_SHADOWS;
    const auto contactUi = readVisibility();
    for (size_t i = 0; i < 2; ++i) {
        for (auto& vert : mixed[i].position) vert[2] = 2;
    }
    const auto liftedUi = readVisibility();
    auto partialPixels = [](const VisibilityRow& row) {
        return std::count_if(row.begin(), row.end(), [](const auto& p) { return p[0] > 0 && p[0] < 255; });
    };
    check(partialPixels(liftedUi) >= partialPixels(contactUi) + 2,
          "lifting the authored caster widens its projector penumbra");
    desc.effects &= ~MP6RT_EFFECT_SOFT_SHADOWS;
    const auto sharpLiftedUi = readVisibility();
    desc.effects |= MP6RT_EFFECT_SOFT_SHADOWS;
    bool diskExtendsShadow = false;
    for (size_t i = 0; i < width; ++i) {
        diskExtendsShadow |= sharpLiftedUi[i][0] == 255 && liftedUi[i][0] < 255;
    }
    check(diskExtendsShadow, "authored caster bounds retain off-center disk hits outside its hard silhouette");
    check(liftedUi == readVisibility(), "stationary projector samples repeat across frames");
    mixedReceivers[2].ambient[2] = mixedReceivers[3].ambient[2] = 15;
    check(partialPixels(readVisibility()) < partialPixels(liftedUi),
          "a smaller projector disk narrows the same receiver's penumbra");
    for (size_t i = 0; i < width; ++i) {
        check(sharpUi[i][2] == contactUi[i][2], "authored shadow quality preserves AO");
    }

    // Alternate four overlapping viewports with different shadow geometry.
    // A changed scene at a matching viewport must still update its hierarchy.
    desc = clearDesc;
    desc.lights = lights;
    desc.lightCount = 1;
    desc.triangleCasterIds = nullptr;
    const auto fullPanel = panel(0, 2);
    auto rightPanel = std::array{triangles[0], triangles[1]};
    for (auto& triangle : rightPanel) {
        for (auto& vertex : triangle.position) vertex[0] = -vertex[0];
    }
    const std::array largerPanel{fullPanel[0], fullPanel[1], offscreen};
    const mp6rt_triangle* const viewGeometry[] = {triangles, rightPanel.data(), fullPanel.data(), &offscreen,
                                                 largerPanel.data()};
    const unsigned shadows[][2] = {{0, 255}, {255, 0}, {0, 0}, {255, 255}, {0, 0}};
    constexpr uint32_t viewTriangleCounts[] = {2, 2, 2, 1, 3};
    auto renderView = [&](unsigned view, unsigned geometry, bool build, uint32_t key = 0) {
        cameraKey = key;
        desc.viewportY = float(view + 1);
        desc.triangles = viewGeometry[geometry];
        desc.triangleCount = viewTriangleCounts[geometry];
        const auto previous = value++;
        mp6rt_timing timing{};
        resolve(previous, value, shadows[geometry][0], shadows[geometry][0], 0, 255, 255,
                false, shadows[geometry][1], 0, nullptr, &timing);
        check(!verifyTiming || (timing.accelerationTicks != 0) == build, "interleaved viewport acceleration reuse");
    };
    for (unsigned view = 0; view < 4; ++view) renderView(view, view, true);
    for (unsigned view = 0; view < 4; ++view) renderView(view, view, false);
    renderView(0, 1, true);
    for (unsigned view = 1; view < 4; ++view) renderView(view, view, false);
    renderView(0, 1, false);
    renderView(0, 0, true);

    // Five distinct camera identities share their viewport even as their
    // scissors animate. Alternate them without evicting another camera.
    for (unsigned view = 0; view < 5; ++view) renderView(0, view, true, view + 1);
    ++desc.rectY;
    for (unsigned view = 0; view < 5; ++view) renderView(0, view, false, view + 1);
    renderView(0, 1, true, 1);
    renderView(1, 2, true, 1);
    renderView(0, 1, false, 1);
    for (unsigned view = 1; view < 5; ++view) renderView(0, view, false, view + 1);

    if (ComPtr<ID3D12InfoQueue> info; SUCCEEDED(device.As(&info))) {
        for (UINT64 i = 0; i < info->GetNumStoredMessages(); ++i) {
            SIZE_T length = 0;
            hr(info->GetMessage(i, nullptr, &length), "query debug message size");
            std::vector<unsigned char> storage(length);
            auto* message = reinterpret_cast<D3D12_MESSAGE*>(storage.data());
            hr(info->GetMessage(i, message, &length), "query debug message");
            if (message->Severity <= D3D12_MESSAGE_SEVERITY_ERROR) {
                std::fprintf(stderr, "D3D12 validation: %s\n", message->pDescription);
                check(false, "D3D12 validation error");
            }
        }
    }
    shutdown();
    check(evaluate(nullptr) == 0 && getStatus() == MP6RT_STATUS_TERMINAL, "helper status after shutdown");
    CloseHandle(event);
    CloseHandle(externalHandle);
    FreeLibrary(dll);
    std::puts(verifyTiming ? "DXR smoke passed with GPU timestamps" : "DXR player smoke passed without timing exports");
}
