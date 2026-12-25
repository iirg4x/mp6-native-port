/* MP6_SHADOW_DUMP debug lever (contract in include/mp6_diag.h): Aurora
 * resolves the shadow copy on the GPU, so reading Hu3DShadow->buf on the CPU
 * gives stale memory; this dumps the resolved copy instead. Needs game/hu3d.h;
 * one TU for both builds. Its statics are carved out of savestates. */
#include "mp6_diag.h"

#include "game/hu3d.h" /* HU3D_SHADOW, extern HU3D_SHADOW *Hu3DShadow; */

#include <stdio.h>
#include <stdlib.h>

#include "mp6_host_section.h"

#if defined(MP6_HEADLESS_BUILD) || defined(__ANDROID__)

/* No-op headless (no GPU) and on Android: it's a desktop check, and the
 * Android Aurora build lacks aurora_gx_debug_dump_copy_png. */
void mp6_shadow_dump_tick(void) {}

#else

extern long mp6_tick_count;

/* Aurora debug extension, declared locally (this TU uses the decomp's
 * headers). Writes the resolved copy texture at `dest` as an 8-bit grayscale
 * PNG; returns 0 if there is no resolved copy yet or the write failed. */
extern int aurora_gx_debug_dump_copy_png(const void *dest, const char *path);

/* One dump every MP6_SHADOW_DUMP_INTERVAL ticks, up to MP6_SHADOW_DUMP_MAX
 * (a 16x dump is ~9 MB): the first ticks aren't representative, and 30 dumps
 * 3 s apart cover 90 s from the shadow's first appearance. */
#define MP6_SHADOW_DUMP_INTERVAL 180
#define MP6_SHADOW_DUMP_MAX 30

static int mp6ShadowDumpArmed = -2;   /* -2 = env not parsed yet, -1 = disabled, 1 = armed */
static int mp6ShadowDumpCount;        /* successful dumps so far, capped at MP6_SHADOW_DUMP_MAX */
static long mp6ShadowDumpLastTick = -1000000; /* far enough back that the first eligible tick always dumps */

static int mp6ShadowDumpIsArmed(void)
{
    if (mp6ShadowDumpArmed == -2) {
        const char *e = getenv("MP6_SHADOW_DUMP");
        mp6ShadowDumpArmed = (e != NULL && e[0] != '\0' && atoi(e) != 0) ? 1 : -1;
    }
    return mp6ShadowDumpArmed == 1;
}

/* Called once per tick (src/gx/aurora_bridge.c's VIWaitForRetrace,
 * right after that tick's aurora_end_frame() -- the same hook point
 * framescope.c's mp6_fs_frame_end() already uses, guaranteeing any shadow
 * copy this tick made is already resolved). Unarmed: one cached getenv()
 * and an early return, zero further cost -- see mp6_shadow_dump_h's
 * "OFF BY DEFAULT, ZERO COST UNARMED" contract. */
void mp6_shadow_dump_tick(void)
{
    char path[64];

    if (!mp6ShadowDumpIsArmed() || mp6ShadowDumpCount >= MP6_SHADOW_DUMP_MAX) {
        return;
    }
    if (Hu3DShadow == NULL || Hu3DShadow->buf == NULL) {
        return; /* no shadow map on this screen (yet) -- file select is the
                  * earliest screen that creates one, see mp6_diag.h */
    }
    if (mp6_tick_count - mp6ShadowDumpLastTick < MP6_SHADOW_DUMP_INTERVAL) {
        return; /* sampled recently enough -- see the interval/spread comment above */
    }
    mp6ShadowDumpLastTick = mp6_tick_count;

    snprintf(path, sizeof(path), "build/shadowdump_%ld.png", mp6_tick_count);
    if (aurora_gx_debug_dump_copy_png(Hu3DShadow->buf, path)) {
        mp6ShadowDumpCount++;
        printf("[SHADOWDUMP] tick=%ld dest=%p size=%d wrote %s (%d/%d)\n",
               mp6_tick_count, Hu3DShadow->buf, (int)Hu3DShadow->size, path,
               mp6ShadowDumpCount, MP6_SHADOW_DUMP_MAX);
    } else {
        printf("[SHADOWDUMP] tick=%ld dest=%p: no resolved copy yet (or PNG write failed)\n",
               mp6_tick_count, Hu3DShadow->buf);
    }
    fflush(stdout);
}

#endif /* MP6_HEADLESS_BUILD */
