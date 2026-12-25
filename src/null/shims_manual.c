/* MP6 native port -- hand-written SDK shims that need REAL behavior, not a
 * logging no-op, so they are not in src/null/shims_generated.c.
 */
#include "dolphin.h"
#include "mp6_mic.h" /* mp6_mic_host_pump, the headless VIWaitForRetrace below */
#include "mp6_shim_log.h"
#include "mp6_boot.h"
#include "mp6_ambient_occlusion.h"
#ifdef MP6_HEADLESS_BUILD
#include "dolphin/gx/GXDraw.h"
#ifdef _WIN32
#include "mp6_raytracing.h"
#include "mp6_rt_scene.h"
#endif
#endif
#include "mp6_unlocked_fps.h"
#include "mp6_widescreen.h" /* Headless has no window --
                             * fixed-native stand-ins, see below */
#include "host.h" /* mp6_host_monotonic_ns/mp6_host_wallclock (the OSGetTime
                   * timebase below) + mp6_host_rss_bytes (RSS watchdog +
                   * [LEAKHUNT]) */

#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <math.h>
#include "zlib.h"
#include "mp6_savestate.h" /* mp6_savestate_tick() -- per-tick hook below */
#include "mp6_time_rebase.h"
#include "mp6_diag.h"
#include "mp6_perf.h"
#include "mp6_decode_ahead.h"
#include "mp6_parse.h"
#include "mp6_events.h" /* OSReport tap -> the game-event bus, see OSReport below */

#if MP6_INPUT_SCRIPTS
/* Scripted runs consume the game's original OSReport messages as events.
 * Player builds inline the empty implementation in the SDK compatibility header. */
void OSReport(const char *msg, ...)
{
    /* Format into a buffer so the text can also go to the event bus: the game
         * narrates its overlay and DLL lifecycle here ("Start New OVL",
         * "Search:dll/..."), which become waitable [EVENT] lines without decomp
         * changes. Lines too long for the buffer fall back to a direct vfprintf
         * (unscanned). */
    char buf[512];
    int written;
    va_list ap;
    va_list ap2;

    va_start(ap, msg);
    va_copy(ap2, ap);
    written = vsnprintf(buf, sizeof(buf), msg, ap);
    va_end(ap);

    if (written >= 0 && (size_t)written < sizeof(buf)) {
        fputs(buf, stdout);
        mp6_event_scan_line(buf);
    } else {
        vfprintf(stdout, msg, ap2);
    }
    va_end(ap2);
    fflush(stdout);
}
#endif

/* Real hardware never returns from this. It's the actual termination step
 * at the end of src/game/fault.c's own OSPanic (see above) -- a clean,
 * distinguishable non-zero exit is more useful than either silently
 * continuing (masking the problem) or crashing unceremoniously. */
void PPCHalt(void)
{
    fprintf(stdout, "[PANIC] PPCHalt() -- game-side OSPanic (src/game/fault.c) halted the system\n");
    fflush(stdout);
    /* C15 (review): a restored process must not run static destructors over
     * restored third-party state -- an OSPanic AFTER a savestate load used
     * to die 0xC0000005 in teardown instead of exiting 1, misattributing the
     * failure. The guarded exit preserves this path's "clean, distinguishable
     * non-zero exit" contract in both cases. */
    mp6_savestate_guarded_exit(1);
}

/* OSGetTick/OSGetTime: real elapsed time at the GameCube timer rate, so the
 * game's millisecond waits resolve as on hardware. */
void mp6_os_globals_init(void)
{
    /* GameCube bus/core clocks. Left zero, OS_TIMER_CLOCK (bus / 4) would be 0
         * and every OSTicksToMilliseconds a division by zero. */
    __OSBusClock = 162000000u;
    __OSCoreClock = 486000000u;
}

static int g_timebaseInit; /* the raw counter comes from
                            * mp6_host_monotonic_ns (fixed 1e9/s timebase) */
static s64 g_rtcBaseTicks; /* ticks from 2000-01-01 00:00:00 (local) to process start */

/* Days from civil date to days-since-1970-01-01 (Howard Hinnant's
 * public-domain civil-days algorithm) -- used both to seed the RTC base
 * below and, inverted, by OSTicksToCalendarTime. */
static s64 mp6_days_from_civil(int y, int m, int d)
{
    s64 era, yoe, doy, doe;
    y -= m <= 2;
    era = (y >= 0 ? y : y - 399) / 400;
    yoe = y - era * 400;                                      /* [0, 399] */
    doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;     /* [0, 365] */
    doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;              /* [0, 146096] */
    return era * 146097 + doe - 719468;
}

