/* MP6 native port -- opt-in msm audio diagnostics: the MP6_AUDIO_LEAKTEST_*
 * stress threads and the MP6_AUDIO_TIMELINE per-tick census, each gated by
 * its own environment variable (or console lever).
 *
 * Part of the msm engine -- see msm_internal.h and msm_bridge.c. */

#include "msm_internal.h"
#include "mp6_host_section.h" /* savestate carve-out -- see msm_bridge.c */

/* A compiled volume program as text, for msmSePlay's log line. */
void mp6_env_program_str(const Mp6MsmSeEnv *env, char *buf, size_t bufSize)
{
    size_t used = 0;
    int i;
    if (bufSize == 0) return;
    buf[0] = '\0';
    for (i = 0; i < (int)env->segCount && i < MP6_MSM_SE_ENV_MAX_SEGS; i++) {
        int n = snprintf(buf + used, bufSize - used, "%s[%ums +%ums %.3f->%.3f]",
                         used ? " " : "", (unsigned)env->seg[i].startMs,
                         (unsigned)env->seg[i].durMs, (double)env->seg[i].from,
                         (double)env->seg[i].to);
        if (n < 0 || (size_t)n >= bufSize - used) break;
        used += (size_t)n;
    }
}

/* =======================================================================
 * Leak-gate stress hook (MP6_AUDIO_LEAKTEST_STREAM=<streamId>, both builds):
 * a background thread loops Play/sleep/Stop/sleep for the whole run, so
 * tools/leakgate.py exercises hundreds of open/close cycles instead of one
 * looping stream. Uses g_mixerLock like every caller. No-op unless set.
 * ======================================================================= */
/* The never-closed thread HANDLE globals live in mp6_host_thread_start
 * (src/host/host_win32.c), which deliberately keeps a never-
 * CloseHandle accounting -- see host.h. Thread procs are plain
 * void(void*). */

static void mp6_leaktest_proc(void *arg)
{
    int streamId = (int)(intptr_t)arg;
    for (;;) {
        int chan = msmStreamPlay(streamId, NULL);
        mp6_host_sleep_ns(150u * 1000000ull); /* was Sleep(150) */
        if (chan >= 0) {
            /* A real, short fade-out (well under the 150ms sleep windows
             * either side, so the fade always completes before this same
             * channel could plausibly be reassigned), not speed=0 -- this
             * stress loop exercises the MP6_FADE_TO_STOP deferred-free
             * path, not just an immediate one. */
            msmStreamStop(chan, 60);
        }
        mp6_host_sleep_ns(150u * 1000000ull); /* was Sleep(150) */
    }
}

/* Analog of the stream stress hook just above -- MP6_AUDIO_LEAKTEST_SE=
 * <seId>, same "background open/close cycle" shape, proving msmSePlay's
 * own decode-buffer allocate + msmSeStop's own free (or, when the selected
 * sample is authored one-shot, the mixer's auto-deactivate-on-finish path)
 * doesn't grow unbounded under repeated real cycles,
 * independent of the pre-existing base-checkout headless RSS noise a
 * plain idle run alone can't distinguish from a real leak. */
static void mp6_se_leaktest_proc(void *arg)
{
    int seId = (int)(intptr_t)arg;
    for (;;) {
        int no = msmSePlay(seId, NULL);
        mp6_host_sleep_ns(150u * 1000000ull); /* was Sleep(150) */
        if (no >= 0) {
            /* Same reasoning as mp6_leaktest_proc's own comment above --
             * exercises the MP6_FADE_TO_STOP deferred-free path, not just
             * an immediate one. */
            msmSeStop(no, 60);
        }
        mp6_host_sleep_ns(150u * 1000000ull); /* was Sleep(150) */
    }
}

/* MP6_AUDIO_LEAKTEST_GRPSWAP="<grpIdx>,..." (e.g. "8,9" = FILESEL/MENU): the
 * same loop for group load / msmSysDelGroupAll, proving a full group unload
 * frees everything. */
