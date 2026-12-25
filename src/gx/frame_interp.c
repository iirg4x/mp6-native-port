/* Unlocked FPS engine (design in include/mp6_unlocked_fps.h). Compiled against
 * Aurora's headers, windowed builds only.
 *   1. Capture: a drain sink appends every FIFO chunk of the tick's frame to a
 *      retained stream; streams N-1 and N rotate in grow-only buffers.
 *   2. Walk: commands are framed exactly like Aurora's FIFO reader (never a
 *      byte scan, since matrix loads share opcode 0x10 with every XF write).
 *      Draw strides come from tracked CP state seeded from Aurora's live
 *      layout at each frame begin. Any surprise fails the stream into "no
 *      replay", never a guess.
 *   3. Replay: in the throttle's idle window, rewrite a copy of N (paired pos
 *      matrices advanced, normal matrices recomputed, side-effect commands
 *      filtered) and present it as one extra Aurora frame. Admission is
 *      non-blocking. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include <aurora/aurora.h>
#include "mp6_frame_thread.h"
#include "parallel_for.h"
#include <stdatomic.h>
#include <SDL3/SDL.h> /* SDL_PumpEvents in the replay cycle (see mp6_fi_idle_present) */

#include <dolphin/gx/GXEnum.h>
#include <dolphin/gx/GXCommandList.h>
#include <dolphin/gx/GXAurora.h>

#include "mp6_unlocked_fps.h"
#include "mp6_fi_model.h" /* model generations, draw context, camera-cut history */
#include "mp6_fi_timing.h"
#include "mp6_ambient_occlusion.h"
#include "mp6_scene_post.h"
#include "mp6_raytracing.h" /* every platform: it stubs what only Windows has */
#ifdef _WIN32
#include "mp6_rt_scene.h"
#include "parallel_for.h"
#endif
#include "mp6_display.h"
#include "mp6_console.h"    /* the fi_diag runtime lever (env latches, console overrides) */
#include "mp6_diag_probe.h" /* mp6_fi_stats_get -- the census this file already keeps */
#include "mp6_enhancements.h" /* mp6_enh_unlocked_fps -- the switch's one front door */
#include "host.h" /* mp6_host_monotonic_ns -- same clock as the tick throttle */
#include "mp6_perf.h" /* mp6_host_sample_frame_thread_here: the sampler can see the frame thread */

/* Diagnostics only (MP6_FI_DIAG>=3): the VI tick counter, so a diag line can
 * be joined 1:1 against a MP6_FRAME_DUMP index.csv row. FiStream::tick is a
 * SEAL ordinal, which is not that counter. */
extern long mp6_tick_count;

/* Savestate carve-out: the retained-stream buffers are host heap pointers, so
 * restoring their values would write through freed memory. The include comes
 * after this file's own headers; mp6_fi_savestate_reset drops the retained
 * motion on load. */
#include "mp6_host_section.h"

/* --- aurora-patches/0015 surface (fifo.cpp; no aurora header change) --- */
extern void aurora_gx_set_drain_capture(void (*fn)(const void *data, uint32_t size, void *user), void *user);
extern void aurora_gx_set_array_source(const void *(*fn)(const void *data, uint32_t size, void *user), void *user);
extern void aurora_gx_drain(void);
extern void aurora_gx_prefetch_begin(void);
extern void aurora_gx_prefetch_command(const uint8_t *cmd, uint32_t size);
extern int aurora_gx_prefetch_end(uint32_t *resolved);
extern uint64_t aurora_gx_host_read_skips(void);
extern uint32_t aurora_gx_bound_arrays(const void **data, uint32_t *size, uint32_t max);
extern void mp6_tick_config_get(double *hz, long long *periodNs);
extern unsigned char WipeCheck(void);
extern unsigned char WipeCheckIn(void);
extern void aurora_upscaler_reset(void);
extern void aurora_gx_hold_drains(int hold);
extern uint64_t aurora_gx_held_drains(void);
extern uint32_t aurora_gx_pending(const uint8_t **data);
extern uint32_t aurora_gx_swap_pending(uint8_t **spare, uint32_t *capacity);
extern void aurora_gx_take_pending(void (*sink)(const void *data, uint32_t size, void *user), void *user);
extern uint32_t aurora_gx_pending_read_end(void);
extern int aurora_gx_hidden_tail_skippable(void);
extern void aurora_gx_set_skip_draws(int skip);
extern void aurora_gx_submit_recorded(const uint8_t *data, uint32_t first, uint32_t end);
extern void aurora_gx_submit_raw(const void *data, uint32_t size);
extern void aurora_gx_export_write_state(uint32_t *bpMask, uint32_t *zmode, uint32_t *cmode0);
extern void aurora_gx_export_vtx_layout(uint8_t *vtxDescOut /*21*/, uint8_t *vatCntOut /*8x21*/,
                                        uint8_t *vatTypeOut /*8x21*/);
#ifdef MP6_AURORA_RETAINED_REPLAY
/* --- aurora retained replay (compat/aurora/windows/0006; optimized Windows
 * backend only, which tools/build.py marks with MP6_AURORA_RETAINED_REPLAY) ---
 * Decodes one replay stream into the open frame, or re-emits the previous
 * replay's recorded draws with only their matrix uniforms patched when that is
 * byte-for-byte what the decode would produce. Returns 1 on reuse. */
extern int aurora_gx_replay_stream(const void *data, uint32_t size, int record);
extern void aurora_gx_replay_invalidate(void);
/* One segment of a replay stream in its own recording slot (frame thread). */
extern int aurora_gx_replay_segment(int slot, const void *data, uint32_t size, int record);
extern void aurora_gx_replay_stats(uint64_t *out /*6*/);
#endif

#ifdef __ANDROID__
extern void mp6_adpf_report_tick(int64_t workNs, int64_t targetNs); /* src/android/adpf_hint.c */
extern void mp6_android_frame_rate_tick(int wantHigh);                /* src/android/adpf_hint.c */
extern float mp6_android_display_refresh_hz(void);                    /* src/android/adpf_hint.c */
extern void mp6_gpu_boost_tick(int unlocked, int64_t tickPeriodNs);   /* src/android/adpf_hint.c */
#endif


/* --- launcher/bridge seams --- */
extern void mp6_launcher_frame_overlay(void);   /* launcher_core.cpp; replay frames draw the
                                                 * same ImGui/RmlUi overlay as real frames so
                                                 * the FPS counter / in-game menu don't strobe
                                                 * at the tick rate while presents run faster */

/* =======================================================================
 * Config / diagnostics state.
 * ======================================================================= */

#define FI_ATTR_COUNT 21   /* GX_VA_PNMTXIDX..GX_VA_TEX7 -- the stride-relevant attrs */
#define FI_MIN_SPACING_WAIT_NS 250000 /* 0.25ms -- under the host sleep granularity,
                                       * a spacing wait cannot be honoured anyway */

/* Per-pair gates (see fi_build_replay). A replay extrapolates (t = 1 + alpha),
 * so fast motion snaps to tick N instead of overshooting.
 *   translation: smooth motion stays under ~20 units/tick; cuts and slides
 *     run 50-200 and teleports 200-1900, so 50 snaps.
 *   rotation: smooth spins stay under ~5 degrees/tick; character-select's
 *     portrait flips reach 45-120, so 10 degrees snaps.
 *   scale: the dice bloom (dice.c: 1.0 -> 2.0x over 12 ticks, Y hops under the
 *     translation gate) extrapolated past its end. A scale ratio
 *     max_i max(sb/sa, sa/sb) - 1 above FI_SCALE_SNAP_RATIO holds all three
 *     scale columns at tick N while translation and rotation still advance.
 *     The view matrix is rigid, so this ratio is the model's own and camera
 *     moves can't trip it; a hold is a no-op at alpha = 0.
 * The scale threshold sits between the smooth population's maximum (0.029,
 * linear ramps measured over a full boot-to-board drive) and the smallest
 * ratio that produced a visible pop (0.0345, a shrink-to-death). When in
 * doubt, hold. */
#define FI_TRANS_SNAP_U   50.0    /* |delta translation| >= this -> snap the pair */
#define FI_ROT_SNAP_QDOT  0.99619 /* |quat dot| <= this (>~10 deg/tick) -> snap the pair */
#define FI_SCALE_SNAP_RATIO 0.03  /* worst per-column scale ratio-1 >= this ->
                                   * hold the scale channel (translation and
                                   * rotation still advance) */

static int fi_diag(void) { return 0; }

/* MP6_FI_NO_INTERP=1 -- diagnosis bisect only. Keeps the replay CADENCE
 * (extra presents in the idle window) but submits the captured stream
 * VERBATIM: no pos-matrix pairing, no forward extrapolation, no normal-matrix
 * recompute. Anything still visible on a replay frame with this set is NOT the
 * matrix rewrite; it is the replay itself (skip-filtered commands, dropped
 * offscreen/EFB-copy brackets, or state the resubmitted bytes do not carry). */
static int fi_no_interp(void)
{
    static int s_val = -1;
    if (s_val < 0) {
        const char *env = getenv("MP6_FI_NO_INTERP");
        s_val = (env != NULL && *env != '\0' && *env != '0') ? 1 : 0;
    }
    return s_val;
}

/* MP6_FI_NO_RESIDUAL=1 -- bisect/measurement lever only. Drops the residual
 * carry at the pos-matrix rewrite (see fi_build_replay), restoring the pure
 * TRS decompose/recompose round trip. That REINSTATES the shear-discard defect
 * -- mode select's right bridge re-poses on every interpolated present -- so it
 * exists purely so the fix can be A/B'd (visually or for cost) inside one
 * binary. Never set it in a real run. */
static int fi_no_residual(void)
{
    static int s_val = -1;
    if (s_val < 0) {
        const char *env = getenv("MP6_FI_NO_RESIDUAL");
        s_val = (env != NULL && *env != '\0' && *env != '0') ? 1 : 0;
    }
    return s_val;
}

/* MP6_FI_PROJ_HOLD=0 -- A/B lever for the projection hold in fi_tex_rewrite:
 * projective texture matrices advance with the rest again. */
static int fi_proj_hold(void)
{
    static int s_val = -1;
    if (s_val < 0) {
        const char *env = getenv("MP6_FI_PROJ_HOLD");
        s_val = (env != NULL && *env == '0') ? 0 : 1;
    }
    return s_val;
}

/* MP6_FI_NO_SCALE_HOLD=1 -- A/B lever for the scale gate (see
 * FI_SCALE_SNAP_RATIO). Restores the pre-gate behaviour -- the scale channel
 * extrapolates at t = 1+alpha like translation and rotation -- so the same
 * binary can be re-gated both ways against one frame-dump burst. With it set,
 * a bloom/pop tick is expected to be LOUD on the A-B-A detector; that is the
 * measurement, not a regression. */
static int fi_no_scale_hold(void)
{
    static int s_val = -1;
    if (s_val < 0) {
        const char *env = getenv("MP6_FI_NO_SCALE_HOLD");
        s_val = (env != NULL && *env != '\0' && *env != '0') ? 1 : 0;
    }
    return s_val;
}

/* MP6_FI_SCALE_SNAP=<ratio> -- threshold override for the same gate, so the
 * calibration sweep does not need a rebuild per candidate. Parsed once; a
 * value that is not a finite positive number leaves the compiled default in
 * place (a typo must not silently disable a gate -- MP6_FI_NO_SCALE_HOLD is
 * the way to turn it off, and it says so). */
static double fi_scale_snap_ratio(void)
{
    static double s_val = -1.0;
    if (s_val < 0.0) {
        const char *env = getenv("MP6_FI_SCALE_SNAP");
        double v = (env != NULL && *env != '\0') ? atof(env) : 0.0;
        s_val = (isfinite(v) && v > 0.0) ? v : FI_SCALE_SNAP_RATIO;
    }
    return s_val;
}

float mp6_fi_rigid_cull_padding(const float matrix[3][4], float localRadius)
{
    if (fi_no_interp()) return 0.0f;
    if (fi_no_residual() || fi_no_scale_hold() || !isfinite(localRadius)) return INFINITY;
    const double ratio = 1.0 + fi_scale_snap_ratio();
    /* A dropped tick can also be the missing predecessor of the first
     * included tick. Reserve two gated motion steps for that boundary. */
    const double rotation = 4.0 * sqrt(1.0 - FI_ROT_SNAP_QDOT * FI_ROT_SNAP_QDOT);
    double largest = 0.0;
    for (int col = 0; col < 3; ++col) {
        const double x = matrix[0][col], y = matrix[1][col], z = matrix[2][col];
        const double length = sqrt(x * x + y * y + z * z);
        if (!(length > 1e-9) || !isfinite(length)) return INFINITY;
        largest = fmax(largest, length);
        for (int other = 0; other < col; ++other) {
            const double dot = x * matrix[0][other] + y * matrix[1][other] +
                               z * matrix[2][other];
            if (fabs(dot) > 0.001 * length * largest) return INFINITY;
        }
    }
    return (float)(2.0 * FI_TRANS_SNAP_U +
                   localRadius * largest * (ratio * ratio * (1.0 + rotation) - 1.0));
}

/* MP6_FI_RETAINED=0 replays through the plain FIFO path (A/B lever for the
 * retained replay; aurora proves each reuse exact, so this is for measuring). */
#ifdef MP6_AURORA_RETAINED_REPLAY
static int fi_retained(void)
{
    static int s_env = -1;
    if (s_env < 0) {
        const char *env = getenv("MP6_FI_RETAINED");
        s_env = (env != NULL && *env == '0') ? 0 : 1;
    }
    return s_env;
}
#endif

/* MP6_FI_MARGIN_DIV -- pacing A/B lever for the admission margin (period/N).
 * Clamped to a sane band so a typo cannot disable admission or remove the pad
 * entirely. See the margin computation in mp6_fi_idle_present. */
static int fi_margin_div(void)
{
    static int s_val = -1;
    if (s_val < 0) {
        const char *env = getenv("MP6_FI_MARGIN_DIV");
        s_val = (env != NULL && *env != '\0') ? atoi(env) : 32;
        if (s_val < 2) s_val = 2;
        if (s_val > 512) s_val = 512;
    }
    return s_val;
}

/* Whether Unlocked FPS is on, read every tick: MP6_UNLOCKED_FPS (0 = off,
 * anything else = on) wins; otherwise the enhancements seam (MP6_ENH_UNLOCKED_FPS,
 * preset, published config, retail). Automation publishes nothing, so it is
 * off there. */
int mp6_unlocked_fps_enabled(void)
{
    static int s_envState = -2; /* -2 unparsed; -1 unset; 0 forced off; 1 forced on */
    if (s_envState == -2) {
        const char *env = getenv("MP6_UNLOCKED_FPS");
        if (env == NULL || *env == '\0') {
            s_envState = -1;
        } else {
            s_envState = (*env != '0') ? 1 : 0;
        }
    }
    if (s_envState >= 0) {
        return s_envState; /* legacy env lever set: it wins outright */
    }
    return mp6_enh_unlocked_fps() != 0;
}

/* =======================================================================
 * Retained streams.
 * ======================================================================= */

/* Pairing identity of one GXLoadPosMtxImm. Within a (camera, model,
 * generation) group, or a per-object group for authored HSF meshes, a matrix
 * is named by (sub, ordinal):
 *   sub     0xFFFF = emitted inside the model bracket; 0x4000 + object index =
 *           a visible HSF mesh, 0x8000 + index = its AO copies, 0xC000 +
 *           index = its depth-of-field depth copy; otherwise a
 *           deferred draw object's push-order rank (reserved while the
 *           bracket was open), which Hu3DDrawPost's depth sort can't permute.
 *   ordinal emission index inside that bracket. */
typedef struct {
    int16_t model;
    int8_t camera;
    uint8_t valid;
    uint32_t generation;
    uint16_t ordinal;
    uint16_t sub;
#ifdef _WIN32
    uint32_t materialSource; /* Visible position-load ordinal plus one, or zero. */
#endif
} FiPosKey;

#define FI_AO_MAX 320 /* Up to twenty ordered scene markers for each of the 16 cameras. */
typedef struct {
    uint32_t offset;
    int kind; /* 0 composite, 1/2 board decals, 3/4 foliage target, 5 camera effects,
               * 6 depth an earlier camera left, 7 ray-traced scene */
    int camera;
    Mp6AoView view;
#ifdef _WIN32
    uint32_t sceneIndex;
    int shadowRequired;
#endif
} FiAoMarker;

typedef struct FiCmd FiCmd;
typedef struct FiPreparedPair FiPreparedPair;
#ifdef _WIN32
typedef struct {
    uint32_t visible, material;
} FiRtTextureAlias;
#endif

typedef struct {
    /* AO is a host GPU pass, not a GX opcode. Its exact drain boundary must
     * survive command filtering or replay would either omit it or shade HUD. */
    FiAoMarker ao[FI_AO_MAX];
    uint32_t aoCount;
#ifdef _WIN32
    /* Only this owning stream retains the scene. Memos and replay plans copy
     * its small marker with an index, never a borrowed geometry pointer. */
    const Mp6RtSceneSnapshot *rtScenes[FI_AO_MAX];
    uint32_t rtCount;
    int rtMaterialAliases;
    uint32_t rtTextureCount;
    FiRtTextureAlias *rtTextureAliases;
    uint32_t rtTextureAliasCount, rtTextureAliasCap;
    int rtTextureAliasFailed;
#endif
    /* raw captured bytes (all drain chunks of one tick's frame, in order) */
    uint8_t *data;
    uint32_t size;
    uint32_t cap;
    /* chunk framing (for the drain-chunk boundary proof) */
    uint32_t *chunkEnd; /* end offset of each captured chunk */
    uint32_t chunkCount;
    uint32_t chunkCap;
    /* walker seed state, snapshotted at frame-begin (stream start) */
    uint8_t materialTarget; /* the tick was drawn for a frame with a material target */
    uint8_t seedDesc[FI_ATTR_COUNT];
    uint8_t seedCnt[8 * FI_ATTR_COUNT];
    uint8_t seedType[8 * FI_ATTR_COUNT];
    /* walk results (valid only when walked != 0 && walkOk != 0) */
    int walked;
    int walkOk;
    uint32_t posCount;   /* fingerprint: number of GXLoadPosMtxImm commands */
    uint32_t *posOff;    /* offset of each pos-load's 48-byte float payload */
    uint32_t posCap;
    FiPosKey *posKey;     /* same order/count as posOff; captured at GX call time */
    uint32_t keyCount;
    uint32_t keyCap;
    int32_t *prevPos;     /* current pos index -> matching identity in N-1, or -1 */
    uint32_t prevPosCap;
    /* Immutable after a successful seal walk; offsets, never source pointers.
     * Replays reuse framing, while matrix values and live gates stay dynamic. */
    FiCmd *commands;
    uint32_t commandCount;
    uint32_t commandCap;
    uint32_t *texCommands; /* command indices in FIFO order, filled by the seal walk */
    uint32_t texCount, texCap; /* UINT32_MAX count disables texture pairing for this stream */
    int sealed;
    long tick;           /* seal ordinal (diagnostics) */
    /* The tick frame's decode may step over the draws from here on (one past
     * its last read, fi_decode_recorded); UINT32_MAX: not known. */
    uint32_t skipFrom;
    uint32_t decoded; /* GX prefix already processed at the first camera */
} FiStream;

/* Three: the two sealed ones a replay pairs, and the one being captured.
 * Capturing never writes a stream a replay may be reading. */
#define FI_STREAM_SLOTS 3
static FiStream s_streams[FI_STREAM_SLOTS];
#ifdef _WIN32
/* Actual GX TEX0 state on the game thread. Keep raw transforms for real
 * alpha tests even when FI is off. Ordinals belong only to the armed stream. */
static struct {
    float matrix[10][2][4];
    uint32_t load[10]; /* Most recent load ordinal plus one. */
    unsigned known;
    unsigned selected;
} s_rtTexture = {.selected = UINT32_MAX};
#endif

/* The current-side key census is also the previous-side census on the next
 * real tick. Retain only its identity, never a dereferenced stream owner: a
 * reset/free invalidates this tuple before the storage can go away. */
typedef struct {
    const FiStream *stream;
    long tick;
    const FiPosKey *posKey;
    uint32_t keyCount;
    int valid;
} FiCensusOwner;
static FiCensusOwner s_censusOwner;

static void fi_census_owner_invalidate(void)
{
    s_censusOwner.valid = 0;
}

static void fi_census_owner_invalidate_stream(const FiStream *stream)
{
    if (s_censusOwner.valid && s_censusOwner.stream == stream)
        s_censusOwner.valid = 0;
}

/* Only the latest sealed window can replay. Cache its immutable endpoints,
 * lazily, with a bounded allocation; overflow/allocation failure uses the
 * original calculation. The state bytes avoid clearing the large records. */
#define FI_PAIR_CACHE_MAX 4096u
static uint64_t s_pairEpoch;
static FiPreparedPair *s_pairCache;
static uint8_t *s_pairState;
static uint32_t s_pairCacheCap, s_pairStateCap, s_pairCacheCount;
static const FiStream *s_pairCacheCur, *s_pairCachePrev;

enum {
    FI_REPLAY_BUF_NONE = 0,
    FI_REPLAY_BUF_FULL,
    FI_REPLAY_BUF_PLAN,
    FI_REPLAY_BUF_MEMO
};
static int s_replayBufOwner;

/* One sealed-window replay image.  The bytes stay in s_replayBuf; this memo
 * only retains the length and AO marker offsets needed to submit that same
 * image again.  Keeping one entry bounds both memory and lifetime: a new
 * stream, pairing, walk, lifecycle transition, or failed capture retires it
 * before a rebuild can overwrite the shared buffer. */
typedef struct {
    const FiStream *cur;
    const FiStream *prev;
    long curTick;
    long prevTick;
    uint32_t curSize;
    uint32_t curCommandCount;
    uint32_t curPosCount;
    uint32_t prevPosCount;
    uint32_t length;
    uint32_t aoCount;
    uint32_t cameraMask;
    int curSealed;
    int prevSealed;
    int interp;
    int valid;
    FiAoMarker ao[FI_AO_MAX];
} FiReplayMemo;
static FiReplayMemo s_replayMemo;
#ifdef MP6_FI_REPLAY_TEST
/* Test-only counters; production builds pay no counter increment. */
static uint32_t s_replayMemoBuilds, s_replayMemoHits;
#endif

static void fi_replay_memo_invalidate(void)
{
    s_replayMemo.valid = 0;
    if (s_replayBufOwner == FI_REPLAY_BUF_MEMO)
        s_replayBufOwner = FI_REPLAY_BUF_NONE;
}

static void fi_replay_plan_invalidate(void);

static void fi_pair_cache_invalidate(void)
{
    fi_replay_plan_invalidate();
    s_pairCacheCur = s_pairCachePrev = NULL;
    s_pairCacheCount = 0;
    if (++s_pairEpoch == 0) s_pairEpoch = 1;
    fi_replay_memo_invalidate();
}
static FiAoMarker s_replayAo[FI_AO_MAX];
static uint32_t s_replayAoCount;
static int s_cur = -1;            /* index being captured into; -1 = not armed */
static int s_latest = -1;         /* sealed stream N */
static int s_prev = -1;           /* sealed stream N-1 */
static int s_active;              /* capture sink registered */
/* Deferred tick (MP6_FT_DEFER=1, mp6_ft_tick_decode): the tick being drawn
 * only records, and s_tickDecode is set while its frame is then decoded from
 * the recording. Capture can be on for that alone, with replays not wanted. */
static int s_deferFrame;
/* Set by the thread that is decoding (the frame thread when there is one):
 * the game thread's capture and markers never see another thread's. */
static _Thread_local int s_tickDecode;
static int s_replayAllowed = 1;

/* ---- Frame thread (MP6_FT_THREAD=1; the functions are at the end of the file) ----
 * A second thread builds every frame: the tick's own (from its recording) and
 * the interpolated ones, so a tick being simulated no longer stops frames.
 * The game thread only records. The two meet at the tick's end: the frame
 * thread is parked, the tick is sealed and the next one armed with nothing
 * else running, then the frame thread decodes the tick's frame and builds the
 * first frame of the new pair while the game thread still waits (those read
 * game memory: textures, the arrays snapshot, the UI), and both go on. */
static int s_ftStarted;      /* the thread exists */
static int s_ftRunning;      /* it is not parked: nothing here may touch the renderer or sealed streams */
static int s_ftTick;         /* the tick being recorded goes to the frame thread */
static int s_ftSeedValid;    /* the scanner read the last recorded tick to its end */
static int s_ftFailPending;  /* capture gave up while the frame thread was running */
static int s_ftTickUndecoded; /* the sealed tick's own frame is still to be decoded by the frame thread */
static void fi_ft_quiesce(void);        /* parked, the sealed tick decoded */
static void fi_ft_timeline_reset(void); /* the streams were reset: forget the last frame's pose */
static int64_t s_ftSealPrevNs; /* when the stream before the latest was sealed */
/* The latest stream's place on the tick clock: one period after the stream
 * before it, whatever the moment each was sealed (that moves with how long
 * the tick took). Follows the real seals slowly, and at once after a break. */
static int64_t s_ftClockNs, s_ftClockPeriodNs;
static _Thread_local int t_ftThread; /* this is the frame thread */

/* Where a marker noted now falls in the tick's stream. */
static uint32_t fi_capture_offset(const FiStream *s)
{
    return s->size + (s_deferFrame && !s_tickDecode ? aurora_gx_pending(NULL) : 0u);
}
static _Thread_local int s_inReplay;            /* reentrancy: ignore our own replay drain */
static long s_sealCounter;
static int64_t s_lastSealNs;      /* present timestamp of stream N (alpha reference) */
static int s_replaysThisWindow;
static int64_t s_lastPresentNs;   /* end of the last present (real or replay) -- spacing base */
static int64_t s_replayBudgetNs;  /* measured CPU cost after spacing, including try-admission */

/* Why each idle window produced no replay, counted on every path and printed
 * under MP6_FI_DIAG: a walk failure, no time left, or the cap reached are
 * different problems. */
enum {
    FI_DECL_INACTIVE = 0,    /* feature off, or no sealed stream retained yet */
    FI_DECL_NOSTREAM,        /* stream N unsealed, walk-failed, or empty */
    FI_DECL_CAP,             /* FI_MAX_REPLAYS_PER_WINDOW already reached */
    FI_DECL_DEADLINE_ENTRY,  /* no room at the window's first admission check */
    FI_DECL_DEADLINE_SPACE,  /* the spacing slot itself would land past the deadline */
    FI_DECL_DEADLINE_SLEPT,  /* the spacing sleep overshot the remaining room */
    FI_DECL_BUILD,           /* fi_build_replay returned 0 */
    FI_DECL_DEADLINE_BUILT,  /* the rewrite consumed the remaining room */
    FI_DECL_DEADLINE_PUMPED, /* SDL_PumpEvents consumed the remaining room */
    FI_DECL_BEGINFRAME,      /* aurora refused a non-blocking frame slot */
    FI_DECL_OK,              /* presented */
    FI_DECL_STALE_POSE,      /* replay would repeat or reverse the displayed timeline */
    FI_DECL_COUNT
};
static int64_t s_costBuildLastNs; /* needed by the replay deadline */

#ifdef MP6_AURORA_RETAINED_REPLAY
/* Census only: wall time of aurora_gx_replay_stream by outcome. */
/* Latency compensation. A replay's motion is evaluated at alpha, but it is
 * seen when its submit completes, and a decoded replay completes much later
 * than a reused one. Evaluating every replay at its PREDICTED completion time
 * keeps consecutive presents evenly spaced in content time; evaluating them
 * at their start made decoded and reused frames alternate between lagging
 * and leading, which reads as stutter however high the present rate is.
 * EMAs of start -> end_frame return, per path. */
static int64_t s_lagDecodeNs, s_lagReuseNs;
static int s_recordedThisWindow; /* a reusable recording exists for this tick */

#endif

/* Start -> end_frame return of FIFO-path replays (see the retained lags
 * below for why replays are evaluated at their predicted completion). */
static int64_t s_lagFifoNs;
/* Free-running Smooth: how long the frame that shows a tick's own pose waits
 * in the renderer behind the frames handed over before it (running average). */
static int64_t s_queueLeadNs;
static int s_replayPath; /* this replay: 0 FIFO path, 1 decoded, 2 reused */

/* Queue reserve (include/mp6_unlocked_fps.h, mp6_fi_note_begin_wait). Raised
 * at once by any real-frame wait, released slowly while tick frames open
 * without waiting, and added to the admission margin, so the last replay of
 * a window ends early enough for its GPU work to drain before the next tick
 * frame needs a slot. Measured on a Galaxy S22+: without it tick frames
 * opened 7-26 ms apart instead of every 16.7 ms. */
static int64_t s_queueReserveNs;
static int64_t s_lastBeginWaitNs;
static int64_t s_tickGameStartNs, s_tickGameEndNs;
/* Active replay time since the last seal and the last tick period seen,
 * for the Android performance hint (src/android/adpf_hint.c). */
static int64_t s_windowReplayWorkNs, s_lastPeriodNs;

/* Smooth mode (include/mp6_unlocked_fps.h, mp6_fi_smooth_hide_tick).
 * s_smoothWindow: the tick frame that opened the current window was hidden,
 * so its replays evaluate between N-1 and N. Every evaluation site keeps its
 * extrapolation form N + e*(N - (N-1)); smooth mode passes e = alpha - 1,
 * which runs from N-1 (e = -1) to N (e = 0), and slerp t = 1 + e. */
static int s_smoothWindow, s_smoothPending, s_smoothBackoff, s_smoothBackoffLen, s_smoothOkRun;

/* The refresh grid (VSync on, see mp6_fi_idle_present). A tick shows
 * budget + 1 frames, one per display refresh: slot 0 is the tick frame, or the
 * first replay when that frame is hidden. s_gridNext is the next slot to
 * fill, s_gridPhaseNs how long after a tick is due its first slot starts (a
 * decaying maximum of how long ticks take to seal), s_gridFresh marks a new
 * window. */
#define FI_GRID_WAKE_ROOM_NS 250000
static int s_gridNext, s_gridFresh;
static int64_t s_gridPhaseNs;
/* The held tick frame (mp6_fi_hold_tick). s_holdPending: the tick frame being
 * drawn is held; s_heldWindow: this window's was; s_heldShown: it has been
 * presented; s_heldAtNs: when it is due at the renderer, s_heldLatestNs the
 * last moment the game thread can hand it over. s_gridLive/s_gridBudget:
 * whether the last window was on the grid, and with how many replays a tick. */
static int s_holdPending, s_heldWindow, s_heldShown, s_gridLive, s_gridBudget;
static int64_t s_heldAtNs, s_heldLatestNs;

typedef struct {
    long long lastQueued;
    int nativePending;
    int nativeInWindow;
    int windowMode;
    int finishEndpoint;
    int roomForReplay;
#ifdef _WIN32
    int retriedEmptyWindow;
#endif
    int endpointSettled;
    int extraEndpointEligible;
    int extraEndpointReserved;
} FiPresentOrder;

enum { FI_EXTRA_POSE_STEP_MILLI = 125 };

/* The sealed endpoint reuses exact tick data and usually costs less than a
 * fractional replay. Keep its measured CPU time separate for admission. */
static int64_t s_endpointBudgetNs, s_fractionBudgetNs;
static FiPresentOrder s_presentOrder = {.lastQueued = -1};

#define FI_FIFO_SLOT_SCALE 1000000u

static double fi_fifo_fraction_phase(long long endpoint, long long lastQueued, int slots,
                                     int64_t extraFractions)
{
    if (slots <= 0) return 1.0; /* Reserve the last refresh for the exact endpoint. */
    const long long previous = lastQueued > endpoint - 1000 ? lastQueued : endpoint - 1000;
    if (extraFractions < slots - 1) slots = (int)extraFractions + 1;
    /* Repartition only the interval after the last committed pose. */
    return 1.0 - (double)(endpoint - previous) * (double)slots /
                 (1000.0 * (double)(slots + 1));
}

static void fi_present_order_reset(void)
{
    s_presentOrder = (FiPresentOrder){.lastQueued = -1};
    s_endpointBudgetNs = s_fractionBudgetNs = 0;
}

static int fi_select_replay_pose(long tick, int preserveOrder, int delayed, int interp, int firstReplay,
                                 double *alpha, long long last, long long *pose)
{
    const long long endpoint = (long long)tick * 1000;
    *pose = endpoint + (interp ? (long long)(*alpha * 1000.0) : 0);
    if (!preserveOrder) return 1;
    // Leave the next exact endpoint to its native frame.
    if (!delayed && interp && *alpha >= 1.0) return 0;
    // An extrapolated frame from the previous window may be ahead of the
    // next window's first prediction. Sample inside the still-unseen part
    // of its real interpolation interval. A repeated prediction is dropped.
    if (*pose < last && delayed && interp && firstReplay &&
        last > endpoint - 1000 && last < endpoint - 1) {
        *pose = last + (endpoint - last) / 2;
        *alpha = (double)(*pose - endpoint) / 1000.0;
    }
    return *pose > last;
}

extern int mp6_launcher_cfg_smooth_frames(void); /* launcher_core.cpp; -1 = not in launcher mode */
extern int mp6_launcher_menu_presenting(void); /* game thread only, includes the book's exit */

static int fi_smooth_enabled(void)
{
    static int s_env = -1;
    static int s_envSet = -1;
    if (s_envSet < 0) {
        const char *env = getenv("MP6_FI_SMOOTH");
        s_envSet = (env != NULL && *env != 0) ? 1 : 0;
    }
    if (!s_envSet) { /* the live Settings toggle, when there is one */
        int cfg = mp6_launcher_cfg_smooth_frames();
        if (cfg >= 0) return cfg;
    }
    if (s_env < 0) {
        const char *env = getenv("MP6_FI_SMOOTH");
        s_env = (env != NULL && *env != '\0') ? (*env != '0') : 1; /* Smooth is the default */
    }
    return s_env;
}

#ifdef _WIN32
enum { FI_VSYNC = 1, FI_IMMEDIATE, FI_SMOOTH_IMMEDIATE, FI_SMOOTH_FIFO };

static uint32_t fi_fifo_slot_ratio(int64_t periodNs);
extern int mp6_surface_uses_fifo(void);

/* MP6_FI_FRAMES_AHEAD=N: frames that may exist at once in free-running
 * Smooth (2 = the game thread one frame ahead, as every other mode). */
static int fi_frames_ahead(void)
{
    static int s_frames = -1;
    if (s_frames < 0) {
        const char *env = getenv("MP6_FI_FRAMES_AHEAD");
        s_frames = (env != NULL && *env != '\0') ? atoi(env) : 4;
        if (s_frames < 2) s_frames = 2;
    }
    return s_frames;
}

static int fi_temporal_ordered_mode(int mode)
{
    return mode == FI_SMOOTH_IMMEDIATE || mode == FI_SMOOTH_FIFO;
}

static int fi_present_mode(int vsync)
{
    const int smooth = fi_smooth_enabled() && !fi_no_interp();
    if (vsync) {
        /* Use chronological rendering whenever strict FIFO can add a
         * presentation between simulation ticks. The quota may vary by tick. */
        return smooth && mp6_surface_uses_fifo() && fi_fifo_slot_ratio(s_lastPeriodNs) > FI_FIFO_SLOT_SCALE
            ? FI_SMOOTH_FIFO : FI_VSYNC;
    }
    return smooth ? FI_SMOOTH_IMMEDIATE : FI_IMMEDIATE;
}
#endif

void mp6_fi_note_tick_times(int64_t gameStartNs, int64_t gameEndNs)
{
    s_tickGameStartNs = gameStartNs;
    s_tickGameEndNs = gameEndNs;
}

void mp6_fi_note_begin_wait(int64_t waitNs)
{
    const int64_t threshold = 250000; /* below this the slot was simply free */
    if (waitNs < 0) waitNs = 0;
    s_lastBeginWaitNs = waitNs;
    if (!s_active) {
        s_queueReserveNs = 0;
        return;
    }
    if (waitNs > threshold) {
        s_queueReserveNs += waitNs;
        if (s_queueReserveNs > 12000000) s_queueReserveNs = 12000000; /* never the whole window */
    } else {
        s_queueReserveNs -= s_queueReserveNs / 32;
    }
}



static int fi_decline(int reason)
{
    return 0;
}


static void fi_budget_observe(int64_t costNs)
{
    if (costNs > s_replayBudgetNs) {
        s_replayBudgetNs = costNs;
    } else {
        s_replayBudgetNs -= (s_replayBudgetNs - costNs) / 4;
    }
}

/* The part of this replay's measured cost still owed at `now`: re-checks
 * partway through must not demand the whole budget again (that threw away
 * built frames on the board). */
static int64_t fi_budget_remaining(int64_t estimate, int64_t t0, int64_t now)
{
    int64_t spent = (now > t0) ? now - t0 : 0;
    return (estimate > spent) ? estimate - spent : 0;
}

static void fi_budget_decay(int64_t *budget)
{
    *budget -= *budget / 8;
    if (*budget < 0) *budget = 0;
}

#ifdef _WIN32
static void fi_release_rt_scenes(FiStream *s)
{
    while (s->rtCount) mp6_rt_scene_release(s->rtScenes[--s->rtCount]);
}
#endif

static void fi_stream_reset(FiStream *s)
{
#ifdef _WIN32
    fi_release_rt_scenes(s);
    s->rtMaterialAliases = 0;
    s->rtTextureCount = 0;
    memset(s_rtTexture.load, 0, sizeof(s_rtTexture.load));
    s->rtTextureAliasCount = 0;
    s->rtTextureAliasFailed = 0;
#endif
    fi_census_owner_invalidate_stream(s);
    fi_pair_cache_invalidate();
    s->aoCount = 0;
    s->size = 0;
    s->skipFrom = UINT32_MAX;
    s->decoded = 0;
    s->chunkCount = 0;
    s->walked = 0;
    s->walkOk = 0;
    s->commandCount = 0;
    s->posCount = 0;
    s->keyCount = 0;
    s->sealed = 0;
}

/* A real frame whose retained capture failed must invalidate the older
 * replay window immediately. Otherwise the next idle period can present N-1
 * over the newer real frame N merely because one grow allocation failed. */
static void fi_capture_fail(void)
{
    if (s_ftRunning) {
        /* The frame thread is using the sealed streams: stop capturing now
         * and drop them when it is next parked (mp6_ft_seal). */
        s_ftFailPending = 1;
        s_cur = -1;
        return;
    }
    fi_census_owner_invalidate();
    fi_pair_cache_invalidate();
    s_cur = -1;
    s_latest = -1;
    s_prev = -1;
    s_replaysThisWindow = 0;
    s_replayBudgetNs = 0;
    fi_present_order_reset();
}

static int fi_grow(void **buf, uint32_t *cap, uint32_t need, size_t elem)
{
    uint32_t newCap;
    void *p;
    if (need <= *cap) return 1;
    newCap = (*cap == 0) ? 256 : *cap;
    if (elem != 0 && (uint64_t)need > (uint64_t)SIZE_MAX / elem) return 0;
    while (newCap < need) {
        if (newCap > UINT32_MAX / 2u) {
            newCap = need;
            break;
        }
        newCap *= 2u;
    }
    p = realloc(*buf, (size_t)newCap * elem);
    if (p == NULL) return 0;
    *buf = p;
    *cap = newCap;
    return 1;
}

