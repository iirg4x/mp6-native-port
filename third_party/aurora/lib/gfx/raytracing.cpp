#include "slow_call.hpp"
#include "raytracing.hpp"

#if defined(_WIN32) && !defined(__EMSCRIPTEN__)
#include "../internal.hpp"
#include "../webgpu/gpu.hpp"
#ifndef AURORA_PLAYER_BUILD
#include "../webgpu/gpu_prof.hpp"
#endif
#include "common.hpp"
#include "raytracing_failure.hpp"
#include "rt_helper_api.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <thread>
#include <string_view>
#include <type_traits>
#include <utility>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace aurora::gfx::raytracing {
#if defined(_WIN32) && !defined(__EMSCRIPTEN__)
namespace {
#ifndef AURORA_PLAYER_BUILD
Module Log("aurora::raytracing");
#endif
std::atomic<bool> g_supported{false};

struct Helper {
  HMODULE module = nullptr;
  PFN_mp6rt_init init = nullptr;
  PFN_mp6rt_configure configure = nullptr;
  PFN_mp6rt_evaluate evaluate = nullptr;
  PFN_mp6rt_shutdown shutdown = nullptr;
#ifndef AURORA_PLAYER_BUILD
  PFN_mp6rt_evaluate_timed evaluateTimed = nullptr;
  PFN_mp6rt_evaluate_view evaluateView = nullptr;
  PFN_mp6rt_get_timing getTiming = nullptr;
#else
  PFN_mp6rt_evaluate_view evaluateView = nullptr;
#endif
  PFN_mp6rt_get_status getStatus = nullptr;
  PFN_mp6rt_evaluate_gated evaluateGated = nullptr;
  PFN_mp6rt_record_view recordView = nullptr;
  PFN_mp6rt_flush flush = nullptr;
  bool sharedQueue = false;
};
Helper g_helper;
#ifndef AURORA_PLAYER_BUILD
// MP6_RT_SERIAL_RECORD=1 keeps the helper call on the render worker (A/B lever).
const bool g_serialRecording = [] {
  const char* value = std::getenv("MP6_RT_SERIAL_RECORD");
  return value && value[0] == '1';
}();

struct TrackedTiming {
  uint64_t frameSeq = 0;
  std::array<uint64_t, 8> pendingFences{};
  GpuTiming sum{};
};
// More entries than the Dawn profiler's readback slots. Rotate by captured
// frames so gaps in capture do not evict another frame's pending results.
std::array<TrackedTiming, 8> g_trackedTimings;
size_t g_nextTrackedTiming = 0;

TrackedTiming* find_tracked_timing(uint64_t frameSeq) {
  auto found = std::find_if(g_trackedTimings.begin(), g_trackedTimings.end(), [frameSeq](const auto& timing) {
    return timing.frameSeq == frameSeq;
  });
  return found != g_trackedTimings.end() ? &*found : nullptr;
}

TrackedTiming& tracked_timing(uint64_t frameSeq) {
  if (auto* timing = find_tracked_timing(frameSeq)) {
    return *timing;
  }
  auto& timing = g_trackedTimings[g_nextTrackedTiming];
  g_nextTrackedTiming = (g_nextTrackedTiming + 1) % g_trackedTimings.size();
  timing = {.frameSeq = frameSeq};
  return timing;
}

void collect_timing(TrackedTiming& timing) {
  for (auto& value : timing.pendingFences) {
    if (!value) {
      continue;
    }
    mp6rt_timing sample{};
    const int status = g_helper.getTiming(value, &sample);
    if (status == 1 && sample.ticksPerSecond) {
      const double nsPerTick = 1'000'000'000.0 / static_cast<double>(sample.ticksPerSecond);
      timing.sum.accelerationNs += static_cast<double>(sample.accelerationTicks) * nsPerTick;
      timing.sum.dispatchNs += static_cast<double>(sample.dispatchTicks) * nsPerTick;
      ++timing.sum.measuredRays;
    }
    if (status != 0) {
      value = 0;
    }
  }
}

// Timestamp bookkeeping for one helper job. Render worker only.
void track_timing(uint64_t frameSeq, uint64_t value, uint32_t status) {
  if (!frameSeq || !value || status == MP6RT_TIMING_NO_RAYS) {
    return;
  }
  auto& timing = tracked_timing(frameSeq);
  ++timing.sum.expectedRays;
  if (status == MP6RT_TIMING_RECORDED) {
    // A new camera may have reused a helper slot. Poll completed cameras
    // continuously to preserve their timings even in multi-camera frames.
    collect_timing(timing);
    const auto free = std::find(timing.pendingFences.begin(), timing.pendingFences.end(), uint64_t{0});
    if (free != timing.pendingFences.end()) {
      *free = value;
    }
  }
}

uint64_t evaluate(const mp6rt_evaluate_desc& eval, uint32_t cameraKey, uint64_t frameSeq) {
  if (!frameSeq) {
    return g_helper.evaluateView ? g_helper.evaluateView(&eval, cameraKey, nullptr) : g_helper.evaluate(&eval);
  }
  uint32_t status = MP6RT_TIMING_UNAVAILABLE;
  uint64_t value;
  if (g_helper.evaluateView) {
    value = g_helper.evaluateView(&eval, cameraKey, g_helper.getTiming ? &status : nullptr);
  } else {
    value = g_helper.evaluateTimed ? g_helper.evaluateTimed(&eval, &status) : g_helper.evaluate(&eval);
  }
  track_timing(frameSeq, value, status);
  return value;
}
#else
constexpr bool g_serialRecording = false;
#endif

// Records one helper job on its own thread while the render worker finishes
// and submits the camera's Dawn commands. The helper submits its list only
// once the worker opens the gate, so queue order is the same as a call made
// after the Dawn submission. One job at a time: the worker always collects
// the result before it touches the helper again.
class Recorder {
public:
  void start(const mp6rt_evaluate_desc& eval, uint32_t cameraKey, [[maybe_unused]] uint32_t* timingStatus) {
    {
      std::lock_guard lock{m_mutex};
      if (!m_thread.joinable()) {
        m_thread = std::thread([this] { run(); });
      }
      m_eval = &eval;
      m_cameraKey = cameraKey;
#ifndef AURORA_PLAYER_BUILD
      m_timingStatus = timingStatus;
#endif
      m_gate.store(GateClosed, std::memory_order_relaxed);
      m_done.store(false, std::memory_order_relaxed);
      m_pending = true;
      m_active = true;
    }
    m_wake.notify_all();
  }

