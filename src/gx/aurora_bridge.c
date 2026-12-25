/* Aurora integration bridge (windowed builds only). Compiled against Aurora's
 * own dolphin headers, never the decomp's or dolphin_compat.h, so GX types here
 * are exactly what Aurora's libraries expect.
 *
 *   1. GXSetArray arity bridge: decomp calls pass 3 arguments, Aurora needs a
 *      byte size too.
 *   2. VI pacing: each VIWaitForRetrace ends the previous Aurora frame, pumps
 *      events, runs the game's retrace callbacks (PadReadVSync reads the pad)
 *      and opens the next frame.
 *   3. MTX/VEC renames: 19 PSMTX/PSVEC names Aurora only exports as C_MTX/C_VEC.
 *   4. GXBegin/GXEnd tolerance: real hardware ends a primitive by vertex count,
 *      so original code (Hu3DZClear) omits GXEnd; Aurora requires it.
 *   5. MP6_SKIP_DRAWS=lo-hi draw bisect.
 * Every other GX/VI/PAD/MTX symbol links straight to Aurora; the generated
 * shims never define those names. */
#include <aurora/aurora.h>
#include "mp6_frame_thread.h"
#include "../audio/msm_mixer.h"
#include <aurora/event.h>
#include <aurora/button_sample.h>
#include <aurora/gfx.h> /* aurora_pipeline_stats_take (MP6-PIPE lines) */
#include <aurora/gpu_timing_snapshot.h>

#include <dolphin/gx.h>
#include <dolphin/vi.h>
#include <dolphin/mtx.h>
#include <dolphin/pad.h>

#include "mp6_boot.h"
#include "mp6_shim_log.h"
#include "mp6_gxarray_registry.h"
#include "mp6_widescreen.h" /* dynamic true-widescreen support */
#include "mp6_enhancements.h" /* mp6_enh_widescreen -- the switch's one front door */
#include "mp6_shadow_quality.h"
#include "mp6_raytracing.h"
#include "mp6_savestate.h"  /* F5/F8 hotkeys -> queued, serviced at the frame boundary */
#include "mp6_mods.h" /* Mods-page Quick Party: per-tick board speed */
#include "mp6_particle_hull.h" /* mp6_particle_hull_note_anisotropy */
#include "mp6_decode_ahead.h" /* mp6_decode_ahead_idle: the web's decode-ahead */
#include "mp6_unlocked_fps.h" /* Mods-page Unlocked FPS: retained-stream frame interpolation
                               * (src/gx/frame_interp.c); hooks at the frame boundaries
                               * + the tick throttle's idle window below, all single-compare
                               * no-ops while the feature is off */
#include "mp6_frame_gate.h" /* Android: no simulation work without a presentable frame */
#include "mp6_parse.h" /* strict operational env/script numbers */
#include "mp6_events.h" /* the game-event bus the input script's waitev/pressuntil steps block on */
#include "mp6_freecam.h" /* mp6_freecam_enabled: the free camera owns WASD and the mouse */
#include "mp6_retaddr.h" /* MP6_RETURN_ADDRESS: free on the web */
#include "mp6_console.h" /* dev console: keyboard ownership, the stat sampler's hooks,
                          * and the runtime overrides for this file's own diag levers */
#include "mp6_perf.h" /* MP6_PERF: per-tick performance capture */
#include "mp6_diag_probe.h" /* mp6_fi_stats_get: the capture's in-between frame census */
#include "mp6_gpu_boost.h" /* gpu_boost= in the capture's settings line */
#include "mp6_display.h" /* the output the window is on + live present sync -- section 2b
                          * below is this seam's one implementation */
#include "host.h" /* mp6_host_monotonic_ns/mp6_host_sleep_ns/mp6_host_init
                   * -- the tick throttle's OS primitives
                   * (QPC/Sleep/timeBeginPeriod) live behind the host
                   * seam; the throttle's absolute-deadline math below is
                   * platform-independent. */

#include <stdio.h>
#ifdef __ANDROID__
#include <android/log.h> /* MP6-AO A/B lines */
#include <unistd.h> /* _exit: the clean shutdown */
#endif
#include "mp6_exit.h"
#include <stdint.h>
#include <stdlib.h>
#ifdef __EMSCRIPTEN__
#include <emscripten/heap.h>
#include <malloc.h>
#endif
#include <string.h>

#include <SDL3/SDL.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h> /* the console placement and the throttle's YieldProcessor; the only
                      * windows.h use outside src/host/ */
#else
#include <sched.h> /* sched_yield for the throttle's non-aarch64 spin fallback */
#endif /* _WIN32 */

#ifdef __EMSCRIPTEN__
#include <emscripten.h> /* emscripten_sleep: the no-frame hold in VIWaitForRetrace */
#endif

/* Savestate carve-out: host-owned statics of this TU go to the excluded
 * section. The include must come after this TU's own headers (it redirects
 * every following definition; earlier, it captured the decomp headers'
 * tentative definitions) and at preprocessor top level, never inside an #if
 * (tools/build.py's verify_host_section_sources rejects that). */
#include "mp6_host_section.h"

char *mp6_bridge_gpu_cache_path(const char *appName, const char *overrideRoot)
{
    /* Old Last Five Turns / Boo configurations can abort asynchronous shader
     * compilation on a later launch, before the repaired fade hook runs.
     * Preserve the legacy cache and use a new generation; userPath is unchanged.
     * Apply the same generation below a QA override so recovery tests exercise
     * the real selection policy, not a separate test-only branch. */
    const char suffix[] = "/gpu-cache-v3";
    char *defaultRoot = NULL;
    const char *root = overrideRoot;
    if (root == NULL || root[0] == '\0') {
        defaultRoot = SDL_GetPrefPath(NULL, appName);
        root = defaultRoot;
    }
    if (root == NULL) return NULL;
    size_t length = strlen(root);
    while (length > 0 && (root[length-1] == '/' || root[length-1] == '\\')) length--;
    if (length > SIZE_MAX - sizeof(suffix)) {
        SDL_free(defaultRoot);
        return NULL;
    }
    char *path = malloc(length + sizeof(suffix));
    if (path != NULL) {
        memcpy(path, root, length);
        memcpy(path + length, suffix, sizeof(suffix));
        if (!SDL_CreateDirectory(path)) {
            fprintf(stderr, "[BOOT] cannot create graphics cache '%s': %s\n", path, SDL_GetError());
            free(path);
            path = NULL;
        }
    }
    SDL_free(defaultRoot);
    return path;
}

/* The decomp's TARGET_PC GXTexObj is 88 bytes and Aurora writes 64, so game
 * code always hands Aurora more space than it uses. These asserts fail the
 * build if Aurora's objects ever outgrow the decomp's sizes. */
_Static_assert(sizeof(GXTexObj) == 64, "Aurora's real GXTexObj grew past decomp's oversized-but-fixed 88-byte shadow (include/dolphin/gx/GXStruct.h) -- audit game/hsfdraw.c & co.'s local GXTexObj usage for overflow");
_Static_assert(sizeof(GXTlutObj) == 40, "Aurora's real GXTlutObj changed size -- re-check tools/build.py's HEADER_CONTENT_PATCHES GXTlutObj dummy[10] shadow-header fix still matches");

/* The renderer supplies its live device limit at startup. Keep this in the
 * host-state carve-out so loading a game cannot overwrite it. */
static int g_mp6AuroraMaxTextureDimension2D;

void mp6_aurora_record_max_texture_dimension_2d(int dimension)
{
    g_mp6AuroraMaxTextureDimension2D = dimension;
}

int mp6_aurora_queried_max_texture_dimension_2d(void)
{
    return g_mp6AuroraMaxTextureDimension2D;
}

/* ---------------------------------------------------------------------
 * 1. GXSetArray arity bridge.
 * Aurora reads `size` bytes from data at end-of-frame to build a GPU buffer;
 * a guessed size can read out of bounds, and size 0 makes indexed meshes
 * vanish. The real size comes from the HSF loader's registry
 * (src/gx/gxarray_registry.c) when the pointer is known, else from the
 * learned size below. The linker has no --wrap and Aurora's archive member is
 * pulled in anyway, so dolphin_compat.h renames decomp calls to
 * mp6_GXSetArray3, defined here. le = true: arrays are native little-endian.
 * --------------------------------------------------------------------- */
/* Learned size for arrays the registry never saw (HuSpr3DDisp's sprite grid):
 * cache (data, stride) per attribute, and the next GXBegin re-binds with
 * nverts * stride when that's bigger. For HuSpr3DDisp 4*col*row >=
 * (col+1)*(row+1), so it never under-reads, and the overshoot stays inside the
 * game arena. A changed (data, stride) pair resets the size. */

/* MP6_ARRAYPROBE=1: which binds take the registry or the learned size, any
 * learned-size rebind issued while a display list is being recorded, and the
 * recording brackets. The recording flag lives here because this file wraps
 * GXBeginDisplayList/GXEndDisplayList anyway. */
static bool g_mp6InDlRecording = false;
static void *g_mp6DlRecBuf = NULL;
static bool mp6_arrayprobe_enabled(void) { return false; }

/* Dedupe table so per-frame re-binds don't flood stdout: one line per
 * distinct (attr, data, path, size) tuple ever passed to Aurora. */
typedef struct {
    GXAttr attr;
    const void *data;
    u32 size;
    u8 path; /* 0=registry 1=learned 2=zero 3=explicit span */
} MP6ArrayProbeSeen;
#define MP6_ARRAYPROBE_SEEN_MAX 4096
static MP6ArrayProbeSeen g_mp6ArrayProbeSeen[MP6_ARRAYPROBE_SEEN_MAX];
static int g_mp6ArrayProbeSeenCount = 0;

static void mp6_arrayprobe_log_setarray(GXAttr attr, const void *data, u8 stride,
                                        u8 path, u32 size)
{
    static const char *pathName[4] = { "REGISTRY", "LEARNED", "ZERO", "SPAN" };
    int i;
    if (!mp6_arrayprobe_enabled()) {
        return;
    }
    for (i = 0; i < g_mp6ArrayProbeSeenCount; i++) {
        MP6ArrayProbeSeen *s = &g_mp6ArrayProbeSeen[i];
        if (s->attr == attr && s->data == data && s->path == path && s->size == size) {
            return; /* already reported this exact bind shape */
        }
    }
    if (g_mp6ArrayProbeSeenCount < MP6_ARRAYPROBE_SEEN_MAX) {
        MP6ArrayProbeSeen *s = &g_mp6ArrayProbeSeen[g_mp6ArrayProbeSeenCount++];
        s->attr = attr;
        s->data = data;
        s->path = path;
        s->size = size;
    }
    printf("[ARRAYPROBE] SetArray attr=%d ptr=%p stride=%u path=%s size=%u inDL=%d\n",
           (int)attr, data, (unsigned)stride, pathName[path], (unsigned)size,
           g_mp6InDlRecording ? 1 : 0);
    fflush(stdout);
}

typedef struct {
    GXAttr attr;
    void  *data;
    u8     stride;
    u32    registeredSize;
    bool   used;
} MP6GxArraySlot;

#define MP6_GXARRAY_SLOT_MAX 32 /* GX_VA_MAX_ATTR is ~24 entries; generous headroom */
static MP6GxArraySlot g_gxArraySlots[MP6_GXARRAY_SLOT_MAX];
static int g_gxArraySlotCount = 0;

static MP6GxArraySlot *mp6_gx_array_slot_get(GXAttr attr)
{
    int i;
    for (i = 0; i < g_gxArraySlotCount; i++) {
        if (g_gxArraySlots[i].attr == attr) {
            return &g_gxArraySlots[i];
        }
    }
    if (g_gxArraySlotCount < MP6_GXARRAY_SLOT_MAX) {
        MP6GxArraySlot *slot = &g_gxArraySlots[g_gxArraySlotCount++];
        slot->attr = attr;
        slot->data = NULL;
        slot->stride = 0;
        slot->registeredSize = 0;
        slot->used = false;
        return slot;
    }
    /* MP6_GXARRAY_SLOT_MAX comfortably exceeds GX_VA_MAX_ATTR; should never
     * happen. Fall back to the caller treating this as untracked rather
     * than indexing out of bounds. */
    return NULL;
}

/* From mp6_GXBegin: grow any tracked array that doesn't cover this draw's
 * vertex count. Over-growing a slot another draw owns only widens a read
 * window inside the arena. */
static void mp6_gx_array_slots_grow_for_draw(u16 nverts)
{
    int i;
    /* Never rebind while a display list is recording: Aurora's GXSetArray writes
         * a LOAD_ARRAYBASE command into the current FIFO target, which is then the
         * game's list, so every replay of that batch would fetch from a sprite array
         * and the injected bytes eat the list's budget. Skipping is safe: learned
         * slots serve immediate-mode draws only, and display-list consumers rebind
         * their own arrays before each call. */
    if (g_mp6InDlRecording) {
        return;
    }
    for (i = 0; i < g_gxArraySlotCount; i++) {
        MP6GxArraySlot *slot = &g_gxArraySlots[i];
        u32 neededSize;
        GXAttrType attrType;
        if (!slot->used || slot->stride == 0 || slot->data == NULL) {
            continue;
        }
        /* Query the SDK's current descriptor, not the previous FIFO draw's
         * decoded state. Direct/disabled attributes must never revive an
         * unrelated array merely because this primitive has more vertices. */
        GXGetVtxDesc(slot->attr, &attrType);
        if (attrType != GX_INDEX8 && attrType != GX_INDEX16) continue;
        neededSize = (u32)nverts * (u32)slot->stride;
        if (neededSize > slot->registeredSize) {
            slot->registeredSize = neededSize;
            if (mp6_arrayprobe_enabled()) {
                printf("[ARRAYPROBE] GROW attr=%d ptr=%p ->%u nverts=%u\n",
                       (int)slot->attr, slot->data, (unsigned)neededSize, (unsigned)nverts);
                fflush(stdout);
            }
            GXSetArray(slot->attr, slot->data, neededSize, slot->stride, /*le=*/true);
        }
    }
}

void mp6_GXSetArray3(GXAttr attr, void *data, u8 stride)
{
    uint32_t realSize = mp6_gxarray_lookup(data);
    MP6GxArraySlot *slot = mp6_gx_array_slot_get(attr);
    /* Sprite/window arrays allocated in HuMem have a real bound too. Do not
     * infer their allocation size from a later, unrelated primitive count. */
    if (realSize == 0) realSize = mp6_heap_block_data_size(data);
    /* An authoritative bind replaces any old learned bind for this attribute.
     * Otherwise GXBegin could silently rebind the old sprite over this model. */
    if (slot != NULL) slot->used = false;
    if (realSize > 0) {
        /* Exact size from the HSF loader's registry -- authoritative. */
        MP6_LOG_ONCE("GX", "GXSetArray (real size, see mp6_gxarray_registry.h)");
        mp6_arrayprobe_log_setarray(attr, data, stride, /*path=REGISTRY*/0, realSize);
        GXSetArray(attr, data, realSize, stride, /*le=*/true);
        return;
    }
    /* Pointer not in the loader registry (non-HSF path, e.g. sprite
     * vertex arrays) -- fall back to the learned-size slot instead of a
     * flat size=0. */
    MP6_LOG_ONCE("GX", "GXSetArray (learned-size bridge, see aurora_bridge.c)");
    if (slot) {
        /* A repeated address can be a fresh stack/static buffer lifetime.
         * Treat every explicit bind as a fresh size hint. */
        slot->data = data;
        slot->stride = stride;
        slot->registeredSize = 0;
        slot->used = true;
        mp6_arrayprobe_log_setarray(attr, data, stride, /*path=LEARNED*/1, slot->registeredSize);
        GXSetArray(attr, data, slot->registeredSize, stride, /*le=*/true);
    } else {
        mp6_arrayprobe_log_setarray(attr, data, stride, /*path=ZERO*/2, 0);
        GXSetArray(attr, data, /*size=*/0, stride, /*le=*/true);
    }
}