static void fi_capture_sink(const void *data, uint32_t size, void *user)
{
    FiStream *s;
    (void)user;
    if (s_inReplay || s_tickDecode || s_cur < 0 || size == 0) {
        return; /* replay's own drain, or not armed (e.g. pre-first-begin boot chunks) */
    }
    s = &s_streams[s_cur];
    if (size > UINT32_MAX - s->size || s->chunkCount == UINT32_MAX ||
        !fi_grow((void **)&s->data, &s->cap, s->size + size, 1) ||
        !fi_grow((void **)&s->chunkEnd, &s->chunkCap, s->chunkCount + 1, sizeof(uint32_t))) {
        fi_capture_fail(); /* drop this frame and every older replay candidate */
        return;
    }
    memcpy(s->data + s->size, data, size);
    s->size += size;
    s->chunkEnd[s->chunkCount++] = s->size;
}

#ifdef _WIN32
void mp6_fi_reject_rt_source(void)
{
    /* Lighting failed while a frame was decoded from a recording: that is not
     * the capture's failure. */
    if (!s_inReplay && !s_tickDecode && !t_ftThread) fi_capture_fail();
}

void mp6_fi_note_rt(const Mp6AoView *view, const Mp6RtSceneSnapshot *scene, int shadowRequired)
{
    FiStream *s;
    FiAoMarker *marker;
    if (s_inReplay || s_tickDecode || s_cur < 0 || !view || !scene) return;
    s = &s_streams[s_cur];
    if (s->aoCount == FI_AO_MAX) {
        fi_capture_fail();
        return;
    }
    mp6_rt_scene_retain(scene);
    s->rtScenes[s->rtCount] = scene;
    marker = &s->ao[s->aoCount++];
    marker->offset = fi_capture_offset(s);
    marker->kind = 7;
    marker->sceneIndex = s->rtCount++;
    marker->shadowRequired = shadowRequired;
    marker->view = *view;
}

int mp6_fi_rt_pose_needed(void)
{
    /* The ordinary deferred decoder draws the tick's sealed world geometry
     * directly. Only a replay can transform the local vertices again. The
     * frame thread owns its replays independently of the idle window. */
    return s_replayAllowed || s_ftTick;
}

uint32_t mp6_fi_rt_position_index(int camera, int model, uint32_t generation)
{
    if (s_inReplay || s_cur < 0) return UINT32_MAX;
    const FiStream *stream = &s_streams[s_cur];
    if (stream->keyCount == 0) return UINT32_MAX;
    const uint32_t index = stream->keyCount - 1;
    const FiPosKey *key = &stream->posKey[index];
    if (key->camera != camera || (key->valid &&
        (key->model != model || key->generation != generation || (key->sub & 0xc000u) != 0x4000u)))
        return UINT32_MAX;
    return index;
}

void mp6_fi_rt_material_source(uint32_t visible)
{
    if (s_inReplay || s_cur < 0) return;
    FiStream *stream = &s_streams[s_cur];
    if (!stream->keyCount || visible >= stream->keyCount - 1) return;
    FiPosKey *key = &stream->posKey[stream->keyCount - 1];
    if (key->camera != stream->posKey[visible].camera) return;
    key->materialSource = visible + 1;
    stream->rtMaterialAliases = 1;
}

static int fi_rt_texture_slot(unsigned id)
{
    if (id < GX_TEXMTX0 || id > GX_TEXMTX9 || (id - GX_TEXMTX0) % 3u) return -1;
    return (int)((id - GX_TEXMTX0) / 3u);
}

void mp6_fi_rt_note_texture_load(const void *matrix, unsigned id, int two_rows)
{
    const int slot = fi_rt_texture_slot(id);
    if (slot < 0 || s_inReplay) return;
    if (s_cur >= 0) s_rtTexture.load[slot] = ++s_streams[s_cur].rtTextureCount;
    if (two_rows) {
        memcpy(s_rtTexture.matrix[slot], matrix, sizeof(s_rtTexture.matrix[0]));
        s_rtTexture.known |= 1u << slot;
    } else {
        s_rtTexture.known &= ~(1u << slot);
    }
}

void mp6_fi_rt_note_texture_select(unsigned id, int supported)
{
    if (!s_inReplay) s_rtTexture.selected = supported ? id : UINT32_MAX;
}

int mp6_fi_rt_texture_transform(float matrix[2][4], uint32_t *ordinal)
{
    if (s_rtTexture.selected == GX_IDENTITY) {
        const float identity[2][4] = {{1, 0, 0, 0}, {0, 1, 0, 0}};
        if (matrix) memcpy(matrix, identity, sizeof(identity));
        *ordinal = UINT32_MAX;
        return 1;
    }
    const int slot = fi_rt_texture_slot(s_rtTexture.selected);
    if (slot < 0 || !(s_rtTexture.known & (1u << slot))) return 0;
    if (matrix) memcpy(matrix, s_rtTexture.matrix[slot], sizeof(s_rtTexture.matrix[0]));
    *ordinal = !s_inReplay && s_cur >= 0 ? s_rtTexture.load[slot] - 1 : UINT32_MAX;
    return 1;
}

uint32_t mp6_fi_rt_texture_watermark(void)
{
    return s_inReplay || s_cur < 0 ? UINT32_MAX : s_streams[s_cur].rtTextureCount;
}

void mp6_fi_rt_material_texture_source(uint32_t visible, uint32_t watermark)
{
    uint32_t material;
    if (s_inReplay || s_cur < 0 || visible >= watermark ||
        !mp6_fi_rt_texture_transform(NULL, &material) || material < watermark) return;
    FiStream *s = &s_streams[s_cur];
    if (material >= s->rtTextureCount) return;
    if (!fi_grow((void **)&s->rtTextureAliases, &s->rtTextureAliasCap,
                 s->rtTextureAliasCount + 1, sizeof(*s->rtTextureAliases))) {
        s->rtTextureAliasFailed = 1;
        return;
    }
    s->rtTextureAliases[s->rtTextureAliasCount++] = (FiRtTextureAlias){visible, material};
}
#endif

void mp6_fi_note_ao(const Mp6AoView *view)
{
    FiStream *s;
    if (s_inReplay || s_tickDecode || s_cur < 0 || view == NULL) return;
    s = &s_streams[s_cur];
    if (s->aoCount == FI_AO_MAX) {
        fi_capture_fail(); /* never replay a partial set of scene passes */
        return;
    }
    s->ao[s->aoCount].offset = fi_capture_offset(s);
    s->ao[s->aoCount].kind = 0;
    s->ao[s->aoCount++].view = *view;
}

/* Depth of field and motion blur (src/gx/scene_post.cpp) have a boundary of
 * their own: the depth of translucent surfaces is drawn after the AO
 * composite and before them. */
void mp6_fi_note_post(const Mp6AoView *view)
{
    FiStream *s;
    if (s_inReplay || s_tickDecode || s_cur < 0 || view == NULL) return;
    s = &s_streams[s_cur];
    if (s->aoCount == FI_AO_MAX) {
        fi_capture_fail();
        return;
    }
    s->ao[s->aoCount].offset = fi_capture_offset(s);
    s->ao[s->aoCount].kind = 5;
    s->ao[s->aoCount++].view = *view;
}

void mp6_fi_note_ao_decals(int camera, int after)
{
    FiStream *s;
    FiAoMarker *marker;
    if (s_inReplay || s_tickDecode || s_cur < 0) return;
    s = &s_streams[s_cur];
    if (s->aoCount == FI_AO_MAX) { fi_capture_fail(); return; }
    marker = &s->ao[s->aoCount++];
    memset(marker, 0, sizeof(*marker));
    marker->offset = fi_capture_offset(s);
    marker->kind = after ? 2 : 1;
    marker->camera = camera;
}

void mp6_fi_note_ao_inherited(int camera)
{
    FiStream *s;
    FiAoMarker *marker;
    if (s_inReplay || s_tickDecode || s_cur < 0) return;
    s = &s_streams[s_cur];
    if (s->aoCount == FI_AO_MAX) { fi_capture_fail(); return; }
    marker = &s->ao[s->aoCount++];
    memset(marker, 0, sizeof(*marker));
    marker->offset = fi_capture_offset(s);
    marker->kind = 6;
    marker->camera = camera;
}

static void fi_note_private_pass(int camera, int kind)
{
    FiStream *s;
    FiAoMarker *marker;
    if (s_inReplay || s_tickDecode || s_cur<0) return;
    s=&s_streams[s_cur];
    if (s->aoCount==FI_AO_MAX) { fi_capture_fail(); return; }
    marker=&s->ao[s->aoCount++];
    memset(marker,0,sizeof(*marker));
    marker->offset=fi_capture_offset(s); marker->camera=camera; marker->kind=kind;
}

void mp6_fi_note_ao_foliage(int camera, int after)
{
    fi_note_private_pass(camera, after ? 4 : 3);
}

#ifdef _WIN32
void mp6_fi_note_rt_material(int camera, int after)
{
    fi_note_private_pass(camera, after ? 9 : 8);
}

/* The camera's receivers wrote the material target from their own draws. */
void mp6_fi_note_rt_material_target(int camera)
{
    fi_note_private_pass(camera, 10);
}

/* The queued ray-traced cameras were lit at this point of the stream. */
void mp6_fi_note_rt_flush(void)
{
    fi_note_private_pass(-1, 11);
}
#endif
/* Deferred tick only: the camera's snapshots (decals, cover mask, material)
 * are dropped here. A tick that decodes as it draws drops them on the spot. */
void mp6_fi_note_ao_reset(int camera)
{
    fi_note_private_pass(camera, 12);
}

void mp6_fi_stream_note_pos_mtx(void)
{
    FiStream *s;
    FiPosKey key;
    int camera = -1, model = -1;
    uint32_t generation = 0;
    uint16_t ordinal = 0;
    uint16_t sub = 0xFFFFu;

    if (s_inReplay || s_cur < 0) return;
    s = &s_streams[s_cur];
    memset(&key, 0, sizeof(key));
    key.model = -1;
    /* The camera is recorded even when the model is not: an unidentified
     * matrix inside a 3D camera bracket still moves with a pan, so the pairing
     * diagnostics must be able to separate it from a screen-space one. */
    key.camera = (int8_t)mp6_fi_capture_camera_id();
    key.sub = 0xFFFFu;
    if (mp6_fi_capture_context_next(&camera, &model, &generation, &sub, &ordinal)) {
        key.valid = 1;
        key.camera = (int8_t)camera;
        key.model = (int16_t)model;
        key.generation = generation;
        key.sub = sub;
        key.ordinal = ordinal;
    }
    /* Append invalid keys too: their positions preserve exact one-for-one
     * alignment with the walker.  They simply never pair/interpolate. */
    if (!fi_grow((void **)&s->posKey, &s->keyCap,
                 s->keyCount + 1, sizeof(FiPosKey))) {
        fi_capture_fail();
        return;
    }
    s->posKey[s->keyCount++] = key;
}

/* =======================================================================
 * Command-stream walker.
 * ======================================================================= */

typedef struct {
    uint8_t desc[FI_ATTR_COUNT];          /* GXAttrType per attr */
    uint8_t cnt[8][FI_ATTR_COUNT];        /* GXCompCnt per fmt/attr */
    uint8_t type[8][FI_ATTR_COUNT];       /* GXCompType per fmt/attr */
    int32_t stride[8];                    /* cached; -1 = recompute */
} FiVtxState;

static uint32_t rd_be16(const uint8_t *p) { return ((uint32_t)p[0] << 8) | p[1]; }
static uint32_t rd_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}
static float rd_bef32(const uint8_t *p)
{
    uint32_t u = rd_be32(p);
    float f;
    memcpy(&f, &u, 4);
    return f;
}
static void wr_bef32(uint8_t *p, float f)
{
    uint32_t u;
    memcpy(&u, &f, 4);
    p[0] = (uint8_t)(u >> 24);
    p[1] = (uint8_t)(u >> 16);
    p[2] = (uint8_t)(u >> 8);
    p[3] = (uint8_t)u;
}

/* comp_type_size * comp_cnt_count, transcribed from aurora lib/gx/attr_fmt.cpp
 * (the exact tables calculate_last_vtx_size() sums). Returns 0 for any
 * combination aurora itself would FATAL on -- walker fails the stream. */
static uint32_t fi_attr_bytes(uint32_t attr, uint32_t type, uint32_t cnt)
{
    uint32_t tsize, ccount;
    if (attr <= GX_VA_TEX7MTXIDX) return 1; /* matrix-index attrs: 1 byte flat */
    if (attr == GX_VA_CLR0 || attr == GX_VA_CLR1) {
        switch (type) {
        case GX_RGB565: case GX_RGBA4: tsize = 2; break;
        case GX_RGB8:   case GX_RGBA6: tsize = 3; break;
        case GX_RGBX8:  case GX_RGBA8: tsize = 4; break;
        default: return 0;
        }
        return tsize; /* comp_cnt_count is 1 for colors */
    }
    switch (type) {
    case GX_U8: case GX_S8:   tsize = 1; break;
    case GX_U16: case GX_S16: tsize = 2; break;
    case GX_F32:              tsize = 4; break;
    default: return 0;
    }
    if (attr == GX_VA_POS) {
        ccount = (cnt == GX_POS_XY) ? 2 : (cnt == GX_POS_XYZ) ? 3 : 0;
    } else if (attr == GX_VA_NRM) {
        ccount = (cnt == GX_NRM_XYZ) ? 3 : (cnt == GX_NRM_NBT || cnt == GX_NRM_NBT3) ? 9 : 0;
    } else if (attr >= GX_VA_TEX0 && attr <= GX_VA_TEX7) {
        ccount = (cnt == GX_TEX_S) ? 1 : (cnt == GX_TEX_ST) ? 2 : 0;
    } else {
        ccount = 0;
    }
    return ccount == 0 ? 0 : tsize * ccount;
}

/* Mirror of aurora's calculate_last_vtx_size() over the walker's shadow
 * state. 0 = invalid/unknown (stream fails). */
static int32_t fi_vtx_stride(FiVtxState *vs, uint32_t fmt)
{
    uint32_t attr, total = 0;
    if (fmt >= 8) return 0;
    if (vs->stride[fmt] >= 0) return vs->stride[fmt];
    for (attr = 0; attr < FI_ATTR_COUNT; ++attr) {
        uint32_t sz;
        switch (vs->desc[attr]) {
        case GX_NONE:
            continue;
        case GX_DIRECT:
            sz = fi_attr_bytes(attr, vs->type[fmt][attr], vs->cnt[fmt][attr]);
            if (sz == 0) return 0;
            total += sz;
            break;
        case GX_INDEX8:
            total += (attr == GX_VA_NRM && vs->cnt[fmt][attr] == GX_NRM_NBT3) ? 3 : 1;
            break;
        case GX_INDEX16:
            total += (attr == GX_VA_NRM && vs->cnt[fmt][attr] == GX_NRM_NBT3) ? 6 : 2;
            break;
        default:
            return 0;
        }
    }
    vs->stride[fmt] = (int32_t)total;
    return (int32_t)total;
}

static void fi_vtx_dirty(FiVtxState *vs, int fmt /* -1 = all */)
{
    int i;
    if (fmt >= 0) {
        vs->stride[fmt] = -1;
    } else {
        for (i = 0; i < 8; ++i) vs->stride[i] = -1;
    }
}

static uint32_t bits(uint32_t v, uint32_t size, uint32_t shift) { return (v >> shift) & ((1u << size) - 1u); }

/* CP register shadow -- the exact decode aurora's handle_cp() applies to
 * VCD lo/hi and VAT A/B/C (the only CP regs that affect vertex strides). */
static void fi_track_cp(FiVtxState *vs, uint8_t addr, uint32_t v)
{
    if (addr == 0x50) {
        vs->desc[GX_VA_PNMTXIDX] = (uint8_t)bits(v, 1, 0);
        vs->desc[GX_VA_TEX0MTXIDX] = (uint8_t)bits(v, 1, 1);
        vs->desc[GX_VA_TEX1MTXIDX] = (uint8_t)bits(v, 1, 2);
        vs->desc[GX_VA_TEX2MTXIDX] = (uint8_t)bits(v, 1, 3);
        vs->desc[GX_VA_TEX3MTXIDX] = (uint8_t)bits(v, 1, 4);
        vs->desc[GX_VA_TEX4MTXIDX] = (uint8_t)bits(v, 1, 5);
        vs->desc[GX_VA_TEX5MTXIDX] = (uint8_t)bits(v, 1, 6);
        vs->desc[GX_VA_TEX6MTXIDX] = (uint8_t)bits(v, 1, 7);
        vs->desc[GX_VA_TEX7MTXIDX] = (uint8_t)bits(v, 1, 8);
        vs->desc[GX_VA_POS] = (uint8_t)bits(v, 2, 9);
        vs->desc[GX_VA_NRM] = (uint8_t)bits(v, 2, 11);
        vs->desc[GX_VA_CLR0] = (uint8_t)bits(v, 2, 13);
        vs->desc[GX_VA_CLR1] = (uint8_t)bits(v, 2, 15);
        fi_vtx_dirty(vs, -1);
    } else if (addr == 0x60) {
        vs->desc[GX_VA_TEX0] = (uint8_t)bits(v, 2, 0);
        vs->desc[GX_VA_TEX1] = (uint8_t)bits(v, 2, 2);
        vs->desc[GX_VA_TEX2] = (uint8_t)bits(v, 2, 4);
        vs->desc[GX_VA_TEX3] = (uint8_t)bits(v, 2, 6);
        vs->desc[GX_VA_TEX4] = (uint8_t)bits(v, 2, 8);
        vs->desc[GX_VA_TEX5] = (uint8_t)bits(v, 2, 10);
        vs->desc[GX_VA_TEX6] = (uint8_t)bits(v, 2, 12);
        vs->desc[GX_VA_TEX7] = (uint8_t)bits(v, 2, 14);
        fi_vtx_dirty(vs, -1);
    } else if (addr >= 0x70 && addr <= 0x77) { /* VAT A */
        uint32_t fmt = addr - 0x70;
        uint32_t nrm_cnt = bits(v, 1, 9), nrm_nbt3 = bits(v, 1, 31);
        vs->cnt[fmt][GX_VA_POS] = (uint8_t)bits(v, 1, 0);
        vs->type[fmt][GX_VA_POS] = (uint8_t)bits(v, 3, 1);
        vs->cnt[fmt][GX_VA_NRM] =
            (uint8_t)(nrm_nbt3 ? GX_NRM_NBT3 : (nrm_cnt ? GX_NRM_NBT : GX_NRM_XYZ));
        vs->type[fmt][GX_VA_NRM] = (uint8_t)bits(v, 3, 10);
        vs->cnt[fmt][GX_VA_CLR0] = (uint8_t)bits(v, 1, 13);
        vs->type[fmt][GX_VA_CLR0] = (uint8_t)bits(v, 3, 14);
        vs->cnt[fmt][GX_VA_CLR1] = (uint8_t)bits(v, 1, 17);
        vs->type[fmt][GX_VA_CLR1] = (uint8_t)bits(v, 3, 18);
        vs->cnt[fmt][GX_VA_TEX0] = (uint8_t)bits(v, 1, 21);
        vs->type[fmt][GX_VA_TEX0] = (uint8_t)bits(v, 3, 22);
        fi_vtx_dirty(vs, (int)fmt);
    } else if (addr >= 0x80 && addr <= 0x87) { /* VAT B */
        uint32_t fmt = addr - 0x80;
        vs->cnt[fmt][GX_VA_TEX1] = (uint8_t)bits(v, 1, 0);
        vs->type[fmt][GX_VA_TEX1] = (uint8_t)bits(v, 3, 1);
        vs->cnt[fmt][GX_VA_TEX2] = (uint8_t)bits(v, 1, 9);
        vs->type[fmt][GX_VA_TEX2] = (uint8_t)bits(v, 3, 10);
        vs->cnt[fmt][GX_VA_TEX3] = (uint8_t)bits(v, 1, 18);
        vs->type[fmt][GX_VA_TEX3] = (uint8_t)bits(v, 3, 19);
        vs->cnt[fmt][GX_VA_TEX4] = (uint8_t)bits(v, 1, 27);
        vs->type[fmt][GX_VA_TEX4] = (uint8_t)bits(v, 3, 28);
        fi_vtx_dirty(vs, (int)fmt);
    } else if (addr >= 0x90 && addr <= 0x97) { /* VAT C */
        uint32_t fmt = addr - 0x90;
        vs->cnt[fmt][GX_VA_TEX5] = (uint8_t)bits(v, 1, 5);
        vs->type[fmt][GX_VA_TEX5] = (uint8_t)bits(v, 3, 6);
        vs->cnt[fmt][GX_VA_TEX6] = (uint8_t)bits(v, 1, 14);
        vs->type[fmt][GX_VA_TEX6] = (uint8_t)bits(v, 3, 15);
        vs->cnt[fmt][GX_VA_TEX7] = (uint8_t)bits(v, 1, 23);
        vs->type[fmt][GX_VA_TEX7] = (uint8_t)bits(v, 3, 24);
        fi_vtx_dirty(vs, (int)fmt);
    }
    /* 0x30/0x40 (matrix index), 0xA0-0xBF (array base/stride): no stride effect */
}

/* One walked command. */
struct FiCmd {
    uint32_t offset;
    uint32_t size;
    uint8_t op;        /* raw first byte */
    uint16_t auroraSub; /* GX_AURORA subcommand (op == GX_AURORA only) */
    uint8_t bpReg;     /* BP register id (op == 0x61 only) */
    uint32_t xfAddr;   /* XF destination addr (opcode 0x10 only) */
    uint32_t xfCount;  /* XF word count (opcode 0x10 only) */
};

/* One immutable sealed window owns the filtered byte layout and matrix-action
 * order. Replays reuse that layout, but evaluate the original matrix/camera
 * rules at every alpha. Pair invalidation retires the layout before reuse. */
enum { FI_PLAN_POS = 1, FI_PLAN_NRM = 2 };
typedef struct {
    uint8_t kind;
    FiCmd cmd;
    uint32_t outOffset;
    uint32_t streamPosIdx;
} FiReplayPlanAction;
typedef struct {
    const FiStream *cur;
    const FiStream *prev;
    const uint8_t *curData;
    const uint8_t *prevData;
    const uint32_t *curPosOff;
    const uint32_t *prevPosOff;
    const FiPosKey *curPosKey;
    const FiPosKey *prevPosKey;
    const int32_t *curPrevPos;
    const FiCmd *curCommands;
    long curTick;
    long prevTick;
    uint32_t curSize;
    uint32_t curCommandCount;
    uint32_t curPosCount;
    uint32_t curKeyCount;
    uint32_t prevPosCount;
    uint32_t prevKeyCount;
    uint32_t length;
    uint32_t actionCount;
    uint32_t actionCap;
    uint32_t templateCap;
    uint32_t aoCount;
    uint64_t pairEpoch;
    int curSealed;
    int prevSealed;
    int interp;
    int noResidual;
    int noScaleHold;
    double scaleSnapRatio;
    int valid;
#ifdef _WIN32
    int largeFifo;
#endif
    /* Retained filtered-layout fallback, bounded by
     * FI_REPLAY_PLAN_CACHE_MAX_BYTES below. A fresh plan copies its layout
     * here once at commit, so a memo/full-build or lifecycle transition can
     * restore a known image. Normal plan replays keep the resident owner and
     * do not recopy this template; its capacity and per-new-window copy cost
     * are deliberate recovery safety net, not a claimed performance win. */
    uint8_t *templateData;
    FiReplayPlanAction *actions;
    FiAoMarker ao[FI_AO_MAX];
} FiReplayPlan;
#define FI_REPLAY_PLAN_CACHE_MAX_BYTES (1024u * 1024u)
#define FI_REPLAY_PLAN_CACHE_MAX_ACTIONS 4096u
#ifdef _WIN32
#define FI_REPLAY_PLAN_FIFO_MAX_BYTES (4u * 1024u * 1024u)
#define FI_REPLAY_PLAN_FIFO_MAX_ACTIONS 8192u
#endif
static FiReplayPlan s_replayPlan;

static uint32_t fi_replay_plan_byte_limit(void)
{
#ifdef _WIN32
    if (s_replayPlan.largeFifo) return FI_REPLAY_PLAN_FIFO_MAX_BYTES;
#endif
    return FI_REPLAY_PLAN_CACHE_MAX_BYTES;
}

static uint32_t fi_replay_plan_action_limit(void)
{
#ifdef _WIN32
    if (s_replayPlan.largeFifo) return FI_REPLAY_PLAN_FIFO_MAX_ACTIONS;
#endif
    return FI_REPLAY_PLAN_CACHE_MAX_ACTIONS;
}

/* s_replayBuf is shared by the memo, plan and full-build paths; its recorded
 * producer is what makes in-place plan replay safe. This is separate from
 * s_replayPlan.valid because a valid plan can describe a layout a memo hit
 * temporarily replaced. */
#ifdef MP6_FI_REPLAY_TEST
static uint32_t s_replayPlanBuilds, s_replayPlanHits;
static uint32_t s_replayPlanMisses, s_replayPlanInvalidates;
static uint32_t s_replayPlanTemplateCopies;
#endif

static void fi_replay_plan_invalidate(void)
{
    uint8_t *templateData = s_replayPlan.templateData;
    FiReplayPlanAction *actions = s_replayPlan.actions;
    uint32_t templateCap = s_replayPlan.templateCap;
    uint32_t actionCap = s_replayPlan.actionCap;
#ifdef MP6_FI_REPLAY_TEST
    if (s_replayPlan.valid || actions != NULL || templateData != NULL)
        ++s_replayPlanInvalidates;
#endif
    if (s_replayBufOwner == FI_REPLAY_BUF_PLAN)
        s_replayBufOwner = FI_REPLAY_BUF_NONE;
    /* Ordinary pair/stream invalidation clears identity and counts but retains
     * bounded storage; explicit lifecycle reset releases both buffers. */
    memset(&s_replayPlan, 0, sizeof(s_replayPlan));
    s_replayPlan.templateData = templateData;
    s_replayPlan.actions = actions;
    s_replayPlan.templateCap = templateCap;
    s_replayPlan.actionCap = actionCap;
}

static void fi_replay_plan_release(void)
{
    free(s_replayPlan.templateData);
    free(s_replayPlan.actions);
    memset(&s_replayPlan, 0, sizeof(s_replayPlan));
    s_replayBufOwner = FI_REPLAY_BUF_NONE;
}

/* Walk one command at data[pos]. Returns consumed size (>0) and fills cmd,
 * or 0 on any structural surprise (unknown opcode/subcommand, overrun,
 * unknown stride). Exactly mirrors process()'s framing. */
static uint32_t fi_walk_one(const uint8_t *data, uint32_t pos, uint32_t size, FiVtxState *vs, FiCmd *cmd)
{
    if (pos >= size) return 0;
    const uint8_t b = data[pos];
    const uint8_t opcode = b & 0xF8u; /* GX_OPCODE_MASK */
    uint32_t remain = size - pos;

    cmd->offset = pos;
    cmd->op = b;
    cmd->auroraSub = 0xFFFF;
    cmd->bpReg = 0xFF;
    cmd->xfAddr = 0xFFFFFFFFu;
    cmd->xfCount = 0;

    if (opcode == GX_NOP || opcode == (GX_CMD_INVL_VC & 0xF8u)) {
        /* process() masks first: any byte with opcode 0x00 is a NOP there */
        cmd->size = 1;
        return 1;
    }
    if (opcode == (GX_LOAD_BP_REG & 0xF8u)) { /* 0x61 -> 0x60 */
        if (remain < 5) return 0;
        cmd->bpReg = data[pos + 1];
        cmd->size = 5;
        return 5;
    }
    if (opcode == GX_LOAD_CP_REG) { /* 0x08 */
        if (remain < 6) return 0;
        fi_track_cp(vs, data[pos + 1], rd_be32(data + pos + 2));
        cmd->size = 6;
        return 6;
    }
    if (opcode == GX_LOAD_XF_REG) { /* 0x10: u32 header = (count-1)<<16 | addr */
        uint32_t header, count;
        if (remain < 5) return 0;
        header = rd_be32(data + pos + 1);
        count = ((header >> 16) & 0xFFFFu) + 1;
        cmd->xfAddr = header & 0xFFFFu;
        cmd->xfCount = count;
        cmd->size = 5 + count * 4;
        if (remain < cmd->size) return 0;
        return cmd->size;
    }
    if (opcode == GX_LOAD_INDX_A || opcode == GX_LOAD_INDX_B ||
        opcode == GX_LOAD_INDX_C || opcode == GX_LOAD_INDX_D) {
        if (remain < 5) return 0;
        cmd->size = 5;
        return 5;
    }
    if (opcode == GX_CMD_CALL_DL) { /* aurora ignores (GXCallDisplayList inlines) */
        if (remain < 9) return 0;
        cmd->size = 9;
        return 9;
    }
    if (opcode == GX_AURORA) { /* 0x50 + u16 subcommand */
        uint32_t sub, len;
        if (remain < 3) return 0;
        sub = rd_be16(data + pos + 1);
        cmd->auroraSub = (uint16_t)sub;
        switch (sub) {
        case GX_AURORA_LOAD_VIEWPORT_RENDER:   len = 24; break;
        case GX_AURORA_LOAD_SCISSOR_RENDER:    len = 16; break;
        case GX2_SET_LOGICAL_SCISSOR:          len = 16; break;
        case GX_AURORA_LOAD_PROJECTION_FULL:   len = 64; break;
        case GX_AURORA_LOAD_TEXOBJ:            len = 34; break;
        case GX_AURORA_LOAD_TLUT:              len = 23; break;
        case GX_AURORA_DESTROY_TEXOBJ:         len = 4;  break;
        case GX_AURORA_DESTROY_TLUT:           len = 4;  break;
        case GX_AURORA_DESTROY_COPY_TEX:       len = 8;  break;
        case GX_AURORA_DESTROY_FRAMEBUFFER_CACHE: len = 0; break;
        case GX_AURORA_REPLAY_COPY_CLEAR:      len = 1;  break;
        case GX_AURORA_LOAD_COPY_SRC:          len = 16; break;
        case GX_AURORA_LOAD_COPY_DST:          len = 13; break;
        case GX_AURORA_LOAD_COPY_DEST:         len = 8;  break;
        case GX_AURORA_REQUEST_DEPTH_SNAPSHOT: len = 0;  break;
        case GX_AURORA_BEGIN_OFFSCREEN:        len = 8;  break;
        case GX_AURORA_END_OFFSCREEN:          len = 0;  break;
        case GX_AURORA_SET_COPY_MIP_GEN:       len = 1;  break;
        case GX2_SET_POLYGON_OFFSET:           len = 20; break;
        case GX2_SET_COVERAGE_BLEND_ALPHA:     len = 1;  break;
        case GX2_SET_MATERIAL_OUTPUT:          len = 2;  break;
        case GX2_BEGIN_WATER:
            if (remain < 4 || !GX2WaterFloatCount(data[pos + 3])) return 0;
            len = 1 + 4 * GX2WaterFloatCount(data[pos + 3]);
            break;
        case GX2_END_WATER:                    len = 0;  break;
        case GX2_SET_EFB_COVERAGE_VIEWPORT:    len = 8;  break;
        case GX2_SET_FOREGROUND_CAPTURE:
        case GX2_REPLAY_FOREGROUND_CAPTURE:    len = 4;  break;
        case GX2_MARK_FOREGROUND_CAPTURE:      len = 5;  break;
        case GX2_CERTIFY_POSITION_BOUNDS:      len = 28; break;
        case GX2_DRAW_RESIDENT_RANGES:
        case GX2_DRAW_RESIDENT_SAMPLES:
        case GX2_DRAW_RESIDENT:                len = 24; break;
        case GX2_SET_MATERIAL:                 len = 4;  break;
        case GX2_SET_DRAW_TAG:                 len = 4;  break;
        case GX_AURORA_DEBUG_GROUP_POP:        len = 0;  break;
        case GX_AURORA_DEBUG_GROUP_PUSH:
        case GX_AURORA_DEBUG_MARKER_INSERT:
            if (remain < 5) return 0;
            len = 2 + rd_be16(data + pos + 3);
            break;
        case GX_AURORA_DRAW_SIZED: {
            uint32_t byteLen;
            if (remain < 8) return 0;
            byteLen = rd_be32(data + pos + 4);
            if (byteLen > remain - 8) return 0;
            len = 5 + byteLen; /* cmd u8 + byteLen u32 + vertex bytes */
            break;
        }
        case GX_AURORA_DRAW_INDEXED: {
            uint32_t vtxCount, indexCount;
            int32_t stride;
            if (remain < 10) return 0;
            vtxCount = rd_be16(data + pos + 4);
            indexCount = rd_be32(data + pos + 6);
            stride = fi_vtx_stride(vs, data[pos + 3] & 0x07u);
            if (stride <= 0) return 0;
            const uint64_t payload = (uint64_t)indexCount * 2 +
                                     (uint64_t)vtxCount * (uint32_t)stride;
            if (payload > remain - 10) return 0;
            len = 7 + (uint32_t)payload;
            break;
        }
        case GX_AURORA_LOAD_ARRAYBASE + 0x0: case GX_AURORA_LOAD_ARRAYBASE + 0x1:
        case GX_AURORA_LOAD_ARRAYBASE + 0x2: case GX_AURORA_LOAD_ARRAYBASE + 0x3:
        case GX_AURORA_LOAD_ARRAYBASE + 0x4: case GX_AURORA_LOAD_ARRAYBASE + 0x5:
        case GX_AURORA_LOAD_ARRAYBASE + 0x6: case GX_AURORA_LOAD_ARRAYBASE + 0x7:
        case GX_AURORA_LOAD_ARRAYBASE + 0x8: case GX_AURORA_LOAD_ARRAYBASE + 0x9:
        case GX_AURORA_LOAD_ARRAYBASE + 0xA: case GX_AURORA_LOAD_ARRAYBASE + 0xB:
        case GX_AURORA_LOAD_ARRAYBASE + 0xC: case GX_AURORA_LOAD_ARRAYBASE + 0xD:
        case GX_AURORA_LOAD_ARRAYBASE + 0xE: case GX_AURORA_LOAD_ARRAYBASE + 0xF:
            len = 13;
            break;
        default:
            return 0; /* unknown aurora subcommand: fail the stream */
        }
        cmd->size = 3 + len;
        if (remain < cmd->size) return 0;
        return cmd->size;
    }
    if (b >= 0x80) { /* draw: opcode|fmt, u16 vtxCount, verts */
        uint32_t vtxCount;
        int32_t stride;
        if (remain < 3) return 0;
        vtxCount = rd_be16(data + pos + 1);
        stride = fi_vtx_stride(vs, b & 0x07u);
        if (stride <= 0) return 0;
        cmd->size = 3 + vtxCount * (uint32_t)stride;
        if (remain < cmd->size) return 0;
        return cmd->size;
    }
    return 0; /* unknown opcode */
}

static void fi_seed_state(FiVtxState *vs, const FiStream *s)
{
    int fmt, attr;
    memcpy(vs->desc, s->seedDesc, sizeof(vs->desc));
    for (fmt = 0; fmt < 8; ++fmt) {
        for (attr = 0; attr < FI_ATTR_COUNT; ++attr) {
            vs->cnt[fmt][attr] = s->seedCnt[fmt * FI_ATTR_COUNT + attr];
            vs->type[fmt][attr] = s->seedType[fmt * FI_ATTR_COUNT + attr];
        }
    }
    fi_vtx_dirty(vs, -1);
}

/* Is this XF load a GXLoadPosMtxImm? (addr in the pos-matrix bank, exactly
 * the 12-float row-major 3x4 GXTransform.cpp writes). */
static int fi_is_pos_load(const FiCmd *c)
{
    return c->op == GX_LOAD_XF_REG && c->xfAddr <= 0x77u && c->xfCount == 12;
}
/* GXLoadNrmMtxImm: addr in the nrm bank, repacked 3x3 (9 floats). */
/* GXLoadTexMtxImm into the texture-matrix bank (2x4 or 3x4). */
static int fi_is_tex_load(const FiCmd *c)
{
    return c->op == GX_LOAD_XF_REG && c->xfAddr >= 0x78u && c->xfAddr < 0xF0u &&
           (c->xfAddr - 0x78u) % 12u == 0 && (c->xfCount == 8 || c->xfCount == 12);
}

static int fi_is_nrm_load(const FiCmd *c)
{
    return c->op == GX_LOAD_XF_REG && c->xfAddr >= 0x400u && c->xfAddr <= 0x459u && c->xfCount == 9;
}

/* Full-stream walk: validates framing, collects the pos-load fingerprint.
 * Under MP6_FI_DIAG additionally proves/disproves that every drain-chunk
 * boundary falls exactly on a command boundary (the "one concatenated
 * process() call vs chunk-by-chunk" question -- see the final report). */

