#pragma once

#include <aurora/raytracing.hpp>

namespace aurora::gfx::raytracing {
void initialize();
void after_submit();
void shutdown();
bool lighting_capable() noexcept;

#ifndef AURORA_PLAYER_BUILD
struct GpuTiming {
  double accelerationNs = 0;
  double dispatchNs = 0;
  uint32_t measuredRays = 0;
  uint32_t expectedRays = 0;
};
// Worker-only. Take the result for the exact submitted frame after Dawn's
// readback map completes, which normally orders it after the DXR fence.
GpuTiming take_gpu_timing(uint64_t frameSeq) noexcept;
#endif
} // namespace aurora::gfx::raytracing
