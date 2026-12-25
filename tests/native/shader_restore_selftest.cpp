// Exercise the production warm-cache decision and dispatch with a simulated
// SQLite connection. The worker is deliberately never run between requests.
#include <cassert>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>

namespace aurora::gfx {
namespace webgpu {
static struct { uint32_t msaaSamples; } g_graphicsConfig{1};
}
namespace upscale {
static bool motion = true;
bool motion_expected() { return motion; }
}
static bool PrepareDesktopPipelines = true;
static bool g_prewarmDisabled, g_residentOnly, g_uberStatesChosen, g_uberMotion, g_dawnCacheCleared;
static bool g_hasPipelineThread = true, readable = true;
static int db, seed, serialized = 1, clears, announced, notifications;
static int *g_pipelineCacheDb = &db, *g_seedDb = &seed;
static std::string profile = "driver-1", g_warmupIdentity;
static std::optional<std::string> persisted = profile;
static struct { bool load() const { return true; } } g_warmupMaterial;
static struct { void notify_one() { ++notifications; } } g_pipelineQueueCv;
static struct { void info(const char*, const char*) {} } Log;
static std::mutex g_pipelineMutex;
static int sqlite3_threadsafe() { return serialized; }
static bool local_db_readable() { return readable; }
static auto read_meta(int*, const char*) { return persisted; }
static auto warmup_identity() { return profile; }
static void restore_boot_pipelines() { ++clears; }
static void prewarm_next_pipeline_scene(uint32_t id) { assert(clears); announced = id; }
#include "targets.inc"
static std::optional<UberTargets> g_uberSetQueued;
#include "restore.inc"
} // namespace aurora::gfx
#include "needed.inc"

int main() {
  using namespace aurora::gfx;
  const uint32_t first[] = {1, 17};
  auto queue = [&] { return restore_cached_pipelines(1, first, 2); };
  assert(aurora_pipeline_warmup_needed() && g_residentOnly);
  assert(!restore_cached_pipelines(0, first, 2));
  g_hasPipelineThread = false;
  assert(!queue());
  g_hasPipelineThread = true;
  serialized = 2;
  assert(!queue());
  serialized = 1;
  readable = false;
  assert(!queue());
  readable = true;
  assert(!notifications && !clears);
  assert(queue());
  assert(announced == 1 && notifications == 1 && g_uberStatesChosen && g_uberMotion);
  assert(g_uberSetQueued && g_uberSetQueued->motion && g_uberSetQueued->material);
  assert(g_uberSetQueued->samples == 1);
  assert(!aurora_pipeline_warmup_needed()); // Play rechecks before the worker finishes.
  assert(notifications == 1);
  profile = "driver-2";
  assert(aurora_pipeline_warmup_needed() && !g_residentOnly && !queue());
  g_dawnCacheCleared = true;
  persisted = profile;
  assert(aurora_pipeline_warmup_needed() && !g_residentOnly && !queue());
  g_dawnCacheCleared = false;
  g_uberStatesChosen = false;
  persisted.reset();
  assert(aurora_pipeline_warmup_needed() && !g_residentOnly && !queue());
  g_pipelineCacheDb = nullptr;
  assert(aurora_pipeline_warmup_needed() && !queue()); // memory-only seed path
  g_prewarmDisabled = true;
  assert(!aurora_pipeline_warmup_needed());
  g_prewarmDisabled = false;
  g_pipelineCacheDb = &db;
  persisted = profile;
  PrepareDesktopPipelines = false;
  assert(!aurora_pipeline_warmup_needed() && !queue());
  PrepareDesktopPipelines = true;
  upscale::motion = false;
  webgpu::g_graphicsConfig.msaaSamples = 4;
  assert(aurora_pipeline_warmup_needed() && restore_cached_pipelines(1, nullptr, 0));
  assert(!g_uberMotion && !g_uberSetQueued->motion && g_uberSetQueued->samples == 4);
  assert(clears == 2 && notifications == 2);
}