static void fi_walk_stream(FiStream *s)
{
    FiVtxState vs;
    uint32_t pos = 0, chunkIdx = 0, aoIdx = 0;
    fi_census_owner_invalidate_stream(s);
    fi_pair_cache_invalidate();
    s->walked = 1;
    s->walkOk = 0;
    s->posCount = 0;
    s->commandCount = 0;
    s->texCount = 0;
    if (s->aoCount > FI_AO_MAX) return;
    fi_seed_state(&vs, s);
    while (pos < s->size) {
        FiCmd c;
        int markerBoundary = aoIdx < s->aoCount && s->ao[aoIdx].offset == pos;
        while (aoIdx < s->aoCount && s->ao[aoIdx].offset == pos) ++aoIdx;
        if (aoIdx < s->aoCount && s->ao[aoIdx].offset < pos) return;
        uint32_t n;
        /* Batch raw NOP runs, stopping at AO markers and drain-chunk ends. 0x48
                 * (GX_CMD_INVL_VC) is not a raw NOP: fi_walk_one frames it. */
        if (s->data[pos] < 8u) {
            uint32_t runLimit = s->size;
            uint32_t run = 1;
            if (aoIdx < s->aoCount && s->ao[aoIdx].offset > pos &&
                s->ao[aoIdx].offset < runLimit) {
                runLimit = s->ao[aoIdx].offset;
            }
            if (chunkIdx < s->chunkCount) {
                /* A stale/zero end is consumed only after this command by the
                 * legacy loop. Limit this iteration to one byte so a boundary
                 * exactly at the next position is still classified aligned. */
                if (s->chunkEnd[chunkIdx] <= pos) {
                    runLimit = pos + 1;
                } else if (s->chunkEnd[chunkIdx] < runLimit) {
                    runLimit = s->chunkEnd[chunkIdx];
                }
            }
            while (run < runLimit - pos && s->data[pos + run] < 8u) ++run;

            /* Match fi_walk_one's initialization exactly for the first byte;
             * only size is widened to the contiguous span. */
            c.offset = pos;
            c.op = s->data[pos];
            c.auroraSub = 0xFFFF;
            c.bpReg = 0xFF;
            c.xfAddr = 0xFFFFFFFFu;
            c.xfCount = 0;
            c.size = run;
            n = run;
        } else {
            n = fi_walk_one(s->data, pos, s->size, &vs, &c);
            /* Raster-state writes pass through replay verbatim. A texture copy
             * executes through BP 0x52 and must remain a separate command. */
            if (n == 5 && c.op == GX_LOAD_BP_REG && c.bpReg != 0x52) {
                uint32_t end = pos + n, limit = s->size;
                if (aoIdx < s->aoCount && s->ao[aoIdx].offset < limit)
                    limit = s->ao[aoIdx].offset;
                if (chunkIdx < s->chunkCount && s->chunkEnd[chunkIdx] < limit)
                    limit = s->chunkEnd[chunkIdx];
                while (end < limit && limit - end >= 5 &&
                       s->data[end] == GX_LOAD_BP_REG && s->data[end + 1] != 0x52)
                    end += 5;
                c.size = n = end - pos;
            }
        }
        if (n == 0) {
            if (fi_diag()) {
                fprintf(stderr, "[MP6-FI] walk FAIL tick=%ld at offset %u (op 0x%02X sub 0x%04X) size=%u\n",
                        s->tick, pos, s->data[pos], (unsigned)c.auroraSub, s->size);
            }
            return;
        }
        if (fi_is_pos_load(&c)) {
            if (!fi_grow((void **)&s->posOff, &s->posCap, s->posCount + 1, sizeof(uint32_t))) {
                return; /* allocation failure: stream stays walkOk=0 (no replay) */
            }
            s->posOff[s->posCount] = c.offset + 5; /* skip opcode + header -> float payload */
            s->posCount++;
        } else if (fi_is_tex_load(&c) && s->texCount != UINT32_MAX) {
            if (fi_grow((void **)&s->texCommands, &s->texCap, s->texCount + 1, sizeof(uint32_t)))
                s->texCommands[s->texCount++] = s->commandCount;
            else
                s->texCount = UINT32_MAX;
        }
        /* A run of NOP bytes is one verbatim span. Never merge across an AO
         * boundary, even though the underlying bytes are otherwise inert. */
        if (!markerBoundary && c.op < 8 && s->commandCount &&
            s->commands[s->commandCount - 1].op < 8) {
            s->commands[s->commandCount - 1].size += n;
        } else {
            if (s->commandCount == UINT32_MAX ||
                !fi_grow((void **)&s->commands, &s->commandCap,
                         s->commandCount + 1, sizeof(FiCmd))) return;
            s->commands[s->commandCount++] = c;
        }
        pos += n;
        /* drain-chunk boundary proof: every chunk end must land exactly on a
         * command boundary for "concatenated == chunk-by-chunk" to hold. */
        while (chunkIdx < s->chunkCount && s->chunkEnd[chunkIdx] <= pos) {
            chunkIdx++;
        }
    }
    while (aoIdx < s->aoCount && s->ao[aoIdx].offset == pos) ++aoIdx;
    s->walkOk = (pos == s->size && s->posCount == s->keyCount && aoIdx == s->aoCount);
    if (!s->walkOk && fi_diag() && pos == s->size && s->posCount != s->keyCount) {
        fprintf(stderr, "[MP6-FI] identity/FIFO mismatch tick=%ld: gx-loads=%u stream-pos-loads=%u\n",
                s->tick, s->keyCount, s->posCount);
    }
}

static int fi_key_equal(const FiPosKey *a, const FiPosKey *b)
{
    return a->valid && b->valid && a->model == b->model &&
           a->camera == b->camera && a->generation == b->generation &&
           a->sub == b->sub && a->ordinal == b->ordinal;
}

/* HSF meshes have authored object identities, unlike hook/immediate ordinals
 * and deferred push ranks. Keep a mesh and all of its private AO copies in
 * one group, without letting unrelated culled meshes interrupt its motion. */
static uint16_t fi_key_object_group(const FiPosKey *key)
{
    if (key->sub >= 0x4000u && key->sub < 0xFFFFu)
        return (uint16_t)(0x4000u + (key->sub & 0x3FFFu));
    return 0;
}

/* AO foreground coverage can emit the same authored mesh in several
 * ordered parts. The RT material pass shares the sub-key range but
 * reserves the upper half of its ordinals. */
static int fi_key_ao_coverage(const FiPosKey *key)
{
    return (key->sub & 0xc000u) == 0x8000u && key->ordinal < 0x8000u;
}

/* Legacy emission-index keys retain the whole-model integrity guard. */
static int fi_key_same_group(const FiPosKey *a, const FiPosKey *b)
{
    return a->valid && b->valid && a->model == b->model &&
           a->camera == b->camera && a->generation == b->generation &&
           fi_key_object_group(a) == fi_key_object_group(b);
}

/* Key census for fi_pair_stream: per matrix, how many keys share its group and
 * its exact name on each side, and where a reordered matrix's twin sits in
 * N-1. Hashing once per stream makes pairing linear; the per-matrix scans cost
 * 1.07 ms of seal on the w01 board. The current side is rebuilt each tick and
 * the prior side carried forward. */
typedef struct {
    FiPosKey *slot;   /* slot[i].valid == 0 marks an empty bucket */
    uint32_t *count;  /* keys hashing equal to this bucket's key */
    int32_t  *first;  /* lowest stream index carrying it */
    uint8_t  *rejected; /* group-wide visible/private-copy coherence guard */
    uint32_t  cap;    /* power of two, or 0 when unbuilt */
    int       ok;
} FiKeyTable;

static uint32_t fi_key_hash(const FiPosKey *k, int withName)
{
    uint32_t h = 2166136261u;
    h = (h ^ (uint32_t)(uint16_t)k->model) * 16777619u;
    h = (h ^ (uint32_t)(uint8_t)k->camera) * 16777619u;
    h = (h ^ k->generation) * 16777619u;
    if (withName) {
        h = (h ^ k->sub) * 16777619u;
        h = (h ^ k->ordinal) * 16777619u;
    } else {
        h = (h ^ fi_key_object_group(k)) * 16777619u;
    }
    return h;
}

/* Bucket equality mirrors fi_key_same_group / fi_key_equal exactly. */
static int fi_key_match(const FiPosKey *a, const FiPosKey *b, int withName)
{
    return withName ? fi_key_equal(a, b) : fi_key_same_group(a, b);
}

static uint32_t fi_table_probe(const FiKeyTable *t, const FiPosKey *k, int withName)
{
    uint32_t mask = t->cap - 1u;
    uint32_t i = fi_key_hash(k, withName) & mask;
    while (t->slot[i].valid && !fi_key_match(&t->slot[i], k, withName)) {
        i = (i + 1u) & mask;
    }
    return i;
}

#ifdef MP6_FI_REPLAY_TEST
static unsigned s_fiTableBuilds;
#endif

/* Build the table over `keys[0..n)`. Invalid keys are never inserted: they
 * have no identity, so they belong to no group and name nothing. */
static void fi_table_build(FiKeyTable *t, const FiStream *stream, int withName)
{
    const FiPosKey *keys = stream->posKey;
    const uint32_t n = stream->keyCount;
    uint32_t need = 64, j;
#ifdef MP6_FI_REPLAY_TEST
    ++s_fiTableBuilds;
#endif
    t->ok = 0;
    while ((uint64_t)need < (uint64_t)n * 2u) {
        if (need > UINT32_MAX / 2u) return;
        need *= 2u;
    }
    if (need > t->cap) {
        uint32_t capKey = t->cap, capCount = t->cap, capFirst = t->cap, capRejected = t->cap;
        if (!fi_grow((void **)&t->slot, &capKey, need, sizeof(FiPosKey)) ||
            !fi_grow((void **)&t->count, &capCount, need, sizeof(uint32_t)) ||
            !fi_grow((void **)&t->first, &capFirst, need, sizeof(int32_t)) ||
            !fi_grow((void **)&t->rejected, &capRejected, need, sizeof(uint8_t))) {
            return;
        }
        /* fi_grow rounds each independently; the table indexes all four with
         * one mask, so adopt the smallest common power of two it produced. */
        t->cap = capKey < capCount ? capKey : capCount;
        if (capFirst < t->cap) t->cap = capFirst;
        if (capRejected < t->cap) t->cap = capRejected;
    }
    memset(t->slot, 0, (size_t)t->cap * sizeof(FiPosKey));
    memset(t->rejected, 0, (size_t)t->cap);
    for (j = 0; j < n; ++j) {
        uint32_t at;
        if (!keys[j].valid) continue;
        at = fi_table_probe(t, &keys[j], withName);
        if (!t->slot[at].valid) {
            t->slot[at] = keys[j];
            t->count[at] = 1;
            t->first[at] = (int32_t)j;
        } else {
            t->count[at]++;
            if (withName && fi_key_ao_coverage(&keys[j]) && !t->rejected[at]) {
                const uint32_t first = (uint32_t)t->first[at];
                /* Cache disagreement in the same sealed name table that
                 * owns the duplicate count. Rotation preserves both. */
                if (first >= stream->posCount || j >= stream->posCount ||
                    memcmp(stream->data + stream->posOff[first],
                           stream->data + stream->posOff[j], 48) != 0)
                    t->rejected[at] = 1;
            }
        }
    }
    t->ok = 1;
}

/* Count of keys matching `k`, and the lowest index carrying it (-1 if none). */
static uint32_t fi_table_lookup(const FiKeyTable *t, const FiPosKey *k, int withName,
                                int32_t *firstOut)
{
    uint32_t at;
    if (firstOut != NULL) *firstOut = -1;
    if (!t->ok || t->cap == 0) return 0;
    at = fi_table_probe(t, k, withName);
    if (!t->slot[at].valid) return 0;
    if (firstOut != NULL) *firstOut = t->first[at];
    return t->count[at];
}

/* Per-side grow-only scratch; the two banks rotate when the previous census
 * owner is reused. */
static FiKeyTable s_curGroupTab, s_curNameTab, s_prevGroupTab, s_prevNameTab;

static int fi_equivalent_ao_copies(const FiPosKey *key, uint32_t current, uint32_t previous)
{
    return current > 1 && current == previous && fi_key_ao_coverage(key) &&
           !s_curNameTab.rejected[fi_table_probe(&s_curNameTab, key, 1)] &&
           !s_prevNameTab.rejected[fi_table_probe(&s_prevNameTab, key, 1)];
}

static int fi_census_owner_matches(const FiStream *prev)
{
    return prev != NULL && prev->sealed && prev->walkOk &&
           s_censusOwner.valid && s_censusOwner.stream == prev &&
           s_censusOwner.tick == prev->tick &&
           s_censusOwner.posKey == prev->posKey &&
           s_censusOwner.keyCount == prev->keyCount &&
           s_curGroupTab.ok && s_curNameTab.ok;
}

static void fi_census_owner_record(const FiStream *cur)
{
    if (cur != NULL && cur->sealed && cur->walkOk &&
        s_curGroupTab.ok && s_curNameTab.ok) {
        s_censusOwner.stream = cur;
        s_censusOwner.tick = cur->tick;
        s_censusOwner.posKey = cur->posKey;
        s_censusOwner.keyCount = cur->keyCount;
        s_censusOwner.valid = 1;
    } else {
        fi_census_owner_invalidate();
    }
}

static void fi_census_tables_swap(void)
{
    FiKeyTable table;
    table = s_curGroupTab;
    s_curGroupTab = s_prevGroupTab;
    s_prevGroupTab = table;
    table = s_curNameTab;
    s_curNameTab = s_prevNameTab;
    s_prevNameTab = table;
}

/* A private AO draw must advance exactly like its visible HSF mesh. Validate
 * the entire object group once per seal, before pairing any member. Multiple
 * copies of a named AO matrix can follow the unique visible HSF pose when all
 * copies and that pose have the same payload on each seal. A missing member,
 * duplicate visible instance, or conflicting matrix snaps both populations.
 * Legacy ordinal groups keep their existing conservative policy unchanged. */
static void fi_validate_object_groups(const FiStream *cur, const FiStream *prev)
{
    uint32_t i;
    if (!s_curGroupTab.ok || !s_curNameTab.ok ||
        !s_prevGroupTab.ok || !s_prevNameTab.ok) return;
    for (i = 0; i < cur->posCount; ++i) {
        const FiPosKey *key = &cur->posKey[i];
        uint16_t object = fi_key_object_group(key);
        uint32_t at;
        FiPosKey visible;
        int32_t mainCur = -1, mainPrev = -1, copyPrev = -1;
        if (!key->valid || !object) continue;
        at = fi_table_probe(&s_curGroupTab, key, 0);
        if (s_curGroupTab.rejected[at]) continue;
        visible = *key;
        visible.sub = object;
        visible.ordinal = 0;
        const uint32_t copyCurCount = fi_table_lookup(&s_curNameTab, key, 1, NULL);
        const uint32_t copyPrevCount = fi_table_lookup(&s_prevNameTab, key, 1, &copyPrev);
        if (fi_table_lookup(&s_curNameTab, &visible, 1, &mainCur) != 1 ||
            fi_table_lookup(&s_prevNameTab, &visible, 1, &mainPrev) != 1 ||
            ((copyCurCount != 1 || copyPrevCount != 1) &&
             !fi_equivalent_ao_copies(key, copyCurCount, copyPrevCount)) ||
            mainCur < 0 || (uint32_t)mainCur >= cur->posCount ||
            mainPrev < 0 || (uint32_t)mainPrev >= prev->posCount ||
            copyPrev < 0 || (uint32_t)copyPrev >= prev->posCount ||
            (key->sub < 0x8000u && key->ordinal != 0) ||
            memcmp(cur->data + cur->posOff[i], cur->data + cur->posOff[mainCur], 48) ||
            memcmp(prev->data + prev->posOff[copyPrev], prev->data + prev->posOff[mainPrev], 48)) {
            s_curGroupTab.rejected[at] = 1;
        }
    }
}

/* The linear REFERENCE census the tables replaced: counts keys in
 * `keys[0..n)` belonging to key `k`'s group, and how many carry k's exact
 * (sub, ordinal) name. Retained deliberately -- under MP6_FI_DIAG>=3
 * fi_pair_stream runs it alongside the tables on every key of every tick and
 * prints any disagreement, so the optimisation has a live oracle rather than
 * an argument. */
static void fi_group_census(const FiPosKey *k, const FiPosKey *keys, uint32_t n,
                            uint32_t *groupCount, uint32_t *ordinalCount)
{
    uint32_t j, g = 0, o = 0;
    for (j = 0; j < n; ++j) {
        if (fi_key_same_group(k, &keys[j])) {
            g++;
            if (keys[j].sub == k->sub && keys[j].ordinal == k->ordinal) o++;
        }
    }
    *groupCount = g;
    *ordinalCount = o;
}

/* Pair stream N against N-1 by key (fast path: same index). Rejections only
 * clear cur->prevPos[i], so the matrix presents at tick N; nothing here can
 * drop a draw.
 *
 * Group guard: an ordinal is an emission index, so when a model's pos-load
 * membership changes (culling, a node newly deferred, LOD) every later ordinal
 * names a different node, and blending them flashes displaced geometry. A pair
 * interpolates only if its group has the same count on both sides and its key
 * is unique on both (a model drawn twice under one camera duplicates keys).
 * Authored HSF meshes use per-object groups, so unrelated culling doesn't snap
 * a visible object; their visible and AO matrices must also match byte for
 * byte. A same-count swap within one ordinal group in one tick stays
 * undetectable, and no scene does that. */
static void fi_pair_stream(FiStream *cur, const FiStream *prev)
{
    uint32_t i;
    uint32_t diagReordered = 0, diagUnmatched = 0, diagGroupSnap = 0;
    /* Why a matrix ended up unpaired, split by cause. "nokey" is the one that
     * matters most in practice: a pos load emitted outside any Hu3DExec model
     * bracket has NO identity at all and can never pair, so it snaps to tick N
     * forever. While the camera is still that is invisible (a snapped matrix
     * and an interpolated one render identically); during a camera pan it is
     * the whole defect -- see the pan-phase section of
     * docs/history/F3_LEAF_STROBE.md. */
    uint32_t diagNoKey = 0, diagNoPrevGroup = 0, diagCountDiff = 0, diagDup = 0;
    uint32_t diagObjectSnap = 0;
    uint32_t diagNoKeyInCam = 0; /* of those, the ones inside a 3D camera */
    uint32_t diagNoPrev = 0;     /* no usable predecessor stream at all */
    fi_pair_cache_invalidate();
    if (!cur->walkOk) {
        fi_census_owner_invalidate_stream(cur);
        return;
    }
    if (!fi_grow((void **)&cur->prevPos, &cur->prevPosCap,
                 cur->posCount, sizeof(int32_t))) {
        cur->walkOk = 0;
        fi_census_owner_invalidate_stream(cur);
        return;
    }
    if (prev != NULL && prev->walkOk) {
        if (cur->sealed && fi_census_owner_matches(prev)) {
            /* The old current tables are exactly `prev`'s census. Move those
             * table structs to the previous-bank slots, then rebuild only the
             * new current side. No key/table bytes are copied. */
            fi_census_tables_swap();
            fi_table_build(&s_curGroupTab, cur, 0);
            fi_table_build(&s_curNameTab, cur, 1);
        } else {
            fi_table_build(&s_curGroupTab, cur, 0);
            fi_table_build(&s_curNameTab, cur, 1);
            fi_table_build(&s_prevGroupTab, prev, 0);
            fi_table_build(&s_prevNameTab, prev, 1);
        }
        fi_validate_object_groups(cur, prev);
        fi_census_owner_record(cur);
    } else {
        fi_census_owner_invalidate_stream(cur);
    }
    for (i = 0; i < cur->posCount; ++i) {
        uint32_t gCur, oCur, gPrev, oPrev;
        int32_t prevAt;
        cur->prevPos[i] = -1;
        if (!prev || !prev->walkOk) { diagNoPrev++; continue; }
        if (!s_curGroupTab.ok || !s_curNameTab.ok ||
            !s_prevGroupTab.ok || !s_prevNameTab.ok) { diagNoPrev++; continue; }
        if (!cur->posKey[i].valid) {
            diagNoKey++;
            if (cur->posKey[i].camera >= 0) diagNoKeyInCam++;
            continue;
        }
        /* An allocation failure in any table degrades to "nothing pairs this
         * tick" -- the same one-directional degradation every other rejection
         * here uses, never a wrong pair. */
        gCur = fi_table_lookup(&s_curGroupTab, &cur->posKey[i], 0, NULL);
        oCur = fi_table_lookup(&s_curNameTab, &cur->posKey[i], 1, NULL);
        gPrev = fi_table_lookup(&s_prevGroupTab, &cur->posKey[i], 0, NULL);
        oPrev = fi_table_lookup(&s_prevNameTab, &cur->posKey[i], 1, &prevAt);
        if (fi_diag() >= 3) {
            /* Oracle for the linear-to-hashed census change: the reference
             * scan and the table must agree on every key of every tick, and
             * the table's first-index must be the exact match the old search
             * returned. Any line here means the optimisation changed a
             * pairing decision, which is a correctness bug, not a slow path. */
            uint32_t rg, ro, pg, po;
            uint32_t j;
            int32_t refAt = -1;
            fi_group_census(&cur->posKey[i], cur->posKey, cur->keyCount, &rg, &ro);
            fi_group_census(&cur->posKey[i], prev->posKey, prev->keyCount, &pg, &po);
            for (j = 0; j < prev->keyCount; ++j) {
                if (fi_key_equal(&cur->posKey[i], &prev->posKey[j])) { refAt = (int32_t)j; break; }
            }
            if (rg != gCur || ro != oCur || pg != gPrev || po != oPrev || refAt != prevAt) {
                fprintf(stderr, "[MP6-FI] CENSUS MISMATCH tick=%ld idx=%u table(g=%u o=%u pg=%u po=%u at=%d) "
                                "scan(g=%u o=%u pg=%u po=%u at=%d)\n",
                        cur->tick, i, gCur, oCur, gPrev, oPrev, prevAt,
                        rg, ro, pg, po, refAt);
            }
        }
        const int multiple = oCur != 1 || oPrev != 1;
        const int equivalentAo = multiple && fi_equivalent_ao_copies(&cur->posKey[i], oCur, oPrev);
        if (gCur != gPrev || (multiple && !equivalentAo)) {
            /* membership changed, or ambiguous duplicate key: snap this pair */
            if (gPrev == 0) diagNoPrevGroup++;
            else if (oCur != 1 || oPrev != 1) diagDup++;
            else diagCountDiff++;
            if (fi_diag() && gPrev != 0) diagGroupSnap++;
            continue;
        }
        if (fi_key_object_group(&cur->posKey[i]) &&
            s_curGroupTab.rejected[fi_table_probe(&s_curGroupTab, &cur->posKey[i], 0)]) {
            diagObjectSnap++;
            if (fi_diag()) diagGroupSnap++;
            continue;
        }
        if (equivalentAo) {
            /* The group validator compared all copies with this unique
             * visible matrix. Use the same predecessor as the visible mesh. */
            FiPosKey visible = cur->posKey[i];
            visible.sub = fi_key_object_group(&visible);
            visible.ordinal = 0;
            (void)fi_table_lookup(&s_prevNameTab, &visible, 1, &prevAt);
        } else if (i < prev->posCount && fi_key_equal(&cur->posKey[i], &prev->posKey[i])) {
            cur->prevPos[i] = (int32_t)i;
            continue;
        }
        /* An ordinary key names one prior matrix; proven repeated coverage
         * refers to the same prior main matrix for every copy. */
        cur->prevPos[i] = prevAt;
        if (cur->prevPos[i] >= 0) diagReordered++; else diagUnmatched++;
    }
    if (fi_diag() >= 3) {
        fprintf(stderr, "[MP6-FI] pair tick=%ld pos=%u paired=%u reordered=%u | unpaired: "
                        "nokey=%u (incam=%u) noprev=%u noprevgroup=%u countdiff=%u dup=%u "
                        "unmatched=%u objectSnap=%u\n",
                cur->tick, cur->posCount,
                cur->posCount - (diagNoKey + diagNoPrev + diagNoPrevGroup + diagCountDiff +
                                 diagDup + diagUnmatched + diagObjectSnap),
                diagReordered, diagNoKey, diagNoKeyInCam, diagNoPrev, diagNoPrevGroup,
                diagCountDiff, diagDup, diagUnmatched, diagObjectSnap);
    } else if (fi_diag() && (diagReordered || diagGroupSnap)) {
        fprintf(stderr, "[MP6-FI] pair tick=%ld pos=%u reordered=%u unmatched=%u groupsnap=%u\n",
                cur->tick, cur->posCount, diagReordered, diagUnmatched, diagGroupSnap);
    }
}

/* =======================================================================
 * TRS decompose / advance / recompose + normal-matrix recompute.
 *
 * Matrices are GC Mtx (row-major 3 rows x 4 cols; column j of the 3x3 is
 * the image of basis vector j, column 3 is translation). All math in
 * doubles for headroom; results written back as f32 big-endian.
 * ======================================================================= */

typedef struct {
    double m[3][4];
} FiMtx;

static void fi_read_mtx(const uint8_t *p, FiMtx *out)
{
    int r, c;
    for (r = 0; r < 3; ++r)
        for (c = 0; c < 4; ++c)
            out->m[r][c] = rd_bef32(p + (r * 4 + c) * 4);
}

static void fi_write_mtx(uint8_t *p, const FiMtx *in)
{
    int r, c;
    for (r = 0; r < 3; ++r)
        for (c = 0; c < 4; ++c)
            wr_bef32(p + (r * 4 + c) * 4, (float)in->m[r][c]);
}

typedef struct {
    double t[3];    /* translation */
    double s[3];    /* per-column scale */
    double q[4];    /* rotation quaternion (w,x,y,z) */
    int mirror;     /* column 0 is reflected: M = T * R * S * diag(-1, 1, 1) */
} FiTrs;

static int fi_finite3(const double *v) { return isfinite(v[0]) && isfinite(v[1]) && isfinite(v[2]); }

/* 3x3 -> quaternion (Shepperd). R is column-orthonormal by construction. */
static void fi_quat_from_rot(const double R[3][3], double q[4])
{
    double tr = R[0][0] + R[1][1] + R[2][2];
    if (tr > 0.0) {
        double s = sqrt(tr + 1.0) * 2.0;
        q[0] = 0.25 * s;
        q[1] = (R[2][1] - R[1][2]) / s;
        q[2] = (R[0][2] - R[2][0]) / s;
        q[3] = (R[1][0] - R[0][1]) / s;
    } else if (R[0][0] > R[1][1] && R[0][0] > R[2][2]) {
        double s = sqrt(1.0 + R[0][0] - R[1][1] - R[2][2]) * 2.0;
        q[0] = (R[2][1] - R[1][2]) / s;
        q[1] = 0.25 * s;
        q[2] = (R[0][1] + R[1][0]) / s;
        q[3] = (R[0][2] + R[2][0]) / s;
    } else if (R[1][1] > R[2][2]) {
        double s = sqrt(1.0 + R[1][1] - R[0][0] - R[2][2]) * 2.0;
        q[0] = (R[0][2] - R[2][0]) / s;
        q[1] = (R[0][1] + R[1][0]) / s;
        q[2] = 0.25 * s;
        q[3] = (R[1][2] + R[2][1]) / s;
    } else {
        double s = sqrt(1.0 + R[2][2] - R[0][0] - R[1][1]) * 2.0;
        q[0] = (R[1][0] - R[0][1]) / s;
        q[1] = (R[0][2] + R[2][0]) / s;
        q[2] = (R[1][2] + R[2][1]) / s;
        q[3] = 0.25 * s;
    }
}

static void fi_rot_from_quat(const double q[4], double R[3][3])
{
    double w = q[0], x = q[1], y = q[2], z = q[3];
    R[0][0] = 1 - 2 * (y * y + z * z); R[0][1] = 2 * (x * y - w * z);     R[0][2] = 2 * (x * z + w * y);
    R[1][0] = 2 * (x * y + w * z);     R[1][1] = 1 - 2 * (x * x + z * z); R[1][2] = 2 * (y * z - w * x);
    R[2][0] = 2 * (x * z - w * y);     R[2][1] = 2 * (y * z + w * x);     R[2][2] = 1 - 2 * (x * x + y * y);
}

/* M = T * R * S with column scales; 0 when not decomposable (tiny scale,
 * non-finite, badly skewed) and the pair is passed through. Exact only for
 * similarity transforms: sheared modelviews (non-uniform parent scale times a
 * child rotation, e.g. mode select's bridges) lose the shear, so callers carry
 * the residual B - compose(decompose(B)).
 *
 * A mirrored matrix (negative determinant: a model drawn with a negative
 * scale, like Body Builder's right-hand lever machines, scale (-1, 1, 1) with
 * HU3D_ATTR_CULL_FRONT) is a rotation times a reflection. The reflection is
 * folded into column 0 (any reflection R' equals the rotation R' * diag(-1,1,1)
 * times diag(-1,1,1)), so the rest decomposes like any other matrix and
 * fi_compose puts the reflection back. Passing mirrored matrices through
 * verbatim left them at tick N while everything around them was drawn
 * between N-1 and N: on replays the mirrored geometry slid against the
 * scene whenever the camera moved. */
static int fi_decompose(const FiMtx *M, FiTrs *out)
{
    double R[3][3];
    double det, qn;
    int c, r;
    for (c = 0; c < 3; ++c) {
        double len = sqrt(M->m[0][c] * M->m[0][c] + M->m[1][c] * M->m[1][c] + M->m[2][c] * M->m[2][c]);
        if (!isfinite(len) || len < 1e-9) return 0;
        out->s[c] = len;
        for (r = 0; r < 3; ++r) R[r][c] = M->m[r][c] / len;
    }
    det = R[0][0] * (R[1][1] * R[2][2] - R[1][2] * R[2][1]) -
          R[0][1] * (R[1][0] * R[2][2] - R[1][2] * R[2][0]) +
          R[0][2] * (R[1][0] * R[2][1] - R[1][1] * R[2][0]);
    if (!isfinite(det)) return 0;
    out->mirror = det < 0.0;
    if (out->mirror) {
        for (r = 0; r < 3; ++r) R[r][0] = -R[r][0];
        det = -det;
    }
    if (det < 0.5) return 0; /* badly skewed: verbatim */
    fi_quat_from_rot((const double(*)[3])R, out->q);
    /* Shepperd's formula assumes R is orthonormal. On a sheared modelview it is
     * not, and the quaternion comes back NON-UNIT -- fi_rot_from_quat() would
     * then scale as well as rotate (and |dot| can exceed 1 in fi_advance).
     * Normalise so the rotation half is a pure rotation and 100% of the shear
     * lands in the caller's residual instead of leaking into the arc. */
    qn = sqrt(out->q[0] * out->q[0] + out->q[1] * out->q[1] +
              out->q[2] * out->q[2] + out->q[3] * out->q[3]);
    if (!isfinite(qn) || qn < 1e-9) return 0;
    for (r = 0; r < 4; ++r) out->q[r] /= qn;
    out->t[0] = M->m[0][3];
    out->t[1] = M->m[1][3];
    out->t[2] = M->m[2][3];
    if (!fi_finite3(out->t) || !isfinite(out->q[0])) return 0;
    return 1;
}

/* Worst per-column SCALE CHANGE between two decomposed matrices, expressed as a
 * ratio above 1: max_i max(sb_i/sa_i, sa_i/sb_i) - 1. Symmetric on purpose, so
 * a 2x grow and a 2x shrink both read 1.0 and one threshold covers both
 * directions of a pop. fi_decompose rejects any column shorter than 1e-9 and
 * every length it accepts is finite, so both divisions are safe on any pair
 * that reached here. */
static double fi_scale_ratio(const FiTrs *a, const FiTrs *b)
{
    double worst = 1.0;
    int i;
    for (i = 0; i < 3; ++i) {
        double u = b->s[i] / a->s[i];
        double v = a->s[i] / b->s[i];
        double m = (u > v) ? u : v;
        if (m > worst) worst = m;
    }
    return worst - 1.0;
}

/* Extrapolate a -> b to t = 1 + alpha (slerp past b; translation and scale
 * linear). holdScale keeps b's scale (the scale gate); a no-op at alpha = 0. */
static void fi_advance(const FiTrs *a, const FiTrs *b, double alpha, int holdScale, FiTrs *out)
{
    double dot, t = 1.0 + alpha;
    double qa[4];
    int i;
    out->mirror = b->mirror; /* fi_prepare_pair pairs only equal handedness */
    for (i = 0; i < 3; ++i) {
        out->t[i] = b->t[i] + (b->t[i] - a->t[i]) * alpha;
        if (holdScale) {
            out->s[i] = b->s[i];
            continue;
        }
        out->s[i] = b->s[i] + (b->s[i] - a->s[i]) * alpha;
        if (out->s[i] < 1e-9) out->s[i] = b->s[i]; /* sign-flip guard */
    }
    memcpy(qa, a->q, sizeof(qa));
    dot = qa[0] * b->q[0] + qa[1] * b->q[1] + qa[2] * b->q[2] + qa[3] * b->q[3];
    if (dot < 0.0) { /* take the short arc */
        for (i = 0; i < 4; ++i) qa[i] = -qa[i];
        dot = -dot;
    }
    if (dot > 0.9995) { /* near-identical: nlerp-extrapolate + renormalize */
        double n = 0.0;
        for (i = 0; i < 4; ++i) {
            out->q[i] = qa[i] + (b->q[i] - qa[i]) * t;
            n += out->q[i] * out->q[i];
        }
        n = sqrt(n);
        if (n < 1e-9) { memcpy(out->q, b->q, sizeof(out->q)); return; }
        for (i = 0; i < 4; ++i) out->q[i] /= n;
    } else {
        double theta = acos(dot);
        double sinT = sin(theta);
        double wa = sin((1.0 - t) * theta) / sinT;
        double wb = sin(t * theta) / sinT;
        for (i = 0; i < 4; ++i) out->q[i] = wa * qa[i] + wb * b->q[i];
    }
}

static void fi_compose(const FiTrs *in, FiMtx *out)
{
    double R[3][3];
    int r, c;
    fi_rot_from_quat(in->q, R);
    for (r = 0; r < 3; ++r) {
        for (c = 0; c < 3; ++c) out->m[r][c] = R[r][c] * in->s[c];
        if (in->mirror) out->m[r][0] = -out->m[r][0];
        out->m[r][3] = in->t[r];
    }
}

/* out = x * y for 3x4 affine matrices (implicit bottom row 0 0 0 1). */
static void fi_mtx_mul(const FiMtx *x, const FiMtx *y, FiMtx *out)
{
    FiMtx o;
    int r, c;
    for (r = 0; r < 3; ++r) {
        for (c = 0; c < 4; ++c)
            o.m[r][c] = x->m[r][0] * y->m[0][c] + x->m[r][1] * y->m[1][c] + x->m[r][2] * y->m[2][c];
        o.m[r][3] += x->m[r][3];
    }
    *out = o;
}

/* Inverse of a rigid view matrix (rotation + translation): R^T, -R^T t. */
static void fi_mtx_rigid_inverse(const FiMtx *m, FiMtx *out)
{
    int r, c;
    for (r = 0; r < 3; ++r) {
        for (c = 0; c < 3; ++c) out->m[r][c] = m->m[c][r];
        out->m[r][3] = -(m->m[0][r] * m->m[0][3] + m->m[1][r] * m->m[1][3] + m->m[2][r] * m->m[2][3]);
    }
}

/* D raised to alpha for a rigid D: rotation q^alpha (the arc slerp takes from
 * the identity), translation scaled linearly. alpha = 0 is the identity. */
static void fi_rigid_pow(const FiTrs *d, double alpha, FiMtx *out)
{
    FiTrs p;
    double q[4], half, sinHalf, ang;
    int i;
    memcpy(q, d->q, sizeof(q));
    if (q[0] < 0.0) for (i = 0; i < 4; ++i) q[i] = -q[i]; /* short arc */
    half = acos(q[0] > 1.0 ? 1.0 : q[0]);
    sinHalf = sin(half);
    ang = half * alpha;
    p.q[0] = cos(ang);
    for (i = 1; i < 4; ++i) p.q[i] = sinHalf > 1e-12 ? q[i] / sinHalf * sin(ang) : 0.0;
    if (sinHalf <= 1e-12) p.q[0] = 1.0;
    p.mirror = 0;
    for (i = 0; i < 3; ++i) {
        p.t[i] = d->t[i] * alpha;
        p.s[i] = 1.0;
    }
    fi_compose(&p, out);
}

/* Normal matrix = inverse-transpose of the pos 3x3 (hsfdraw.c's own
 * PSMTXInvXpose relationship), written in GXLoadNrmMtxImm's repacked
 * 9-float order. 0 = singular -> caller leaves the nrm load verbatim. */
static int fi_write_nrm_from_pos(uint8_t *payload, const FiMtx *pos)
{
    const double(*m)[4] = pos->m;
    double det = m[0][0] * (m[1][1] * m[2][2] - m[1][2] * m[2][1]) -
                 m[0][1] * (m[1][0] * m[2][2] - m[1][2] * m[2][0]) +
                 m[0][2] * (m[1][0] * m[2][1] - m[1][1] * m[2][0]);
    double inv[3][3];
    int r, c, i;
    if (!isfinite(det) || fabs(det) < 1e-12) return 0;
    /* inverse of the 3x3 (adjugate/det) */
    inv[0][0] = (m[1][1] * m[2][2] - m[1][2] * m[2][1]) / det;
    inv[0][1] = (m[0][2] * m[2][1] - m[0][1] * m[2][2]) / det;
    inv[0][2] = (m[0][1] * m[1][2] - m[0][2] * m[1][1]) / det;
    inv[1][0] = (m[1][2] * m[2][0] - m[1][0] * m[2][2]) / det;
    inv[1][1] = (m[0][0] * m[2][2] - m[0][2] * m[2][0]) / det;
    inv[1][2] = (m[0][2] * m[1][0] - m[0][0] * m[1][2]) / det;
    inv[2][0] = (m[1][0] * m[2][1] - m[1][1] * m[2][0]) / det;
    inv[2][1] = (m[0][1] * m[2][0] - m[0][0] * m[2][1]) / det;
    inv[2][2] = (m[0][0] * m[1][1] - m[0][1] * m[1][0]) / det;
    /* inverse-TRANSPOSE, rows in GXLoadNrmMtxImm's mtx[0],[1],[2] /
     * [4],[5],[6] / [8],[9],[10] order == the 3x3's rows */
    i = 0;
    for (r = 0; r < 3; ++r)
        for (c = 0; c < 3; ++c)
            wr_bef32(payload + (i++) * 4, (float)inv[c][r]);
    return 1;
}

/* Endpoint preparation is independent of alpha and live scale/residual
 * policy. Keep those decisions in the builder; cache only the same double
 * arithmetic it previously repeated on every present. */
struct FiPreparedPair {
    FiTrs a, b;
    FiMtx current, rebuilt;
    double distanceSq, qdot, scaleRatio;
};
enum { FI_PAIR_EMPTY, FI_PAIR_EQUAL, FI_PAIR_INVALID, FI_PAIR_READY };

static uint8_t fi_prepare_pair(const uint8_t *pa, const uint8_t *pb, FiPreparedPair *p)
{
    FiMtx a;
    double dx, dy, dz;
    if (memcmp(pa, pb, 48) == 0) return FI_PAIR_EQUAL;
    fi_read_mtx(pa, &a);
    fi_read_mtx(pb, &p->current);
    if (!fi_decompose(&a, &p->a) || !fi_decompose(&p->current, &p->b) ||
        p->a.mirror != p->b.mirror) /* a handedness flip has no path between */
        return FI_PAIR_INVALID;
    dx = p->b.t[0] - p->a.t[0];
    dy = p->b.t[1] - p->a.t[1];
    dz = p->b.t[2] - p->a.t[2];
    p->distanceSq = dx * dx + dy * dy + dz * dz;
    p->qdot = fabs(p->a.q[0] * p->b.q[0] + p->a.q[1] * p->b.q[1] +
                   p->a.q[2] * p->b.q[2] + p->a.q[3] * p->b.q[3]);
    p->scaleRatio = fi_scale_ratio(&p->a, &p->b);
    if (p->distanceSq < FI_TRANS_SNAP_U * FI_TRANS_SNAP_U &&
        p->qdot > FI_ROT_SNAP_QDOT)
        fi_compose(&p->b, &p->rebuilt);
    return FI_PAIR_READY;
}

static int fi_pair_cache_begin(const FiStream *cur, const FiStream *prev)
{
    uint32_t count = cur->posCount < FI_PAIR_CACHE_MAX ? cur->posCount : FI_PAIR_CACHE_MAX;
    if (s_pairCacheCur == cur && s_pairCachePrev == prev && s_pairCacheCount == count)
        return 1;
    fi_pair_cache_invalidate();
    if (!count || !fi_grow((void **)&s_pairCache, &s_pairCacheCap, count, sizeof(*s_pairCache)) ||
        !fi_grow((void **)&s_pairState, &s_pairStateCap, count, sizeof(*s_pairState)))
        return 0;
    memset(s_pairState, FI_PAIR_EMPTY, count);
    s_pairCacheCur = cur;
    s_pairCachePrev = prev;
    s_pairCacheCount = count;
    return 1;
}

/* =======================================================================
 * Frame-boundary hooks (called from aurora_bridge.c).
 * ======================================================================= */