  bool active() const noexcept { return m_active; }

  // Opens the gate and returns the helper's fence value. With abandon set,
  // the helper drops the recorded job and the result is zero.
  uint64_t finish(bool abandon) {
    m_gate.store(abandon ? GateAbandon : GateOpen, std::memory_order_release);
    {
      // Taking the lock orders this store against a gate about to sleep.
      std::lock_guard lock{m_mutex};
    }
    m_wake.notify_all();
    for (int spin = 0; spin < SpinCount && !m_done.load(std::memory_order_acquire); ++spin) {
      YieldProcessor();
    }
    std::unique_lock lock{m_mutex};
    m_wake.wait(lock, [this] { return m_done.load(std::memory_order_acquire); });
    m_active = false;
    return m_result;
  }

  void stop() {
    if (m_active) {
      finish(true);
    }
    {
      std::lock_guard lock{m_mutex};
      m_quit = true;
    }
    m_wake.notify_all();
    if (m_thread.joinable()) {
      m_thread.join();
    }
    m_quit = false;
  }

private:
  enum : int { GateClosed, GateOpen, GateAbandon };
  static constexpr int SpinCount = 4000;

  static int gate(void* context) {
    auto& self = *static_cast<Recorder*>(context);
    for (int spin = 0; spin < SpinCount && self.m_gate.load(std::memory_order_acquire) == GateClosed; ++spin) {
      YieldProcessor();
    }
    std::unique_lock lock{self.m_mutex};
    self.m_wake.wait(lock, [&] { return self.m_gate.load(std::memory_order_acquire) != GateClosed; });
    return self.m_gate.load(std::memory_order_acquire) == GateAbandon;
  }

  void run() {
    // Short bursts on a thread that mostly sleeps are what the scheduler
    // moves to efficiency cores, where recording takes over twice as long.
    THREAD_POWER_THROTTLING_STATE fullSpeed{
        .Version = THREAD_POWER_THROTTLING_CURRENT_VERSION,
        .ControlMask = THREAD_POWER_THROTTLING_EXECUTION_SPEED,
        .StateMask = 0,
    };
    SetThreadInformation(GetCurrentThread(), ThreadPowerThrottling, &fullSpeed, sizeof(fullSpeed));
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    SetThreadDescription(GetCurrentThread(), L"Ray tracing recorder");
    std::unique_lock lock{m_mutex};
    while (true) {
      m_wake.wait(lock, [this] { return m_pending || m_quit; });
      if (m_quit) {
        return;
      }
      m_pending = false;
      const auto* eval = m_eval;
      const auto cameraKey = m_cameraKey;
#ifndef AURORA_PLAYER_BUILD
      auto* timingStatus = m_timingStatus;
#else
      constexpr auto timingStatus = nullptr;
#endif
      lock.unlock();
      const uint64_t value = g_helper.evaluateGated(eval, cameraKey, timingStatus, gate, this);
      lock.lock();
      m_result = value;
      m_done.store(true, std::memory_order_release);
      m_wake.notify_all();
    }
  }

  std::thread m_thread;
  std::mutex m_mutex;
  std::condition_variable m_wake;
  const mp6rt_evaluate_desc* m_eval = nullptr;
  uint32_t m_cameraKey = 0;
#ifndef AURORA_PLAYER_BUILD
  uint32_t* m_timingStatus = nullptr;
#endif
  uint64_t m_result = 0;
  std::atomic<int> m_gate{GateClosed};
  std::atomic<bool> m_done{false};
  bool m_pending = false;
  bool m_quit = false;
  bool m_active = false; // render worker only
};
Recorder g_recorder;

using NativeWaits = std::array<mp6rt_wait_fence, MP6RT_MAX_WAIT_FENCES>;

// The job the recorder is working on. It may have been started by prepare().
struct PendingJob {
  const RayDesc* desc = nullptr;
  NativeWaits waits{};
  mp6rt_evaluate_desc eval{};
  bool directLighting = false;
  uint32_t effects = 0;
#ifndef AURORA_PLAYER_BUILD
  uint64_t frameSeq = 0;
  uint32_t timingStatus = MP6RT_TIMING_UNAVAILABLE;
#endif
};
PendingJob g_pending;

// Jobs queued for one flush. The worker fills a slot and hands it to the
// thread below, which records them in order; flush_jobs waits for it.
struct QueuedJob {
  const RayDesc* desc = nullptr;
  NativeWaits waits{};
  mp6rt_evaluate_desc eval{};
  bool directLighting = false;
#ifndef AURORA_PLAYER_BUILD
  uint64_t frameSeq = 0;
  uint32_t timingStatus = MP6RT_TIMING_UNAVAILABLE;
#endif
  uint64_t value = 0; // written by the recording thread, read after wait_idle()
};
std::array<QueuedJob, MP6RT_MAX_PENDING> g_queued;
size_t g_queuedCount = 0;  // render worker only
size_t g_flushedCount = 0; // slots of the last flush, for job_traced()
bool g_flushed = false;

class BatchRecorder {
public:
  void enqueue(size_t count) {
    {
      std::lock_guard lock{m_mutex};
      if (!m_thread.joinable()) {
        m_thread = std::thread([this] { run(); });
      }
      m_submitted = count;
    }
    m_wake.notify_all();
  }

  void wait_idle() {
    std::unique_lock lock{m_mutex};
    m_wake.wait(lock, [this] { return m_completed == m_submitted; });
  }

  // Only while idle: the next batch starts at slot zero.
  void reset() {
    std::lock_guard lock{m_mutex};
    m_submitted = m_completed = 0;
  }

