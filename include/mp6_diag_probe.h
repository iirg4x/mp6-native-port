/* Read-only accessors over diagnostics that already exist (heaps, OS arena,
 * coroutine pool, SFX voices and stream channels, board counters, the event
 * bus, board seams), so the console can show them without turning on log
 * streams or counting twice. Rules: copy under a lock and format after
 * (never printf inside the mixer lock), no allocation, no side effects. Plain
 * C types so either compile flavour can include it. */
#ifndef MP6_DIAG_PROBE_H
#define MP6_DIAG_PROBE_H

#ifdef __cplusplus
extern "C" {
#endif

/* ---------------------------------------------------------------------
 * HuMem heaps -- src/os/malloc_direct.c.
 * The same HeapTbl loop [ALLOC-CENSUS] already walks, plus the capacity
 * from HeapSizeTbl and the largest free block from HuMemMaxMemorySizeGet.
 * ------------------------------------------------------------------- */
#define MP6_DIAG_HEAP_MAX 5

typedef struct {
    const char *name;         /* HEAP_HEAP, HEAP_SOUND, ... (never NULL) */
    int         initialized;  /* 0 = the heap was never created (HEAP_SPACE) */
    unsigned    capacity;     /* HeapSizeTbl bytes */
    int         used;         /* HuMemUsedMemorySizeGet */
    int         blocks;       /* HuMemUsedMemoryBlockGet */
    int         largestFree;  /* HuMemMaxMemorySizeGet */
} Mp6DiagHeap;

int mp6_diag_heap_count(void);
int mp6_diag_heap(int index, Mp6DiagHeap *out); /* 1 = filled */

/* ---------------------------------------------------------------------
 * OS arena heaps -- src/os/arena.c's bump table.
 * ------------------------------------------------------------------- */
typedef struct {
    int                valid;
    const void        *cur;
    const void        *end;
    unsigned long long remaining;
} Mp6DiagArenaHeap;

int mp6_diag_arena_count(void);
int mp6_diag_arena_current(void); /* __OSCurrHeap, or -1 */
int mp6_diag_arena(int index, Mp6DiagArenaHeap *out);

/* ---------------------------------------------------------------------
 * Audio -- src/audio/msm_bridge.c. One snapshot call, taken under the
 * mixer lock; the caller formats after it returns.
 * ------------------------------------------------------------------- */
/* Storage bound only -- it must cover the LARGEST voice-table size the mixer
 * can be configured with (msm_safe.h's MP6_MSM_SFX_VOICES_RETAIL), because
 * the snapshot is a fixed struct. How many entries are actually populated in
 * a given run is Mp6DiagAudio.voiceCount below, which carries the run's live
 * cap; a 16-slot run fills 16 and leaves the rest zeroed. */
#define MP6_DIAG_SFX_VOICE_MAX 32
#define MP6_DIAG_CHAN_MAX       8

typedef struct {
    int      active;
    int      no;        /* runtime handle */
    int      seId;
    int      loop;
    int      keyGroup;
    unsigned wraps;     /* mixer loop-wraps: still sounding with no new play */
    unsigned long long startTick;
} Mp6DiagSfxVoice;

typedef struct {
    int   active;
    int   paused;
    int   loop;
    int   streamId;
    int   fadeAction;   /* 0 none, 1 to-pause, 2 to-stop, 3 to-play */
    int   vol;
    float fadeMul;
} Mp6DiagChan;

typedef struct {
    int voiceCount;      /* the run's LIVE mixer voice-slot count (16 or 32),
                          * clamped to MP6_DIAG_SFX_VOICE_MAX; the number of
                          * `voices[]` entries below that carry meaning */
    int voicesActive;
    int chanCount;       /* MP6_DIAG_CHAN_MAX */
    int chanConfigured;  /* g_chanMax -- how many the .pdt actually declares */
    int chansActive;
    int masterVol;
    int seMasterVol;
    unsigned long keygroupEvents;   /* key-group release CALLS that freed >=1 voice */
    unsigned long keygroupVoices;   /* voices freed by them, cumulative */
    Mp6DiagSfxVoice voices[MP6_DIAG_SFX_VOICE_MAX];
    Mp6DiagChan     chans[MP6_DIAG_CHAN_MAX];
} Mp6DiagAudio;

void mp6_diag_audio_snapshot(Mp6DiagAudio *out);

/* ---------------------------------------------------------------------
 * Board -- src/os/board_runtime.c's live counters (today they feed one
 * one-shot [W01] line each and are otherwise unreadable).
 * ------------------------------------------------------------------- */
int      mp6_diag_board_no(void);
unsigned mp6_diag_board_ticks(void);
unsigned mp6_diag_board_draws(void);

/* Event bus tail: a ring appended where the [EVENT] line is printed, so it
 * can't disagree with the log. */
#define MP6_DIAG_EVENT_TAIL 64

int         mp6_diag_event_tail_count(void);
const char *mp6_diag_event_tail(int back); /* 0 = newest; NULL past the end */

int mp6_diag_event_slot_count(void);
int mp6_diag_event_slot(int index, const char **key, const char **sval,
                        long *nval, unsigned long *count, unsigned long *seq);

/* Scheduler: processcnt next to the coroutine table that bounds it. */
int mp6_diag_process_count(void);  /* HUPROCESS nodes linked right now */
int mp6_diag_process_fibers(void); /* coroutine slots the scheduler has claimed */
int mp6_diag_process_fiber_max(void);

/* omMain's verdict tallies (ran / no objFunc / stat-gated / deleted but
 * listed), always counted; [OM-CENSUS] lines still need MP6_OM_CENSUS. Reports
 * the last complete walk. */
void mp6_diag_om_tallies(int *ran, int *funcNull, int *gated, int *dead);
long mp6_diag_om_passes(void);

/* Unlocked FPS census (frame_interp.c, windowed builds only; guard with
 * MP6_HEADLESS_BUILD). Read these instead of counting again, so the console
 * agrees with [MP6-FI-CENSUS]. Values are cumulative (window-reset fields are
 * noted); clamp negative deltas when computing rates. */
#define MP6_FI_DECL_MAX 16

typedef enum {
    MP6_FI_WALK_NONE,       /* no retained stream */
    MP6_FI_WALK_DEFERRED,   /* sealed, commands have not been examined */
    MP6_FI_WALK_OK,
    MP6_FI_WALK_FAILED,
} Mp6FiWalkStatus;

typedef struct {
    int  active;            /* the capture sink is registered */
    int  declCount;         /* how many decline reasons exist */
    long decl[MP6_FI_DECL_MAX];
    /* idle room seen at the entry admission check (census-window scoped) */
    long long slackMinNs, slackMaxNs, slackSumNs;
    long      slackSamples;
    long long budgetNs;     /* the admission estimator's current value */
    /* replay cost split (census-window scoped) */
    long long costBuildSumNs, costBuildMaxNs;
    long long costPresentSumNs, costPresentMaxNs;
    long      costSamples;
    long      seals, sealWalkFail, sealNoPrev;
    /* cumulative for the process */
    long      statReplays, statSnaps, statSkipped;
    /* the latest sealed stream */
    unsigned  streamBytes, chunkCount;
    unsigned  posCount;      /* recorded keys if deferred, verified matrices if ok */
    Mp6FiWalkStatus walkStatus;
} Mp6FiStats;

void        mp6_fi_stats_get(Mp6FiStats *out);
const char *mp6_fi_decl_name(int index); /* "inactive", "dl-built", "ok", ... */

#ifdef __cplusplus
}
#endif

#endif /* MP6_DIAG_PROBE_H */
