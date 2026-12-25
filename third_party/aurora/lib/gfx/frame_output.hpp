#pragma once

#include <atomic>
#include <cstdint>

namespace aurora::gfx {

struct FrameOutput {
  uint64_t generation = 0;
  bool openedDuringRecovery = false;
  bool recovery = false;
  bool rejected = false;
};

// The low bit marks an unacknowledged generation. Recording and presentation
// each take one coherent snapshot, even when a failure and an open race.
class FrameOutputRecovery {
  std::atomic<uint64_t> m_state{0};

public:
  uint64_t request() noexcept {
    auto state = m_state.load(std::memory_order_acquire);
    while (!(state & 1)) {
      const auto next = state + 3;
      if (m_state.compare_exchange_weak(state, next, std::memory_order_acq_rel)) return next >> 1;
    }
    return state >> 1;
  }

  uint64_t pending() const noexcept {
    const auto state = m_state.load(std::memory_order_acquire);
    return (state & 1) ? state >> 1 : 0;
  }

  FrameOutput open(uint64_t recoveryGeneration) const noexcept {
    const auto state = m_state.load(std::memory_order_acquire);
    const auto generation = state >> 1;
    const bool pending = (state & 1) != 0;
    return {generation, pending, pending && recoveryGeneration == generation, false};
  }

  bool allows_present(const FrameOutput& output) const noexcept {
    const auto state = m_state.load(std::memory_order_acquire);
    return output.generation == (state >> 1) && !output.rejected &&
           (output.recovery || (!output.openedDuringRecovery && !(state & 1)));
  }

  void presented(const FrameOutput& output) noexcept {
    if (output.recovery && !output.rejected) {
      const auto complete = output.generation << 1;
      auto expected = complete | 1;
      m_state.compare_exchange_strong(expected, complete, std::memory_order_acq_rel);
    }
  }

  void reset() noexcept { m_state.store(0, std::memory_order_release); }
};

} // namespace aurora::gfx
