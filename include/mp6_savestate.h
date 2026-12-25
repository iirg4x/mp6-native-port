/* Cross-session savestates: capture the whole running game to a file and
 * restore it in another run of the same build. A debugging tool, unrelated to
 * the GCI memory-card saves (src/os/save_endian.c).
 *
 * Why it works natively:
 *   1. Game state lives in the fixed-base 256 MB arena (src/os/arena.c) and the
 *      executable's writable sections; the image is linked at a fixed base
 *      with ASLR off.
 *   2. The arena and coroutine-stack pool are reserved at fixed addresses, so
 *      host pointers in captured memory stay valid. The loader rechecks every
 *      base and refuses a mismatch.
 *   3. VIWaitForRetrace, after HuPrcCall returns, is a frame boundary where no
 *      HuPrc process is mid-run; capture and restore happen only there.
 *   4. The main thread's own stack never needs capturing; only the coroutine
 *      pool holds resumable execution state.
 *
 * Not captured: the window, GPU device, audio device, host-malloc'd PCM and OS
 * handles. They are rebuilt by the normal boot, or are caches (Aurora's
 * texture cache hashes texel bytes) that refill from the restored data.
 *
 * Carve-out: writable sections are restored wholesale, except statics owned
 * by other threads or holding OS handles (the audio callback's mixer, the
 * content importer's threads, Aurora/SDL/Dawn). Those TUs place their statics
 * in MP6_HOST_STATE_SECTION through a force-included header, so the exclusion
 * is a section name rather than a variable list. Audio is rebuilt from a
 * mixer shadow, silent until every slot is republished. */
#ifndef MP6_SAVESTATE_H
#define MP6_SAVESTATE_H

#include "mp6_build.h"
#include <stddef.h>
#include <stdint.h>

/* Independent compressed blocks. A reserved suffix of the game arena
 * must cover whole blocks so a capture can emit zeros without reading it. */
#define MP6_SAVESTATE_BLOCK_BYTES (1u << 20)

