#pragma once

#include <stdint.h>

/* SDL_PumpEvents can refresh the physical state one tick before the matching
 * event is dispatched. A down event can rescue a tap between neutral reads,
 * but must never release a held button or replay a press already sampled. */
typedef struct AuroraButtonSample {
  uint64_t pressed;
  uint64_t reported;
} AuroraButtonSample;

static inline uint64_t aurora_sample_buttons(AuroraButtonSample* sample, uint64_t held) {
  sample->reported = held | (sample->pressed & ~sample->reported);
  sample->pressed = 0;
  return sample->reported;
}