static void fi_set_active(int on)
{
    if (!on) fi_census_owner_invalidate();
    if (on && !s_active) {
        aurora_gx_set_drain_capture(fi_capture_sink, NULL);
        s_active = 1;
        if (fi_diag()) fprintf(stderr, "[MP6-FI] capture armed (unlocked fps ON)\n");
    } else if (!on && s_active) {
#ifdef _WIN32
        for (int slot = 0; slot < FI_STREAM_SLOTS; ++slot) fi_release_rt_scenes(&s_streams[slot]);
#endif
        aurora_gx_set_drain_capture(NULL, NULL);
        s_active = 0;
        fi_pair_cache_invalidate();
        s_cur = -1;
        s_latest = -1;
        s_prev = -1; /* retention invalidated; buffers kept (grow-only) */
        s_replayBudgetNs = 0;
        fi_present_order_reset();
        mp6_fi_model_reset();
    }
}

/* ---- CPU-deformed vertex buffers (include/mp6_fi_model.h) ----
 * Morphs, clusters and skinning rewrite vertex and normal buffers each tick
 * while their matrices stay fixed, so the matrix rewrite can't move them. Each
 * seal snapshots the buffers Hu3DExec reported; a replay blends the live
 * buffers to N + alpha * (N - (N-1)) and restores N after Aurora copied them.
 * A buffer moving as far as the translation gate stays at N. */
typedef struct {
    float *data;
    uint32_t floats;
    uint32_t offset; /* into the slot's snapshot arena, in floats */
    uint32_t prevOffset; /* the same buffer in the previous slot's arena */
} FiDefBuf;

typedef struct {
    FiDefBuf *bufs;
    uint32_t count, bufCap;
    float *arena;
    uint32_t used, arenaCap;
    /* Buffers that moved between the previous seal and this one, by less
     * than the translation gate: the only ones a replay blends and restores.
     * Both snapshots stay fixed until the next seal, so this is decided once
     * per tick instead of rescanning every buffer on every replay -- by the
     * window's first blend (movingKnown), not the seal: when ticks come
     * faster than the display (Quick Party on a board), no replay is built
     * and the comparison of every skinned float is never needed. */
    uint32_t *moving;
    uint32_t movingCount, movingCap;
    int movingKnown;
} FiDefSet;

static FiDefSet s_def[2];

/* ---- Texture-matrix interpolation ----
 * Scrolling textures load GXLoadTexMtxImm, which the pos rewrite never touches.
 * N and N-1 loads are paired by order when both load the same banks in the same
 * sequence, and replays write N + alpha * (N - (N-1)). Any element moving 0.5+
 * in a tick (a wrap, a cut) stays at N, and so do flipbooks: smooth scrolls
 * move under 0.05 a tick, so a step of 0.1+, or one cell of a sheet up to 32
 * cells wide landing on the grid, is a cell change (Pokey Punch-out's dust,
 * w03's 8-cell sheet). */
#define FI_TEX_STEP_SNAP 0.1f

/* d = n1 - n0 is one cell of a sheet of 2..32 cells and both values sit on
 * that grid. */
static int fi_tex_cell_step(float n0, float n1)
{
    const float eps = 1e-4f;
    float d = fabsf(n1 - n0), cells, q0, q1;
    if (d < 1.0f / 32.0f - eps) return 0;
    cells = 1.0f / d;
    if (fabsf(cells - roundf(cells)) > cells * cells * eps) return 0;
    q0 = n0 / d;
    q1 = n1 / d;
    return fabsf(q0 - roundf(q0)) < 1e-3f && fabsf(q1 - roundf(q1)) < 1e-3f;
}
typedef struct {
    uint32_t cmd;  /* command index in the stream the replay was built from */
    uint32_t out;  /* offset of that command in s_replayBuf */
} FiTexOut;

static uint8_t *s_replayBuf;   /* defined with the replay builder below */
static uint32_t s_replayCap;
static FiTexOut *s_texOut;           /* recorded by the last full replay build */
static uint32_t s_texOutCount, s_texOutCap;
static uint32_t s_texPairCount;

static void fi_tex_pair(const FiStream *cur, const FiStream *prev)
{
    s_texPairCount = 0;
    if (cur == NULL || prev == NULL || !cur->walkOk || !prev->walkOk ||
        cur->texCount == UINT32_MAX || cur->texCount != prev->texCount) return;
    for (uint32_t i = 0; i < cur->texCount; ++i) {
        const FiCmd *a = &cur->commands[cur->texCommands[i]];
        const FiCmd *b = &prev->commands[prev->texCommands[i]];
        if (a->xfAddr != b->xfAddr || a->xfCount != b->xfCount) return;
    }
    s_texPairCount = cur->texCount;
}

#ifdef _WIN32
/* The full layout records retained texture loads in source order. Texture
 * ordinal identities may be used only if their whole GX census agrees. */
static const FiTexOut *fi_rt_texture_output(const FiStream *stream, uint32_t ordinal)
{
    if (ordinal >= s_texPairCount || stream->rtTextureCount != s_texPairCount) return NULL;
    const uint32_t command = stream->texCommands[ordinal];
    uint32_t first = 0, end = s_texOutCount;
    while (first < end) {
        const uint32_t middle = first + (end - first) / 2;
        if (s_texOut[middle].cmd < command) first = middle + 1;
        else end = middle;
    }
    if (first >= s_texOutCount || s_texOut[first].cmd != command || stream->commands[command].xfCount != 8)
        return NULL;
    return &s_texOut[first];
}
#endif

static void fi_tex_rewrite(const FiStream *cur, const FiStream *prev, double alpha)
{
    uint32_t i, k = 0;
    if (s_texPairCount == 0 || prev == NULL || alpha == 0.0) return;
#ifdef _WIN32
    if (cur->rtTextureAliasFailed) return;
    if (cur->rtTextureCount != s_texPairCount) {
        /* A load outside the game GX wrappers makes the masked texture
         * binding ambiguous. Keep the raster and ray UVs at the same tick. */
        if (cur->rtTextureAliasCount) return;
        for (i = 0; i < cur->rtCount; ++i)
            if (cur->rtScenes[i]->masked_triangles) return;
    }
    for (i = 0; i < cur->rtTextureAliasCount; ++i)
        if (!fi_rt_texture_output(cur, cur->rtTextureAliases[i].visible) ||
            !fi_rt_texture_output(cur, cur->rtTextureAliases[i].material)) return;
#endif
    for (i = 0; i < s_texOutCount; ++i) {
        const FiTexOut *e = &s_texOut[i];
        const FiCmd *c, *p;
        uint32_t j;
        int snap = 0;
        while (k < s_texPairCount && cur->texCommands[k] < e->cmd) ++k;
        if (k >= s_texPairCount || cur->texCommands[k] != e->cmd) continue;
        c = &cur->commands[e->cmd];
        p = &prev->commands[prev->texCommands[k]];
        if (e->out + c->size > s_replayCap || memcmp(s_replayBuf + e->out, cur->data + c->offset, 5) != 0)
            return; /* layout no longer matches the recorded offsets */
        /* A bottom row other than (0 0 0 1) is a projection (shadow map, projected
                 * texture). Its image was rendered on the tick through tick N's matrix and
                 * replays don't re-render it, so the matrix stays at N; advancing it slid
                 * m650's pillar shadows against their own picture. */
        if (c->xfCount == 12 && fi_proj_hold()) {
            const uint8_t *q = cur->data + c->offset + 5 + 4 * 8;
            if (rd_bef32(q) != 0.0f || rd_bef32(q + 4) != 0.0f || rd_bef32(q + 8) != 0.0f ||
                rd_bef32(q + 12) != 1.0f)
                continue;
        }
        for (j = 0; j < c->xfCount; ++j) {
            float n1 = rd_bef32(cur->data + c->offset + 5 + 4 * j);
            float n0 = rd_bef32(prev->data + p->offset + 5 + 4 * j);
            if (!(fabsf(n1 - n0) < FI_TEX_STEP_SNAP) || (n1 != n0 && fi_tex_cell_step(n0, n1))) {
                snap = 1;
                break;
            }
        }
        for (j = 0; j < c->xfCount; ++j) {
            float n1 = rd_bef32(cur->data + c->offset + 5 + 4 * j);
            float n0 = rd_bef32(prev->data + p->offset + 5 + 4 * j);
            wr_bef32(s_replayBuf + e->out + 5 + 4 * j, snap ? n1 : (float)(n1 + alpha * (n1 - n0)));
        }
    }
#ifdef _WIN32
    for (i = 0; i < cur->rtTextureAliasCount; ++i) {
        const FiRtTextureAlias *alias = &cur->rtTextureAliases[i];
        const FiTexOut *visible = fi_rt_texture_output(cur, alias->visible);
        const FiTexOut *material = fi_rt_texture_output(cur, alias->material);
        memcpy(s_replayBuf + material->out + 5, s_replayBuf + visible->out + 5, 32);
    }
#endif
}
static int s_defLatest = -1, s_defPrev = -1;

/* ---- Vertex arrays of the stream being replayed ----
 * The stream binds its arrays by address, and the game rewrites or frees that
 * memory in its next tick. Replays read a copy instead: every array the
 * latest stream binds, as it was when the tick ended. The copy is laid out by
 * address, so a stream that binds the same arrays finds each at the same
 * place in it (the renderer's retained recordings name those places).
 * MP6_FI_ARRAY_SNAPSHOT=0 reads the game's arrays as before. */
typedef struct {
    uintptr_t address;
    uint32_t size;   /* bytes; the largest size the stream binds it with */
    uint32_t offset; /* into s_arrArena */
} FiArr;
static FiArr *s_arr;
static uint32_t s_arrCount, s_arrCap;
static uint8_t *s_arrArena;
static uint32_t s_arrArenaCap;
static int s_arrValid;

static int fi_arr_enabled(void)
{
    static int s_on = -1;
    if (s_on < 0) {
        const char *env = getenv("MP6_FI_ARRAY_SNAPSHOT");
        s_on = !(env != NULL && env[0] == '0');
    }
    return s_on;
}

/* MP6_FI_ARRAY_VERIFY=1: every replay also blends the game's own buffers as
 * the old path did, and the snapshot must then equal game memory byte for
 * byte, array by array. Counts are printed with the snapshot statistics. */
static int fi_arr_verify(void)
{
    return 0;
}
static uint64_t s_arrVerifyOk, s_arrVerifyBad;

static int fi_arr_cmp(const void *a, const void *b)
{
    const FiArr *x = (const FiArr *)a, *y = (const FiArr *)b;
    if (x->address != y->address) return x->address < y->address ? -1 : 1;
    return (x->size < y->size) - (x->size > y->size); /* largest first */
}

/* The previous snapshot's addresses usually remain bound. Reuse their
 * sorted positions, never their sizes or vertex bytes. A hint can refer
 * to an entry just appended during collection. Misses always search the
 * sorted prefix, and collisions in the new suffix merge when we pack. */
static uint32_t *fi_arr_hint(uintptr_t address)
{
    static uint32_t slots[2048];
    return &slots[((address >> 4) ^ (address >> 19)) & 2047];
}

static uint32_t fi_arr_index(uintptr_t address, uint32_t count)
{
    uint32_t lo = 0, hi = s_arrCount;
    const uint32_t hint = *fi_arr_hint(address);
    if (hint < count && s_arr[hint].address == address) return hint;
    while (lo < hi) {
        uint32_t mid = (lo + hi) / 2;
        if (s_arr[mid].address < address) lo = mid + 1; else hi = mid;
    }
    return lo < s_arrCount && s_arr[lo].address == address ? lo : UINT32_MAX;
}

static int fi_arr_bind(uintptr_t address, uint32_t size, uint32_t *count)
{
    uint32_t slot = fi_arr_index(address, *count);
    if (slot == UINT32_MAX) {
        if (*count == UINT32_MAX ||
            !fi_grow((void **)&s_arr, &s_arrCap, *count + 1, sizeof(FiArr))) return 0;
        slot = (*count)++;
        s_arr[slot] = (FiArr){address, size, 0};
        *fi_arr_hint(address) = slot;
    } else if (s_arr[slot].size < size) {
        s_arr[slot].size = size;
    }
    return 1;
}

/* Where the snapshot holds the `floats` floats the game keeps at `data`. */
static float *fi_arr_target(const float *data, uint32_t floats)
{
    const uintptr_t begin = (uintptr_t)data, bytes = (uintptr_t)floats * sizeof(float);
    uint32_t lo = 0, hi = s_arrCount;
    while (lo < hi) { /* first entry that starts after the buffer does */
        uint32_t mid = (lo + hi) / 2;
        if (s_arr[mid].address <= begin) lo = mid + 1; else hi = mid;
    }
    while (lo > 0) {
        const FiArr *e = &s_arr[--lo];
        if (begin - e->address >= e->size) continue; /* ends before it */
        if (bytes > e->size - (begin - e->address)) return NULL; /* covers part of it */
        return (float *)(void *)(s_arrArena + e->offset + (begin - e->address));
    }
    return NULL;
}

/* Arrays a tick frame decoded beside the game found no copy of (read live). */
static _Thread_local int t_arrBeside;

static const void *fi_arr_source(const void *data, uint32_t size, void *user)
{
    const FiArr *e;
    (void)user;
    const uint32_t slot = s_arrValid ? fi_arr_index((uintptr_t)data, s_arrCount) : UINT32_MAX;
    e = slot == UINT32_MAX ? NULL : &s_arr[slot];
    if (e != NULL && size <= e->size) return s_arrArena + e->offset;
    return NULL;
}

static uint64_t fi_rd_be64(const uint8_t *p)
{
    uint64_t v = 0;
    int i;
    for (i = 0; i < 8; ++i) v = (v << 8) | p[i];
    return v;
}

/* Copy the arrays the walked stream binds. Called before the game runs again. */
static void fi_arr_snapshot(const FiStream *s)
{
    uint32_t i, kept = 0, total = 0, count = s_arrCount;
    const uint8_t *arenaBefore = s_arrArena;
    s_arrValid = 0;
    if (!fi_arr_enabled() || !s->walkOk) { s_arrCount = 0; return; }
    for (i = 0; i < count; ++i) s_arr[i].size = 0;
    for (i = 0; i < s->commandCount; ++i) {
        const FiCmd *c = &s->commands[i];
        uintptr_t address;
        uint32_t size;
        if (c->auroraSub < GX_AURORA_LOAD_ARRAYBASE || c->auroraSub > (GX_AURORA_LOAD_ARRAYBASE | 0xF)) continue;
        address = (uintptr_t)fi_rd_be64(s->data + c->offset + 3);
        size = rd_be32(s->data + c->offset + 11);
        if (address == 0 || size == 0) continue;
        if (!fi_arr_bind(address, size, &count)) { s_arrCount = 0; return; }
    }
    {   /* Arrays still bound from the frame decoded last: the stream may draw
         * from one without binding it again. */
        const void *bound[32];
        uint32_t boundSize[32], n = aurora_gx_bound_arrays(bound, boundSize, 32), k;
        for (k = 0; k < n; ++k) {
            if (!fi_arr_bind((uintptr_t)bound[k], boundSize[k], &count)) { s_arrCount = 0; return; }
        }
    }
    if (count > s_arrCount) qsort(s_arr, count, sizeof(FiArr), fi_arr_cmp);
    for (i = 0; i < count; ++i) { /* one entry per active address, the largest */
        if (!s_arr[i].size || (kept && s_arr[kept - 1].address == s_arr[i].address)) continue;
        if (s_arr[i].size > UINT32_MAX - total - 15u) { s_arrCount = 0; return; }
        *fi_arr_hint(s_arr[i].address) = kept;
        s_arr[kept] = s_arr[i];
        s_arr[kept].offset = total;
        total += (s_arr[i].size + 15u) & ~15u;
        ++kept;
    }
    s_arrCount = kept;
    if (!kept) return;
    if (!fi_grow((void **)&s_arrArena, &s_arrArenaCap, total, 1)) { s_arrCount = 0; return; }
#ifdef MP6_AURORA_RETAINED_REPLAY
    /* A recording names places in the old block. */
    if (s_arrArena != arenaBefore) aurora_gx_replay_invalidate();
#else
    (void)arenaBefore;
#endif
    for (i = 0; i < s_arrCount; ++i)
        memcpy(s_arrArena + s_arr[i].offset, (const void *)s_arr[i].address, s_arr[i].size);
    s_arrValid = 1;
}
static uint32_t s_defBlended; /* buffers blended by the replay in flight */
static int s_defBlendedThisWindow; /* this tick's replays decode (no reuse) */

static float fi_def_blend_value(float current, float previous, float alpha)
{
    return current + alpha * (current - previous);
}

static int fi_def_cmp(const void *a, const void *b)
{
    const FiDefBuf *x = (const FiDefBuf *)a, *y = (const FiDefBuf *)b;
    const uintptr_t lhs = (uintptr_t)x->data, rhs = (uintptr_t)y->data;
    return (lhs > rhs) - (lhs < rhs);
}

/* How a buffer moved between two ticks: 0 not at all, 1 by less than the snap
 * distance in every float, 2 some float by the snap distance or more. The same
 * answer as the largest |difference| would give (NaN differences count as
 * none), found with comparisons the compiler can do several floats at a time,
 * and a jump ends the search early. Every tick runs this over every skinned
 * vertex and normal: the largest part of the seal on a board. */
static int fi_def_motion(const float *n1, const float *n0, uint32_t floats)
{
    const float snap = (float)FI_TRANS_SNAP_U;
    uint32_t k = 0;
    int moved = 0;
    while (k < floats) {
        const uint32_t end = floats - k > 256u ? k + 256u : floats;
        int jumped = 0;
        for (; k < end; ++k) {
            const float d = fabsf(n1[k] - n0[k]);
            moved |= d > 0.0f;
            jumped |= d >= snap;
        }
        if (jumped) return 2;
    }
    return moved;
}

static void fi_def_find_moving(FiDefSet *cur, const FiDefSet *prev)
{
    uint32_t i;
    for (i = 0; i < cur->count; ++i) {
        FiDefBuf *b = &cur->bufs[i];
        const FiDefBuf *p = NULL;
        uint32_t lo = 0, hi = prev->count;
        while (lo < hi) {
            uint32_t mid = (lo + hi) / 2;
            if ((uintptr_t)prev->bufs[mid].data < (uintptr_t)b->data) lo = mid + 1; else hi = mid;
        }
        if (lo < prev->count && prev->bufs[lo].data == b->data) p = &prev->bufs[lo];
        if (p == NULL || p->floats != b->floats) continue;
        if (fi_def_motion(cur->arena + b->offset, prev->arena + p->offset, b->floats) != 1) continue;
        b->prevOffset = p->offset;
        cur->moving[cur->movingCount++] = i;
    }
}

static void fi_def_seal(void)
{
    const Mp6FiDeformed *list;
    int n = mp6_fi_deformed_list(&list), i;
    int slot = (s_defLatest == 0) ? 1 : 0;
    FiDefSet *set = &s_def[slot];
    uint32_t total = 0;
    set->count = 0;
    set->used = 0;
    for (i = 0; i < n; ++i) total += list[i].bytes / 4;
    if (n > 0 && (!fi_grow((void **)&set->bufs, &set->bufCap, (uint32_t)n, sizeof(FiDefBuf)) ||
                  !fi_grow((void **)&set->arena, &set->arenaCap, total, sizeof(float)))) {
        s_defPrev = s_defLatest = -1;
        return;
    }
    for (i = 0; i < n; ++i) {
        FiDefBuf *b = &set->bufs[set->count++];
        b->data = (float *)list[i].data;
        b->floats = list[i].bytes / 4;
        b->offset = set->used;
        memcpy(set->arena + set->used, b->data, (size_t)b->floats * sizeof(float));
        set->used += b->floats;
    }
    qsort(set->bufs, set->count, sizeof(FiDefBuf), fi_def_cmp);
    set->movingCount = 0;
    set->movingKnown = 0; /* fi_def_blend compares the pair when a replay needs it */
    if (s_defLatest >= 0 && set->count > 0 &&
        !fi_grow((void **)&set->moving, &set->movingCap, set->count, sizeof(uint32_t))) {
        s_defPrev = s_defLatest = -1;
        return;
    }
    s_defPrev = s_defLatest;
    s_defLatest = slot;
}

/* Blend the live buffers for one replay; returns how many it changed. */
static uint32_t fi_def_blend(double alpha)
{
    FiDefSet *cur;
    const FiDefSet *prev;
    uint32_t i;
    float a = (float)alpha;
    if (s_defLatest < 0 || s_defPrev < 0 || alpha == 0.0) return 0;
    cur = &s_def[s_defLatest];
    prev = &s_def[s_defPrev];
    /* Both snapshots are fixed until the next seal, which waits for any
     * replay of this pair: the first blend decides, the others reuse it. */
    if (!cur->movingKnown) {
        fi_def_find_moving(cur, prev);
        cur->movingKnown = 1;
    }
    for (i = 0; i < cur->movingCount; ++i) {
        const FiDefBuf *b = &cur->bufs[cur->moving[i]];
        const float *n1 = cur->arena + b->offset, *n0 = prev->arena + b->prevOffset;
        float *out = b->data;
        uint32_t k;
        if (s_arrValid) {
            if (fi_arr_verify())
                for (k = 0; k < b->floats; ++k) b->data[k] = fi_def_blend_value(n1[k], n0[k], a);
            /* The replay reads the snapshot, so that is what is blended. A
             * buffer no array of this stream covers is not drawn. */
            out = fi_arr_target(b->data, b->floats);
            if (out == NULL) continue;
        }
        for (k = 0; k < b->floats; ++k) out[k] = fi_def_blend_value(n1[k], n0[k], a);
    }
    return cur->movingCount;
}

/* Verify mode: the snapshot against the game's memory, as blended for this replay. */
static void fi_arr_check(void)
{
    uint32_t i;
    if (!s_arrValid || !fi_arr_verify()) return;
    for (i = 0; i < s_arrCount; ++i) {
        if (memcmp(s_arrArena + s_arr[i].offset, (const void *)s_arr[i].address, s_arr[i].size) == 0) {
            ++s_arrVerifyOk;
        } else if (++s_arrVerifyBad <= 20) {
            fprintf(stderr, "[MP6-FI-ARRAYS] verify mismatch: array %p size %u\n",
                    (void *)s_arr[i].address, s_arr[i].size);
        }
    }
}

/* Put tick N's contents back once the replay's draws have been copied. */
static void fi_def_restore(void)
{
    const FiDefSet *cur;
    uint32_t i;
    if (s_defBlended == 0 || s_defLatest < 0) return;
    cur = &s_def[s_defLatest];
    for (i = 0; i < cur->movingCount; ++i) {
        const FiDefBuf *b = &cur->bufs[cur->moving[i]];
        float *out = b->data;
        if (s_arrValid) {
            if (fi_arr_verify()) memcpy(b->data, cur->arena + b->offset, (size_t)b->floats * sizeof(float));
            out = fi_arr_target(b->data, b->floats);
            if (out == NULL) continue;
        }
        memcpy(out, cur->arena + b->offset, (size_t)b->floats * sizeof(float));
    }
    s_defBlended = 0;
}

/* ---- What the tick's own stream says, read on the game side ----
 * Port code asks the renderer questions while a tick draws ("has this camera
 * written depth?"), which today means decoding everything recorded so far
 * first. The answers are in the recorded bytes themselves. This reads the
 * stream being captured, command by command, and keeps the facts those
 * questions need, so the tick no longer has to wait for the decoder.
 *
 * Depth writes follow the decoder's rule (note_efb_depth_write): a drawable
 * primitive counts while depth compare and depth update are on and the
 * target is the EFB, which it is not between GX_AURORA_BEGIN/END_OFFSCREEN
 * nor inside the port's own cover and material passes (markers 3..4, 8..9). */
typedef struct {
    FiVtxState vs;
    uint32_t pos, aoIdx;
    int stream;      /* the slot being read, -1 before the tick's first read */
    int failed;      /* a command could not be framed: no answers this tick */
    /* BP registers the questions need, merged under the mask register as the
     * decoder merges them (handle_bp). */
    uint32_t bpMask, zmode, cmode0;
    int offscreen, portPass;
    uint64_t depthSerial;
    uint32_t frame;  /* which tick's stream: readings of different ticks do not compare */
} FiScan;
static FiScan s_scan = {.stream = -1, .bpMask = 0x00FFFFFFu,
                        .zmode = 0x17u /* compare, LEQUAL, update */, .cmode0 = 0x18u /* color, alpha */};

static void fi_scan_begin_frame(void)
{
    s_scan.stream = -1;
    s_scan.failed = 0;
    s_scan.pos = s_scan.aoIdx = 0;
    s_scan.offscreen = s_scan.portPass = 0; /* a frame begins on the EFB */
    ++s_scan.frame;
}

/* The vertex layout the stream ends with, as the next stream's seed. */
static void fi_seed_from_scan(FiStream *s)
{
    int fmt, attr;
    memcpy(s->seedDesc, s_scan.vs.desc, sizeof(s->seedDesc));
    for (fmt = 0; fmt < 8; ++fmt) {
        for (attr = 0; attr < FI_ATTR_COUNT; ++attr) {
            s->seedCnt[fmt * FI_ATTR_COUNT + attr] = s_scan.vs.cnt[fmt][attr];
            s->seedType[fmt * FI_ATTR_COUNT + attr] = s_scan.vs.type[fmt][attr];
        }
    }
}

static int fi_scan_drawable(uint8_t prim, uint32_t count)
{
    switch (prim) {
    case 0x80: return count - (count % 4 == 3 ? 0 : count % 4) != 0; /* GX_QUADS */
    case 0x90: return count - count % 3 != 0;                        /* GX_TRIANGLES */
    case 0x98: case 0xA0: return count >= 3;                         /* strip, fan */
    case 0xA8: return count - count % 2 != 0;                        /* GX_LINES */
    case 0xB0: return count >= 2;                                    /* GX_LINESTRIP */
    case 0xB8: return count != 0;                                    /* GX_POINTS */
    default: return 0;
    }
}

/* Read what has been captured since the last call. */
static void fi_scan_advance(void)
{
    const FiStream *s;
    if (!s_active || s_cur < 0 || s_scan.failed) return;
    s = &s_streams[s_cur];
    if (s_scan.stream != s_cur) {
        s_scan.stream = s_cur;
        s_scan.pos = s_scan.aoIdx = 0;
        fi_seed_state(&s_scan.vs, s);
    }
    const uint8_t *bytes = s->data;
    uint32_t size = s->size;
    /* Markers always use full stream offsets. A hidden scene may already
     * have decoded its shadow maps before recording the remaining bytes. */
    const int pending = s_deferFrame && !s_tickDecode;
    const uint32_t base = pending ? s->size : 0;
    if (pending) size = aurora_gx_pending(&bytes);
    while (s_scan.pos < size) {
        FiCmd c;
        uint32_t n;
        const uint8_t *at = bytes + s_scan.pos;
        while (s_scan.aoIdx < s->aoCount && s->ao[s_scan.aoIdx].offset <= base + s_scan.pos) {
            const int kind = s->ao[s_scan.aoIdx++].kind;
            if (kind == 3 || kind == 8) s_scan.portPass = 1;
            else if (kind == 4 || kind == 9) s_scan.portPass = 0;
        }
        if (*at < 8u) { ++s_scan.pos; continue; } /* NOP */
        n = fi_walk_one(bytes, s_scan.pos, size, &s_scan.vs, &c);
        if (n == 0) { s_scan.failed = 1; return; }
        if (c.op == GX_LOAD_BP_REG) {
            const uint32_t value = ((uint32_t)at[2] << 16) | ((uint32_t)at[3] << 8) | at[4];
            if (c.bpReg == 0xFE) {
                s_scan.bpMask = value;
            } else {
                const uint32_t mask = s_scan.bpMask;
                s_scan.bpMask = 0x00FFFFFFu;
                if (c.bpReg == 0x40) s_scan.zmode = (s_scan.zmode & ~mask) | (value & mask);
                else if (c.bpReg == 0x41) s_scan.cmode0 = (s_scan.cmode0 & ~mask) | (value & mask);
            }
        } else if (c.auroraSub == GX2_SET_MATERIAL) {
            /* A material record (GX2MaterialBegin/End): its z and blend mode
             * registers, as its commands would have set them. */
            uint32_t regs[4];
            if (GX2MaterialDepthRegs(rd_be32(at + 3), regs)) {
                s_scan.zmode = (s_scan.zmode & ~regs[1]) | (regs[0] & regs[1]);
                s_scan.cmode0 = (s_scan.cmode0 & ~regs[3]) | (regs[2] & regs[3]);
            }
        } else if (c.auroraSub == GX_AURORA_BEGIN_OFFSCREEN) {
            s_scan.offscreen = 1;
        } else if (c.auroraSub == GX_AURORA_END_OFFSCREEN) {
            s_scan.offscreen = 0;
        } else if ((s_scan.zmode & 0x11u) == 0x11u && !s_scan.offscreen && !s_scan.portPass) {
            if (c.auroraSub == GX_AURORA_DRAW_SIZED || c.auroraSub == GX_AURORA_DRAW_INDEXED ||
                c.auroraSub == GX2_DRAW_RESIDENT || c.auroraSub == GX2_DRAW_RESIDENT_SAMPLES ||
                c.auroraSub == GX2_DRAW_RESIDENT_RANGES ||
                (c.op >= 0x80 && fi_scan_drawable(c.op & 0xF8u, ((uint32_t)at[1] << 8) | at[2])))
                ++s_scan.depthSerial;
        }
        s_scan.pos += n;
    }
    while (s_scan.aoIdx < s->aoCount && s->ao[s_scan.aoIdx].offset <= base + s_scan.pos) {
        const int kind = s->ao[s_scan.aoIdx++].kind;
        if (kind == 3 || kind == 8) s_scan.portPass = 1;
        else if (kind == 4 || kind == 9) s_scan.portPass = 0;
    }
}

/* A count that moves whenever the stream captured so far wrote EFB depth
 * (compare two readings of the same tick, which `frame` names; the value
 * itself means nothing). Returns 0 when no stream is being captured or it
 * could not be read. */
int mp6_fi_scan_depth_serial(uint64_t *serial, uint32_t *frame)
{
    if (!s_active || s_cur < 0 || s_inReplay) return 0;
    fi_scan_advance();
    if (s_scan.failed) return 0;
    *serial = s_scan.depthSerial;
    *frame = s_scan.frame;
    return 1;
}

int mp6_fi_scan_state(Mp6FiScanState *state)
{
    if (!s_active || s_cur < 0 || s_inReplay) return 0;
    fi_scan_advance();
    if (s_scan.failed) return 0;
    state->zCompare = (int)(s_scan.zmode & 1u);
    state->zFunc = (int)((s_scan.zmode >> 1) & 7u);
    state->zUpdate = (int)((s_scan.zmode >> 4) & 1u);
    state->colorUpdate = (int)((s_scan.cmode0 >> 3) & 1u);
    state->alphaUpdate = (int)((s_scan.cmode0 >> 4) & 1u);
    state->offscreen = s_scan.offscreen || s_scan.portPass;
    return 1;
}


/* A tick the game thread shows itself is recorded and decoded at its end as
 * well (the frame thread's own recording, proven pixel-identical). Decoded
 * as it went, each camera's end drained the FIFO to learn whether depth was
 * drawn: a quarter of a phone's game thread on a board at Quick Party 4x, and
 * the hidden ticks' draws decoded in full that the tail skip leaves out.
 * MP6_FT_DEFER=0: decode as it goes. */
static int fi_defer_wanted(void)
{
    static int s_on = -1;
    if (s_on < 0) {
        const char *env = getenv("MP6_FT_DEFER");
        s_on = !(env != NULL && env[0] == '0');
    }
    return s_on;
}

/* Called just after the first camera's real depth query drained GX.
 * Native shadow commands refer to mutable model arrays. Decode them at
 * the original point, before later cameras change those arrays. Keep the
 * prefix in the stream for pose replays, and decode only the suffix at the
 * end of this hidden tick. Never split a previously recorded effect. */
void mp6_ft_defer_hidden_scene(uint64_t serial)
{
    if (s_deferFrame || s_ftTick || !s_active || s_cur < 0 || s_inReplay || s_tickDecode ||
        !fi_defer_wanted() || aurora_gx_pending(NULL)) return;
    FiStream *s = &s_streams[s_cur];
    if (s->aoCount || s_scan.failed) return;
    s->decoded = s->size;
    s_scan.stream = s_cur;
    s_scan.pos = s_scan.aoIdx = 0;
    s_scan.offscreen = s_scan.portPass = 0;
    s_scan.depthSerial = serial;
    aurora_gx_export_vtx_layout(s_scan.vs.desc, (uint8_t *)s_scan.vs.cnt, (uint8_t *)s_scan.vs.type);
    fi_vtx_dirty(&s_scan.vs, -1);
    aurora_gx_export_write_state(&s_scan.bpMask, &s_scan.zmode, &s_scan.cmode0);
    s_deferFrame = 1;
    aurora_gx_hold_drains(1);
}

/* The port's hooks record what they would do instead of doing it. */
int mp6_ft_noting(void)
{
    return s_deferFrame && !s_tickDecode && !s_inReplay;
}

/* Decode the tick's frame from what it recorded: its GX bytes, with each hook
 * run where its marker stands. Before the frame is ended. */
static void fi_decode_recorded(const FiStream *s, uint32_t skipFrom);

/* Whether a decode was asked for (and held back) since the last call: a
 * read made by a call then, which no note_read marks. */
static int fi_held_drain_since_last(void)
{
    static uint64_t s_seen;
    const uint64_t held = aurora_gx_held_drains();
    const int asked = held != s_seen;
    s_seen = held;
    return asked;
}

/* Takes the tick's pending GX bytes into stream s_cur and notes where its
 * tick frame's decode may step over the draws (FiStream.skipFrom). */
static void fi_take_tick_bytes(void)
{
    const int asked = fi_held_drain_since_last();
    FiStream *s = &s_streams[s_cur];
    const uint32_t base = s->size;
    const uint32_t readEnd = aurora_gx_pending_read_end();
    /* Recycle only an empty stream after its previous users have finished.
     * Boot, multi-chunk and partial captures keep the usual copy path. */
    uint32_t taken = 0;
    if (!base && !s->chunkCount && s->chunkCap && !s_inReplay && !s_tickDecode)
        taken = aurora_gx_swap_pending(&s->data, &s->cap);
    if (taken) {
        s->size = taken;
        s->chunkEnd[s->chunkCount++] = taken;
    } else {
        aurora_gx_take_pending(fi_capture_sink, NULL);
    }
    if (s_cur < 0) return;
    s->skipFrom = (!asked && s->size >= base && readEnd <= s->size - base) ? base + readEnd : UINT32_MAX;
}

void mp6_ft_tick_decode(void)
{
    FiStream *s;
    if (!s_deferFrame) return;
    s_deferFrame = 0;
    aurora_gx_hold_drains(0);
    if (s_cur < 0) return; /* capture gave up: the bytes decode at the frame's end, without the hooks */
    {
        /* Where the tick's last read lies among its bytes: a hidden tick
         * (Quick Party's fast-forwarded steps, Smooth mode's tick frames)
         * steps over the draws after it, as drain_frame_end does for a
         * frame decoded at its end. Decoded here in full, every one of the
         * board's 240 steps a second placed ~200 KB of GX for a pass that was
         * then thrown away (a fifth of the phone's game thread). Not after a
         * decode was asked for while the tick only recorded: that read is
         * not marked. MP6_HIDDEN_DECODE_SKIP=0 turns both off. */
        fi_take_tick_bytes();
        if (s_cur < 0) return;
        s = &s_streams[s_cur];
        fi_decode_recorded(s, s->skipFrom);
    }
}

/* The recorded tick's GX bytes, with each hook run where its marker stands. */
/* Decodes [pos, end) of the stream; at skipFrom (once) the bytes before it
 * are decoded and, when aurora says the frame's tail may be stepped over,
 * the draws after it are. */
static void fi_decode_span(const FiStream *s, uint32_t pos, uint32_t end, uint32_t skipFrom, int *tailAsked)
{
    if (!*tailAsked && skipFrom < end) {
        if (skipFrom > pos) aurora_gx_submit_recorded(s->data, pos, skipFrom);
        aurora_gx_drain();
        *tailAsked = 1;
        if (aurora_gx_hidden_tail_skippable()) {
            aurora_gx_set_skip_draws(1);
            *tailAsked = 2; /* stepping over */
        }
        if (skipFrom > pos) pos = skipFrom;
    }
    if (end > pos) aurora_gx_submit_recorded(s->data, pos, end);
}

static void fi_decode_recorded(const FiStream *s, uint32_t skipFrom)
{
    uint32_t pos = s->decoded, i;
    int skip = 0, tailAsked = 0;
    s_tickDecode = 1;
    mp6_scene_post_begin_decode();
    for (i = 0; i < s->aoCount; ++i) {
        const FiAoMarker *marker = &s->ao[i];
        if (marker->offset > pos && !skip) fi_decode_span(s, pos, marker->offset, skipFrom, &tailAsked);
        if (marker->offset > pos) pos = marker->offset;
        switch (marker->kind) {
        case 0: mp6_ao_apply(&marker->view); break;
        case 1: case 2: mp6_ao_capture_decals(marker->camera, marker->kind == 2); break;
        case 3: skip = !mp6_ao_foliage_begin(marker->camera); break;
        case 4: if (!skip) mp6_ao_foliage_end(marker->camera); skip = 0; break;
        case 5: mp6_scene_post_apply(&marker->view, 0); break;
        case 6: mp6_ao_capture_inherited(marker->camera); break;
#ifdef _WIN32
        case 7: mp6_rt_apply_recorded(&marker->view, s->rtScenes[marker->sceneIndex], marker->shadowRequired); break;
        case 8: skip = !mp6_rt_material_begin(marker->camera); break;
        case 9: if (!skip) mp6_rt_material_end(marker->camera); skip = 0; break;
        case 10: mp6_rt_material_from_target(marker->camera); break;
        case 11: mp6_rt_flush(); break;
#endif
        case 12: mp6_ao_camera_reset_recorded(marker->camera); break;
        default: break;
        }
    }
    if (s->size > pos && !skip) fi_decode_span(s, pos, s->size, skipFrom, &tailAsked);
    aurora_gx_drain(); /* while our own bytes are still not captured again */
    aurora_gx_set_skip_draws(0);
    s_tickDecode = 0;
    if (fi_diag()) { /* how much of the tick frames' decode was stepped over */
        static uint64_t s_frames, s_marked, s_skipped, s_bytes, s_skippedBytes;
        ++s_frames;
        s_bytes += s->size;
        if (skipFrom < s->size) ++s_marked;
        if (tailAsked == 2) {
            ++s_skipped;
            s_skippedBytes += s->size - skipFrom;
        }
        if (s_frames % 600 == 0)
            fprintf(stderr, "[MP6-FT] tick frame decodes=%llu with a skip point %llu, tail stepped over %llu (%.0f%% of bytes)\n",
                    (unsigned long long)s_frames, (unsigned long long)s_marked, (unsigned long long)s_skipped,
                    s_bytes ? 100.0 * (double)s_skippedBytes / (double)s_bytes : 0.0);
    }
}


static void fi_note_frame_begin(int threaded);

void mp6_fi_note_frame_begin(void)
{
    fi_note_frame_begin(0);
}

/* threaded: the tick goes to the frame thread, which is parked right now.
 * Only the game's own half of the begin hooks runs here; the frame thread
 * runs the other for each frame it decodes. */