static s64 mp6_os_tick64(void)
{
    if (!g_timebaseInit) {
        /* Seed the timebase from the local wall clock as the boot ROM does from the
                 * RTC: OSGetTime is ticks since 2000-01-01, and saves are stamped and shown
                 * with it (uptime would date every save 01/01/2000). Local time, like the GC
                 * RTC and Dolphin. Deltas are unaffected; s64 covers ~7,200 years. */
        Mp6DateTime lt;
        s64 secs2000;
        mp6_host_wallclock(&lt);
        secs2000 = (mp6_days_from_civil(lt.year, lt.mon, lt.day) - 10957) * 86400
                 + lt.hour * 3600 + lt.min * 60 + lt.sec; /* 10957 = days 1970-01-01 .. 2000-01-01 */
        g_rtcBaseTicks = secs2000 * MP6_OS_TIMER_HZ
                       + (s64)lt.msec * 40500
                       - (s64)mp6_os_monotonic_ticks(mp6_host_monotonic_ns());
        g_timebaseInit = 1;
    }
    /* OS_TIMER_CLOCK = OS_BUS_CLOCK / 4 = 40,500,000 Hz on real hardware. */
    return g_rtcBaseTicks + (s64)mp6_os_monotonic_ticks(mp6_host_monotonic_ns());
}

int64_t mp6_os_time_savestate_capture(void)
{
    return (int64_t)mp6_os_tick64();
}

int mp6_os_time_savestate_rebase(int64_t logicalTicks, int64_t *rtcBaseOut)
{
    /* Preserve the emulated instant captured in the file, but anchor future
     * deltas to this process's current monotonic epoch.  Do the checked
     * subtraction before savestate.c commits any live memory. */
    return mp6_os_rebased_rtc_base(logicalTicks, mp6_host_monotonic_ns(), rtcBaseOut);
}

void mp6_os_time_savestate_apply_rebase(int64_t rtcBaseTicks)
{
    /* rtcBaseTicks was proven by mp6_os_time_savestate_rebase before commit;
     * applying it is intentionally infallible. */
    g_rtcBaseTicks = (s64)rtcBaseTicks;
    g_timebaseInit = 1;
}

OSTime OSGetTime(void)
{
    MP6_LOG_ONCE("OS", "OSGetTime");
    return (OSTime)mp6_os_tick64();
}

OSTick OSGetTick(void)
{
    MP6_LOG_ONCE("OS", "OSGetTick");
    return (OSTick)mp6_os_tick64();
}

/* Real tick-to-calendar conversion (the generated stub wrote nothing, so save
 * tags showed 01/00/0000). GC SDK semantics: ticks since 2000-01-01 at
 * OS_TIMER_CLOCK, mon 0-11, wday 0 = Sunday, yday 0-based; floor division
 * for negative input. */
void OSTicksToCalendarTime(OSTime ticks, OSCalendarTime *td)
{
    static const int mdays[12] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
    s64 secs, rem, days, dsec, z, era, doe, yoe, doy, mp;
    int leap, m;

    MP6_LOG_ONCE("OS", "OSTicksToCalendarTime");
    /* split ticks -> whole seconds + sub-second remainder (floor) */
    secs = ticks / 40500000;
    rem = ticks % 40500000;
    if (rem < 0) {
        rem += 40500000;
        secs -= 1;
    }
    td->msec = (int)(rem / 40500);                     /* 40500 ticks per ms  */
    td->usec = (int)((rem % 40500) * 1000 / 40500);    /* then us within the ms */
    /* split seconds -> days + second-of-day (floor) */
    days = secs / 86400;
    dsec = secs % 86400;
    if (dsec < 0) {
        dsec += 86400;
        days -= 1;
    }
    td->hour = (int)(dsec / 3600);
    td->min = (int)((dsec % 3600) / 60);
    td->sec = (int)(dsec % 60);
    td->wday = (int)((days % 7 + 7 + 6) % 7); /* 2000-01-01 was a Saturday (6) */
    /* civil date from days since 2000-01-01 (Hinnant civil_from_days,
     * epoch-shifted: +10957 days to 1970, +719468 to era base) */
    z = days + 10957 + 719468;
    era = (z >= 0 ? z : z - 146096) / 146097;
    doe = z - era * 146097;                                        /* [0, 146096] */
    yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;   /* [0, 399]    */
    doy = doe - (365 * yoe + yoe / 4 - yoe / 100);                 /* [0, 365]    */
    mp = (5 * doy + 2) / 153;                                      /* [0, 11]     */
    td->mday = (int)(doy - (153 * mp + 2) / 5 + 1);                /* [1, 31]     */
    m = (int)(mp + (mp < 10 ? 3 : -9));                            /* [1, 12]     */
    td->year = (int)(yoe + era * 400) + (m <= 2);
    td->mon = m - 1;                                               /* [0, 11]     */
    /* day-of-year from the civil date */
    leap = (td->year % 4 == 0 && td->year % 100 != 0) || td->year % 400 == 0;
    td->yday = td->mday - 1;
    for (m = 0; m < td->mon; m++) {
        td->yday += mdays[m];
    }
    if (td->mon > 1 && leap) {
        td->yday += 1; /* past February in a leap year */
    }
}