void mp6_gxarray_bind_span(int attr, const void *data, uint32_t byteSize,
                         uint8_t stride)
{
    MP6GxArraySlot *slot = mp6_gx_array_slot_get((GXAttr)attr);
    /* Display-list replay does not pass through our GXBegin size-learning
     * hook. Embedded ray vertices and strided colours therefore need a real
     * span before replay, not a zero-byte bind or an allocation-size guess.
     * Never let a later immediate draw restore the old learned pointer. */
    if (slot != NULL) slot->used = false;
    mp6_arrayprobe_log_setarray((GXAttr)attr, data, stride, 3, byteSize);
    GXSetArray((GXAttr)attr, data, byteSize, stride, /*le=*/true);
}

/* Retained-frame interpolation identity tap.  The forced-include compatibility
 * header renames only decomp/windowed GXLoadPosMtxImm call sites to this name;
 * this TU sees Aurora's real declaration and forwards immediately after
 * recording the active Hu3D camera/model context. */
void mp6_GXLoadPosMtxImm(const void *mtx, u32 id)
{
    mp6_fi_stream_note_pos_mtx();
    GXLoadPosMtxImm((void *)mtx, id);
}

/* Display-list recording brackets: keep g_mp6InDlRecording for the array code
 * above and log brackets under MP6_ARRAYPROBE=1; otherwise plain forwards. */
void mp6_GXBeginDisplayList(void *list, u32 size)
{
    g_mp6InDlRecording = true;
    g_mp6DlRecBuf = list;
    if (mp6_arrayprobe_enabled()) {
        printf("[ARRAYPROBE] DLREC-BEGIN buf=%p size-arg=%u\n", list, (unsigned)size);
        fflush(stdout);
    }
    GXBeginDisplayList(list, size);
}

u32 mp6_GXEndDisplayList(void)
{
    u32 written = GXEndDisplayList();
    if (mp6_arrayprobe_enabled()) {
        printf("[ARRAYPROBE] DLREC-END buf=%p wrote=%u\n", g_mp6DlRecBuf, (unsigned)written);
        fflush(stdout);
    }
    g_mp6InDlRecording = false;
    g_mp6DlRecBuf = NULL;
    return written;
}

/* ---------------------------------------------------------------------
 * 2. VI frame-pacing bridge.
 * --------------------------------------------------------------------- */
static bool g_frameOpen = false;
static VIRetraceCallback g_preRetraceCB = NULL;
static VIRetraceCallback g_postRetraceCB = NULL;


/* Forward declaration -- defined in section 5 below (GXBegin/GXEnd
 * tolerance), called from VIWaitForRetrace's frame-end handling here in
 * section 2 so a primitive left open with no further GXBegin in the same
 * frame still gets closed before aurora_end_frame(), not just on the next
 * GXBegin call. See section 5's own comment for the full root-cause story. */
static void mp6_gx_close_stale_primitive(const char *context);

/* The game's double-buffer flip and display blanking: Aurora presents inside
 * aurora_end_frame, so both are no-ops. */
void VISetNextFrameBuffer(void *fb)
{
    (void)fb;
}

void VISetBlack(BOOL black)
{
    (void)black;
}

VIRetraceCallback VISetPreRetraceCallback(VIRetraceCallback cb)
{
    VIRetraceCallback old = g_preRetraceCB;
    g_preRetraceCB = cb;
    return old;
}

/* game/pad.c registers PadReadVSync here -- this IS the game's real
 * per-frame controller sample point, so firing it for real (from
 * VIWaitForRetrace below) every tick matters for input to ever reach the
 * game at all, not just for cosmetic parity with real hardware. */
VIRetraceCallback VISetPostRetraceCallback(VIRetraceCallback cb)
{
    VIRetraceCallback old = g_postRetraceCB;
    g_postRetraceCB = cb;
    return old;
}

/* Real hardware: progressive-scan/DTV detection. Aurora's own VIGetTvFormat
 * always reports NTSC; game/init.c's one call site
 * (init.c:51) already short-circuits on "VIGetTvFormat() != 2" before ever
 * consulting this, so 0 ("not DTV") is the honest, harmless answer either
 * way -- this is one of the 8 VI gaps Aurora has no definition for at all. */
u32 VIGetDTVStatus(void)
{
    MP6_LOG_ONCE("VI", "VIGetDTVStatus");
    return 0;
}

/* Shared with the --headless build's own definition of these two (see
 * src/null/shims_manual.c) -- both read the SAME mp6_tick_count this
 * file's VIWaitForRetrace below advances, so `build/mp6native.exe 600`
 * means "600 ticks" identically in both build modes. */
u32 VIGetRetraceCount(void)
{
    return (u32)mp6_tick_count;
}

u32 VIGetNextField(void)
{
    return (u32)(mp6_tick_count & 1);
}

/* ---------------------------------------------------------------------
 * 4. Keyboard-to-PAD bridge.
 * Aurora's keyboard bindings are all unset by default, so keys never reach
 * the game on their own. A PADStatus built from the keyboard each tick goes
 * to PADSetVirtualStatus, which Aurora ORs with a real pad on port 0.
 *
 * Mapping (also shown in Settings > Controls): WASD or arrows -> stick (Ctrl =
 * half tilt), I/J/K/L -> C stick, numpad 8/4/6/2 -> D-pad, Space -> A,
 * Shift or Backspace -> B, F -> X, R -> Y, Z -> Z, Q/E -> L/R (full press),
 * Enter -> Start, Esc -> in-game menu, left/right click -> A/B.
 * --------------------------------------------------------------------- */


/* A state poll misses a press whose key-down and key-up land in the same
 * event pump, so key-down events are latched too; the latch is consumed by
 * this tick's mp6_pump_keyboard_to_pad (the event pump always runs first).
 * Held keys still work through the poll. */
extern int mp6_launcher_menu_visible(void); /* src/gx/ui/launcher_core.cpp */
typedef struct { SDL_Scancode scancode; u16 button; } MP6KeyBind;
static const MP6KeyBind g_keyBinds[] = {
    { SDL_SCANCODE_RETURN, PAD_BUTTON_START },
    { SDL_SCANCODE_KP_ENTER, PAD_BUTTON_START },
    { SDL_SCANCODE_SPACE,  PAD_BUTTON_A },
    { SDL_SCANCODE_LSHIFT, PAD_BUTTON_B },
    { SDL_SCANCODE_RSHIFT, PAD_BUTTON_B },
    { SDL_SCANCODE_BACKSPACE, PAD_BUTTON_B },
    { SDL_SCANCODE_F,      PAD_BUTTON_X },
    { SDL_SCANCODE_R,      PAD_BUTTON_Y },
    { SDL_SCANCODE_Z,      PAD_TRIGGER_Z },
    { SDL_SCANCODE_Q,      PAD_TRIGGER_L },
    { SDL_SCANCODE_E,      PAD_TRIGGER_R },
    { SDL_SCANCODE_KP_8,   PAD_BUTTON_UP },
    { SDL_SCANCODE_KP_2,   PAD_BUTTON_DOWN },
    { SDL_SCANCODE_KP_4,   PAD_BUTTON_LEFT },
    { SDL_SCANCODE_KP_6,   PAD_BUTTON_RIGHT },
#ifdef __ANDROID__
    /* Android BACK arrives as SDL_SCANCODE_AC_BACK (main_native.c traps it so the
         * activity can't finish mid-save) and acts as B. */
    { SDL_SCANCODE_AC_BACK, PAD_BUTTON_B },
#endif
};
#define MP6_KEYBIND_COUNT (sizeof(g_keyBinds)/sizeof(g_keyBinds[0]))

/* Keys the free camera flies on (src/gx/freecam_input.c: WASD/QE move,
 * Shift fast, Ctrl slow). While it is on they must not also press buttons. */
static bool mp6_freecam_owns_key(SDL_Scancode sc)
{
    switch (sc) {
    case SDL_SCANCODE_W: case SDL_SCANCODE_A: case SDL_SCANCODE_S: case SDL_SCANCODE_D:
    case SDL_SCANCODE_Q: case SDL_SCANCODE_E:
    case SDL_SCANCODE_LSHIFT: case SDL_SCANCODE_RSHIFT:
    case SDL_SCANCODE_LCTRL: case SDL_SCANCODE_RCTRL:
        return true;
    default:
        return false;
    }
}

#if defined(__ANDROID__) || defined(__EMSCRIPTEN__)
#include "mp6_touch_pad.h" /* on-screen controller, see below */
#endif
#include "mp6_mic.h" /* the GameCube Mic: talk button + backend pump */
#ifdef __ANDROID__
/* On-screen touch controls (src/android/touch_pad.cpp -- an
 * Android-only C++ TU; see its file header for the full design). The three
 * calls below are the entire integration surface: feed it SDL events, OR
 * its PAD state into the same virtual status everything else uses, draw
 * its overlay while a frame is open. */

/* ---------------------------------------------------------------------
 * Android rumble queue: game code issues motor commands from coroutine
 * stacks, and Aurora's PADControlMotor can upcall into Java, which ART rejects
 * off the thread's registered stack. dolphin_compat.h renames the calls to
 * mp6_PADControlMotor; the last command per port per tick is applied from
 * VIWaitForRetrace.
 * --------------------------------------------------------------------- */
#define MP6_PAD_MOTOR_NONE 0xFFFFFFFFu
static u32 g_padMotorPending[4] = {
    MP6_PAD_MOTOR_NONE, MP6_PAD_MOTOR_NONE, MP6_PAD_MOTOR_NONE, MP6_PAD_MOTOR_NONE,
};

void mp6_PADControlMotor(s32 chan, u32 cmd)
{
    if (chan >= 0 && chan < 4) {
        g_padMotorPending[chan] = cmd;
    }
}

static void mp6_pad_motor_apply_pending(void)
{
    int i;
    for (i = 0; i < 4; i++) {
        if (g_padMotorPending[i] != MP6_PAD_MOTOR_NONE) {
            PADControlMotor((u32)i, g_padMotorPending[i]);
            g_padMotorPending[i] = MP6_PAD_MOTOR_NONE;
        }
    }
}
#endif

/* Use the same tick sampling as physical pads, including the late SDL pump. */
static AuroraButtonSample g_padKeySample;
static SDL_MouseButtonFlags g_mouseHeld; /* real mouse only: touches also arrive as mouse events */

/* Drop host input sampled on a timeline that will not advance.  Used by both
 * savestate restore and Android's background/surface-loss gate: the collector
 * TUs are correctly carved out of the game image, so their live fingers and
 * deltas must be cleared explicitly at either discontinuity. */
void mp6_aurora_input_reset_transients(void)
{
    g_padKeySample = (AuroraButtonSample){0};
    g_mouseHeld = 0;
    mp6_freecam_input_savestate_reset();
#if defined(__ANDROID__) || defined(__EMSCRIPTEN__) /* touch controls: Android + browser */
    mp6_touch_pad_savestate_reset();
#endif
}

/* Mouse buttons as pad buttons. Not while a launcher/settings page is
 * open (its own clicks must not land in the game the moment it closes) or
 * while the free camera owns the mouse (right button = look). */
static u16 mp6_mouse_buttons_to_pad(SDL_MouseButtonFlags held)
{
    u16 buttons = 0;
    if (mp6_launcher_menu_visible() || mp6_freecam_enabled()) {
        return 0;
    }
    if (held & SDL_BUTTON_LMASK) buttons |= PAD_BUTTON_A;
    if (held & SDL_BUTTON_RMASK) buttons |= PAD_BUTTON_B;
    return buttons;
}

static void mp6_latch_key_down_event(const SDL_Event *sdlEvent)
{
    size_t i;
    if ((sdlEvent->type == SDL_EVENT_MOUSE_BUTTON_DOWN || sdlEvent->type == SDL_EVENT_MOUSE_BUTTON_UP) &&
        sdlEvent->button.which != SDL_TOUCH_MOUSEID) {
        const SDL_MouseButtonFlags bit = SDL_BUTTON_MASK(sdlEvent->button.button);
        if (sdlEvent->type == SDL_EVENT_MOUSE_BUTTON_DOWN) {
            g_mouseHeld |= bit;
            g_padKeySample.pressed |= mp6_mouse_buttons_to_pad(bit);
        } else {
            g_mouseHeld &= ~bit;
        }
        return;
    }
    if (sdlEvent->type != SDL_EVENT_KEY_DOWN || sdlEvent->key.repeat) {
        return; /* auto-repeat is not a new press */
    }
    /* While the dev console owns the keyboard, a keystroke is text -- not a
     * button. Guarding the LATCH as well as the poll below matters because the
     * latch is sticky until the next pump: without it, the last character
     * typed before a command is submitted would still be delivered to the game
     * one tick later. Always false in automation (the console is unavailable
     * there, see include/mp6_console.h). */
    if (mp6_console_captures_input()) {
        return;
    }
    if (mp6_freecam_enabled() && mp6_freecam_owns_key(sdlEvent->key.scancode)) {
        return;
    }
    for (i = 0; i < MP6_KEYBIND_COUNT; i++) {
        if (sdlEvent->key.scancode == g_keyBinds[i].scancode) {
            g_padKeySample.pressed |= g_keyBinds[i].button;
        }
    }
}

/* F5 saves and F8 loads a savestate. Latched from key-down events (a poll can
 * miss a fast tap) and only queued here: mp6_savestate_tick services it at the
 * frame boundary. */
static void mp6_latch_savestate_key_event(const SDL_Event *sdlEvent)
{
    if (sdlEvent->type != SDL_EVENT_KEY_DOWN) {
        return;
    }
    if (sdlEvent->key.repeat) {
        /* OS auto-repeat delivers a KEY_DOWN stream while the key is held,
         * and each one used to queue a fresh multi-second capture/restore
         * -- a one-second hold stacked ~30 of them and read as "savestates
         * hard-froze the game". One request per physical press. */
        return;
    }
    if (sdlEvent->key.scancode == SDL_SCANCODE_F5) {
        mp6_savestate_request_save();
    } else if (sdlEvent->key.scancode == SDL_SCANCODE_F8) {
        mp6_savestate_request_load();
    }
}

/* Did the launcher UI or the dev console own the keyboard when the previous
 * event pump finished? Esc is ALSO their own back/close key, and aurora_update
 * hands each key to RmlUi before mp6_dispatch_aurora_events sees it -- so by
 * the time the latch below runs, an Esc that just closed the menu would read
 * as "no menu open" and reopen it. Sampling at the end of the previous pump
 * asks the right question: was a menu already up when this Esc was pressed? */