extern void mp6_effect_governor_tick(void); /* src/gx/scene_post.cpp */
static void fi_note_frame_begin(int threaded)
{
    int enabled;
    s_ftTick = threaded;
    mp6_effect_governor_tick(); /* once a tick, on the game thread */
#ifdef MP6_FRAME_THREAD
    if (threaded) {
        mp6_ao_begin_tick();
        mp6_scene_post_begin_tick();
    } else
#endif
    {
        mp6_ao_begin_frame(); /* even when Unlocked FPS itself is disabled */
        mp6_scene_post_begin_frame();
    }
    mp6_fi_deformed_reset(); /* this tick's Hu3DExec reports its own buffers */
    s_replayAllowed = mp6_unlocked_fps_enabled() && mp6_tick_interpolation_possible();
    /* A deferred tick is recorded like any other, replays wanted or not. */
    s_deferFrame = threaded || (fi_defer_wanted() && mp6_ft_defer_supported(0));
    enabled = s_replayAllowed || s_deferFrame;
    fi_set_active(enabled);
    if (!enabled) {
        s_defLatest = s_defPrev = -1; /* never blend across an inactive gap */
        return;
    }
    /* Arm capture for the new tick into the stream slot NOT holding N
     * (which the idle window may still be replaying from -- N-1's slot is
     * the one being retired, exactly the decided N-1/N retention bound). */
    for (s_cur = 0; s_cur == s_latest || s_cur == s_prev; ++s_cur) {}
    fi_stream_reset(&s_streams[s_cur]);
    /* The layout the stream starts from: where the last one ended. The
     * decoder knows unless that one has not been decoded yet (frame thread),
     * and then the scanner read it. */
    if (threaded && s_ftSeedValid)
        fi_seed_from_scan(&s_streams[s_cur]);
    else
        aurora_gx_export_vtx_layout(s_streams[s_cur].seedDesc, s_streams[s_cur].seedCnt,
                                    s_streams[s_cur].seedType);
#ifdef MP6_FRAME_THREAD
    s_streams[s_cur].materialTarget = (uint8_t)mp6_rt_material_target_recorded();
#endif
    fi_scan_begin_frame();
    if (s_deferFrame) aurora_gx_hold_drains(1);
}

/* The two captured byte streams and their initial layouts are immutable until
 * the next tick starts. On a missed render window, keep them for the next pair
 * without decoding a frame that never had a consumer. */
static void fi_prepare_window(void)
{
    FiStream *cur = &s_streams[s_latest];
    FiStream *prev = s_prev >= 0 ? &s_streams[s_prev] : NULL;
    if (cur->walked) return;
    if (prev && !prev->walked) {
        fi_walk_stream(prev);
    }
    fi_walk_stream(cur);
    fi_arr_snapshot(cur);
    fi_pair_stream(cur, prev);
    fi_tex_pair(cur, prev);
}

static int s_wipePhase = -1;

/* WipeExecAlways has drawn the overlay. At this handoff the frame thread is
 * parked, so no one can present a held image while we drop the old pair.
 * Keep the tick being sealed (and its FIFO seed) for the first new frame. */
static void fi_wipe_boundary(void)
{
    enum { VISIBLE, WIPING, COVERED };
    const int phase = WipeCheck() ? WIPING : (WipeCheckIn() ? COVERED : VISIBLE);
    const int previous = s_wipePhase;
    s_wipePhase = phase;
    if (previous < 0 || phase == previous) return;

    fi_ft_timeline_reset();
    fi_pair_cache_invalidate();
    s_latest = s_prev = -1;
    s_defLatest = s_defPrev = -1;
    s_replaysThisWindow = 0;
    s_heldWindow = s_heldShown = 0;
    s_presentOrder.endpointSettled = 0;
#ifdef MP6_AURORA_RETAINED_REPLAY
    aurora_gx_replay_invalidate();
#endif
    aurora_upscaler_reset();
}

void mp6_fi_note_frame_end(void)
{
    FiStream *s;
    if (fi_diag() >= 2) {
        /* One QPC stamp per REAL tick present, feature on or off (the bridge
         * calls this after every aurora_end_frame) -- external capture tools
         * assign their grabs to exact tick windows with it. */
        static long s_presentStamp;
        fprintf(stderr, "[MP6-FI] present n=%ld mono_ns=%lld\n",
                ++s_presentStamp, (long long)mp6_host_monotonic_ns());
    }

    /* GATE-A instrument, every REAL tick regardless of mode/enable: a digest of
     * live model tick+anim-clock+transform state. Comparing the stream with the
     * feature ON vs OFF proves the idle-window re-runs advanced no game state.
     * Cached-getenv no-op when MP6_FI_ANIMLOG is unset. */

#ifdef __ANDROID__
    /* The game thread's work for this tick: game logic, the real frame's
     * submit, and the replays of the window before it -- never the waits. */
    if (s_tickGameStartNs > 0 && s_tickGameEndNs > s_tickGameStartNs) {
        int64_t now = (int64_t)mp6_host_monotonic_ns();
        int64_t work = (s_tickGameEndNs - s_tickGameStartNs) + (now - s_tickGameEndNs) + s_windowReplayWorkNs;
        mp6_adpf_report_tick(work, s_lastPeriodNs > 0 ? s_lastPeriodNs : 16666667);
    }
    mp6_android_frame_rate_tick(mp6_unlocked_fps_enabled() && mp6_tick_interpolation_possible());
#endif
    s_windowReplayWorkNs = 0;

    fi_wipe_boundary();
    if (!s_active || s_cur < 0) return;
    s = &s_streams[s_cur];
    s->sealed = 1;
    s->tick = ++s_sealCounter;
    /* Only a completed, on-time Immediate pair can fund the following window.
     * A late endpoint leaves less time on that window's unchanged clock. */
    s_presentOrder.extraEndpointEligible = s_presentOrder.endpointSettled;
    s_presentOrder.endpointSettled = 0;
    s_presentOrder.extraEndpointReserved = 0;
    s_presentOrder.roomForReplay = 0;
    s_presentOrder.finishEndpoint = 0;
    s_presentOrder.nativeInWindow = s_presentOrder.nativePending;
    if (s_presentOrder.nativeInWindow) s_presentOrder.lastQueued = (long long)s->tick * 1000;
    s_presentOrder.nativePending = 0;
    s_prev = s_latest;
    s_latest = s_cur;
    /* Preserve eager diagnostics and the regular path on replay-rich scenes. */
    if (fi_diag() || s_replaysThisWindow) fi_prepare_window();
    mp6_fi_model_snapshot();
    fi_def_seal();
    s_defBlendedThisWindow = 0;
    s_cur = -1;
    s_ftSealPrevNs = s_lastSealNs;
    s_lastSealNs = (int64_t)mp6_host_monotonic_ns();
#ifdef MP6_FRAME_THREAD
    {
        long long periodNs = 0;
        double hz = 0.0;
        int64_t expected, error;
        mp6_tick_config_get(&hz, &periodNs);
        if (periodNs <= 0) periodNs = 16666667;
        expected = s_ftClockNs + (int64_t)periodNs;
        error = s_lastSealNs - expected;
        if (s_ftClockNs == 0 || s_ftClockPeriodNs != (int64_t)periodNs || error > periodNs / 2 || error < -periodNs / 2)
            s_ftClockNs = s_lastSealNs; /* first tick, another tick rate, or a late tick */
        else
            s_ftClockNs = expected + error / 16;
        s_ftClockPeriodNs = (int64_t)periodNs;
    }
#endif
    /* The real present anchors the spacing grid -- unless it was hidden, in
     * which case the last replay still is the latest thing on screen. */
    if (!s_smoothPending || s_lastPresentNs == 0) s_lastPresentNs = s_lastSealNs;
    s_smoothWindow = s_smoothPending;
    s_smoothPending = 0;
    s_gridNext = s_smoothWindow ? 0 : 1;
    s_gridFresh = 1;
    s_heldWindow = s_smoothWindow && s_holdPending;
    s_holdPending = s_heldShown = 0;
    s_heldAtNs = 0;
#ifdef MP6_AURORA_RETAINED_REPLAY
    s_recordedThisWindow = 0;
#endif
    s_replaysThisWindow = 0;
}


/* =======================================================================
 * Replay.
 * ======================================================================= */

static uint8_t *s_replayBuf;
static uint32_t s_replayCap;

#ifdef _WIN32
typedef struct {
    uint32_t position;
    uint32_t normal;
    uint32_t sourceNormal;
} FiRtMatrixOffsets;

/* Full builds set the map for the filtered layout. Memo and plan hits reuse
 * that layout and update the payloads in place, so these offsets stay valid. */
static FiRtMatrixOffsets *s_replayRtMatrices;
static uint32_t s_replayRtMatrixCap, s_replayRtMatrixCount;

static void fi_rt_copy_material_matrices(const FiStream *stream)
{
    if (!stream->rtMaterialAliases) return;
    for (uint32_t i = 0; i < s_replayRtMatrixCount; ++i) {
        const uint32_t source = stream->posKey[i].materialSource;
        if (!source || source > i) continue;
        const FiRtMatrixOffsets *visible = &s_replayRtMatrices[source - 1];
        const FiRtMatrixOffsets *material = &s_replayRtMatrices[i];
        if (material->position && visible->position)
            memcpy(s_replayBuf + material->position, s_replayBuf + visible->position, 48);
        if (material->normal && visible->normal)
            memcpy(s_replayBuf + material->normal, s_replayBuf + visible->normal, 36);
    }
}
#endif

static int fi_replay_memo_hit(const FiStream *cur, const FiStream *prev, int interp)
{
    uint32_t camera;
    if (cur == NULL || !cur->walkOk || cur->size == 0 ||
        (interp && (prev == NULL || !prev->walkOk)) ||
        !s_replayMemo.valid || fi_diag() != 0 || s_replayBuf == NULL ||
        s_replayMemo.cur != cur || s_replayMemo.prev != prev ||
        s_replayMemo.curTick != cur->tick ||
        s_replayMemo.prevTick != (prev != NULL ? prev->tick : 0) ||
        s_replayMemo.curSize != cur->size ||
        s_replayMemo.curCommandCount != cur->commandCount ||
        s_replayMemo.curPosCount != cur->posCount ||
        s_replayMemo.prevPosCount != (prev != NULL ? prev->posCount : 0) ||
        s_replayMemo.curSealed != cur->sealed ||
        s_replayMemo.prevSealed != (prev != NULL ? prev->sealed : 0) ||
        s_replayMemo.interp != interp ||
        s_replayMemo.length > s_replayCap ||
        (s_replayBufOwner != FI_REPLAY_BUF_PLAN &&
         s_replayBufOwner != FI_REPLAY_BUF_MEMO)) {
        return 0;
    }
    /* The memo is admitted only after every consulted paired matrix was
     * camera-stable. Recheck the bounded camera census so a cut/state change
     * cannot reuse a stale diagnostic gate; this is O(number of cameras), not
     * a source-byte equality scan. */
    for (camera = 0; camera < 32; ++camera) {
        if ((s_replayMemo.cameraMask & (1u << camera)) != 0 &&
            !mp6_fi_model_camera_stable((int)camera)) {
            return 0;
        }
    }
    s_replayAoCount = s_replayMemo.aoCount;
    memcpy(s_replayAo, s_replayMemo.ao,
           (size_t)s_replayAoCount * sizeof(s_replayAo[0]));
#ifdef MP6_FI_REPLAY_TEST
    s_replayMemoHits++;
#endif
    return 1;
}

static void fi_replay_memo_commit(const FiStream *cur, const FiStream *prev,
                                  int interp, uint32_t length,
                                  uint32_t cameraMask)
{
    s_replayMemo.cur = cur;
    s_replayMemo.prev = prev;
    s_replayMemo.curTick = cur->tick;
    s_replayMemo.prevTick = prev != NULL ? prev->tick : 0;
    s_replayMemo.curSize = cur->size;
    s_replayMemo.curCommandCount = cur->commandCount;
    s_replayMemo.curPosCount = cur->posCount;
    s_replayMemo.prevPosCount = prev != NULL ? prev->posCount : 0;
    s_replayMemo.curSealed = cur->sealed;
    s_replayMemo.prevSealed = prev != NULL ? prev->sealed : 0;
    s_replayMemo.interp = interp;
    s_replayMemo.length = length;
    s_replayMemo.aoCount = s_replayAoCount;
    s_replayMemo.cameraMask = cameraMask;
    memcpy(s_replayMemo.ao, s_replayAo,
           (size_t)s_replayAoCount * sizeof(s_replayAo[0]));
    s_replayMemo.valid = 1;
    s_replayBufOwner = FI_REPLAY_BUF_MEMO;
}

static void fi_flush_replay_copy(const uint8_t *source, uint32_t from, uint32_t to, uint32_t *bytes)
{
    if (*bytes) {
        memcpy(s_replayBuf + to, source + from, *bytes);
        *bytes = 0;
    }
}


/* Unpaired matrices inside a 3D camera follow the camera:
 * O = (C_N * C_(N-1)^-1)^alpha * B, exact for static world geometry and no
 * worse than a snap for moving geometry. m650 draws its rocks and coplanar
 * ground shadows per cell without identity, and they lagged or sank under the
 * floor on replays. Screen-space matrices stay verbatim.
 * MP6_FI_UNPAIRED_CAMERA=0 turns this off. */
static int fi_unpaired_camera_enabled(void)
{
    static int s_val = -1;
    if (s_val < 0) {
        const char *env = getenv("MP6_FI_UNPAIRED_CAMERA");
        s_val = (env != NULL && *env == '0') ? 0 : 1;
    }
    return s_val;
}

/* At Circuit's stage draw the work camera already holds the endpoint that
 * the frame seal copies. The unpaired replay rotates about view origin by
 * at most |R - I| and translates by at most |T| for |alpha| <= 1. */
extern int mp6_fi_model_cull_camera_views(int camera, float current[3][4], float previous[3][4]);

static struct {
    long tick;
    float offset;
    float turn;
    int sampled;
} s_cullCamera[16];

float mp6_fi_cull_camera_padding(int camera, float viewRadius)
{
    if ((unsigned)camera >= 16 || !isfinite(viewRadius)) return INFINITY;
    if (fi_no_interp() || !fi_unpaired_camera_enabled()) return 0.0f;
    if (!s_cullCamera[camera].sampled || s_cullCamera[camera].tick != mp6_tick_count) {
        s_cullCamera[camera].sampled = 1;
        s_cullCamera[camera].tick = mp6_tick_count;
        s_cullCamera[camera].offset = INFINITY;
        float cf[3][4], pf[3][4];
        if (mp6_fi_model_cull_camera_views(camera, cf, pf)) {
            FiMtx C, P, inverse, delta;
            FiTrs d;
            for (int row = 0; row < 3; ++row)
                for (int col = 0; col < 4; ++col) {
                    C.m[row][col] = cf[row][col];
                    P.m[row][col] = pf[row][col];
                }
            fi_mtx_rigid_inverse(&P, &inverse);
            fi_mtx_mul(&C, &inverse, &delta);
            if (fi_decompose(&delta, &d) && !d.mirror) {
                s_cullCamera[camera].offset = (float)sqrt(d.t[0] * d.t[0] + d.t[1] * d.t[1] + d.t[2] * d.t[2]) + 0.001f;
                s_cullCamera[camera].turn = (float)(2.0 * sqrt(d.q[1] * d.q[1] + d.q[2] * d.q[2] + d.q[3] * d.q[3])) + 0.00001f;
            }
        }
    }
    return s_cullCamera[camera].offset + s_cullCamera[camera].turn * viewRadius;
}

static long s_camMotionTick = -1;
static double s_camMotionAlpha;
enum { FI_CAMERA_UNKNOWN, FI_CAMERA_UNAVAILABLE, FI_CAMERA_STATIONARY, FI_CAMERA_MOVING };
static uint8_t s_camMotionState[16];
static FiMtx s_camMotion[16];

static const FiMtx *fi_camera_motion(int camera, long tick, double alpha, int require_motion)
{
    if (camera < 0 || camera >= 16) return NULL;
    if (tick != s_camMotionTick || alpha != s_camMotionAlpha) {
        memset(s_camMotionState, 0, sizeof(s_camMotionState));
        s_camMotionTick = tick;
        s_camMotionAlpha = alpha;
    }
    if (s_camMotionState[camera] == FI_CAMERA_UNKNOWN) {
        float cf[3][4], pf[3][4];
        FiMtx C, P, Pinv, D;
        FiTrs d;
        int r, c;
        s_camMotionState[camera] = FI_CAMERA_UNAVAILABLE;
        if (mp6_fi_model_camera_views(camera, cf, pf)) {
            for (r = 0; r < 3; ++r)
                for (c = 0; c < 4; ++c) {
                    C.m[r][c] = cf[r][c];
                    P.m[r][c] = pf[r][c];
                }
            fi_mtx_rigid_inverse(&P, &Pinv);
            fi_mtx_mul(&C, &Pinv, &D);
            if (fi_decompose(&D, &d) && !d.mirror) { /* a camera step is rigid */
                fi_rigid_pow(&d, alpha, &s_camMotion[camera]);
                s_camMotionState[camera] = memcmp(cf, pf, sizeof(cf)) != 0 ? FI_CAMERA_MOVING : FI_CAMERA_STATIONARY;
            }
        }
    }
    const int state = s_camMotionState[camera];
    return state == FI_CAMERA_MOVING || (state == FI_CAMERA_STATIONARY && !require_motion) ?
        &s_camMotion[camera] : NULL;
}

/* Keep authored sharp facing changes at their tick basis. An interpolation
 * inside a known moving character interval can still advance its position. */
static int fi_character_turn_translation(const FiPosKey *key, const FiPreparedPair *pair, double alpha)
{
    if (!(alpha > -1.0 && alpha < 0.0) ||
        !(pair->distanceSq > 0.0 && pair->distanceSq < FI_TRANS_SNAP_U * FI_TRANS_SNAP_U) ||
        !(pair->qdot <= FI_ROT_SNAP_QDOT) || !key->valid)
        return 0;
    const unsigned group = fi_key_object_group(key);
    return group != 0 && mp6_fi_model_skinned_turn(key->model, key->generation, group - 0x4000u);
}

/* Shared by the full stream builder and its cached action list. Keep the
 * camera, motion, residual and normal-slot rules identical on both paths. */

static int fi_replay_process_pos(const FiStream *cur, const FiStream *prev,
                                 int interp, double alpha, int pairCache,
                                 const FiCmd *cmd, uint32_t outOffset,
                                 uint32_t streamPosIdx, FiMtx lastPos[10],
                                 uint8_t lastPosState[10],
                                 uint32_t *memoCameraMaskOut,
                                 int *memoEligibleOut,
                                 uint32_t *copyFromOut,
                                 uint32_t *copyToOut,
                                 uint32_t *copyBytesOut)
{
    FiCmd c = *cmd;
    uint32_t out = outOffset;
    uint32_t copyFrom = copyFromOut ? *copyFromOut : 0;
    uint32_t copyTo = copyToOut ? *copyToOut : 0;
    uint32_t copyBytes = copyBytesOut ? *copyBytesOut : 0;
    uint32_t memoCameraMask = memoCameraMaskOut ? *memoCameraMaskOut : 0;
    int memoEligible = memoEligibleOut ? *memoEligibleOut : 1;
    int rewrittenResult = 0;

    if (fi_is_pos_load(&c)) {
        uint32_t slot = c.xfAddr / 4 / 3; /* addr = id*4, id = slot*3 (GX_PNMTX0..9) */
        uint8_t *payload = s_replayBuf + out + 5;
        rewrittenResult = 0;
        /* Hoisted so the decline census can NAME which of the two
         * pre-conditions failed instead of one of them vanishing into a
         * silent fall-through, and so camera_stable is still evaluated
         * exactly once, only for a paired matrix. */
        int paired = interp && streamPosIdx < cur->posCount &&
                     cur->prevPos[streamPosIdx] >= 0;
        int camStable = paired &&
            mp6_fi_model_camera_stable(cur->posKey[streamPosIdx].camera);
        if (paired) {
            int camera = (int)cur->posKey[streamPosIdx].camera;
            if (!camStable || camera < 0 || camera >= 32) {
                memoEligible = 0;
            } else {
                memoCameraMask |= 1u << (unsigned)camera;
            }
        }
        if (camStable) {
            uint32_t prevIdx = (uint32_t)cur->prevPos[streamPosIdx];
            const uint8_t *pa = prev->data + prev->posOff[prevIdx];
            const uint8_t *pb = cur->data + c.offset + 5;
            FiPreparedPair fallback;
            FiPreparedPair *pair = pairCache && streamPosIdx < s_pairCacheCount ?
                                   &s_pairCache[streamPosIdx] : &fallback;
            uint8_t state = pair == &fallback ? FI_PAIR_EMPTY : s_pairState[streamPosIdx];
            if (state == FI_PAIR_EMPTY) {
                state = fi_prepare_pair(pa, pb, pair);
                if (pair != &fallback) s_pairState[streamPosIdx] = state;
            }
            if (state != FI_PAIR_EQUAL) memoEligible = 0;
            if (state != FI_PAIR_EQUAL) {
                FiMtx O;
                FiTrs to;
                const FiTrs *ta = &pair->a, *tb = &pair->b;
                const FiMtx *B = &pair->current, *RB = &pair->rebuilt;
                if (state == FI_PAIR_INVALID) {
                } else {
                    double distanceSq = pair->distanceSq;
                    double qdot = pair->qdot;
                    /* Scale is the third TRS channel and the only one
                     * that had no gate. Measured for every pair
                     * (attributed, so a log names the model), and gated
                     * by a CHANNEL HOLD rather than a snap. */
                    double sratio = pair->scaleRatio;
                    int holdScale = !fi_no_scale_hold() &&
                                    sratio >= fi_scale_snap_ratio();
                    /* Fast translation or rotation snaps to N (see the gates above). */
                    if (fi_character_turn_translation(&cur->posKey[streamPosIdx], pair, alpha)) {
                        fi_flush_replay_copy(cur->data, copyFrom, copyTo, &copyBytes);
                        for (unsigned row = 0; row < 3; ++row) {
                            const double position = tb->t[row] + alpha * (tb->t[row] - ta->t[row]);
                            wr_bef32(payload + (4 * row + 3) * 4, (float)position);
                        }
                        if (slot < 10) lastPosState[slot] = 0; /* unchanged basis and normal matrix */
                        rewrittenResult = 1;
                    } else if (distanceSq < FI_TRANS_SNAP_U * FI_TRANS_SNAP_U &&
                               qdot > FI_ROT_SNAP_QDOT) {
                        int rr, cc;
                        /* Residual carry: interpolate only the TRS-representable part and add the
                                                 * shear back unchanged, O = compose(advance(A, B, alpha)) + (B - RB),
                                                 * so O == B at alpha = 0. Without it, mode select's bridge4 sheared on
                                                 * every replay. The translation column needs no correction. */
                        fi_advance(ta, tb, alpha, holdScale, &to);
                        fi_compose(&to, &O);
                        if (!fi_no_residual()) {
                            for (rr = 0; rr < 3; ++rr) {
                                for (cc = 0; cc < 3; ++cc) {
                                    O.m[rr][cc] += B->m[rr][cc] - RB->m[rr][cc];
                                }
                            }
                        }
                        fi_flush_replay_copy(cur->data, copyFrom, copyTo, &copyBytes);
                        fi_write_mtx(payload, &O);
                        if (slot < 10) {
                            lastPos[slot] = O;
                            lastPosState[slot] = 1;
                        }
                        rewrittenResult = 1;
                    } else {
                    }
                }
            }
        } else if (interp && !paired && alpha != 0.0 && fi_unpaired_camera_enabled() &&
                   streamPosIdx < cur->keyCount) {
            const FiMtx *D = fi_camera_motion((int)cur->posKey[streamPosIdx].camera, cur->tick, alpha, 0);
            FiMtx B, O;
            fi_read_mtx(cur->data + c.offset + 5, &B);
            if (D != NULL && B.m[2][3] < -1.0) {
                fi_mtx_mul(D, &B, &O);
                memoEligible = 0;
                fi_flush_replay_copy(cur->data, copyFrom, copyTo, &copyBytes);
                fi_write_mtx(payload, &O);
                if (slot < 10) {
                    lastPos[slot] = O;
                    lastPosState[slot] = 1;
                }
                rewrittenResult = 1;
            }
        }
        /* Memoization depends on the output, including the unpaired-camera
         * path. Never consult a diagnostic counter to decide reuse. */
        if (rewrittenResult) memoEligible = 0;
        if (!rewrittenResult && slot < 10) {
            lastPosState[slot] = 0; /* verbatim pos -> leave its nrm verbatim too */
        }
    }
    if (memoCameraMaskOut) *memoCameraMaskOut = memoCameraMask;
    if (memoEligibleOut) *memoEligibleOut = memoEligible;
    if (copyFromOut) *copyFromOut = copyFrom;
    if (copyToOut) *copyToOut = copyTo;
    if (copyBytesOut) *copyBytesOut = copyBytes;
    return rewrittenResult;
}

static int fi_replay_plan_record_action(const FiCmd *cmd, uint32_t outOffset,
                                        uint32_t streamPosIdx, uint8_t kind,
                                        uint32_t actionLimit)
{
    FiReplayPlanAction *a;
    if (s_replayPlan.actionCount >= fi_replay_plan_action_limit()) return 0;
    if (cmd == NULL || actionLimit == 0 ||
        s_replayPlan.actionCount >= actionLimit)
        return 0;
    if (!fi_grow((void **)&s_replayPlan.actions, &s_replayPlan.actionCap,
                 s_replayPlan.actionCount + 1, sizeof(*s_replayPlan.actions)))
        return 0;
    a = &s_replayPlan.actions[s_replayPlan.actionCount++];
    a->kind = kind;
    a->cmd = *cmd;
    a->outOffset = outOffset;
    a->streamPosIdx = streamPosIdx;
    return 1;
}

static void fi_replay_plan_begin_build(void)
{
    fi_replay_plan_invalidate();
}

static int fi_replay_plan_match(const FiStream *cur, const FiStream *prev,
                                int interp)
{
    if (!s_replayPlan.valid || fi_diag() != 0 || cur == NULL ||
#ifdef _WIN32
        (s_replayPlan.largeFifo && s_presentOrder.windowMode != FI_SMOOTH_FIFO) ||
#endif
        !cur->walkOk || !cur->sealed || cur->size == 0 ||
        (interp && (prev == NULL || !prev->walkOk || !prev->sealed)) ||
        s_replayBuf == NULL || s_replayPlan.templateData == NULL ||
        (s_replayPlan.actionCount != 0 && s_replayPlan.actions == NULL) ||
        s_replayPlan.aoCount > FI_AO_MAX ||
        s_replayPlan.actionCount > fi_replay_plan_action_limit() ||
        s_replayPlan.actionCount > cur->commandCount ||
        s_replayPlan.length > s_replayCap ||
        s_replayPlan.length > s_replayPlan.templateCap ||
        s_replayPlan.cur != cur || s_replayPlan.prev != prev ||
        s_replayPlan.curData != cur->data ||
        s_replayPlan.prevData != (prev != NULL ? prev->data : NULL) ||
        s_replayPlan.curPosOff != cur->posOff ||
        s_replayPlan.prevPosOff != (prev != NULL ? prev->posOff : NULL) ||
        s_replayPlan.curPosKey != cur->posKey ||
        s_replayPlan.prevPosKey != (prev != NULL ? prev->posKey : NULL) ||
        s_replayPlan.curPrevPos != cur->prevPos ||
        s_replayPlan.curCommands != cur->commands ||
        s_replayPlan.curTick != cur->tick ||
        s_replayPlan.prevTick != (prev != NULL ? prev->tick : 0) ||
        s_replayPlan.curSize != cur->size ||
        s_replayPlan.curCommandCount != cur->commandCount ||
        s_replayPlan.curPosCount != cur->posCount ||
        s_replayPlan.curKeyCount != cur->keyCount ||
        s_replayPlan.prevPosCount != (prev != NULL ? prev->posCount : 0) ||
        s_replayPlan.prevKeyCount != (prev != NULL ? prev->keyCount : 0) ||
        s_replayPlan.curSealed != cur->sealed ||
        s_replayPlan.prevSealed != (prev != NULL ? prev->sealed : 0) ||
        s_replayPlan.interp != interp || s_replayPlan.pairEpoch != s_pairEpoch ||
        s_replayPlan.noResidual != fi_no_residual() ||
        s_replayPlan.noScaleHold != fi_no_scale_hold() ||
        s_replayPlan.scaleSnapRatio != fi_scale_snap_ratio())
        return 0;
    return 1;
}

/* Validate the two payload spans before a plan replay mutates the shared
 * output.  The command header is retained in the action, while the payload is
 * restored from the current stream on every replay.  Keeping this check in one
 * place protects the in-place path and its template-copy fallback equally. */
static int fi_replay_plan_action_span(const FiReplayPlanAction *action,
                                      const FiStream *cur, uint32_t length,
                                      uint32_t *bytesOut)
{
    uint32_t bytes;
    if (action == NULL || cur == NULL) return 0;
    if (action->kind == FI_PLAN_POS) {
        if (!fi_is_pos_load(&action->cmd) ||
            action->streamPosIdx >= cur->posCount)
            return 0;
        bytes = 48;
    } else if (action->kind == FI_PLAN_NRM) {
        if (!fi_is_nrm_load(&action->cmd) ||
            action->streamPosIdx != UINT32_MAX)
            return 0;
        bytes = 36;
    } else return 0;
    if (action->cmd.offset > cur->size ||
        action->cmd.size < 5u + bytes ||
        5u + bytes > cur->size - action->cmd.offset ||
        action->outOffset > length ||
        5u + bytes > length - action->outOffset)
        return 0;
    if (bytesOut != NULL) *bytesOut = bytes;
    return 1;
}


static uint32_t fi_replay_plan_replay(const FiStream *cur, const FiStream *prev,
                                      int interp, double alpha)
{
    FiMtx lastPos[10];
    uint8_t lastPosState[10];
    uint32_t i;
    uint32_t bytes;
    int pairCache;
    if (!fi_replay_plan_match(cur, prev, interp)) {
#ifdef MP6_FI_REPLAY_TEST
        ++s_replayPlanMisses;
#endif
        return 0;
    }
    /* Validate every action before touching s_replayBuf.  A malformed action
     * must fall through to the full builder with both the memo and resident
     * layout untouched. */
    for (i = 0; i < s_replayPlan.actionCount; ++i) {
        if (!fi_replay_plan_action_span(&s_replayPlan.actions[i], cur,
                                        s_replayPlan.length, NULL)) {
#ifdef MP6_FI_REPLAY_TEST
            ++s_replayPlanMisses;
#endif
            return 0;
        }
    }
    pairCache = interp && fi_pair_cache_begin(cur, prev);
    if (interp && !pairCache) {
#ifdef MP6_FI_REPLAY_TEST
        ++s_replayPlanMisses;
#endif
        return 0;
    }
    /* Any matrix restore below mutates the output bytes. Retire the memo
     * before doing so; a later memo hit must never return a buffer whose owner
     * has changed underneath it. If the previous producer was not this plan,
     * restore the filtered command layout once from the retained safety-net
     * template. This is the ownership-transition fallback; normal consecutive
     * plan replays keep that layout resident and only touch actions. */
    fi_replay_memo_invalidate();
    if (s_replayBufOwner != FI_REPLAY_BUF_PLAN) {
        memcpy(s_replayBuf, s_replayPlan.templateData, s_replayPlan.length);
#ifdef MP6_FI_REPLAY_TEST
        ++s_replayPlanTemplateCopies;
#endif
    }
    s_replayBufOwner = FI_REPLAY_BUF_PLAN;
    s_replayAoCount = s_replayPlan.aoCount;
    memcpy(s_replayAo, s_replayPlan.ao,
           (size_t)s_replayAoCount * sizeof(s_replayAo[0]));
    memset(lastPosState, 0, sizeof(lastPosState));
    for (i = 0; i < s_replayPlan.actionCount; ++i) {
        const FiReplayPlanAction *a = &s_replayPlan.actions[i];
        bytes = a->kind == FI_PLAN_POS ? 48u : 36u;
        /* The resident layout contains the prior replay's matrix bytes.  Put
         * back the exact current-frame payload first, then let the shared POS
         * or NRM rule overwrite it only when that action is rewritten. */
        memcpy(s_replayBuf + a->outOffset + 5,
               cur->data + a->cmd.offset + 5, bytes);
        if (a->kind == FI_PLAN_POS) {
            (void)fi_replay_process_pos(cur, prev, interp, alpha, pairCache,
                                        &a->cmd, a->outOffset, a->streamPosIdx,
                                        lastPos, lastPosState, NULL, NULL,
                                        NULL, NULL, NULL);
        } else {
            uint32_t slot = (a->cmd.xfAddr - 0x400u) / 3 / 3;
            if (slot < 10 && lastPosState[slot])
                (void)fi_write_nrm_from_pos(s_replayBuf + a->outOffset + 5,
                                             &lastPos[slot]);
        }
    }
#ifdef MP6_FI_REPLAY_TEST
    ++s_replayPlanHits;
#endif
    return s_replayPlan.length;
}

static void fi_replay_plan_commit(const FiStream *cur, const FiStream *prev,
                                  int interp, uint32_t length)
{
    uint32_t i;
    if (length > fi_replay_plan_byte_limit() ||
        s_replayPlan.actionCount > fi_replay_plan_action_limit()) {
        fi_replay_plan_invalidate();
        return;
    }
    if (cur == NULL || !cur->walkOk || !cur->sealed || cur->size == 0 ||
        (interp && (prev == NULL || !prev->walkOk || !prev->sealed)) ||
        fi_diag() != 0 || s_replayPlan.actionCount > cur->commandCount)
        return;
    if (!fi_grow((void **)&s_replayPlan.templateData,
                 &s_replayPlan.templateCap, length, 1)) {
        fi_replay_plan_invalidate();
        return;
    }
    /* Keep one bounded recovery image for a future ownership transition. This
     * per-new-plan/window copy is intentional capacity for reset/fallback
     * correctness, not part of the steady-state replay win. */
    memcpy(s_replayPlan.templateData, s_replayBuf, length);
    for (i = 0; i < s_replayPlan.actionCount; ++i) {
        const FiReplayPlanAction *a = &s_replayPlan.actions[i];
        uint32_t bytes;
        /* Commit is also a public state boundary for the plan cache: the
         * action list was recorded by the full builder, but a later source
         * or test mutation must not make templateData read past either
         * stream or output layout. Replay preflight repeats this check before
         * every in-place hit; keep the commit-side guard independent so a
         * malformed plan can never become resident. */
        if (!fi_replay_plan_action_span(a, cur, length, &bytes)) {
            fi_replay_plan_invalidate();
            return;
        }
        memcpy(s_replayPlan.templateData + a->outOffset + 5,
               cur->data + a->cmd.offset + 5, bytes);
    }
    s_replayPlan.cur = cur;
    s_replayPlan.prev = prev;
    s_replayPlan.curData = cur->data;
    s_replayPlan.prevData = prev != NULL ? prev->data : NULL;
    s_replayPlan.curPosOff = cur->posOff;
    s_replayPlan.prevPosOff = prev != NULL ? prev->posOff : NULL;
    s_replayPlan.curPosKey = cur->posKey;
    s_replayPlan.prevPosKey = prev != NULL ? prev->posKey : NULL;
    s_replayPlan.curPrevPos = cur->prevPos;
    s_replayPlan.curCommands = cur->commands;
    s_replayPlan.curTick = cur->tick;
    s_replayPlan.prevTick = prev != NULL ? prev->tick : 0;
    s_replayPlan.curSize = cur->size;
    s_replayPlan.curCommandCount = cur->commandCount;
    s_replayPlan.curPosCount = cur->posCount;
    s_replayPlan.curKeyCount = cur->keyCount;
    s_replayPlan.prevPosCount = prev != NULL ? prev->posCount : 0;
    s_replayPlan.prevKeyCount = prev != NULL ? prev->keyCount : 0;
    s_replayPlan.length = length;
    s_replayPlan.aoCount = s_replayAoCount;
    memcpy(s_replayPlan.ao, s_replayAo,
           (size_t)s_replayAoCount * sizeof(s_replayPlan.ao[0]));
    s_replayPlan.pairEpoch = s_pairEpoch;
    s_replayPlan.curSealed = cur->sealed;
    s_replayPlan.prevSealed = prev != NULL ? prev->sealed : 0;
    s_replayPlan.interp = interp;
    s_replayPlan.noResidual = fi_no_residual();
    s_replayPlan.noScaleHold = fi_no_scale_hold();
    s_replayPlan.scaleSnapRatio = fi_scale_snap_ratio();
    s_replayPlan.valid = 1;
    s_replayBufOwner = FI_REPLAY_BUF_PLAN;
#ifdef MP6_FI_REPLAY_TEST
    ++s_replayPlanBuilds;
#endif
}

static uint32_t fi_replay_build_fail(void)
{
    /* A partial full-build buffer is never a valid memo or plan layout.  Keep
     * the bounded allocations for reuse, but make the next call rebuild from
     * its stream inputs rather than observing stale bytes. */
    fi_replay_memo_invalidate();
    fi_replay_plan_invalidate();
    s_replayBufOwner = FI_REPLAY_BUF_NONE;
    return 0;
}

/* Build the skip-filtered, matrix-rewritten replay image of stream `cur`
 * (paired against `prev` when interp != 0). Returns length, 0 on failure. */
