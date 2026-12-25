#include "gfx/slow_call.hpp"
#include <aurora/aurora.h>
#include <aurora/draw_count.hpp>

#ifdef __EMSCRIPTEN__
#include <emscripten.h>
// Hand the finished frame to the browser: it composites the canvas only
// once control returns to the event loop. Waiting for the next animation
// frame doubles as vsync; the timeout keeps hidden tabs (no rAF) moving.
void aurora_web_apply_vsync(bool enabled);
// hidden: a frame that is never presented (aurora_hide_next_frame). It still
// hands the thread to the browser for one event-loop turn (input, audio), but
// never waits for a display refresh it will not use.
EM_ASYNC_JS(void, aurora_web_frame_yield, (int hidden), {
  // Module.auroraFrameStats: CPU milliseconds spent between yields (one
  // game frame of work), for the page's ?fps readout.
  const stats = Module.auroraFrameStats || (Module.auroraFrameStats = { workMs: 0, frames: 0, resumed: 0 });
  const now = performance.now();
  if (stats.resumed) {
    const work = now - stats.resumed;
    stats.workMs += work;
    stats.frames++;
    if (!(stats.maxMs > work)) stats.maxMs = work;
  }
  // The page may sample the frame just submitted (the canvas still holds it
  // until control returns to the browser), e.g. for the phone's reports.
  if (globalThis.mp6FrameHook) globalThis.mp6FrameHook();
  // The display's real refresh interval (not a fixed 16 ms: that halved a
  // 120 Hz screen), measured by a light rAF loop that runs only while
  // uncapped.
  if (Module.mp6Uncapped && !Module.mp6RafProbe) {
    Module.mp6RafProbe = true;
    let last = 0;
    const tick = (ts) => {
      const d = ts - last;
      if (last && d > 2 && d < 50) Module.mp6RafInterval = Module.mp6RafInterval ? Module.mp6RafInterval * 0.9 + d * 0.1 : d;
      last = ts;
      if (Module.mp6Uncapped) requestAnimationFrame(tick); else Module.mp6RafProbe = false;
    };
    requestAnimationFrame(tick);
  }
  if (hidden) {
    await new Promise((resolve) => {
      const ch = Module.mp6YieldChannel || (Module.mp6YieldChannel = new MessageChannel());
      ch.port1.onmessage = () => resolve();
      ch.port2.postMessage(0);
    });
  } else if (Module.mp6Uncapped && now - (Module.mp6LastShown || 0) >= (Module.mp6RafInterval || 16.7) - 1) {
    // Uncapped, but a display refresh is due: Safari only puts the canvas
    // on screen during a rendering update, which a stream of message
    // channel turns never lets happen (the counter read ~500 FPS while the
    // screen held one frame). Wait for it once per refresh.
    await new Promise((resolve) => {
      const timer = setTimeout(resolve, 100);
      requestAnimationFrame(() => { clearTimeout(timer); resolve(); });
    });
    Module.mp6LastShown = performance.now();
  } else if (Module.mp6Uncapped) {
    // Benchmark mode (?uncapped / V-Sync off): don't wait for the display.
    // A message channel turn hands the thread to the browser without
    // setTimeout's clamp; the screen still shows at most its refresh rate.
    await new Promise((resolve) => {
      const ch = Module.mp6YieldChannel || (Module.mp6YieldChannel = new MessageChannel());
      ch.port1.onmessage = () => resolve();
      ch.port2.postMessage(0);
    });
  } else {
    await new Promise((resolve) => {
      const timer = setTimeout(resolve, 100);
      requestAnimationFrame(() => { clearTimeout(timer); resolve(); });
    });
  }
  stats.resumed = performance.now();
  stats.waitMs = (stats.waitMs || 0) + (stats.resumed - now);
});
#endif

#ifdef AURORA_ENABLE_GX
#include "gfx/common.hpp"
#include "gfx/render_worker.hpp"
#include "gfx/tex_upscale.hpp"
#include "gfx/upscale.hpp"
#include "gfx/raytracing.hpp"
#include "gx/fifo.hpp"
#include "imgui.hpp"
#include "webgpu/gpu.hpp"
#include "webgpu/gpu_prof.hpp"
#include "webgpu/post.hpp"
#include <webgpu/webgpu_cpp.h>
#endif

#ifdef AURORA_ENABLE_RMLUI
#include "rmlui.hpp"
#endif

#include "input.hpp"
#include "internal.hpp"
#include "window.hpp"

#include <SDL3/SDL_filesystem.h>
#include <magic_enum.hpp>

#include <array>
#include <atomic>
#include <memory>
#include <chrono>
#include <mutex>
#include <utility>
#include <vector>

#ifndef AURORA_PLAYER_BUILD
#include "system_info.hpp"
#endif

#include <thread>
#include "tracy/Tracy.hpp"