static bool g_uiOwnedEscAtLastPump = false;

/* F10 toggles the in-game settings window (F1, gamepad Back, R+Start and three
 * fingers go through the UI's own event path). Inert in automation mode. */
static void mp6_latch_menu_key_event(const SDL_Event *sdlEvent)
{
    if (sdlEvent->type != SDL_EVENT_KEY_DOWN || sdlEvent->key.repeat) {
        return;
    }
    if (sdlEvent->key.scancode == SDL_SCANCODE_F10) {
        extern void mp6_launcher_toggle_menu(void);
        mp6_launcher_toggle_menu();
    } else if (sdlEvent->key.scancode == SDL_SCANCODE_ESCAPE && !g_uiOwnedEscAtLastPump) {
        /* Esc is the PC pause key: it opens the menu, and the menu's own Esc
         * handling backs out and closes it again. */
        extern void mp6_launcher_toggle_menu(void);
        mp6_launcher_toggle_menu();
    }
}


#if MP6_INPUT_SCRIPTS
/* --input-script lives in src/os/input_script.c (both builds); this file only
 * merges its buttons and tilt into the virtual PADStatus. */
#endif

/* Either stick click on any open gamepad: the Mic's talk button. */
static int mp6_gamepad_stick_click_held(void)
{
    int count = 0, i, held = 0;
    SDL_JoystickID *ids = SDL_GetGamepads(&count);
    if (ids == NULL) return 0;
    for (i = 0; i < count && !held; i++) {
        SDL_Gamepad *pad = SDL_GetGamepadFromID(ids[i]);
        if (pad != NULL && (SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_LEFT_STICK) ||
                            SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_RIGHT_STICK))) {
            held = 1;
        }
    }
    SDL_free(ids);
    return held;
}

static void mp6_pump_keyboard_to_pad(void)
{
    int numKeys = 0;
    const bool *keys = SDL_GetKeyboardState(&numKeys);
    PADStatus status;
    size_t i;
    memset(&status, 0, sizeof(status));

    /* While the dev console has the keyboard, no key reaches the pad: no state
         * poll, and the down-edge latch is dropped. PADBlockInput only reacts to
         * launcher documents, not to text fields. The input script stays
         * unconditional: it is the automation path, where the console never opens. */
    if (mp6_console_captures_input()) {
        keys = NULL;
        g_padKeySample = (AuroraButtonSample){0};
    }

    if (keys) {
        for (i = 0; i < MP6_KEYBIND_COUNT; i++) {
            if (g_keyBinds[i].scancode < numKeys && keys[g_keyBinds[i].scancode]) {
                status.button |= g_keyBinds[i].button;
            }
        }
        /* The free camera flies on WASD/QE/Shift/Ctrl: leave those to it. */
        if (mp6_freecam_enabled()) {
            for (i = 0; i < MP6_KEYBIND_COUNT; i++) {
                if (mp6_freecam_owns_key(g_keyBinds[i].scancode) && g_keyBinds[i].scancode < numKeys &&
                    keys[g_keyBinds[i].scancode]) {
                    status.button &= (u16)~g_keyBinds[i].button;
                }
            }
        } else {
            /* Sticks: the same ranges the touch sticks use (72 main, 59 C),
             * diagonals scaled onto the circle. WASD and the arrow keys both
             * drive the main stick; Ctrl = half tilt. */
            const int right = keys[SDL_SCANCODE_D] || keys[SDL_SCANCODE_RIGHT];
            const int left = keys[SDL_SCANCODE_A] || keys[SDL_SCANCODE_LEFT];
            const int up = keys[SDL_SCANCODE_W] || keys[SDL_SCANCODE_UP];
            const int down = keys[SDL_SCANCODE_S] || keys[SDL_SCANCODE_DOWN];
            const int dx = right - left;
            const int dy = up - down;
            const int cx = (int)keys[SDL_SCANCODE_L] - (int)keys[SDL_SCANCODE_J];
            const int cy = (int)keys[SDL_SCANCODE_I] - (int)keys[SDL_SCANCODE_K];
            const bool half = keys[SDL_SCANCODE_LCTRL] || keys[SDL_SCANCODE_RCTRL];
            const int main = (dx && dy ? 51 : 72) / (half ? 2 : 1);
            const int sub = cx && cy ? 42 : 59;
            status.stickX = (s8)(dx * main);
            status.stickY = (s8)(dy * main);
            status.substickX = (s8)(cx * sub);
            status.substickY = (s8)(cy * sub);
        }
        /* The keyboard is a full player-one controller now, so the port
         * counts as configured: no "Configure controller port 1" warning
         * for a keyboard player. PADSetKeyboardActive only flips that flag
         * (see the touch block below for the full reasoning). */
        {
            static bool keyboardMarkedConnected = false;
            if (!keyboardMarkedConnected) {
                PADSetKeyboardActive(PAD_CHAN0, TRUE);
                keyboardMarkedConnected = true;
            }
        }
        status.button |= mp6_mouse_buttons_to_pad(g_mouseHeld);
    }
    /* The GameCube Mic's talk button (include/mp6_mic.h): M on the
     * keyboard, either stick click on a gamepad (the GameCube pad has
     * neither, so nothing the game reads is taken). */
    mp6_mic_set_talk_button(MP6_MIC_TALK_KEYBOARD,
                            keys != NULL && SDL_SCANCODE_M < numKeys && keys[SDL_SCANCODE_M]);
    mp6_mic_set_talk_button(MP6_MIC_TALK_GAMEPAD, mp6_gamepad_stick_click_held());
    status.button = (u16)aurora_sample_buttons(&g_padKeySample, status.button);
    status.triggerLeft = (status.button & PAD_TRIGGER_L) ? 255 : 0;
    status.triggerRight = (status.button & PAD_TRIGGER_R) ? 255 : 0;
#if MP6_INPUT_SCRIPTS
    status.button |= mp6_input_script_advance();
    {   /* stick:X step -- the analog half of the same one advance above */
        s8 scriptStickX = 0, scriptStickY = 0;
        mp6_input_script_stick_get(&scriptStickX, &scriptStickY);
        if (scriptStickX != 0 || scriptStickY != 0) {
            status.stickX = scriptStickX;
            status.stickY = scriptStickY;
        }
    }
#endif
#if defined(__ANDROID__) || defined(__EMSCRIPTEN__) /* touch controls: Android + browser */
    {
        /* The touch overlay's PAD state, OR-merged like every other
         * virtual source in this function. Touch analog tilt only applies
         * when no input-script stick step claimed this tick (scripts are
         * the deterministic-test path; a live thumb yields to them). */
        Mp6TouchState touch = {0};
        mp6_touch_pad_collect(&touch);
        status.button |= touch.buttons;
        if (status.stickX == 0 && status.stickY == 0) {
            status.stickX = touch.stickX;
            status.stickY = touch.stickY;
        }
        if (touch.cstickX != 0 || touch.cstickY != 0) {
            status.substickX = touch.cstickX;
            status.substickY = touch.cstickY;
        }
        if (touch.triggerL > status.triggerLeft) status.triggerLeft = touch.triggerL;
        if (touch.triggerR > status.triggerRight) status.triggerRight = touch.triggerR;
        status.analogA = (status.button & PAD_BUTTON_A) ? 255 : 0;
        status.analogB = (status.button & PAD_BUTTON_B) ? 255 : 0;
        /* Android: the touch overlay is the controller, but the launcher's "no
                 * controller assigned" warning checks real gamepads and keyboard bindings,
                 * not the virtual status. PADSetKeyboardActive only marks the port
                 * configured (no scancode is bound), so the warning goes away without
                 * opening a new input path. */
        {
            static bool touchPadMarkedConnected = false;
            if (!touchPadMarkedConnected) {
                PADSetKeyboardActive(PAD_CHAN0, TRUE);
                touchPadMarkedConnected = true;
            }
        }
    }
#endif
    PADSetVirtualStatus(0, &status);
}

/* One VIWaitForRetrace = one Aurora frame cycle:
 *   1. end the frame the previous call opened;
 *   2. pump events (window close -> clean exit);
 *   3. the game's pre-retrace callback;
 *   4. begin the next frame;
 *   5. refresh the virtual PAD, then the post-retrace callback (PadReadVSync);
 *   6. advance the tick budget.
 * Both exits shut Aurora down before exit(0): exiting with the device live
 * becomes a FATAL in Aurora's teardown, which the log callback aborts on. */

static void mp6_clean_shutdown_exit(const char *reason)
{
    /* Nothing may be building a frame while the renderer is taken down. */
    mp6_ft_park();
    /* After a savestate restore, skip teardown: third-party statics the carve-out
         * can't reach (RmlUi's plugins, sqlite's shm list, ...) may be stale and have
         * faulted at exit. Flush and _exit; normal runs keep the full shutdown. */
    if (mp6_savestate_was_restored()) {
        mp6_savestate_guarded_exit(0); /* the ONE exit seam for restored processes */
    }
    { /* Persist the window's last position (video.window_x/_y) exactly ONCE
       * per session, here -- never per SDL_EVENT_WINDOW_MOVED, which would
       * rewrite the config file on every pixel of a drag. Launcher-mode-gated
       * inside the launcher accessor, so automation can never write a config.
       * Deliberately AFTER the savestate `_exit` branch above: a restored
       * process's window state is not this session's own. */
        extern int mp6_display_window_pos_get(int *x, int *y);
        extern void mp6_launcher_note_window_position(int x, int y);
        int wx = 0, wy = 0;
        if (mp6_display_window_pos_get(&wx, &wy)) {
            mp6_launcher_note_window_position(wx, wy);
        }
    }
    { /* Tear the RmlUi document stacks down while the context is still
       * alive -- left to CRT static destructors they run AFTER
       * aurora_shutdown() has freed the context, an observed teardown UAF
       * (mp6_launcher_ui_teardown()'s comment, launcher_core.cpp has the
       * stack walk). No-op in automation mode (UI never initialized). */
        extern void mp6_launcher_ui_teardown(void);
        mp6_launcher_ui_teardown();
    }
    /* The capture ends here, not at exit: its sampler must be quiet before the
     * graphics libraries unload (mp6_host_sample_pause). */
    mp6_perf_stop();
    aurora_shutdown();
#ifdef __ANDROID__
    /* Not exit(): its library destructors tear the vendor graphics libraries
     * down while the platform's UI render thread still draws the activity
     * window through them (a Mali tablet faulted in the gralloc mapper,
     * Surface::queueBuffer -> Gralloc5Mapper::setDataspace). The port's own
     * exit work, the memory card and the files are finished here instead. */
    {
        extern void aurora_card_flush(void);
        mp6_exit_work_run();
        aurora_card_flush();
        fflush(NULL);
        _exit(0);
    }
#else
    exit(0);
#endif
}

/* ---------------------------------------------------------------------
 * 8. Tick throttle.
 * Game logic advances one tick per VIWaitForRetrace with no delta time, and
 * vsync paces to the display, so a 175 Hz panel would run the game ~3x fast.
 * The throttle waits for absolute deadlines one period apart on the monotonic
 * clock, so tick work is absorbed rather than added. More than
 * MP6_TICK_RESNAP_PERIODS late (a pause or load stall), it re-anchors instead
 * of fast-forwarding; smaller lateness is caught up in at most 4 back-to-back
 * ticks. It sleeps to ~2 ms before the deadline and spins the rest.
 *
 * MP6_TICK_HZ: unset = 60, 0 = free-run, >0 = that rate, invalid = 60 with a
 * warning. MP6_TICK_RATE_LOG=1 prints the measured rate and lateness every
 * ~5 s.
 * --------------------------------------------------------------------- */
#define MP6_TICK_HZ_DEFAULT      60.0
#define MP6_TICK_HZ_MIN          0.01
#define MP6_TICK_HZ_MAX          1000.0
#define MP6_TICK_RESNAP_PERIODS  4
#define MP6_TICK_SPIN_WINDOW_MS  2.0

/* The deadline math runs on the host seam's fixed nanosecond timebase
 * (mp6_host_monotonic_ns, 1e9 counts/second -- the win32 backend is QPC
 * underneath, scaled with exact integer math), so it is
 * platform-independent; the winmm timer-resolution push lives in
 * mp6_host_init(). */
#define MP6_TICK_NS_PER_SEC 1000000000ll

static double  g_tickHz = -1.0;          /* -1 = env not parsed yet; 0 = disabled */
static int64_t g_tickPeriodNs = 0;       /* ns per tick at g_tickHz */
static int64_t g_tickNextDeadline = 0;   /* ns; 0 = schedule not anchored yet */
static int     g_tickQuickFactor = 1;    /* Quick Party multiplier g_tickPeriodNs is built for */
static double  g_tickQuickBaseHz = 0.0;  /* Quick Party base rate; 0 = unpaced free-run */

/* Defined in launcher_core.cpp -- 1 in automation/straight-boot mode. Used
 * below to pick the no-env throttle default (automation = free-run). */
extern int mp6_launcher_is_automation(void);
extern double mp6_launcher_cfg_tick_hz(void);

void mp6_tick_rate_refresh(void)
{
    const char *env = getenv("MP6_TICK_HZ");
    if (env != NULL && *env != '\0') return;
    g_tickHz = -1.0;
    g_tickPeriodNs = 0;
    g_tickNextDeadline = 0;
    g_tickQuickFactor = 1;
    g_tickQuickBaseHz = 0.0;
}

static void mp6_tick_throttle_init(void)
{
    const char *env = getenv("MP6_TICK_HZ");
    int fromEnv = (env != NULL && *env != '\0');
    double hz;
    if (fromEnv) {
        double v;
        if (mp6_parse_double_strict(env, 0.0, MP6_TICK_HZ_MAX, &v) &&
            (v == 0.0 || v >= MP6_TICK_HZ_MIN)) {
            hz = v; /* explicit, incl. 0 = disable -- see the env contract above */
        } else {
            hz = MP6_TICK_HZ_DEFAULT;
            fromEnv = 0;
        }
    } else {
        /* No explicit rate. Automation/straight-boot only needs to REACH a
         * state, not run in real time, so default the throttle OFF: reaching
         * mode-select drops from ~150s (60Hz, paced) to ~30s (free-run). Pairs
         * with automation's vsync-off default (main_native.c) so neither cap
         * applies. Interactive play keeps 60Hz for correct pacing; a real-time
         * gate (leakgate) sets MP6_TICK_HZ=60 to opt back in. */
        hz = mp6_launcher_cfg_tick_hz();
    }
    g_tickHz = hz;
    if (hz <= 0.0) {
        return;
    }
    g_tickPeriodNs = (int64_t)((double)MP6_TICK_NS_PER_SEC / hz + 0.5);
    g_tickQuickFactor = 1;
    (void)mp6_host_init();
}

int mp6_tick_interpolation_possible(void)
{
    if (g_tickHz < 0.0) mp6_tick_throttle_init();
    /* Free-run returns from the throttle without opening an idle window.
     * Consult its resolved policy, including env overrides and live changes,
     * rather than duplicating the launcher's Fast Forward preference. */
    return g_tickHz > 0.0;
}

