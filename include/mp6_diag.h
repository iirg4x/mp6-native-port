#ifndef MP6_DIAG_H
#define MP6_DIAG_H

/* Optional QA hooks. Player code keeps the random stream, game events
 * and loading operations but has no tracing backend. */

#include <stdint.h>
#include "mp6_build.h"

#ifdef __cplusplus
extern "C" {
#endif

#define mp6_trace_calls 0
#define mp6_draw_census_active() 0
#define mp6_draw_census_obj_active() 0
#define mp6_draw_census_exec_entry(layer) ((void)0)
#define mp6_gameplay_trace_tick() ((void)0)
uint32_t mp6_frand_seed_get(void);
void mp6_frand_seed_set(uint32_t seed);

/* MP6_LOAD_TRACE: game-thread loading time by kind, printed for every tick
 * that spent at least MP6_LOAD_TRACE_TICK_MS on it. */
typedef enum {
    MP6_LOAD_DVD,     /* disc file reads */
    MP6_LOAD_DECODE,  /* HuDecodeData decompression */
    MP6_LOAD_HSF,     /* native HSF model conversion */
    MP6_LOAD_SEGROUP, /* sound-effect group load */
    MP6_LOAD_STREAM,  /* music track decode at play time */
    MP6_LOAD_KIND_COUNT
} Mp6LoadKind;
#define MP6_LOAD_TRACE_TICK_MS 8
#define mp6_load_trace_begin() UINT64_C(0)
#define mp6_load_trace_end(start, kind, bytes) ((void)0)
#define mp6_load_trace_tick(tick) ((void)0)
#define mp6_mem_trace(label, tick) ((void)0)
#define mp6_test_capsule_sweep_pick(player, turn) (-1)
#define mp6_test_capsule_sweep_force(player, inventory, count) (-2)

#ifdef __cplusplus
}
#endif

#endif