namespace aurora {
AuroraConfig g_config;
uint32_t g_sdlCustomEventsStart;
char g_gameName[4];

namespace {
Module Log("aurora");

#ifdef AURORA_ENABLE_GX
// GPU
using webgpu::g_device;
using webgpu::g_queue;
using webgpu::g_surface;

uint32_t clamp_scissor_coord(double value, uint32_t maximum) noexcept {
  if (!std::isfinite(value)) {
    return 0;
  }
  return static_cast<uint32_t>(std::clamp(value, 0.0, static_cast<double>(maximum)));
}

void set_present_viewport(const wgpu::RenderPassEncoder& pass, const gfx::Viewport& viewport, uint32_t surfaceWidth,
                          uint32_t surfaceHeight) noexcept {
  pass.SetViewport(viewport.left, viewport.top, viewport.width, viewport.height, viewport.znear, viewport.zfar);
  const auto scissorX = clamp_scissor_coord(std::floor(viewport.left), surfaceWidth);
  const auto scissorY = clamp_scissor_coord(std::floor(viewport.top), surfaceHeight);
  const auto scissorRight = clamp_scissor_coord(std::ceil(viewport.left + viewport.width), surfaceWidth);
  const auto scissorBottom = clamp_scissor_coord(std::ceil(viewport.top + viewport.height), surfaceHeight);
  pass.SetScissorRect(scissorX, scissorY, scissorRight - scissorX, scissorBottom - scissorY);
}
#endif

#ifdef AURORA_ENABLE_GX
constexpr std::array PreferredBackendOrder{
#if defined(ENABLE_BACKEND_WEBGPU) || defined(__EMSCRIPTEN__)
    BACKEND_WEBGPU,
#endif
#ifdef DAWN_ENABLE_BACKEND_D3D12
    BACKEND_D3D12,
#endif
#ifdef DAWN_ENABLE_BACKEND_METAL
    BACKEND_METAL,
#endif
#ifdef DAWN_ENABLE_BACKEND_VULKAN
    BACKEND_VULKAN,
#endif
#ifdef DAWN_ENABLE_BACKEND_D3D11
    BACKEND_D3D11,
#endif
// #ifdef DAWN_ENABLE_BACKEND_DESKTOP_GL
//     BACKEND_OPENGL,
// #endif
#ifdef DAWN_ENABLE_BACKEND_OPENGLES
    BACKEND_OPENGLES,
#endif
#ifdef DAWN_ENABLE_BACKEND_NULL
    BACKEND_NULL,
#endif
};
#else
constexpr std::array<AuroraBackend, 0> PreferredBackendOrder{};
#endif

bool g_initialFrame = false;

AuroraInfo initialize(int argc, char* argv[], const AuroraConfig& config) noexcept {
  g_config = config;
#ifdef __EMSCRIPTEN__
  ::aurora_web_apply_vsync(config.vsync);
#endif
#ifndef AURORA_PLAYER_BUILD
  Log.info("Aurora initializing");
#ifdef __EMSCRIPTEN__
  log_system_information();
#else
  // Keep diagnostic queries such as DXGI adapter enumeration off the
  // path to the first frame.
  std::thread(log_system_information).detach();
#endif
#endif
  if (g_config.appName == nullptr) {
    g_config.appName = "Aurora";
  } else {
    g_config.appName = strdup(g_config.appName);
  }
  if (g_config.userPath == nullptr) {
    g_config.userPath = SDL_GetPrefPath(nullptr, g_config.appName);
  } else {
    g_config.userPath = strdup(g_config.userPath);
  }
  if (g_config.cachePath == nullptr) {
    g_config.cachePath = SDL_GetPrefPath(nullptr, g_config.appName);
  } else {
    g_config.cachePath = strdup(g_config.cachePath);
  }
  if (g_config.resourcesPath == nullptr) {
    g_config.resourcesPath = SDL_GetBasePath();
  } else {
    g_config.resourcesPath = strdup(g_config.resourcesPath);
  }
  if (g_config.msaa == 0) {
    g_config.msaa = 1;
  }
  if (g_config.maxTextureAnisotropy == 0) {
    g_config.maxTextureAnisotropy = 16;
  }
  ASSERT(window::initialize(), "Error initializing window");

  g_sdlCustomEventsStart = SDL_RegisterEvents(2);
  ASSERT(g_sdlCustomEventsStart, "Failed to allocate user events: {}", SDL_GetError());
  ASSERT(window::initialize_event_watch(), "Error initializing SDL event watch");

#ifdef AURORA_ENABLE_GX
  /* Attempt to create a window using the calling application's desired backend */
  AuroraBackend selectedBackend = config.desiredBackend;
  bool windowCreated = false;
  if (selectedBackend != BACKEND_AUTO && window::create_window(selectedBackend)) {
    if (webgpu::initialize(selectedBackend, config.allowCpuAdapter)) {
      windowCreated = true;
    } else {
      window::destroy_window();
    }
  }

  if (!windowCreated) {
    for (const auto backendType : PreferredBackendOrder) {
      selectedBackend = backendType;
      if (!window::create_window(selectedBackend)) {
        continue;
      }
      if (webgpu::initialize(selectedBackend, config.allowCpuAdapter)) {
        windowCreated = true;
        break;
      } else {
        window::destroy_window();
      }
    }
  }

  ASSERT(windowCreated, "Error creating window: {}", SDL_GetError());

  // Initialize SDL_Renderer for ImGui when we can't use a Dawn backend
  if (webgpu::g_backendType == wgpu::BackendType::Null) {
    ASSERT(window::create_renderer(), "Failed to initialize SDL renderer: {}", SDL_GetError());
  }
#else
  AuroraBackend selectedBackend = BACKEND_NULL;
  ASSERT(window::create_window(BACKEND_NULL), "Error creating window: {}", SDL_GetError());
  ASSERT(window::create_renderer(), "Failed to initialize SDL renderer: {}", SDL_GetError());
#endif

  window::show_window();

#ifdef AURORA_ENABLE_GX
  gfx::initialize();

  imgui::create_context();
#endif
  const auto size = window::get_window_size();
  Log.info("Using framebuffer size {}x{} scale {}", size.fb_width, size.fb_height, size.scale);
#ifdef AURORA_ENABLE_GX
  if (g_config.imGuiInitCallback != nullptr) {
    g_config.imGuiInitCallback(&size);
  }
  imgui::initialize();
#endif

#ifdef AURORA_ENABLE_RMLUI
  rmlui::initialize(size);
#endif

  g_initialFrame = true;
  g_config.desiredBackend = selectedBackend;
  return {
      .backend = selectedBackend,
      .userPath = g_config.userPath,
      .cachePath = g_config.cachePath,
      .window = window::get_sdl_window(),
      .windowSize = size,
  };
}

#ifdef AURORA_ENABLE_GX
// [MP6] The held frames (aurora_hold_next_frame): each one's finished image,
// drawn where a presented frame draws the surface, and the frame it belongs
// to. Two, so a frame can be held while the one before it still waits for its
// slot (the frame thread presents a tick's frame after the next tick's own is
// drawn); presented oldest first. Render worker only, but for g_heldPending
// (held frames not yet presented or discarded), which the recording thread owns.
struct HeldFrame {
  webgpu::TextureWithSampler image;
  wgpu::BindGroup bindGroup;
  uint64_t seq = 0;
  bool ready = false;
#ifndef AURORA_PLAYER_BUILD
  uint64_t timingGeneration = 0;
#endif
  gfx::FrameOutput output;
};
static HeldFrame g_held[2];
static int g_heldWrite = 0; // the slot the next held frame is composed into
static int g_heldPending = 0;
static std::atomic_bool g_hasPresentedFrame = false;
static std::atomic<uint64_t> g_presentedFrames{0}; // [MP6] aurora_presented_frames()
#if defined(__ANDROID__) && defined(AURORA_PLAYER_BUILD)
static std::atomic_bool g_countPresents{false};
#endif

static inline void note_successful_present() noexcept {
  g_hasPresentedFrame.store(true, std::memory_order_release);
#if defined(__ANDROID__) && defined(AURORA_PLAYER_BUILD)
  // Only the optional FPS number consumes this count on Android. Other
  // targets also use it to select an effects budget.
  if (!g_countPresents.load(std::memory_order_relaxed)) return;
#endif
  g_presentedFrames.fetch_add(1, std::memory_order_relaxed);
}

static std::atomic<int64_t> g_presentLatencyNs{0};

// [MP6] aurora_ui_external(): the UI belongs to another thread than the one
// that records frames. That thread starts and freezes the ImGui frame
// (aurora_ui_new_frame / aurora_ui_freeze); every frame recorded meanwhile
// draws the last frozen one. RmlUi is recorded only into the frame asked for
// with aurora_ui_record_next() and shown from that recording until the next.
static std::atomic<bool> g_uiExternal{false};
// aurora_ui_record_every(): while the UI is external, record RmlUi into every
// frame instead of the ones asked for (an open menu has to follow the
// display). The owner of the UI touches it only while no frame is recorded.
static std::atomic<bool> g_uiRecordEvery{false};
// aurora_ui_frame_shown_in(): when the frame being recorded will be shown, on
// steady_ns(); 0 when nobody said.
static std::atomic<int64_t> g_uiShownAtNs{0};
#ifndef AURORA_PLAYER_BUILD
// aurora_capture_next_frame(): where the next shown frame is written, or empty.
static std::mutex g_capturePathMutex;
static std::string g_capturePath;
#endif
static std::mutex g_uiMutex;
static imgui::DrawData g_uiImgui;
static bool g_uiRecordNext = false;
#if AURORA_ENABLE_RMLUI
static rmlui::RecordedFrame g_uiRml;
#endif
// [MP6] The frames to be presented that are still with the render worker,
// when it became free for the first of them, and how long one takes it.
static std::atomic<int32_t> g_presentPending{0};
static std::atomic<int64_t> g_presentBusyFromNs{0};
static std::atomic<int64_t> g_presentServiceNs{0};
#endif

void shutdown() noexcept {
#ifdef AURORA_ENABLE_GX
  gfx::render_worker::synchronize();
  for (auto& held : g_held) held = {};
  g_heldWrite = 0;
  g_heldPending = 0;
  g_hasPresentedFrame.store(false, std::memory_order_release);
#ifdef AURORA_ENABLE_RMLUI
  rmlui::shutdown();
#endif
  imgui::shutdown();
  gfx::shutdown();
  webgpu::shutdown();
#endif
  input::shutdown();
  window::shutdown();
}

const AuroraEvent* update() noexcept {
  ZoneScoped;
  if (g_initialFrame) {
    g_initialFrame = false;
    input::initialize();
  }
  return window::poll_events();
}

// [MP6] Why the last begin_frame() refused, for a host that has to tell a
// minimized window from a GPU that stopped returning staging buffers.
static const char* g_beginFailReason = "";

bool begin_frame(uint64_t recoveryGeneration = 0) noexcept {
  ZoneScoped;
#ifdef AURORA_ENABLE_GX
  {
    if (!window::is_presentable()) {
      webgpu::release_surface();
      g_hasPresentedFrame.store(false, std::memory_order_release);
      g_beginFailReason = "not presentable";
      return false;
    }
    if (window::is_paused()) {
      g_beginFailReason = "window paused (hidden or unfocused)";
      return false;
    }
    if (!g_surface) {
      g_hasPresentedFrame.store(false, std::memory_order_release);
      webgpu::refresh_surface(true);
      if (!g_surface) {
        g_beginFailReason = "no surface";
        return false;
      }
    }
  }

  // WS7: resolve the content-framebuffer fit unconditionally every frame
  // (see window.cpp's own comment on refresh_frame_buffer_fit()) instead of
  // relying solely on whichever discrete resize event happens to be
  // processed -- guarantees a transient RenderMode/aspect desync (e.g. an
  // ordinary VIConfigure() call unrelated to any widescreen/aspect feature)
  // self-corrects within a single frame instead of possibly persisting.
  window::refresh_frame_buffer_fit();
  gfx::upscale::apply_pending();
  webgpu::apply_hdr();

  if (!g_uiExternal.load(std::memory_order_relaxed)) imgui::new_frame(window::get_window_size());
  if (!gfx::begin_frame(recoveryGeneration)) {
    g_beginFailReason = "no free frame or staging buffer (GPU work not finished)";
    return false;
  }
#else
  (void)recoveryGeneration;
#endif
  return true;
}

/* Replay-only admission: unlike begin_frame(), gfx::try_begin_frame never
 * waits for frame/staging slots.  Keep ImGui untouched when admission fails. */
bool try_begin_frame() noexcept {
  ZoneScoped;
#ifdef AURORA_ENABLE_GX
  {
    if (!window::is_presentable()) {
      webgpu::release_surface();
      g_hasPresentedFrame.store(false, std::memory_order_release);
      return false;
    }
    if (window::is_paused()) {
      return false;
    }
    if (!g_surface) {
      g_hasPresentedFrame.store(false, std::memory_order_release);
      webgpu::refresh_surface(true);
      if (!g_surface) {
        return false;
      }
    }
  }
  window::refresh_frame_buffer_fit();
  if (!gfx::try_begin_frame()) {
    return false;
  }
  if (!g_uiExternal.load(std::memory_order_relaxed)) imgui::new_frame(window::get_window_size());
#endif
  return true;
}

static std::atomic<uint64_t> g_endFrameSeq{0};
#ifndef AURORA_PLAYER_BUILD
static std::atomic<bool> g_presentLogOn{false};
static std::mutex g_presentLogMutex;
static std::vector<std::pair<uint64_t, int64_t>> g_presentLog;

// A single producer (the render worker, or its inline fallback) and one
// consumer (the game thread). Drop new events if the reader falls behind.
struct TimingEntry {
  uint64_t generation;
  AuroraFrameTiming timing;
  uint32_t encodedDraws;
};
static std::array<TimingEntry, 1024> g_frameTimings;
static std::atomic<uint32_t> g_frameTimingRead{0};
static std::atomic<uint32_t> g_frameTimingWrite{0};
static std::atomic<uint64_t> g_frameTimingGeneration{0};
static std::atomic<uint64_t> g_frameTimingOverflowGeneration{0};
static std::atomic<uint64_t> g_frameTimingDropped{0};
static uint64_t g_frameTimingReaderGeneration = 0;
#endif

#ifdef AURORA_ENABLE_GX
static int64_t steady_ns() {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

#ifndef AURORA_PLAYER_BUILD
static bool timing_active(uint64_t generation) {
  return generation != 0 && generation == gfx::frame_timing_generation();
}

// [MP6] Surface acquisition, summarised every 10 s on the render worker when
// it waited or failed: how long GetCurrentTexture blocked for a free
// swapchain image, and how many acquisitions returned no image. Android's
// "BLASTBufferQueue ... NO_BUFFER_AVAILABLE" lines come from the system's
// own consumer, not from this acquisition; this line tells the two apart.
static void note_acquire(int64_t waitNs, wgpu::SurfaceGetCurrentTextureStatus status) {
  static int64_t windowStartNs = 0, totalNs = 0, maxNs = 0;
  static uint32_t count = 0, slow = 0, failed = 0;
  const int64_t nowNs = steady_ns();
  if (windowStartNs == 0) windowStartNs = nowNs;
  ++count;
  totalNs += waitNs;
  maxNs = std::max(maxNs, waitNs);
  if (waitNs > 2'000'000) ++slow;
  if (status != wgpu::SurfaceGetCurrentTextureStatus::SuccessOptimal &&
      status != wgpu::SurfaceGetCurrentTextureStatus::SuccessSuboptimal) {
    ++failed;
  }
  if (nowNs - windowStartNs < 10'000'000'000) return;
  if (failed != 0 || slow != 0) {
    Log.info("[MP6-ACQUIRE] {} acquisitions in {:.1f} s: wait avg {:.3f} ms, max {:.2f} ms, {} over 2 ms, {} without an image",
             count, double(nowNs - windowStartNs) / 1e9, double(totalNs) / 1e6 / count, double(maxNs) / 1e6, slow,
             failed);
  }
  windowStartNs = nowNs;
  totalNs = maxNs = 0;
  count = slow = failed = 0;
}

static void push_frame_timing(uint64_t generation, AuroraFrameTiming timing, uint32_t encodedDraws) {
  const auto write = g_frameTimingWrite.load(std::memory_order_relaxed);
  if (write - g_frameTimingRead.load(std::memory_order_acquire) == g_frameTimings.size()) {
    if (g_frameTimingOverflowGeneration.load(std::memory_order_relaxed) != generation) {
      g_frameTimingDropped.store(1, std::memory_order_relaxed);
      g_frameTimingOverflowGeneration.store(generation, std::memory_order_release);
    } else {
      g_frameTimingDropped.fetch_add(1, std::memory_order_relaxed);
    }
    return;
  }
  g_frameTimings[write % g_frameTimings.size()] = {generation, timing, encodedDraws};
  g_frameTimingWrite.store(write + 1, std::memory_order_release);
}

// Called just after a successful surface present. Android interpolation
// telemetry uses the legacy stream and can run alongside a timing capture.
static int64_t note_present(uint64_t endSeq, uint64_t generation) {
#ifndef __EMSCRIPTEN__ // the web never calls a real Present: nothing to time
  const bool legacy = g_presentLogOn.load(std::memory_order_relaxed);
  if (!legacy && !timing_active(generation)) return 0;
  const auto nowNs = steady_ns();
  if (legacy) {
    std::lock_guard lock{g_presentLogMutex};
    if (g_presentLog.size() < 65536) g_presentLog.emplace_back(endSeq, nowNs);
  }
  return nowNs;
#else
  (void)endSeq;
  (void)generation;
  return 0;
#endif
}

// [MP6] The last surface acquisition and Present call of the frame the
// render worker is finishing (render worker only; 0 = none).
static int64_t g_workerAcquireStartNs = 0, g_workerAcquireEndNs = 0, g_workerPresentCallNs = 0;

static void finish_frame_timing(uint64_t endSeq, int64_t presentNs) {
  const auto [generation, startNs] = gfx::worker_frame_timing();
  if (timing_active(generation)) {
    push_frame_timing(generation,
                      {endSeq, startNs, steady_ns(), presentNs, g_workerAcquireStartNs, g_workerAcquireEndNs,
                       g_workerPresentCallNs},
                      gfx::encodedDraws);
  }
  g_workerAcquireStartNs = g_workerAcquireEndNs = g_workerPresentCallNs = 0;
}
#endif

// [MP6] A held frame is composed into its own image, the size and format of
// the surface, and presented from there later.
static void held_frame_target(wgpu::Texture& texture, wgpu::TextureView& view) {
  const auto& surface = webgpu::g_graphicsConfig.surfaceConfiguration;
  auto& held = g_held[g_heldWrite];
  if (!held.image.view || held.image.size.width != surface.width || held.image.size.height != surface.height ||
      held.image.format != surface.format) {
    held.image = webgpu::create_render_texture(surface.width, surface.height, false);
    held.bindGroup = webgpu::create_copy_bind_group(held.image);
  }
  texture = held.image.texture;
  view = held.image.view;
}

// The oldest held frame waiting to be presented, or null.
static HeldFrame* oldest_held_frame() {
  HeldFrame* oldest = nullptr;
  for (auto& held : g_held) {
    if (held.ready && (oldest == nullptr || held.seq < oldest->seq)) oldest = &held;
  }
  return oldest;
}

// [MP6] How long a frame takes from end_frame() to its present, averaged.
static void note_present_latency(int64_t endNs) {
  const int64_t nowNs = steady_ns();
  const int64_t latency = nowNs - endNs;
  const int64_t average = g_presentLatencyNs.load(std::memory_order_relaxed);
  g_presentLatencyNs.store(average == 0 ? latency : average + (latency - average) / 8, std::memory_order_relaxed);
  // The worker had this frame from its end, or from the present before it.
  const int64_t from = std::max(g_presentBusyFromNs.load(std::memory_order_relaxed), endNs);
  const int64_t service = nowNs - from;
  const int64_t usual = g_presentServiceNs.load(std::memory_order_relaxed);
  g_presentServiceNs.store(usual == 0 ? service : usual + (service - usual) / 8, std::memory_order_relaxed);
  g_presentBusyFromNs.store(nowNs, std::memory_order_relaxed);
}


// The render worker waits until `until` (steady clock). Not with
// std::this_thread::sleep_for: on Windows that sleeps in whole periods of the
// system timer, and a held frame asked for 1 ms later went out up to 16 ms
// later, a refresh or two after its slot (see render_worker::wait_until).
static void worker_wait_until(int64_t until) {
  if (until <= steady_ns()) return;
  gfx::render_worker::wait_until(std::chrono::steady_clock::time_point{
      std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::nanoseconds{until})});
}

// atNs: when to present (steady clock, 0 = now). The worker waits for it, for
// at most 1.5 ms: the frames queued behind this one are waiting too.
#ifndef AURORA_PLAYER_BUILD
// [MP6] MP6_TIME_HELD=1: GPU time of the held-frame copy pass, which the
// frame timings do not cover (it is its own submission, between frames).
// Logs the average every 240 copies. Diagnostic only; off by default.
namespace held_timing {
constexpr int Ring = 8;
struct Slot { wgpu::Buffer resolve, readback; std::shared_ptr<std::atomic<int>> state; };
static wgpu::QuerySet g_queries[Ring];
static Slot g_slots[Ring];
static int g_next = 0;
static uint64_t g_sumNs = 0, g_count = 0, g_maxNs = 0;
static bool enabled() {
  static const bool on = [] {
    const char* env = std::getenv("MP6_TIME_HELD");
    return env != nullptr && env[0] == '1' && webgpu::g_device.HasFeature(wgpu::FeatureName::TimestampQuery);
  }();
  return on;
}
static void drain() {
  for (auto& slot : g_slots) {
    if (!slot.state || slot.state->load(std::memory_order_acquire) == 0) continue;
    if (slot.state->load() == 1) {
      const auto* t = static_cast<const uint64_t*>(slot.readback.GetConstMappedRange(0, 16));
      if (t != nullptr && t[1] > t[0] && t[1] - t[0] < 100'000'000) {
        const uint64_t ns = t[1] - t[0];
        g_sumNs += ns;
        g_maxNs = std::max(g_maxNs, ns);
        if (++g_count == 240) {
          Log.info("[MP6-HELD] held frame copy GPU avg {:.3f} ms max {:.3f} ms over {} copies", g_sumNs * 1e-6 / g_count,
                   g_maxNs * 1e-6, g_count);
          g_sumNs = g_count = g_maxNs = 0;
        }
      }
      slot.readback.Unmap();
    }
    slot.state.reset();
  }
}
// Returns the timestamp writes for this copy's pass, or nullptr.
static const wgpu::PassTimestampWrites* begin(int& slotIndex) {
  slotIndex = -1;
  if (!enabled()) return nullptr;
  drain();
  for (int i = 0; i < Ring; ++i) {
    const int idx = (g_next + i) % Ring;
    if (g_slots[idx].state) continue;
    if (!g_queries[idx]) {
      const wgpu::QuerySetDescriptor q{.label = "Held copy timestamps", .type = wgpu::QueryType::Timestamp, .count = 2};
      g_queries[idx] = webgpu::g_device.CreateQuerySet(&q);
      const wgpu::BufferDescriptor r{.label = "Held copy resolve",
                                     .usage = wgpu::BufferUsage::QueryResolve | wgpu::BufferUsage::CopySrc, .size = 256};
      g_slots[idx].resolve = webgpu::g_device.CreateBuffer(&r);
      const wgpu::BufferDescriptor b{.label = "Held copy readback",
                                     .usage = wgpu::BufferUsage::MapRead | wgpu::BufferUsage::CopyDst, .size = 256};
      g_slots[idx].readback = webgpu::g_device.CreateBuffer(&b);
    }
    g_next = (idx + 1) % Ring;
    slotIndex = idx;
    static wgpu::PassTimestampWrites writes;
    writes = {.querySet = g_queries[idx], .beginningOfPassWriteIndex = 0, .endOfPassWriteIndex = 1};
    return &writes;
  }
  return nullptr;
}
static void resolve(const wgpu::CommandEncoder& encoder, int slotIndex) {
  if (slotIndex < 0) return;
  encoder.ResolveQuerySet(g_queries[slotIndex], 0, 2, g_slots[slotIndex].resolve, 0);
  encoder.CopyBufferToBuffer(g_slots[slotIndex].resolve, 0, g_slots[slotIndex].readback, 0, 256);
}
static void submitted(int slotIndex) {
  if (slotIndex < 0) return;
  auto state = std::make_shared<std::atomic<int>>(0);
  g_slots[slotIndex].state = state;
  g_slots[slotIndex].readback.MapAsync(wgpu::MapMode::Read, 0, 256, wgpu::CallbackMode::AllowSpontaneous,
      [state](wgpu::MapAsyncStatus status, wgpu::StringView) {
        state->store(status == wgpu::MapAsyncStatus::Success ? 1 : 2, std::memory_order_release);
      });
}
} // namespace held_timing
#endif

static void present_held_frame(int64_t atNs) {
  HeldFrame* held = oldest_held_frame();
  if (held == nullptr || !held->image.view) return;
  held->ready = false;
  worker_wait_until(std::min(atNs, steady_ns() + 1'500'000));
  wgpu::SurfaceTexture surfaceTexture;
#ifndef AURORA_PLAYER_BUILD
  int64_t acquireStartNs = 0, acquireEndNs = 0, presentCallNs = 0;
#endif
  {
    window::SurfaceLock surfaceLock;
    if (!window::is_presentable() || !g_surface) return;
    if (!gfx::frame_output_allows_present(held->output)) return;
#ifndef AURORA_PLAYER_BUILD
    acquireStartNs = steady_ns();
#endif
    g_surface.GetCurrentTexture(&surfaceTexture);
#ifndef AURORA_PLAYER_BUILD
    acquireEndNs = steady_ns();
    note_acquire(acquireEndNs - acquireStartNs, surfaceTexture.status);
#endif
  }
  if (surfaceTexture.status != wgpu::SurfaceGetCurrentTextureStatus::SuccessOptimal &&
      surfaceTexture.status != wgpu::SurfaceGetCurrentTextureStatus::SuccessSuboptimal) {
    // The next presented frame's own acquire deals with a lost or outdated surface.
    return;
  }
  const auto view = surfaceTexture.texture.CreateView();
  constexpr wgpu::CommandEncoderDescriptor encoderDescriptor{.label = "Held frame encoder"};
  const auto encoder = webgpu::g_device.CreateCommandEncoder(&encoderDescriptor);
#ifndef AURORA_PLAYER_BUILD
  const auto previousDraws = std::exchange(gfx::encodedDraws,
      timing_active(held->timingGeneration) ? 0 : gfx::DrawCountUnavailable);
  int heldTimingSlot = -1;
#endif
  {
    const std::array attachments{
        wgpu::RenderPassColorAttachment{.view = view, .loadOp = wgpu::LoadOp::Clear, .storeOp = wgpu::StoreOp::Store},
    };
    const wgpu::RenderPassDescriptor descriptor{
        .label = "Held frame present",
        .colorAttachmentCount = attachments.size(),
        .colorAttachments = attachments.data(),
#ifndef AURORA_PLAYER_BUILD
        .timestampWrites = held_timing::begin(heldTimingSlot),
#endif
    };
    const auto pass = encoder.BeginRenderPass(&descriptor);
    pass.SetPipeline(webgpu::g_CopyPipeline);
    pass.SetBindGroup(0, held->bindGroup, 0, nullptr);
    gfx::draw(pass, 3);
    pass.End();
  }
#ifndef AURORA_PLAYER_BUILD
  const auto encodedDraws = std::exchange(gfx::encodedDraws, previousDraws);
  held_timing::resolve(encoder, heldTimingSlot);
#endif
  const auto buffer = encoder.Finish();
  g_queue.Submit(1, &buffer);
#ifndef AURORA_PLAYER_BUILD
  held_timing::submitted(heldTimingSlot);
#endif
  wgpu::ConvertibleStatus status = wgpu::Status::Error;
  {
    window::SurfaceLock surfaceLock;
    if (window::is_presentable() && g_surface) {
#ifndef AURORA_PLAYER_BUILD
      presentCallNs = steady_ns();
#endif
      status = g_surface.Present();
    }
  }
#ifndef AURORA_PLAYER_BUILD
  const auto presentNs = status ? note_present(held->seq, held->timingGeneration) : 0;
  if (timing_active(held->timingGeneration))
    push_frame_timing(held->timingGeneration,
                      {held->seq, 0, 0, presentNs, acquireStartNs, acquireEndNs, presentCallNs}, encodedDraws);
#endif
  if (status) {
    note_successful_present();
    gfx::frame_output_presented(held->output);
    gfx::after_present();
    if (surfaceTexture.status == wgpu::SurfaceGetCurrentTextureStatus::SuccessSuboptimal) {
      window::push_custom_event(window::CustomEvent::RefreshSurface);
    }
  }
}
#endif

#ifndef AURORA_PLAYER_BUILD
#ifdef AURORA_ENABLE_GX
// aurora_capture_next_frame(): reads the composed frame back and writes it.
static void write_frame_capture(const wgpu::Texture& texture, const std::string& path) {
  const uint32_t width = texture.GetWidth(), height = texture.GetHeight();
  const uint32_t rowBytes = width * 4;
  const uint32_t paddedRow = (rowBytes + 255) & ~255u;
  const uint64_t size = uint64_t{paddedRow} * height;
  const wgpu::BufferDescriptor bufferDesc{
      .label = "Frame capture readback",
      .usage = wgpu::BufferUsage::CopyDst | wgpu::BufferUsage::MapRead,
      .size = size,
  };
  const wgpu::Buffer readback = g_device.CreateBuffer(&bufferDesc);
  const auto encoder = g_device.CreateCommandEncoder();
  const wgpu::TexelCopyTextureInfo source{.texture = texture};
  const wgpu::TexelCopyBufferInfo destination{
      .layout = wgpu::TexelCopyBufferLayout{.offset = 0, .bytesPerRow = paddedRow, .rowsPerImage = height},
      .buffer = readback,
  };
  const wgpu::Extent3D extent{width, height, 1};
  encoder.CopyTextureToBuffer(&source, &destination, &extent);
  const auto commands = encoder.Finish();
  g_queue.Submit(1, &commands);
  wgpu::MapAsyncStatus mapStatus = wgpu::MapAsyncStatus::Error;
  const auto future = readback.MapAsync(wgpu::MapMode::Read, 0, size, wgpu::CallbackMode::WaitAnyOnly,
                                        [&](wgpu::MapAsyncStatus status, wgpu::StringView) { mapStatus = status; });
  if (webgpu::g_instance.WaitAny(future, 5'000'000'000) != wgpu::WaitStatus::Success ||
      mapStatus != wgpu::MapAsyncStatus::Success) {
    Log.warn("Frame capture: readback failed for {}", path);
    return;
  }
  const auto* mapped = static_cast<const uint8_t*>(readback.GetConstMappedRange(0, size));
  if (std::FILE* file = mapped != nullptr ? std::fopen(path.c_str(), "wb") : nullptr) {
    const auto format = texture.GetFormat();
    const uint32_t header[4] = {0x5336504Du /* "MP6S" */, width, height,
                                format == wgpu::TextureFormat::RGBA8Unorm ? 1u : 0u};
    std::fwrite(header, sizeof(header), 1, file);
    for (uint32_t y = 0; y < height; ++y) {
      std::fwrite(mapped + uint64_t{y} * paddedRow, rowBytes, 1, file);
    }
    std::fclose(file);
    Log.info("Frame capture: {}x{} written to {}", width, height, path);
  } else {
    Log.warn("Frame capture: could not write {}", path);
  }
  readback.Unmap();
}
#endif
#endif

void end_frame() noexcept {
  ZoneScoped;
#ifdef AURORA_ENABLE_GX
  const bool skipPresent = gfx::recording_frame_hidden();
  const bool holdPresent = gfx::recording_frame_held();
  // Two at most: a third replaces the oldest, which is then never presented.
  if (holdPresent && g_heldPending < 2) ++g_heldPending;
  const uint64_t endSeq = g_endFrameSeq.fetch_add(1, std::memory_order_relaxed) + 1;
  const int64_t endNs = steady_ns();
  const bool countPresent = !skipPresent && !holdPresent;
  if (countPresent && g_presentPending.fetch_add(1, std::memory_order_relaxed) == 0) {
    g_presentBusyFromNs.store(endNs, std::memory_order_relaxed);
  }
  // [MP6] A frame that is never shown: what nothing reads is not decoded.
  gx::fifo::drain_frame_end(&gfx::skip_hidden_tail_decode);
  gfx::finish();
  // No draw yet: the UI below is recorded after this, and is never upscaled.
  const auto upscaleParams = gfx::upscale::end_frame(gfx::g_drawCallCount != 0);
  const bool uiExternal = g_uiExternal.load(std::memory_order_relaxed);
  imgui::DrawData imguiDrawData;
  if (uiExternal) {
    std::lock_guard lock{g_uiMutex};
    imguiDrawData = g_uiImgui;
  } else {
    imguiDrawData = imgui::freeze();
  }

  const auto& presentSource = webgpu::present_source();
  const auto viewport = webgpu::calculate_present_viewport(webgpu::g_graphicsConfig.surfaceConfiguration.width,
                                                           webgpu::g_graphicsConfig.surfaceConfiguration.height,
                                                           presentSource.size.width, presentSource.size.height);

  wgpu::BindGroup rmlBindGroup;
  bool rmlOverlay = false;
  bool rmlFullWindow = false;
  // The part of its texture the UI drew in (MP6_UI_COMPOSITE_BOUNDS=0: all of it).
  bool rmlBounded = false;
  std::array<uint32_t, 4> rmlBounds{};
#if AURORA_ENABLE_RMLUI
  if (rmlui::is_initialized()) {
    const int64_t shownAtNs = g_uiShownAtNs.exchange(0, std::memory_order_relaxed);
    // [MP6] Not into a frame that is never shown: its UI passes are dropped
    // with the rest of its tail (gfx drop_hidden_tail), and the recording kept
    // for reuse would then name a texture nothing drew.
    if (!skipPresent && (!uiExternal || g_uiRecordNext || g_uiRecordEvery.load(std::memory_order_relaxed))) {
      // Never more than a few refreshes ahead; a wild value would jump the clock.
      const int64_t leadNs = shownAtNs != 0 ? std::clamp<int64_t>(shownAtNs - endNs, 0, 100'000'000) : 0;
      g_uiRml = rmlui::record_frame(viewport, static_cast<double>(leadNs) / 1e9);
      g_uiRecordNext = false;
    }
    rmlBindGroup = g_uiRml.bindGroup;
    rmlOverlay = g_uiRml.overlay;
    rmlFullWindow = g_uiRml.fullWindow;
    rmlBounded = g_uiRml.bounded;
    rmlBounds = {g_uiRml.bounds[0], g_uiRml.bounds[1], g_uiRml.bounds[2], g_uiRml.bounds[3]};
  }
#endif

#ifndef AURORA_PLAYER_BUILD
  std::string capturePath;
  if (!skipPresent && !holdPresent) {
    std::lock_guard lock{g_capturePathMutex};
    capturePath = std::exchange(g_capturePath, {});
  }
  if (!skipPresent && capturePath.empty()) {
    // [MP6] MP6_PRESENT_DUMP=<folder> MP6_PRESENT_DUMP_FROM=<n>
    // MP6_PRESENT_DUMP_COUNT=<count> (diagnostic): each composed frame from
    // the n-th shown one on is written to <folder>/present_<index>.mp6s, held
    // frames included, so frame-to-frame changes (a flicker) can be measured.
    static const char* folder = std::getenv("MP6_PRESENT_DUMP");
    static const long from = [] {
      const char* env = std::getenv("MP6_PRESENT_DUMP_FROM");
      return env != nullptr ? std::strtol(env, nullptr, 10) : 0L;
    }();
    static const long count = [] {
      const char* env = std::getenv("MP6_PRESENT_DUMP_COUNT");
      return env != nullptr ? std::strtol(env, nullptr, 10) : 0L;
    }();
    static long shown = 0;
    if (folder != nullptr && folder[0] != '\0' && count > 0) {
      const long index = shown++;
      if (index >= from && index < from + count) {
        capturePath = std::string(folder) + "/present_" + std::to_string(index) + (holdPresent ? "h" : "") + ".mp6s";
      }
    }
  }
#endif
  {
    static const bool boundsOff = [] {
      const char* env = std::getenv("MP6_UI_COMPOSITE_BOUNDS");
      return env != nullptr && env[0] == '0';
    }();
    if (boundsOff) rmlBounded = false;
  }
  gfx::end_frame([rmlBindGroup = std::move(rmlBindGroup), rmlOverlay, rmlFullWindow, rmlBounded, rmlBounds, viewport,
                  skipPresent, holdPresent,
#ifndef AURORA_PLAYER_BUILD
                  endSeq, endNs, upscaleParams, countPresent, capturePath = std::move(capturePath),
#else
                  endSeq, endNs, upscaleParams, countPresent,
#endif
                  imguiDrawData = std::move(imguiDrawData)](wgpu::CommandEncoder& encoder) {
    // Presented or not, the frame has left the worker when this returns.
    struct PendingPresent {
      bool counted;
      ~PendingPresent() {
        if (counted) g_presentPending.fetch_sub(1, std::memory_order_relaxed);
      }
    } pendingPresent{countPresent};
    const auto frameOutput = gfx::worker_frame_output();
    const bool showOutput = !skipPresent && gfx::frame_output_allows_present(frameOutput);
    // [MP6] The upscaler may submit the frame's passes and hand back a fresh
    // encoder; its image then stands in for the EFB in the present below.
    webgpu::set_present_override(showOutput ? gfx::upscale::evaluate(encoder, upscaleParams, viewport) : nullptr,
                                 upscaleParams.fsr1);
#ifndef AURORA_PLAYER_BUILD
    webgpu::capture_debug_present_source(encoder);
#endif
    // Bloom reads the upscaled image, at the size it is presented.
    if (showOutput) {
      webgpu::prepare_present_post(encoder);
    }
    wgpu::Texture currentTexture;
    wgpu::TextureView currentView;
#ifndef AURORA_PLAYER_BUILD
    wgpu::Texture captureTexture;
    wgpu::Texture captureTextureAb;
    const char* captureAbSuffix = ".ab";
#endif
    auto surfaceStatus = wgpu::SurfaceGetCurrentTextureStatus::Error;
    if (showOutput) {
      if (holdPresent) {
        held_frame_target(currentTexture, currentView);
      } else if (window::SurfaceLock surfaceLock; window::is_presentable() && g_surface) {
        ZoneScopedN("Acquire texture");
        wgpu::SurfaceTexture surfaceTexture;
#ifndef AURORA_PLAYER_BUILD
        const int64_t acquireStartNs = steady_ns();
#endif
        g_surface.GetCurrentTexture(&surfaceTexture);
        surfaceStatus = surfaceTexture.status;
#ifndef AURORA_PLAYER_BUILD
        g_workerAcquireStartNs = acquireStartNs;
        g_workerAcquireEndNs = steady_ns();
        note_acquire(g_workerAcquireEndNs - acquireStartNs, surfaceStatus);
#endif
        if (surfaceStatus == wgpu::SurfaceGetCurrentTextureStatus::SuccessOptimal ||
            surfaceStatus == wgpu::SurfaceGetCurrentTextureStatus::SuccessSuboptimal) {
          currentTexture = std::move(surfaceTexture.texture);
          currentView = currentTexture.CreateView();
        }
      }
    }

    const bool canPresent = currentTexture && currentView;
    if (canPresent) {
      // [MP6] HDR: compose in the usual format, then convert into the surface.
      const bool hdr = webgpu::hdr_active() &&
                       currentTexture.GetFormat() != webgpu::g_graphicsConfig.surfaceConfiguration.format;
      wgpu::TextureView surfaceView;
      if (hdr) {
        surfaceView = std::move(currentView);
        currentView = webgpu::hdr_compose_target().view;
      }
      wgpu::BindGroup presentBindGroup;
      const bool directResample = (!rmlBindGroup || rmlOverlay) && webgpu::can_resample_present_direct(viewport);
      if (rmlBindGroup && !rmlOverlay) {
        presentBindGroup = rmlBindGroup;
      } else if (!directResample) {
        const auto& resampledSource = webgpu::resample_present_source(encoder, viewport);
        presentBindGroup = webgpu::create_copy_bind_group(resampledSource);
      }
      const auto compose = [&](const wgpu::TextureView& target, bool timed) {
        const std::array attachments{
            wgpu::RenderPassColorAttachment{
                .view = target,
                .loadOp = wgpu::LoadOp::Clear,
                .storeOp = wgpu::StoreOp::Store,
            },
        };
        wgpu::RenderPassDescriptor renderPassDescriptor{
            .label = "EFB copy render pass",
            .colorAttachmentCount = attachments.size(),
            .colorAttachments = attachments.data(),
        };
        if (timed) {
          renderPassDescriptor.timestampWrites = webgpu::gpu_prof::pass_writes("Present + touch UI");
        }
        const auto pass = encoder.BeginRenderPass(&renderPassDescriptor);
        // Copy EFB -> XFB (swapchain)
        set_present_viewport(pass, viewport, webgpu::g_graphicsConfig.surfaceConfiguration.width,
                             webgpu::g_graphicsConfig.surfaceConfiguration.height);
        if (directResample) {
          // Same resampling/FXAA shader, directly into the surface. Avoid a
          // full-size intermediate store/load before the UI is composited.
          webgpu::draw_resampled_present(pass, viewport);
        } else {
          pass.SetPipeline(webgpu::g_CopyPipeline);
          pass.SetBindGroup(0, presentBindGroup, 0, nullptr);
          gfx::draw(pass, 3);
        }
        if (rmlBindGroup && rmlOverlay && !(rmlBounded && (rmlBounds[2] == 0 || rmlBounds[3] == 0))) {
          const uint32_t surfaceWidth = webgpu::g_graphicsConfig.surfaceConfiguration.width;
          const uint32_t surfaceHeight = webgpu::g_graphicsConfig.surfaceConfiguration.height;
          if (rmlFullWindow) {
            pass.SetViewport(0.f, 0.f, float(surfaceWidth), float(surfaceHeight), 0.f, 1.f);
            pass.SetScissorRect(0, 0, surfaceWidth, surfaceHeight);
          }
          // [MP6] The UI's texture is as large as the viewport it is blended
          // over, and mostly empty while only the overlay shows (the FPS
          // badge, a toast): blending all of it cost a tenth of a board
          // frame's GPU time. Only the rectangle the UI drew in is blended.
          bool scissored = false;
          if (rmlBounded) {
            const float left = rmlFullWindow ? 0.f : std::floor(viewport.left);
            const float top = rmlFullWindow ? 0.f : std::floor(viewport.top);
            const float x0 = std::clamp(left + float(rmlBounds[0]), 0.f, float(surfaceWidth));
            const float y0 = std::clamp(top + float(rmlBounds[1]), 0.f, float(surfaceHeight));
            const float x1 = std::clamp(left + float(rmlBounds[0] + rmlBounds[2]), 0.f, float(surfaceWidth));
            const float y1 = std::clamp(top + float(rmlBounds[1] + rmlBounds[3]), 0.f, float(surfaceHeight));
            if (x1 > x0 && y1 > y0) {
              pass.SetScissorRect(uint32_t(x0), uint32_t(y0), uint32_t(x1 - x0), uint32_t(y1 - y0));
              scissored = true;
            }
          }
          if (!rmlBounded || scissored) {
            pass.SetPipeline(rmlFullWindow ? webgpu::g_CopyWindowUiPipeline
                                           : webgpu::g_CopyPremultipliedAlphaPipeline);
            pass.SetBindGroup(0, rmlBindGroup, 0, nullptr);
            gfx::draw(pass, 3);
          }
          if (scissored) {
            pass.SetScissorRect(0, 0, surfaceWidth, surfaceHeight);
          }
        }
        // Same target and ordering: draw touch UI before storing the surface.
        // A separate load/store pass needlessly spills mobile tile memory.
        pass.SetViewport(0.f, 0.f, static_cast<float>(webgpu::g_graphicsConfig.surfaceConfiguration.width),
                         static_cast<float>(webgpu::g_graphicsConfig.surfaceConfiguration.height), 0.f, 1.f);
        imgui::render(pass, imguiDrawData);
        pass.End();
      };
      compose(currentView, true);
#ifndef AURORA_PLAYER_BUILD
      if (!capturePath.empty() && !hdr) {
        // The same passes again, into a texture that can be read back.
        const wgpu::TextureDescriptor captureDesc{
            .label = "Frame capture",
            .usage = wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::CopySrc,
            .size = {webgpu::g_graphicsConfig.surfaceConfiguration.width,
                     webgpu::g_graphicsConfig.surfaceConfiguration.height, 1},
            .format = webgpu::g_graphicsConfig.surfaceConfiguration.format,
        };
        captureTexture = g_device.CreateTexture(&captureDesc);
        compose(captureTexture.CreateView(), false);
        static const bool flatSkipAb = [] {
          const char* env = std::getenv("MP6_FXAA_FLAT_SKIP_AB");
          return env != nullptr && env[0] == '1';
        }();
        if (flatSkipAb) {
          // The same frame with the FXAA shortcut flipped (<path>.ab), to
          // compare against the capture bit for bit.
          captureTextureAb = g_device.CreateTexture(&captureDesc);
          webgpu::set_present_flat_skip_ab(true);
          compose(captureTextureAb.CreateView(), false);
          webgpu::set_present_flat_skip_ab(false);
        } else if (capturePath.find("present_") != std::string::npos) {
          // A present dump: the same frame without bloom (<path>.nb), so
          // what bloom adds to each frame can be measured on its own.
          captureTextureAb = g_device.CreateTexture(&captureDesc);
          webgpu::set_present_bloom_off_twin(true);
          compose(captureTextureAb.CreateView(), false);
          webgpu::set_present_bloom_off_twin(false);
          captureAbSuffix = ".nb";
        }
      }
#endif
      if (hdr) {
        webgpu::encode_hdr(encoder, surfaceView);
      }
    } else if (showOutput) {
      Log.info("Skipping present; window not presentable");
    }
    webgpu::gpu_prof::frame_end(encoder, endSeq);
    const wgpu::CommandBufferDescriptor cmdBufDescriptor{.label = "Redraw command buffer"};
    const auto buffer = encoder.Finish(&cmdBufDescriptor);
    {
      ZoneScopedN("Queue Submit");
      {
        const gfx::SlowCall slow{"queue submit at frame end"};
        g_queue.Submit(1, &buffer);
      }
    }
#ifndef AURORA_PLAYER_BUILD
    if (captureTexture) {
      write_frame_capture(captureTexture, capturePath);
    }
    if (captureTextureAb) {
      write_frame_capture(captureTextureAb, capturePath + captureAbSuffix);
    }
#endif
    webgpu::set_present_override(nullptr, false);
    webgpu::end_present_post();
    if (showOutput) gfx::upscale::after_submit(upscaleParams);
    webgpu::gpu_prof::after_submit();
#ifdef __EMSCRIPTEN__
#ifndef AURORA_PLAYER_BUILD
    finish_frame_timing(endSeq, 0);
#endif
    aurora_web_frame_yield(showOutput ? 0 : 1);
#endif
#ifndef AURORA_PLAYER_BUILD
    int64_t presentNs = 0;
#endif
    if (holdPresent) {
      auto& held = g_held[g_heldWrite];
      held.seq = endSeq;
      held.ready = canPresent;
#ifndef AURORA_PLAYER_BUILD
      held.timingGeneration = gfx::worker_frame_timing().generation;
#endif
      held.output = frameOutput;
      g_heldWrite ^= 1;
    } else // a held frame's present comes later (present_held_frame)
    if (canPresent && g_surface) {
      ZoneScopedN("Present");
      wgpu::ConvertibleStatus status = wgpu::Status::Error;
      {
        window::SurfaceLock surfaceLock;
        if (window::is_presentable()) {
#ifdef __EMSCRIPTEN__
          // The browser presents the canvas when control returns to the
          // event loop; wgpuSurfacePresent aborts under emdawnwebgpu.
          status = wgpu::Status::Success;
#else
#ifndef AURORA_PLAYER_BUILD
          g_workerPresentCallNs = steady_ns();
#endif
          status = g_surface.Present();
#endif
        }
      }
      if (status) {
        note_successful_present();
        gfx::frame_output_presented(frameOutput);
#ifndef AURORA_PLAYER_BUILD
        presentNs = note_present(endSeq, gfx::worker_frame_timing().generation);
#endif
        note_present_latency(endNs);
        gfx::after_present();
        if (surfaceStatus == wgpu::SurfaceGetCurrentTextureStatus::SuccessSuboptimal) {
          // Present the usable image before refreshing the surface.
          window::push_custom_event(window::CustomEvent::RefreshSurface);
        }
      } else {
        Log.warn("Surface present failed");
        webgpu::release_surface();
        g_hasPresentedFrame.store(false, std::memory_order_release);
      }
    } else if (g_surface && showOutput) {
      switch (surfaceStatus) {
      case wgpu::SurfaceGetCurrentTextureStatus::Timeout:
        Log.warn("Surface texture acquisition timed out");
        break;
      case wgpu::SurfaceGetCurrentTextureStatus::SuccessSuboptimal:
      case wgpu::SurfaceGetCurrentTextureStatus::Outdated:
        Log.info("Surface texture is {}, reconfiguring swapchain", magic_enum::enum_name(surfaceStatus));
        window::push_custom_event(window::CustomEvent::RefreshSurface);
        break;
      case wgpu::SurfaceGetCurrentTextureStatus::Lost:
        Log.warn("Surface texture is {}, releasing surface", magic_enum::enum_name(surfaceStatus));
        webgpu::release_surface();
        g_hasPresentedFrame.store(false, std::memory_order_release);
        break;
      case wgpu::SurfaceGetCurrentTextureStatus::Error:
        Log.warn("Surface texture is {}, dropping surface", magic_enum::enum_name(surfaceStatus));
        g_surface = {};
        g_hasPresentedFrame.store(false, std::memory_order_release);
        break;
      default:
        if (!window::is_presentable()) {
          webgpu::release_surface();
          g_hasPresentedFrame.store(false, std::memory_order_release);
        } else {
          Log.error("Failed to get surface texture: {}", magic_enum::enum_name(surfaceStatus));
        }
        break;
      }
    }
    gfx::after_submit();
#ifndef AURORA_PLAYER_BUILD
#ifndef __EMSCRIPTEN__
    finish_frame_timing(endSeq, presentNs);
#else
    (void)presentNs;
#endif
#endif

#ifdef TRACY_ENABLE
    const AuroraStats* frameStats = aurora_get_stats();
    TracyPlotConfig("aurora: lastVertSize", tracy::PlotFormatType::Memory, false, true, 0);
    TracyPlotConfig("aurora: lastUniformSize", tracy::PlotFormatType::Memory, false, true, 0);
    TracyPlotConfig("aurora: lastIndexSize", tracy::PlotFormatType::Memory, false, true, 0);
    TracyPlotConfig("aurora: lastStorageSize", tracy::PlotFormatType::Memory, false, true, 0);
    TracyPlotConfig("aurora: lastTextureUploadSize", tracy::PlotFormatType::Memory, false, true, 0);

    TracyPlot("aurora: queuedPipelines", static_cast<int64_t>(frameStats->queuedPipelines));
    TracyPlot("aurora: createdPipelines", static_cast<int64_t>(frameStats->createdPipelines));
    TracyPlot("aurora: drawCallCount", static_cast<int64_t>(frameStats->drawCallCount));
    TracyPlot("aurora: mergedDrawCallCount", static_cast<int64_t>(frameStats->mergedDrawCallCount));
    TracyPlot("aurora: lastVertSize", static_cast<int64_t>(frameStats->lastVertSize));
    TracyPlot("aurora: lastUniformSize", static_cast<int64_t>(frameStats->lastUniformSize));
    TracyPlot("aurora: lastIndexSize", static_cast<int64_t>(frameStats->lastIndexSize));
    TracyPlot("aurora: lastStorageSize", static_cast<int64_t>(frameStats->lastStorageSize));
    TracyPlot("aurora: lastTextureUploadSize", static_cast<int64_t>(frameStats->lastTextureUploadSize));
#endif
  }, endSeq);

#endif
}
} // namespace

#ifndef AURORA_PLAYER_BUILD
#ifdef AURORA_ENABLE_GX
uint64_t gfx::frame_timing_generation() noexcept {
  return g_frameTimingGeneration.load(std::memory_order_acquire);
}
#endif
#endif

} // namespace aurora

// C API bindings
AuroraInfo aurora_initialize(int argc, char* argv[], const AuroraConfig* config) {
  return aurora::initialize(argc, argv, *config);
}
void aurora_shutdown() { aurora::shutdown(); }
const AuroraEvent* aurora_update() { return aurora::update(); }
bool aurora_begin_frame() { return aurora::begin_frame(); }
bool aurora_begin_frame_with_output_recovery(uint64_t generation) { return aurora::begin_frame(generation); }
uint64_t aurora_frame_output_recovery_pending(void) {
#ifdef AURORA_ENABLE_GX
  return aurora::gfx::frame_output_recovery_pending();
#else
  return 0;
#endif
}
uint64_t aurora_request_frame_output_recovery(void) {
#ifdef AURORA_ENABLE_GX
  return aurora::gfx::request_frame_output_recovery();
#else
  return 0;
#endif
}
uint64_t aurora_presented_frames(void) {
#ifdef AURORA_ENABLE_GX
  return aurora::g_presentedFrames.load(std::memory_order_relaxed);
#else
  return 0;
#endif
}
#if defined(__ANDROID__) && defined(AURORA_PLAYER_BUILD)
void aurora_set_present_counting(bool enabled) {
#ifdef AURORA_ENABLE_GX
  aurora::g_countPresents.store(enabled, std::memory_order_relaxed);
#else
  (void)enabled;
#endif
}
#endif
bool aurora_has_presented_frame(void) {
#ifdef AURORA_ENABLE_GX
  return aurora::g_hasPresentedFrame.load(std::memory_order_acquire);
#else
  return false;
#endif
}
const char* aurora_begin_frame_fail_reason() { return aurora::g_beginFailReason; }
bool aurora_try_begin_frame() { return aurora::try_begin_frame(); }
bool aurora_can_present(void) { return aurora::window::is_presentable() && !aurora::window::is_paused(); }
#if !defined(__ANDROID__) || !defined(AURORA_PLAYER_BUILD)
void aurora_replay_refusals(uint32_t out[3]) { aurora::gfx::replay_refusals(out); }
#endif
void aurora_set_frames_ahead(int frames) {
#ifdef AURORA_ENABLE_GX
  aurora::gfx::set_frames_ahead(static_cast<size_t>(frames < 2 ? 2 : frames));
#else
  (void)frames;
#endif
}
int aurora_wait_replay_ready_keep(uint64_t maxWaitNs, int keep) {
#ifdef AURORA_ENABLE_GX
  static const bool keepOff = [] {
    const char* env = std::getenv("MP6_REPLAY_KEEP");
    return env != nullptr && env[0] == '0';
  }();
  if (keepOff) keep = 0;
  if (!aurora::window::is_presentable() || aurora::window::is_paused()) return -1;
  // A missing surface is recovered by the existing try_begin_frame path.
  return aurora::gfx::wait_for_replay_resources(std::chrono::nanoseconds{
      static_cast<int64_t>(std::min<uint64_t>(maxWaitNs, INT64_MAX))}, keep > 0 ? size_t(keep) : 0) ? 1 : 0;
#else
  (void)maxWaitNs;
  (void)keep;
  return 1;
#endif
}
int aurora_wait_replay_ready(uint64_t maxWaitNs) { return aurora_wait_replay_ready_keep(maxWaitNs, 0); }
bool aurora_renderer_room(int frames) {
#ifdef AURORA_ENABLE_GX
  return aurora::gfx::renderer_room(frames > 0 ? size_t(frames) : 0);
#else
  (void)frames;
  return true;
#endif
}
void aurora_end_frame() { aurora::end_frame(); }
uint64_t aurora_end_frame_seq(void) { return aurora::g_endFrameSeq.load(std::memory_order_relaxed); }
#ifndef AURORA_PLAYER_BUILD
int aurora_present_log_drain(uint64_t* seqs, int64_t* presentNs, int max) {
  aurora::g_presentLogOn.store(true, std::memory_order_relaxed);
  std::lock_guard lock{aurora::g_presentLogMutex};
  int n = 0;
  for (; n < max && n < static_cast<int>(aurora::g_presentLog.size()); ++n) {
    seqs[n] = aurora::g_presentLog[n].first;
    presentNs[n] = aurora::g_presentLog[n].second;
  }
  aurora::g_presentLog.erase(aurora::g_presentLog.begin(), aurora::g_presentLog.begin() + n);
  return n;
}
void aurora_frame_timing_capture(bool enabled) {
  if (!enabled) {
    aurora::g_frameTimingGeneration.store(0, std::memory_order_release);
  } else if (aurora::g_frameTimingGeneration.load(std::memory_order_relaxed) == 0) {
    const auto write = aurora::g_frameTimingWrite.load(std::memory_order_acquire);
    aurora::g_frameTimingRead.store(write, std::memory_order_release);
    const auto generation = ++aurora::g_frameTimingReaderGeneration;
    aurora::g_frameTimingGeneration.store(generation, std::memory_order_release);
  }
}
int aurora_frame_timing_drain_draws(AuroraFrameTiming* out, uint32_t* encodedDraws, int max) {
  if (!out || max <= 0) return 0;
  auto read = aurora::g_frameTimingRead.load(std::memory_order_relaxed);
  const auto write = aurora::g_frameTimingWrite.load(std::memory_order_acquire);
  int count = 0;
  while (read != write && count < max) {
    const auto& entry = aurora::g_frameTimings[read % aurora::g_frameTimings.size()];
    if (entry.generation == aurora::g_frameTimingReaderGeneration &&
        (encodedDraws || entry.timing.workerStartNs || entry.timing.presentNs)) {
      out[count] = entry.timing;
      if (encodedDraws) encodedDraws[count] = entry.encodedDraws;
      ++count;
    }
    ++read;
  }
  aurora::g_frameTimingRead.store(read, std::memory_order_release);
  return count;
}
int aurora_frame_timing_drain(AuroraFrameTiming* out, int max) {
  return aurora_frame_timing_drain_draws(out, nullptr, max);
}
uint64_t aurora_frame_timing_dropped(void) {
  if (aurora::g_frameTimingOverflowGeneration.load(std::memory_order_acquire) !=
      aurora::g_frameTimingReaderGeneration) return 0;
  return aurora::g_frameTimingDropped.load(std::memory_order_relaxed);
}
#endif
void aurora_hide_next_frame(void) {
#ifdef AURORA_ENABLE_GX
  aurora::gfx::hide_next_frame();
#endif
}
int aurora_frame_hidden(void) {
#ifdef AURORA_ENABLE_GX
  return aurora::gfx::recording_frame_hidden() ? 1 : 0;
#else
  return 0;
#endif
}
int aurora_hold_next_frame(void) {
#if defined(AURORA_ENABLE_GX) && !defined(__EMSCRIPTEN__)
  // HDR output is converted into the surface itself; such a frame is not held.
  if (aurora::webgpu::hdr_active()) return 0;
  aurora::gfx::hold_next_frame();
  return 1;
#else
  return 0;
#endif
}
int aurora_temporal_upscaling(void) {
#ifdef AURORA_ENABLE_GX
  return aurora::gfx::upscale::frame_temporal() ? 1 : 0;
#else
  return 0;
#endif
}
uint32_t aurora_tick_frame_read_milli(void) {
#ifdef AURORA_ENABLE_GX
  return aurora::gfx::tick_frame_read_milli();
#else
  return 0;
#endif
}
int aurora_discard_held_frame(void) {
#if defined(AURORA_ENABLE_GX) && !defined(__EMSCRIPTEN__)
  if (aurora::g_heldPending <= 0) return 0;
  --aurora::g_heldPending;
  aurora::gfx::render_worker::enqueue_work([] {
    if (auto* held = aurora::oldest_held_frame()) held->ready = false;
  });
  return 1;
#else
  return 0;
#endif
}
int aurora_present_held_frame(int64_t atNs) {
#if defined(AURORA_ENABLE_GX) && !defined(__EMSCRIPTEN__)
  if (aurora::g_heldPending <= 0) return 0;
  --aurora::g_heldPending;
  aurora::gfx::render_worker::enqueue_work([atNs] { aurora::present_held_frame(atNs); });
  return 1;
#else
  (void)atNs;
  return 0;
#endif
}
void aurora_ui_external(int on) {
#ifdef AURORA_ENABLE_GX
  aurora::g_uiExternal.store(on != 0, std::memory_order_relaxed);
#else
  (void)on;
#endif
}
void aurora_ui_new_frame(void) {
#ifdef AURORA_ENABLE_GX
  aurora::imgui::new_frame(aurora::window::get_window_size());
#endif
}
void aurora_ui_freeze(void) {
#ifdef AURORA_ENABLE_GX
  auto frozen = aurora::imgui::freeze();
  std::lock_guard lock{aurora::g_uiMutex};
  aurora::g_uiImgui = std::move(frozen);
#endif
}
void aurora_ui_record_next(void) {
#ifdef AURORA_ENABLE_GX
  aurora::g_uiRecordNext = true;
#endif
}
void aurora_ui_frame_shown_in(int64_t ns) {
#if defined(AURORA_ENABLE_GX) && AURORA_ENABLE_RMLUI
  aurora::g_uiShownAtNs.store(aurora::steady_ns() + ns, std::memory_order_relaxed);
#else
  (void)ns;
#endif
}
#ifndef AURORA_PLAYER_BUILD
void aurora_capture_next_frame(const char* path) {
#ifdef AURORA_ENABLE_GX
  std::lock_guard lock{aurora::g_capturePathMutex};
  aurora::g_capturePath = path != nullptr ? path : "";
#else
  (void)path;
#endif
}
#endif
void aurora_ui_record_every(int on) {
#ifdef AURORA_ENABLE_GX
  aurora::g_uiRecordEvery.store(on != 0, std::memory_order_relaxed);
#else
  (void)on;
#endif
}
int aurora_ui_recorded_every(void) {
#ifdef AURORA_ENABLE_GX
  return aurora::g_uiExternal.load(std::memory_order_relaxed) &&
         aurora::g_uiRecordEvery.load(std::memory_order_relaxed);
#else
  return 0;
#endif
}
int64_t aurora_present_free_ns(void) {
#ifdef AURORA_ENABLE_GX
  const int32_t pending = aurora::g_presentPending.load(std::memory_order_relaxed);
  if (pending <= 0) return 0;
  return aurora::g_presentBusyFromNs.load(std::memory_order_relaxed) +
         pending * aurora::g_presentServiceNs.load(std::memory_order_relaxed);
#else
  return 0;
#endif
}
int64_t aurora_present_latency_ns(void) {
#ifdef AURORA_ENABLE_GX
  return aurora::g_presentLatencyNs.load(std::memory_order_relaxed);
#else
  return 0;
#endif
}
AuroraBackend aurora_get_backend() { return aurora::g_config.desiredBackend; }
const AuroraBackend* aurora_get_available_backends(size_t* count) {
  if (count != nullptr) {
    *count = aurora::PreferredBackendOrder.size();
  }
  return aurora::PreferredBackendOrder.data();
}
void aurora_set_log_level(AuroraLogLevel level) { aurora::g_config.logLevel = level; }
void aurora_set_pause_on_focus_lost(bool value) { aurora::g_config.pauseOnFocusLost = value; }
void aurora_set_background_input(bool value) {
  aurora::g_config.allowJoystickBackgroundEvents = value;
  aurora::window::set_background_input(value);
}
void aurora_set_render_scale(float scale) {
#ifdef AURORA_ENABLE_GX
  const float before = aurora::webgpu::render_scale();
  aurora::webgpu::set_render_scale(scale);
  if (aurora::webgpu::render_scale() != before) {
    const auto size = aurora::window::get_window_size();
    aurora::webgpu::resize_swapchain(size.fb_width, size.fb_height, size.native_fb_width, size.native_fb_height);
  }
#else
  (void)scale;
#endif
}
void aurora_set_resampler(AuroraSampler sampler) {
#ifdef AURORA_ENABLE_GX
  aurora::webgpu::set_resampler(sampler);
#else
  (void)sampler;
#endif
}
uint32_t aurora_upscalers_supported(void) {
#ifdef AURORA_ENABLE_GX
  return aurora::gfx::upscale::supported();
#else
  return 0;
#endif
}
const char* aurora_upscaler_name(AuroraUpscaler kind) {
#ifdef AURORA_ENABLE_GX
  return aurora::gfx::upscale::name(kind);
#else
  (void)kind;
  return "";
#endif
}
void aurora_set_upscaler(AuroraUpscaler kind, AuroraUpscaleQuality quality) {
#ifdef AURORA_ENABLE_GX
  aurora::gfx::upscale::select(kind, quality);
#else
  (void)kind, (void)quality;
#endif
}
void aurora_upscaler_reset(void) {
#ifdef AURORA_ENABLE_GX
  aurora::gfx::upscale::request_reset();
#endif
}
bool aurora_rt_shadows_supported(void) {
#ifdef AURORA_ENABLE_GX
  return aurora::gfx::raytracing::lighting_capable();
#else
  return false;
#endif
}
bool aurora_rt_ao_supported(void) {
#ifdef AURORA_ENABLE_GX
  return aurora::gfx::raytracing::supported();
#else
  return false;
#endif
}
#ifdef AURORA_ENABLE_GX
namespace aurora::gx {
bool per_pixel_lighting() noexcept;
void set_per_pixel_lighting(bool enabled) noexcept;
} // namespace aurora::gx
#endif
void aurora_set_per_pixel_lighting(bool enabled) {
#ifdef AURORA_ENABLE_GX
  aurora::gx::set_per_pixel_lighting(enabled);
#else
  (void)enabled;
#endif
}
bool aurora_per_pixel_lighting(void) {
#ifdef AURORA_ENABLE_GX
  return aurora::gx::per_pixel_lighting();
#else
  return false;
#endif
}
void aurora_set_motion_vectors(int enabled) {
#ifdef AURORA_ENABLE_GX
  aurora::gfx::upscale::set_motion_wanted(enabled != 0);
#else
  (void)enabled;
#endif
}
int aurora_hdr_supported(void) {
#ifdef AURORA_ENABLE_GX
  return aurora::webgpu::hdr_supported() ? 1 : 0;
#else
  return 0;
#endif
}
void aurora_set_hdr(int enabled) {
#ifdef AURORA_ENABLE_GX
  aurora::webgpu::set_hdr(enabled != 0);
#else
  (void)enabled;
#endif
}
void aurora_set_bloom(int level) {
#ifdef AURORA_ENABLE_GX
  aurora::webgpu::post::set_bloom(level);
#else
  (void)level;
#endif
}
void aurora_set_bloom_chain(int chain) {
#ifdef AURORA_ENABLE_GX
  aurora::webgpu::post::set_bloom_chain(chain);
#else
  (void)chain;
#endif
}
void aurora_set_texture_filtering(uint32_t anisotropy, uint32_t upscale2d) {
#ifdef AURORA_ENABLE_GX
  aurora::gfx::tex_upscale::set(anisotropy, upscale2d);
#else
  (void)anisotropy, (void)upscale2d;
#endif
}
/* Anti-Aliasing P2 (aurora-patches/0017): clones aurora_set_resampler exactly
 * (impl above) -- FXAA is a post-process, so this applies live. */
void aurora_set_post_aa(AuroraPostAA mode) {
#ifdef AURORA_ENABLE_GX
  aurora::webgpu::set_post_aa(mode);
#else
  (void)mode;
#endif
}