/* The busy tail before each tick's deadline (MP6_TICK_SPIN_MS, default
 * MP6_TICK_SPIN_WINDOW_MS) and whether the sleep before it is exact rather
 * than whole milliseconds and yields (MP6_TICK_SLEEP_EXACT=1). A/B levers. */
static double mp6_tick_spin_ms(void)
{
    static double s_ms = -1.0;
    if (s_ms < 0.0) {
        const char *env = getenv("MP6_TICK_SPIN_MS");
        s_ms = env != NULL && *env ? atof(env) : MP6_TICK_SPIN_WINDOW_MS;
        if (s_ms < 0.0) s_ms = 0.0;
    }
    return s_ms;
}

static int mp6_tick_sleep_exact(void)
{
    static int s_on = -1;
    if (s_on < 0) {
        const char *env = getenv("MP6_TICK_SLEEP_EXACT");
        s_on = env != NULL && env[0] == '1';
    }
    return s_on;
}

/* The same two instants on the always-running clock, for the replay layer
 * (mp6_fi_note_tick_times); the g_ph* clock reads 0 unless stats are on. */
static int64_t g_fiTickReturnNs = 0;


static int64_t mp6_tick_clock_now(void)
{
    return (int64_t)mp6_host_monotonic_ns();
}

/* Quick Party: pace the next tick at the mod's multiple of the configured
 * rate, asked once per tick so a board waiting on a person drops to normal
 * speed for exactly those ticks. The deadline schedule carries on, so a switch
 * never bursts. In free-run (MP6_TICK_HZ=0, Fast Forward, the web) the board is
 * paced at the multiple of 60 Hz and the surplus ticks are hidden frames. The
 * rate actually reached is reported to the mod, which makes up the rest
 * in-game. Returns 0 when the tick isn't paced. */
#define MP6_QUICK_FREE_RUN_BASE_HZ 60.0
static int64_t g_quickLastTickNs = 0;
static double  g_quickTickNsEma = 0.0;   /* smoothed interval between sped-up ticks */

static int mp6_tick_quick_play_apply(void)
{
    const int factor = mp6_quick_play_tick_factor();
    const double base = g_tickHz > 0.0 ? g_tickHz
                        : (factor > 1 ? MP6_QUICK_FREE_RUN_BASE_HZ : 0.0);
    const int64_t now = mp6_tick_clock_now();
    if (factor > 1 && factor == g_tickQuickFactor && base == g_tickQuickBaseHz &&
        g_quickLastTickNs != 0 && now > g_quickLastTickNs) {
        const double dt = (double)(now - g_quickLastTickNs);
        g_quickTickNsEma = g_quickTickNsEma > 0.0 ? g_quickTickNsEma * 0.95 + dt * 0.05 : dt;
        mp6_quick_play_set_achieved((double)MP6_TICK_NS_PER_SEC / g_quickTickNsEma / base);
    }
    g_quickLastTickNs = now;
    if (base <= 0.0) {
        g_tickQuickFactor = 1;
        g_tickQuickBaseHz = 0.0;
        g_tickNextDeadline = 0; /* the next paced tick anchors afresh */
        return 0;
    }
    if (factor != g_tickQuickFactor || base != g_tickQuickBaseHz) {
        g_tickQuickFactor = factor;
        g_tickQuickBaseHz = base;
        g_tickPeriodNs = (int64_t)((double)MP6_TICK_NS_PER_SEC / (base * factor) + 0.5);
    }
    return 1;
}

/* Quick Party at a whole multiple of the display rate (4x at 60 Hz on a
 * 120 Hz phone: two ticks a refresh) is locked to the refresh clock: each
 * tick's deadline is pulled a little toward the display's refresh grid, and
 * the tick shown is the one that starts a refresh. Free-running, the shown
 * ticks kept their spacing but drifted against the display: while a frame
 * finished next to the moment the compositor takes one, two landed in one
 * refresh (one thrown away) and none in the next (a repeat), for seconds at a
 * time (S22+ board at 4x: 7-15% of refreshes repeated). The grid follows the
 * frame callbacks slowly, as the frame thread's does (fi_ft_slot_start), and
 * the pull is at most 1/32 of a tick, so the speed is the display's.
 * MP6_QUICK_VSYNC_LOCK=0: off. */
static int     g_quickLocked = 0;      /* this tick's deadline was pulled to the grid */
static int64_t g_quickRefreshNs = 0;   /* display period while locked */
static int64_t g_quickGrid = 0, g_quickGridPeriod = 0, g_quickGridSeen = 0;

static int mp6_quick_vsync_lock_enabled(void)
{
    static int s_on = -1;
    if (s_on < 0) {
        const char *env = getenv("MP6_QUICK_VSYNC_LOCK");
        s_on = !(env != NULL && env[0] == '0');
    }
    return s_on;
}

/* The refresh grid point at or before t (0: the display's clock is unknown). */
static int64_t mp6_quick_grid_at(int64_t t, int64_t period)
{
    const int64_t base = (int64_t)mp6_host_display_vsync_ns();
    int64_t steps;
    if (base <= 0 || period <= 0) return 0;
    if (g_quickGridPeriod != period || g_quickGrid == 0) {
        g_quickGridPeriod = period;
        g_quickGrid = base;
        g_quickGridSeen = base;
    } else if (base != g_quickGridSeen) {
        int64_t error = (base - g_quickGrid) % period;
        g_quickGridSeen = base;
        if (error > period / 2) error -= period;
        if (error < -period / 2) error += period;
        g_quickGrid += error / 8;
    }
    steps = (t - g_quickGrid) / period;
    if ((t - g_quickGrid) % period < 0) --steps; /* floor */
    g_quickGrid += steps * period;
    return g_quickGrid;
}

/* After the deadline advanced: pull it toward the refresh grid when Quick
 * Party runs at a whole multiple of the display rate. */
static void mp6_quick_vsync_pull(void)
{
    static long s_infoTick = -1000;
    static int64_t s_refreshNs = 0;
    g_quickLocked = 0;
    if (g_tickQuickFactor <= 1 || g_tickPeriodNs <= 0 || !mp6_quick_vsync_lock_enabled()) return;
    if (mp6_tick_count - s_infoTick >= 120 || mp6_tick_count < s_infoTick) {
        Mp6DisplayInfo info;
        s_infoTick = mp6_tick_count;
        s_refreshNs = (mp6_display_info_get(&info) && info.refreshMilliHz > 0)
                          ? (int64_t)(1e12 / (double)info.refreshMilliHz + 0.5) : 0;
    }
    if (s_refreshNs <= 0) return;
    {
        const int64_t tick = g_tickPeriodNs;
        const int64_t n = (s_refreshNs + tick / 2) / tick;
        int64_t grid, error, pull;
        if (n < 1 || llabs(s_refreshNs - n * tick) > s_refreshNs / 64) return;
        grid = mp6_quick_grid_at(g_tickNextDeadline, s_refreshNs);
        if (grid == 0) return;
        error = (g_tickNextDeadline - grid) % tick;
        if (error > tick / 2) error -= tick;
        pull = -error / 8;
        if (pull > tick / 32) pull = tick / 32;
        if (pull < -tick / 32) pull = -tick / 32;
        g_tickNextDeadline += pull;
        g_quickRefreshNs = s_refreshNs;
        g_quickLocked = 1;
    }
}

/* Quick Party shows one tick per display refresh and hides the rest
 * (aurora_hide_next_frame: never presented, passes nothing reads dropped), so
 * the speed doesn't depend on the refresh rate or GPU headroom. Decided at
 * frame begin; off at normal speed and when ticks don't outpace the display.
 * An unknown refresh rate counts as 60 Hz. */
static int64_t g_quickShownNs = 0;

/* Quick Party's adaptive hide: the frame slots (and upload buffers) that must
 * be free for a tick due to be shown, else it is hidden. The hidden ticks'
 * own frames hold slots too, so asking for two hid shown ticks while the GPU
 * had room: an S22+ board at 4x repeated 59-62 refreshes in its first three
 * seconds with two, 18-31 with one (as with the hide off), and steady play
 * 0.8-2.4% against 0.8-1.3%, for 1-2% fewer ticks a second. One: hidden only
 * when the frame would have to wait for a slot. Android only so far (not
 * measured elsewhere). MP6_QUICK_ADAPTIVE_ROOM=N overrides. */
static int mp6_quick_adaptive_room(void)
{
    static int s_room = -1;
    if (s_room < 0) {
        const char *env = getenv("MP6_QUICK_ADAPTIVE_ROOM");
#ifdef __ANDROID__
        s_room = 1;
#else
        s_room = 2;
#endif
        if (env != NULL && *env) s_room = atoi(env);
        if (s_room < 1) s_room = 1;
    }
    return s_room;
}

static int mp6_tick_quick_play_hide(void)
{
    static int lastFactor = 0;
    static int64_t intervalNs = 0;
    int64_t now;
    if (g_tickQuickFactor <= 1 || g_tickQuickBaseHz <= 0.0) {
        lastFactor = g_tickQuickFactor;
        return 0;
    }
    if (g_tickQuickFactor != lastFactor) {
        Mp6DisplayInfo info;
        const double refresh = (mp6_display_info_get(&info) && info.refreshMilliHz > 0)
                                   ? info.refreshMilliHz / 1000.0 : 60.0;
        lastFactor = g_tickQuickFactor;
        /* 10% early: a tick shown a little before the vblank is still on
         * time, one shown a little after misses it entirely. */
        intervalNs = (int64_t)(0.9 * (double)MP6_TICK_NS_PER_SEC / refresh);
    }
    now = mp6_tick_clock_now();
    if (g_quickLocked) {
        /* Locked: the tick that starts a refresh is the one shown (half a
         * tick of margin either side of the grid point it is pulled to). */
        static int64_t s_lastSlot = INT64_MIN;
        const int64_t grid = mp6_quick_grid_at(now + g_tickPeriodNs / 2, g_quickRefreshNs);
        if (grid == 0 || grid == s_lastSlot) return 1;
        {
            /* The adaptive hide below keeps its say; a refresh whose first
             * tick it hid shows its next one, as before. */
            static int s_adaptiveL = -1, s_extraL;
            if (s_adaptiveL < 0) {
                const char *env = getenv("MP6_QUICK_ADAPTIVE_HIDE");
                s_adaptiveL = !(env != NULL && env[0] == '0');
            }
            if (s_adaptiveL && s_extraL < 3 && !aurora_renderer_room(mp6_quick_adaptive_room())) {
                ++s_extraL;
                return 1;
            }
            s_extraL = 0;
        }
        s_lastSlot = grid;
        g_quickShownNs = now;
        return 0;
    }
    if (g_quickShownNs != 0 && now - g_quickShownNs < intervalNs) return 1;
    {
        /* A tick due to be shown while the GPU is still busy with earlier
         * frames: hidden instead (a hidden frame costs it almost nothing), so
         * the game keeps its speed and the frame rate gives way. At most three
         * in a row, so the picture still moves on a GPU that never catches up.
         * Needs room for this frame and one more. MP6_QUICK_ADAPTIVE_HIDE=0: off. */
        static int s_adaptive = -1, s_extra;
        if (s_adaptive < 0) {
            const char *env = getenv("MP6_QUICK_ADAPTIVE_HIDE");
            s_adaptive = !(env != NULL && env[0] == '0');
        }
        if (s_adaptive && s_extra < 3 && !aurora_renderer_room(mp6_quick_adaptive_room())) {
            ++s_extra;
            return 1;
        }
        s_extra = 0;
    }
    g_quickShownNs = now;
    return 0;
}

static void mp6_tick_throttle_wait(void)
{
    int64_t now;
    int fiDeclined, endpointPending = 0;
    int preciseTried, precise;
    if (g_tickHz < 0.0) {
        mp6_tick_throttle_init();
    }
    if (!mp6_tick_quick_play_apply()) {
        return; /* MP6_TICK_HZ=0: the legacy free-run timing path */
    }
    now = mp6_tick_clock_now();
    if (g_tickNextDeadline == 0) {
        /* First throttled tick: anchor the schedule one period out and let
         * this tick through immediately -- there is no meaningful "previous
         * tick" to pace against yet. */
        g_tickNextDeadline = now + g_tickPeriodNs;
        return;
    }
    g_tickNextDeadline += g_tickPeriodNs;
    mp6_quick_vsync_pull();
    if (now > g_tickNextDeadline &&
        now - g_tickNextDeadline > (int64_t)MP6_TICK_RESNAP_PERIODS * g_tickPeriodNs) {
        /* Late by more than the resnap budget (debugger pause, load stall,
         * window drag): re-anchor rather than fast-forward -- see the
         * section comment's LATE/RESNAP RULE. */
        g_tickNextDeadline = now + g_tickPeriodNs;
        return; /* already past even the NEW deadline's start point -- run now */
    }
    /* One replay offer per idle window. The sleep below rounds to whole ms, so the
         * 2-3 ms tail spins in zero sleeps, and re-offering on each one (500-1000 per
         * tick) decayed the replay-cost estimate to nothing. A decline is final for
         * the window, since slack only shrinks; queue pressure (-1) is retried
         * without decaying the estimate. */
    fiDeclined = 0;
    preciseTried = 0;
    precise = 0;
    for (;;) {
        int64_t remain;
        now = mp6_tick_clock_now();
        remain = g_tickNextDeadline - now;
        if (remain <= 0) {
            break;
        }
        {
            double remainMs = (double)remain / 1000000.0;
            /* Finish an admitted interval in the spin tail. Its own cost
             * check bounds the work and a busy renderer can still decline. */
            if (!fiDeclined && (remainMs > MP6_TICK_SPIN_WINDOW_MS || endpointPending)) {
                /* Unlocked FPS: present interpolated frames in the idle window. Pass the
                                 * absolute deadline so admission can't create slack; declines fall
                                 * through to the sleep, and the spin tail never presents. */
                int replay = mp6_fi_window_present(g_tickNextDeadline, g_tickPeriodNs);
                if (replay != 0) {
                    if (replay < 0) mp6_host_sleep_ns(0);
                    else endpointPending = replay == MP6_FI_ENDPOINT_PENDING;
                    continue;
                }
                fiDeclined = 1; /* final for this window -- see above */
                /* Replay admission/build may have consumed part of the
                 * window. Never sleep using the pre-attempt remainder. */
                continue;
            }
            /* Where the host has a precise deadline sleep (host.h
             * mp6_host_sleep_until_ns; Windows by default), one OS wait
             * carries the window to just before the deadline and only the
             * timer's measured wake-up lateness is spun, instead of
             * sleeping in whole milliseconds to 2 ms out and spinning (or
             * yielding) the rest. */
            /* Without worker threads (the web), decode-ahead uses this idle
             * window for queued decodes before the tick sleeps it away. */
            if (remainMs > 2.0 && mp6_decode_ahead_idle(g_tickNextDeadline)) continue;
            if (!preciseTried) {
                preciseTried = 1;
                precise = mp6_host_sleep_until_ns((uint64_t)g_tickNextDeadline);
                if (precise) continue;
            }
            if (remainMs > mp6_tick_spin_ms() && !precise) {
                uint32_t sleepMs = (uint32_t)(remainMs - mp6_tick_spin_ms());
                if (mp6_tick_sleep_exact()) {
                    /* Sleep to the spin window itself: no yield loop between
                     * whole milliseconds (MP6_TICK_SLEEP_EXACT). */
                    mp6_host_sleep_ns((uint64_t)((remainMs - mp6_tick_spin_ms()) * 1000000.0));
                } else if (sleepMs > 0) {
                    mp6_host_sleep_ns((uint64_t)sleepMs * 1000000ull); /* was Sleep(sleepMs) */
                } else {
                    mp6_host_sleep_ns(0); /* 2..3ms band: just yield, re-check (was Sleep(0)) */
                }
            } else {
#ifdef _WIN32
                YieldProcessor(); /* _mm_pause -- final sub-2ms approach is a monotonic-clock spin */
#elif defined(__aarch64__)
                __asm__ __volatile__("yield"); /* aarch64's spin-loop hint -- the exact
                                                * analogue of YieldProcessor's _mm_pause */
#else
                sched_yield(); /* portable fallback -- coarser than a pause
                                * instruction but keeps the spin polite */
#endif
            }
        }
    }
}