static uint32_t fi_build_replay(const FiStream *cur, const FiStream *prev, int interp, double alpha)
{
    FiMtx lastPos[10];       /* interpolated pos 3x4 per PN slot (id/3) */
    uint8_t lastPosState[10]; /* 0 = untouched/verbatim, 1 = rewritten */
    uint32_t pos = 0, out = 0, posIdx = 0, commandIdx = 0;
    uint32_t copyFrom = 0, copyTo = 0, copyBytes = 0;
    uint32_t aoIdx = 0;
    uint32_t memoCameraMask = 0;
    int skipDepthOffscreen = 0;
    int memoEligible = 1;
    int pairCache;
    int planCapture;
#ifdef _WIN32
    FiRtMatrixOffsets *rtPositionSlots[10] = {0};
#endif

    if (fi_replay_memo_hit(cur, prev, interp)) return s_replayMemo.length;
    {
        uint32_t planLength = fi_replay_plan_replay(cur, prev, interp, alpha);
        if (planLength != 0) {
#ifdef _WIN32
            fi_rt_copy_material_matrices(cur);
#endif
            return planLength;
        }
    }
    /* A full build writes the shared output buffer. Retire the one-entry
     * memo before any grow/copy so a failed or partial rebuild can never leave
     * a hit pointing at overwritten bytes. */
    fi_replay_memo_invalidate();
#ifdef MP6_FI_REPLAY_TEST
    s_replayMemoBuilds++;
#endif
    memset(lastPosState, 0, sizeof(lastPosState));
    s_replayAoCount = 0;
    s_texOutCount = 0;
    if (!cur->walkOk ||
        !fi_grow((void **)&s_replayBuf, &s_replayCap, cur->size, 1))
        return fi_replay_build_fail();
#ifdef _WIN32
    s_replayRtMatrixCount = 0;
    if ((cur->rtCount || cur->rtMaterialAliases) && cur->posCount &&
        fi_grow((void **)&s_replayRtMatrices, &s_replayRtMatrixCap,
                cur->posCount, sizeof(*s_replayRtMatrices))) {
        s_replayRtMatrixCount = cur->posCount;
        memset(s_replayRtMatrices, 0, cur->posCount * sizeof(*s_replayRtMatrices));
    }
#endif
    s_replayBufOwner = FI_REPLAY_BUF_FULL;
    pairCache = interp && fi_pair_cache_begin(cur, prev);
    fi_replay_plan_begin_build();
#ifdef _WIN32
    s_replayPlan.largeFifo = cur->size > FI_REPLAY_PLAN_CACHE_MAX_BYTES &&
        cur->size <= FI_REPLAY_PLAN_FIFO_MAX_BYTES && s_presentOrder.windowMode == FI_SMOOTH_FIFO;
#endif
    planCapture = (fi_diag() == 0 && (!interp || pairCache) &&
                   cur->size <= fi_replay_plan_byte_limit());

    while (pos < cur->size) {
        FiCmd c;
        if (commandIdx >= cur->commandCount) return fi_replay_build_fail();
        c = cur->commands[commandIdx++];
        if (c.offset != pos || c.size > cur->size - pos)
            return fi_replay_build_fail();
        while (aoIdx < cur->aoCount && cur->ao[aoIdx].offset == pos) {
            s_replayAo[s_replayAoCount] = cur->ao[aoIdx++];
            s_replayAo[s_replayAoCount++].offset = out;
        }
        if (aoIdx < cur->aoCount && cur->ao[aoIdx].offset < pos)
            return fi_replay_build_fail();
        uint32_t n = c.size;
        uint32_t streamPosIdx = UINT32_MAX;
        int drop = 0;
        int emitCopyClear = 0;
        if (n == 0) {
            /* Cannot happen after a clean seal walk; belt+braces. */
            return fi_replay_build_fail();
        }
        if (fi_is_pos_load(&c)) streamPosIdx = posIdx++;

        if (c.op == GX_AURORA) {
            switch (c.auroraSub) {
            case GX_AURORA_BEGIN_OFFSCREEN:
                skipDepthOffscreen = 1; /* drop bracket + contents (offscreen shadow pass) */
                drop = 1;
                break;
            case GX_AURORA_END_OFFSCREEN:
                skipDepthOffscreen = 0;
                drop = 1;
                break;
            case GX_AURORA_LOAD_COPY_SRC:
            case GX_AURORA_LOAD_COPY_DST:
            case GX_AURORA_LOAD_COPY_DEST:
            case GX_AURORA_REQUEST_DEPTH_SNAPSHOT: /* replay re-arm would poison GXPeekZ */
            case GX_AURORA_SET_COPY_MIP_GEN:
            case GX_AURORA_DESTROY_TEXOBJ:
            case GX_AURORA_DESTROY_TLUT:
            case GX_AURORA_DESTROY_COPY_TEX:
            case GX_AURORA_DESTROY_FRAMEBUFFER_CACHE:
                drop = 1;
                break;
            default:
                break;
            }
        } else if (c.op == 0x61 && c.bpReg == 0x52) {
            /* Suppress the CPU-addressed texture resolve, but preserve the
             * command's clear-after-copy pass boundary below. */
            emitCopyClear = (rd_be32(cur->data + pos + 1) & (1u << 11)) != 0;
            drop = 1;
        }
        if (skipDepthOffscreen) {
            drop = 1;
            emitCopyClear = 0;
        }
        if (drop) {
            /* Keep verbatim commands in one span. A removed/replaced command
             * breaks contiguity, so commit the preceding span first. */
            fi_flush_replay_copy(cur->data, copyFrom, copyTo, &copyBytes);
        }
        if (emitCopyClear) {
            /* Replacement is four bytes versus the BP command's five, so the
             * replay buffer (sized to the original stream) always has room. */
            s_replayBuf[out++] = GX_AURORA;
            s_replayBuf[out++] = (uint8_t)(GX_AURORA_REPLAY_COPY_CLEAR >> 8);
            s_replayBuf[out++] = (uint8_t)GX_AURORA_REPLAY_COPY_CLEAR;
            s_replayBuf[out++] = 1;
        }

        if (!drop) {
            if (!copyBytes) {
                copyFrom = pos;
                copyTo = out;
            }
            if (fi_is_tex_load(&c) &&
                fi_grow((void **)&s_texOut, &s_texOutCap, s_texOutCount + 1, sizeof(FiTexOut))) {
                s_texOut[s_texOutCount].cmd = commandIdx - 1;
                s_texOut[s_texOutCount].out = out;
                s_texOutCount++;
            }
            copyBytes += n;
            if (fi_is_pos_load(&c)) {
#ifdef _WIN32
                if (streamPosIdx < s_replayRtMatrixCount) {
                    FiRtMatrixOffsets *matrix = &s_replayRtMatrices[streamPosIdx];
                    matrix->position = out + 5;
                    rtPositionSlots[c.xfAddr / 12] = matrix;
                }
#endif
                if (planCapture && !fi_replay_plan_record_action(
                        &c, out, streamPosIdx, FI_PLAN_POS, cur->commandCount))
                    planCapture = 0;
                (void)fi_replay_process_pos(cur, prev, interp, alpha, pairCache,
                                             &c, out, streamPosIdx, lastPos,
                                             lastPosState, &memoCameraMask,
                                             &memoEligible, &copyFrom, &copyTo,
                                             &copyBytes);
            } else if (fi_is_nrm_load(&c)) {
                if (planCapture && !fi_replay_plan_record_action(
                        &c, out, UINT32_MAX, FI_PLAN_NRM, cur->commandCount))
                    planCapture = 0;
                uint32_t slot = (c.xfAddr - 0x400u) / 3 / 3; /* addr = id*3+0x400, id = slot*3 */
#ifdef _WIN32
                if (slot < 10 && rtPositionSlots[slot] && !rtPositionSlots[slot]->normal) {
                    /* Each HSF mesh loads its NRM immediately after its POS. */
                    rtPositionSlots[slot]->normal = out + 5;
                    rtPositionSlots[slot]->sourceNormal = c.offset + 5;
                }
#endif
                if (slot < 10 && lastPosState[slot]) {
                    /* rewritten pos -> recompute inverse-transpose; on a
                     * singular matrix keep the original bytes */
                    fi_flush_replay_copy(cur->data, copyFrom, copyTo, &copyBytes);
                    (void)fi_write_nrm_from_pos(s_replayBuf + out + 5, &lastPos[slot]);
                }
            }
            out += n;
        }
        pos += n;
    }
    fi_flush_replay_copy(cur->data, copyFrom, copyTo, &copyBytes);
    while (aoIdx < cur->aoCount && cur->ao[aoIdx].offset == pos) {
        s_replayAo[s_replayAoCount] = cur->ao[aoIdx++];
        s_replayAo[s_replayAoCount++].offset = out;
    }
    if (aoIdx != cur->aoCount) return fi_replay_build_fail();
#ifdef _WIN32
    fi_rt_copy_material_matrices(cur);
#endif
    if (out != 0 && memoEligible)
        fi_replay_memo_commit(cur, prev, interp, out, memoCameraMask);
    if (out != 0 && planCapture)
        fi_replay_plan_commit(cur, prev, interp, out);
    return out;
}

/* The fractional plan already has the exact tick's filtered commands.
 * Consume its template only while this plan still owns the replay offsets.
 * Both allocations stay bounded and are recycled after the pointer swap. */
static uint32_t fi_build_replay_endpoint(const FiStream *cur, const FiStream *prev)
{
    if (s_replayBufOwner != FI_REPLAY_BUF_PLAN ||
        s_replayCap > fi_replay_plan_byte_limit() ||
        !fi_replay_plan_match(cur, prev, 1) || !s_replayPlan.length)
        return fi_build_replay(cur, prev, 0, 0.0);

    const uint32_t length = s_replayPlan.length;
    uint8_t *fractional = s_replayBuf;
    const uint32_t fractionalCap = s_replayCap;
    fi_replay_memo_invalidate();
    s_replayBuf = s_replayPlan.templateData;
    s_replayCap = s_replayPlan.templateCap;
    s_replayPlan.templateData = fractional;
    s_replayPlan.templateCap = fractionalCap;
    s_replayAoCount = s_replayPlan.aoCount;
    memcpy(s_replayAo, s_replayPlan.ao,
           (size_t)s_replayAoCount * sizeof(s_replayAo[0]));
    fi_replay_plan_invalidate();
#ifdef _WIN32
    /* The template restores the original matrix payloads, so reapply the
     * coverage pass aliases just as a full exact build does. Texture loads
     * were saved before fractional rewrites and need no endpoint rewrite. */
    fi_rt_copy_material_matrices(cur);
#endif
    fi_replay_memo_commit(cur, prev, 0, length, 0);
    return length;
}

typedef struct {
    uint32_t first, end, offset;
    int skipFoliage;
} FiReplayDecodeSpan;

static void fi_replay_decode_span(void *context);

#ifdef _WIN32
static const FiDefBuf *fi_rt_deformed_array(uintptr_t address)
{
    if (!address || !s_defBlended) return NULL;
    const FiDefSet *set = &s_def[s_defLatest];
    uint32_t first = 0, end = set->movingCount;
    while (first < end) {
        const uint32_t middle = first + (end - first) / 2;
        const FiDefBuf *buffer = &set->bufs[set->moving[middle]];
        const uintptr_t candidate = (uintptr_t)buffer->data;
        if (candidate == address) return buffer;
        if (candidate < address) first = middle + 1;
        else end = middle;
    }
    return NULL;
}

static const float *fi_rt_local_corner(const float local[3], const FiDefBuf *buffer,
                                       unsigned index, float alpha, float corner[3])
{
    const unsigned offset = 3 * index;
    if (!buffer || offset + 3 > buffer->floats) return local;
    const float *current = s_def[s_defLatest].arena + buffer->offset + offset;
    const float *previous = s_def[s_defPrev].arena + buffer->prevOffset + offset;
    for (unsigned axis = 0; axis < 3; ++axis)
        corner[axis] = fi_def_blend_value(current[axis], previous[axis], alpha);
    return corner;
}

static void fi_rt_pose_batch(const Mp6RtWritableGeometry *geometry, const Mp6RtSceneSnapshot *scene,
                             const Mp6RtCaster *caster, const uint8_t *position, const uint8_t *normal,
                             const FiDefBuf *vertices, const FiDefBuf *normals, float alpha, int ordered)
{
    /* Decode each matrix once by column. A multiply then handles XYZ
     * together, keeping the scalar operation order for each component. */
    typedef float Column __attribute__((vector_size(16)));
    Column pos[4] = {0}, nrm[3] = {0};
    if (position) {
        for (unsigned row = 0; row < 3; ++row)
            for (unsigned col = 0; col < 4; ++col)
                pos[col][row] = rd_bef32(position + (4 * row + col) * 4);
    }
    if (normal) {
        for (unsigned row = 0; row < 3; ++row)
            for (unsigned col = 0; col < 3; ++col)
                nrm[col][row] = rd_bef32(normal + (3 * row + col) * 4);
    }
    Mp6RtTriangle *triangles = geometry->triangles;
    Mp6RtReceiver *receivers = geometry->receivers;
    for (size_t i = caster->first_triangle; i < caster->first_triangle + caster->triangle_count; ++i) {
        const Mp6RtReplayTriangle *source = &scene->replay_triangles[i];
        if (position) {
            Mp6RtTriangle triangle;
            int finite = 1;
            for (unsigned v = 0; v < 3; ++v) {
                float corner[3];
                const float *p = fi_rt_local_corner(source->position[v], vertices,
                                                     source->position_index[v], alpha, corner);
                const Column result = pos[0] * p[0] + pos[1] * p[1] + pos[2] * p[2] + pos[3];
                for (unsigned row = 0; row < 3; ++row) {
                    triangle.position[v][row] = result[row];
                    finite &= isfinite(result[row]);
                }
            }
            if (finite) triangles[i] = triangle;
            else if (ordered) triangles[i] = scene->triangles[i];
        }
        if (normal && mp6_rt_needs_normal(&receivers[i])) {
            for (unsigned v = 0; v < 3; ++v) {
                float corner[3];
                const float *n = fi_rt_local_corner(source->normal[v], normals,
                                                     source->normal_index[v], alpha, corner);
                const Column transformed = nrm[0] * n[0] + nrm[1] * n[1] + nrm[2] * n[2];
                const Column square = transformed * transformed;
                const float lengthSq = square[0] + square[1] + square[2];
                if (!(lengthSq > 0.0f) || !isfinite(lengthSq)) {
                    mp6_rt_reject_normal(&receivers[i]);
                    break;
                }
                const Column unit = transformed / sqrtf(lengthSq);
                for (unsigned row = 0; row < 3; ++row)
                    receivers[i].normal[v][row] = unit[row];
            }
        }
    }
}

/* Scroll/attribute animation is resolved by the raster replay's texture
 * rewrite. A TEX0 load captured by the GX wrappers has the same ordinal as
 * the pair table only when their whole load census agrees. */
static const uint8_t *fi_rt_replay_uv(const FiStream *stream, uint32_t ordinal)
{
    const FiTexOut *output = fi_rt_texture_output(stream, ordinal);
    if (!output) return NULL;
    const FiCmd *tex = &stream->commands[output->cmd];
    const uint8_t *replay = s_replayBuf + output->out + 5;
    return memcmp(replay, stream->data + tex->offset + 5, 32) ? replay : NULL;
}

/* Most replays change geometry without touching any opacity coordinates.
 * Only request a writable copy when a caster uses a rewritten TEX0 load. */
static int fi_rt_static_masks(const Mp6RtSceneSnapshot *scene, const FiStream *stream, size_t first)
{
    if (scene->masked_triangles && scene->replay_triangles && s_texOutCount &&
        stream->rtTextureCount == s_texPairCount) {
        for (size_t i = first; i < scene->caster_count; ++i)
            if (fi_rt_replay_uv(stream, scene->casters[i].replay_texture)) return 0;
    }
    return 1;
}

static void fi_rt_pose_mask(Mp6RtMaskedTriangle *masked, const Mp6RtSceneSnapshot *scene,
                            const Mp6RtCaster *caster, const uint8_t *texture)
{
    float m[2][4];
    for (unsigned row = 0; row < 2; ++row)
        for (unsigned col = 0; col < 4; ++col)
            m[row][col] = rd_bef32(texture + (4 * row + col) * 4);
    for (size_t i = caster->first_triangle; i < caster->first_triangle + caster->triangle_count; ++i) {
        if (masked[i].maskIndex == MP6_RT_OPAQUE_MASK) continue;
        for (unsigned corner = 0; corner < 3; ++corner) {
            const float *uv = scene->replay_triangles[i].uv[corner];
            for (unsigned row = 0; row < 2; ++row)
                masked[i].uv[corner][row] = m[row][0] * uv[0] + m[row][1] * uv[1] + m[row][2] + m[row][3];
        }
    }
}

static void fi_rt_reproject_culled(Mp6RtTriangle *triangles, const Mp6RtCaster *caster, const FiMtx *motion)
{
    float matrix[3][4];
    for (unsigned row = 0; row < 3; ++row)
        for (unsigned col = 0; col < 4; ++col)
            matrix[row][col] = (float)motion->m[row][col];
    const size_t end = caster->first_triangle + caster->triangle_count;
    for (size_t i = caster->first_triangle; i < end; ++i) {
        for (unsigned v = 0; v < 3; ++v) {
            float *p = triangles[i].position[v];
            const float x = p[0], y = p[1], z = p[2];
            for (unsigned row = 0; row < 3; ++row)
                p[row] = matrix[row][0] * x + matrix[row][1] * y + matrix[row][2] * z + matrix[row][3];
        }
    }
}

static void fi_rt_transform_point(const FiMtx *matrix, const float point[3], float result[3])
{
    const float x = point[0], y = point[1], z = point[2];
    for (unsigned row = 0; row < 3; ++row)
        result[row] = (float)(matrix->m[row][0] * x + matrix->m[row][1] * y +
                              matrix->m[row][2] * z + matrix->m[row][3]);
}

static size_t fi_rt_projector_casters_begin(const Mp6RtSceneSnapshot *scene)
{
    size_t first = scene->caster_count;
    while (first && (scene->casters[first - 1].flags & MP6_RT_CASTER_PROJECTOR_ONLY)) --first;
    return first;
}

/* The stock projector pass supplies no displayed GX position loads. Pair its
 * sealed caster batches across ticks and translate the last pose into the
 * current viewing camera before applying the same replay alpha as GX. */
static void fi_rt_pose_projector(const Mp6RtSceneSnapshot *scene, const Mp6RtSceneSnapshot *previous,
                                 const FiStream *stream, float alpha, Mp6RtSceneSnapshot **pose,
                                 Mp6RtWritableGeometry *geometry)
{
    const size_t first = fi_rt_projector_casters_begin(scene);
    if (first == scene->caster_count || alpha == 0.0f) return;
    float current_view[3][4], previous_view[3][4];
    if (!mp6_fi_model_camera_views(scene->camera, current_view, previous_view)) return;
    const FiMtx *replay_motion = fi_camera_motion(scene->camera, stream->tick, alpha, 1);
    FiMtx current_camera, previous_camera, inverse_previous, previous_to_current;
    for (unsigned row = 0; row < 3; ++row)
        for (unsigned col = 0; col < 4; ++col) {
            current_camera.m[row][col] = current_view[row][col];
            previous_camera.m[row][col] = previous_view[row][col];
        }
    fi_mtx_rigid_inverse(&previous_camera, &inverse_previous);
    fi_mtx_mul(&current_camera, &inverse_previous, &previous_to_current);

    size_t previous_first = previous ? fi_rt_projector_casters_begin(previous) : 0;
    if (previous && (previous->camera != scene->camera ||
        previous->caster_count - previous_first != scene->caster_count - first)) previous = NULL;
    for (size_t i = first; i < scene->caster_count; ++i) {
        const Mp6RtCaster *caster = &scene->casters[i];
        const Mp6RtCaster *before = previous ? &previous->casters[previous_first + i - first] : NULL;
        if (before && (before->model != caster->model || before->generation != caster->generation ||
            before->material != caster->material || before->position_array != caster->position_array ||
            before->triangle_count != caster->triangle_count)) before = NULL;
        if (before) {
            const float *point = scene->triangles[caster->first_triangle].position[0];
            float prior[3];
            fi_rt_transform_point(&previous_to_current, previous->triangles[before->first_triangle].position[0], prior);
            double distance_squared = 0;
            for (unsigned axis = 0; axis < 3; ++axis) {
                const double step = point[axis] - prior[axis];
                distance_squared += step * step;
            }
            if (!(distance_squared < FI_TRANS_SNAP_U * FI_TRANS_SNAP_U)) before = NULL;
            if (before && !replay_motion &&
                !memcmp(scene->triangles + caster->first_triangle,
                        previous->triangles + before->first_triangle,
                        caster->triangle_count * sizeof(*scene->triangles))) before = NULL;
        }
        if (!before && !replay_motion) continue;
        if (!*pose) {
            *pose = mp6_rt_scene_alloc_pose(scene, geometry, 1);
            if (!*pose) return;
            mp6_rt_scene_copy_range(scene, geometry, 0, scene->triangle_count);
        }
        for (size_t triangle = 0; triangle < caster->triangle_count; ++triangle) {
            Mp6RtTriangle *output = &geometry->triangles[caster->first_triangle + triangle];
            for (unsigned vertex = 0; vertex < 3; ++vertex) {
                float *point = output->position[vertex];
                if (before) {
                    float prior[3];
                    fi_rt_transform_point(&previous_to_current,
                        previous->triangles[before->first_triangle + triangle].position[vertex], prior);
                    for (unsigned axis = 0; axis < 3; ++axis) point[axis] += alpha * (point[axis] - prior[axis]);
                }
                if (replay_motion) fi_rt_transform_point(replay_motion, point, point);
            }
        }
    }
    if (*pose && replay_motion) {
        fi_rt_transform_point(replay_motion, scene->authored_shadow_position, (*pose)->authored_shadow_position);
        /* Projector axes map from view to projector space, so compose with
         * the inverse of the replay motion's rotation (its transpose). */
        for (unsigned row = 0; row < 3; ++row)
            for (unsigned col = 0; col < 3; ++col) {
                const float *axes = scene->authored_shadow_axes[row];
                (*pose)->authored_shadow_axes[row][col] = (float)(
                    axes[0] * replay_motion->m[col][0] + axes[1] * replay_motion->m[col][1] +
                    axes[2] * replay_motion->m[col][2]);
            }
    }
}

/* Read the replay's actual GX loads. This follows every raster matrix decision
 * (including an unpaired matrix, scale hold, or snap) and uses the same
 * deformation samples as GX array decoding. HSF buffers are used only as IDs. */
typedef struct {
    const Mp6RtSceneSnapshot *scene;
    const FiStream *stream;
    const FiMtx *camera;
    Mp6RtWritableGeometry *geometry;
    int ordered;
    size_t first;
    float alpha;
} FiRtPoseWork;

enum { FI_RT_CASTERS_PER_JOB = 32, FI_RT_PARALLEL_TRIANGLES = 8192 };

/* With no output, return the first range which requires a private pose.
 * The sealed caster ranges do not overlap, and all scan inputs remain
 * read-only until the workers have finished. */
static size_t fi_rt_pose_range(const FiRtPoseWork *work, size_t first, size_t end)
{
    const Mp6RtSceneSnapshot *scene = work->scene;
    const FiStream *stream = work->stream;
    const float alpha = work->alpha;
    /* The first job owns any unchanged prefix. Each job also owns the
     * gaps up to the next job (including the tail of the final job).
     * Copy receiver and opacity data once, but defer position copies
     * until we know which ranges the replay will overwrite. */
    size_t cursor = 0, limit = 0;
    if (work->ordered) {
        cursor = first == work->first ? 0 : scene->casters[first].first_triangle;
        limit = end < scene->caster_count ? scene->casters[end].first_triangle : scene->triangle_count;
        Mp6RtWritableGeometry attrs = *work->geometry;
        attrs.triangles = NULL;
        mp6_rt_scene_copy_range(scene, &attrs, cursor, limit);
    }
    for (size_t i = first; i < end; ++i) {
        const Mp6RtCaster *caster = &scene->casters[i];
        const uint32_t index = caster->replay_position;
        const uint8_t *texture = scene->replay_triangles && scene->masked_triangles &&
            (!work->geometry || work->geometry->masked_triangles)
            ? fi_rt_replay_uv(stream, caster->replay_texture) : NULL;
        const FiDefBuf *vertices = NULL, *normals = NULL;
        const uint8_t *position = NULL, *normal = NULL;
        if (scene->replay_triangles && index < s_replayRtMatrixCount && s_replayRtMatrices[index].position) {
            const FiRtMatrixOffsets *matrix = &s_replayRtMatrices[index];
            vertices = fi_rt_deformed_array(caster->position_array);
            normals = fi_rt_deformed_array(caster->normal_array);
            position = s_replayBuf + matrix->position;
            normal = matrix->normal ? s_replayBuf + matrix->normal : NULL;
            if (!vertices && memcmp(position, stream->data + stream->posOff[index], 48) == 0)
                position = NULL;
            if (normal && !normals && memcmp(normal, stream->data + matrix->sourceNormal, 36) == 0)
                normal = NULL;
        }
        /* A culled mesh never loaded a GX matrix. Move its sealed tick
         * geometry with the replay camera while keeping its object pose. */
        const int camera_only = work->camera && index == UINT32_MAX &&
            (caster->flags & (MP6_RT_CASTER_CAMERA_CULLED | MP6_RT_CASTER_AUTHORED_ONLY)) ==
                MP6_RT_CASTER_CAMERA_CULLED;
        if (!position && !normal && !texture && !camera_only) continue;
        if (!work->geometry) return i;
        if (work->ordered && (position || camera_only)) {
            const size_t next = caster->first_triangle + caster->triangle_count;
            /* A culled caster reprojects its captured positions in-place. */
            const size_t until = position ? caster->first_triangle : next;
            if (until > cursor)
                memcpy(work->geometry->triangles + cursor, scene->triangles + cursor,
                       (until - cursor) * sizeof(*scene->triangles));
            cursor = next;
        }
        if (position || normal)
            fi_rt_pose_batch(work->geometry, scene, caster, position, normal, vertices, normals, alpha, work->ordered);
        if (texture) fi_rt_pose_mask(work->geometry->masked_triangles, scene, caster, texture);
        if (camera_only)
            fi_rt_reproject_culled(work->geometry->triangles, caster, work->camera);
    }
    if (limit > cursor)
        memcpy(work->geometry->triangles + cursor, scene->triangles + cursor,
               (limit - cursor) * sizeof(*scene->triangles));
    return end;
}

/* Gaps and parallel job boundaries need ordered, non-overlapping ranges.
 * For arbitrary order, copy everything first and apply edits serially. */
static int fi_rt_ordered_layout(const Mp6RtSceneSnapshot *scene)
{
    size_t previous_end = 0;
    int ordered = 1;
    for (size_t i = 0; i < scene->caster_count; ++i) {
        const Mp6RtCaster *caster = &scene->casters[i];
        const size_t first = caster->first_triangle;
        if (first > scene->triangle_count || caster->triangle_count > scene->triangle_count - first)
            return -1;
        if (first < previous_end) ordered = 0;
        previous_end = first + caster->triangle_count;
    }
    return ordered;
}

static void fi_rt_pose_job(int index, void *context)
{
    const FiRtPoseWork *work = context;
    const size_t first = work->first + (size_t)index * FI_RT_CASTERS_PER_JOB;
    const Mp6RtSceneSnapshot *scene = work->scene;
    const size_t end = first + FI_RT_CASTERS_PER_JOB < scene->caster_count
        ? first + FI_RT_CASTERS_PER_JOB : scene->caster_count;
    fi_rt_pose_range(work, first, end);
}

static const Mp6RtSceneSnapshot *fi_rt_pose(const Mp6RtSceneSnapshot *scene,
                                            const Mp6RtSceneSnapshot *previous,
                                            const FiStream *stream, float alpha,
                                            FiReplayDecodeSpan *span)
{
    Mp6RtSceneSnapshot *pose = NULL;
    Mp6RtWritableGeometry geometry;
    const int follow_camera = alpha != 0.0f && fi_unpaired_camera_enabled();
    if (scene->replay_triangles || follow_camera) {
        FiRtPoseWork work = {
            .scene = scene, .stream = stream, .alpha = alpha,
            .camera = follow_camera ? fi_camera_motion(scene->camera, stream->tick, alpha, 1) : NULL,
        };
        work.first = fi_rt_pose_range(&work, 0, scene->caster_count);
        if (work.first < scene->caster_count) {
            const size_t remaining = scene->caster_count - work.first;
            const size_t first_triangle = scene->casters[work.first].first_triangle;
            work.ordered = fi_rt_ordered_layout(scene);
            const int parallel = work.ordered > 0 && remaining > FI_RT_CASTERS_PER_JOB &&
                scene->triangle_count - first_triangle >= FI_RT_PARALLEL_TRIANGLES;
            if (work.ordered < 0) {
                if (span) fi_replay_decode_span(span);
                mp6_rt_scene_retain(scene);
                return scene;
            }
            if (!parallel && span) {
                fi_replay_decode_span(span);
                span = NULL;
            }
            pose = mp6_rt_scene_alloc_pose(scene, &geometry, fi_rt_static_masks(scene, stream, work.first));
            if (pose) {
                work.geometry = &geometry;
                if (parallel) {
                    const int jobs = (int)((remaining + FI_RT_CASTERS_PER_JOB - 1) / FI_RT_CASTERS_PER_JOB);
                    if (span) {
                        /* This span may lower EFB material and masks. It stops before
                         * the RT marker and cannot alter the sealed pose inputs. */
                        mp6_parallel_for_while(jobs, fi_rt_pose_job, &work, fi_replay_decode_span, span);
                        span = NULL;
                    } else {
                        mp6_parallel_for(jobs, fi_rt_pose_job, &work);
                    }
                } else {
                    if (!work.ordered) mp6_rt_scene_copy_range(scene, &geometry, 0, scene->triangle_count);
                    fi_rt_pose_range(&work, work.first, scene->caster_count);
                }
            }
        }
    }
    if (span) fi_replay_decode_span(span);
    fi_rt_pose_projector(scene, previous, stream, alpha, &pose, &geometry);
    if (pose) return pose;
    mp6_rt_scene_retain(scene);
    return scene;
}

static void fi_replay_rt(const FiAoMarker *marker, const FiStream *cur, const FiStream *prev, float alpha,
                         int exactEndpoint, FiReplayDecodeSpan *span)
{
    const uint32_t index = marker->sceneIndex;
    if (index >= cur->rtCount) {
        fi_replay_decode_span(span);
        if (marker->shadowRequired) mp6_rt_recording_shadow_failure(marker->view.camera);
        return;
    }

    const Mp6RtSceneSnapshot *source = cur->rtScenes[index];
    if (exactEndpoint) {
        fi_replay_decode_span(span);
        mp6_rt_scene_retain(source);
        mp6_rt_apply(&marker->view, source, marker->shadowRequired);
        return;
    }

    const Mp6RtSceneSnapshot *previous = prev && prev->tick + 1 == cur->tick && index < prev->rtCount
        ? prev->rtScenes[index] : NULL;
    /* An isolated marker without pending GX bytes has nothing to overlap. */
    if (alpha == 0.0f || (span->first + 1 == span->end &&
                         (span->offset == marker->offset || span->skipFoliage))) {
        fi_replay_decode_span(span);
        span = NULL;
    }
    mp6_rt_apply(&marker->view, fi_rt_pose(source, previous, cur, alpha, span), marker->shadowRequired);
}

#endif

/* Frame thread: the segments of a replay between its markers go through the
 * retained replay, each in a slot of its own. The first frame of a pair
 * records them, and the frames after it re-emit what was recorded with the
 * matrices patched, where aurora proves that equal to a full decode; the
 * markers between them (camera effects, AO, foliage) run live every frame.
 * Decoding every frame of a pair in full was most of a phone's frame thread
 * (four-player minigames held near 105 frames a second). */
static int s_segRetain, s_segRecord;

static void fi_submit_segment(uint32_t index, const uint8_t *data, uint32_t len)
{
#ifdef MP6_AURORA_RETAINED_REPLAY
    if (s_segRetain) {
        (void)aurora_gx_replay_segment((int)index + 1, data, len, s_segRecord);
        return;
    }
#else
    (void)index;
#endif
    aurora_gx_submit_raw(data, len);
}

/* Decode up to and including the input bytes of the next RT application.
 * Only the game thread calls this. A kind-7 marker itself runs after join. */
static void fi_replay_decode_span(void *context)
{
    FiReplayDecodeSpan *span = context;
    for (; span->first < span->end; ++span->first) {
        const FiAoMarker *marker = &s_replayAo[span->first];
        if (marker->offset > span->offset && !span->skipFoliage)
            fi_submit_segment(span->first, s_replayBuf + span->offset, marker->offset - span->offset);
        span->offset = marker->offset;
        if (marker->kind==3)
            span->skipFoliage = !mp6_ao_foliage_begin(marker->camera);
        else if (marker->kind==4) {
            if (!span->skipFoliage) mp6_ao_foliage_end(marker->camera);
            span->skipFoliage = 0;
        } else if (marker->kind==5) {
            mp6_scene_post_apply(&marker->view, 0);
        } else if (marker->kind==12) {
            mp6_ao_camera_reset_recorded(marker->camera);
        } else if (marker->kind==6) {
            mp6_ao_capture_inherited(marker->camera);
#ifdef _WIN32
        } else if (marker->kind==7) {
            continue;
        } else if (marker->kind==8) {
            span->skipFoliage = !mp6_rt_material_begin(marker->camera);
        } else if (marker->kind==9) {
            if (!span->skipFoliage) mp6_rt_material_end(marker->camera);
            span->skipFoliage = 0;
        } else if (marker->kind==10) {
            mp6_rt_material_from_target(marker->camera);
        } else if (marker->kind==11) {
            mp6_rt_flush();
#endif
        } else if (marker->kind) {
            mp6_ao_capture_decals(marker->camera, marker->kind == 2);
        } else {
            mp6_ao_apply(&marker->view);
        }
    }
}

/* Minimum present spacing with vsync off (MP6_FI_MIN_SPACING_US; 0 = none).
 * Android's mailbox shows only the newest buffer per refresh, so presenting
 * every ~2.7 ms wasted ~40% of GPU work and made the displayed pose depend on
 * burst timing; spacing cut on-screen motion error. 3.5 ms rather than 5
 * because every wait lets the S22+ governor drop clocks (no ADPF support) and
 * at 5 ms most ticks got no replay. Desktop has no floor. */
static int64_t fi_min_spacing_ns(void)
{
    static int64_t s_ns = -1;
    if (s_ns < 0) {
        const char *env = getenv("MP6_FI_MIN_SPACING_US");
        if (env != NULL && *env != 0) s_ns = (int64_t)atol(env) * 1000;
        else {
#ifdef __ANDROID__
            s_ns = 3500000;
#else
            s_ns = 0;
#endif
        }
    }
    return s_ns;
}

/* MP6_FI_GRID=0: VSync-on replays go out as soon as the renderer takes them
 * (the pacing before the refresh grid), for A/B measurement. */
static int fi_grid_enabled(void)
{
#ifdef __EMSCRIPTEN__
    return 0; /* the browser paces frames itself, and nothing here may spin */
#else
    static int s_env = -1;
    if (s_env < 0) {
        const char *env = getenv("MP6_FI_GRID");
        s_env = (env != NULL && *env == '0') ? 0 : 1;
    }
    return s_env;
#endif
}

static void fi_wait_until(int64_t targetNs)
{
    if (!mp6_host_sleep_until_ns((uint64_t)targetNs)) {
        int64_t wait = targetNs - (int64_t)mp6_host_monotonic_ns();
        if (wait > 0) mp6_host_sleep_ns((uint64_t)wait);
        return;
    }
    /* The precise sleep wakes a little early on purpose; spin the remainder. */
    while ((int64_t)mp6_host_monotonic_ns() < targetNs) {
#if defined(__x86_64__) || defined(__i386__)
        __builtin_ia32_pause();
#elif defined(__aarch64__)
        __asm__ __volatile__("yield");
#endif
    }
}

/* How long to wait for the renderer: the room left, capped at one grid slot. */
static uint64_t fi_ready_wait(int64_t roomNs, int64_t slotNs)
{
    return (uint64_t)(slotNs > 0 && roomNs > slotNs ? slotNs : roomNs);
}


static int fi_smooth_spacing_enabled(void)
{
    static int s_env = -1;
    if (s_env < 0) {
        const char *env = getenv("MP6_FI_SMOOTH_SPACING");
        s_env = (env != NULL && *env == '0') ? 0 : 1;
    }
    return s_env;
}

/* Smooth mode's hide decision. A hidden tick that then gets no replay is a
 * 33 ms hole (two windows in three on GPU-bound S22+ w01 with AO), so any miss
 * shows tick frames for 30 ticks, doubling per further miss up to 10 s, and
 * resets after 10 s without one. Off Android a miss is a one-off stall in the
 * renderer, which no tick frame could have got through either, so only a run
 * of them backs off. */
#ifdef __ANDROID__
#define FI_SMOOTH_MISS_RUN 1
#else
#define FI_SMOOTH_MISS_RUN 8
#endif
static int s_smoothMissRun;

int mp6_fi_smooth_hide_tick(void)
{
    if (!s_active || !s_replayAllowed || !fi_smooth_enabled() || fi_no_interp() || s_latest < 0) {
        s_smoothBackoff = s_smoothOkRun = 0;
#ifdef _WIN32
        s_presentOrder.retriedEmptyWindow = 0;
#endif
        return s_smoothPending = 0;
    }
#ifdef _WIN32
    const int mode = fi_present_mode(mp6_display_vsync_enabled());
    if (fi_temporal_ordered_mode(mode)) {
        s_smoothMissRun = s_smoothOkRun = 0;
        if (s_presentOrder.windowMode != mode) s_presentOrder.retriedEmptyWindow = 0;
        if (s_smoothWindow) {
            if (s_replaysThisWindow) {
                s_presentOrder.retriedEmptyWindow = 0;
            } else {
                /* Retry one isolated miss after a visible native endpoint and
                 * the normal readiness check. Repeated misses use the longer
                 * backoff until a hidden window presents again. */
                s_smoothBackoff = s_presentOrder.retriedEmptyWindow ? FI_SMOOTH_MISS_RUN : 1;
                s_presentOrder.retriedEmptyWindow = 1;
            }
        }
        if (s_smoothBackoff > 0) {
            --s_smoothBackoff;
            return s_smoothPending = 0;
        }
        return s_smoothPending = s_presentOrder.roomForReplay;
    }
    s_presentOrder.retriedEmptyWindow = 0;
#endif
    if (s_smoothBackoffLen < 30) s_smoothBackoffLen = 30;
    if (s_smoothWindow) {
        if (s_replaysThisWindow == 0) {
            s_smoothOkRun = 0;
            if (++s_smoothMissRun >= FI_SMOOTH_MISS_RUN) {
                s_smoothBackoff = s_smoothBackoffLen;
                if (s_smoothBackoffLen < 600) s_smoothBackoffLen *= 2;
            }
        } else {
            s_smoothMissRun = 0;
            if (++s_smoothOkRun >= 600) s_smoothBackoffLen = 30;
        }
    }
    if (s_smoothBackoff > 0) {
        s_smoothBackoff--;
        s_smoothMissRun = 0;
        return s_smoothPending = 0;
    }
    /* A short run of empty windows (the renderer stalled) keeps hiding: showing
     * the tick frame for one tick and hiding again jumps the picture half a
     * tick forward and then back. */
    s_smoothPending = s_replaysThisWindow > 0 || (s_smoothWindow && s_smoothMissRun > 0);
    return s_smoothPending;
}

/* Replays per tick from the refresh rate: at most refresh / tickRate frames
 * per tick can show, the tick frame being one, so extra replays are never seen
 * (they cost an S22+ 90% of a core on a 60 Hz panel). Re-read every 64 ticks.
 * MP6_FI_REFRESH_BUDGET=0 disables the cap. */
static double fi_refresh_rate(int64_t periodNs)
{
    static int s_env = -1;
    static double s_refreshHz = 0.0;
    static long s_readTick = -1000;
    if (s_env < 0) {
        const char *env = getenv("MP6_FI_REFRESH_BUDGET");
        s_env = (env != NULL && *env == '0') ? 0 : 1;
    }
    if (!s_env || periodNs <= 0) return 0.0;
    if (mp6_tick_count - s_readTick >= 64 || mp6_tick_count < s_readTick) {
        Mp6DisplayInfo info;
#ifdef __ANDROID__
        /* The compositor's live rate, not the panel's mode (see adpf_hint.c). */
        s_refreshHz = mp6_android_display_refresh_hz();
        if (s_refreshHz <= 0.0)
#endif
        s_refreshHz = (mp6_display_info_get(&info) && info.refreshMilliHz > 0) ? info.refreshMilliHz / 1000.0 : 0.0;
        s_readTick = mp6_tick_count;
    }
    return s_refreshHz;
}

static int fi_refresh_replay_budget(int paced, int64_t periodNs)
{
#ifndef __ANDROID__
    if (!paced) return -1; /* desktop with VSync off stays uncapped */
#else
    if (mp6_display_can_tear()) return -1; /* dev builds' VSync Off: uncapped */
#endif
    (void)paced;
    const double refreshHz = fi_refresh_rate(periodNs);
    if (refreshHz <= 0.0) return -1;
    const double ticksPerSec = 1e9 / (double)periodNs;
    const int budget = (int)(refreshHz / ticksPerSec + 0.05) - 1;

    return budget < 0 ? 0 : budget;
}

