#include <assert.h>
#include <stdint.h>
#include <stddef.h>
#include "mp6_build.h"

enum { AURORA_NONE, AURORA_EXIT };
typedef struct { int type; } AuroraEvent;
static const uint32_t order[] = {5, 2};
static const AuroraEvent exitEvent[] = {{AURORA_EXIT}, {AURORA_NONE}};
static int needed, registered, starts, pending, polls, menus, drawCount, ends;
static int quit, finishInMenu, closing, surfaceLost;
static int material, prepared, changeInMenu;

#ifdef MP6_TEST_WINDOWS_WARMUP
static int mp6_rt_shadows_enabled(void) { return material; }
static int aurora_rt_shadows_supported(void) { return 1; }
static void aurora_pipeline_warmup_material_target(int enabled) { assert(enabled == material); }
#endif

static void mp6_ao_register_pipeline_type(void) { registered++; }
static int aurora_pipeline_warmup_needed(void) {
    assert(registered == 1 || (registered == 2 && menus == 1 && !pending));
    return (!starts && needed) || prepared != material;
}
static uint32_t mp6_shader_warmup_scene_order(const uint32_t **scenes) {
    *scenes = order;
    return 2;
}
static void aurora_pipeline_warmup_begin(int background, const uint32_t *scenes, uint32_t count) {
    assert(background && scenes == order && count == 2);
    assert((!menus && !starts) || (menus && changeInMenu && !pending));
    prepared = material;
    starts++;
    pending = 3;
}
static int aurora_pipeline_warmup_poll(uint32_t *done, uint32_t *total) {
    polls++;
    *total = 3;
    *done = 3 - pending;
    if (!pending) return 0;
    pending--;
    return 1;
}
static int mp6_launcher_run_menu(void *window) {
    assert(window && polls == 0);
    if (needed) assert(starts == 1 && pending == 3);
    menus++;
    if (changeInMenu) material = 1;
    if (finishInMenu) pending = 0;
    return quit;
}
static const AuroraEvent *aurora_update(void) { return closing ? exitEvent : NULL; }
static int aurora_begin_frame(void) { return !surfaceLost; }
static void aurora_pipeline_warmup_draw(uint32_t done, uint32_t total) {
    assert(done < total && total == 3);
    drawCount++;
}
static void aurora_end_frame(void) { ends++; }
static void mp6_host_sleep_ns(uint64_t sleep) { assert(sleep > 0); }

/* Select the target policy after the host CRT headers. */
#ifdef MP6_TEST_WINDOWS_WARMUP
#ifndef _WIN32
#define _WIN32 1
#endif
#else
#define __ANDROID__ 1
#endif
#include "warmup.inc"

static int launch(int showMenu) {
    registered = starts = pending = polls = menus = drawCount = ends = 0;
    prepared = material = 0;
    enum Mp6ShaderWarmup mode = mp6_begin_shader_warmup(1);
    assert(mode == (needed ? MP6_WARMUP_BEFORE_PLAY : MP6_WARMUP_SKIP));
    int aborted = mp6_run_prelaunch(&needed, showMenu, mode);
    assert(menus == showMenu && drawCount == ends);
    if (!aborted) assert(pending == 0);
    return aborted;
}

int main(void) {
    assert(mp6_begin_shader_warmup(0) == MP6_WARMUP_SKIP && registered == 0);
    assert(!launch(1) && !starts && !polls);
    needed = 1;
    assert(!launch(1) && starts == 1 && drawCount == 3);
    assert(!launch(0) && starts == 1 && drawCount == 3);
    finishInMenu = 1;
    assert(!launch(1) && drawCount == 0);
    finishInMenu = 0;
    quit = 1;
    assert(launch(1) && !polls && pending == 3);
    quit = 0;
    closing = 1;
    assert(launch(1) && polls == 1 && !drawCount);
    closing = 0;
    surfaceLost = 1;
    assert(!launch(1) && !drawCount);
#ifdef MP6_TEST_WINDOWS_WARMUP
    surfaceLost = 0;
    changeInMenu = 1;
    assert(!launch(1) && starts == 2 && drawCount == 6 && prepared);
    needed = 0;
    assert(!launch(1) && starts == 1 && drawCount == 3 && prepared);
#endif
    return 0;
}