/* The clock every stat-unit number is relative to. */
void mp6_tick_config_get(double *hz, long long *periodNs)
{
    if (hz != NULL) *hz = (g_tickHz > 0.0) ? g_tickHz : 0.0;
    if (periodNs != NULL) *periodNs = (long long)g_tickPeriodNs;
}

/* The stat-unit HUD's RenderRes row. The window size is the real backing
 * pixel size (the same SDL query mp6_widescreen_render_width() uses); the
 * render size is that times the session's SSAA factor, which is what aurora
 * actually allocates the content framebuffer at (aurora-patches/0018, applied
 * at aurora_initialize and restart-pending, so reading it here is exact rather
 * than a live guess). Both zeroed when the window is not readable yet -- the
 * HUD then omits the row rather than printing a made-up percentage. */
void mp6_render_res_get(int *winW, int *winH, int *renderW, int *renderH)
{
    /* Section 6's aspect window, declared there and used here -- the same
     * handle mp6_widescreen_render_width() queries, so the two can never
     * disagree about which window "the window" is. */
    extern SDL_Window *mp6_aspect_window(void);
    SDL_Window *win = mp6_aspect_window();
    int w = 0, h = 0;
    float ssaa;
    extern float mp6_launcher_cfg_ssaa(void);
    if (win == NULL || !SDL_GetWindowSizeInPixels(win, &w, &h) ||
        w <= 0 || h <= 0) {
        w = 0;
        h = 0;
    }
    ssaa = mp6_launcher_cfg_ssaa();
    if (!(ssaa > 0.0f)) ssaa = 1.0f;
    if (winW != NULL) *winW = w;
    if (winH != NULL) *winH = h;
    if (renderW != NULL) *renderW = (int)((float)w * ssaa + 0.5f);
    if (renderH != NULL) *renderH = (int)((float)h * ssaa + 0.5f);
}

/* =======================================================================
 * 2b. The window's output and present sync (include/mp6_display.h).
 * With present sync on, the present rate is the window's output refresh, so
 * the FPS badge, the launch output, output crossings and vsync changes all
 * share one cached display query. The statics are live host state and sit in
 * this TU's savestate carve-out. Nothing patches Aurora: the present mode comes
 * from its log, and forced reconfigures go through aurora_enable_vsync.
 * ======================================================================= */

/* Declared here because aurora/gfx.h's C half uses `bool` without
 * <stdbool.h>. _Bool matches the one-byte C++ bool exactly. */
extern void aurora_enable_vsync(_Bool enabled);

/* Live present sync. aurora tracks NO queryable vsync state -- gpu.cpp:1331
 * writes g_graphicsConfig.surfaceConfiguration.presentMode and nothing else --
 * so this side must own it. Seeded from what aurora was actually initialized
 * with (config + MP6_VSYNC resolved by main_native.c), never guessed. */
static int s_dispVsyncOn = 1;
/* Dev builds on Android: the VSync row turned Off. Android's present mode
 * never changes (Mailbox; its swapchain has no Immediate), but frames stop
 * being held to one a refresh (mp6_display_can_tear, mp6_display_pace_frame),
 * so the FPS badge shows what the device can draw. Always 0 elsewhere. */
static int s_dispUncapped = 0;


/* The display the window was last seen on. Written only by the launch seed
 * and the crossing action, so reconfigures are edge-triggered. SDL sends no
 * display event at window creation, so without the seed the first real
 * crossing would be swallowed. */
static SDL_DisplayID s_dispLastDisplay = 0;
static int  s_dispHaveLastDisplay = 0;

/* The second half of the crossing's present-mode FLIP, owed to the next event
 * drain. See mp6_display_follow_crossing() for why one Configure is not
 * enough and why the pair cannot be issued back to back. */
static int s_dispPendingRestore = 0;

/* The resolved launch position, re-applied after Aurora creates the window:
 * Aurora maps any negative coordinate to "undefined", which is every position
 * on an output left of the primary. */
static int s_dispLaunchX = 0, s_dispLaunchY = 0;
static int s_dispHaveLaunchPos = 0;

/* Last window position seen, for video.window_x/_y persistence. Updated from
 * SDL_EVENT_WINDOW_MOVED and flushed to the config exactly once, at clean
 * shutdown -- never a per-move file write. */
static int s_dispWinX = -1, s_dispWinY = -1;
static int s_dispHaveWinPos = 0;

#define mp6_display_cache_invalidate() ((void)0)

/* The exact rate in thousandths of a Hz. SDL3 gives a rational pair alongside
 * the float, and it is the pair that is authoritative: a 240 Hz panel reports
 * 240/1 exactly there while Win32_VideoController rounds the same panel to
 * 239, and a nominal "75 Hz" virtual display can genuinely be 74.973. Falls
 * back to the float only when the denominator is zero (SDL's own
 * "unspecified" encoding). */
/* A display's current mode without SDL_GetCurrentDisplayMode, whose first
 * call rebuilds the mode list (110-160 ms of DXGI enumeration, which hit the
 * board start). Only an exclusive fullscreen window differs from the desktop
 * mode. */
static const SDL_DisplayMode *mp6_display_mode_now(SDL_DisplayID id, SDL_Window *win)
{
    if (win != NULL && SDL_GetDisplayForWindow(win) == id) {
        const SDL_DisplayMode *exclusive = SDL_GetWindowFullscreenMode(win);
        if (exclusive != NULL && (SDL_GetWindowFlags(win) & SDL_WINDOW_FULLSCREEN)) {
            return exclusive;
        }
    }
    return SDL_GetDesktopDisplayMode(id);
}

static int mp6_display_milli_hz(const SDL_DisplayMode *mode)
{
    if (mode == NULL) return 0;
    if (mode->refresh_rate_denominator > 0 && mode->refresh_rate_numerator > 0) {
        double exact = (double)mode->refresh_rate_numerator /
                       (double)mode->refresh_rate_denominator;
        return (int)(exact * 1000.0 + 0.5);
    }
    if (mode->refresh_rate > 0.0f) {
        return (int)((double)mode->refresh_rate * 1000.0 + 0.5);
    }
    return 0;
}

int mp6_display_info_get(Mp6DisplayInfo *out)
{
    extern SDL_Window *mp6_aspect_window(void);
    SDL_Window *win;
    SDL_DisplayID id;
    const SDL_DisplayMode *mode;
    Mp6DisplayInfo info;
    int milli;

    if (out == NULL) return 0;
    win = mp6_aspect_window();
    if (win == NULL) return 0;
    id = SDL_GetDisplayForWindow(win);
    if (id == 0) return 0;
    mode = mp6_display_mode_now(id, win);
    if (mode == NULL) return 0;
    milli = mp6_display_milli_hz(mode);
    if (milli <= 0) return 0;

    memset(&info, 0, sizeof(info));
    info.valid = 1;
    info.w = mode->w;
    info.h = mode->h;
    info.refreshMilliHz = milli;
    info.refreshHz = (milli + 500) / 1000;
    info.vsyncOn = s_dispVsyncOn ? 1 : 0;

    *out = info;
    return 1;
}

int mp6_display_vsync_enabled(void)
{
    return s_dispVsyncOn ? 1 : 0;
}

/* Whether a frame can reach the screen in the middle of a refresh. Where a
 * compositor owns the screen (Android, a browser) it cannot: the newest frame
 * is taken once a refresh, and more frames than that are never seen. The dev
 * builds' uncapped mode (s_dispUncapped) answers 1 anyway, so the frame thread
 * stops pacing to the refresh and draws as many frames as it can. */
int mp6_display_can_tear(void)
{
#if defined(__ANDROID__) || defined(__EMSCRIPTEN__)
    return s_dispUncapped ? 1 : 0;
#else
    return !s_dispVsyncOn;
#endif
}

void mp6_display_pace_frame(void)
{
    static uint64_t s_nextNs, s_periodNs, s_readNs;
    uint64_t now;
    if (s_dispVsyncOn || s_dispUncapped) {
        s_nextNs = 0;
        return; /* FIFO blocks on the refresh already; uncapped is not paced */
    }
    now = mp6_host_monotonic_ns();
    if (s_readNs == 0 || now - s_readNs >= 500000000ull) {
        Mp6DisplayInfo info;
        s_periodNs = (mp6_display_info_get(&info) && info.refreshMilliHz > 0)
                         ? 1000000000000ull / (uint64_t)info.refreshMilliHz : 0;
        s_readNs = now;
    }
    if (s_periodNs == 0) return;
    /* A deadline grid rather than a fixed sleep: frames average exactly the
     * refresh rate. A frame that ran past its slot restarts the grid instead
     * of drawing a burst to catch up. */
    if (s_nextNs == 0 || now > s_nextNs + s_periodNs) s_nextNs = now;
    else if (s_nextNs > now) mp6_host_sleep_ns(s_nextNs - now);
    s_nextNs += s_periodNs;
}


/* aurora_enable_vsync only sets the mode and queues a RefreshSurface event;
 * the reconfigure runs when the event is dequeued. Both dequeue sites (the
 * game loop's event pump with no frame open, and the launcher menu before its
 * begin_frame) are outside a frame, and replays only pump without dequeuing.
 * So a change lands one tick later and never mid-frame. */
void mp6_display_set_vsync(int on)
{
#ifdef __EMSCRIPTEN__
    /* The web can't tear: a canvas reaches the screen once per refresh, so
         * "vsync off" only drew extra frames the browser discarded. Always on. */
    const int want = 1;
    (void)on;
#elif defined(__ANDROID__)
    /* Android composites every surface, so nothing tears either way, and FIFO
         * blocked the render worker on each present (S22+ at 120 Hz: 42% of refreshes
         * without a new frame vs 18% with MAILBOX). Always MAILBOX; the row is hidden. */
    const int want = 0;
    (void)on;
#else
    const int want = on ? 1 : 0;
#endif
    if (want == s_dispVsyncOn) return; /* re-selecting the current value is free */
    s_dispVsyncOn = want;
    mp6_display_cache_invalidate();
    aurora_enable_vsync(want ? (_Bool)1 : (_Bool)0);
}

/* THE LAUNCH SEED -- the first of the latch's two writers. Priming it with the
 * output the window actually came up on is what makes the FIRST genuine
 * crossing an edge; see the latch's own comment for the measurement that
 * proved the unseeded latch swallowed it. */
static void mp6_display_seed_latch_to(SDL_DisplayID id)
{
    if (id == 0) return;
    s_dispLastDisplay = id;
    s_dispHaveLastDisplay = 1;
    mp6_display_cache_invalidate();
}

/* Act on an output crossing. A drag changes no size, so Aurora's resize is a
 * no-op and the swapchain stays tied to the old output. A Configure with the
 * same parameters reuses the DXGI swapchain, so the present mode is flipped:
 * this half requests the opposite mode, and the next event drain restores it
 * (two calls back to back would both see the original mode, since Aurora
 * applies each when its event is dequeued). Edge-triggered only: each forced
 * reconfigure drains the render worker. */
static void mp6_display_follow_crossing(SDL_DisplayID was, SDL_DisplayID now,
                                        const char *why)
{
    s_dispLastDisplay = now;
    s_dispHaveLastDisplay = 1;
    mp6_display_cache_invalidate();
    (void)was;
    (void)why;
    aurora_enable_vsync(s_dispVsyncOn ? (_Bool)0 : (_Bool)1);
    s_dispPendingRestore = 1;
}

/* The flip's second half, at the next event drain. One compare when nothing
 * is pending. */
void mp6_display_pump_pending_reconfigure(void)
{
    mp6_launcher_apply_pending_settings();
    if (!s_dispPendingRestore) return;
    s_dispPendingRestore = 0;
    aurora_enable_vsync(s_dispVsyncOn ? (_Bool)1 : (_Bool)0);
}

/* Observes the two window events this module cares about and nothing else.
 * SDL-typed, so it is declared at its call sites rather than in
 * include/mp6_display.h (which console_stats.c includes in the headless
 * build too) -- the same local-extern idiom mp6_launcher_forward_sdl_event
 * already uses one function below. */
void mp6_display_note_sdl_event(const SDL_Event *ev)
{
    if (ev == NULL) return;

    if (ev->type == SDL_EVENT_WINDOW_MOVED) {
        s_dispWinX = ev->window.data1;
        s_dispWinY = ev->window.data2;
        s_dispHaveWinPos = 1;
        return;
    }

    if (ev->type != SDL_EVENT_WINDOW_DISPLAY_CHANGED) return;

    {
        const SDL_DisplayID now = (SDL_DisplayID)ev->window.data1;
        if (now == 0) return;
        /* The latch is seeded at init from the window's own launch output, so
         * an unseeded latch here means SDL answered nothing at init -- treat
         * this event as the seed rather than as an edge, exactly as before. */
        if (!s_dispHaveLastDisplay) {
            mp6_display_seed_latch_to(now);
            return;
        }
        if (now == s_dispLastDisplay) return;
        mp6_display_follow_crossing(s_dispLastDisplay, now, "window moved");
    }
}

/* The last window position seen this session, for the config flush at clean
 * shutdown. Returns 0 when no move was ever observed, so a window that never
 * moved does not overwrite a saved position with its launch value. */
int mp6_display_window_pos_get(int *outX, int *outY)
{
    if (!s_dispHaveWinPos) return 0;
    if (outX != NULL) *outX = s_dispWinX;
    if (outY != NULL) *outY = s_dispWinY;
    return 1;
}


void mp6_display_init(int vsyncOn)
{
    extern SDL_Window *mp6_aspect_window(void);
    SDL_Window *win;
    s_dispVsyncOn = vsyncOn ? 1 : 0;
    mp6_display_cache_invalidate();
    /* SEED THE CROSS-OUTPUT LATCH from the output the window actually came up
     * on. Requires a real SDL_Window, which is why main_native.c calls this
     * AFTER mp6_bridge_window_policy_init() (the earliest point the handle is
     * stashed) rather than immediately after aurora_initialize(). A NULL handle
     * degrades to the old behaviour: the first DISPLAY_CHANGED event seeds
     * instead, and is not treated as an edge. */
    win = mp6_aspect_window();
    if (win != NULL) mp6_display_seed_latch_to(SDL_GetDisplayForWindow(win));
}

/* Move the window to the resolved launch output, now that it exists. A no-op
 * without a resolved position or when Aurora already honored it. The move is
 * a crossing (the surface was configured on the default output), so it runs
 * the flip once. */