#ifdef __cplusplus
extern "C" {
#endif

/* Sections holding host-owned statics, excluded from capture and restore
 * (only include/mp6_host_section.h places variables here). BSS and data need
 * separate sections; PE names are at most 8 bytes. */
#define MP6_HOST_STATE_SECTION_BSS  ".mp6hbss"
#define MP6_HOST_STATE_SECTION_DATA ".mp6hdat"

/* Bump on any on-disk layout change; the loader refuses a mismatch.
 * v7: 32 SFX voice slots plus the capture-time voiceCap.
 * v8: payload in independent 1 MB blocks (zero blocks omitted, the rest one
 * zlib stream each) so capture and restore use every core. */
#define MP6_SAVESTATE_VERSION 9u

#define MP6_SAVESTATE_MAGIC   0x36505336u /* "6PS6" */

/* Negative = failure. Every failure leaves the running game untouched: the
 * header is validated and the payload decompressed to scratch before any
 * live memory is written. */
typedef enum {
    MP6_SAVESTATE_OK = 0,
    MP6_SAVESTATE_ERR_IO = -1,             /* file could not be read/written */
    MP6_SAVESTATE_ERR_FORMAT = -2,         /* bad magic / truncated / version mismatch */
    MP6_SAVESTATE_ERR_BINARY_MISMATCH = -3,/* different build than the one that captured */
    MP6_SAVESTATE_ERR_LAYOUT_MISMATCH = -4,/* arena/coro/image landed at a different address */
    MP6_SAVESTATE_ERR_UNSUPPORTED = -5,    /* no capturable coroutine pool (fiber backend) */
    MP6_SAVESTATE_ERR_NOMEM = -6
} Mp6SavestateResult;

/* Only from the frame boundary (VIWaitForRetrace after HuPrcCall). */
int mp6_savestate_capture(const char *path);

/* Same frame-boundary rule; fails closed on any mismatch. */
int mp6_savestate_restore(const char *path);

/* Nonzero once this process has restored a state. */
int mp6_savestate_was_restored(void);

/* Exit for every graceful path: after a restore, static destructors and
 * atexit handlers may walk restored pointers, so this flushes stdio and
 * calls _exit; otherwise plain exit. */
void mp6_savestate_guarded_exit(int code);

const char *mp6_savestate_strerror(int result);

/* ---- Post-restore rehydrate hooks ----
 * Called in a fixed order by mp6_savestate_restore() after the memory commit,
 * for subsystems whose host-side half was not captured. A literal call list in
 * savestate.c, not a registry, because a registry would itself be restored
 * state. Each must be safe when its subsystem was never initialized. */

/* Drop the restoring process's open disc handles. */
void mp6_dvd_savestate_rehydrate(void);

/* Re-point the fake ARAM at this process's buffer. */
void mp6_aram_savestate_rehydrate(void *liveBuf);

/* The RTC is a wall-clock base plus a monotonic delta, and the monotonic
 * epoch resets per boot: store the logical tick count and rebuild the base. */
int64_t mp6_os_time_savestate_capture(void);
/* Compute the new RTC base before the commit (rejecting a corrupt value
 * without overflow) and apply it after. */
int mp6_os_time_savestate_rebase(int64_t logicalTicks, int64_t *rtcBaseOut);
void mp6_os_time_savestate_apply_rebase(int64_t rtcBaseTicks);

/* Drop host input sampled before the restore (touch only on Android). */
void mp6_freecam_input_savestate_reset(void);
void mp6_touch_pad_savestate_reset(void);
void mp6_aurora_input_reset_transients(void);

/* Per-run state preserved across the memory copy in test builds. */
#ifdef MP6_HEADLESS_BUILD
#define MP6_SS_AUTO_START_MAX 32
typedef struct Mp6SsShimHostConfig {
    int autoStartTicks[MP6_SS_AUTO_START_MAX];
    int autoStartCount;
} Mp6SsShimHostConfig;
void mp6_shims_savestate_capture_host_config(Mp6SsShimHostConfig *out);
void mp6_shims_savestate_apply_host_config(const Mp6SsShimHostConfig *in);
#endif

/* The widescreen registries' native-geometry snapshots travel in the file:
 * the restored arena already holds widened vertices, so re-snapshotting would
 * widen twice. prerestore frees the live snapshots before the copy;
 * apply_natives rebuilds each entry afterwards (a bad entry stays frozen). */
size_t mp6_widescreen_savestate_blob_size(void);
void mp6_widescreen_savestate_blob_write(void *buf);
void mp6_widescreen_savestate_prerestore(void);
/* Structural preflight of the blob, without side effects. */
int mp6_widescreen_savestate_validate_natives(const void *blob, size_t blobSize);
void mp6_widescreen_savestate_apply_natives(const void *blob, size_t blobSize);

/* ---- Audio shadow ----
 * The mixer is carved out (owned by the audio thread), and the playing stream
 * id exists only in the mixer, so its state is captured explicitly from the
 * mixer's own view and re-established on restore. No decomp patch needed. */
#define MP6_SS_AUDIO_MAX_CHAN   8
#define MP6_SS_AUDIO_MAX_GROUPS 16
/* The file always holds the mixer's full voice capacity, so 16- and 32-voice
 * runs share one layout; voiceCap says how many were usable. Tied to
 * MP6_MSM_MAX_SFX_VOICES by a #error in msm_bridge.c. */
#define MP6_SS_AUDIO_MAX_VOICES 32

typedef struct {
    int32_t  active;
    int32_t  paused;
    int32_t  streamId;
    uint64_t posFrac;   /* Q16.16 */
    int32_t  vol;
    float    fadeMul;
    float    fadeStep;  /* without it a mid-fade channel never finishes its fade */
    int32_t  fadeAction;
    int32_t  auxA, auxB; /* aux bus sends, 0-127 */
} Mp6SsAudioChan;

typedef struct {
    int32_t  active;
    int32_t  paused;
    int32_t  seId;      /* replay identity in the MSM_SE table */
    int32_t  groupIdx;  /* must still be resident */
    int32_t  seNo;      /* the game-visible handle */
    uint64_t posFrac;   /* Q16.16 */
    int32_t  vol;
    int32_t  pan;
    float    fadeMul;
    float    fadeStep;
    int32_t  fadeAction;
    int32_t  auxA, auxB; /* aux bus sends, 0-127 */
    /* 3D emitter state (src/audio/mp6_msm_3d.h); all zero for a plain voice
     * except doppler14 = 8192. pan above is the listener-derived one. */
    int32_t  emit3d, emitCont;
    int32_t  doppler14;
    float    emiPos[3], emiDir[3];
    float    emiFade, spGain;
} Mp6SsAudioVoice;

/* msmSeSetListener's listener; the matrix is rebuilt from these. */
typedef struct {
    int32_t active;
    float   pos[3], dir[3], heading[3], up[3];
    float   sndDist, frontSur, backSur, soundSpeed, volPosOff;
} Mp6SsAudioListener;

typedef struct {
    int32_t        chanCount;
    Mp6SsAudioChan chan[MP6_SS_AUDIO_MAX_CHAN];
    int32_t        groupCount;
    /* Groups loaded beyond the init-time base set; negative values are base
         * groups added later (msmSysLoadGroupBase). */
    int32_t        groupIdx[MP6_SS_AUDIO_MAX_GROUPS];
    int32_t        seNoCounter;
    int32_t        masterVol;
    int32_t        seMasterVol;
    /* The aux presets in force (msmSysSetAux) and the output mode: the game's
     * own records of both come back with its memory and are not re-applied. */
    int32_t        auxNo[2];
    int32_t        outputMode;
    /* Voice slots the capturing run could use: 16 or 32 (0 only for the
         * "audio never initialized" shadow). The size is host configuration, kept by
         * the restoring process: 16 -> 32 restores every slot; 32 -> 16 drops and
         * logs voices in slots 16..31 (never remapped, never a load failure;
         * seNoCounter still restores so dropped handles aren't reused). A slot at or
         * above voiceCap must be empty (mp6_msm_voice_slot_restorable). */
    int32_t        voiceCap;
    /* Fixed slots including holes: slot order is mixer order and decides the
         * next free slot. */
    Mp6SsAudioVoice voice[MP6_SS_AUDIO_MAX_VOICES];
    Mp6SsAudioListener listener;
} Mp6SsAudioShadow;

/* Snapshot the mixer (zeroed if audio never started). Negative when the
 * shadow cannot hold the mixer exactly, so the capture fails closed. */
int mp6_msm_savestate_capture(Mp6SsAudioShadow *out);

/* Validate against the live .pdt/.msm directories before any commit. */
int mp6_msm_savestate_validate(const Mp6SsAudioShadow *in);

/* Stop everything, reload groups, replay streams and SFX at their captured
 * positions, slots and handles, and restore the next SE handle. */
void mp6_msm_savestate_apply(const Mp6SsAudioShadow *in);

/* Per tick at the frame boundary: hotkeys and the scripted
 * MP6_SAVESTATE_SAVE_AT_TICK / _LOAD_AT_TICK levers. */
void mp6_savestate_tick(void);

/* Queued by the hotkey handler, serviced by mp6_savestate_tick(). */
void mp6_savestate_request_save(void);
void mp6_savestate_request_load(void);

/* Save States page: the same queue with a target path (NULL/empty = the
 * default slot). */
void mp6_savestate_request_save_path(const char *path);
void mp6_savestate_request_load_path(const char *path);

/* Slot N's file next to the default path: mp6_savestate.mp6state ->
 * mp6_savestate_slot<N>.mp6state. Honors MP6_SAVESTATE_PATH. */
/* 0 when the whole path fit; never returns a truncated path. */
int mp6_savestate_slot_file(int slot, char *buf, size_t n);

/* Cheap probe (header, table and CRC-checked widescreen tail; no decompress).
 * OK = readable and captured by this build; ERR_IO = missing; ERR_FORMAT =
 * not a savestate or another version; ERR_BINARY_MISMATCH = another build.
 * Payload integrity is only checked by a real load. */
int mp6_savestate_probe(const char *path);

/* Console reset (OSResetSystem, game/sreset.c's soft reset): reboot the game
 * from the power-on image at the next frame boundary; toMenu asks for the
 * console's system menu, which the port does not have (the run ends). */
void mp6_savestate_request_reset(int toMenu);

/* game/sreset.c, at the top of every main-loop pass: the power-on image is
 * taken at the first retrace after this. */
void mp6_power_on_note_main_loop(void);

/* The last serviced request's outcome, once (for the UI toast). */
int mp6_savestate_take_last_result(int *wasSave, int *result);

/* Bumped per serviced request; the page refreshes slots when it changes. */
unsigned int mp6_savestate_ui_generation(void);

#ifdef __cplusplus
}
#endif

#endif /* MP6_SAVESTATE_H */