long mp6_tick_count = 0;
#if MP6_INPUT_SCRIPTS
int mp6_max_ticks = 60;
int mp6_ticks_unlimited = 0;
#endif


#ifdef MP6_HEADLESS_BUILD
/* GXLoadPosMtxImm is unconditionally renamed to this host bridge name by
 * dolphin_compat.h so the windowed build can record retained-frame identity.
 * A clean public tree intentionally does not synchronize generated shims, so
 * headless needs a source-owned strong fallback that cannot go stale when the
 * rename is introduced. Aurora provides the real forwarding bridge instead. */
void mp6_GXLoadPosMtxImm(const void *mtx, u32 id)
{
    (void)mtx;
    (void)id;
    MP6_LOG_ONCE("GX", "mp6_GXLoadPosMtxImm");
}

/* Headless MP6_AUTO_START_TICKS: a strong PADRead with the windowed build's
 * tick-scheduled START (the savestate gate runs headless). Unset, it behaves
 * exactly like the weak stub. */
static int g_hlAutoStartTicks[MP6_SS_AUTO_START_MAX];
static int g_hlAutoStartCount = -1; /* -1 = not yet parsed */

/* This tick's scripted PAD state (src/os/input_script.c), latched by
 * VIWaitForRetrace() below and consumed by PADRead above. Two statics rather
 * than a direct call from PADRead because the engine must advance exactly
 * once per tick and PADRead is not a once-per-tick function. */
static u16 g_hlScriptButtons;
static s8 g_hlScriptStickX;
static s8 g_hlScriptStickY;

u32 PADRead(PADStatus *status)
{
    MP6_LOG_ONCE("PAD", "PADRead");
    if (g_hlAutoStartCount < 0) {
        const char *env = getenv("MP6_AUTO_START_TICKS");
        g_hlAutoStartCount = 0;
        if (env) {
            const char *p = env;
            int invalid = 0;
            while (*p && g_hlAutoStartCount < (int)(sizeof(g_hlAutoStartTicks) / sizeof(g_hlAutoStartTicks[0]))) {
                const char *start;
                uint32_t value;
                while (*p == ',' || *p == ' ') p++;
                if (*p == '\0') break;
                start = p;
                while (*p && *p != ',' && *p != ' ') p++;
                if (!mp6_parse_u32_span(start, (size_t)(p - start), 0, INT_MAX, &value)) {
                    fprintf(stderr, "[MP6-INPUT] invalid MP6_AUTO_START_TICKS token -- schedule disabled\n");
                    g_hlAutoStartCount = 0;
                    invalid = 1;
                    break;
                }
                g_hlAutoStartTicks[g_hlAutoStartCount++] = (int)value;
            }
            while (*p == ',' || *p == ' ') p++;
            if (!invalid && *p != '\0') {
                fprintf(stderr, "[MP6-INPUT] MP6_AUTO_START_TICKS exceeds %d entries -- schedule disabled\n",
                        MP6_SS_AUTO_START_MAX);
                g_hlAutoStartCount = 0;
            }
            if (g_hlAutoStartCount > 0) {
                printf("[MP6-INPUT] MP6_AUTO_START_TICKS active (headless), %d scheduled press(es)\n",
                       g_hlAutoStartCount);
                fflush(stdout);
            }
        }
    }
    if ((g_hlAutoStartCount > 0 || mp6_input_script_armed()) && status != NULL) {
        int i, due = 0;
        for (i = 0; i < g_hlAutoStartCount; i++) {
            if ((long)g_hlAutoStartTicks[i] == mp6_tick_count) {
                due = 1;
                break;
            }
        }
        /* A stable released-baseline every tick (not just due ones) so
         * game/pad.c's PADButtonDown edge detector sees clean 0->1->0
         * transitions; the weak stub left the buffer untouched, which is
         * fine only when nothing ever injects. */
        memset(&status[0], 0, sizeof(status[0]));
        if (due) {
            status[0].button = PAD_BUTTON_START;
            printf("[MP6-INPUT] auto-injecting PAD_BUTTON_START at tick %ld (headless)\n", mp6_tick_count);
            fflush(stdout);
        }
        /* Scripted buttons, advanced once per tick by VIWaitForRetrace (not here:
                 * game/sreset.c also calls PADRead). */
        status[0].button |= g_hlScriptButtons;
        if (g_hlScriptStickX != 0 || g_hlScriptStickY != 0) {
            status[0].stickX = g_hlScriptStickX;
            status[0].stickY = g_hlScriptStickY;
        }
    }
    return 0;
}

/* No renderer, so no pipelines to prewarm (src/os/dll_bridge.c names each
 * scene as it loads for Aurora's unified pipeline cache). */
void aurora_set_pipeline_scene(uint32_t scene)
{
    (void)scene;
}

