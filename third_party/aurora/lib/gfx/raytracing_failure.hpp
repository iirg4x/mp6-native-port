#pragma once

#include "rt_helper_api.h"

#include <atomic>
#include <chrono>
#include <optional>

namespace aurora::gfx::raytracing {

[[nodiscard]] inline bool helper_terminal(PFN_mp6rt_get_status getStatus) noexcept {
  return getStatus && getStatus() == MP6RT_STATUS_TERMINAL;
}

class SubmissionRetry {
public:
  using Clock = std::chrono::steady_clock;

  // The worker updates retry state. Recording threads only read the deadline.
  bool cooling_down(std::optional<Clock::time_point> now = std::nullopt) const noexcept {
    const auto until = m_until.load(std::memory_order_acquire);
    return until != Clock::time_point{} && (now ? *now : Clock::now()) < until;
  }

  // Returns true when entering cooldown, for one diagnostic per episode.
  bool failed(Clock::time_point now) noexcept {
    if (m_count == 0) {
      m_first = now;
    }
    if (m_count < 4) {
      ++m_count;
    }
    // After cooldown, a failed probe immediately defers the next attempt.
    const bool firstCooldown = m_until.load(std::memory_order_relaxed) == Clock::time_point{};
    if (firstCooldown && (m_count < 4 || now - m_first < kCooldown)) {
      return false;
    }
    defer(now);
    return firstCooldown;
  }

  void defer(Clock::time_point now) noexcept {
    m_until.store(now + kCooldown, std::memory_order_release);
  }

  void reset() noexcept {
    m_count = 0;
    if (m_until.load(std::memory_order_relaxed) != Clock::time_point{}) {
      m_until.store({}, std::memory_order_release);
    }
  }

private:
  static constexpr auto kCooldown = std::chrono::milliseconds(500);
  std::atomic<Clock::time_point> m_until{};
  Clock::time_point m_first{};
  unsigned m_count = 0;
};

} // namespace aurora::gfx::raytracing