void mp6_display_apply_launch_pos(void)
{
    extern SDL_Window *mp6_aspect_window(void);
    SDL_Window *win;
    SDL_DisplayID before, after;
    int x, y, curX = 0, curY = 0;

    if (!s_dispHaveLaunchPos) return;
    win = mp6_aspect_window();
    if (win == NULL) return;
    x = s_dispLaunchX;
    y = s_dispLaunchY;

    /* The resolver centred a client rectangle without frame sizes; now that a
         * window exists, keep the caption on screen. */
    {
        SDL_Point centre;
        SDL_DisplayID target;
        SDL_Rect usable;
        int w = 0, h = 0, bt = 0, bl = 0, bb = 0, br = 0;
        SDL_GetWindowSize(win, &w, &h);
        centre.x = x + w / 2;
        centre.y = y + h / 2;
        target = SDL_GetDisplayForPoint(&centre);
        if (target != 0 && SDL_GetDisplayUsableBounds(target, &usable)) {
            if (!SDL_GetWindowBordersSize(win, &bt, &bl, &bb, &br)) { bt = 0; bl = 0; }
            if (y - bt < usable.y) y = usable.y + bt;
            if (x - bl < usable.x) x = usable.x + bl;
        }
    }

    if (SDL_GetWindowPosition(win, &curX, &curY) && curX == x && curY == y) {
        printf("[MP6-DISPLAY] window already at (%d,%d) -- aurora honored the "
               "resolved position, no move needed\n", x, y);
        fflush(stdout);
        return;
    }

    before = SDL_GetDisplayForWindow(win);
    if (!SDL_SetWindowPosition(win, x, y)) {
        printf("[MP6-DISPLAY] SDL_SetWindowPosition(%d,%d) failed (%s) -- the "
               "window stays where the OS put it\n", x, y, SDL_GetError());
        fflush(stdout);
        return;
    }
    /* Block until the move is real: the answer to "which output is it on now"
     * is the whole point of the next few lines, and SDL_SetWindowPosition is
     * documented as possibly asynchronous (SDL_video.h:1762). */
    SDL_SyncWindow(win);
    SDL_GetWindowPosition(win, &curX, &curY);
    after = SDL_GetDisplayForWindow(win);
    printf("[MP6-DISPLAY] moved the window to (%d,%d) after aurora created it "
           "(landed at (%d,%d)) -- aurora's create path discards negative "
           "positions\n", x, y, curX, curY);
    fflush(stdout);
    if (after != 0 && after != before) {
        mp6_display_follow_crossing(before, after, "launch placement");
    }
}

/* Launch output selection (video.display / window_x / window_y), before
 * aurora_initialize because Aurora creates and shows the window inside it.
 * The video subsystem is quit again so Aurora's own init stays fresh (its
 * orientation hint must precede init); display IDs don't survive that, hence
 * absolute desktop positions. */
#ifndef __ANDROID__
static int mp6_display_pick_by_name(const SDL_DisplayID *ids, int count,
                                    const char *want)
{
    int i;
    if (want == NULL || want[0] == '\0') return -1;
    for (i = 0; i < count; ++i) {
        const char *name = SDL_GetDisplayName(ids[i]);
        if (name == NULL) continue;
        if (SDL_strcasecmp(name, want) == 0) return i;
    }
    /* Case-insensitive substring match, which also resolves names truncated by
         * video.display's 64-byte limit. */
    for (i = 0; i < count; ++i) {
        const char *name = SDL_GetDisplayName(ids[i]);
        const char *hay;
        size_t nWant;
        if (name == NULL) continue;
        nWant = strlen(want);
        for (hay = name; *hay != '\0'; ++hay) {
            if (SDL_strncasecmp(hay, want, nWant) == 0) return i;
        }
    }
    return -1;
}
#endif /* !__ANDROID__ */

int mp6_display_select(const char *name)
{
#ifdef __ANDROID__
    (void)name;
    return 0;
#else
    extern SDL_Window *mp6_aspect_window(void);
    SDL_Window *win = mp6_aspect_window();
    SDL_DisplayID *ids, target = 0, before, actual;
    SDL_Rect bounds;
    int count = 0, i, w, h, fullscreen;
    double bestHz = -1.0;
    if (!win || !name) return 0;
    ids = SDL_GetDisplays(&count);
    if (!ids || count == 0) { SDL_free(ids); return 0; }
    if (SDL_strcasecmp(name, "primary") == 0) {
        target = SDL_GetPrimaryDisplay();
    } else if (SDL_strcasecmp(name, "auto") == 0) {
        for (i = 0; i < count; ++i) {
            const SDL_DisplayMode *mode = mp6_display_mode_now(ids[i], NULL);
            double hz = mode ? mode->refresh_rate : 0.0;
            if (hz > bestHz) { bestHz = hz; target = ids[i]; }
        }
    } else {
        i = mp6_display_pick_by_name(ids, count, name);
        if (i >= 0) target = ids[i];
    }
    SDL_free(ids);
    if (!target || !SDL_GetDisplayUsableBounds(target, &bounds)) return 0;
    before = SDL_GetDisplayForWindow(win);
    if (before == target) return 1;
    fullscreen = (SDL_GetWindowFlags(win) & SDL_WINDOW_FULLSCREEN) != 0;
    if (fullscreen && !SDL_SetWindowFullscreen(win, false)) return 0;
    SDL_SyncWindow(win);
    SDL_GetWindowSize(win, &w, &h);
    if (!SDL_SetWindowPosition(win, bounds.x + (bounds.w > w ? (bounds.w-w)/2 : 0),
                                  bounds.y + (bounds.h > h ? (bounds.h-h)/2 : 0))) {
        if (fullscreen) SDL_SetWindowFullscreen(win, true);
        return 0;
    }
    SDL_SyncWindow(win);
    if (fullscreen) {
        SDL_SetWindowFullscreen(win, true);
        SDL_SyncWindow(win);
    }
    actual = SDL_GetDisplayForWindow(win);
    if (actual && actual != before) mp6_display_follow_crossing(before, actual, "settings");
    return actual == target;
#endif
}

int mp6_display_resolve_launch_pos(int launcherMode, unsigned int reqW,
                                   unsigned int reqH, int *outX, int *outY)
{
#ifdef __ANDROID__
    (void)launcherMode; (void)reqW; (void)reqH; (void)outX; (void)outY;
    return 0; /* one display, and no desktop coordinates to speak of */
#else
    extern const char *mp6_launcher_cfg_display(void);
    extern int mp6_launcher_cfg_window_pos(int *x, int *y);
    const char *envDisplay = getenv("MP6_WINDOW_DISPLAY");
    const char *cfgDisplay = "auto";
    int savedX = -1, savedY = -1, haveSaved = 0;
    int count = 0, chosen = -1, ok = 0;
    SDL_DisplayID *ids = NULL;
    const char *reason = "highest refresh";
    int effW, effH;

    if (outX == NULL || outY == NULL) return 0;
    /* Automation placement must stay bit-for-bit what it was: no config read,
     * no enumeration, no printed line -- unless the run explicitly opts in
     * with the env lever, the same shape MP6_WINDOW_SIZE already has. */
    if (!launcherMode && (envDisplay == NULL || envDisplay[0] == '\0')) return 0;

    if (launcherMode) {
        cfgDisplay = mp6_launcher_cfg_display();
        haveSaved = mp6_launcher_cfg_window_pos(&savedX, &savedY);
    }
    if (envDisplay == NULL || envDisplay[0] == '\0') {
        /* "primary" is the explicit opt-out: today's OS-default placement,
         * byte-for-byte, and the control arm every measurement compares
         * against. */
        if (cfgDisplay != NULL && SDL_strcasecmp(cfgDisplay, "primary") == 0) return 0;
    }

    /* aurora's own create_window() defaulting, mirrored (lib/window.cpp:
     * 301-312): a zero request becomes 1280x960, and anything smaller than
     * 640x480 is clamped up. Centering against the wrong rectangle centers in
     * the wrong place. */
    effW = (reqW > 0u) ? (int)reqW : 1280;
    effH = (reqH > 0u) ? (int)reqH : 960;
    if (effW < 640) effW = 640;
    if (effH < 480) effH = 480;

    if (!SDL_InitSubSystem(SDL_INIT_VIDEO)) return 0;
    ids = SDL_GetDisplays(&count);
    if (ids == NULL || count <= 0) {
        if (ids != NULL) SDL_free(ids);
        SDL_QuitSubSystem(SDL_INIT_VIDEO);
        return 0;
    }

    /* RESOLUTION ORDER, one place, no hidden precedence:
     *   MP6_WINDOW_DISPLAY  >  saved window_x/y  >  video.display  >  no change */
    if (envDisplay != NULL && envDisplay[0] != '\0') {
        /* A 1-based index or a name/substring, mirroring MP6_WINDOW_SIZE's
         * lever shape. This is the ONLY way an automation run opts in. */
        char *end = NULL;
        long idx = strtol(envDisplay, &end, 10);
        if (end != envDisplay && (end == NULL || *end == '\0') &&
            idx >= 1 && idx <= (long)count) {
            chosen = (int)idx - 1;
        } else {
            chosen = mp6_display_pick_by_name(ids, count, envDisplay);
        }
        if (chosen >= 0) reason = "MP6_WINDOW_DISPLAY";
    }

    if (chosen < 0 && haveSaved && savedX > -32768 && savedY > -32768) {
        /* STALE-POSITION REFUSAL. A saved position is only usable while the
         * desktop it described still exists: unplugging a monitor would
         * otherwise leave the window permanently invisible. Require the
         * window's CENTRE to land inside some output's usable bounds. */
        const int cx = savedX + effW / 2, cy = savedY + effH / 2;
        int i, inside = 0;
        for (i = 0; i < count; ++i) {
            SDL_Rect usable;
            if (!SDL_GetDisplayUsableBounds(ids[i], &usable)) continue;
            if (cx >= usable.x && cx < usable.x + usable.w &&
                cy >= usable.y && cy < usable.y + usable.h) {
                inside = 1;
                break;
            }
        }
        if (inside) {
            *outX = savedX;
            *outY = savedY;
            /* Stash for the post-creation re-apply -- see
             * mp6_display_apply_launch_pos(). A saved position on a
             * left-of-primary output is negative too, so this path needs the
             * bypass just as much as the auto one. */
            s_dispLaunchX = savedX;
            s_dispLaunchY = savedY;
            s_dispHaveLaunchPos = 1;
            printf("[MP6-DISPLAY] chose saved position (%d,%d) for a %dx%d window "
                   "-- saved position\n", savedX, savedY, effW, effH);
            fflush(stdout);
            SDL_free(ids);
            SDL_QuitSubSystem(SDL_INIT_VIDEO);
            return 1;
        }
        printf("[MP6-DISPLAY] saved position (%d,%d) is off-desktop -- falling back "
               "to auto\n", savedX, savedY);
        fflush(stdout);
    }

    if (chosen < 0 && launcherMode && cfgDisplay != NULL &&
        SDL_strcasecmp(cfgDisplay, "auto") != 0) {
        chosen = mp6_display_pick_by_name(ids, count, cfgDisplay);
        if (chosen >= 0) {
            reason = "video.display";
        } else {
            printf("[MP6-DISPLAY] video.display=\"%s\" matches no attached output "
                   "-- falling back to auto\n", cfgDisplay);
            fflush(stdout);
        }
    }

    if (chosen < 0) {
        /* "auto": the attached output with the highest refresh. Ties keep the
         * first enumerated one, which is SDL's primary-first order. */
        int i, bestMilli = -1;
        for (i = 0; i < count; ++i) {
            const int milli = mp6_display_milli_hz(mp6_display_mode_now(ids[i], NULL));
            if (milli > bestMilli) {
                bestMilli = milli;
                chosen = i;
            }
        }
        reason = "highest refresh";
    }

    if (chosen >= 0) {
        SDL_Rect usable;
        if (SDL_GetDisplayUsableBounds(ids[chosen], &usable)) {
            const char *name = SDL_GetDisplayName(ids[chosen]);
            const SDL_DisplayMode *mode = mp6_display_mode_now(ids[chosen], NULL);
            /* USABLE bounds, not full bounds: they exclude the taskbar, so a
             * centered window's caption cannot start underneath it. The two
             * clamps keep a window LARGER than the output from being pushed
             * above/left of the usable origin, which is the exact shape of the
             * "looks borderless, frame parked off-desktop" failure. */
            int x = usable.x + (usable.w - effW) / 2;
            int y = usable.y + (usable.h - effH) / 2;
            if (x < usable.x) x = usable.x;
            if (y < usable.y) y = usable.y;
            *outX = x;
            *outY = y;
            /* Stash for the post-creation re-apply. THIS is the path the whole
             * feature exists for and the one aurora's negative-position
             * sentinel silently discarded. */
            s_dispLaunchX = x;
            s_dispLaunchY = y;
            s_dispHaveLaunchPos = 1;
            printf("[MP6-DISPLAY] chose \"%s\" %dx%d@%.3f Hz at (%d,%d) for a %dx%d "
                   "window -- %s\n",
                   (name != NULL) ? name : "display",
                   (mode != NULL) ? mode->w : 0, (mode != NULL) ? mode->h : 0,
                   (double)mp6_display_milli_hz(mode) / 1000.0, x, y, effW, effH,
                   reason);
            fflush(stdout);
            ok = 1;
        }
    }

    SDL_free(ids);
    SDL_QuitSubSystem(SDL_INIT_VIDEO);
    return ok;
#endif /* __ANDROID__ */
}


static void mp6_window_metrics_invalidate(void);

static void mp6_dispatch_aurora_events(const AuroraEvent *event)
{
    /* SDL has just applied resize/DPI/orientation events. All camera and HUD
     * queries until the next event pump share these physical dimensions. */
    mp6_window_metrics_invalidate();
    /* The cross-output flip's second half (section 2b). Runs here because this
     * is a DRAIN BOUNDARY: aurora_update() has already processed the
     * RefreshSurface the first half pushed, so the restore issued now is a
     * genuinely different surface configuration rather than a duplicate of one
     * Dawn would reuse. One integer compare on every other frame. */
    mp6_display_pump_pending_reconfigure();
    while (event != NULL && event->type != AURORA_NONE) {
        if (event->type == AURORA_EXIT) {
            mp6_clean_shutdown_exit("window closed");
        }
        if (event->type == AURORA_SDL_EVENT) {
            mp6_latch_key_down_event(&event->sdl);
            mp6_latch_savestate_key_event(&event->sdl);
            mp6_latch_menu_key_event(&event->sdl); /* F10 / Esc in-game menu toggle */
            { /* in-game UI + freecam event forwards -- both inert unless the
               * launcher/freecam actually armed them (launcher mode only). */
                extern void mp6_launcher_forward_sdl_event(const SDL_Event *ev);
                extern void mp6_freecam_input_event(const SDL_Event *ev);
                mp6_launcher_forward_sdl_event(&event->sdl);
                mp6_freecam_input_event(&event->sdl);
            }
            /* Cross-output swapchain follow + window-position cache (section
             * 2b). Inert until the window actually crosses to a different
             * display or is moved, so an automation run prints nothing and
             * reconfigures nothing. Declared locally rather than in
             * include/mp6_display.h because it is SDL-typed and that
             * header is included by a TU that also links --headless. */
            {
                extern void mp6_display_note_sdl_event(const SDL_Event *ev);
                mp6_display_note_sdl_event(&event->sdl);
            }
#if defined(__ANDROID__) || defined(__EMSCRIPTEN__) /* touch controls: Android + browser */
            mp6_touch_pad_event(&event->sdl); /* finger tracking (touch_pad.cpp) */
#endif
        }
        ++event;
    }
    g_uiOwnedEscAtLastPump = mp6_launcher_menu_visible() || mp6_console_captures_input();
}