void aurora_prewarm_pipeline_scene(uint32_t scene)
{
    (void)scene;
}

/* No postprocessing pass in the null renderer. */
int mp6_trail_merge_enabled(void) { return 0; }

#ifdef _WIN32
/* Windows shares the game objects between graphical and headless links.
 * The null backend has no raytracing scene, camera coverage, or lighting. */
int mp6_ao_camera_tracking(void) { return 0; }
int mp6_rt_active(void) { return 0; }
int mp6_rt_replace_authored_shadow(void) { return 0; }
void mp6_rt_scene_end_world_shadow(int model) { (void)model; }
void mp6_rt_scene_capture_shadow_grid(int model, const float matrix[3][4], const void *points,
                                      int rows, int columns, uint8_t intensity, const char *name)
{
    (void)model; (void)matrix; (void)points; (void)rows; (void)columns;
    (void)intensity; (void)name;
}
void mp6_rt_scene_shadow_frame_begin(void) {}
void mp6_rt_scene_shadow_model(int model) { (void)model; }
int mp6_rt_camera_before_install(int camera) { (void)camera; return 0; }
int mp6_rt_foreground_hook_begin(int camera) { (void)camera; return 0; }
int mp6_rt_foreground_hook_is_open(int camera) { (void)camera; return 0; }
void mp6_rt_foreground_hook_end(int camera) { (void)camera; }
int mp6_rt_lighting_active(void) { return 0; }
void mp6_fs_GXCopyProjectedScene(void *destination) { (void)destination; }
#endif

/* No texture cache either (src/os/heap_index.c reports freed game memory). */
void aurora_texture_sources_released(const void *begin, const void *end)
{
    (void)begin;
    (void)end;
}
void aurora_texture_fingerprint_forget(const void *begin, const void *end)
{
    (void)begin;
    (void)end;
}
#endif /* MP6_HEADLESS_BUILD */

#ifdef MP6_HEADLESS_BUILD
void mp6_shims_savestate_capture_host_config(Mp6SsShimHostConfig *out)
{
    if (out == NULL) return;
    memset(out, 0, sizeof(*out));
    memcpy(out->autoStartTicks, g_hlAutoStartTicks, sizeof(g_hlAutoStartTicks));
    out->autoStartCount = g_hlAutoStartCount;
}

void mp6_shims_savestate_apply_host_config(const Mp6SsShimHostConfig *in)
{
    if (in == NULL) return;
    memcpy(g_hlAutoStartTicks, in->autoStartTicks, sizeof(g_hlAutoStartTicks));
    g_hlAutoStartCount = (in->autoStartCount >= -1 &&
                          in->autoStartCount <= MP6_SS_AUTO_START_MAX)
                             ? in->autoStartCount : -1;
}
#endif

int mp6_tick_advance(void)
{
    mp6_tick_count++;
    mp6_load_trace_tick(mp6_tick_count - 1); /* MP6_LOAD_TRACE: the tick that just ended */
    mp6_decode_ahead_tick();
    /* The player still services quick saves and console resets here. */
    mp6_savestate_tick();
    mp6_gameplay_trace_tick(); /* MP6_GAMEPLAY_TRACE (mp6_diag.h) */
    mp6_perf_tick(mp6_tick_count - 1); /* MP6_PERF (mp6_perf.h) */
#if MP6_INPUT_SCRIPTS
    return !mp6_ticks_unlimited && mp6_tick_count >= mp6_max_ticks;
#else
    return 0;
#endif
}

#ifdef MP6_HEADLESS_BUILD
void mp6_tick_and_maybe_exit(void)
{
    if (mp6_tick_advance()) {
        printf("[BOOT] reached %ld VIWaitForRetrace ticks (limit %d) -- exiting 0\n",
               mp6_tick_count, mp6_max_ticks);
        fflush(stdout);
        exit(0);
    }
}

/* Headless only: the windowed build gets VI* from aurora_bridge.c and GXInit
 * from Aurora. */

/* Headless has neither a renderer nor interpolated presentation frames.
 * Keep renderer feature probes disabled and accept the Aurora extension as
 * a no-op so common game sources can link without enabling graphics work. */
unsigned mp6_coverage_depth_samples(void)
{
    return 0;
}

void GX2SetPolygonOffset(f32 frontOffset, f32 frontScale,
                         f32 backOffset, f32 backScale, f32 clamp)
{
    (void)frontOffset;
    (void)frontScale;
    (void)backOffset;
    (void)backScale;
    (void)clamp;
}

/* No renderer: the MP6_GPU_DRAW_TIMES draw tags are never written. */
int GX2DrawTagsEnabled(void)
{
    return 0;
}

void GX2SetDrawTag(unsigned int tag)
{
    (void)tag;
}

int mp6_unlocked_fps_enabled(void)
{
    return 0;
}

int mp6_tick_interpolation_possible(void)
{
    return 0;
}