static uint32_t fi_fifo_slot_ratio(int64_t periodNs)
{
    const double refreshHz = fi_refresh_rate(periodNs);
    if (!(refreshHz > 0.0)) return 0;
    const double perTick = refreshHz * (double)periodNs / 1e9;
    if (perTick <= 1.0) return FI_FIFO_SLOT_SCALE;
    /* Reserve an endpoint within the existing paced submission safety cap. */
    if (perTick >= MP6_FI_PACED_REPLAYS) return MP6_FI_PACED_REPLAYS * FI_FIFO_SLOT_SCALE;
    uint32_t ratio = (uint32_t)(perTick * FI_FIFO_SLOT_SCALE + 0.5);
    const uint32_t nearest = ((ratio + FI_FIFO_SLOT_SCALE / 2) / FI_FIFO_SLOT_SCALE) * FI_FIFO_SLOT_SCALE;
    const uint32_t delta = ratio > nearest ? ratio - nearest : nearest - ratio;
    /* Common 1000/1001 refresh modes keep their nominal integer cadence. */
    if (delta <= FI_FIFO_SLOT_SCALE / 200u) ratio = nearest;
    return ratio;
}

static int fi_fifo_replay_budget(uint64_t tick, uint32_t ratio)
{
    const uint32_t whole = ratio / FI_FIFO_SLOT_SCALE;
    const uint32_t remainder = ratio % FI_FIFO_SLOT_SCALE;
    const uint64_t phase = ((tick % FI_FIFO_SLOT_SCALE) * remainder) % FI_FIFO_SLOT_SCALE;
    /* A tick's quota is stable when admission retries. One slot is exact. */
    return whole == 0 ? 0 : (int)whole - 1 + (phase + remainder >= FI_FIFO_SLOT_SCALE);
}

int mp6_fi_idle_present(int64_t deadlineNs, int64_t periodNs)
{
    const FiStream *cur, *prev;
    int interp, paced, budget, grid, slotIndex = 0;
    double alpha, telAlpha;
    uint32_t len;
    int64_t t0, now, margin, smoothSpacing = 0, gridTarget = 0, gridSlot = 0;

    if (periodNs > 0) s_lastPeriodNs = periodNs;
#ifdef _WIN32
    if (aurora_frame_output_recovery_pending()) return fi_decline(FI_DECL_INACTIVE);
#endif
    if (s_ftRunning) return 0; /* the frame thread presents */
    if (!s_active || !s_replayAllowed || s_latest < 0 || periodNs <= 0) return fi_decline(FI_DECL_INACTIVE);
    cur = &s_streams[s_latest];
    if (!cur->sealed || (cur->walked && !cur->walkOk) || cur->size == 0) {
        return fi_decline(FI_DECL_NOSTREAM);
    }
    /* Immediate/Mailbox is genuinely uncapped. With no count ceiling there
     * is no burst followed by a cap-induced idle tail to space out. GPU slot
     * availability and the absolute simulation deadline remain authoritative.
     * Preserve the existing paced policy when VSync is enabled. */
    paced = mp6_display_vsync_enabled();
#ifdef _WIN32
    const int mode = fi_present_mode(paced);
    /* The native image was opened under one presentation policy. After a
     * live settings change finish this interval at the next tick boundary. */
    if (s_presentOrder.windowMode && mode != s_presentOrder.windowMode) return fi_decline(FI_DECL_CAP);
    const int ordered = fi_temporal_ordered_mode(mode);
    const int surfacePaced = mode == FI_SMOOTH_FIFO;
    /* Free-running Smooth queues frames with the renderer, which draws them
     * while the next tick is simulated. Every paced mode keeps one in hand:
     * there the display, not the renderer, decides when a frame is shown. */
    aurora_set_frames_ahead(mode == FI_SMOOTH_IMMEDIATE ? fi_frames_ahead() : 2);
#else
    const int ordered = 0;
    const int surfacePaced = 0;
#endif
    if (mp6_fi_replay_limit_reached(paced, s_replaysThisWindow))
        return fi_decline(FI_DECL_CAP);
    /* A hidden tick frame (Smooth mode) is not shown, so its refresh slot
     * goes to one more replay. */
    budget = surfacePaced ? fi_fifo_replay_budget((uint64_t)cur->tick, fi_fifo_slot_ratio(periodNs))
                          : fi_refresh_replay_budget(paced, periodNs);
    if (budget >= 0 && (int)s_replaysThisWindow >= budget + (s_smoothWindow ? 1 : 0))
        return fi_decline(FI_DECL_CAP);
    /* Smooth shows only replays, so space them a full share of the tick apart
         * (period / shown frames, less 1/16), or a 120 Hz panel got uneven 5/11 ms
         * gaps and MAILBOX dropped frames. MP6_FI_SMOOTH_SPACING=0 keeps the floor. */
    if (s_smoothWindow && budget >= 0 && !paced && fi_smooth_spacing_enabled())
        smoothSpacing = periodNs / (budget + 1) * 15 / 16;
    /* Admission is always evaluated against the throttle's one absolute
     * deadline. A small fixed margin plus the measured replay CPU cost keeps
     * work out of the next simulation tick; the estimate decays on a decline
     * so one transient stall cannot permanently latch replay off. Every stage
     * below re-samples the same deadline after work that can consume slack. */
    /* Margin for estimate error on top of the replay budget, which already covers
         * a whole present (it was double-counted at period/8 and refused replays that
         * fit on the board). MP6_FI_MARGIN_DIV overrides the divisor. */
    /* For Immediate, time already spent waiting for a native frame is
     * reflected in the absolute deadline. Check current GPU readiness below. */
    margin = periodNs / fi_margin_div() + (ordered ? 0 : s_queueReserveNs);
    now = (int64_t)mp6_host_monotonic_ns();
    if (ordered && s_presentOrder.nativeInWindow) {
        s_gridLive = 0;
        const int64_t exact = s_endpointBudgetNs ? s_endpointBudgetNs : periodNs / 6;
        s_presentOrder.roomForReplay = deadlineNs - now > margin + exact && aurora_wait_replay_ready_keep(0, 1) > 0;
        return fi_decline(FI_DECL_STALE_POSE);
    }
    const int delayedImmediate = ordered && s_smoothWindow && !s_heldWindow;
    const long long endpoint = (long long)cur->tick * 1000;
    if (delayedImmediate && s_presentOrder.lastQueued >= endpoint) return fi_decline(FI_DECL_CAP);
    const int64_t windowDeadline = deadlineNs;
    const int64_t endpointCarry = s_endpointBudgetNs < periodNs / 8 ? s_endpointBudgetNs : periodNs / 8;
    const int64_t extraCarry = s_presentOrder.extraEndpointEligible ? periodNs / 16 : 0;
    int64_t *cost = delayedImmediate ? &s_endpointBudgetNs : &s_replayBudgetNs;
    int endpointReplay = 0, lastFraction = 0, reserveExtra = 0;
    if (delayedImmediate && s_replaysThisWindow) {
        /* Only the already committed endpoint may borrow time. A late
         * submission reduces the next window through the fixed tick clock. */
        const int64_t carry = endpointCarry +
            (s_replaysThisWindow >= 2 && s_presentOrder.extraEndpointReserved ? extraCarry : 0);
        margin /= 4;
        if (deadlineNs <= INT64_MAX - carry) deadlineNs += carry;
    }
    /* VSync on: the display takes one frame per refresh, so a tick's frames go
     * out one refresh apart and each is drawn for its slot. Sent as soon as the
     * renderer was free, a tick's replays bunched into its first half; the
     * display queue then spread them back out one per refresh, so motion ran
     * ahead for three frames and stood still for the fourth. */
    /* Strict FIFO paces the chronological submissions. The refresh cap
     * and resource checks still bound how far ahead the producer can run. */
    grid = paced && !surfacePaced && budget >= 0 && fi_grid_enabled();
    s_gridLive = grid;
    s_gridBudget = budget;
    if (grid) {
        const int64_t slot = periodNs / (budget + 1);
        const int64_t tickDue = deadlineNs - periodNs;
        const int held = s_smoothWindow && s_heldWindow;
        int64_t phase, room;
        if (s_gridFresh) {
            int64_t sealed = s_lastSealNs - tickDue;
            s_gridFresh = 0;
            if (sealed < 0) sealed = 0;
            if (sealed > slot) sealed = slot;
            s_gridPhaseNs -= s_gridPhaseNs / 64;
            if (sealed > s_gridPhaseNs) s_gridPhaseNs = sealed;
        }
        /* The last slot has to end before the next tick starts, with room
         * for the wait to wake a little late. */
        phase = s_gridPhaseNs + 100000;
        /* A held tick frame takes the last slot and costs nothing to show. */
        room = slot - FI_GRID_WAKE_ROOM_NS - (held ? 0 : s_replayBudgetNs + margin);
        if (phase > room) phase = room > 0 ? room : 0;
        if (held) {
            /* A replay reaches the renderer its build time after its slot
             * begins; the held frame, which has nothing to build, as late. */
            s_heldAtNs = tickDue + phase + (int64_t)budget * slot + s_replayBudgetNs;
            s_heldLatestNs = deadlineNs - FI_GRID_WAKE_ROOM_NS;
        }
        slotIndex = s_gridNext;
        /* A slot whose successor is already due is gone; a later one still
         * goes out, since the display queue absorbs a frame that is a little late. */
        while (slotIndex <= budget && tickDue + phase + (slotIndex + 1) * slot <= now) slotIndex++;
        if (slotIndex > budget || (held && slotIndex == budget)) return fi_decline(FI_DECL_CAP);
        gridTarget = tickDue + phase + slotIndex * slot;
        gridSlot = slot;
    }
    if (!mp6_fi_deadline_fits(deadlineNs, now, margin, *cost)) {
        fi_budget_decay(cost);
        return fi_decline(FI_DECL_DEADLINE_ENTRY);
    }

#ifdef __ANDROID__
    int64_t minPhaseNs = 0;
    const int aoPair = !paced && budget == 1 && cur->aoCount && mp6_enh_ambient_occlusion() &&
                       fi_smooth_spacing_enabled() && fi_min_spacing_ns() > 0;
    /* When Smooth has backed off, the tick itself is visible. The
     * 3.5 ms minimum alone bunches a fast replay against that native pose.
     * Use the same FIFO latency estimate as the replay's animation phase.
     * A busy renderer keeps the existing minimum and deadline checks. */
    if (aoPair && !s_smoothWindow && !s_replaysThisWindow && s_prev >= 0 &&
        fi_smooth_enabled() && !fi_no_interp()) {
        const int64_t latency = aurora_present_latency_ns();
        minPhaseNs = latency < periodNs / 2 ? latency : periodNs / 2;
        smoothSpacing = mp6_fi_midpoint_spacing_ns(periodNs, deadlineNs - s_lastPresentNs - margin - *cost,
                                                  s_lagFifoNs, *cost, latency);
    } else if (aoPair && s_smoothWindow && !s_replaysThisWindow) {
        smoothSpacing = mp6_fi_first_spacing_ns(periodNs, smoothSpacing, s_lagFifoNs, *cost);
    }
#endif

    /* In paced mode spread the limited replays across the window. Target one
     * present per period/(cap+1) slot (the real tick present anchors slot
     * 0); when the gap hasn't elapsed, sleep it off HERE rather than
     * declining -- a decline would fall into the throttle's coarse remainder
     * sleep and skip the rest of the window's replays entirely. Under a real
     * blocking vsync the previous present already consumed the slot, so the
     * wait is naturally zero and pacing stays purely vsync-driven. */
    if ((paced && !surfacePaced) || fi_min_spacing_ns() > 0 || smoothSpacing > 0) {
        int64_t spacing = paced && !surfacePaced ? mp6_fi_replay_spacing_ns(paced, periodNs)
                                                : fi_min_spacing_ns();
        if (spacing < smoothSpacing) spacing = smoothSpacing;
        int64_t target = grid ? gridTarget
                         : (s_lastPresentNs > INT64_MAX - spacing) ? INT64_MAX : s_lastPresentNs + spacing;
        if (target > now) {
            int64_t wait = target - now;
            /* Pay the spacing wait only out of surplus after the margin and this replay's
                         * cost: on a heavy board the wait to the next slot used to eat the window
                         * the replay needed. */
            int64_t surplus = deadlineNs - now - margin - *cost;
            if (surplus <= 0) {
                fi_budget_decay(cost);
                return fi_decline(FI_DECL_DEADLINE_SPACE);
            }
            if (wait > surplus) wait = surplus;
            if (grid && wait > surplus - FI_GRID_WAKE_ROOM_NS) wait = surplus - FI_GRID_WAKE_ROOM_NS;
            /* A Smooth-spaced wait is long and usually lands on the surplus
             * clamp, where any sleep overshoot fails the re-check below and
             * loses the replay (S22+: every second replay, 60 fps). Leave the
             * sleep 1.5 ms of room to overshoot into. */
            if (smoothSpacing > 0 && wait > surplus - 1500000) wait = surplus - 1500000;
            /* Below the host's sleep granularity a wait buys no spacing and
             * only risks overshooting into the replay's own room -- which is
             * exactly what a surplus-clamped wait tends to be on a heavy
             * scene (tens of microseconds). Skip it rather than gamble the
             * window on Sleep() rounding. */
            if (grid) {
                if (wait > 0) fi_wait_until(now + wait);
            } else if (wait > FI_MIN_SPACING_WAIT_NS) {
                mp6_host_sleep_ns((uint64_t)wait);
            }
        }
    }

    /* The sleep request may overshoot. Re-read the absolute deadline before
     * doing any replay work. */
    t0 = (int64_t)mp6_host_monotonic_ns();
    if (!mp6_fi_deadline_fits(deadlineNs, t0, margin, *cost)) {
        fi_budget_decay(cost);
        return fi_decline(FI_DECL_DEADLINE_SLEPT);
    }

    /* Don't rebuild/pump a replay the renderer cannot accept. Resource
     * notifications wake this surplus-only wait; no frame or input is
     * consumed here. Re-sample time and interpolation alpha afterward. */
    {
        /* On the grid a busy renderer costs its slot, not the window: wait
         * no longer than a slot, then take whichever slot is due by then. */
        /* One frame is left for the next tick's own: the game thread begins
         * it next, and must not wait for the GPU to hand one back. */
        int ready = aurora_wait_replay_ready_keep(
            fi_ready_wait(deadlineNs - t0 - margin - *cost, grid ? gridSlot : 0), 1);
        if (ready <= 0) {
            fi_decline(FI_DECL_BEGINFRAME);
            /* Strict FIFO may signal unrelated render progress before a
             * staging slot becomes ready. Recheck the same deadline. */
            if ((grid || surfacePaced) && ready == 0) return -1;
            return (ready < 0 || paced) ? 0 : -1;
        }
        t0 = (int64_t)mp6_host_monotonic_ns();
        if (grid && t0 >= gridTarget + gridSlot) return -1;
        if (!mp6_fi_deadline_fits(deadlineNs, t0, margin, *cost)) {
            fi_budget_decay(cost);
            return fi_decline(FI_DECL_DEADLINE_SLEPT);
        }
    }

    /* Charge deferred preparation to this replay, but sample its phase
     * after preparation so a first-use walk does not draw an older pose. */
    int64_t phaseNs = t0;
    if (!cur->walked) {
        fi_prepare_window();
        if (!cur->walkOk) {
            return fi_decline(FI_DECL_NOSTREAM);
        }
        phaseNs = (int64_t)mp6_host_monotonic_ns();
        if (!mp6_fi_deadline_fits(deadlineNs, phaseNs, margin, fi_budget_remaining(*cost, t0, phaseNs))) {
            fi_budget_decay(cost);
            return fi_decline(FI_DECL_DEADLINE_BUILT);
        }
    }
    prev = (s_prev >= 0) ? &s_streams[s_prev] : NULL;
    interp = (prev != NULL && prev->sealed && prev->walkOk && cur->posCount > 0);
    if (fi_no_interp()) interp = 0; /* MP6_FI_NO_INTERP bisect: replay verbatim */
    const int replayDelayed = s_smoothWindow && (!ordered || !s_presentOrder.nativeInWindow);

#ifdef MP6_AURORA_RETAINED_REPLAY
    if (cur->aoCount == 0 && fi_retained())
        alpha = (double)(phaseNs + (s_recordedThisWindow && !s_defBlendedThisWindow ? s_lagReuseNs : s_lagDecodeNs) -
                         s_lastSealNs) /
                (double)periodNs;
    else
#endif
    alpha = (double)(phaseNs + s_lagFifoNs - s_lastSealNs) / (double)periodNs;
#ifdef __ANDROID__
    /* While the previous frame occupies the GPU, the CPU may submit the
     * replay early. Account for that wait, up to the one intervening
     * display slot. Never move an already later pose backwards. */
    if (interp && minPhaseNs > 0 && phaseNs + s_lagFifoNs - s_lastSealNs < minPhaseNs)
        alpha = (double)minPhaseNs / (double)periodNs;
#endif
    /* On the refresh grid a frame is drawn for its slot, not for the moment it
     * was built: slot k of n stands k/n of a tick after the tick frame, and a
     * hidden tick's replays run one slot ahead so the last one is tick N itself. */
    if (delayedImmediate) {
        /* Choose after readiness and stream preparation: a busy renderer can
         * take away a fractional slot while we wait. The endpoint is cheaper. */
        const int64_t exactCost = s_endpointBudgetNs ? s_endpointBudgetNs : s_replayBudgetNs / 2;
        const int64_t fractionCost = s_fractionBudgetNs ? s_fractionBudgetNs : (periodNs / 5 + 1);
        const int64_t firstCost = fi_budget_remaining(fractionCost, t0, phaseNs);
        const int64_t room = windowDeadline - phaseNs - margin;
        const int64_t baseExtra = room - firstCost - exactCost + endpointCarry;
        /* Only use the extension if it makes the second fraction possible.
         * Faster windows that fit more work retain their usual phase policy. */
        const int reserveSecond = !s_replaysThisWindow && baseExtra >= 0 &&
            baseExtra < fractionCost && baseExtra + extraCarry >= fractionCost;
        const int useExtra = reserveSecond || s_presentOrder.extraEndpointReserved;
        const int64_t extra = baseExtra + (useExtra ? extraCarry : 0);
        double phase = 1.0;
        /* A frame handed over while the renderer still has others waits for
         * them, and is shown that much later than it is finished. */
        const int64_t rendererFree = surfacePaced ? 0 : aurora_present_free_ns();
        const int64_t handover = phaseNs + (interp && room >= firstCost ? firstCost : exactCost);
        const int64_t queued = rendererFree > handover ? rendererFree - handover : 0;
        if (interp && !s_presentOrder.finishEndpoint && room >= firstCost && extra >= 0) {
            /* A free-running frame is visible when it is finished. Sample
             * that time, reserving the exact endpoint's remaining work. The
             * tick's own pose is shown s_queueLeadNs after the window ends
             * (it waits like any other), so every pose is that much later. */
            const int64_t untilEnd = windowDeadline + s_queueLeadNs - phaseNs - firstCost - queued;
            int64_t motionRoom = exactCost;
            if (useExtra) {
                /* Keep a useful phase step on both sides of the added pose,
                 * even when its predicted handoff is near the endpoint. */
                const int64_t phaseStep = periodNs / 8;
                if (motionRoom < phaseStep) motionRoom = phaseStep;
                if (reserveSecond) motionRoom += phaseStep;
            }
            phase = 1.0 - (double)(untilEnd > motionRoom ? untilEnd : motionRoom) / (double)periodNs;
            /* The later timeline starts a window behind the pose last shown:
             * continue from it instead of ending the window at once. */
            if (s_queueLeadNs > 0) {
                const double least = (double)(s_presentOrder.lastQueued + 1 - (endpoint - 1000)) / 1000.0;
                if (phase < least && least < 1.0) phase = least;
            }
        }
        if (surfacePaced && phase > 0.0 && phase < 1.0) {
            phase = fi_fifo_fraction_phase(endpoint, s_presentOrder.lastQueued,
                                           budget - (int)s_replaysThisWindow, extra / fractionCost);
        }
        if (phase > 0.0 && phase < 1.0) {
            const long long pose = endpoint + (long long)((phase - 1.0) * 1000.0);
            const long long step = useExtra && s_replaysThisWindow ? FI_EXTRA_POSE_STEP_MILLI : 1;
            if (pose >= s_presentOrder.lastQueued + step && pose < endpoint) {
                cost = &s_fractionBudgetNs;
                deadlineNs = windowDeadline;
                lastFraction = extra < fractionCost ||
                    (surfacePaced && (int)s_replaysThisWindow + 1 >= budget);
                reserveExtra = useExtra;
            }
        }
        endpointReplay = cost == &s_endpointBudgetNs;
        if (endpointReplay && !s_replaysThisWindow && room > 0) fi_budget_decay(&s_fractionBudgetNs);
        /* How long the tick's own pose waits before it is shown. */
        if (endpointReplay && !surfacePaced) s_queueLeadNs += (queued - s_queueLeadNs) / 4;
        alpha = endpointReplay ? 1.0 : phase;
    } else if (grid) {
        alpha = (double)(slotIndex + (s_smoothWindow ? 1 : 0)) / (double)(budget + 1);
    }
    if (alpha < 0.0) alpha = 0.0;
    if (alpha > 1.0) alpha = 1.0;
    /* A hidden tick may use the older interval. The miss fallback can
     * expose that tick even while the Smooth pressure state is still on. */
    if (replayDelayed && interp) alpha -= 1.0;
#ifdef __ANDROID__
    if (aoPair && replayDelayed && interp) {
        const int64_t remaining = (int64_t)cur->tick * 1000 - s_presentOrder.lastQueued;
        alpha = mp6_fi_resume_alpha(remaining, !s_replaysThisWindow, alpha);
    } else if (aoPair && interp) {
        alpha = mp6_fi_visible_alpha(alpha);
    }
#endif
    long long replayPose;
    if (!fi_select_replay_pose(cur->tick, ordered, replayDelayed, interp, !s_replaysThisWindow,
                               &alpha, s_presentOrder.lastQueued, &replayPose))
        return fi_decline(FI_DECL_STALE_POSE);
    telAlpha = alpha + (replayDelayed && interp ? 1.0 : 0.0);
    len = endpointReplay && interp && alpha == 0.0
        ? fi_build_replay_endpoint(cur, prev)
        : fi_build_replay(cur, prev, interp && !endpointReplay, alpha);
    s_costBuildLastNs = (int64_t)mp6_host_monotonic_ns() - t0;
    if (len == 0) return fi_decline(FI_DECL_BUILD);
    now = (int64_t)mp6_host_monotonic_ns();
    if (!mp6_fi_deadline_fits(deadlineNs, now, margin, fi_budget_remaining(*cost, t0, now))) {
        fi_budget_decay(cost);
        return fi_decline(FI_DECL_DEADLINE_BUILT);
    }

    /* Move pending OS messages into SDL's queue each replay so the compositor
         * (drags, thumbnails) is serviced at present cadence. Input is still read
         * once per tick. */
    SDL_PumpEvents();

    now = (int64_t)mp6_host_monotonic_ns();
    if (!mp6_fi_deadline_fits(deadlineNs, now, margin, fi_budget_remaining(*cost, t0, now))) {
        fi_budget_decay(cost);
        return fi_decline(FI_DECL_DEADLINE_PUMPED);
    }

    s_inReplay = 1;
    if (!aurora_try_begin_frame()) {
        s_inReplay = 0;
        /* busy/minimized/surface lost: never wait inside the idle window */
        fi_decline(FI_DECL_BEGINFRAME);
        /* Queue/staging pressure is transient, unlike an exhausted deadline.
         * The caller yields and rechecks the SAME deadline. Do not decay the
         * cost estimate on these retries: GPU pressure says nothing about CPU
         * replay cost and repeated decay would erase the admission guard. */
        return (paced && !grid && !surfacePaced) ? 0 : -1;
    }
    /* From here to the frame's end the renderer reads the stream's arrays
     * from their snapshot, not from the game's memory. */
    if (s_arrValid) aurora_gx_set_array_source(fi_arr_source, NULL);
    mp6_ao_begin_frame();
    /* The first replay after a held tick frame is drawn after it and shown
     * before it: its motion vectors point back from tick N across the slots
     * between, where on screen it is one slot on from the frame before. */
    mp6_scene_post_motion_scale(grid && s_smoothWindow && s_heldWindow && s_replaysThisWindow == 0
                                    ? 1.0f / (float)(slotIndex - budget) : 1.0f);
    mp6_scene_post_begin_frame();
    mp6_launcher_frame_overlay(); /* keep FPS overlay/menu present on every frame */
#if defined(__ANDROID__) || defined(__EMSCRIPTEN__) /* touch controls: Android + browser */
    /* Android: redraw the touch overlay on replays too, or it strobes. ImGui
         * foreground list only, no GX. */
    { extern void mp6_touch_pad_draw(void); mp6_touch_pad_draw(); }
#endif
    /* Deformed-vertex blend for this replay (restored after end_frame). */
    s_defBlended = interp ? fi_def_blend(alpha) : 0;
    fi_arr_check();
    if (interp) fi_tex_rewrite(cur, prev, alpha);
    GX2SetWaterReplayPhase(interp ? (float)alpha : 0.f);
    if (s_defBlended) s_defBlendedThisWindow = 1;
#ifdef MP6_AURORA_RETAINED_REPLAY
    /* A hidden tick may never run its AO pass. Even a visible tick has
     * different geometry from the poses between ticks. Only a stream with
     * no effect markers can bypass the per-pose depth and coverage hooks. */
    if (s_replayAoCount == 0 && fi_retained()) {
        /* Record only when another replay of this stream can still fit in
         * the window after this decode; otherwise the copies are pure cost. */
        /* Blended vertex buffers are not in the stream bytes. A recording
         * names the arrays it uploaded and reads them again when reused. */
        int record;
        record = !s_recordedThisWindow &&
                     mp6_fi_deadline_fits(deadlineNs, t0 + s_lagDecodeNs, margin,
                                          s_lagReuseNs + s_costBuildLastNs);
        int reused = aurora_gx_replay_stream(s_replayBuf, len, record);
        if (record) s_recordedThisWindow = 1;
        s_replayPath = reused ? 2 : 1;
    } else
#endif
    {
        s_replayPath = 0;
        FiReplayDecodeSpan span = {0};
#ifdef _WIN32
        for (uint32_t i = 0; i < s_replayAoCount; ++i) {
            const FiAoMarker *marker = &s_replayAo[i];
            if (marker->kind != 7) continue;
            span.end = i + 1;
            fi_replay_rt(marker, cur, prev, interp ? (float)alpha : 0.f, endpointReplay,
                         &span);
        }
#endif
        span.end = s_replayAoCount;
        fi_replay_decode_span(&span);
        if (len > span.offset && !span.skipFoliage)
            aurora_gx_submit_raw(s_replayBuf + span.offset, len - span.offset);
        mp6_rt_flush(); /* nothing of this replay may stay queued */
    }
    /* No second clock here: fi_cost_observe splits the replay's time into build
         * and present, and that is what the admission budget uses. */
    aurora_end_frame();
    GX2SetWaterReplayPhase(0.f);
    if (s_arrValid) aurora_gx_set_array_source(NULL, NULL);
    fi_def_restore();
    s_inReplay = 0;

    s_presentOrder.lastQueued = replayPose;
    s_presentOrder.finishEndpoint = lastFraction;
    if (delayedImmediate) {
        s_presentOrder.extraEndpointReserved = reserveExtra;
        s_presentOrder.roomForReplay = 1;
    }
    s_replaysThisWindow++;
    s_gridNext = slotIndex + 1;

    {
        int64_t totalNs = (int64_t)mp6_host_monotonic_ns() - t0;
        s_windowReplayWorkNs += totalNs;
        if (delayedImmediate) {
            *cost = *cost ? *cost + (totalNs - *cost) / 4 : totalNs;
            if (endpointReplay)
                s_presentOrder.endpointSettled = s_replaysThisWindow >= 2 && t0 + totalNs <= windowDeadline;
        }
        fi_budget_observe(totalNs);
    }

    s_lastPresentNs = (int64_t)mp6_host_monotonic_ns(); /* spacing base for the next replay */
    {
        int64_t lag = s_lastPresentNs - t0;
#ifdef MP6_AURORA_RETAINED_REPLAY
        int64_t *ema = s_replayPath == 2 ? &s_lagReuseNs
                     : s_replayPath == 1 ? &s_lagDecodeNs : &s_lagFifoNs;
#else
        int64_t *ema = &s_lagFifoNs;
#endif
        *ema = (*ema == 0) ? lag : *ema + (lag - *ema) / 8;
    }
    return 1;
}

/* The held tick frame. On the refresh grid a Smooth tick's last slot shows
 * the tick itself, and the tick frame is that picture already: instead of
 * hiding it and drawing it again as a replay (a third of a heavy scene's
 * tick, which then had no room for four frames), it is rendered in full, held
 * (aurora_hold_next_frame), and presented in that slot.
 *
 * Only where redrawing does not fit, though. Measured in one run switching
 * between the two (2560x1440, DLAA): a heavy four-view minigame held 236 fps
 * with the frame held and 205 with it redrawn, while a light one came evenly
 * spaced redrawn (6 uneven frames a minute) and less so held (908), the held
 * frame reaching the renderer by another route than its neighbours. So a tick
 * is held once its own work and a replay for every slot would fill most of
 * it, and redrawn again once they would fit with room to spare. Both show the
 * same pictures in the same order, so the switch itself does not show.
 * MP6_FI_HOLD=0 never holds, =1 always, =ab switches every 300 ticks. */
static int fi_hold_enabled(void)
{
    static int s_env = -1, s_wanted;
    int64_t need;
    if (s_env < 0) {
        const char *env = getenv("MP6_FI_HOLD");
        s_env = (env == NULL || *env == '\0') ? 3 : *env == '0' ? 0 : *env == 'a' ? 2 : 1;
    }
    if (s_env == 2) return (int)((mp6_tick_count / 300) & 1);
    if (s_env != 3) return s_env;
    need = s_gridPhaseNs + (int64_t)(s_gridBudget + 1) * s_replayBudgetNs;
    /* Held from 70% of the tick, redrawn again under 58%: a board at double
     * speed sits near 54% and stays redrawn, heavy minigames are at 75% and up. */
    if (s_wanted ? need * 100 < s_lastPeriodNs * 58 : need * 10 > s_lastPeriodNs * 7) s_wanted = !s_wanted;
    return s_wanted;
}

/* Shown once: in its slot, or at the latest when its window has ended. A
 * replay takes the renderer a while to draw after it is handed over; the held
 * frame is already drawn, so the renderer keeps it back as long, which can
 * run into the next tick (the game thread only hands it over). */
static void fi_show_held(void)
{
    s_heldShown = 1;
    if (aurora_present_held_frame(s_heldAtNs != 0 ? s_heldAtNs + aurora_present_latency_ns() : 0) && s_latest >= 0) {
        // Retain the last queued pose even if VSync changes in the next window.
        s_presentOrder.lastQueued = (long long)s_streams[s_latest].tick * 1000;
    }
}

/* Before each tick frame opens, with what Smooth mode (mp6_fi_smooth_hide_tick)
 * and Quick Party decided: 1 = hide the tick frame. A Smooth tick on the grid
 * is held instead, unless Quick Party hides it anyway. */
int mp6_fi_tick_frame_hidden(int smoothHide, int quickHide)
{
#ifdef _WIN32
    if (aurora_frame_output_recovery_pending()) {
        s_heldWindow = 0;
        s_smoothPending = 0;
    }
#endif
    if (s_heldWindow && !s_heldShown) fi_show_held();
    mp6_scene_post_motion_scale(1.0f);
    s_holdPending = 0;
    s_presentOrder.nativePending = 0;
#ifdef _WIN32
    const int mode = fi_present_mode(mp6_display_vsync_enabled());
    if (s_presentOrder.windowMode != mode) {
        if (s_presentOrder.windowMode == FI_SMOOTH_FIFO &&
            (s_replayPlan.largeFifo || s_replayPlan.templateCap > FI_REPLAY_PLAN_CACHE_MAX_BYTES ||
             s_replayPlan.actionCap > FI_REPLAY_PLAN_CACHE_MAX_ACTIONS))
            fi_replay_plan_release();
        s_presentOrder.endpointSettled = 0;
        s_presentOrder.extraEndpointEligible = 0;
        s_presentOrder.extraEndpointReserved = 0;
    }
    s_presentOrder.windowMode = mode;
#endif
    if (quickHide) return 1;
    if (!smoothHide) {
        s_presentOrder.nativePending = 1;
        return 0;
    }
#ifdef _WIN32
    /* Render the endpoint after its fractions so DLAA sees the visible order. */
    if (fi_temporal_ordered_mode(s_presentOrder.windowMode)) return 1;
#endif
    /* A held image already contains the UI at the start of the tick. Showing
     * it after the intervening replays would run the menu clock backwards.
     * Keep the native fallback below if the last window missed every replay. */
    const int canHold = s_gridLive && !mp6_launcher_menu_presenting();
    if (s_smoothMissRun > 0) {
        /* The last window showed nothing: no replay could be made. Hiding
         * this tick too would leave the screen still for as long as that lasts
         * (68 ms on a board, in the second profiled playthrough), so it is
         * held, which shows it whatever its window does, or failing that shown. */
        if (!canHold || !aurora_hold_next_frame()) {
#ifdef __ANDROID__
            /* The tick will be visible. Its slot is no longer free for
             * a delayed replay, and this miss has been handled. */
            s_smoothPending = s_smoothMissRun = 0;
#endif
            s_presentOrder.nativePending = 1;
            return 0;
        }
    } else if (!canHold || !fi_hold_enabled() || !aurora_hold_next_frame()) {
        return 1;
    }
    /* Its motion vectors reach back to the last replay drawn, a tick and a
     * slot ago; on screen it follows the replay one slot before it. */
    mp6_scene_post_motion_scale(1.0f / (float)(s_gridBudget + 2));
    s_holdPending = 1;
    return 0;
}

/* The idle window's next frame: a replay, or once no further replay goes out,
 * the held tick frame in its slot (now, if the window never reached the grid). */
int mp6_fi_window_present(int64_t deadlineNs, int64_t periodNs)
{
#ifdef _WIN32
    if (aurora_frame_output_recovery_pending()) return 0;
#endif
    const int presented = mp6_fi_idle_present(deadlineNs, periodNs);
    if (presented > 0 && s_presentOrder.finishEndpoint) return MP6_FI_ENDPOINT_PENDING;
#ifdef _WIN32
    if (presented > 0 && s_presentOrder.windowMode == FI_SMOOTH_FIFO && s_smoothWindow && s_latest >= 0 &&
        s_presentOrder.lastQueued < (long long)s_streams[s_latest].tick * 1000) {
        return MP6_FI_ENDPOINT_PENDING;
    }
#endif
    if (presented == 0 && s_smoothWindow && s_heldWindow && !s_heldShown) {
        const int64_t until = s_heldAtNs < s_heldLatestNs ? s_heldAtNs : s_heldLatestNs;
        if (until > (int64_t)mp6_host_monotonic_ns()) fi_wait_until(until);
        fi_show_held();
        return 1;
    }
    return presented;
}

/* =======================================================================
 * Savestate restore hook (src/os/savestate.c). See the carve-out note
 * at the top of this file.
 * ======================================================================= */

void mp6_fi_savestate_reset(void)
{
    /* Also called with the frame thread started (a live shadow-quality or AA
     * change from the settings menu, applied at the hand-over's event drain):
     * nothing may be building from the streams freed below, and the tick just
     * sealed is decoded first, from the memory it was recorded against. */
    fi_ft_quiesce();
    s_wipePhase = -1;
    memset(s_cullCamera, 0, sizeof(s_cullCamera));
    /* After a savestate load the retained streams describe pre-restore frames,
         * so free them and reset the rotation; the drain registration (a live host
         * resource) stays. */
    int i;
    fi_census_owner_invalidate();
    for (i = 0; i < FI_STREAM_SLOTS; ++i) {
#ifdef _WIN32
        fi_release_rt_scenes(&s_streams[i]);
        free(s_streams[i].rtTextureAliases);
#endif
        free(s_streams[i].data);
        free(s_streams[i].chunkEnd);
        free(s_streams[i].posOff);
        free(s_streams[i].posKey);
        free(s_streams[i].prevPos);
        free(s_streams[i].commands);
        free(s_streams[i].texCommands);
        memset(&s_streams[i], 0, sizeof(s_streams[i]));
    }
    free(s_pairCache);
    free(s_pairState);
    s_pairCache = NULL;
    s_pairState = NULL;
    s_pairCacheCap = s_pairStateCap = 0;
    fi_pair_cache_invalidate();
    fi_replay_plan_release();
    s_defLatest = s_defPrev = -1;
    s_defBlended = 0;
#ifdef MP6_AURORA_RETAINED_REPLAY
    aurora_gx_replay_invalidate();
#endif
    free(s_replayBuf);
    s_replayBuf = NULL;
    s_replayCap = 0;
#ifdef _WIN32
    free(s_replayRtMatrices);
    s_replayRtMatrices = NULL;
    s_replayRtMatrixCap = s_replayRtMatrixCount = 0;
    s_rtTexture.known = 0;
    s_rtTexture.selected = UINT32_MAX;
#endif
    s_cur = -1;
    s_latest = -1;
    s_prev = -1;
    s_replaysThisWindow = 0;
    s_sealCounter = 0;
    fi_present_order_reset();
    s_lastSealNs = 0;
    s_lastPresentNs = 0;
    s_replayBudgetNs = 0;
    /* The seal count starts again from 1: so must the frame thread's poses. */
    fi_ft_timeline_reset();

    /* Camera history and model generations are host-state carved out too.
     * Invalidate them so a restored slot cannot pair with the prior timeline. */
    mp6_fi_model_reset();
}

#ifndef MP6_FRAME_THREAD
/* Builds without the frame thread: every tick is decoded by its own thread. */
static void fi_ft_quiesce(void) {}
static void fi_ft_timeline_reset(void) {}
int mp6_ft_recorded(void) { return 0; }
void mp6_ft_seal_wait(long long tickStartNs) { (void)tickStartNs; }
void mp6_ft_handover_done(void) {}
int mp6_ft_would_arm(void) { return 0; }
int mp6_ft_wanted(void) { return 0; }
int mp6_ft_active(void) { return 0; }
void mp6_ft_set_wanted(int on) { (void)on; }
void mp6_ft_park(void) {}
void mp6_ft_resume(int sync) { (void)sync; }
void mp6_ft_seal(void) {}
int mp6_ft_begin_tick(void) { return 0; }
int mp6_ft_on_frame_thread(void) { return 0; }
#else
/* ======================================================================
 * Frame thread (see the s_ft* state near the top of the file).
 * ====================================================================== */
extern void aurora_gx_own_buffer(int enable);
extern _Bool aurora_can_present(void);
extern void aurora_gx_forbid_host_reads(int forbid);
extern void aurora_ui_external(int on);
extern void aurora_ui_new_frame(void);
extern void aurora_ui_freeze(void);
extern void aurora_ui_record_next(void);
extern void aurora_ui_record_every(int on);
extern void aurora_ui_frame_shown_in(int64_t ns);

