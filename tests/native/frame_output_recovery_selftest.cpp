#include "frame_output.hpp"

#include <cassert>

using aurora::gfx::FrameOutputRecovery;

int main() {
  FrameOutputRecovery output;
  const auto queued = output.open(0);
  assert(output.allows_present(queued));
  assert(!queued.recovery);
  assert(output.pending() == 0);

  auto rejected = queued;
  rejected.rejected = true;
  assert(!output.allows_present(rejected));
  const auto first = output.request();
  assert(first != 0);
  assert(output.request() == first);
  assert(!output.allows_present(queued));

  const auto openedWhilePending = output.open(0);
  assert(!output.allows_present(openedWhilePending));
  auto rejectedRecovery = output.open(first);
  assert(rejectedRecovery.recovery);
  rejectedRecovery.rejected = true;
  assert(!output.allows_present(rejectedRecovery));
  output.presented(rejectedRecovery);
  output.presented(queued);
  assert(output.pending() == first);

  const auto goodRecovery = output.open(first);
  // Texture acquisition or Present failure leaves this generation pending.
  assert(output.allows_present(goodRecovery));
  assert(output.pending() == first);
  output.presented(goodRecovery);
  assert(output.pending() == 0);
  assert(!output.allows_present(queued));
  assert(!output.allows_present(openedWhilePending));
  assert(output.allows_present(output.open(0)));
  assert(!output.open(first).recovery);

  const auto second = output.request();
  assert(second > first);
  output.presented(goodRecovery);
  assert(output.pending() == second);
  assert(!output.allows_present(output.open(first)));
  const auto nextRecovery = output.open(second);
  assert(output.allows_present(nextRecovery));
  output.presented(nextRecovery);
  assert(output.pending() == 0);
}