void VIInit(void)
{
    MP6_LOG_ONCE("VI", "VIInit");
}

/* Store and fire the retrace callbacks like real VI: game/pad.c reads the pads
 * only from its post-retrace callback, so headless input was dead without
 * this. */
static VIRetraceCallback g_hlPreRetraceCB;
static VIRetraceCallback g_hlPostRetraceCB;

VIRetraceCallback VISetPreRetraceCallback(VIRetraceCallback callback)
{
    VIRetraceCallback prev = g_hlPreRetraceCB;
    MP6_LOG_ONCE("VI", "VISetPreRetraceCallback");
    g_hlPreRetraceCB = callback;
    return prev;
}

VIRetraceCallback VISetPostRetraceCallback(VIRetraceCallback callback)
{
    VIRetraceCallback prev = g_hlPostRetraceCB;
    MP6_LOG_ONCE("VI", "VISetPostRetraceCallback");
    g_hlPostRetraceCB = callback;
    return prev;
}

void VIWaitForRetrace(void)
{
    MP6_LOG_ONCE("VI", "VIWaitForRetrace");
    /* One advance per tick, BEFORE the post-retrace callback fires -- the
     * same order src/gx/aurora_bridge.c uses (refresh the virtual pad
     * status, then let game/pad.c's PadReadVSync sample it). Costs one
     * predicate when no --input-script is armed, and touches nothing, so the
     * unscripted headless boot log stays byte-identical. */
    if (mp6_input_script_armed()) {
        g_hlScriptButtons = mp6_input_script_advance();
        mp6_input_script_stick_get(&g_hlScriptStickX, &g_hlScriptStickY);
    }
    if (g_hlPreRetraceCB) {
        g_hlPreRetraceCB((u32)mp6_tick_count);
    }
    mp6_mic_host_pump(); /* the GameCube Mic's backend (MP6_MIC_SCRIPT here) */
    if (g_hlPostRetraceCB) {
        g_hlPostRetraceCB((u32)mp6_tick_count);
    }
    mp6_tick_and_maybe_exit();
}

u32 VIGetRetraceCount(void)
{
    MP6_LOG_ONCE("VI", "VIGetRetraceCount");
    return (u32)mp6_tick_count;
}

u32 VIGetNextField(void)
{
    MP6_LOG_ONCE("VI", "VIGetNextField");
    return (u32)(mp6_tick_count & 1);
}

/* Headless widescreen accessors: always off and native size, so game/init.c's
 * apply_render_width call is a no-op here. */
void mp6_widescreen_set_enabled(int enabled)
{
    (void)enabled; /* never called in this build; kept only so any future
                    * headless-side caller links cleanly rather than
                    * silently doing nothing forever by omission. */
}

int mp6_widescreen_enabled(void)
{
    return 0;
}

int mp6_widescreen_render_width(void)
{
    return 640;
}

float mp6_widescreen_scale_factor(void)
{
    return 1.0f;
}

float mp6_widescreen_half_width_delta(void)
{
    return 0.0f;
}

/* GXInit -- needs to hand back a plausible non-null GXFifoObj* (game/
 * init.c stores it and passes it straight to other now-no-op GX calls;
 * nothing dereferences its innards meaningfully in headless mode). */
static GXFifoObj g_mp6FakeFifo;

GXFifoObj *GXInit(void *base, u32 size)
{
    MP6_LOG_ONCE("GX", "GXInit");
    (void)base;
    (void)size;
    memset(&g_mp6FakeFifo, 0, sizeof(g_mp6FakeFifo));
    return &g_mp6FakeFifo;
}
#endif /* MP6_HEADLESS_BUILD */

/* THPInit = FALSE: no THP codec in this build. THPSimpleInit then never
 * initializes and every THPSimpleOpen fails without I/O. game/thpmain.c's
 * THPTestProc retries forever if something opens a movie here. */
BOOL THPInit(void)
{
    MP6_LOG_ONCE("THP", "THPInit");
    return FALSE;
}

/* AR/ARQ: ARAM as a synchronous DMA into a host buffer; the callback fires at
 * once. The init and size calls are bookkeeping only. */
#define MP6_FAKE_ARAM_SIZE (16u * 1024u * 1024u)

BOOL ARCheckInit(void)
{
    MP6_LOG_ONCE("AR", "ARCheckInit");
    return TRUE; /* always "already initialized" -- ARInit/ARQInit below are no-ops anyway */
}

u32 ARInit(u32 *stack_index_addr, u32 num_entries)
{
    MP6_LOG_ONCE("AR", "ARInit");
    (void)stack_index_addr;
    (void)num_entries;
    return 0;
}

u32 ARGetSize(void)
{
    MP6_LOG_ONCE("AR", "ARGetSize");
    return MP6_FAKE_ARAM_SIZE;
}

void ARQInit(void)
{
    MP6_LOG_ONCE("AR", "ARQInit");
}