static Mp6Sem s_ftWake, s_ftParkedSem, s_ftSyncedSem;
/* The frame thread with nothing to build sleeps on this one until its next
 * frame is due; a park request posts it. */
static Mp6Sem s_ftNudge;
static int64_t s_ftIdleUntilNs; /* frame thread: when to look again after a call that built nothing (0: soon) */
static _Atomic int s_ftParkRequest;
static int s_ftSync;          /* set while parked: decode the sealed tick first */
static int s_ftUiFrameOpen;   /* aurora_ui_new_frame() without its freeze yet */
static long long s_ftLastPose = -1; /* content position of the last frame built, in tick thousandths */
static int64_t s_ftCostNs;    /* how long building and handing over a frame takes (running average) */
static int64_t s_ftLastShowNs; /* when the last frame built is expected on screen */
static uint8_t *s_ftRaw;      /* a tick whose capture gave up: its bytes, decoded without hooks */
static uint32_t s_ftRawSize, s_ftRawCap;

static int64_t s_ftRefreshNs; /* the display's refresh period while it paces the frames, else 0 */
/* The display paces the frames and presenting does not wait for it (a
 * compositor that takes the newest frame each refresh): this thread keeps
 * to one frame a refresh by the clock. With a present that waits (vsync) the
 * renderer filling up does that. */
static int s_ftTimedPace;
static int64_t s_ftLastSlotNs; /* timed pace: the refresh the last frame was built in */
/* A frame of the newest pair was built (cleared when a tick is sealed). */
static int s_ftPairShown;
/* A frame of the newest pair was replayed (built here, not a held tick frame):
 * the first one records the pair's segments for the rest (fi_submit_segment).
 * Not s_ftPairShown: a held tick frame is the pair's first frame, and with it
 * (camera effects, the star tunnel) no frame of a pair ever recorded, so every
 * one decoded its stream in full (the board with depth of field: 42 reuses in
 * a run against 20064 without it). */
static int s_ftPairReplayed;
/* Held tick frames waiting to be presented, oldest first, by pose
 * (fi_ft_tick_frame holds them, fi_ft_show_held presents them). */
static long long s_ftHeld[2];
static int s_ftHeldCount;
static int fi_ft_show_held(int64_t show, int64_t slot);
static void fi_ft_drop_held(void);
static int s_ftHolding; /* fi_ft_hold_wanted's last answer */

/* MP6_FT_THREAD=0: every tick is decoded by the game thread, as in builds
 * without the frame thread (comparison runs, and the way back if it misbehaves). */
static int s_ftWanted = -1;
static int fi_thread_wanted(void)
{
    if (s_ftWanted < 0) {
        const char *env = getenv("MP6_FT_THREAD");
        /* On everywhere it is built. (Android: measured on an S22+ at 120 Hz,
         * a minigame at 119.7 fps with every game step on time; Settings >
         * Frame Thread turns it off for the session.) */
        s_ftWanted = !(env != NULL && env[0] == '0');
    }
    return s_ftWanted;
}

int mp6_ft_wanted(void)
{
    return fi_thread_wanted();
}

int mp6_ft_active(void)
{
    return s_ftStarted && s_ftTick;
}

void mp6_ft_set_wanted(int on)
{
    s_ftWanted = on ? 1 : 0;
}

/* Timed pace: when the refresh `now` falls in started. The grid has the
 * display's period and follows the phase of its frame callbacks slowly: each
 * callback's time is a little off (it is delivered late, and a frame begun
 * before it arrives would otherwise see the refresh start twice: a phone
 * showed 147 frames a second on a 120 Hz screen that way). Without callbacks
 * the grid keeps the phase it has. */
static int64_t fi_ft_slot_start(int64_t now)
{
    static int64_t s_grid, s_gridPeriod, s_seen;
    const int64_t period = s_ftRefreshNs;
    const int64_t base = mp6_host_display_vsync_ns();
    int64_t steps;
    if (s_gridPeriod != period) {
        s_gridPeriod = period;
        s_grid = base;
        s_seen = base;
    } else if (base != s_seen) {
        int64_t error = (base - s_grid) % period;
        s_seen = base;
        if (error > period / 2) error -= period;
        if (error < -period / 2) error += period;
        s_grid += error / 8;
    }
    steps = (now - s_grid) / period;
    if ((now - s_grid) % period < 0) --steps; /* floor */
    s_grid += steps * period; /* keep it next to now */
    return s_grid;
}

/* How the display takes frames now. refreshNs: its period while it paces
 * them (0: frames are shown the moment they are done, as many as there are).
 * timed: it paces them without making the present wait. */
static void fi_ft_pace(int64_t periodNs, int64_t *refreshNs, int *timed)
{
    const int waits = mp6_display_vsync_enabled();
    const int paced = waits || !mp6_display_can_tear();
    const double refreshHz = (paced && periodNs > 0) ? fi_refresh_rate(periodNs) : 0.0;
    *refreshNs = refreshHz > 1.0 ? (int64_t)(1e9 / refreshHz + 0.5) : 0;
    /* One pacing wherever the display paces: a frame a refresh, begun on the
     * refresh clock. A present that waits (vsync on a desktop) then never
     * has a second frame to hold back, and one that does not (a compositor)
     * never gets one to throw away. MP6_FT_TIMED_PACE=0 leaves a waiting
     * present to pace the frames by filling up, as before. */
    {
        static int s_always = -1;
        if (s_always < 0) {
            const char *env = getenv("MP6_FT_TIMED_PACE");
            s_always = !(env != NULL && env[0] == '0');
        }
        *timed = *refreshNs > 0 && (s_always || !waits);
    }
}

/* A tick is handed to the frame thread at a fixed point of the tick clock:
 * as long after the tick began as its game slice has lately taken at most.
 * Handed over the moment the slice ended, the newest pair became current at
 * a different point each tick (a heavy scene on a phone: 5 to 13 ms in), and
 * a frame posed just past the pair before it was held at that pair's end
 * until the new one arrived: one frame in six moved a quarter refresh short
 * and the next one long. The game thread would sleep this time anyway, a
 * little later, before its next tick. MP6_FT_SEAL_CLOCK=0: off. */
/* When the hand-over began (mp6_ft_seal_wait returned) and the longest it
 * has lately taken to its end (mp6_ft_handover_done): the frame thread
 * stopping, the seal, the next tick's arming, the tick's own frame and the
 * first frame after. */
static int64_t s_ftHandoverFromNs, s_ftHandoverNs;
static long s_ftSealTick = -1000; /* the last tick mp6_ft_seal_wait saw */

void mp6_ft_seal_wait(long long tickStartNs)
{
    static int s_on = -1, s_semState;
    static Mp6Sem s_sem;
    static int64_t s_span; /* decaying maximum of the slice */
    long long periodNs = 0;
    double hz = 0.0;
    int64_t now, taken, due, room;
    if (s_on < 0) {
        const char *env = getenv("MP6_FT_SEAL_CLOCK");
        s_on = !(env != NULL && env[0] == '0');
    }
    now = (int64_t)mp6_host_monotonic_ns();
    s_ftHandoverFromNs = now;
    if (!s_on || tickStartNs <= 0) return;
    taken = now - (int64_t)tickStartNs;
    mp6_tick_config_get(&hz, &periodNs);
    if (periodNs <= 0 || taken < 0 || taken > (int64_t)periodNs * 4) return;
    /* Ticks that went to the game thread in between (another scene, another
     * speed) say nothing about this one: start again from this slice. A
     * heavy minigame's slowest slice was still being waited for on the board
     * after it, and the game ran at 50 ticks a second there. */
    if (mp6_tick_count - s_ftSealTick > 2 || mp6_tick_count < s_ftSealTick) {
        s_span = taken;
        s_ftHandoverNs = 0;
    }
    s_ftSealTick = mp6_tick_count;
    if (taken > s_span) s_span = taken;
    else s_span -= (s_span - taken) / 64;
    /* The hand-over that follows has to end before the next tick is due:
     * the wait never reaches into the time it has lately needed, plus a
     * millisecond. (Bounded at 5/8 of the tick only, a phone's hand-over of
     * 5 ms on top of the wait made every tick of a heavy scene 20 ms long.) */
    room = (int64_t)periodNs - s_ftHandoverNs - 1000000;
    if (room > (int64_t)periodNs * 5 / 8) room = (int64_t)periodNs * 5 / 8;
    if (room <= taken) return;
    due = (int64_t)tickStartNs + (s_span + 300000 < room ? s_span + 300000 : room);
    if (due <= now) return;
    if (s_semState == 0) s_semState = mp6_host_sem_init(&s_sem) ? 1 : -1;
    if (s_semState > 0) {
        (void)mp6_host_sem_wait_until_ns(&s_sem, (uint64_t)due);
        s_ftHandoverFromNs = (int64_t)mp6_host_monotonic_ns();
    }
}

void mp6_ft_handover_done(void)
{
    const int64_t took = (int64_t)mp6_host_monotonic_ns() - s_ftHandoverFromNs;
    if (s_ftHandoverFromNs == 0 || took < 0) return;
    if (took > s_ftHandoverNs) s_ftHandoverNs = took;
    else s_ftHandoverNs -= (s_ftHandoverNs - took) / 64;
}

/* How far behind the tick clock the picture runs: one tick, so that the pair
 * a pose falls in is sealed by then, plus this margin for the seal coming
 * late and for decoding the tick's own frame. MP6_FT_MARGIN_US overrides. */
static int64_t fi_ft_margin_ns(void)
{
    static int64_t s_ns = -2;
    if (s_ns == -2) {
        const char *env = getenv("MP6_FT_MARGIN_US");
        s_ns = (env != NULL && *env != 0) ? (int64_t)atoi(env) * 1000 : -1;
        if (s_ns < -1) s_ns = 0;
    }
    if (s_ns >= 0) return s_ns;
    /* Measured (four-camera race, 2560x1440): 4 ms is enough free-running;
     * with the display pacing the frames two more wait in its queue, and
     * 8 ms halves the motion error 4 ms leaves. */
    if (s_ftTimedPace) {
        /* A frame is posed for the start of its refresh and begun after it,
         * so the pair it falls in is the newest one sealed by then: a tick of
         * refresh starts maps onto exactly one pair, with nothing to spare
         * on either side. A wider margin holds every frame begun inside it
         * at the pair's first pose: measured with a 144 Hz display paced this
         * way, 99% of frames moved exactly one refresh of game time at 0 and
         * at 0.3 ms, 90% at 1 ms, 79% at 2 ms. 0.3 ms covers a seal that
         * comes a little late (0.4 ms at the 99th percentile on an S22+). */
        return 300000;
    }
    return s_ftRefreshNs > 0 ? 8000000 : 4000000;
}

int mp6_ft_on_frame_thread(void)
{
    return t_ftThread;
}

static void fi_ft_raw_sink(const void *data, uint32_t size, void *user)
{
    (void)user;
    if (!fi_grow((void **)&s_ftRaw, &s_ftRawCap, size, 1)) return;
    memcpy(s_ftRaw, data, size);
    s_ftRawSize = size;
}

/* Whether the frame of the hand-over is left to this thread's own time.
 * Not with the console open: its log is written by the game thread at any
 * time, so its UI is recorded only while the game thread waits.
 * MP6_FT_SYNC_BUILD=1 builds it during the hand-over, as before. */
static int fi_ft_sync_build_skipped(void)
{
    static int s_build = -1;
    if (s_build < 0) {
        const char *env = getenv("MP6_FT_SYNC_BUILD");
        s_build = env != NULL && env[0] == '1';
    }
    return !s_build && !mp6_console_is_open();
}

static int fi_ft_held_endpoint(void)
{
    static int s_env = -1;
    if (s_env < 0) {
        const char *env = getenv("MP6_FT_HELD_ENDPOINT");
        s_env = (env != NULL && *env == '0') ? 0 : 1;
    }
    return s_env;
}

/* One interpolated frame of the latest pair, posed for when it will be shown.
 * sync: the game thread is waiting, so this frame may read game memory, takes
 * the arrays snapshot, records the UI, and is built whatever the clock says. */

static int fi_ft_replay(int sync)
{
    FiStream *cur, *prev;
    int interp, endpoint, heldOnly = 0;
    double a;
    uint32_t len;
    int64_t t0, show, period, origin, slot = 0;
    long long pose;

    if (s_latest < 0) return 0;
    cur = &s_streams[s_latest];
    if (!cur->sealed || cur->size == 0) return 0;
    if (!cur->walked) {
        if (!sync) return 0; /* the walk snapshots game memory */
        fi_prepare_window();
    }
    if (!cur->walkOk) return 0;
    if (sync && fi_ft_sync_build_skipped()) {
        /* The game thread is waiting only for what needs it stopped: the
         * walk and the arrays' snapshot, done above. The frame itself is
         * built once it runs again, and records the UI: the UI is touched by
         * the game thread only while this thread is parked (an open menu is
         * recorded into every frame on the same terms). Built here, a heavy
         * minigame on a phone held every game step 8 ms for it and ran at
         * 43 steps a second. */
        aurora_ui_record_next();
        /* A slow GPU can leave the game waiting to park us again before
         * the replay loop ever runs. If both held images are occupied the
         * next tick replaces the oldest one. Present it now under pressure.
         * It needs no frame slot or upload buffer, only a live surface. */
        if (s_ftHeldCount < 2 || (!atomic_load(&s_ftParkRequest) && aurora_renderer_room(1))) return 0;
        heldOnly = 1;
    }
    prev = (s_prev >= 0) ? &s_streams[s_prev] : NULL;
    interp = prev != NULL && prev->sealed && prev->walkOk && cur->posCount > 0 && !fi_no_interp();

    if (s_ftTimedPace) {
        /* One frame a refresh, started when the refresh starts: the
         * compositor shows the newest frame it has at each one, so a second
         * frame in the same refresh would only replace the first unseen. */
        t0 = (int64_t)mp6_host_monotonic_ns();
        slot = fi_ft_slot_start(t0);
        /* The same refresh as the last frame's (the grid moves a little as
         * it follows the display, so equal is "within half a refresh"). */
        if (s_ftLastSlotNs != 0 && slot - s_ftLastSlotNs < s_ftRefreshNs / 2 &&
            s_ftLastSlotNs - slot < s_ftRefreshNs / 2) {
            /* The game thread is waiting for what only this call does while
             * it may read game memory: the walk and the arrays' snapshot. */
            if (sync && !cur->walked) fi_prepare_window();
            s_ftIdleUntilNs = slot + s_ftRefreshNs; /* the next refresh's frame */
            return 0;
        }
    }
    /* Not while the game thread waits: leave a frame for the next tick's
     * own and one for the first frame after it, built while it waits.
     * That one waits 2 ms at most: a renderer the GPU still holds up then
     * costs the picture a frame, not the game its speed (on a phone with
     * effects on the game thread waited 8-12 ms a tick here). The walk above
     * is done either way; the UI is recorded at the next tick's.
     * MP6_FT_SYNC_WAIT_US overrides.
     * With the hand-over's frame left to this thread (fi_ft_sync_build_skipped)
     * the first frame of a pair keeps nothing back: it is the frame that
     * shows the tick. Kept back as the rest are, a GPU slower than a refresh
     * never left the room, and a heavy minigame showed 18 frames a second.
     * The others keep one for the next tick's own frame. */
    int keep = sync ? 0 : 2;
    if (!sync && fi_ft_sync_build_skipped()) keep = s_ftPairShown ? 1 : 0;
    {
        static int64_t s_syncWaitNs = -1;
        if (s_syncWaitNs < 0) {
            const char *env = getenv("MP6_FT_SYNC_WAIT_US");
            s_syncWaitNs = (env != NULL && *env != 0) ? (int64_t)atoi(env) * 1000 : 2000000;
        }
        const int ready = heldOnly ? aurora_can_present() :
            aurora_wait_replay_ready_keep(sync ? (uint64_t)s_syncWaitNs : 1000000ull, keep) > 0;
        if (!ready) {
            return 0;
        }
    }
    t0 = (int64_t)mp6_host_monotonic_ns();
    show = t0 + s_ftCostNs;
    {
        const int64_t rendererFree = aurora_present_free_ns();
        if (rendererFree > show) show = rendererFree;
    }
    if (s_ftTimedPace) {
        /* Evenly spaced, whatever the build took, and posed for the start of
         * its refresh. Posed for the end of it with the free-running margin
         * (one refresh later, 4 ms back), a frame begun in the last 4 ms
         * before a tick's seal asked for motion past the newest tick and was
         * held at the tick's end: about one frame in five moved a quarter
         * refresh short and the next one long. */
        show = slot;
    } else
    if (s_ftRefreshNs > 0 && s_ftLastShowNs > 0) {
        /* The display shows one frame a refresh: this one lands a whole
         * number of refreshes after the last. The estimate above says which,
         * to the nearest; it is noisy, the refresh grid is not. */
        int64_t slots = show > s_ftLastShowNs ? (show - s_ftLastShowNs + s_ftRefreshNs / 2) / s_ftRefreshNs : 1;
        if (slots < 1) slots = 1;
        if (slots > 64) s_ftLastShowNs = 0; /* after a pause: start a new sequence */
        else show = s_ftLastShowNs + slots * s_ftRefreshNs;
    }
    /* A held tick frame of an earlier tick is this pair's first frame: shown
     * in this slot instead of drawing the same pose again (fi_ft_hold_wanted). */
    if (s_ftHeldCount > 0 && s_ftHeld[0] <= (long long)(cur->tick - 1) * 1000 && fi_ft_show_held(show, slot)) {
        return 1;
    }
    if (heldOnly) return 0; /* A stale held image cannot authorize a new replay. */
    period = s_ftClockPeriodNs > 0 ? s_ftClockPeriodNs : 16666667;
    origin = s_ftClockNs - period; /* when the pair's first pose was current, on the tick clock */
    a = interp ? (double)(show - period - fi_ft_margin_ns() - origin) / (double)period : 1.0;
    if (a < 0.0) a = 0.0;
    if (a > 1.0) a = 1.0;
    pose = (long long)(cur->tick - 1) * 1000 + (long long)(a * 1000.0);
    /* A frame posed at the held tick frame's own pose (its pair's endpoint,
     * where the pose stops when the game runs ticks slower than its clock, as
     * a board fast-forwards) is that frame: shown instead of drawing it again.
     * Drawn again, the held frame was discarded once this one went out: on a
     * phone's board with camera effects every second tick frame was drawn
     * twice and shown once, a third of the GPU. MP6_FT_HELD_ENDPOINT=0 draws it. */
    if (s_ftHeldCount > 0 && s_ftHeld[0] <= pose && pose > s_ftLastPose && fi_ft_held_endpoint() &&
        fi_ft_show_held(show, slot)) {
        return 1;
    }
    if (pose <= s_ftLastPose) {
        if (!sync) {
            return 0; /* nothing newer to show yet */
        }
        pose = s_ftLastPose + 1;
        if (pose > (long long)cur->tick * 1000) pose = (long long)cur->tick * 1000;
        a = interp ? (double)(pose - (long long)(cur->tick - 1) * 1000) / 1000.0 : 1.0;
    }
    endpoint = a >= 1.0;

    /* The builder's alpha runs from -1 (the pair's first pose) to 0 (its last). */
    len = (endpoint && interp) ? fi_build_replay_endpoint(cur, prev)
                               : fi_build_replay(cur, prev, interp && !endpoint, a - 1.0);
    if (len == 0) return 0;

    mp6_rt_use_material_target(cur->materialTarget);
    s_inReplay = 1;
    if (!aurora_try_begin_frame()) {
        s_inReplay = 0;
        return 0;
    }
    if (sync) aurora_ui_record_next();
    if (s_arrValid) aurora_gx_set_array_source(fi_arr_source, NULL);
    mp6_ao_begin_frame_decode();
    mp6_scene_post_motion_scale(1.0f);
    mp6_scene_post_begin_frame_decode();
    s_defBlended = (interp && !endpoint) ? fi_def_blend(a - 1.0) : 0;
    if (interp && !endpoint) fi_tex_rewrite(cur, prev, a - 1.0);
    GX2SetWaterReplayPhase((interp && !endpoint) ? (float)(a - 1.0) : 0.f);
    {
        FiReplayDecodeSpan span = {0};
#ifdef MP6_AURORA_RETAINED_REPLAY
        /* Segments through the retained replay (fi_submit_segment). Not with
         * ray-traced lighting: its markers decode parts of the stream beside
         * the scene build. MP6_FI_RETAINED=0 decodes every frame in full. */
        s_segRetain = fi_retained();
        for (uint32_t i = 0; i < s_replayAoCount && s_segRetain; ++i) {
            if (s_replayAo[i].kind == 7) s_segRetain = 0;
        }
        {   /* MP6_FT_RECORD_REPLAYED=0: record only when no frame of the pair
             * was shown (the old rule, for A/B). */
            static int s_env = -1;
            if (s_env < 0) {
                const char *env = getenv("MP6_FT_RECORD_REPLAYED");
                s_env = (env != NULL && *env == '0') ? 0 : 1;
            }
            s_segRecord = s_env ? !s_ftPairReplayed : !s_ftPairShown;
        }
#endif
#ifdef _WIN32
        for (uint32_t i = 0; i < s_replayAoCount; ++i) {
            const FiAoMarker *marker = &s_replayAo[i];
            if (marker->kind != 7) continue;
            span.end = i + 1;
            fi_replay_rt(marker, cur, prev, (interp && !endpoint) ? (float)(a - 1.0) : 0.f, endpoint, &span);
        }
#endif
        span.end = s_replayAoCount;
        fi_replay_decode_span(&span);
        if (len > span.offset && !span.skipFoliage)
            fi_submit_segment(span.end, s_replayBuf + span.offset, len - span.offset);
        s_segRetain = 0;
        mp6_rt_flush();
    }
    /* A menu recorded into this frame animates to the time the frame is shown. */
    aurora_ui_frame_shown_in(show - (int64_t)mp6_host_monotonic_ns());
    aurora_end_frame();
    GX2SetWaterReplayPhase(0.f);
    if (s_arrValid) aurora_gx_set_array_source(NULL, NULL);
    fi_def_restore();
    s_inReplay = 0;

    s_ftLastPose = pose;
    s_ftLastShowNs = show;
    s_ftLastSlotNs = slot;
    s_ftPairShown = 1;
    s_ftPairReplayed = 1;
    {
        const int64_t cost = (int64_t)mp6_host_monotonic_ns() - t0;
        s_ftCostNs = s_ftCostNs == 0 ? cost : s_ftCostNs + (cost - s_ftCostNs) / 8;
    }
    return 1;
}

/* Whether the tick's own frame is held rather than hidden. A hidden tick
 * frame still renders everything up to its last read of the EFB, and a tick
 * that copies the screen late (party mode's star tunnel blurs the frame into
 * a texture every tick, before its stars) renders nearly all of it for
 * nothing; the next pair's first frame then draws the same picture again,
 * since a pair starts at the pose its last tick frame showed. Held instead,
 * it is that frame (fi_ft_show_held): one scene render a tick less.
 * Decided from the last tick frame (its share of draws before its last read,
 * aurora_tick_frame_read_milli): held from 60%, hidden again under 40%. Not
 * with temporal upscaling, whose history needs frames drawn in the order shown.
 * MP6_FT_HOLD=0 never holds, =1 always. */
static int fi_ft_hold_wanted(void)
{
    static int s_env = -1;
    /* A completed tick image cannot be re-stamped with a later UI pose.
     * Use the same parked-thread decision that enables per-refresh recording. */
    if (aurora_ui_recorded_every()) return 0;
    if (s_env < 0) {
        const char *env = getenv("MP6_FT_HOLD");
        s_env = (env == NULL || *env == '\0') ? 2 : *env == '0' ? 0 : 1;
    }
    if (s_env != 2) return s_env;
    if (aurora_temporal_upscaling()) return s_ftHolding = 0;
    {
        const uint32_t read = aurora_tick_frame_read_milli();
        if (s_ftHolding ? read < 400 : read >= 600) s_ftHolding = !s_ftHolding;
    }
    return s_ftHolding;
}

/* The oldest held tick frame, in the frame slot fi_ft_replay has room for
 * (show, and on the refresh clock slot): the pair after its tick starts at its
 * pose, so it is that pair's first frame. Discarded when a frame posed at or
 * after it went out already. 1 when it was presented. */
static int fi_ft_show_held(int64_t show, int64_t slot)
{
    const long long pose = s_ftHeld[0];
    if (s_ftHeldCount <= 0) return 0;
    s_ftHeld[0] = s_ftHeld[1];
    --s_ftHeldCount;
    /* When a frame begun in this slot would reach the screen: the held one is
     * drawn already, and presented at once it came early and its next frame
     * late (a minigame's 1% low went from 131 to 107 fps). */
    if (pose <= s_ftLastPose || !aurora_present_held_frame(show + aurora_present_latency_ns())) {
        (void)aurora_discard_held_frame();
        return 0;
    }
    s_ftLastPose = pose;
    s_ftLastShowNs = show;
    if (s_ftTimedPace) s_ftLastSlotNs = slot;
    s_ftPairShown = 1;
    return 1;
}

/* No held frame is presented any more (the streams were reset). */
static void fi_ft_drop_held(void)
{
    while (s_ftHeldCount > 0) {
        (void)aurora_discard_held_frame();
        --s_ftHeldCount;
    }
}

/* The sealed tick's own frame, from its recording. Hidden or held (see
 * fi_ft_hold_wanted): the frames of the pair show its pose. It runs the tick's
 * copies and offscreen passes, which the interpolated frames then reuse. */
static void fi_ft_tick_frame(int beside)
{
    const FiStream *s = s_latest >= 0 ? &s_streams[s_latest] : NULL;
    /* Once a seal: fi_ft_quiesce may have decoded it already. */
    if (!s_ftTickUndecoded) return;
    s_ftTickUndecoded = 0;
    if (s == NULL && s_ftRawSize == 0) return;
    if (s != NULL) mp6_rt_use_material_target(s->materialTarget);
    const int hold = s != NULL && fi_ft_hold_wanted() && aurora_hold_next_frame();
    if (!hold) aurora_hide_next_frame();
    if (hold && s_ftRefreshNs > 0 && s_ftClockPeriodNs > s_ftRefreshNs) {
        /* Its motion vectors reach back a whole tick, to the last tick
         * frame; on screen it follows a frame one refresh before it. */
        mp6_scene_post_motion_scale((float)s_ftRefreshNs / (float)s_ftClockPeriodNs);
    }
    {
        const int begun = aurora_begin_frame();
        if (!begun) {
            mp6_scene_post_motion_scale(1.0f);
            return; /* minimized: this tick's copies are simply missing */
        }
    }
    mp6_ao_begin_frame_decode();
    mp6_scene_post_begin_frame_decode();
    /* Decoded while the game runs: its arrays as they were at the seal. */
    if (beside) {
        t_arrBeside = 1;
        aurora_gx_set_array_source(fi_arr_source, NULL);
    }
    if (s_ftRawSize != 0) {
        s_tickDecode = 1;
        aurora_gx_submit_raw(s_ftRaw, s_ftRawSize);
        aurora_gx_drain();
        s_tickDecode = 0;
        s_ftRawSize = 0;
    } else {
        fi_decode_recorded(s, s->skipFrom);
    }
    mp6_rt_end_frame_decode();
    aurora_end_frame();
    if (beside) {
        aurora_gx_set_array_source(NULL, NULL);
        t_arrBeside = 0;
    }
    mp6_scene_post_motion_scale(1.0f);
    if (hold) {
        /* Aurora keeps two; a third replaced the oldest, never to be shown. */
        if (s_ftHeldCount == 2) {
            s_ftHeld[0] = s_ftHeld[1];
            --s_ftHeldCount;
        }
        s_ftHeld[s_ftHeldCount++] = (long long)s->tick * 1000;
    }
}

/* MP6_FT_BESIDE=0: the tick's own frame is decoded while the game thread
 * waits for it, as before; =1 decodes it beside the game. Default: beside on
 * Windows only. On the S22+ (APKs 40970/40980, 3 cooled rounds each) it lost
 * everywhere: the Quick Party 4 board stopped showing frames for 0.8-3 s at a
 * time (12-28 fps against 98-120; cause open: not faster-than-real-time
 * ticks), m611 95-97 fps against 103-108 (1% low 28 against 34-40), m606 115
 * against 120. PC m606: 1% low 110/119 against 102/88. */
static int fi_ft_beside_wanted(void)
{
    static int s_env = -1;
    if (s_env < 0) {
        const char *env = getenv("MP6_FT_BESIDE");
#ifdef _WIN32
        s_env = (env != NULL && *env == '0') ? 0 : 1;
#else
        s_env = (env != NULL && *env == '1') ? 1 : 0;
#endif
    }
    return s_env;
}


/* Parked, the game thread waiting: everything the sealed tick's own frame
 * needs from game memory, taken now -- the walk with the arrays' snapshot,
 * and every texture or palette it may sample that is not converted yet (the
 * texture prefetch). Then the frame can be decoded with the game running:
 * the game thread waited for the whole decode, behind the GPU (on a phone
 * 4-6 ms a tick, the board fast-forward at 80 ticks a second for it, heavy
 * minigames under 60). 1 when it can. */
static int fi_ft_tick_prepare(void)
{
    FiStream *s;
    uint32_t i, resolved = 0;
    int ok;
    if (!fi_ft_beside_wanted() || !s_ftTickUndecoded || s_ftRawSize != 0 || s_latest < 0) return 0;
    /* With the console open the hand-over's frame is built while it waits. */
    if (!fi_ft_sync_build_skipped()) return 0;
    s = &s_streams[s_latest];
    if (!s->sealed || s->size == 0) return 0;
    if (!s->walked) fi_prepare_window();
    if (!s->walkOk || !s_arrValid) {
        return 0;
    }
    aurora_gx_prefetch_begin();
    for (i = 0; i < s->commandCount; ++i) {
        const FiCmd *c = &s->commands[i];
        if (c->op >= 0x80u || (c->op & 0xF8u) == (GX_LOAD_BP_REG & 0xF8u) || c->op == GX_AURORA)
            aurora_gx_prefetch_command(s->data + c->offset, c->size);
    }
    ok = aurora_gx_prefetch_end(&resolved);
    return ok;
}


static void fi_ft_main(void *unused)
{
    (void)unused;
    t_ftThread = 1;
    mp6_host_thread_name("mp6-frame");
    mp6_host_thread_frame_priority();
    aurora_gx_own_buffer(1);
    mp6_parallel_for_own_pool();
    for (;;) {
        if (atomic_load(&s_ftParkRequest)) {
            mp6_host_sem_post(&s_ftParkedSem);
            mp6_host_sem_wait(&s_ftWake);
            int beside = 0;
            if (s_ftSync) {
                beside = fi_ft_tick_prepare();
                if (!beside) {
                    fi_ft_tick_frame(0);
                }
                if (!beside) (void)fi_ft_replay(1);
            }
            /* From here the game thread runs beside this one: nothing drawn
             * here may read its memory. mp6_ft_park allows it again. */
            aurora_gx_forbid_host_reads(1);
            if (s_ftSync) {
                s_ftSync = 0;
                mp6_host_sem_post(&s_ftSyncedSem);
            }
            if (beside) {
                fi_ft_tick_frame(1);
                (void)fi_ft_replay(1); /* walked: the UI goes into the next frame */
            }
            continue;
        }
        s_ftIdleUntilNs = 0;
        if (!fi_ft_replay(0)) {
            /* Nothing newer to show, or the renderer is full: sleep until the
             * next frame is due when that is known, else a fraction of a
             * frame. In the system, woken early only by a park request.
             * (mp6_host_sleep_until_ns returns at once for a wait this short,
             * or always on a phone: this loop spun a whole core.) */
            const int64_t now = (int64_t)mp6_host_monotonic_ns();
            int64_t until = s_ftIdleUntilNs > now ? s_ftIdleUntilNs : now + 250000;
            if (until > now + 50000000) until = now + 50000000;
            (void)mp6_host_sem_wait_until_ns(&s_ftNudge, (uint64_t)until);
        }
    }
}

int mp6_ft_recorded(void)
{
    return s_ftTick;
}

void mp6_ft_park(void)
{
    if (!s_ftStarted || !s_ftRunning) return;
    {
        atomic_store(&s_ftParkRequest, 1);
        mp6_host_sem_post(&s_ftNudge); /* it may be asleep until its next frame */
        mp6_host_sem_wait(&s_ftParkedSem);
    }
    s_ftRunning = 0;
    /* Parked: whoever draws now is in step with the game thread and reads
     * its textures. Left forbidden, a session that stopped using the frame
     * thread (Unlocked FPS turned off) never uploaded a texture again: every
     * scene loaded afterwards drew without its textures. */
    aurora_gx_forbid_host_reads(0);
}


void mp6_ft_resume(int sync)
{
    if (!s_ftStarted || s_ftRunning) return;
    s_ftSync = sync;
    s_ftRunning = 1;
    atomic_store(&s_ftParkRequest, 0);
    mp6_host_sem_post(&s_ftWake);
    if (sync) mp6_host_sem_wait(&s_ftSyncedSem);
}

/* Parked, with nothing of the frame thread's left over from the game memory
 * of now: a tick sealed and not yet decoded is decoded first, as the
 * hand-over does for a tick this thread then decodes itself. Before what
 * replaces game or renderer state under it (a savestate, a live settings
 * change that frees the streams); it stays parked, and the next hand-over
 * resumes it as usual. */
static void fi_ft_quiesce(void)
{
    if (!s_ftStarted) return;
    mp6_ft_park();
    if (s_ftTickUndecoded) {
        mp6_ft_resume(1);
        mp6_ft_park();
    }
}

/* The streams were reset (mp6_fi_savestate_reset): seals count from 1 again.
 * The last frame's pose was on the old count. Kept, every frame posed after
 * it was "nothing newer to show": the picture froze, the game ran on, until
 * the new count passed the old (a preset change in the settings menu after
 * ten minutes of play: ten minutes). */
static void fi_ft_timeline_reset(void)
{
    s_ftLastPose = -1;
    s_ftLastShowNs = 0;
    s_ftLastSlotNs = 0;
    s_ftPairShown = 0;
    s_ftPairReplayed = 0;
    s_ftClockNs = 0; /* the next seal starts the tick clock again */
    fi_ft_drop_held(); /* held tick frames of the old count are not shown */
}

/* Parked. The tick's GX bytes become its stream; the caller seals it next. */
void mp6_ft_seal(void)
{
    if (s_ftUiFrameOpen) {
        aurora_ui_freeze();
        s_ftUiFrameOpen = 0;
    }
    if (s_ftFailPending) { /* capture gave up while the frame thread ran */
        s_ftFailPending = 0;
        fi_capture_fail();
    }
    /* The scanner to the tick's end: its vertex layout seeds the next capture. */
    fi_scan_advance();
    s_ftSeedValid = s_cur >= 0 && !s_scan.failed;
    s_deferFrame = 0;
    aurora_gx_hold_drains(0);
    if (s_cur >= 0) fi_take_tick_bytes();
    if (s_cur < 0) {
        /* No stream for this tick: it is decoded raw and has no replays. */
        aurora_gx_take_pending(fi_ft_raw_sink, NULL);
        s_ftSeedValid = 0;
    }
    mp6_rt_end_tick();
    s_ftTick = 0;
    s_ftTickUndecoded = 1;
    s_ftPairShown = 0;
    s_ftPairReplayed = 0;
    {   /* Display queries belong to this thread. */
        long long periodNs = 0;
        double hz = 0.0, refreshHz;
        mp6_tick_config_get(&hz, &periodNs);
        (void)refreshHz;
        fi_ft_pace((int64_t)periodNs, &s_ftRefreshNs, &s_ftTimedPace);
    }
}

/* Parked (or no frame thread yet). Arms the next tick for the frame thread
 * when it can take it; returns 0 when the game thread must decode it. */

/* Whether the next tick goes to the frame thread (0) or why not (>0). */
static int fi_ft_refusal(void);
static int fi_ft_can_arm(void)
{
    static int s_last = -1;
    const int why = fi_ft_refusal();
    if (why != s_last && fi_diag())
        fprintf(stderr, "[MP6-FT] tick %ld: frame thread %s (reason %d)\n", mp6_tick_count,
                why == 0 ? "takes the ticks" : "refuses the ticks", why);
    s_last = why;
    return why == 0;
}

static int fi_ft_refusal(void)
{
    /* A window that cannot show a frame (the app in the background, its
     * surface gone): the game thread takes the tick, and with it the wait for
     * the window to come back that only it does (Android's frame gate). */
    if (!aurora_can_present()) return 1;
    if (!fi_thread_wanted()) return 2;
    if (!mp6_unlocked_fps_enabled()) return 3;
    if (!mp6_tick_interpolation_possible()) return 4;
    if (!mp6_ft_defer_supported(1)) return 5;
    if (aurora_frame_output_recovery_pending()) return 6;
    /* without the scanner's seed the decoder must have decoded the last tick */
    if (!(s_ftSeedValid || !s_ftSync)) return 7;
    {
        /* A display that shows one frame a refresh, with the game at least
         * as fast (Quick Party on a phone): every refresh already has a tick
         * of its own, there is nothing in between to build, and decoding
         * every tick twice would only cost. The game thread shows them. */
        long long periodNs = 0;
        double hz = 0.0;
        int64_t refreshNs = 0;
        int timed = 0;
        mp6_tick_config_get(&hz, &periodNs);
        fi_ft_pace((int64_t)periodNs, &refreshNs, &timed);
        if (timed && periodNs > 0 && (int64_t)periodNs <= refreshNs + refreshNs / 16) return 8;
    }
    return 0;
}

int mp6_ft_would_arm(void)
{
    return fi_ft_can_arm();
}

/* The game thread alone reads the document stack, while the frame thread
 * is parked. A held image from before opening must not cover the new book,
 * including during a handover to non-threaded rendering. The console log
 * can change concurrently, so it retains the once-per-tick recording. */
static void fi_ft_prepare_ui(int threaded)
{
    const int menu = mp6_launcher_menu_presenting();
    if (menu && s_ftHeldCount) fi_ft_drop_held();
    aurora_ui_record_every(threaded && menu && !mp6_console_is_open());
}

int mp6_ft_begin_tick(void)
{
    const int threaded = fi_ft_can_arm();
    fi_ft_prepare_ui(threaded);
    if (!threaded) {
        aurora_ui_external(0);
        return 0;
    }
    if (!s_ftStarted) {
        if (!mp6_host_sem_init(&s_ftWake) || !mp6_host_sem_init(&s_ftParkedSem) ||
            !mp6_host_sem_init(&s_ftSyncedSem) || !mp6_host_sem_init(&s_ftNudge)) return 0;
        atomic_store(&s_ftParkRequest, 1);
        if (mp6_host_thread_start(fi_ft_main, NULL) != 0) return 0;
        mp6_host_sem_wait(&s_ftParkedSem); /* it starts parked */
        s_ftStarted = 1;
        s_ftRunning = 0;
        {
            extern void (*mp6_savestate_before_action)(void);
            mp6_savestate_before_action = fi_ft_quiesce;
        }
    }
    aurora_ui_external(1);
    aurora_set_frames_ahead(3);
    aurora_ui_new_frame();
    s_ftUiFrameOpen = 1;
    fi_note_frame_begin(1);
    return 1;
}

#endif /* MP6_FRAME_THREAD */