  void stop() {
    {
      std::lock_guard lock{m_mutex};
      m_quit = true;
    }
    m_wake.notify_all();
    if (m_thread.joinable()) {
      m_thread.join();
    }
    m_quit = false;
    m_submitted = m_completed = 0;
  }

private:
  void run() {
    THREAD_POWER_THROTTLING_STATE fullSpeed{
        .Version = THREAD_POWER_THROTTLING_CURRENT_VERSION,
        .ControlMask = THREAD_POWER_THROTTLING_EXECUTION_SPEED,
        .StateMask = 0,
    };
    SetThreadInformation(GetCurrentThread(), ThreadPowerThrottling, &fullSpeed, sizeof(fullSpeed));
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    SetThreadDescription(GetCurrentThread(), L"Ray tracing batch recorder");
    std::unique_lock lock{m_mutex};
    while (true) {
      m_wake.wait(lock, [this] { return m_completed < m_submitted || m_quit; });
      if (m_quit) {
        return;
      }
      auto& job = g_queued[m_completed];
      lock.unlock();
#ifndef AURORA_PLAYER_BUILD
      const uint64_t value = g_helper.recordView(&job.eval, job.desc->cameraKey,
                                                 job.frameSeq && g_helper.getTiming ? &job.timingStatus : nullptr);
#else
      const uint64_t value = g_helper.recordView(&job.eval, job.desc->cameraKey, nullptr);
#endif
      lock.lock();
      job.value = value;
      ++m_completed;
      m_wake.notify_all();
    }
  }