/* ARAM's real backing storage -- see this function's own comment below
 * for why a pure no-op is not an option here: real DVD data flows
 * through game/armem.c's ARAM-cache path, and dropping it silently
 * corrupts the game's own sprite/font reads. */
static u8 *g_fakeAram;

static u8 *mp6_aram_buf(void)
{
    if (!g_fakeAram) {
        g_fakeAram = (u8 *)calloc(1, MP6_FAKE_ARAM_SIZE);
    }
    return g_fakeAram;
}

/* ARAM contents are game data on the C heap, so savestates capture them as
 * their own region: game/armem.c's residency table is restored and would
 * otherwise claim assets are cached that this buffer never received. Forces
 * the allocation so every capture has the same regions. */
void *mp6_aram_savestate_buffer(size_t *sizeOut)
{
    u8 *buf = mp6_aram_buf();
    if (sizeOut) {
        *sizeOut = (size_t)MP6_FAKE_ARAM_SIZE;
    }
    return buf;
}

/* Post-restore: the image .bss restore just overwrote g_fakeAram with the
 * CAPTURING process's heap pointer. Put this process's own buffer back.
 * (The bytes themselves were already copied into it by the commit loop's
 * MP6_SS_REGION_ARAM branch, which is why this only has to fix the pointer.)
 * Safe if ARAM was never touched: mp6_aram_buf() allocates on demand. */
void mp6_aram_savestate_rehydrate(void *liveBuf)
{
    /* Adopt the buffer the restore copied into (latched before g_fakeAram itself
         * was overwritten); a fresh one would lose the restored contents. */
    if (liveBuf != NULL) {
        g_fakeAram = (u8 *)liveBuf;
        return;
    }
    g_fakeAram = NULL;      /* no latched buffer -- drop the foreign pointer */
    (void)mp6_aram_buf();   /* and let this process allocate its own */
}

/* game/armem.c caches window/font/icon sprites by storing them in ARAM and
 * loading them back, so a no-op DMA returned uninitialized memory (it crashed
 * in HuSprAnimRead). The transfer is a real memcpy; AMEM_PTR is an offset into
 * ARAM from HU_AMEM_BASE, as on hardware. */
/* aurora/aurora.h (GXTexture.cpp); stubbed below in headless builds. */
void aurora_texture_fingerprint_forget(const void *begin, const void *end);

void ARQPostRequest(ARQRequest *request, u32 owner, u32 type, u32 priority, u32 source, u32 dest, u32 length, ARQCallback callback)
{
    MP6_LOG_ONCE("AR", "ARQPostRequest");
    (void)owner;
    (void)priority;
    {
        u8 *aram = mp6_aram_buf();
        if (!aram) {
            fprintf(stderr, "[WARN] ARQPostRequest: couldn't allocate the %u-byte fake ARAM buffer\n",
                    (unsigned)MP6_FAKE_ARAM_SIZE);
        } else if (type == ARQ_TYPE_MRAM_TO_ARAM
                   && (uint64_t)dest + (uint64_t)length <= (uint64_t)MP6_FAKE_ARAM_SIZE) {
            memcpy(aram + dest, (const void *)(uintptr_t)source, length);
            /* Archives the game keeps in ARAM get decoded while they wait. */
            mp6_decode_ahead_copy(aram + dest, (const void *)(uintptr_t)source, length, 1);
        } else if (type == ARQ_TYPE_ARAM_TO_MRAM
                   && (uint64_t)source + (uint64_t)length <= (uint64_t)MP6_FAKE_ARAM_SIZE) {
            memcpy((void *)(uintptr_t)dest, aram + source, length);
            aurora_texture_fingerprint_forget((void *)(uintptr_t)dest,
                                              (const u8 *)(uintptr_t)dest + length);
            mp6_decode_ahead_copy((void *)(uintptr_t)dest, aram + source, length, 0);
        } else {
            fprintf(stderr,
                    "[WARN] ARQPostRequest: type=%u source=%#x dest=%#x length=%u out of the fake "
                    "%u-byte ARAM's bounds -- dropping this transfer\n",
                    type, source, dest, length, (unsigned)MP6_FAKE_ARAM_SIZE);
        }
    }
    if (callback) callback((u32)(uintptr_t)request);
}

/* OS internals the headers declare extern; nothing here needs them populated. */
OSThread *__OSCurrentThread;
OSThreadQueue __OSActiveThreadQueue;
volatile OSContext *__OSFPUContext;

/* game/mic.c touches this FPSCR shadow with no declaration anywhere. */
u32 __OSFpscrEnableBits;

/* Functions called with no declaration in the decomp:
 *   __frsqrte: the PPC reciprocal square root estimate, used by a hand-inlined
 *     Newton-Raphson sqrtf in fileseldll/filename.c; an exact value only
 *     makes the refinement redundant.
 *   gsapi_EngineGetParam: the speech engine, in src/mic/mic_engine.c. */