static int g_grpSwapIds[8];
static int g_grpSwapIdCount;

static void mp6_grpswap_leaktest_proc(void *arg)
{
    /* Non-NULL staging pointer only -- msmSysLoadGroup never dereferences
     * it (see its own comment), but NULL would no-op the load, exactly as
     * on real hardware. */
    static char s_dummyStaging[16];
    int i;
    (void)arg;
    for (;;) {
        for (i = 0; i < g_grpSwapIdCount; i++) {
            msmSysLoadGroup(g_grpSwapIds[i], s_dummyStaging, FALSE);
            mp6_host_sleep_ns(75u * 1000000ull); /* was Sleep(75) */
            msmSysDelGroupAll();
            mp6_host_sleep_ns(75u * 1000000ull); /* was Sleep(75) */
        }
    }
}

void mp6_grpswap_leaktest_maybe_start(void)
{
    const char *e = getenv("MP6_AUDIO_LEAKTEST_GRPSWAP");
    char buf[128];
    char *tok, *next = NULL;
    size_t n;

    if (!e || !e[0]) return;
    n = strlen(e);
    if (n >= sizeof(buf)) n = sizeof(buf) - 1;
    memcpy(buf, e, n);
    buf[n] = '\0';
    tok = strtok(buf, ",");
    while (tok && g_grpSwapIdCount < (int)(sizeof(g_grpSwapIds) / sizeof(g_grpSwapIds[0]))) {
        next = strtok(NULL, ",");
        g_grpSwapIds[g_grpSwapIdCount++] = atoi(tok);
        tok = next;
    }
    if (g_grpSwapIdCount == 0) return;
    printf("[AUDIO] MP6_AUDIO_LEAKTEST_GRPSWAP=\"%s\" -- test-only: spawning a background group "
           "load/unload stress thread (%d id(s)) for leak-gate verification\n",
           e, g_grpSwapIdCount);
    /* mp6_host_thread_start returns 0 or the OS error code (win32:
     * GetLastError()), keeping this failure line byte-identical. */
    {
        int err = mp6_host_thread_start(mp6_grpswap_leaktest_proc, NULL);
        if (err) {
            fprintf(stderr, "[AUDIO] MP6_AUDIO_LEAKTEST_GRPSWAP: failed to start the stress thread "
                    "(GetLastError=%lu)\n", (unsigned long)err);
        }
    }
}

void mp6_se_leaktest_maybe_start(void)
{
    const char *e = getenv("MP6_AUDIO_LEAKTEST_SE");
    int seId;

    if (!e || !e[0]) return;
    seId = atoi(e);
    printf("[AUDIO] MP6_AUDIO_LEAKTEST_SE=%d -- test-only: spawning a background open/close stress "
           "thread for leak-gate verification\n", seId);
    {
        int err = mp6_host_thread_start(mp6_se_leaktest_proc, (void *)(intptr_t)seId);
        if (err) {
            fprintf(stderr, "[AUDIO] MP6_AUDIO_LEAKTEST_SE: failed to start the stress thread "
                    "(GetLastError=%lu)\n", (unsigned long)err);
        }
    }
}

void mp6_leaktest_maybe_start(void)
{
    const char *e = getenv("MP6_AUDIO_LEAKTEST_STREAM");
    int streamId;

    if (!e || !e[0]) return;
    streamId = atoi(e);
    printf("[AUDIO] MP6_AUDIO_LEAKTEST_STREAM=%d -- test-only: spawning a background open/close stress "
           "thread for leak-gate verification\n", streamId);
    {
        int err = mp6_host_thread_start(mp6_leaktest_proc, (void *)(intptr_t)streamId);
        if (err) {
            fprintf(stderr, "[AUDIO] MP6_AUDIO_LEAKTEST_STREAM: failed to start the stress thread "
                    "(GetLastError=%lu)\n", (unsigned long)err);
        }
    }
}