#ifdef __ANDROID__
typedef struct {
    const AuroraEvent *events;
} Mp6AndroidFrameGate;

static void mp6_frame_gate_pump_events(void *user)
{
    Mp6AndroidFrameGate *gate = (Mp6AndroidFrameGate *)user;
    const AuroraEvent *event;
    gate->events = aurora_update();
    /* Exit is a host lifecycle event and must remain responsive even while no
     * surface exists.  Game-facing key/touch/freecam delivery is deferred to
     * the successful try-begin below. */
    for (event = gate->events; event != NULL && event->type != AURORA_NONE; ++event) {
        if (event->type == AURORA_EXIT) mp6_clean_shutdown_exit("window closed");
    }
}

static int mp6_frame_gate_try_begin(void *user)
{
    Mp6AndroidFrameGate *gate = (Mp6AndroidFrameGate *)user;
    if (!aurora_begin_frame()) {
        /* Events pumped while there is no presentable frame are deliberately
         * not delivered to game/UI callbacks.  Also forget pre-suspend finger
         * state and one-tick latches: their UP/CANCELED events may be among the
         * discarded batches, and retaining them would create a stuck input on
         * the first resumed tick. */
        mp6_aurora_input_reset_transients();
        return 0;
    }
    mp6_dispatch_aurora_events(gate->events);
    return 1;
}

static void mp6_frame_gate_idle(void *user)
{
    (void)user;
    /* Keep a failed surface-refresh/admission loop from busy-spinning while
     * still pumping AURORA_EXIT with millisecond-scale responsiveness. */
    mp6_host_sleep_ns(1000000ull);
}
#endif

void VIWaitForRetrace(void)
{
    int frameBegan = 0;
    /* The tick about to start was armed for the frame thread
     * (include/mp6_frame_thread.h): no frame is begun on this thread. */
    int ftArmed = 0;
    int64_t fiEntryNs = (int64_t)mp6_host_monotonic_ns();
#ifdef __ANDROID__
    Mp6AndroidFrameGate androidGate = { NULL };
#endif
    int gated = 0; /* Android: the lifecycle gate opened this tick's frame */
    mp6_msm_collect_finished();
    /* A tick recorded for the frame thread: the two threads meet here.
     * Everything up to mp6_ft_resume() runs with the frame thread parked, the
     * next tick's arming included, so that it is back at work for the whole
     * time this thread then sleeps and simulates. */
    if (g_frameOpen && mp6_ft_recorded()) {
        mp6_ft_seal_wait(g_fiTickReturnNs);
        mp6_ft_park();
        { extern void mp6_launcher_frame_overlay(void); mp6_launcher_frame_overlay(); }
        mp6_gx_close_stale_primitive("closing it before the tick is sealed");
        mp6_ft_seal();
        mp6_fi_note_tick_times(g_fiTickReturnNs, fiEntryNs);
        mp6_fi_note_frame_end();
        g_frameOpen = false;
        /* The next tick's own preparations, while nothing else runs. */
        {
            /* A pause (the app sent to the background) may have swallowed the
             * release of whatever was held: forget fingers and one-tick
             * latches, as the frame gate does for a tick of this thread's. */
            const AuroraEvent *events = aurora_update();
            const AuroraEvent *event;
            int paused = 0;
            for (event = events; event != NULL && event->type != AURORA_NONE; ++event) {
                if (event->type == AURORA_PAUSED || event->type == AURORA_UNPAUSED) paused = 1;
            }
            mp6_dispatch_aurora_events(events);
            if (paused) mp6_aurora_input_reset_transients();
        }
        mp6_widescreen_apply_render_width(mp6_widescreen_render_width());
        mp6_widescreen_reapply();
        if (g_preRetraceCB) {
            g_preRetraceCB((u32)mp6_tick_count);
        }
        if (mp6_ft_begin_tick()) {
            ftArmed = 1;
            g_frameOpen = true;
            mp6_ft_resume(1); /* waits for the sealed tick's frame and the pair's first */
        } else {
            /* This thread decodes the next tick itself: the frame thread
             * catches the renderer up and stays parked. */
            mp6_ft_resume(1);
            mp6_ft_park();
        }
        mp6_ft_handover_done();
    } else
    if (g_frameOpen) {
        /* Optional FPS overlay, drawn into the frame about to present; launcher mode
                 * only. */
        { extern void mp6_launcher_frame_overlay(void); mp6_launcher_frame_overlay(); }
        mp6_gx_close_stale_primitive("closing it before aurora_end_frame()");
        { extern void mp6_ft_tick_decode(void); mp6_ft_tick_decode(); } /* a tick that only recorded */
        mp6_rt_end_frame();
        aurora_end_frame();
        mp6_fi_note_tick_times(g_fiTickReturnNs, fiEntryNs); /* game slice of this tick */
        mp6_fi_note_frame_end(); /* Unlocked FPS: seal tick N's retained GX stream,
                                  * snapshot camera-cut history, and timestamp its present */
        g_frameOpen = false;
    }

    /* Pace ticks to the design rate (section 8 above; default 60Hz,
     * MP6_TICK_HZ=0 restores the legacy free-run path).
     * Placed AFTER the present (frame N reaches the display as early as
     * possible; the vsync block it just paid is absorbed by the absolute
     * deadline) and BEFORE the event pump/keyboard-PAD refresh below, so
     * tick N+1's input is sampled at the START of its real 16.67ms slot,
     * not up to a full period stale. */
    mp6_tick_throttle_wait();

#ifdef __ANDROID__
    /* SDL/Aurora blocks here while the activity is paused.  If a transient
     * surface loss makes begin_frame decline, stay in this host-only gate and
     * pump lifecycle events until a real frame opens.  No retrace callback,
     * PAD sample, Freecam integration, widescreen/game write, or tick advance
     * occurs inside the gate. */
    /* A tick for the frame thread opens no frame of this thread's: it takes
     * the way every platform does below. */
    if (!ftArmed && !mp6_ft_would_arm())
    {
        int64_t tGate = (int64_t)mp6_host_monotonic_ns();
        if (mp6_fi_tick_frame_hidden(mp6_fi_smooth_hide_tick(), mp6_tick_quick_play_hide())) aurora_hide_next_frame(); /* Unlocked FPS smooth mode; Quick Party frame budget */
        (void)mp6_frame_gate_wait(mp6_frame_gate_pump_events,
                                  mp6_frame_gate_try_begin,
                                  mp6_frame_gate_idle, &androidGate);
        mp6_fi_note_begin_wait((int64_t)mp6_host_monotonic_ns() - tGate);
        frameBegan = 1;
        gated = 1;
    }
    /* Apply deferred motor commands from main-loop context (see the
     * mp6_PADControlMotor queue above) -- right after the event pump, on
     * the thread's real stack, where a JNI-reaching rumble is legal. */
    mp6_pad_motor_apply_pending();
#endif
    if (gated) {
        /* the gate pumped the events and opened the frame */
    } else
    if (ftArmed) {
        /* Events were handled with the frame thread parked; only the input
         * state is refreshed here, at the start of the tick's real slot. */
        SDL_PumpEvents();
        frameBegan = 1;
    } else
    mp6_dispatch_aurora_events(aurora_update());

    /* First width query after the event pump refreshes physical dimensions;
     * later model/HUD queries reuse them. The logical-width setter remains
     * immediate and idempotent, including on the first camera at boot. */
    if (!ftArmed) mp6_widescreen_apply_render_width(mp6_widescreen_render_width());

    /* Re-derive registered 3D backdrops and cameras for a live resize
         * (src/hsf/mp6_widescreen_extrude.c). */
    if (!ftArmed) mp6_widescreen_reapply();

    if (!ftArmed && g_preRetraceCB) {
        g_preRetraceCB((u32)mp6_tick_count);
    }

    if (!gated) {
    if (!ftArmed && mp6_ft_begin_tick()) {
        /* The first tick handed to the frame thread: it has no sealed tick to
         * decode yet and goes on with the pair this thread left it. */
        ftArmed = 1;
        frameBegan = 1;
        g_frameOpen = true;
        mp6_ft_resume(0);
    }
    if (!ftArmed) {
        int64_t tBegin = (int64_t)mp6_host_monotonic_ns();
#ifdef _WIN32
        const uint64_t recovery = aurora_frame_output_recovery_pending();
        if (recovery) {
            /* A real raster frame must reach Present before retained RT replays resume. */
            (void)mp6_fi_tick_frame_hidden(0, 0);
            frameBegan = aurora_begin_frame_with_output_recovery(recovery) ? 1 : 0;
        } else
#endif
        {
            if (mp6_fi_tick_frame_hidden(mp6_fi_smooth_hide_tick(), mp6_tick_quick_play_hide())) aurora_hide_next_frame();
            frameBegan = aurora_begin_frame() ? 1 : 0;
        }
#ifdef __EMSCRIPTEN__
        /* Web: when no frame opened, hold the tick until one does. Otherwise, after
                 * Safari withheld GPU buffers (back from the home screen) the game kept
                 * running unseen and queued hundreds of MB of GX commands. Events still pump. */
        if (!frameBegan) {
            const int64_t holdStart = (int64_t)mp6_host_monotonic_ns();
            int64_t lastLog = holdStart;
            while (!frameBegan) {
                emscripten_sleep(8);
                (void)aurora_update();
                mp6_aurora_input_reset_transients();
                frameBegan = aurora_begin_frame() ? 1 : 0;
                const int64_t now = (int64_t)mp6_host_monotonic_ns();
                if (!frameBegan && now - lastLog >= 2000000000ll) {
                    lastLog = now;
                    printf("[MP6-FRAME] no frame for %lld ms: %s\n", (long long)((now - holdStart) / 1000000),
                           aurora_begin_frame_fail_reason());
                    fflush(stdout);
                }
            }
            if ((int64_t)mp6_host_monotonic_ns() - holdStart >= 500000000ll) {
                printf("[MP6-FRAME] frame resumed after %lld ms\n",
                       (long long)(((int64_t)mp6_host_monotonic_ns() - holdStart) / 1000000));
                fflush(stdout);
            }
        }
#endif
        mp6_fi_note_begin_wait((int64_t)mp6_host_monotonic_ns() - tBegin);
    }
    }
#if defined(__ANDROID__) || defined(__EMSCRIPTEN__)
    /* The touch controls of a tick recorded for the frame thread: drawn into
     * the UI frame mp6_ft_begin_tick opened, which is kept at the tick's seal
     * and shown by every frame built from it. */
    if (ftArmed) mp6_touch_pad_draw();
#endif
    if (frameBegan && !ftArmed) {
        g_frameOpen = true;
        mp6_fi_note_frame_begin(); /* Unlocked FPS: arm retained-stream capture */
#if defined(__ANDROID__) || defined(__EMSCRIPTEN__) /* touch controls: Android + browser */
        /* Draw the touch overlay into the just-opened ImGui frame
         * (aurora ran ImGui::NewFrame inside the successful
         * aurora_begin_frame above; the overlay's foreground draw list is
         * frozen+composited over the game by the NEXT call's
         * aurora_end_frame). Guarded by the begin_frame result: on a
         * skipped frame (backgrounded/surface-lost) there is no open
         * ImGui frame to draw into. */
        mp6_touch_pad_draw();
#endif
    }
    /* On Windows, aurora_begin_frame() returning false (window minimized, etc.) just
     * means this logical tick renders nothing new -- the NEXT call's step
     * 1 correctly sees g_frameOpen still false and skips ending a frame
     * that was never opened, then tries begin_frame() again. In a
     * normal run this returns true on every tick -- the frame loop
     * genuinely cycles. Android never reaches this point without a successful
     * begin: its lifecycle gate above suspends the logical tick instead. */

    { /* freecam: sample keyboard/stick + drain event deltas ONCE per tick,
       * at the same input-sampling point as the keyboard-PAD pump below
       * (include/mp6_freecam.h; inert unless the Mods toggle is on). */
        extern void mp6_freecam_input_tick(void);
        mp6_freecam_input_tick();
    }
    mp6_pump_keyboard_to_pad();
    /* Mic backends start/stop only here, on the main loop's real stack
     * (JNI and COM must never run on a HuPrc coroutine stack). */
    mp6_mic_host_pump();
    if (g_postRetraceCB) {
        g_postRetraceCB((u32)mp6_tick_count);
    }

    g_fiTickReturnNs = (int64_t)mp6_host_monotonic_ns();

    mp6_tick_advance();
}

/* ---------------------------------------------------------------------
 * 3. MTX/VEC renames to Aurora's C_MTX/C_VEC functions (identical plain-float
 * types). Aurora's mtx.h maps these names to C_* by macro, which would also
 * rename the definitions below into duplicates, hence the #undefs.
 * --------------------------------------------------------------------- */
#include "../os/sdk_math_aliases.inc"

/* ---------------------------------------------------------------------
 * 5. GXBegin/GXEnd tolerance.
 * Hu3DZClear, WipeDissolve and WipeViewShift stream exactly their declared
 * vertices and never call GXEnd, which real hardware doesn't need; Aurora
 * fails on the next GXBegin. This is original game behaviour, not a bug, so
 * mp6_GXBegin closes an open primitive first, and the frame end does too.
 * --------------------------------------------------------------------- */
static bool g_gxOpen = false;

static void mp6_gx_close_stale_primitive(const char *context)
{
    if (!g_gxOpen) {
        return;
    }
    GXEnd();
    g_gxOpen = false;
}

void mp6_GXBegin(GXPrimitive type, GXVtxFmt vtxfmt, u16 nverts)
{
    mp6_gx_close_stale_primitive("closing it before the next GXBegin");
    /* See mp6_GXSetArray3's own comment (section 1 above) -- grows any
     * GXSetArray-registered array to cover this draw's real vertex count
     * before the draw itself opens. */
    mp6_gx_array_slots_grow_for_draw(nverts);
    g_gxOpen = true;
    GXBegin(type, vtxfmt, nverts);
}

void mp6_GXEnd(void)
{
    if (!g_gxOpen) {
        /* A stray GXEnd with nothing open is the mirror image of the same
         * "real hardware doesn't track this the way Aurora does" gap --
         * tolerate it silently rather than forwarding to Aurora's real
         * GXEnd(), which could just as easily assert in the opposite
         * direction. Not observed in practice (this branch has never
         * fired in any run so far), but safe by construction either way. */
        return;
    }
    g_gxOpen = false;
    GXEnd();
}