double __frsqrte(double x)
{
    MP6_LOG_ONCE("CACHE", "__frsqrte");
    return (x > 0.0) ? (1.0 / sqrt(x)) : 0.0;
}

/* Same story as __frsqrte, but for PPC's "absolute value" instruction --
 * src/game/gamemes.c has its own hand-inlined `extern inline double
 * fabs(double x) { return __fabs(x); }` (again for original-binary
 * float-pooling fidelity, per that file's own comment) with no clang
 * equivalent for the intrinsic. A real fabs is just a sign-bit clear. */
double __fabs(double x)
{
    MP6_LOG_ONCE("CACHE", "__fabs");
    return fabs(x);
}

/* game/mapspace.c #undefs the HuSetVecF macro and calls it as a function. */
void HuSetVecF(Vec *vec, float x, float y, float z)
{
    vec->x = x;
    vec->y = y;
    vec->z = z;
}

/* zlib comes from the zlib-ng build Aurora already fetches (compat mode,
 * z_stream matches the decomp's zlib.h), linked into both builds. */

/* GXRenderModeObj objects the game takes the address of. Plausible 640x480
 * values for those it reads, zero for the rest. Aurora defines three of them
 * (NTSC/PAL/MPAL 480/528 interlaced), so those are headless-only here. */
#define MP6_STD_MODE_INIT { 0, 640, 480, 480, 0, 0, 640, 480, 0, 0, 0, {{0}}, {0} }

GXRenderModeObj GXNtsc240Ds;
GXRenderModeObj GXNtsc240DsAa;
GXRenderModeObj GXNtsc240Int;
GXRenderModeObj GXNtsc240IntAa;
#ifdef MP6_HEADLESS_BUILD
GXRenderModeObj GXNtsc480IntDf = MP6_STD_MODE_INIT;
#endif
GXRenderModeObj GXNtsc480Int;
GXRenderModeObj GXNtsc480IntAa;
GXRenderModeObj GXNtsc480Prog = MP6_STD_MODE_INIT;
GXRenderModeObj GXNtsc480ProgAa;
GXRenderModeObj GXMpal240Ds;
GXRenderModeObj GXMpal240DsAa;
GXRenderModeObj GXMpal240Int;
GXRenderModeObj GXMpal240IntAa;
#ifdef MP6_HEADLESS_BUILD
GXRenderModeObj GXMpal480IntDf = MP6_STD_MODE_INIT;
#endif
GXRenderModeObj GXMpal480Int;
GXRenderModeObj GXMpal480IntAa;
GXRenderModeObj GXPal264Ds;
GXRenderModeObj GXPal264DsAa;
GXRenderModeObj GXPal264Int;
GXRenderModeObj GXPal264IntAa;
#ifdef MP6_HEADLESS_BUILD
GXRenderModeObj GXPal528IntDf = MP6_STD_MODE_INIT;
#endif
GXRenderModeObj GXPal528Int;
GXRenderModeObj GXPal524IntAa;
GXRenderModeObj GXEurgb60Hz240Ds;
GXRenderModeObj GXEurgb60Hz240DsAa;
GXRenderModeObj GXEurgb60Hz240Int;
GXRenderModeObj GXEurgb60Hz240IntAa;
GXRenderModeObj GXEurgb60Hz480IntDf;
GXRenderModeObj GXEurgb60Hz480Int;
GXRenderModeObj GXEurgb60Hz480IntAa;

/* Headless CARD: report CARD_RESULT_NOCARD, real hardware's answer for an
 * empty slot. The old stub claimed READY without filling the out-parameters,
 * so file select read a garbage sector size and showed "this card can't be
 * used". The windowed build uses Aurora's CARD backend (src/os/card_native.c),
 * so these are headless-only. */
#ifdef MP6_HEADLESS_BUILD
s32 CARDProbeEx(s32 chan, s32 *memSize, s32 *sectorSize)
{
    MP6_LOG_ONCE("CARD", "CARDProbeEx");
    (void)chan;
    if (memSize) *memSize = 0;
    if (sectorSize) *sectorSize = 0;
    return CARD_RESULT_NOCARD;
}

s32 CARDCheck(s32 chan)
{
    MP6_LOG_ONCE("CARD", "CARDCheck");
    (void)chan;
    return CARD_RESULT_NOCARD;
}

s32 CARDMount(s32 chan, void *workArea, CARDCallback detachCallback)
{
    MP6_LOG_ONCE("CARD", "CARDMount");
    (void)chan;
    (void)workArea;
    (void)detachCallback;
    return CARD_RESULT_NOCARD;
}

s32 CARDGetSectorSize(s32 chan, u32 *size)
{
    MP6_LOG_ONCE("CARD", "CARDGetSectorSize");
    (void)chan;
    if (size) *size = 0;
    return CARD_RESULT_NOCARD;
}
#endif /* MP6_HEADLESS_BUILD -- CARD no-card gates */