  std::thread m_thread;
  std::mutex m_mutex;
  std::condition_variable m_wake;
  size_t m_submitted = 0;
  size_t m_completed = 0;
  bool m_quit = false;
};
BatchRecorder g_batchRecorder;

// Abandons a started job on every early return from trace().
struct RecorderScope {
  ~RecorderScope() {
    if (g_recorder.active()) {
      g_recorder.finish(true);
    }
  }
};

struct SharedTexture {
  wgpu::SharedTextureMemory memory;
  wgpu::Texture texture;
  wgpu::TextureView view;
  bool inAccess = false;
};

// Access happens on the render worker, between GPU initialization and the
// final worker drain. Release state keeps its exported NT fence handles alive.
struct SharedTargets {
  uint32_t width = 0;
  uint32_t height = 0;
  SharedTexture depth;
  SharedTexture visibility;
  SharedTexture lighting;
  wgpu::SharedFence nativeFence;
  uint64_t nativeValue = 0;
  wgpu::SharedTextureMemoryEndAccessState visibilityRelease;
  wgpu::SharedTextureMemoryEndAccessState lightingRelease;
};
SharedTargets g_targets;
std::atomic<bool> g_lightingUnavailable{false};
SubmissionRetry g_submissionRetry;
SubmissionRetry g_lightingTargetRetry;

#ifndef AURORA_PLAYER_BUILD
void helper_log(int level, const char* message) {
  if (level >= 2) {
    Log.error("{}", message);
  } else if (level == 1) {
    Log.warn("{}", message);
  } else {
    Log.info("{}", message);
  }
}
#endif

void disable([[maybe_unused]] const char* reason) {
#ifndef AURORA_PLAYER_BUILD
  Log.warn("Hardware ray tracing unavailable: {}", reason);
#endif
  g_supported.store(false, std::memory_order_release);
}

bool import_texture(SharedTexture& out, void* handle, const char* label, const wgpu::Extent3D& size,
                    wgpu::TextureFormat format, wgpu::TextureUsage usage) {
  if (!handle) {
    return false;
  }
  wgpu::SharedTextureMemoryDXGISharedHandleDescriptor dxgi{};
  dxgi.handle = handle;
  dxgi.useKeyedMutex = false;
  const wgpu::SharedTextureMemoryDescriptor memoryDesc{.nextInChain = &dxgi, .label = label};
  out.memory = webgpu::g_device.ImportSharedTextureMemory(&memoryDesc);
  wgpu::SharedTextureMemoryProperties properties{};
  if (!out.memory || !out.memory.GetProperties(&properties) || properties.format != format ||
      properties.size.width != size.width || properties.size.height != size.height ||
      properties.size.depthOrArrayLayers != size.depthOrArrayLayers || (properties.usage & usage) != usage) {
    return false;
  }

  const wgpu::TextureDescriptor textureDesc{
      .label = label,
      .usage = usage,
      .dimension = wgpu::TextureDimension::e2D,
      .size = size,
      .format = format,
  };
  out.texture = out.memory.CreateTexture(&textureDesc);
  out.view = out.texture ? out.texture.CreateView() : wgpu::TextureView{};
  return static_cast<bool>(out.view);
}

bool import_targets(SharedTargets& replacement, const mp6rt_targets& targets, bool withLighting) {
  const wgpu::Extent3D size{targets.width, targets.height, 1};
  if (!import_texture(replacement.depth, targets.depth, "DXR depth", size, wgpu::TextureFormat::R32Float,
                      wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::TextureBinding) ||
      !import_texture(replacement.visibility, targets.visibility, "DXR visibility", size,
                      wgpu::TextureFormat::RGBA8Unorm, wgpu::TextureUsage::TextureBinding) ||
      (withLighting &&
       !import_texture(replacement.lighting, targets.lighting, "DXR direct lighting", size,
                       wgpu::TextureFormat::RGBA16Uint, wgpu::TextureUsage::TextureBinding)) || !targets.fence) {
    return false;
  }

  wgpu::SharedFenceDXGISharedHandleDescriptor dxgi{};
  dxgi.handle = targets.fence;
  const wgpu::SharedFenceDescriptor desc{.nextInChain = &dxgi, .label = "DXR fence"};
  replacement.nativeFence = webgpu::g_device.ImportSharedFence(&desc);
  return static_cast<bool>(replacement.nativeFence);
}

enum class TargetResult { Ready, Retryable, Incompatible };

TargetResult configure(uint32_t width, uint32_t height, bool withLighting) {
  // A failed import may follow a successful native resize. Force the next
  // camera to reconfigure before it uses these imports again.
  g_targets.width = 0;
  mp6rt_targets targets{.width = width, .height = height, .withLighting = withLighting ? 1u : 0u};
  if (g_helper.configure(&targets) != 0) {
    return TargetResult::Retryable;
  }

  // Shared-handle import is optional and may be rejected by Dawn. Capture
  // validation errors here so the normal renderer can continue in that case.
  SharedTargets replacement{.width = width, .height = height};
  webgpu::g_device.PushErrorScope(wgpu::ErrorFilter::Validation);
  const bool imported = import_targets(replacement, targets, withLighting);
  auto result = std::make_shared<TargetResult>(TargetResult::Retryable);
  const auto checked = webgpu::g_device.PopErrorScope(
      wgpu::CallbackMode::WaitAnyOnly, [result](wgpu::PopErrorScopeStatus status, wgpu::ErrorType error, [[maybe_unused]] wgpu::StringView message) {
        if (status == wgpu::PopErrorScopeStatus::Success) {
          *result = error == wgpu::ErrorType::NoError ? TargetResult::Ready : TargetResult::Incompatible;
        }
#ifndef AURORA_PLAYER_BUILD
        if (error != wgpu::ErrorType::NoError) {
          Log.warn("DXR shared-handle import: {}", std::string_view(message));
        }
#endif
      });
  if (webgpu::g_instance.WaitAny(checked, 5'000'000'000) != wgpu::WaitStatus::Success) {
    return TargetResult::Retryable;
  }
  if (*result != TargetResult::Ready) {
    return *result;
  }
  if (!imported) {
    return TargetResult::Incompatible;
  }

  // The completion fence lasts for the helper context. A successful configure
  // can reuse its textures, including after a failed attempt to add lighting.
  replacement.nativeValue = g_targets.nativeValue;
  replacement.visibilityRelease = std::move(g_targets.visibilityRelease);
  replacement.lightingRelease = std::move(g_targets.lightingRelease);
  g_targets = std::move(replacement);
  return TargetResult::Ready;
}

bool stop_if_helper_terminal() {
  if (!helper_terminal(g_helper.getStatus)) {
    return false;
  }
  disable("native helper queue is no longer usable");
  return true;
}

void submission_failed() {
  if (stop_if_helper_terminal()) {
    return;
  }
  [[maybe_unused]] const bool deferred = g_submissionRetry.failed(SubmissionRetry::Clock::now());
#ifndef AURORA_PLAYER_BUILD
  if (deferred) {
    Log.warn("Hardware ray tracing temporarily deferred: repeated native submission failures");
  }
#endif
}

bool begin_access(SharedTexture& texture, bool initialized) {
  // On the shared queue the helper's list already precedes every later Dawn
  // list. A fence wait there only parks the hardware queue for a round trip.
  const bool wait = g_targets.nativeValue != 0 && !g_helper.sharedQueue;
  const wgpu::SharedTextureMemoryBeginAccessDescriptor desc{
      .concurrentRead = false,
      .initialized = initialized,
      .fenceCount = wait ? 1u : 0u,
      .fences = wait ? &g_targets.nativeFence : nullptr,
      .signaledValueCount = wait ? 1u : 0u,
      .signaledValues = wait ? &g_targets.nativeValue : nullptr,
  };
  texture.inAccess = static_cast<bool>(texture.memory.BeginAccess(texture.texture, &desc));
  return texture.inAccess;
}

bool end_access(SharedTexture& texture, wgpu::SharedTextureMemoryEndAccessState& state) {
  if (!texture.inAccess) {
    return true;
  }
  state = {};
  texture.inAccess = false;
  return static_cast<bool>(texture.memory.EndAccess(texture.texture, &state));
}

void release_outputs() {
  const bool visibilityReleased = end_access(g_targets.visibility, g_targets.visibilityRelease);
  const bool lightingReleased = end_access(g_targets.lighting, g_targets.lightingRelease);
  if (!visibilityReleased || !lightingReleased) {
    disable("could not release shared ray tracing output");
  }
}

void submit_prefix(const EncoderTaskContext& ctx, wgpu::CommandEncoder& cmd) {
  // The frame staging buffer is already unmapped by the ordered interop task.
  // Submit commands using the shared backing before releasing access.
  const wgpu::CommandBufferDescriptor bufferDesc{.label = "Frame before DXR"};
  const auto buffer = [&] {
    const SlowCall slow{"command buffer finish before DXR"};
    return cmd.Finish(&bufferDesc);
  }();
  {
    const SlowCall slow{"queue submit before DXR"};
    ctx.queue.Submit(1, &buffer);
  }
  const wgpu::CommandEncoderDescriptor encoderDesc{.label = "Frame after DXR"};
  cmd = ctx.device.CreateCommandEncoder(&encoderDesc);
}

bool valid_opacity(const RayDesc& desc) {
  if (desc.triangleMasks.empty()) {
    return desc.opacityMasks.empty() && desc.opacityTexels.empty();
  }
  // The C ABI infers the mapping length from triangleCount. The helper checks
  // the descriptors and triangle data before it records any GPU reads.
  return desc.triangleMasks.data() && desc.triangleMasks.size() == desc.triangles.size() &&
         desc.opacityMasks.empty() == desc.opacityTexels.empty() &&
         desc.opacityMasks.size() <= MP6RT_MAX_OPACITY_MASKS && desc.opacityTexels.size() <= MP6RT_MAX_OPACITY_TEXELS;
}

bool export_waits(const wgpu::SharedTextureMemoryEndAccessState& state, NativeWaits& waits, uint32_t& count) {
  if (state.signaledValueCount != state.fenceCount) {
    return false;
  }
  for (size_t i = 0; i < state.fenceCount; ++i) {
    wgpu::SharedFenceDXGISharedHandleExportInfo dxgi{};
    wgpu::SharedFenceExportInfo info{.nextInChain = &dxgi};
    state.fences[i].ExportInfo(&info);
    if (info.type != wgpu::SharedFenceType::DXGISharedHandle || dxgi.handle == nullptr) {
      return false;
    }
    const auto end = waits.begin() + count;
    const auto previous = std::find_if(waits.begin(), end, [&](const auto& wait) {
      return wait.handle == dxgi.handle;
    });
    if (previous != end) {
      previous->value = std::max(previous->value, state.signaledValues[i]);
    } else {
      if (count == waits.size()) {
        return false;
      }
      waits[count++] = {dxgi.handle, state.signaledValues[i]};
    }
  }
  return true;
}

} // namespace
#endif

void initialize() {
#if defined(_WIN32) && !defined(__EMSCRIPTEN__)
  uint32_t luidLow = 0;
  int32_t luidHigh = 0;
  if (!webgpu::g_sharedHandleInterop || !webgpu::adapter_luid(luidLow, luidHigh)) {
    return;
  }
  g_helper.module = LoadLibraryExW(L"mp6_rt.dll", nullptr,
                                    LOAD_LIBRARY_SEARCH_APPLICATION_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
  if (!g_helper.module) {
    return;
  }
  const auto load = [](auto& fn, const char* name) {
    fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(GetProcAddress(g_helper.module, name));
    return fn != nullptr;
  };
  if (!load(g_helper.init, "mp6rt_init") || !load(g_helper.configure, "mp6rt_configure") ||
      !load(g_helper.evaluate, "mp6rt_evaluate") || !load(g_helper.shutdown, "mp6rt_shutdown")) {
    disable("mp6_rt.dll has an incompatible interface");
    FreeLibrary(g_helper.module);
    g_helper = {};
    return;
  }
#ifndef AURORA_PLAYER_BUILD
  if (!load(g_helper.evaluateTimed, "mp6rt_evaluate_timed") || !load(g_helper.getTiming, "mp6rt_get_timing")) {
    g_helper.evaluateTimed = nullptr;
    g_helper.getTiming = nullptr;
  }
#endif
  load(g_helper.evaluateView, "mp6rt_evaluate_view");
  load(g_helper.evaluateGated, "mp6rt_evaluate_gated");
  if (!load(g_helper.recordView, "mp6rt_record_view") || !load(g_helper.flush, "mp6rt_flush")) {
    g_helper.recordView = nullptr;
    g_helper.flush = nullptr;
  }
  load(g_helper.getStatus, "mp6rt_get_status");
  const mp6rt_init_desc desc{
      .abi = MP6RT_ABI,
      .luidLowPart = luidLow,
      .luidHighPart = luidHigh,
#ifndef AURORA_PLAYER_BUILD
      .log = helper_log,
#endif
  };
  PFN_mp6rt_init_dawn_queue initDawnQueue = nullptr;
  const bool sharedQueue = webgpu::g_backendType == wgpu::BackendType::D3D12 &&
                           load(initDawnQueue, "mp6rt_init_dawn_queue") &&
                           initDawnQueue(&desc, webgpu::g_device.Get()) == 0;
  if (!sharedQueue && g_helper.init(&desc) != 0) {
    shutdown();
    return;
  }
  g_helper.sharedQueue = sharedQueue;
  g_supported.store(true, std::memory_order_release);
#endif
}

bool supported() noexcept {
#if defined(_WIN32) && !defined(__EMSCRIPTEN__)
  return g_supported.load(std::memory_order_acquire);
#else
  return false;
#endif
}

bool ready() noexcept {
#if defined(_WIN32) && !defined(__EMSCRIPTEN__)
  return supported() && !g_submissionRetry.cooling_down();
#else
  return false;
#endif
}

bool lighting_capable() noexcept {
#if defined(_WIN32) && !defined(__EMSCRIPTEN__)
  return supported() && !g_lightingUnavailable.load(std::memory_order_acquire);
#else
  return false;
#endif
}

bool lighting_supported() noexcept {
#if defined(_WIN32) && !defined(__EMSCRIPTEN__)
  return ready() && lighting_capable() && !g_lightingTargetRetry.cooling_down();
#else
  return false;
#endif
}

#if defined(_WIN32) && !defined(__EMSCRIPTEN__)
namespace {
// Which effects the job asks for, or false when there is nothing to trace.
bool requested_effects(const RayDesc& desc, uint32_t targetWidth, uint32_t targetHeight, bool& directLighting,
                       uint32_t& effects) {
  directLighting = desc.directLighting && lighting_supported() && (!desc.lights.empty() || desc.authoredShadows) &&
                   desc.triangleReceivers.size() == desc.triangles.size();
  effects = (desc.shadows ? MP6RT_EFFECT_SHADOWS : 0u) | (desc.ambientOcclusion ? MP6RT_EFFECT_AO : 0u) |
            (directLighting ? MP6RT_EFFECT_LIGHTING : 0u) |
            (directLighting && desc.globalIllumination && !desc.lights.empty() ? MP6RT_EFFECT_GI : 0u) |
            (directLighting && desc.authoredShadows ? MP6RT_EFFECT_AUTHORED_SHADOWS : 0u);
  return ready() && desc.prepareDepth && targetWidth != 0 && targetHeight != 0 && !desc.triangles.empty() &&
         desc.triangles.size() <= MP6RT_MAX_TRIANGLES && effects != 0 &&
         desc.diffuseBlocks.size() <= MP6RT_MAX_DIFFUSE_BLOCKS &&
         (desc.ambientOcclusion || desc.authoredShadows || !desc.lights.empty()) &&
         desc.lights.size() <= MP6RT_MAX_LIGHTS &&
         (desc.triangleCasterIds.empty() || desc.triangleCasterIds.size() == desc.triangles.size()) &&
         (desc.triangleGroups.empty() || desc.triangleGroups.size() == desc.triangles.size()) && valid_opacity(desc);
}

// The helper's view of desc. waits is the caller's storage for input fences.
mp6rt_evaluate_desc describe_evaluation(const RayDesc& desc, bool directLighting, uint32_t effects,
                                        NativeWaits& waits) {
  mp6rt_evaluate_desc eval{
      .waits = waits.data(),
      .triangles = desc.triangles.data(),
      .triangleCount = static_cast<uint32_t>(desc.triangles.size()),
      .triangleCasterIds = desc.triangleCasterIds.empty() ? nullptr : desc.triangleCasterIds.data(),
      .focusCasterId = desc.focusCasterId,
      .lights = desc.lights.data(),
      .lightCount = static_cast<uint32_t>(desc.lights.size()),
      .viewportX = desc.viewport[0],
      .viewportY = desc.viewport[1],
      .viewportWidth = desc.viewport[2],
      .viewportHeight = desc.viewport[3],
      .viewportMinDepth = desc.viewport[4],
      .viewportMaxDepth = desc.viewport[5],
      .rectX = desc.rect[0],
      .rectY = desc.rect[1],
      .rectWidth = desc.rect[2],
      .rectHeight = desc.rect[3],
      .clearDepth = desc.clearDepth,
      .rayBias = desc.rayBias,
      .maxDistance = desc.maxDistance,
      .effects = effects,
      .aoRadius = desc.aoRadius,
      .aoBias = desc.aoBias,
      .triangleReceivers = directLighting ? desc.triangleReceivers.data() : nullptr,
      .triangleMasks = desc.triangleMasks.empty() ? nullptr : desc.triangleMasks.data(),
      .opacityMasks = desc.opacityMasks.empty() ? nullptr : desc.opacityMasks.data(),
      .opacityMaskCount = static_cast<uint32_t>(desc.opacityMasks.size()),
      .opacityTexels = desc.opacityTexels.empty() ? nullptr : desc.opacityTexels.data(),
      .opacityTexelCount = static_cast<uint32_t>(desc.opacityTexels.size()),
      .diffuseBlocks = desc.diffuseBlocks.data(),
      .diffuseBlockCount = static_cast<uint32_t>(desc.diffuseBlocks.size()),
      .triangleGroups = desc.triangleGroups.empty() ? nullptr : desc.triangleGroups.data(),
      .authoredProjector = desc.authoredProjector,
      .sharedScene = desc.sharedScene ? 1u : 0u,
      .followPrevious = desc.followPrevious ? 1u : 0u,
      .cameraBit = desc.cameraBit,
  };
  std::memcpy(eval.inverseProjection, desc.inverseProjection, sizeof(eval.inverseProjection));
  std::memcpy(eval.sceneFromView, desc.sceneFromView, sizeof(eval.sceneFromView));
  return eval;
}

// Fills g_pending for desc and hands it to the recorder thread.
void start_recording(const RayDesc& desc, bool directLighting, uint32_t effects) {
  if (desc.softShadows && (effects & (MP6RT_EFFECT_SHADOWS | MP6RT_EFFECT_LIGHTING))) {
    effects |= MP6RT_EFFECT_SOFT_SHADOWS;
  }
  g_pending.desc = &desc;
  g_pending.directLighting = directLighting;
  g_pending.effects = effects;
  g_pending.waits = {};
  g_pending.eval = describe_evaluation(desc, directLighting, effects, g_pending.waits);
#ifndef AURORA_PLAYER_BUILD
  g_pending.frameSeq = webgpu::gpu_prof::capture_frame_active() ? worker_frame_seq() : 0;
  g_pending.timingStatus = MP6RT_TIMING_UNAVAILABLE;
#endif
  if (g_helper.sharedQueue && g_helper.evaluateGated && !g_serialRecording) {
#ifndef AURORA_PLAYER_BUILD
    g_recorder.start(g_pending.eval, desc.cameraKey,
                     g_pending.frameSeq && g_helper.getTiming ? &g_pending.timingStatus : nullptr);
#else
    g_recorder.start(g_pending.eval, desc.cameraKey, nullptr);
#endif
  }
}
} // namespace
#endif

bool prepare(const EncoderTaskContext& ctx, const RayDesc& desc) {
#if defined(_WIN32) && !defined(__EMSCRIPTEN__)
  if (!g_helper.sharedQueue || !g_helper.evaluateGated || g_serialRecording || g_recorder.active()) {
    return false;
  }
  bool directLighting = false;
  uint32_t effects = 0;
  // A job that needs new targets waits for trace(), which reconfigures them.
  if (!requested_effects(desc, ctx.targetWidth, ctx.targetHeight, directLighting, effects) ||
      ctx.targetWidth != g_targets.width || ctx.targetHeight != g_targets.height ||
      (directLighting && !g_targets.lighting.view)) {
    return false;
  }
  start_recording(desc, directLighting, effects);
  return g_recorder.active();
#else
  (void)ctx;
  (void)desc;
  return false;
#endif
}

void cancel_prepared(const RayDesc* desc) {
#if defined(_WIN32) && !defined(__EMSCRIPTEN__)
  if (g_recorder.active() && (desc == nullptr || g_pending.desc == desc)) {
    g_recorder.finish(true);
    g_pending.desc = nullptr;
  }
#else
  (void)desc;
#endif
}

bool batching() noexcept {
#if defined(_WIN32) && !defined(__EMSCRIPTEN__)
  return supported() && g_helper.sharedQueue && g_helper.recordView && g_helper.flush && !g_serialRecording;
#else
  return false;
#endif
}

bool queue_job(const EncoderTaskContext& ctx, wgpu::CommandEncoder& cmd, const RayDesc& desc) {
#if defined(_WIN32) && !defined(__EMSCRIPTEN__)
  if (g_flushed) {
    // The previous batch's results have been consumed.
    g_flushed = false;
    g_flushedCount = 0;
  }
  if (!batching() || g_queuedCount == g_queued.size() || g_recorder.active()) {
    return false;
  }
  bool directLighting = false;
  uint32_t effects = 0;
  if (!requested_effects(desc, ctx.targetWidth, ctx.targetHeight, directLighting, effects) || !ctx.depth) {
    return false;
  }
  // Every camera of the batch shares the targets, so ask for the lighting
  // target whenever lighting is available, not only when this job needs it.
  const bool wantLighting = directLighting || lighting_supported();
  if (ctx.targetWidth != g_targets.width || ctx.targetHeight != g_targets.height ||
      (wantLighting && !g_targets.lighting.view)) {
    if (g_queuedCount) {
      return false; // jobs already recorded against the current targets
    }
    if (g_targets.visibility.inAccess || g_targets.lighting.inAccess || g_targets.depth.inAccess) {
      submit_prefix(ctx, cmd);
      after_submit();
    }
    if (!supported()) {
      return false;
    }
    auto configured = configure(ctx.targetWidth, ctx.targetHeight, wantLighting);
    if (configured != TargetResult::Ready && wantLighting) {
      if (stop_if_helper_terminal()) {
        return false;
      }
      if (configured == TargetResult::Incompatible) {
#ifndef AURORA_PLAYER_BUILD
        Log.warn("Hardware ray-traced direct lighting unavailable: could not share its target");
#endif
        g_lightingUnavailable.store(true, std::memory_order_release);
      } else {
        g_lightingTargetRetry.defer(SubmissionRetry::Clock::now());
      }
      directLighting = false;
      effects &= ~(MP6RT_EFFECT_LIGHTING | MP6RT_EFFECT_AUTHORED_SHADOWS | MP6RT_EFFECT_GI);
      if (effects == 0) {
        return false;
      }
      configured = configure(ctx.targetWidth, ctx.targetHeight, false);
    }
    if (configured != TargetResult::Ready) {
      if (!stop_if_helper_terminal()) {
        if (configured == TargetResult::Incompatible) {
          disable("could not share ray tracing targets");
        } else {
          g_submissionRetry.defer(SubmissionRetry::Clock::now());
        }
      }
      return false;
    }
    if (directLighting) {
      g_lightingTargetRetry.reset();
    }
  }
  if (directLighting && !g_targets.lighting.view) {
    return false;
  }
  // The outputs of the previous batch are read by passes already encoded.
  // The depth target stays in access for the whole batch.
  if (!g_targets.depth.inAccess && !begin_access(g_targets.depth, false)) {
    disable("could not acquire shared depth");
    return false;
  }
  if (!desc.prepareDepth(ctx, cmd, g_targets.depth.view, desc.prepareDepthData)) {
    return false;
  }
  if (desc.softShadows && (effects & (MP6RT_EFFECT_SHADOWS | MP6RT_EFFECT_LIGHTING))) {
    effects |= MP6RT_EFFECT_SOFT_SHADOWS;
  }
  auto& job = g_queued[g_queuedCount];
  job.desc = &desc;
  job.directLighting = directLighting;
  job.waits = {};
  job.eval = describe_evaluation(desc, directLighting, effects, job.waits);
#ifndef AURORA_PLAYER_BUILD
  job.frameSeq = webgpu::gpu_prof::capture_frame_active() ? worker_frame_seq() : 0;
  job.timingStatus = MP6RT_TIMING_UNAVAILABLE;
#endif
  job.value = 0;
  g_batchRecorder.enqueue(++g_queuedCount);
  return true;
#else
  (void)ctx;
  (void)cmd;
  (void)desc;
  return false;
#endif
}

bool flush_jobs(const EncoderTaskContext& ctx, wgpu::CommandEncoder& cmd, BatchOutputs& outputs) {
  outputs = {};
#if defined(_WIN32) && !defined(__EMSCRIPTEN__)
  if (!g_queuedCount) {
    return false;
  }
  g_batchRecorder.wait_idle();
  g_batchRecorder.reset();
  const size_t count = std::exchange(g_queuedCount, 0);
  g_flushedCount = count;
  g_flushed = true;

  // Dawn's commands so far, including every camera's depth pass and the
  // readers of the previous batch's outputs, go to the queue first.
  submit_prefix(ctx, cmd);
  release_outputs();
  wgpu::SharedTextureMemoryEndAccessState depthRelease{};
  if (!end_access(g_targets.depth, depthRelease)) {
    disable("could not release shared depth");
  }
  bool lighting = false;
  bool recorded = false;
  for (size_t i = 0; i < count; ++i) {
    recorded |= g_queued[i].value != 0;
    lighting |= g_queued[i].value != 0 && g_queued[i].directLighting;
  }
  // Recorded lists are always submitted, even if this frame cannot use them.
  const uint64_t value = g_helper.flush();
  for (size_t i = 0; i < count; ++i) {
    auto& job = g_queued[i];
#ifndef AURORA_PLAYER_BUILD
    track_timing(job.frameSeq, job.value, g_helper.getTiming ? job.timingStatus : uint32_t{MP6RT_TIMING_UNAVAILABLE});
#endif
    if (!value) {
      job.value = 0;
    }
  }
  if (!recorded || !value || !supported()) {
    submission_failed();
    for (size_t i = 0; i < count; ++i) {
      g_queued[i].value = 0;
    }
    return false;
  }
  g_submissionRetry.reset();
  g_targets.visibilityRelease = {};
  g_targets.lightingRelease = {};
  g_targets.nativeValue = value;
  if (!begin_access(g_targets.visibility, true)) {
    disable("could not acquire shared visibility");
    return false;
  }
  if (!begin_access(g_targets.depth, true)) {
    disable("could not acquire shared depth for filtering");
    return false;
  }
  if (lighting && !begin_access(g_targets.lighting, true)) {
    disable("could not acquire shared direct lighting");
    return false;
  }
  outputs.visibility = g_targets.visibility.view;
  outputs.preparedDepth = g_targets.depth.view;
  if (lighting) {
    outputs.lighting = g_targets.lighting.view;
  }
  return true;
#else
  (void)ctx;
  (void)cmd;
  return false;
#endif
}

int job_traced(const RayDesc& desc) noexcept {
#if defined(_WIN32) && !defined(__EMSCRIPTEN__)
  for (size_t i = 0; i < g_flushedCount; ++i) {
    if (g_queued[i].desc == &desc) {
      return g_queued[i].value == 0 ? 0 : g_queued[i].directLighting ? 2 : 1;
    }
  }
#else
  (void)desc;
#endif
  return 0;
}

wgpu::TextureView trace(const EncoderTaskContext& ctx, wgpu::CommandEncoder& cmd, const RayDesc& desc,
                        wgpu::TextureView* preparedDepth, wgpu::TextureView* lighting) {
  if (preparedDepth) {
    *preparedDepth = {};
  }
  if (lighting) {
    *lighting = {};
  }
#if defined(_WIN32) && !defined(__EMSCRIPTEN__)
  // Abandons the recording on every early return, including one prepare() began.
  RecorderScope recorderScope;
  if (g_recorder.active() && g_pending.desc != &desc) {
    g_recorder.finish(true);
  }
  bool directLighting = false;
  uint32_t effects = 0;
  if (!requested_effects(desc, ctx.targetWidth, ctx.targetHeight, directLighting, effects) || !ctx.depth) {
    return {};
  }
  bool reconfigured = false;
  if (ctx.targetWidth != g_targets.width || ctx.targetHeight != g_targets.height ||
      (directLighting && !g_targets.lighting.view)) {
    // A later camera can request a lighting target after one that used AO
    // alone. Submit that camera's composite before replacing the imports.
    if (g_targets.visibility.inAccess || g_targets.lighting.inAccess || g_targets.depth.inAccess) {
      submit_prefix(ctx, cmd);
      after_submit();
    }
    if (!supported()) {
      return {};
    }
    // The helper must be idle while its targets are replaced.
    if (g_recorder.active()) {
      g_recorder.finish(true);
    }
    reconfigured = true;
    auto configured = configure(ctx.targetWidth, ctx.targetHeight, directLighting);
    if (configured != TargetResult::Ready && directLighting) {
      if (stop_if_helper_terminal()) {
        return {};
      }
      if (configured == TargetResult::Incompatible) {
#ifndef AURORA_PLAYER_BUILD
        Log.warn("Hardware ray-traced direct lighting unavailable: could not share its target");
#endif
        g_lightingUnavailable.store(true, std::memory_order_release);
      } else {
        g_lightingTargetRetry.defer(SubmissionRetry::Clock::now());
      }
      directLighting = false;
      effects &= ~(MP6RT_EFFECT_LIGHTING | MP6RT_EFFECT_AUTHORED_SHADOWS | MP6RT_EFFECT_GI);
      if (effects == 0) {
        return {};
      }
      configured = configure(ctx.targetWidth, ctx.targetHeight, false);
    }
    if (configured != TargetResult::Ready) {
      if (!stop_if_helper_terminal()) {
        if (configured == TargetResult::Incompatible) {
          disable("could not share ray tracing targets");
        } else {
          g_submissionRetry.defer(SubmissionRetry::Clock::now());
        }
      }
      return {};
    }
    if (directLighting) {
      g_lightingTargetRetry.reset();
    }
  }
  // A previous camera may have depth access open for filtering. Its read and
  // this camera's overwrite are ordered passes in the same Dawn submission.
  if (!g_targets.depth.inAccess && !begin_access(g_targets.depth, false)) {
    disable("could not acquire shared depth");
    return {};
  }

  // Record the helper's list while this thread finishes the camera's passes,
  // unless prepare() already started exactly this job.
  const uint32_t recordedEffects =
      effects | (desc.softShadows && (effects & (MP6RT_EFFECT_SHADOWS | MP6RT_EFFECT_LIGHTING))
                     ? uint32_t{MP6RT_EFFECT_SOFT_SHADOWS} : 0u);
  if (g_recorder.active() && (reconfigured || g_pending.directLighting != directLighting ||
                              g_pending.effects != recordedEffects)) {
    g_recorder.finish(true);
  }
  if (!g_recorder.active()) {
    start_recording(desc, directLighting, effects);
  }
  effects = recordedEffects;
  auto& waits = g_pending.waits;
  auto& eval = g_pending.eval;
  uint32_t waitCount = 0;

  const bool prepared = desc.prepareDepth(ctx, cmd, g_targets.depth.view, desc.prepareDepthData);

  submit_prefix(ctx, cmd);
  release_outputs();

  wgpu::SharedTextureMemoryEndAccessState depthRelease{};
  if (!end_access(g_targets.depth, depthRelease)) {
    disable("could not release shared depth");
    return {};
  }
  if (!prepared || !supported()) {
    return {};
  }

  if (!export_waits(depthRelease, waits, waitCount) ||
      !export_waits(g_targets.visibilityRelease, waits, waitCount) ||
      !export_waits(g_targets.lightingRelease, waits, waitCount) || depthRelease.fenceCount == 0) {
    disable("could not export Dawn synchronization fences");
    return {};
  }

  uint64_t value;
  if (g_recorder.active()) {
    value = g_recorder.finish(false);
#ifndef AURORA_PLAYER_BUILD
    track_timing(g_pending.frameSeq, value,
                 g_helper.getTiming ? g_pending.timingStatus : uint32_t{MP6RT_TIMING_UNAVAILABLE});
#endif
  } else {
    eval.waitCount = waitCount;
#ifndef AURORA_PLAYER_BUILD
    value = evaluate(eval, desc.cameraKey, g_pending.frameSeq);
#else
    value = g_helper.evaluateView ? g_helper.evaluateView(&eval, desc.cameraKey, nullptr) : g_helper.evaluate(&eval);
#endif
  }
  g_pending.desc = nullptr;
  if (value == 0) {
    submission_failed();
    return {};
  }
  g_submissionRetry.reset();
  g_targets.visibilityRelease = {};
  g_targets.lightingRelease = {};
  g_targets.nativeValue = value;
  if (!begin_access(g_targets.visibility, true)) {
    disable("could not acquire shared visibility");
    return {};
  }
  if (preparedDepth) {
    if (!begin_access(g_targets.depth, true)) {
      disable("could not acquire shared depth for filtering");
      return {};
    }
  }
  if (lighting && directLighting && !begin_access(g_targets.lighting, true)) {
    disable("could not acquire shared direct lighting");
    return {};
  }
  if (preparedDepth) {
    *preparedDepth = g_targets.depth.view;
  }
  if (lighting && directLighting) {
    *lighting = g_targets.lighting.view;
  }
  return g_targets.visibility.view;
#else
  (void)ctx;
  (void)cmd;
  (void)desc;
  return {};
#endif
}

void after_submit() {
#if defined(_WIN32) && !defined(__EMSCRIPTEN__)
  if (g_queuedCount) {
    // A frame ended with jobs nobody flushed. Their lists still go out in
    // order; nothing reads the results.
    g_batchRecorder.wait_idle();
    g_batchRecorder.reset();
    g_queuedCount = 0;
    g_helper.flush();
  }
  g_flushedCount = 0;
  g_flushed = false;
  release_outputs();
  wgpu::SharedTextureMemoryEndAccessState filteredDepth{};
  if (!end_access(g_targets.depth, filteredDepth)) {
    disable("could not release shared filter depth");
  }
#endif
}

#ifndef AURORA_PLAYER_BUILD
GpuTiming take_gpu_timing(uint64_t frameSeq) noexcept {
#if defined(_WIN32) && !defined(__EMSCRIPTEN__)
  // The helper is busy while a prepared job records; its timings wait.
  if (frameSeq && !g_recorder.active()) {
    if (auto* timing = find_tracked_timing(frameSeq)) {
      collect_timing(*timing);
      const GpuTiming result = timing->sum;
      *timing = {};
      return result;
    }
  }
#else
  (void)frameSeq;
#endif
  return {};
}
#endif

void shutdown() {
#if defined(_WIN32) && !defined(__EMSCRIPTEN__)
  g_supported.store(false, std::memory_order_release);
  g_recorder.stop();
  g_batchRecorder.wait_idle();
  after_submit();
  g_batchRecorder.stop();
  g_targets = {};
#ifndef AURORA_PLAYER_BUILD
  g_trackedTimings = {};
  g_nextTrackedTiming = 0;
#endif
  g_lightingUnavailable = false;
  g_submissionRetry.reset();
  g_lightingTargetRetry.reset();
  if (g_helper.module) {
    g_helper.shutdown();
    FreeLibrary(g_helper.module);
    g_helper = {};
  }
#endif
}
} // namespace aurora::gfx::raytracing
