#ifndef AURORA_GX_FOG_H
#define AURORA_GX_FOG_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct AuroraGxFog {
  float color[4];
  float abc[3];
  uint32_t type;
} AuroraGxFog;

typedef struct AuroraGxFogRegisters {
  uint32_t bp[5];
} AuroraGxFogRegisters;

static inline int aurora_gx_same_draw_fog(const AuroraGxFogRegisters *a, const AuroraGxFogRegisters *b) {
  const uint32_t functionMask = 7u << 21;
  if (!((a->bp[3] | b->bp[3]) & functionMask)) return 1;
  for (unsigned i = 0; i < 5; ++i) {
    if (a->bp[i] != b->bp[i]) return 0;
  }
  return 1;
}

/* Recording-thread state. Observe the producer revision without draining GX.
 * Suspend/restore bracket private draws and require drained FIFO boundaries. */
uint32_t aurora_gx_fog_revision(void);
AuroraGxFog aurora_gx_suspend_fog(void);
void aurora_gx_restore_fog(uint32_t type);
AuroraGxFogRegisters aurora_gx_draw_fog_registers(void);
void aurora_gx_replay_fog_registers(const AuroraGxFogRegisters *registers);
int aurora_gx_append_fog_tint(uint32_t rgb);
uint32_t aurora_gx_dst_alpha_register(void);
uint32_t aurora_gx_alpha_update(void);

#ifdef __cplusplus
} // extern "C"

namespace aurora::gx {
inline constexpr char kFogWeight[] = R"wgsl(
fn gx_fog_weight(mode: u32, abc: vec3f, depth: f32) -> f32 {
    if (mode == 0u) { return 0.0; }
    let f = clamp(abc.x / (abc.y - depth) - abc.z, 0.0, 1.0);
    switch (mode & 7u) {
        case 2u: { return f; }
        case 4u: { return 1.0 - exp2(-8.0 * f); }
        case 5u: { return 1.0 - exp2(-8.0 * f * f); }
        case 6u: { return exp2(-8.0 * (1.0 - f)); }
        case 7u: { let g = 1.0 - f; return exp2(-8.0 * g * g); }
        default: { return 0.0; }
    }
}
)wgsl";
} // namespace aurora::gx
#endif

#endif