/* MICProbeEx/MICMount and the rest of slot B's Microphone live in
 * src/mic/mic_engine.c now (include/mp6_mic.h). With the setting off or no
 * recognizer available, MICProbeEx still answers MIC_RESULT_NOCARD, which
 * every real call site treats as "no mic plugged in". */

/* Android headless: the null backend for the renamed motor call. It logs the
 * same "PAD.PADControlMotor" line Windows does, so cross-platform log diffs
 * match. */
#if defined(__ANDROID__) && defined(MP6_HEADLESS_BUILD)
void mp6_PADControlMotor(s32 chan, u32 cmd)
{
    MP6_LOG_ONCE("PAD", "PADControlMotor");
    (void)chan;
    (void)cmd;
}
#endif

#ifdef MP6_HEADLESS_BUILD
/* Menus allocate these buffers for CPU-written previews even without a GPU.
 * Use the GX tile dimensions and the same mip-level count as the SDK. */
u32 GXGetTexBufferSize(u16 width, u16 height, u32 format, GXBool mipmap, u8 maxLod)
{
    u32 tileWidth;
    u32 tileHeight;
    u32 tileBytes = format == GX_TF_RGBA8 || format == GX_TF_Z24X8 ? 64 : 32;
    u32 bufferSize = 0;
    u32 levels = mipmap ? maxLod : 1;

    MP6_LOG_ONCE("GX", "GXGetTexBufferSize");
    switch (format) {
        case GX_TF_I4:
        case GX_TF_C4:
        case GX_TF_CMPR:
        case GX_CTF_R4:
        case GX_CTF_Z4:
            tileWidth = 8;
            tileHeight = 8;
            break;
        case GX_TF_I8:
        case GX_TF_IA4:
        case GX_TF_C8:
        case GX_TF_Z8:
        case GX_CTF_RA4:
        case GX_CTF_A8:
        case GX_CTF_R8:
        case GX_CTF_G8:
        case GX_CTF_B8:
        case GX_CTF_Z8M:
        case GX_CTF_Z8L:
            tileWidth = 8;
            tileHeight = 4;
            break;
        case GX_TF_IA8:
        case GX_TF_RGB565:
        case GX_TF_RGB5A3:
        case GX_TF_RGBA8:
        case GX_TF_C14X2:
        case GX_TF_Z16:
        case GX_TF_Z24X8:
        case GX_CTF_RA8:
        case GX_CTF_RG8:
        case GX_CTF_GB8:
        case GX_CTF_Z16L:
            tileWidth = 4;
            tileHeight = 4;
            break;
        default:
            tileWidth = 1;
            tileHeight = 1;
            break;
    }

    for (u32 level = 0; level < levels; ++level) {
        u32 tilesX = (width + tileWidth - 1) / tileWidth;
        u32 tilesY = (height + tileHeight - 1) / tileHeight;
        bufferSize += tileBytes * tilesX * tilesY;
        if (width == 1 && height == 1) {
            break;
        }
        width = width > 1 ? width / 2 : 1;
        height = height > 1 ? height / 2 : 1;
    }
    return bufferSize;
}

/* SDK calls reached by recovered overlays. These follow the generated
 * shims' weak log-once convention. */
__attribute__((weak)) void GXDrawSphere(u8 numMajor, u8 numMinor)
{
    (void)numMajor;
    (void)numMinor;
    MP6_LOG_ONCE("GX", "GXDrawSphere");
}

__attribute__((weak)) void GXDrawCylinder(u8 numEdges)
{
    (void)numEdges;
    MP6_LOG_ONCE("GX", "GXDrawCylinder");
}

__attribute__((weak)) void GXSetVtxDescv(const GXVtxDescList* list)
{
    MP6_LOG_ONCE("GX", "GXSetVtxDescv");
}

__attribute__((weak)) void GXSetVtxAttrFmtv(GXVtxFmt vtxfmt, const GXVtxAttrFmtList* list)
{
    MP6_LOG_ONCE("GX", "GXSetVtxAttrFmtv");
}

__attribute__((weak)) void GXSetLineWidth(u8 width, GXTexOffset texOffsets)
{
    MP6_LOG_ONCE("GX", "GXSetLineWidth");
}

__attribute__((weak)) void GXColor1u16(u16 clr)
{
    MP6_LOG_ONCE("GX", "GXColor1u16");
}

#endif /* MP6_HEADLESS_BUILD */

/* game/sreset.c's soft reset ends here. A hot reset reboots the console into
 * the game; the port reboots it from the power-on image at this retrace's
 * frame boundary (src/os/savestate.c), which runs before the main loop looks
 * at the reset flags again. forceMenu asks for the console's system menu. */
void OSResetSystem(int reset, u32 resetCode, BOOL forceMenu)
{
    (void)reset;
    (void)resetCode;
    mp6_savestate_request_reset(forceMenu ? 1 : 0);
}
