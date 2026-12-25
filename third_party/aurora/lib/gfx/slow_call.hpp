#pragma once

#include <cstdint>

#ifndef AURORA_PLAYER_BUILD
// [MP6] Names a WebGPU call that stalls its thread: a texture upload, a
// texture creation or a queue submit normally returns in well under a
// millisecond, and one that takes 5 ms or more is a dropped frame at high
// refresh rates. One line each, at most 200 a run.
#include <atomic>
#include <chrono>
#include <cstdio>

namespace aurora::gfx {
struct SlowCall {
  const char* what;
  uint64_t amount; // bytes uploaded, texels created, or zero
  std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();

  SlowCall(const char* what, uint64_t amount = 0) : what(what), amount(amount) {}
  ~SlowCall() {
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    static std::atomic<int> reported{0};
    if (ms >= 5.0 && reported.fetch_add(1, std::memory_order_relaxed) < 200) {
      std::fprintf(stderr, "[MP6-SLOW-CALL] %s took %.1f ms (%llu)%c", what, ms,
                   static_cast<unsigned long long>(amount), 10);
    }
  }
};
} // namespace aurora::gfx
#else
namespace aurora::gfx {
// Preserve the call sites without reading the clock or retaining their labels.
struct SlowCall {
  constexpr explicit SlowCall(const char*, uint64_t = 0) noexcept {}
};
} // namespace aurora::gfx
#endif
