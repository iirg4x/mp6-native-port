/* Boot and tick-budget state shared by src/main_native.c and the two
 * VIWaitForRetrace implementations, plus small host services. */
#ifndef MP6_BOOT_H
#define MP6_BOOT_H

#include "mp6_build.h"
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

extern long mp6_tick_count;

#if MP6_INPUT_SCRIPTS
/* Only scripted runs have a tick budget. */
extern int mp6_max_ticks;
extern int mp6_ticks_unlimited;
#endif
#ifdef MP6_HEADLESS_BUILD
void mp6_tick_and_maybe_exit(void);
#endif

/* Advance the frame and service save requests. A nonzero result ends a
 * scripted run after the caller has shut down its renderer. */
int mp6_tick_advance(void);

/* Seed __OSBusClock/__OSCoreClock before anything converts OS ticks. */
void mp6_os_globals_init(void);

#if MP6_INPUT_SCRIPTS
/* --input-script (src/os/input_script.c, both builds): wait/press/stick plus
 * the event-bound waitev/pressuntil/period/timeout steps, advanced once per
 * tick by whichever PAD path owns the virtual controller. armed() is false
 * without a parsed script, and callers then behave exactly as unscripted. */
/* stdint types: s8/u16 are int8_t/uint16_t on every target, and some users
 * haven't seen dolphin/types.h. */
void mp6_input_script_init(const char *spec);
uint16_t mp6_input_script_advance(void);
void mp6_input_script_stick_get(int8_t *stickX, int8_t *stickY);
int mp6_input_script_armed(void);
/* Copy the running script out and back across a savestate load. */
void *mp6_input_script_latch(void);
void mp6_input_script_unlatch(void *latch);
#endif

/* Move a console window this process owns so it doesn't overlap the game
 * window (Windows). sdlWindow is an SDL_Window*. */
void mp6_bridge_post_window_init(void *sdlWindow);
/* A versioned graphics-cache directory (malloc'd; NULL is an error, not a
 * reason to fall back to the old cache). */
char *mp6_bridge_gpu_cache_path(const char *appName, const char *overrideRoot);

/* Window placement and the 4:3 resize constraint (MP6_FREE_ASPECT=1 skips the
 * constraint). The content-fit half is mp6_bridge_apply_content_aspect_policy,
 * applied later so the launcher composes against the real window. */
void mp6_bridge_window_policy_init(void *sdlWindow);

/* Fit the game's 4:3 content to the window (AuroraSetViewportPolicy). Called
 * right before GameMain() on every boot path, after the launcher, because the
 * fit also resizes what RmlUi composes against. MP6_FREE_ASPECT wins. */
void mp6_bridge_apply_content_aspect_policy(int aspectLockedCfg);

#define mp6_test_masu_type(type) (type)

/* "func+0xNN (file:line)" for a code address (dbghelp on Windows, dladdr on
 * Android). Initializes once; always NUL-terminates outBuf. */
void mp6_symbolize_addr(void *addr, char *outBuf, size_t outBufSz);


/* Bytes readable from ptr to the end of its HuMemDirectMalloc block, or 0 when
 * ptr isn't a live block base. May under-report by up to 8 bytes. */
uint32_t mp6_heap_block_data_size(const void *ptr);

/* The same check, also returning the block's heap, size and lifetime tag
 * (all outputs optional). */
int mp6_heap_block_info(const void *ptr, int32_t *heapOut,
                        uint32_t *sizeOut, uint32_t *tagOut);

/* The model allocator's u32 lifetime tag for a live low-arena block; fails
 * closed instead of truncating a pointer above 4 GB. */
uint32_t mp6_heap_pointer_tag(const void *ptr);

/* Negotiated maxTextureDimension2D (0 = unknown). Kept in host state so a
 * loaded savestate from another GPU cannot replace the current limit. */
void mp6_aurora_record_max_texture_dimension_2d(int dimension);
int mp6_aurora_queried_max_texture_dimension_2d(void);

#ifdef __cplusplus
}
#endif

#endif /* MP6_BOOT_H */