/* dolphin_compat.h's own `#define
 * GXCallDisplayList mp6_GXCallDisplayList` routes every decomp (and
 * GXFastCallDisplayList) call here first -- the display-list-replay half
 * of the draw-call bisect harness, same counter/hide mechanism as
 * mp6_GXBegin/mp6_GXEnd above, just self-contained in one call (no
 * separate open/close pairing exists for this shape). */
void mp6_GXCallDisplayList(const void *list, u32 nbytes)
{
    GXCallDisplayList(list, nbytes);
}

/* ---------------------------------------------------------------------
 * W. Window placement and aspect.
 * (a) An exact 0,0 client position puts the caption off-screen, so
 *     main_native.c uses OS-default placement and window_policy_init rescues a
 *     caption that still lands off-screen.
 * (b) Aurora sized the content framebuffer to the window, stretching the
 *     640x480 scene. AuroraSetViewportPolicy(FIT) letterboxes it to the VI
 *     aspect; it is applied right before GameMain() because it also changes
 *     what the RmlUi launcher lays out against.
 * Interactive resizes are also held to 4:3 (SDL_SetWindowAspectRatio);
 * MP6_FREE_ASPECT=1 skips both aspect measures.
 * --------------------------------------------------------------------- */

/* Stashed by mp6_bridge_window_policy_init below (the earliest point a
 * real SDL_Window* is available), consumed by
 * mp6_widescreen_render_width() further down to query the LIVE window
 * size on every call -- interactive resizes must keep tracking, not just
 * the size at boot, and this is the one place a real SDL_Window* is
 * available this early with no extra plumbing. */
static SDL_Window *g_mp6AspectWindow = NULL;
static SDL_Window *g_mp6MetricsWindow;
static int g_mp6MetricsWidth, g_mp6MetricsHeight, g_mp6MetricsValid;

static void mp6_window_metrics_invalidate(void)
{
    g_mp6MetricsValid = 0;
}

static int mp6_window_metrics_get(int *width, int *height)
{
    if (g_mp6AspectWindow == NULL) return 0;
    if (!g_mp6MetricsValid || g_mp6MetricsWindow != g_mp6AspectWindow) {
        int w, h;
        if (!SDL_GetWindowSizeInPixels(g_mp6AspectWindow, &w, &h) || w <= 0 || h <= 0)
            return 0; /* Retry a temporarily unavailable/restoring surface. */
        g_mp6MetricsWindow = g_mp6AspectWindow;
        g_mp6MetricsWidth = w;
        g_mp6MetricsHeight = h;
        g_mp6MetricsValid = 1;
    }
    *width = g_mp6MetricsWidth;
    *height = g_mp6MetricsHeight;
    return 1;
}

/* The one reader outside this section is mp6_render_res_get() (section 2,
 * compiled above this point), which needs the SAME handle so the HUD's
 * RenderRes row and mp6_widescreen_render_width() can never disagree about
 * which window they mean. */
SDL_Window *mp6_aspect_window(void) { return g_mp6AspectWindow; }

void mp6_bridge_window_policy_init(void *sdlWindowPtr)
{
    SDL_Window *window = (SDL_Window *)sdlWindowPtr;
    const char *freeAspect = getenv("MP6_FREE_ASPECT");
    bool aspectLocked = !(freeAspect != NULL && freeAspect[0] != '\0' && freeAspect[0] != '0');
    g_mp6AspectWindow = window; /* see the static's own comment above -- stash before the NULL check so later queries are consistent even if this call is ever a no-op below */
    mp6_window_metrics_invalidate();
    /* Config isn't loaded yet, so only MP6_WIDESCREEN can apply here; the launcher
         * re-applies the window shape once the setting is known. */
    bool widescreen = mp6_widescreen_enabled();

    if (window == NULL) {
        return; /* headless-ish/unexpected: nothing to police */
    }

    /* Window side only here: keep interactive resizes at 4:3 (or free,
     * under MP6_FREE_ASPECT or Widescreen) from the very first frame. The
     * CONTENT framebuffer fit (AuroraSetViewportPolicy) is applied
     * separately and later -- see mp6_bridge_apply_content_aspect_policy()
     * below. */
    if (widescreen) {
        SDL_SetWindowAspectRatio(window, 0.0f, 0.0f);
    } else if (aspectLocked) {
        if (!SDL_SetWindowAspectRatio(window, 4.0f / 3.0f, 4.0f / 3.0f)) {
        }
    } else {
        SDL_SetWindowAspectRatio(window, 0.0f, 0.0f);
    }

    /* Off-screen-caption rescue (defensive: with main_native.c's
     * windowPosX/Y=-1 the OS-default placement already keeps the whole
     * frame visible; this catches any WM/session-restore corner case so
     * "looks borderless at launch" can't come back). SDL positions are
     * client-area coords; the caption occupies [top - borderTop, top). */
    {
        int wx = 0, wy = 0;
        int borderTop = 0, borderLeft = 0, borderBottom = 0, borderRight = 0;
        SDL_Rect usable;
        SDL_DisplayID display = SDL_GetDisplayForWindow(window);
        if (SDL_GetWindowPosition(window, &wx, &wy) &&
            display != 0 && SDL_GetDisplayUsableBounds(display, &usable)) {
            /* Can fail on some backends/timing -- treat unknown borders as
             * zero-height (then only a client area itself above the usable
             * top triggers a move, which is still correct). */
            if (!SDL_GetWindowBordersSize(window, &borderTop, &borderLeft,
                                          &borderBottom, &borderRight)) {
                borderTop = 0;
                borderLeft = 0;
            }
            if (wy - borderTop < usable.y || wx - borderLeft < usable.x) {
                int nx = (wx - borderLeft < usable.x) ? usable.x + borderLeft : wx;
                int ny = (wy - borderTop < usable.y) ? usable.y + borderTop : wy;
                if (SDL_SetWindowPosition(window, nx, ny)) {
                }
            }
        }
    }
}

/* The content-fit half, applied right before GameMain() on every boot path so
 * the launcher composes against the real window. aspectLockedCfg: the saved
 * setting in launcher mode, 1 otherwise; MP6_FREE_ASPECT wins. */
void mp6_bridge_apply_content_aspect_policy(int aspectLockedCfg)
{
    mp6_window_metrics_invalidate();
    const char *freeAspect = getenv("MP6_FREE_ASPECT");
    bool envFree = freeAspect != NULL && freeAspect[0] != '\0' && freeAspect[0] != '0';
    bool aspectLocked = aspectLockedCfg != 0 && !envFree;
    /* mp6_widescreen_set_enabled() (src/main_native.c) must run
     * BEFORE this function for this to see the right value -- both are
     * called back-to-back, right before GameMain(), same call-timing
     * contract as every other setting in this file. MP6_FREE_ASPECT keeps
     * absolute top priority over BOTH widescreen and aspectLocked
     * (unchanged escape hatch: raw anisotropic stretch, for A/B
     * comparisons only). */
    bool widescreen = mp6_widescreen_enabled() && !envFree;

    if (envFree) {
        AuroraSetViewportPolicy(AURORA_VIEWPORT_STRETCH);
    } else if (widescreen) {
        /* Always FIT, never STRETCH: widescreen widens the logical framebuffer itself
                 * (mp6_widescreen_apply_render_width), so FIT fills the window with no
                 * bars and nothing is distorted. */
        AuroraSetViewportPolicy(AURORA_VIEWPORT_FIT);
    } else if (aspectLocked) {
        /* Sets a plain state flag + requests a deferred swapchain refit;
         * no GX FIFO write, no frame needs to be open. */
        AuroraSetViewportPolicy(AURORA_VIEWPORT_FIT);
    } else {
        AuroraSetViewportPolicy(AURORA_VIEWPORT_STRETCH);
    }
}

/* ---------------------------------------------------------------------
 * True widescreen (include/mp6_widescreen.h). Nothing is cached, so every
 * accessor sees a resize on its next call.
 * --------------------------------------------------------------------- */
static bool g_mp6WidescreenEnabled = false;

void mp6_widescreen_set_enabled(int enabled)
{
    mp6_window_metrics_invalidate();
    g_mp6WidescreenEnabled = enabled != 0;
}

int mp6_widescreen_enabled(void)
{
    /* The one on/off answer every widescreen consumer reads:
         *   1. the live latch, set before GameMain() and by the settings row;
         *   2. the enhancements seam (MP6_ENH_WIDESCREEN, preset, config), needed
         *      because window policy runs before the latch is set; automation
         *      publishes nothing, so it is 0 there;
         *   3. MP6_WIDESCREEN, which forces it on. */
    if (g_mp6WidescreenEnabled) {
        return 1;
    }
    if (mp6_enh_widescreen()) {
        return 1;
    }
    {
        /* Read once: this runs for every widened draw and sprite, and
         * getenv scans the environment under a lock (~3% of a board's
         * game-thread time with widescreen off). */
        static int forceWide = -1;
        if (forceWide < 0) {
            const char *value = getenv("MP6_WIDESCREEN");
            forceWide = (value != NULL && value[0] != '\0' && value[0] != '0') ? 1 : 0;
        }
        return forceWide;
    }
}

/* Rounds down to the nearest multiple of 16 -- matches the reference ROM
 * hack's own texture/framebuffer-width-alignment constraint
 * (WS_REFERENCE_STUDY.md section 7: 848 = round16(853.33)), generalized
 * to any width instead of hardcoded to one. */
static int mp6_align16_down(float v)
{
    int i = (int)v;
    return i & ~15;
}

int mp6_widescreen_render_width(void)
{
    int w, h;
    float liveAspect, raw;
    if (!mp6_widescreen_enabled() || !mp6_window_metrics_get(&w, &h)) {
        return 640; /* native/disabled, or can't read the window yet -- never guess wide */
    }
    liveAspect = (float)w / (float)h;
    raw = 480.0f * liveAspect; /* == 640 * (liveAspect / (4/3)) -- see mp6_widescreen.h */
    if (raw < 640.0f) {
        raw = 640.0f; /* never narrower than native (a taller-than-4:3 window doesn't shrink the render) */
    }
    /* Clamp only to the GPU's maxTextureDimension2D (parsed from Aurora's startup
         * log; 8192, the WebGPU minimum, if unseen). There is no fixed EFB here: the
         * logical width is only a ratio denominator in Aurora's copy scaling. */
    {
        int gpuMax = mp6_aurora_queried_max_texture_dimension_2d();
        float clampF = (float)(gpuMax > 0 ? gpuMax : 8192);
        if (raw > clampF) {
            raw = clampF;
        }
    }
    {
        int aligned = mp6_align16_down(raw);
        int result = aligned < 640 ? 640 : aligned;
        /* Sync RenderMode->fbWidth now: decomp camera patches pass this value as a
                 * viewport width, and the first camera setup runs before any tick could
                 * sync it, so Aurora would scale the widened viewport again (a 5120-wide
                 * window became a 40960 viewport). A no-op once synced. */
        mp6_widescreen_apply_render_width(result);
        return result;
    }
}

float mp6_widescreen_scale_factor(void)
{
    if (!mp6_widescreen_enabled()) {
        return 1.0f;
    }
    return (float)mp6_widescreen_render_width() / 640.0f;
}

float mp6_widescreen_half_width_delta(void)
{
    if (!mp6_widescreen_enabled()) {
        return 0.0f;
    }
    return (576.0f * mp6_widescreen_scale_factor() - 576.0f) / 2.0f;
}

/* Called every tick (VIWaitForRetrace below) so a live interactive resize
 * converges: mp6_widescreen_render_width() reads the post-event-pump window
 * size every time, and mp6_widescreen_apply_render_width() (decomp-side,
 * compat/decomp/src__game__init.c.patch) is a cheap no-op whenever nothing
 * actually changed since the last tick. */
extern void mp6_widescreen_apply_render_width(int newFbWidth);

/* ---------------------------------------------------------------------
 * 6. Debug-console placement (Windows): launching the exe without a parent
 * console allocates a new console window that can overlap the game window.
 * Move it clear, but only when this process is its sole owner, never a
 * terminal the user launched from.
 * --------------------------------------------------------------------- */
void mp6_bridge_post_window_init(void *sdlWindowPtr)
{
#ifndef _WIN32
    /* No console window concept on this platform -- the whole body below
     * is win32-only UI policy; stdout goes to the logcat pump instead. */
    (void)sdlWindowPtr;
#else
    SDL_Window *window = (SDL_Window *)sdlWindowPtr;
    HWND console = GetConsoleWindow();
    if (console == NULL || window == NULL) {
        return; /* no console (unusual subsystem/launch context) -- nothing to place */
    }

    DWORD ownerPids[2];
    DWORD attachedCount = GetConsoleProcessList(ownerPids, 2);
    if (attachedCount != 1) {
        printf("[BOOT] console is shared with another process (an interactive shell, most "
               "likely) -- leaving its window position alone\n");
        fflush(stdout);
        return;
    }

    int wx = 0, wy = 0, ww = 0, wh = 0;
    if (!SDL_GetWindowPosition(window, &wx, &wy) || !SDL_GetWindowSize(window, &ww, &wh)) {
        return;
    }

    SDL_Rect usable;
    SDL_DisplayID display = SDL_GetDisplayForWindow(window);
    if (display == 0 || !SDL_GetDisplayUsableBounds(display, &usable)) {
        /* Fallback: no display-bounds info -- synthesize a generous rect
         * that still lets the "directly below" placement below work. */
        usable.x = 0;
        usable.y = 0;
        usable.w = wx + ww + 640;
        usable.h = wy + wh + 480;
    }

    RECT consoleRect;
    if (!GetWindowRect(console, &consoleRect)) {
        return;
    }
    const int cw = consoleRect.right - consoleRect.left;
    const int ch = consoleRect.bottom - consoleRect.top;
    if (cw <= 0 || ch <= 0) {
        /* A redirected-output launch (this port's own test harnesses use
         * Start-Process -RedirectStandardOutput/-RedirectStandardError,
         * confirmed to hit this exact case) can hand back a degenerate
         * console window with no real screen area -- nothing meaningful
         * to reposition, and SetWindowPos with a zero size is a pointless
         * no-op at best. Bail out rather than move a window that isn't
         * really occupying any screen space. */
        return;
    }
    const int gap = 8;

    /* Prefer directly below the game window -- the exact placement that
     * fixes the reported "bottom edge" overlap most intuitively -- then
     * to the right, then clamp into the usable area's bottom-right
     * corner as a last resort on a display too small for either (still a
     * strict improvement over "wherever Windows happened to cascade it",
     * even though a vanishingly small display could theoretically still
     * clip at that point). */
    int x, y;
    if (wy + wh + gap + ch <= usable.y + usable.h) {
        x = wx;
        y = wy + wh + gap;
    } else if (wx + ww + gap + cw <= usable.x + usable.w) {
        x = wx + ww + gap;
        y = wy;
    } else {
        x = usable.x + usable.w - cw;
        y = usable.y + usable.h - ch;
    }
    if (x < usable.x) x = usable.x;
    if (y < usable.y) y = usable.y;

    SetWindowPos(console, NULL, x, y, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
    printf("[BOOT] repositioned debug console to (%d,%d) (size %dx%d) so it can't overlap the "
           "game window at (%d,%d) size %dx%d\n", x, y, cw, ch, wx, wy, ww, wh);
    fflush(stdout);
#endif /* _WIN32 -- see the #ifndef at the top of this function */
}
