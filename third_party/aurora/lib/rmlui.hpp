#pragma once

#include "aurora/aurora.h"
#include "webgpu/gpu.hpp"

#include <SDL3/SDL_events.h>
#include <aurora/rmlui.hpp>
#include <webgpu/webgpu_cpp.h>

namespace aurora::rmlui {

struct RecordedFrame {
  wgpu::BindGroup bindGroup;
  bool overlay = false;
  bool fullWindow = false;
  // [MP6] bounded: the UI drew only inside x, y, width, height (pixels of its
  // texture, which lies 1:1 over the composite's viewport); else anywhere.
  bool bounded = false;
  uint32_t bounds[4] = {0, 0, 0, 0};
};

void initialize(const AuroraWindowSize& size) noexcept;
void handle_event(SDL_Event& event) noexcept;
RecordedFrame record_frame(const webgpu::Viewport& presentViewport, double overlayLead = 0.) noexcept;
// [MP6] How long after now the frame about to be recorded will be shown; its
// animations are posed for that time. Zero: the frame is shown as it is built.
void shutdown() noexcept;

} // namespace aurora::rmlui