/* One census pass per GAME tick, on the game thread (MP6_AUDIO_TIMELINE=1).
 * This is the half of the timeline that no game-facing API call can report:
 * a voice that keeps sounding without any new msmSePlay. Snapshot under
 * g_mixerLock, print AFTER unlocking -- printf must never run inside the
 * lock the SDL audio callback needs. */
void mp6_se_timeline_census(void)
{
    static int s_prevNo[MP6_MSM_MAX_SFX_VOICES];
    static int s_prevSeId[MP6_MSM_MAX_SFX_VOICES];
    static uint32_t s_prevWraps[MP6_MSM_MAX_SFX_VOICES];
    static uint64_t s_prevStart[MP6_MSM_MAX_SFX_VOICES];
    int active[MP6_MSM_MAX_SFX_VOICES];
    int no[MP6_MSM_MAX_SFX_VOICES];
    int seId[MP6_MSM_MAX_SFX_VOICES];
    int loop[MP6_MSM_MAX_SFX_VOICES];
    int firstWrap[MP6_MSM_MAX_SFX_VOICES];
    uint32_t wraps[MP6_MSM_MAX_SFX_VOICES];
    uint64_t start[MP6_MSM_MAX_SFX_VOICES];
    /* Storage above is the capacity; both passes below walk the ACTIVE cap.
     * Slots at or above it can never be allocated, so their s_prev* entries
     * stay 0 forever and walking them would only ever print nothing -- but
     * bounding by the cap keeps the retail per-tick cost, and the retail
     * [SETL] stream, exactly what they were. */
    const int cap = mp6_sfx_voice_cap();
    int i;

    mp6_lock();
    for (i = 0; i < cap; i++) {
        MsmSeVoice *v = &g_sfxVoice[i];
        active[i] = v->active;
        no[i]     = v->no;
        seId[i]   = v->seId;
        loop[i]   = v->loop;
        wraps[i]  = v->tlWraps;
        start[i]  = v->tlStartTick;
        firstWrap[i] = 0;
        if (v->active && v->tlWraps > 0 && !v->tlReported) {
            v->tlReported = 1;
            firstWrap[i] = 1;
        }
    }
    mp6_unlock();

    for (i = 0; i < cap; i++) {
        int gone = (s_prevNo[i] != 0 && (!active[i] || no[i] != s_prevNo[i]));
        if (gone) {
            printf("[SETL] end  tick=%llu slot=%d seNo=%d seId=%d age=%llu ticks wraps=%u\n",
                   (unsigned long long)mp6_tick_count, i, s_prevNo[i], s_prevSeId[i],
                   (unsigned long long)(mp6_tick_count - s_prevStart[i]),
                   (unsigned)s_prevWraps[i]);
        }
        if (firstWrap[i]) {
            printf("[SETL] wrap tick=%llu slot=%d seNo=%d seId=%d FIRST mixer loop-wrap "
                   "at age=%llu ticks -- repeating with NO new msmSePlay\n",
                   (unsigned long long)mp6_tick_count, i, no[i], seId[i],
                   (unsigned long long)(mp6_tick_count - start[i]));
        }
        if (active[i] && loop[i]) {
            uint64_t age = mp6_tick_count - start[i];
            if (age > 0 && (age % 120) == 0) {
                printf("[SETL] hold tick=%llu slot=%d seNo=%d seId=%d STILL LOOPING age=%llu "
                       "ticks wraps=%u\n", (unsigned long long)mp6_tick_count, i, no[i],
                       seId[i], (unsigned long long)age, (unsigned)wraps[i]);
            }
        }
        s_prevNo[i]    = active[i] ? no[i] : 0;
        s_prevSeId[i]  = seId[i];
        s_prevWraps[i] = wraps[i];
        s_prevStart[i] = start[i];
    }
    fflush(stdout);
}
