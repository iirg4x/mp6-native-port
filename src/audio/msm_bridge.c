/* Streamed music and sound effects: msmSys* init/pump/groups, msmStream*,
 * msmSe* and the AI family (the generated shims leave these names alone).
 * msmSysSetAux (reverb/delay on the aux buses) and msmSysSetOutputMode are
 * real: see msm_aux.c / mp6_msm_aux.h.
 *
 * sound/MP6_Str.pdt layout (big-endian, MSM_STREAM_HEADER):
 *   0x00            header: version, streamMax, chanMax, sampleFrq, maxBufs,
 *                   streamPackListOfs, adpcmParamOfs, streamPackOfs, sampleOfs
 *   streamPackList  streamMax absolute offsets into the pack region (0 = none)
 *   adpcmParam      32-byte DSP-ADPCM coefficient tables
 *   streamPack      32-byte MSM_STREAM_PACK entries (flag, vol, pan, span,
 *                   aux sends, frq, loop end/start, L/R sub-streams)
 *   samples         ADPCM bytes; each sub-stream's sampleOfs is absolute
 * Loop offsets are GC nibble addresses (>> 1 = byte offset).
 * Flag bit0 is stereo (msmStreamPlay's dispatch tests bit0; every disc pack
 * sets it, so tracks play as hard-panned L/R pairs). Bit1 is loop: the 97 packs
 * with it wrap, the 13 without (jingles, cutscenes) end and report DONE.
 *
 * Simplifications: DVD reads complete synchronously here, so tracks are decoded
 * ahead of the mixer instead of double-buffered. Loops restart ADPCM history
 * (a possible click at the seam). Fade `speed` is taken as milliseconds (call
 * sites pass 1000 and 5); PAUSEIN/PAUSEOUT are reported while a fade runs.
 * Aux sends go to msm_aux.c's buses; span (surround placement) is not
 * mixed, as no output here has a surround channel. One mutex guards channel state between
 * the game thread and the audio callback; decoding happens outside it. */

#include "mp6_build.h"
#include "msm_internal.h"
#include "mp6_dvd_files.h" /* mp6_dvd_prefetch_range: a track start reads both channels */

/* Savestate carve-out; after this TU's headers (see mp6_host_section.h). All
 * four msm_*.c files are carved out. */
#include "mp6_host_section.h"

/* MP6_AUDIO_TIMELINE=1: game-tick-tagged [SETL] play/stop/wrap/end lines, to
 * tell a retriggered SE from one voice looping. Env-gated because wrap counts
 * depend on callback timing, which the savestate replay compare must not see. */

static char g_pdtPath[512];
int g_pdtReady;
int g_streamMax;
int g_chanMax = 4;

static uint32_t *g_packListOfs;   /* [g_streamMax], absolute file offsets (0 = none) */

static uint8_t *g_packBlob;       /* raw bytes [streamPackOfs, sampleOfs) */
static uint32_t g_packBlobBase;   /* == header.streamPackOfs */
static uint32_t g_packBlobSize;
static uint32_t g_pdtFileSize;
static MP6AdpcmCoefTable *g_coef; /* [g_numCoef] */
static int g_numCoef;
int g_masterVol = 127;
MsmChan g_chan[MP6_MSM_MAX_CHAN];
int g_seMasterVol = 127;
/* The player's Music and Sound Effects volumes (Settings > Sound), on top of
 * the game's own. 1.0 leaves the mix unchanged; never part of a savestate. */
static float g_userMusicGain = 1.0f, g_userSfxGain = 1.0f;
MsmSeVoice g_sfxVoice[MP6_MSM_MAX_SFX_VOICES];
int g_seNoCounter = 1;

/* Host configuration, excluded from game-state snapshots. Changes retire
 * removed slots under g_mixerLock without renumbering surviving handles.
 * Atomic because a few range checks read the limit outside the mixer lock;
 * table access still uses the existing mixer lock. */
static _Atomic int g_sfxVoiceCap;

int mp6_sfx_voice_cap(void)
{
    int cap = g_sfxVoiceCap;
    if (cap == 0) {
        cap = mp6_msm_voice_cap_clamp(mp6_enh_sfx_voices());
        g_sfxVoiceCap = cap;
    }
    return cap;
}

Mp6Mutex g_mixerLock;
int g_mixerLockInit;
int g_savestateMixerMuted;

void mp6_lock(void) { mp6_host_mutex_lock(&g_mixerLock); }

void mp6_unlock(void) { mp6_host_mutex_unlock(&g_mixerLock); }

void mp6_pcm_detach(MsmPcmRetirement *retired, int16_t **pcm)
{
    if (*pcm) {
        if (retired->count >= sizeof(retired->pcm) / sizeof(retired->pcm[0])) abort();
        retired->pcm[retired->count++] = *pcm;
        *pcm = NULL;
    }
}

void mp6_pcm_release(MsmPcmRetirement *retired)
{
    for (size_t i = 0; i < retired->count; ++i) free(retired->pcm[i]);
    retired->count = 0;
}

/* Game-thread setting change. Slot identities below the new limit do not
 * move; retire upper slots under the same lock as mixing and allocation. */
void mp6_msm_apply_voice_limit(void)
{
    MsmPcmRetirement pcmRetired = {0};
    const int cap = mp6_msm_voice_cap_clamp(mp6_enh_sfx_voices());
    int i;
    if (!g_mixerLockInit) { g_sfxVoiceCap = cap; return; }
    mp6_lock();
    for (i = cap; i < MP6_MSM_MAX_SFX_VOICES; ++i) {
        mp6_pcm_detach(&pcmRetired, &g_sfxVoice[i].pcm);
        memset(&g_sfxVoice[i], 0, sizeof(g_sfxVoice[i]));
    }
    g_sfxVoiceCap = cap;
    mp6_unlock();
    mp6_pcm_release(&pcmRetired);
}


static int16_t mp6_clamp16(int32_t v)
{
    if (v > 32767) return 32767;
    if (v < -32768) return -32768;
    return (int16_t)v;
}

#ifdef MP6_HEADLESS_BUILD
void mp6_audio_out_init(void) {}
#endif

/* .pdt reads through the game's own DVD API, as src/msm/msmfio.c does; reads
 * complete before returning. */
BOOL msm_audio_file_size(const char *path, uint32_t *sizeOut)
{
    DVDFileInfo fi;
    if (path == NULL || sizeOut == NULL || !DVDOpen((char *)path, &fi)) {
        return FALSE;
    }
    *sizeOut = fi.length;
    DVDClose(&fi);
    return TRUE;
}

static BOOL pdt_read_range(uint32_t offset, uint32_t length, void *dst)
{
    DVDFileInfo fi;
    BOOL ok;

    if (length == 0) return TRUE;
    if (!DVDOpen(g_pdtPath, &fi)) {
        fprintf(stderr, "[AUDIO] msm_bridge: DVDOpen(\"%s\") failed\n", g_pdtPath);
        return FALSE;
    }
    if (dst == NULL || length > (uint32_t)INT_MAX ||
        !mp6_msm_span_valid_u32(fi.length, offset, length)) {
        fprintf(stderr, "[AUDIO] msm_bridge: invalid .pdt read span "
                "(offset=%u length=%u file=%u)\n",
                (unsigned)offset, (unsigned)length, (unsigned)fi.length);
        DVDClose(&fi);
        return FALSE;
    }
    ok = DVDReadPrio(&fi, dst, (s32)length, (s32)offset, 2);
    DVDClose(&fi);
    if (!ok) {
        fprintf(stderr, "[AUDIO] msm_bridge: DVDReadPrio failed (offset=%u length=%u)\n",
                (unsigned)offset, (unsigned)length);
    }
    return ok;
}

BOOL msm_pdt_get_pack(int streamId, PdtPack *out)
{
    uint32_t absOfs, rel;
    const uint8_t *p;

    if (!g_pdtReady) return FALSE;
    if (streamId < 0 || streamId >= g_streamMax) return FALSE;
    absOfs = g_packListOfs[streamId];
    if (absOfs == 0) return FALSE; /* MSM_ERR_REMOVEDID -- no pack defined for this id */
    if (absOfs < g_packBlobBase) return FALSE;
    rel = absOfs - g_packBlobBase;
    if ((uint64_t)rel + 32 > g_packBlobSize) return FALSE; /* defensive: corrupt/out-of-range offset */
    p = g_packBlob + rel;

    out->flag = p[0];
    out->vol  = (int8_t)p[1];
    out->pan  = (int8_t)p[2];
    out->span = (int8_t)p[3];
    out->auxA = (int8_t)p[4];
    out->auxB = (int8_t)p[5];
    out->frq  = (uint16_t)be16(p + 6);
    {
        uint32_t loopOfsEnd = be32(p + 8);
        uint32_t loopOfsStart = be32(p + 12);
        out->loopEndByte = (loopOfsEnd >> 1) & ~0x1Fu;
        out->loopStartByte = (loopOfsStart >> 1) & ~0x7u;
    }
    out->subSampleOfs[0] = be32(p + 16);
    out->subCoefIdx[0]   = (int16_t)be16(p + 20);
    out->subSampleOfs[1] = be32(p + 24);
    out->subCoefIdx[1]   = (int16_t)be16(p + 28);
    return TRUE;
}

/* Returns ADPCM frames (8 bytes = 14 PCM samples); callers multiply by 14 for
 * sample counts. */
uint32_t msm_pdt_pack_frame_count(const PdtPack *pack)
{
    return pack->loopEndByte / 8;
}

/* Streamed decode: msmStreamPlay decoded a whole track on the game thread
 * (11-17 ms per start on PC, more on phones). Now it decodes the first
 * MP6_STREAM_HEAD_SECONDS and the rest in MP6_STREAM_STEP_SECONDS slices, one
 * per tick from msmSysRegularProc, about 60x ahead of playback, carrying the
 * decoder history, so the PCM is identical. The mixer reads only below
 * decodedFrames (published under g_mixerLock); a read past it plays silence and
 * is reported. Headless and savestate replays decode whole tracks.
 * Game-thread fields. */
#define MP6_STREAM_HEAD_SECONDS 2u
#define MP6_STREAM_STEP_SECONDS 1u

typedef struct {
    int16_t *pcm;               /* the channel buffer being filled; NULL = idle */
    uint32_t nextFrame;         /* next ADPCM frame to decode (14 PCM frames each) */
    uint32_t prefetchedFrame;   /* ADPCM frames asked of the disc layer ahead (msm_stream_job_read_ahead) */
    uint32_t adpcmFrames;
    uint32_t framesPerSecond;   /* ADPCM frames per second of audio */
    uint32_t sampleOfs[2];
    int16_t coefIdx[2];
    int stereo;
    MP6AdpcmState state[2];
} MsmStreamJob;

static MsmStreamJob g_streamJobs[MP6_MSM_MAX_CHAN];

static int mp6_stream_sync_decode(void)
{
#ifdef MP6_HEADLESS_BUILD
    return 1; /* the headless WAV drain renders faster than real time */
#else
    return 0;
#endif
}

/* Validates one sub-stream's whole ADPCM span before any of it is decoded. */
static s32 msm_substream_check(uint32_t sampleOfs, int16_t coefIdx, uint32_t numFrames)
{
    if (numFrames == 0 ||
        numFrames > UINT32_MAX / 8 ||
        !mp6_msm_decode_budget_valid((uint64_t)numFrames * 14u, 4u) ||
        !mp6_msm_span_valid_u32(g_pdtFileSize, sampleOfs, numFrames * 8)) {
        fprintf(stderr, "[AUDIO] msm_bridge: invalid ADPCM sample span "
                "(offset=%u frames=%u file=%u)\n",
                (unsigned)sampleOfs, (unsigned)numFrames, (unsigned)g_pdtFileSize);
        return MSM_ERR_INVALIDFILE;
    }
    if (coefIdx < 0 || coefIdx >= g_numCoef) {
        fprintf(stderr, "[AUDIO] msm_bridge: adpcmParamIdx %d out of range "
                "(have %d coefficient tables)\n", (int)coefIdx, g_numCoef);
        return MSM_ERR_INVALIDFILE;
    }
    return 0;
}

/* Decodes up to `count` more ADPCM frames of `job` into its interleaved
 * stereo buffer `pcm` (a mono stream fills both sides). */
static s32 msm_stream_job_decode(MsmStreamJob *job, int16_t *pcm, uint32_t count)
{
    uint32_t n = job->adpcmFrames - job->nextFrame;
    uint8_t *raw;
    int16_t *mono[2] = {NULL, NULL};
    int16_t *dst;
    uint32_t f;
    int s;
    s32 result = 0;

    if (count < n) n = count;
    if (n == 0) return 0;
    raw = (uint8_t *)malloc((size_t)n * 8);
    mono[0] = (int16_t *)malloc((size_t)n * 14 * sizeof(int16_t));
    if (job->stereo) mono[1] = (int16_t *)malloc((size_t)n * 14 * sizeof(int16_t));
    if (!raw || !mono[0] || (job->stereo && !mono[1])) {
        fprintf(stderr, "[AUDIO] msm_bridge: out of memory decoding %u ADPCM frames\n", (unsigned)n);
        result = MSM_ERR_OUTOFMEM;
        goto done;
    }
    for (s = 0; s <= job->stereo; s++) {
        if (!pdt_read_range(job->sampleOfs[s] + job->nextFrame * 8, n * 8, raw)) {
            result = MSM_ERR_READFAIL;
            goto done;
        }
        mp6_dspadpcm_decode(raw, n, &g_coef[job->coefIdx[s]], &job->state[s], mono[s]);
    }
    dst = pcm + (size_t)job->nextFrame * 14 * MP6_MSM_OUT_CHANNELS;
    for (f = 0; f < n * 14; f++) {
        dst[f * 2 + 0] = mono[0][f];
        dst[f * 2 + 1] = job->stereo ? mono[1][f] : mono[0][f];
    }
    job->nextFrame += n;
done:
    free(raw);
    free(mono[0]);
    free(mono[1]);
    return result;
}

/* A track's slices read new parts of MP6_Str.pdt every second, a fresh
 * disc read each time the track has not played lately (4-6 ms on a PC's
 * disk). Keep the next MP6_STREAM_READ_AHEAD_SECONDS of both channels
 * fetched ahead of the decoder. */
#define MP6_STREAM_READ_AHEAD_SECONDS 4u

static void msm_stream_job_read_ahead(MsmStreamJob *job)
{
    uint32_t want = job->nextFrame + job->framesPerSecond * MP6_STREAM_READ_AHEAD_SECONDS;
    uint32_t from = job->prefetchedFrame > job->nextFrame ? job->prefetchedFrame : job->nextFrame;
    int s;
    if (want > job->adpcmFrames) want = job->adpcmFrames;
    if (from >= want || want - from < job->framesPerSecond) return; /* a second at a time */
    for (s = 0; s <= job->stereo; s++) {
        mp6_dvd_prefetch_range(g_pdtPath, job->sampleOfs[s] + from * 8, (want - from) * 8);
    }
    job->prefetchedFrame = want;
}

/* Game thread, once per tick: decode the next slice of every playing track. */
void mp6_msm_stream_decode_ahead(void)
{
    int ch;
    for (ch = 0; ch < g_chanMax && ch < MP6_MSM_MAX_CHAN; ch++) {
        MsmStreamJob *job = &g_streamJobs[ch];
        s32 result;
        uint64_t traceStart;
        if (!job->pcm) continue;
        if (g_chan[ch].pcm != job->pcm) { /* stopped or replaced: the buffer is not ours */
            job->pcm = NULL;
            continue;
        }
        traceStart = mp6_load_trace_begin();
        result = msm_stream_job_decode(job, job->pcm, job->framesPerSecond * MP6_STREAM_STEP_SECONDS);
        mp6_load_trace_end(traceStart, MP6_LOAD_STREAM, 0);
        if (result == 0) msm_stream_job_read_ahead(job);
        if (result != 0) {
            fprintf(stderr, "[AUDIO] msm_bridge: chan %d stream decode stopped at ADPCM frame %u "
                    "(result %d); the rest of the track stays silent\n",
                    ch, (unsigned)job->nextFrame, (int)result);
        }
        mp6_lock();
        g_chan[ch].decodedFrames = job->nextFrame * 14;
        mp6_unlock();
        if (result != 0 || job->nextFrame >= job->adpcmFrames) job->pcm = NULL;
    }
}

/* Decode the rest of `ch`'s track now (savestate replay seeks into it). */
void mp6_msm_stream_finish_decode(int ch)
{
    MsmStreamJob *job;
    if (ch < 0 || ch >= MP6_MSM_MAX_CHAN) return;
    job = &g_streamJobs[ch];
    if (!job->pcm || g_chan[ch].pcm != job->pcm) {
        job->pcm = NULL;
        return;
    }
    (void)msm_stream_job_decode(job, job->pcm, job->adpcmFrames);
    mp6_lock();
    g_chan[ch].decodedFrames = job->nextFrame * 14;
    mp6_unlock();
    job->pcm = NULL;
}

/* msmSysInit parses the .pdt directory, starts the audio backend and parses
 * the .msm group bank (msm_bank.c). It always returns success: HuAudInit hangs
 * on a negative result, and "menus work, no music" beats a silent hang. The
 * failure is still logged loudly. */
s32 msmSysCheckInit(void)
{
    /* msmSysInit intentionally succeeds in silent/degraded mode, but once it
     * has established the mixer locks the subsystem is installed and reset
     * callers must mute it.  This flag is monotonic after single-threaded
     * boot, so no lock is needed for the reset-time read. */
    return g_mixerLockInit ? TRUE : FALSE;
}

s32 msmSysInit(MSM_INIT *init, MSM_ARAM *aram)
{
    uint8_t hdrBuf[32];
    uint32_t version, chanMaxU, sampleFrq, maxBufs;
    uint32_t packListOfs, adpcmOfs, packOfs, sampOfs;
    uint32_t packListBytes, coefBytes, packBytes;

    (void)aram;

    if (!g_mixerLockInit) {
        mp6_host_mutex_init(&g_mixerLock);
        mp6_host_mutex_init(&g_grpLock); /* see g_grpLock's own comment */
        g_mixerLockInit = 1;
    }
    /* Initialize the mixer limit before starting the first callback. */
    (void)mp6_sfx_voice_cap();

    g_pdtReady = 0;
    g_pdtFileSize = 0;
    memset(g_chan, 0, sizeof(g_chan));
    g_masterVol = 127;

    if (!init->pdtPath) {
        printf("[AUDIO] msmSysInit: no pdtPath given -- streaming stays silent\n");
        return 0;
    }
    {
        size_t n = strlen(init->pdtPath);
        if (n >= sizeof(g_pdtPath)) {
            fprintf(stderr, "[AUDIO] msmSysInit: pdtPath too long (%zu bytes) -- streaming stays silent\n", n);
            return 0;
        }
        memcpy(g_pdtPath, init->pdtPath, n + 1);
    }

    if (!msm_audio_file_size(g_pdtPath, &g_pdtFileSize) || g_pdtFileSize < sizeof(hdrBuf)) {
        fprintf(stderr, "[AUDIO] msmSysInit: .pdt is missing or shorter than its header -- "
                "streaming stays silent\n");
        return 0;
    }

    if (!pdt_read_range(0, sizeof(hdrBuf), hdrBuf)) {
        printf("[AUDIO] msmSysInit: couldn't read the .pdt header -- streaming stays silent\n");
        return 0;
    }
    version   = be16(hdrBuf + 0);
    g_streamMax = (int)be16(hdrBuf + 2);
    chanMaxU  = be32(hdrBuf + 4);
    sampleFrq = be32(hdrBuf + 8);
    maxBufs   = be32(hdrBuf + 12);
    packListOfs = be32(hdrBuf + 16);
    adpcmOfs    = be32(hdrBuf + 20);
    packOfs     = be32(hdrBuf + 24);
    sampOfs     = be32(hdrBuf + 28);


    if (version != MSM_PDT_FILE_VERSION_LOCAL) {
        fprintf(stderr, "[AUDIO] msmSysInit: unexpected .pdt version %u (expected %u) -- streaming "
                "stays silent\n", (unsigned)version, (unsigned)MSM_PDT_FILE_VERSION_LOCAL);
        return 0;
    }
    if (g_streamMax <= 0 || packListOfs < sizeof(hdrBuf) ||
        packOfs < adpcmOfs || sampOfs < packOfs || adpcmOfs < packListOfs ||
        sampOfs > g_pdtFileSize) {
        fprintf(stderr, "[AUDIO] msmSysInit: implausible .pdt header offsets -- streaming stays silent\n");
        return 0;
    }

    g_chanMax = (int)chanMaxU;
    if (g_chanMax <= 0) g_chanMax = 1;
    if (g_chanMax > MP6_MSM_MAX_CHAN) g_chanMax = MP6_MSM_MAX_CHAN;

    packListBytes = adpcmOfs - packListOfs;
    coefBytes = packOfs - adpcmOfs;
    packBytes = sampOfs - packOfs;
    if ((uint64_t)g_streamMax * 4u > packListBytes ||
        coefBytes == 0 || (coefBytes % 32) != 0 || coefBytes > (uint32_t)INT_MAX ||
        packBytes < 32 || packBytes > (uint32_t)INT_MAX ||
        !mp6_msm_span_valid_u32(g_pdtFileSize, packListOfs, packListBytes) ||
        !mp6_msm_span_valid_u32(g_pdtFileSize, adpcmOfs, coefBytes) ||
        !mp6_msm_span_valid_u32(g_pdtFileSize, packOfs, packBytes)) {
        fprintf(stderr, "[AUDIO] msmSysInit: malformed .pdt table spans "
                "(file=%u list=%#x+%#x streams=%d coef=%#x+%#x pack=%#x+%#x) -- "
                "streaming stays silent\n", (unsigned)g_pdtFileSize,
                (unsigned)packListOfs, (unsigned)packListBytes, g_streamMax,
                (unsigned)adpcmOfs, (unsigned)coefBytes,
                (unsigned)packOfs, (unsigned)packBytes);
        return 0;
    }

    free(g_packListOfs); g_packListOfs = NULL;
    free(g_packBlob); g_packBlob = NULL;
    free(g_coef); g_coef = NULL;
    g_numCoef = (int)(coefBytes / 32);

    g_packListOfs = (uint32_t *)malloc((size_t)g_streamMax * sizeof(uint32_t));
    g_packBlob = (uint8_t *)malloc(packBytes);
    g_coef = (MP6AdpcmCoefTable *)malloc((size_t)g_numCoef * sizeof(MP6AdpcmCoefTable));
    g_packBlobBase = packOfs;
    g_packBlobSize = packBytes;

    if (!g_packListOfs || !g_packBlob || (g_numCoef > 0 && !g_coef)) {
        fprintf(stderr, "[AUDIO] msmSysInit: out of memory reading .pdt tables -- streaming stays silent\n");
        free(g_packListOfs); g_packListOfs = NULL;
        free(g_packBlob); g_packBlob = NULL;
        free(g_coef); g_coef = NULL;
        return 0;
    }

    {
        uint32_t listReadBytes = (uint32_t)g_streamMax * 4u;
        uint8_t *rawList = (uint8_t *)malloc(listReadBytes);
        uint8_t *rawCoef = (uint8_t *)malloc((size_t)g_numCoef * 32);
        BOOL ok = (rawList != NULL) && (rawCoef != NULL || g_numCoef == 0);

        if (ok) ok = pdt_read_range(packListOfs, listReadBytes, rawList);
        if (ok && g_numCoef > 0) ok = pdt_read_range(adpcmOfs, (uint32_t)g_numCoef * 32, rawCoef);
        if (ok) ok = pdt_read_range(packOfs, packBytes, g_packBlob);

        if (ok) {
            int i;
            for (i = 0; i < g_streamMax; i++) {
                g_packListOfs[i] = be32(rawList + (size_t)i * 4);
            }
            for (i = 0; i < g_numCoef; i++) {
                int p;
                for (p = 0; p < 8; p++) {
                    g_coef[i].coef[p][0] = (int16_t)be16(rawCoef + (size_t)i * 32 + (size_t)p * 4 + 0);
                    g_coef[i].coef[p][1] = (int16_t)be16(rawCoef + (size_t)i * 32 + (size_t)p * 4 + 2);
                }
            }
            g_pdtReady = 1; /* enables msm_pdt_get_pack for the validation pass below */
            for (i = 0; i < g_streamMax; i++) {
                PdtPack check;
                uint32_t bytes;
                int channels, ch;
                if (g_packListOfs[i] == 0) continue; /* authored removed ID */
                if (!msm_pdt_get_pack(i, &check)) {
                    fprintf(stderr, "[AUDIO] msmSysInit: stream %d has an invalid pack offset\n", i);
                    g_pdtReady = 0;
                    break;
                }
                bytes = check.loopEndByte;
                channels = (check.flag & MP6_PACK_FLAG_STEREO) ? 2 : 1;
                if (bytes == 0 || ((check.flag & MP6_PACK_FLAG_LOOP) &&
                                   check.loopStartByte >= check.loopEndByte)) {
                    fprintf(stderr, "[AUDIO] msmSysInit: stream %d has invalid loop bounds\n", i);
                    g_pdtReady = 0;
                    break;
                }
                for (ch = 0; ch < channels; ch++) {
                    if (check.subCoefIdx[ch] < 0 || check.subCoefIdx[ch] >= g_numCoef ||
                        check.subSampleOfs[ch] < sampOfs ||
                        !mp6_msm_span_valid_u32(g_pdtFileSize, check.subSampleOfs[ch], bytes)) {
                        fprintf(stderr, "[AUDIO] msmSysInit: stream %d channel %d has an "
                                "invalid sample/coefficient span\n", i, ch);
                        g_pdtReady = 0;
                        break;
                    }
                }
                if (!g_pdtReady) break;
            }
            if (g_pdtReady) {
            } else {
                free(g_packListOfs); g_packListOfs = NULL;
                free(g_packBlob); g_packBlob = NULL;
                free(g_coef); g_coef = NULL;
                g_numCoef = 0;
            }
        } else {
            fprintf(stderr, "[AUDIO] msmSysInit: failed reading .pdt tables -- streaming stays silent\n");
        }
        free(rawList);
        free(rawCoef);
    }


    /* Parse the SEPARATE MP6_SND.msm SFX bank (see this file's own big
     * SFX header comment above msm_se_bank_init). Never blocks boot --
     * see that function's own header comment. */
    msm_se_bank_init(init->msmPath);
    /* msmSysInit's last steps: the file's aux presets (msm_se_bank_init) and
     * the console's sound mode. */
    msmSysSetOutputMode(OSGetSoundMode() == 0 ? SND_OUTPUTMODE_MONO : SND_OUTPUTMODE_STEREO);

    mp6_audio_out_init();

    return 0;
}


static _Atomic int g_pcmRetired;

void mp6_msm_collect_finished(void)
{
    MsmPcmRetirement retired = {0};
    int i;
    if (!g_mixerLockInit || !atomic_exchange(&g_pcmRetired, 0)) return;
    mp6_lock();
    for (i = 0; i < g_chanMax; ++i) {
        if (!g_chan[i].active && g_chan[i].pcm) {
            mp6_pcm_detach(&retired, &g_chan[i].pcm);
        }
    }
    for (i = 0; i < MP6_MSM_MAX_SFX_VOICES; ++i) {
        if (!g_sfxVoice[i].active && g_sfxVoice[i].pcm) {
            mp6_pcm_detach(&retired, &g_sfxVoice[i].pcm);
        }
    }
    mp6_unlock();
    mp6_pcm_release(&retired);
}

void msmSysRegularProc(void)
{
    /* msmSePeriodicProc + s3dHandle for continuous emitters: one frame of
     * start fade, the volume/pan/Doppler from this frame's move, then the
     * move is used up (msmSePeriodicProc zeroes emiDir every retrace). */
    if (g_mixerLockInit) {
        int i, cap;
        mp6_lock();
        cap = mp6_sfx_voice_cap();
        for (i = 0; i < cap; i++) {
            if (g_sfxVoice[i].active && g_sfxVoice[i].emitCont) mp6_se_emitter_update(&g_sfxVoice[i], 1);
        }
        mp6_unlock();
    }
    mp6_msm_collect_finished();
    mp6_msm_stream_decode_ahead();
    msm_se_pool_fill();
    msm_se_decode_ahead();
}

/* =======================================================================
 * The shared mixer (msm_mixer.h) -- see this file's header comment for
 * the full design. Called either by the --headless pump above or by
 * audio_out_sdl.c's real SDL callback; never both in the same build.
 * ======================================================================= */
/* msmsys.c's msmSysSetAux: free the installed effects, pick each bus's
 * preset (negative keeps it, a NULL bus stays off) and prepare them. */
s32 msmSysSetAux(s32 auxA, s32 auxB)
{
    int rc;
    if (!g_mixerLockInit) return 0;
    mp6_lock();
    rc = mp6_msm_aux_select((int)auxA, (int)auxB);
    mp6_unlock();
    return rc ? MSM_ERR_INVALID_AUXPARAM : 0;
}

/* msmsys.c's msmSysSetOutputMode: Surround falls back to Stereo (and
 * reports it) only when the file has no surround flag; OSSetSoundMode keeps
 * the console preference. MP6_SND.msm's surroundF is 2, so all three modes
 * are accepted. */
BOOL msmSysSetOutputMode(SND_OUTPUTMODE mode)
{
    int out = MP6_MSM_OUTPUT_STEREO;
    BOOL unavailable = FALSE;
    switch (mode) {
    case SND_OUTPUTMODE_MONO: out = MP6_MSM_OUTPUT_MONO; break;
    case SND_OUTPUTMODE_SURROUND:
        if (g_msmSurroundF != 0) out = MP6_MSM_OUTPUT_SURROUND;
        else unavailable = TRUE;
        break;
    default: break;
    }
    if (g_mixerLockInit) mp6_lock();
    mp6_msm_set_output_mode(out);
    if (g_mixerLockInit) mp6_unlock();
    OSSetSoundMode(mode != SND_OUTPUTMODE_MONO ? OS_SOUND_MODE_STEREO : OS_SOUND_MODE_MONO);
    return unavailable;
}

void mp6_msm_set_user_gains(float music, float sfx)
{
    g_userMusicGain = music < 0.0f ? 0.0f : music > 1.0f ? 1.0f : music;
    g_userSfxGain = sfx < 0.0f ? 0.0f : sfx > 1.0f ? 1.0f : sfx;
}

/* What the voices send to the aux buses in one render call (mp6_msm_aux.h);
 * longer calls split themselves. Audio thread only, under the mixer lock. */
#define MP6_MSM_RENDER_MAX 2048
static int32_t g_auxSend[MP6_MSM_AUX_BUSES][MP6_MSM_RENDER_MAX * MP6_MSM_OUT_CHANNELS];

void mp6_msm_render(int16_t *out, uint32_t frames)
{
    int i;
    int voiceCap;
    uint32_t f;
    int sendA, sendB;
    int32_t *sends[MP6_MSM_AUX_BUSES];

    if (frames > MP6_MSM_RENDER_MAX) {
        mp6_msm_render(out, MP6_MSM_RENDER_MAX);
        mp6_msm_render(out + MP6_MSM_RENDER_MAX * MP6_MSM_OUT_CHANNELS, frames - MP6_MSM_RENDER_MAX);
        return;
    }
    memset(out, 0, (size_t)frames * MP6_MSM_OUT_CHANNELS * sizeof(int16_t));

    /* The SDL callback is normally started only after msmSysInit, but keep
     * this public mixer seam fail-safe if a host backend probes it earlier.
     * Mp6Mutex zero storage is explicitly not an initialized mutex. */
    if (!g_mixerLockInit) {
        return;
    }

    mp6_lock();
    if (g_savestateMixerMuted) {
        mp6_unlock();
        return;
    }
    sendA = mp6_msm_aux_active(0);
    sendB = mp6_msm_aux_active(1);
    sends[0] = sendA ? g_auxSend[0] : NULL;
    sends[1] = sendB ? g_auxSend[1] : NULL;
    if (sendA) memset(g_auxSend[0], 0, (size_t)frames * MP6_MSM_OUT_CHANNELS * sizeof(int32_t));
    if (sendB) memset(g_auxSend[1], 0, (size_t)frames * MP6_MSM_OUT_CHANNELS * sizeof(int32_t));
    for (i = 0; i < g_chanMax; i++) {
        MsmChan *c = &g_chan[i];
        float gain, auxGainA, auxGainB;

        /* A channel mid-fade is NEVER `paused` (see msmStreamPause/
         * PauseAll below -- `paused` only ever flips to 1 once a
         * MP6_FADE_TO_PAUSE ramp actually completes, and flips to 0 the
         * instant a MP6_FADE_TO_PLAY ramp starts, not once IT completes)
         * -- so this skip condition needs no fade-awareness of its own,
         * it already does the right thing either way. */
        if (!c->active || c->paused || !c->pcm || c->totalFrames == 0) continue;
        gain = (c->baseVol / 127.0f) * (c->vol / 127.0f) * (g_masterVol / 127.0f) * g_userMusicGain;
        /* Sends follow the channel's volume and fade, like MusyX's. */
        auxGainA = sendA ? gain * (c->auxA / 127.0f) : 0.0f;
        auxGainB = sendB ? gain * (c->auxB / 127.0f) : 0.0f;

        for (f = 0; f < frames; f++) {
            uint32_t idx = (uint32_t)(c->posFrac >> 16);
            int32_t l, r;

            if (idx >= c->totalFrames) {
                if (!mp6_msm_resolve_end_q16(&c->posFrac, c->loop,
                                             c->loopStartFrame, c->totalFrames)) {
                    c->active = 0;
                    g_pcmRetired = 1;
                    c->fadeAction = MP6_FADE_NONE;
                    c->fadeStep = 0.0f;
                    break;
                }
                idx = (uint32_t)(c->posFrac >> 16);
            }
            if (idx < c->decodedFrames) {
                l = c->pcm[idx * MP6_MSM_OUT_CHANNELS + 0];
                r = c->pcm[idx * MP6_MSM_OUT_CHANNELS + 1];
            } else { /* not decoded yet: see "Streamed music decode" */
                l = r = 0;
            }
            out[f * MP6_MSM_OUT_CHANNELS + 0] = mp6_clamp16(out[f * MP6_MSM_OUT_CHANNELS + 0] + (int32_t)(l * gain * c->fadeMul));
            out[f * MP6_MSM_OUT_CHANNELS + 1] = mp6_clamp16(out[f * MP6_MSM_OUT_CHANNELS + 1] + (int32_t)(r * gain * c->fadeMul));
            if (auxGainA != 0.0f) {
                g_auxSend[0][f * 2 + 0] += (int32_t)(l * auxGainA * c->fadeMul);
                g_auxSend[0][f * 2 + 1] += (int32_t)(r * auxGainA * c->fadeMul);
            }
            if (auxGainB != 0.0f) {
                g_auxSend[1][f * 2 + 0] += (int32_t)(l * auxGainB * c->fadeMul);
                g_auxSend[1][f * 2 + 1] += (int32_t)(r * auxGainB * c->fadeMul);
            }
            c->posFrac += c->stepFrac;

            /* Fade-envelope ramp -- one linear step per OUTPUT frame,
             * sample-accurate (not a per-callback-chunk step), matching
             * this file's own header comment ("apply them in the mixer
             * ramp"). See the MP6_FADE_* enum's own comment for what each
             * action does on completion. */
            if (c->fadeAction != MP6_FADE_NONE) {
                c->fadeMul += c->fadeStep;
                if (c->fadeStep < 0.0f && c->fadeMul <= 0.0f) {
                    c->fadeMul = 0.0f;
                    if (c->fadeAction == MP6_FADE_TO_STOP) {
                        c->active = 0;
                        g_pcmRetired = 1;
                        c->fadeAction = MP6_FADE_NONE;
                        c->fadeStep = 0.0f;
                        break; /* inactive PCM is reclaimed on the game thread */
                    }
                    /* MP6_FADE_TO_PAUSE completed. */
                    c->paused = 1;
                    c->fadeAction = MP6_FADE_NONE;
                    c->fadeStep = 0.0f;
                } else if (c->fadeStep > 0.0f && c->fadeMul >= 1.0f) {
                    c->fadeMul = 1.0f;
                    c->fadeAction = MP6_FADE_NONE; /* MP6_FADE_TO_PLAY completed */
                    c->fadeStep = 0.0f;
                }
            }
        }
    }

    /* SFX voices -- same shape as the BGM channel loop above, with a MONO
     * source dual-panned into stereo via gainL/gainR. Authored loop bounds
     * wrap in Q16.16; one-shot samples deactivate at their exact length.
     *
     * The bound is read ONCE into a local: this is the audio callback's own
     * inner loop. The mixer lock keeps the cap stable for this callback.
     * At 16 this walks exactly the retail slots. */
    voiceCap = mp6_sfx_voice_cap();
    for (i = 0; i < voiceCap; i++) {
        MsmSeVoice *v = &g_sfxVoice[i];
        float gain;
        float sendScaleA, sendScaleB;
        float targetL = 0.0f, targetR = 0.0f;
        uint32_t step;

        if (!v->active || v->paused || !v->pcm || v->totalFrames == 0) continue;
        gain = (v->baseVol / 127.0f) * (v->vol / 127.0f) * (g_seMasterVol / 127.0f) * g_userSfxGain;
        /* 3D emitters (mp6_msm_3d.h): the Doppler controller scales the pitch
         * (synth.c: cpitch * doppler >> 13), and the listener-driven gain
         * moves are slewed (at most full scale per 60 Hz frame) as the DSP's
         * own per-block volume ramps smooth them. Other voices keep the exact
         * arithmetic they had. */
        step = v->stepFrac;
        if (v->emit3d) {
            if (v->doppler14 != 8192u) step = (uint32_t)(((uint64_t)v->stepFrac * v->doppler14) >> 13);
            targetL = v->gainL * v->spGain;
            targetR = v->gainR * v->spGain;
        }
        sendScaleA = sendA ? v->auxA / 127.0f : 0.0f;
        sendScaleB = sendB ? v->auxB / 127.0f : 0.0f;

        for (f = 0; f < frames; f++) {
            uint32_t idx = (uint32_t)(v->posFrac >> 16);
            int32_t s, l, r;
            float fadedGain;

            if (idx >= (v->loop ? v->loopEndFrame : v->totalFrames)) {
                if (!mp6_msm_resolve_end_q16(&v->posFrac, v->loop,
                                             v->loopStartFrame, v->loopEndFrame)) {
                    v->active = 0;
                    g_pcmRetired = 1;
                    v->fadeAction = MP6_FADE_NONE;
                    v->fadeStep = 0.0f;
                    break;
                }
                idx = (uint32_t)(v->posFrac >> 16);
            }
            fadedGain = gain * v->fadeMul;
            /* THE MACRO'S AUTHORED VOLUME ENVELOPE. Guarded on segCount, not
             * folded in unconditionally: a voice with no modellable envelope
             * must not even acquire an extra multiply, so its samples stay
             * bit-identical to the pre-envelope build. `idx` is this voice's
             * position in its own native-rate frames, which is exactly the
             * clock mp6_msm_env_plan resolved the program onto. */
            if (v->envPlan.segCount != 0) {
                fadedGain *= mp6_msm_env_mul(&v->envPlan, (uint64_t)idx);
            }
            s = v->pcm[idx];
            if (v->emit3d) {
                const float slew = 60.0f / (float)MP6_MSM_OUT_RATE;
                float dl = targetL - v->curL, dr = targetR - v->curR;
                v->curL += dl > slew ? slew : (dl < -slew ? -slew : dl);
                v->curR += dr > slew ? slew : (dr < -slew ? -slew : dr);
                l = (int32_t)(s * fadedGain * v->curL);
                r = (int32_t)(s * fadedGain * v->curR);
            } else {
                l = (int32_t)(s * fadedGain * v->gainL);
                r = (int32_t)(s * fadedGain * v->gainR);
            }
            out[f * MP6_MSM_OUT_CHANNELS + 0] = mp6_clamp16(out[f * MP6_MSM_OUT_CHANNELS + 0] + l);
            out[f * MP6_MSM_OUT_CHANNELS + 1] = mp6_clamp16(out[f * MP6_MSM_OUT_CHANNELS + 1] + r);
            /* Post-fader, panned sends (the aux buses are stereo too). */
            if (sendScaleA != 0.0f) {
                g_auxSend[0][f * 2 + 0] += (int32_t)(l * sendScaleA);
                g_auxSend[0][f * 2 + 1] += (int32_t)(r * sendScaleA);
            }
            if (sendScaleB != 0.0f) {
                g_auxSend[1][f * 2 + 0] += (int32_t)(l * sendScaleB);
                g_auxSend[1][f * 2 + 1] += (int32_t)(r * sendScaleB);
            }
            v->posFrac += step;

            /* Fade envelope -- same shape as the BGM loop above, see that
             * loop's own comment and the MP6_FADE_* enum. */
            if (v->fadeAction != MP6_FADE_NONE) {
                v->fadeMul += v->fadeStep;
                if (v->fadeStep < 0.0f && v->fadeMul <= 0.0f) {
                    v->fadeMul = 0.0f;
                    if (v->fadeAction == MP6_FADE_TO_STOP) {
                        v->active = 0;
                        g_pcmRetired = 1;
                        v->fadeAction = MP6_FADE_NONE;
                        v->fadeStep = 0.0f;
                        break;
                    }
                    v->paused = 1;
                    v->fadeAction = MP6_FADE_NONE;
                    v->fadeStep = 0.0f;
                } else if (v->fadeStep > 0.0f && v->fadeMul >= 1.0f) {
                    v->fadeMul = 1.0f;
                    v->fadeAction = MP6_FADE_NONE;
                    v->fadeStep = 0.0f;
                }
            }
        }
    }
    /* The effects' return, a block behind, as the DSP mixed it. */
    mp6_msm_aux_mix(sends, out, frames);
    /* Mono centres every voice: with the linear pan law that is (L + R) / 2. */
    if (mp6_msm_output_mode() == MP6_MSM_OUTPUT_MONO) {
        for (f = 0; f < frames; f++) {
            int32_t m = ((int32_t)out[f * 2] + out[f * 2 + 1]) / 2;
            out[f * 2] = out[f * 2 + 1] = (int16_t)m;
        }
    }
    mp6_unlock();

}

/* =======================================================================
 * msmStreamPlay / Stop / Pause / PauseAll / SetParam / GetStatus / StopAll /
 * SetMasterVolume -- the game-facing stream control API (game/audio.c's
 * HuAudSStream*, HuAudBGM*, HuAudJingle* wrappers).
 * ======================================================================= */
int msmStreamPlay(int streamId, MSM_STREAMPARAM *streamParam)
{
    MsmPcmRetirement retired = {0};
    PdtPack pack;
    int chan;
    int stereo;
    uint32_t frames;
    int16_t *interleaved;
    MsmStreamJob job;
    int vol;
    int startPaused;
    uint64_t traceStart = 0;
    s32 decodeResult;
    uint32_t loopStartFrame;


    if (!g_pdtReady) {
        printf("[AUDIO] msmStreamPlay: no .pdt loaded on this checkout -- returning MSM_ERR_OPENFAIL\n");
        return MSM_ERR_OPENFAIL;
    }
    if (streamId < 0 || streamId >= g_streamMax) return MSM_ERR_INVALIDID;
    if (!msm_pdt_get_pack(streamId, &pack)) return MSM_ERR_REMOVEDID;

    if (streamParam && (streamParam->flag & MSM_STREAMPARAM_CHAN)) {
        chan = streamParam->chan;
        if (chan < 0 || chan >= g_chanMax) return MP6_MSM_ERR_CHANLIMIT;
    } else {
        chan = -1; /* selected atomically under g_mixerLock after decode */
    }

    stereo = (pack.flag & MP6_PACK_FLAG_STEREO) ? 1 : 0;
    {
        uint32_t adpcmFrames = msm_pdt_pack_frame_count(&pack);
        if (adpcmFrames == 0 || adpcmFrames > (UINT32_MAX / 14)) { /* the /14 guard blocks the
                                                                        frames*14 multiply below
                                                                        from silently wrapping */
            printf("[AUDIO] msmStreamPlay: streamId=%d has zero-length or implausible audio -- "
                   "nothing to play\n", streamId);
            return MSM_ERR_INVALIDFILE;
        }
        frames = adpcmFrames * 14; /* PCM sample count -- see msm_pdt_pack_frame_count's own
                                       comment for why this multiply must happen HERE, once,
                                       rather than being baked into that helper */

        if (!mp6_msm_decode_budget_valid(frames, 8u)) {
            fprintf(stderr,
                    "[AUDIO] msmStreamPlay: streamId=%d decode budget rejected %u PCM frames\n",
                    streamId, (unsigned)frames);
            return MSM_ERR_INVALIDFILE;
        }

        if ((uint64_t)frames * MP6_MSM_OUT_CHANNELS * sizeof(int16_t) > SIZE_MAX ||
            (uint64_t)frames * sizeof(int16_t) > SIZE_MAX) {
            return MSM_ERR_OUTOFMEM;
        }
        interleaved = (int16_t *)malloc((size_t)frames * MP6_MSM_OUT_CHANNELS * sizeof(int16_t));
        if (!interleaved) {
            fprintf(stderr, "[AUDIO] msmStreamPlay: out of memory allocating %u frames\n", (unsigned)frames);
            return MSM_ERR_OUTOFMEM;
        }

        memset(&job, 0, sizeof(job));
        job.adpcmFrames = adpcmFrames;
        job.framesPerSecond = ((pack.frq ? pack.frq : MP6_MSM_OUT_RATE) + 13u) / 14u;
        job.stereo = stereo;
        job.sampleOfs[0] = pack.subSampleOfs[0];
        job.coefIdx[0] = pack.subCoefIdx[0];
        job.sampleOfs[1] = pack.subSampleOfs[1];
        job.coefIdx[1] = pack.subCoefIdx[1];
        decodeResult = msm_substream_check(job.sampleOfs[0], job.coefIdx[0], adpcmFrames);
        if (decodeResult == 0 && stereo) {
            decodeResult = msm_substream_check(job.sampleOfs[1], job.coefIdx[1], adpcmFrames);
        }
        if (decodeResult == 0) {
            /* Only the head now; mp6_msm_stream_decode_ahead fills the rest. */
            uint32_t head = mp6_stream_sync_decode() ? adpcmFrames
                                                     : job.framesPerSecond * MP6_STREAM_HEAD_SECONDS;
            if (head > adpcmFrames) head = adpcmFrames;
            /* Both channels' heads are read one after the other below; on
             * the web each is a round trip to the page, so start both now. */
            if (stereo) {
                mp6_dvd_prefetch_range(g_pdtPath, job.sampleOfs[0], head * 8);
                mp6_dvd_prefetch_range(g_pdtPath, job.sampleOfs[1], head * 8);
            }
            traceStart = mp6_load_trace_begin();
            decodeResult = msm_stream_job_decode(&job, interleaved, head);
            mp6_load_trace_end(traceStart, MP6_LOAD_STREAM,
                               (uint64_t)job.nextFrame * 14 * MP6_MSM_OUT_CHANNELS * sizeof(int16_t));
        }
        if (decodeResult != 0) {
            free(interleaved);
            return decodeResult;
        }
    }

    vol = (streamParam && (streamParam->flag & MSM_STREAMPARAM_VOL)) ? streamParam->vol : MSM_VOL_MAX;
    startPaused = (streamParam && (streamParam->flag & MSM_STREAMPARAM_PAUSE)) ? 1 : 0;
    loopStartFrame = (pack.loopStartByte / 8) * 14;
    if ((pack.flag & MP6_PACK_FLAG_LOOP) && loopStartFrame >= frames) {
        free(interleaved);
        return MSM_ERR_INVALIDFILE;
    }

    mp6_lock();
    if (chan < 0) {
        for (chan = 0; chan < g_chanMax; chan++) {
            if (!g_chan[chan].active) break;
        }
        if (chan == g_chanMax) {
            mp6_unlock();
            free(interleaved);
            return MP6_MSM_ERR_CHANLIMIT;
        }
    }
    mp6_pcm_detach(&retired, &g_chan[chan].pcm);
    g_chan[chan].active = 1;
    g_chan[chan].paused = startPaused;
    g_chan[chan].loop = (pack.flag & MP6_PACK_FLAG_LOOP) ? 1 : 0;
    g_chan[chan].streamId = streamId;
    g_chan[chan].pcm = interleaved;
    g_chan[chan].totalFrames = frames;
    g_chan[chan].decodedFrames = job.nextFrame * 14;
    g_chan[chan].loopStartFrame = loopStartFrame;
    g_chan[chan].posFrac = 0;
    {
        uint32_t nativeFrq = pack.frq ? pack.frq : MP6_MSM_OUT_RATE;
        g_chan[chan].stepFrac = (uint32_t)(((uint64_t)nativeFrq << 16) / MP6_MSM_OUT_RATE);
    }
    g_chan[chan].baseVol = pack.vol;
    g_chan[chan].vol = vol;
    /* msmstream.c: the pack's sends unless the caller gives its own. */
    {
        int a = (streamParam && (streamParam->flag & MSM_STREAMPARAM_AUXA)) ? streamParam->auxA : pack.auxA;
        int b = (streamParam && (streamParam->flag & MSM_STREAMPARAM_AUXB)) ? streamParam->auxB : pack.auxB;
        g_chan[chan].auxA = a < 0 ? 0 : a;
        g_chan[chan].auxB = b < 0 ? 0 : b;
    }
    /* A freshly (re)started channel never inherits a stale fade from
     * whatever this slot was doing before -- detaching the old PCM above
     * unconditionally discards any in-flight MP6_FADE_TO_STOP's
     * own target buffer, so wiping the fade state here (not left to the
     * mixer to notice) is both correct and avoids the mixer ever touching
     * a pointer this function just retired and replaced. */
    g_chan[chan].fadeAction = MP6_FADE_NONE;
    g_chan[chan].fadeStep = 0.0f;
    g_chan[chan].fadeMul = startPaused ? 0.0f : 1.0f;
    mp6_unlock();

    mp6_pcm_release(&retired);
    job.pcm = job.nextFrame < job.adpcmFrames ? interleaved : NULL;
    if (job.pcm != NULL) msm_stream_job_read_ahead(&job);
    g_streamJobs[chan] = job;

    return chan;
}

/* Converts a real `speed` parameter into a per-output-frame linear fade
 * step. See this file's own header comment ("Fade envelopes") for the
 * documented speed==milliseconds assumption. speed<=0 returns exactly
 * 0.0f -- every call site below treats that as "keep the previous
 * immediate behavior, untouched". */
static float mp6_fade_step_from_speed(s32 speed)
{
    uint32_t fadeFrames;
    fadeFrames = mp6_msm_fade_frames_from_ms(speed, MP6_MSM_OUT_RATE);
    if (fadeFrames == 0) return 0.0f;
    return 1.0f / (float)fadeFrames;
}

s32 msmStreamStop(int streamNo, s32 speed)
{
    MsmPcmRetirement retired = {0};
    float step;
    if (streamNo < 0 || streamNo >= g_chanMax) return MP6_MSM_ERR_RANGE_STREAM;
    mp6_lock();
    step = mp6_fade_step_from_speed(speed);
    if (step <= 0.0f || !g_chan[streamNo].active || !g_chan[streamNo].pcm) {
        /* immediate -- exact previous behavior, byte-for-byte, whenever
         * speed<=0 (every existing call site) or there's nothing to fade. */
        g_chan[streamNo].active = 0;
        mp6_pcm_detach(&retired, &g_chan[streamNo].pcm);
        g_chan[streamNo].fadeAction = MP6_FADE_NONE;
        g_chan[streamNo].fadeStep = 0.0f;
    } else {
        /* Fade out over `speed` ms first -- mp6_msm_render's own
         * MP6_FADE_TO_STOP case deactivates and retires PCM on completion. */
        g_chan[streamNo].paused = 0; /* still audibly rendering (fading) until the ramp completes */
        g_chan[streamNo].fadeAction = MP6_FADE_TO_STOP;
        g_chan[streamNo].fadeStep = -step;
    }
    mp6_unlock();
    mp6_pcm_release(&retired);
    return 0;
}

void msmStreamStopAll(s32 speed)
{
    MsmPcmRetirement retired = {0};
    int i;
    float step;
    mp6_lock();
    step = mp6_fade_step_from_speed(speed);
    for (i = 0; i < g_chanMax; i++) {
        if (step <= 0.0f || !g_chan[i].active || !g_chan[i].pcm) {
            g_chan[i].active = 0;
            mp6_pcm_detach(&retired, &g_chan[i].pcm);
            g_chan[i].fadeAction = MP6_FADE_NONE;
            g_chan[i].fadeStep = 0.0f;
        } else {
            g_chan[i].paused = 0;
            g_chan[i].fadeAction = MP6_FADE_TO_STOP;
            g_chan[i].fadeStep = -step;
        }
    }
    mp6_unlock();
    mp6_pcm_release(&retired);
}

s32 msmStreamPause(int streamNo, BOOL pause, s32 speed)
{
    float step;
    if (streamNo < 0 || streamNo >= g_chanMax) return MP6_MSM_ERR_RANGE_STREAM;
    mp6_lock();
    if (g_chan[streamNo].active) {
        step = mp6_fade_step_from_speed(speed);
        if (step <= 0.0f) {
            /* immediate -- exact previous behavior */
            g_chan[streamNo].paused = pause ? 1 : 0;
            g_chan[streamNo].fadeAction = MP6_FADE_NONE;
            g_chan[streamNo].fadeStep = 0.0f;
            g_chan[streamNo].fadeMul = pause ? 0.0f : 1.0f;
        } else {
            /* `paused` settles when the mixer's ramp finishes. Cleared even when pausing
                         * an already paused channel, so its 0 -> 0 fade still runs instead of being
                         * skipped. */
            g_chan[streamNo].paused = 0;
            g_chan[streamNo].fadeAction = pause ? MP6_FADE_TO_PAUSE : MP6_FADE_TO_PLAY;
            g_chan[streamNo].fadeStep = pause ? -step : step;
        }
    }
    mp6_unlock();
    return 0;
}

s32 msmStreamPauseAll(BOOL pause, s32 speed)
{
    int i;
    float step;
    mp6_lock();
    step = mp6_fade_step_from_speed(speed);
    for (i = 0; i < g_chanMax; i++) {
        if (!g_chan[i].active) continue;
        if (step <= 0.0f) {
            g_chan[i].paused = pause ? 1 : 0;
            g_chan[i].fadeAction = MP6_FADE_NONE;
            g_chan[i].fadeStep = 0.0f;
            g_chan[i].fadeMul = pause ? 0.0f : 1.0f;
        } else {
            g_chan[i].paused = 0;
            g_chan[i].fadeAction = pause ? MP6_FADE_TO_PAUSE : MP6_FADE_TO_PLAY;
            g_chan[i].fadeStep = pause ? -step : step;
        }
    }
    mp6_unlock();
    return 0;
}

s32 msmStreamSetParam(int streamNo, MSM_STREAMPARAM *param)
{
    if (streamNo < 0 || streamNo >= g_chanMax) return MP6_MSM_ERR_RANGE_STREAM;
    if (!param) return 0;
    mp6_lock();
    if (param->flag & MSM_STREAMPARAM_VOL) g_chan[streamNo].vol = param->vol;
    if (param->flag & MSM_STREAMPARAM_AUXA) g_chan[streamNo].auxA = param->auxA < 0 ? 0 : param->auxA;
    if (param->flag & MSM_STREAMPARAM_AUXB) g_chan[streamNo].auxB = param->auxB < 0 ? 0 : param->auxB;
    /* pan: every disc pack is stereo, and msmStreamSetParam takes a pan only
     * for a mono stream (slotL == -1), so the L/R pair keeps its hard pan.
     * span: surround channel only (mp6_msm_aux.h). */
    mp6_unlock();
    return 0;
}

s32 msmStreamGetStatus(int streamNo)
{
    s32 status;
    if (streamNo < 0 || streamNo >= g_chanMax) return MP6_MSM_ERR_RANGE_STREAM;
    /* Report the real transitional states while a fade is actually in
     * flight -- MSM_STREAM_PAUSEIN
     * ("fading into pause", also reused for "fading out to a full stop",
     * the closest fit since there is no distinct STOPPING constant) and
     * MSM_STREAM_PAUSEOUT ("fading out of pause, back to full volume").
     * Falls back to the exact previous done/paused/play logic once any
     * fade completes or when speed<=0 kept a transition immediate. */
    mp6_lock();
    if (!g_chan[streamNo].active) status = MSM_STREAM_DONE;
    else if (g_chan[streamNo].fadeAction == MP6_FADE_TO_PAUSE ||
             g_chan[streamNo].fadeAction == MP6_FADE_TO_STOP) status = MSM_STREAM_PAUSEIN;
    else if (g_chan[streamNo].fadeAction == MP6_FADE_TO_PLAY) status = MSM_STREAM_PAUSEOUT;
    else if (g_chan[streamNo].paused) status = MSM_STREAM_PAUSEIN;
    else status = MSM_STREAM_PLAY;
    mp6_unlock();
    return status;
}

void msmStreamSetMasterVolume(s32 arg0)
{
    mp6_lock();
    g_masterVol = (int)(arg0 & 127);
    mp6_unlock();
}

/* =======================================================================
 * msmSePlay / Stop / StopAll / GetStatus / PauseAll / SetParam /
 * SetMasterVolume -- the game-facing SFX control API (game/audio.c's
 * HuSePlay/HuAudFXPlay* wrappers -- see this file's own big SFX header
 * comment above msm_se_bank_init for the full bank-format writeup).
 * ======================================================================= */
/* ---- Key groups (mcmdSetKeyGroup, synth macro opcode 0x59) ----
 * Starting an fx whose macro sets key group kg first stops every voice already
 * in kg, so a retriggered SE stays one voice. Without it the coin sound
 * (seId 7, group 71) stacked 16 voices and sounded like a loop. Both the kill
 * and the keyoff mode stop the voice here: keyoff ends through the release,
 * and no key-grouped SE on the disc sets its own ADSR, so the default release
 * is 0 (revisit if that changes). Stops use speed 0 like voiceKill.
 * Caller holds g_mixerLock; returns the voices released. */
/* One released voice, recorded under the lock and printed after it drops --
 * same snapshot-then-print discipline mp6_se_timeline_census uses, because
 * stdio inside g_mixerLock stalls the SDL audio callback, and a coin tally
 * can drive this path 8 times a tick. */
typedef struct {
    int slot, seNo, seId, kill;
    uint64_t age;
    uint32_t wraps;
} MsmKgRelRec;

static int mp6_se_keygroup_release(int keyGroup, int kill, MsmKgRelRec *recs, MsmPcmRetirement *retired)
{
    int i, released = 0;
    if (keyGroup == 0) return 0;
    /* A savestate restore replays every captured voice through msmSePlay in
     * turn. Those voices coexisted in the captured state, so re-applying the
     * rule during replay would have each restored voice kill the previously
     * restored members of its own group. The captured set is authoritative. */
    if (g_savestateMixerMuted) return 0;
    /* Bounded by the ACTIVE cap, which is also what sizes the caller's recs[]
     * (kgRel[] in msmSePlay is the capacity, so it can never overflow) --
     * releasing is a sweep over the same slots the allocator can hand out. */
    const int voiceCap = mp6_sfx_voice_cap();
    for (i = 0; i < voiceCap; i++) {
        MsmSeVoice *v = &g_sfxVoice[i];
        if (!v->active || v->keyGroup != keyGroup) continue;
        v->active = 0;
        mp6_pcm_detach(retired, &v->pcm);
        v->fadeAction = MP6_FADE_NONE;
        v->fadeStep = 0.0f;
        v->keyGroup = 0;
        released++;
    }
    return released;
}


MsmSeVoice *find_sfx_voice_by_no(int seNo)
{
    int i;
    const int voiceCap = mp6_sfx_voice_cap();
    for (i = 0; i < voiceCap; i++) {
        if (g_sfxVoice[i].active && g_sfxVoice[i].no == seNo) return &g_sfxVoice[i];
    }
    return NULL;
}

/* Called under the mixer lock. msmSePlay needs a free player before
 * synthFXStart can play anything. Within that budget MusyX limits each
 * FX separately, replacing an older instance when the limit is reached.
 * Handles are monotonically assigned and keep their order across a load.
 * During a restore, replay all captured voices in their original slots,
 * including old saves that predate per-effect allocation. */
static int mp6_se_choose_slot(uint16_t gid, uint16_t fxId, unsigned maxVoices)
{
    int cap = mp6_sfx_voice_cap();
    int available = -1, oldest = -1;
    unsigned count = 0;
    int limited = !g_savestateMixerMuted && maxVoices && maxVoices < (unsigned)cap;
    for (int i = 0; i < cap; ++i) {
        const MsmSeVoice *voice = &g_sfxVoice[i];
        if (!voice->active) {
            if (!limited) return i;
            if (available < 0) available = i;
        } else if (voice->gid == gid && voice->fxId == fxId) {
            ++count;
            if (oldest < 0 || voice->no < g_sfxVoice[oldest].no) oldest = i;
        }
    }
    if (available >= 0 && limited && count >= maxVoices) return oldest;
    return available;
}

/* Positions into the 3D state are made finite first; see the definition. */
static Mp6Msm3dVec mp6_se_vec(const Vec *v);
static float mp6_se_coord(float f);

int msmSePlay(int seId, MSM_SEPARAM *param)
{
    MsmPcmRetirement retired = {0};
    MsmSeDef *def;
    int slot, i, vol, pan, auxA, auxB, ownerGrpIdx;
    int fxIdx = -1;   /* the fx's own index in its group's fx[] -- the volume
                       * envelope side table's key, see MsmFxEnvRow */
    MsmSampleInfo info;
    uint32_t adpcmFrames, byteLen;
    uint32_t sampPoolFileOfs, sampPoolSize;
    uint32_t loopEndFrame = 0;
    uint32_t fxLifeMs = 0;
    uint8_t fxMaxVoices;
    Mp6MsmSeEnv fxEnv;
    Mp6MsmEnvPlan envPlan;
    int fxKeyGroup = 0, fxKeyGroupKill = 0;
    int loopMode;
    uint16_t sampleId;
    uint8_t *raw;
    int16_t *mono;
    MP6AdpcmCoefTable coef;
    MP6AdpcmState state;
    int seNo;
    int emit3d = 0;
    Mp6Msm3dVec emiAt = {0.0f, 0.0f, 0.0f};
    Mp6Msm3dResult emi = {1.0f, 0.0f, 1.0f};

#if MP6_INPUT_SCRIPTS
    /* Post se.play first, before any sample lookup can fail: "the game decided to
         * play SE <id>" is how a driver sees a menu accept input. The id goes in the
         * string field too, so MP6_FRAME_DUMP_TRIGGER can match a particular sound
         * (board animations such as the dice spin, SE 1005, have no other marker). */
    {
        char seIdText[16];
        snprintf(seIdText, sizeof(seIdText), "%d", seId);
        mp6_event_post("se.play", (long)seId, seIdText);
    }
#endif

    memset(&fxEnv, 0, sizeof(fxEnv));
    memset(&envPlan, 0, sizeof(envPlan));

    if (mp6_trace_calls) {
        if (param) {
            printf("[AUDIO] msmSePlay(seId=%d, flag=%#x vol=%d pan=%d)\n", seId,
                   (unsigned)param->flag, param->vol, param->pan);
        } else {
            printf("[AUDIO] msmSePlay(seId=%d, param=NULL)\n", seId);
        }
    }

    if (!g_msmReady) {
        printf("[AUDIO] msmSePlay: no .msm bank loaded on this checkout -- returning MSM_ERR_OPENFAIL\n");
        return MSM_ERR_OPENFAIL;
    }
    if (seId < 0 || seId >= g_seDefCount) return MSM_ERR_INVALIDID;
    def = &g_seDefs[seId];
    if (def->gid == 0xFFFF) return MSM_ERR_REMOVEDID; /* the real msmSePlay's own removed-id
                                                          marker (msmse.c) -- none authored on
                                                          this disc, guarded anyway */
    /* msmse.c: a position while a listener exists makes an emitter
     * (sndAddEmitterParaEx). A one-shot one (emitterF not TRUE) is worked out
     * once, and AddEmitter refuses it when its volume comes out 0 -- out of
     * the listener's range. g_seListener is only written on this (the game)
     * thread, so reading it here needs no lock. */
    if (param && (param->flag & MSM_SEPARAM_POS) && g_seListener.active) {
        Mp6Msm3dVec still = {0.0f, 0.0f, 0.0f};
        int maxVol = ((param->flag & MSM_SEPARAM_VOL) ? param->vol : MSM_VOL_MAX) * def->vol / 127;
        emit3d = 1;
        emiAt = mp6_se_vec(&param->pos);
        mp6_msm3d_calc(&g_seListener, &emiAt, &still, def->emiComp / 127.0f, &emi);
        if (def->emitterF != TRUE && emi.vol * (float)maxVol == 0.0f) {
            return MSM_ERR_PLAYFAIL;
        }
    }

    /* Resolve against the loaded groups (MSM_SE.gid); an unloaded group gives
         * -122 (MSM_ERR_REMOVEDID), as on the real engine. Everything read from the
         * blob is copied under g_grpLock, which is dropped before the file read and
         * decode (a stress thread may free the blob). */
    {
        MsmSeGroup *grp;
        const MsmFxEntry *fx = NULL;

        mp6_grp_lock();
        grp = msm_se_group_find_by_gid(def->gid);
        if (!grp) {
            mp6_grp_unlock();
            return MSM_ERR_REMOVEDID;
        }
        if (grp->parseError) {
            mp6_grp_unlock();
            return MSM_ERR_INVALIDFILE;
        }
        for (i = 0; i < grp->fxCount; i++) {
            if (grp->fx[i].fxId == def->fxId) { fx = &grp->fx[i]; fxIdx = i; break; }
        }
        if (!fx) {
            int grpIdx = grp->grpIdx, fxCount = grp->fxCount;
            mp6_grp_unlock();
            fprintf(stderr, "[AUDIO] msmSePlay: seId=%d fxId=%d missing from its OWN loaded group "
                    "gid=%u (grpIdx=%d, %d fx entries) -- macro without a StartSample opcode, or a "
                    "format surprise -- skipped\n", seId, def->fxId, (unsigned)def->gid, grpIdx, fxCount);
            return MSM_ERR_REMOVEDID;
        }
        sampleId = fx->sampleId;
        fxMaxVoices = fx->maxVoices;
        fxLifeMs = fx->lifeMs; /* copied out with everything else -- see MsmFxEntry */
        {
            /* The compiled volume program, if this fx has one at all: copied BY
             * VALUE like everything else here, because the group's blob AND its
             * envelope rows may be freed the instant the lock drops while the
             * voice keeps sounding. No row means segCount 0 (fxEnv was zeroed
             * above), which is the flat-gain state every refusal lands on. */
            const Mp6MsmSeEnv *env = msm_se_group_fx_env(grp, fxIdx);
            if (env != NULL) fxEnv = *env;
        }
        fxKeyGroup = fx->keyGroup;
        fxKeyGroupKill = fx->keyGroupKill;
        if (!msm_lookup_sdir(grp, sampleId, &info)) {
            int malformed = grp->parseError;
            mp6_grp_unlock();
            if (malformed) {
                fprintf(stderr, "[AUDIO] msmSePlay: rejecting malformed SDIR for gid=%u\n",
                        (unsigned)def->gid);
                return MSM_ERR_INVALIDFILE;
            }
            fprintf(stderr, "[AUDIO] msmSePlay: seId=%d fxId=%d sampleId=%d not found in its own "
                    "group's SDIR table\n", seId, def->fxId, (int)sampleId);
            return MSM_ERR_PLAYFAIL;
        }
        if (info.compType != 0) {
            mp6_grp_unlock();
            fprintf(stderr, "[AUDIO] msmSePlay: seId=%d sample compType=%d not supported "
                    "(only ADPCM==0 handled -- see this file's own scope note) -- skipped\n",
                    seId, (int)info.compType);
            return MSM_ERR_PLAYFAIL;
        }

        /* The coefficient table is at sdirOfs + coefTableRelOfs + 8: an 8-byte header
                 * (numCoef, initialPS, loopPS, loopY0, loopY1) comes first, matching
                 * SNDADPCMinfo. Reading from +0 decodes noise. Copied out before the lock
                 * drops. */
        {
            uint64_t coefOff = (uint64_t)grp->sdirOfs + info.coefTableRelOfs;
            const uint8_t *coefSub;
            if (!msm_group_span(grp, coefOff, 40, "ADPCM coefficient block") ||
                be16(grp->blob + (size_t)coefOff) != 8u) {
                grp->parseError = 1;
                mp6_grp_unlock();
                return MSM_ERR_INVALIDFILE;
            }
            coefSub = grp->blob + (size_t)coefOff;
            const uint8_t *coefBytes = coefSub + 8;
            int p;
            for (p = 0; p < 8; p++) {
                coef.coef[p][0] = (int16_t)be16(coefBytes + (size_t)p * 4 + 0);
                coef.coef[p][1] = (int16_t)be16(coefBytes + (size_t)p * 4 + 2);
            }
        }
        sampPoolFileOfs = grp->sampPoolFileOfs;
        sampPoolSize = grp->sampPoolSize;
        /* Retain the exact owner even though the decoded PCM becomes private:
         * a savestate can replay a live voice only if this group is still in
         * its captured resident set. */
        ownerGrpIdx = grp->grpIdx;
        mp6_grp_unlock();
    }

    /* info.length is a PCM SAMPLE count, NOT a byte count (see
     * MsmSampleInfo.length's own comment for the full ground truth). One
     * 8-byte ADPCM frame decodes to 14 samples, so the raw byte length is
     * ceil(length/14)*8. Reading it as a byte count instead decodes ~75%
     * foreign bytes (the NEXT samples in the pool, or for a pool-final
     * sample the next group's data) with THIS sample's coefficient table:
     * a loud, often full-scale noise burst appended to every SFX's tail. */
    adpcmFrames = (info.length + 13) / 14;
    if (adpcmFrames == 0 || adpcmFrames > (UINT32_MAX / 14)) {
        printf("[AUDIO] msmSePlay: seId=%d has zero-length or implausible audio -- nothing to play\n", seId);
        return MSM_ERR_INVALIDFILE;
    }
    if (!mp6_msm_decode_budget_valid((uint64_t)adpcmFrames * 14u, 4u)) {
        fprintf(stderr,
                "[AUDIO] msmSePlay: seId=%d decode budget rejected %u ADPCM frames\n",
                seId, (unsigned)adpcmFrames);
        return MSM_ERR_INVALIDFILE;
    }
    byteLen = adpcmFrames * 8;
    if (!mp6_msm_span_valid_u32(sampPoolSize, info.offset, byteLen) ||
        (uint64_t)sampPoolFileOfs + info.offset > UINT32_MAX ||
        !mp6_msm_span_valid_u32(g_msmFileSize,
                                (uint32_t)((uint64_t)sampPoolFileOfs + info.offset), byteLen)) {
        fprintf(stderr, "[AUDIO] msmSePlay: seId=%d sample span escapes its group pool "
                "(offset=%u bytes=%u pool=%u)\n", seId, (unsigned)info.offset,
                (unsigned)byteLen, (unsigned)sampPoolSize);
        return MSM_ERR_INVALIDFILE;
    }
    loopMode = mp6_msm_loop_bounds(info.length, info.loopStart, info.loopLength,
                                   &loopEndFrame);
    if (loopMode < 0) {
        fprintf(stderr, "[AUDIO] msmSePlay: seId=%d has invalid loop metadata "
                "(total=%u start=%u length=%u)\n", seId, (unsigned)info.length,
                (unsigned)info.loopStart, (unsigned)info.loopLength);
        return MSM_ERR_INVALIDFILE;
    }

    /* A long sample is normally decoded ahead already (msm_se_decode_ahead):
     * copy it. Otherwise decode it now. */
    {
        uint8_t firstByte = 0;
        mono = msm_copy_decoded(def->gid, ownerGrpIdx, info.sdirIndex, adpcmFrames, &firstByte);
        if (mono != NULL) {
        } else {
            raw = (uint8_t *)malloc(byteLen);
            if (!raw) return MSM_ERR_OUTOFMEM;
            if (!msm_read_sample(def->gid, ownerGrpIdx, sampPoolFileOfs, info.offset, byteLen, raw)) {
                free(raw);
                return MSM_ERR_READFAIL;
            }

            if ((uint64_t)adpcmFrames * 14u * sizeof(int16_t) > SIZE_MAX) {
                free(raw);
                return MSM_ERR_OUTOFMEM;
            }
            mono = (int16_t *)malloc((size_t)adpcmFrames * 14u * sizeof(int16_t));
            if (!mono) { free(raw); return MSM_ERR_OUTOFMEM; }

            /* Self-check -- see the log-site comment below. initialPS (copied
             * out of the coef sub-header under g_grpLock above) is the authored
             * copy of frame 0's PS byte; raw[0] is the real frame-0 PS byte just
             * read from the sample pool. */
            state.hist1 = 0;
            state.hist2 = 0;
            mp6_dspadpcm_decode(raw, adpcmFrames, &coef, &state, mono);
            free(raw);
        }
    }

    /* Authored note length (MsmFxEntry.lifeMs): only a loop-flagged sample can
         * outlive its data. Instead of a per-voice countdown (which savestates would
         * need), the loop is flattened into a one-shot of the authored length, so the
         * mixer, savestates and msmSeStop are unchanged and restores rebuild the same
         * buffer. */
    {
        uint32_t noteFrames = mp6_se_authored_note_frames(&info, fxLifeMs, loopMode);
        if (noteFrames != 0) {
            uint32_t decodedCap = adpcmFrames * 14u;
            if (noteFrames <= decodedCap) {
                /* The note ends inside the already-decoded data. */
                info.length = noteFrames;
                loopMode = 0;
                loopEndFrame = 0;
            } else if ((uint64_t)noteFrames * sizeof(int16_t) <= SIZE_MAX) {
                int16_t *flat = (int16_t *)malloc((size_t)noteFrames * sizeof(int16_t));
                if (flat) {
                    uint32_t loopSpan = loopEndFrame - info.loopStart;
                    uint32_t head = loopEndFrame < noteFrames ? loopEndFrame : noteFrames;
                    uint32_t pos;
                    memcpy(flat, mono, (size_t)head * sizeof(int16_t));
                    for (pos = head; pos < noteFrames; ) {
                        uint32_t chunk = noteFrames - pos;
                        if (chunk > loopSpan) chunk = loopSpan;
                        memcpy(flat + pos, mono + info.loopStart,
                               (size_t)chunk * sizeof(int16_t));
                        pos += chunk;
                    }
                    free(mono);
                    mono = flat;
                    info.length = noteFrames;
                    loopMode = 0;   /* now a plain one-shot of the authored length */
                    loopEndFrame = 0;
                }
                /* malloc failure: keep the un-flattened looping buffer. The
                 * savestate position validator assumes the flattened bound,
                 * so a capture taken in that (allocation-failure) window
                 * fails closed rather than restoring a wrong position. */
            }
        }
    }

    /* AFTER the flattening above, because the loop gate that decides whether
     * an envelope may be installed at all reads the FINAL loopMode -- see
     * mp6_se_install_env's own comment. */
    mp6_se_install_env(&fxEnv, &info, loopMode, &envPlan);

    vol = (param && (param->flag & MSM_SEPARAM_VOL)) ? param->vol : MSM_VOL_MAX;
    /* msmse.c: the player's pan (64 unless given) offsets the SE's own. */
    pan = ((param && (param->flag & MSM_SEPARAM_PAN)) ? param->pan : 64) + def->pan - 64;
    if (pan < 0) pan = 0;
    if (pan > 127) pan = 127;
    /* Aux sends: the SE's reverb/chorus bytes unless the caller gives its own
     * (HuAudFXPlay passes the scene's HuAudAUXVolSet values). */
    auxA = (param && (param->flag & MSM_SEPARAM_AUXVOLA)) ? param->auxAVol : def->reverb;
    auxB = (param && (param->flag & MSM_SEPARAM_AUXVOLB)) ? param->auxBVol : def->chorus;
    /* An emitter's pan is the listener's (SetFXParameters), not the SE's. */
    if (emit3d) pan = mp6_msm3d_pan(emi.xPan);

    mp6_lock();
    /* mcmdSetKeyGroup runs BEFORE the new voice takes a slot on real hardware
     * (the macro's SetKeyGroup step precedes its StartSample), so the slot
     * search below sees the freed slots -- which is exactly why the real
     * engine never runs out of voices on a rapid retrigger. */
    mp6_se_keygroup_release(fxKeyGroup, fxKeyGroupKill, NULL, &retired);
    slot = mp6_se_choose_slot(def->gid, def->fxId, fxMaxVoices);
    if (slot < 0) {
        mp6_unlock();
        mp6_pcm_release(&retired);
        free(mono);
        return MP6_MSM_ERR_CHANLIMIT;
    }
    if (g_seNoCounter >= INT_MAX) {
        mp6_unlock();
        mp6_pcm_release(&retired);
        free(mono);
        fprintf(stderr, "[AUDIO] msmSePlay: SE handle space exhausted -- dropped safely\n");
        return MP6_MSM_ERR_CHANLIMIT;
    }

    mp6_pcm_detach(&retired, &g_sfxVoice[slot].pcm);
    g_sfxVoice[slot].active = 1;
    g_sfxVoice[slot].paused = 0;
    g_sfxVoice[slot].loop = loopMode > 0;
    g_sfxVoice[slot].pcm = mono;
    /* Play EXACTLY the authored sample count, not the whole-frame roundup
     * (`adpcmFrames * 14` -- up to 13 extra decoded padding nibbles from
     * the final partial frame; the mono[] buffer still holds them, they
     * just never play). */
    g_sfxVoice[slot].totalFrames = info.length;
    g_sfxVoice[slot].loopStartFrame = info.loopStart;
    g_sfxVoice[slot].loopEndFrame = loopEndFrame;
    g_sfxVoice[slot].posFrac = 0;
    {
        uint32_t nativeFrq = info.sampleRateHz ? info.sampleRateHz : MP6_MSM_OUT_RATE;
        g_sfxVoice[slot].stepFrac = (uint32_t)(((uint64_t)nativeFrq << 16) / MP6_MSM_OUT_RATE);
    }
    g_sfxVoice[slot].baseVol = def->vol;
    g_sfxVoice[slot].vol = vol;
    g_sfxVoice[slot].gainL = (127 - pan) / 127.0f;
    g_sfxVoice[slot].gainR = pan / 127.0f;
    g_sfxVoice[slot].pan = pan;
    g_sfxVoice[slot].auxA = auxA < 0 ? 0 : auxA;
    g_sfxVoice[slot].auxB = auxB < 0 ? 0 : auxB;
    g_sfxVoice[slot].seId = seId;
    g_sfxVoice[slot].fxId = def->fxId;
    g_sfxVoice[slot].grpIdx = ownerGrpIdx;
    g_sfxVoice[slot].no = g_seNoCounter++;
    g_sfxVoice[slot].gid = def->gid; /* msmSeStopAll(checkGrp) needs it, see MsmSeVoice */
    /* Adopted only after the release pass above, mirroring mcmdSetKeyGroup's
     * own order (clear svoice->keyGroup, walk the other voices, then assign)
     * -- so a voice can never key-group-kill itself. */
    g_sfxVoice[slot].keyGroup = fxKeyGroup;
    /* See msmStreamPlay's own identical comment on why this reset
     * belongs here, not left to the mixer. */
    g_sfxVoice[slot].fadeAction = MP6_FADE_NONE;
    g_sfxVoice[slot].fadeStep = 0.0f;
    g_sfxVoice[slot].fadeMul = 1.0f;
    g_sfxVoice[slot].envPlan = envPlan; /* neutral (segCount 0) unless the macro
                                         * authored a program this port can run */
    /* 3D state. A continuous emitter starts silent and fades in over the
     * next frames (StartContinousEmitters: fade 0, then +0.3 per pass). */
    g_sfxVoice[slot].emit3d = emit3d;
    g_sfxVoice[slot].emitCont = emit3d && def->emitterF == TRUE;
    g_sfxVoice[slot].emiPos = emiAt;
    g_sfxVoice[slot].emiDir.x = g_sfxVoice[slot].emiDir.y = g_sfxVoice[slot].emiDir.z = 0.0f;
    g_sfxVoice[slot].emiFade = 0.0f;
    g_sfxVoice[slot].spGain = g_sfxVoice[slot].emitCont ? 0.0f : 1.0f;
    g_sfxVoice[slot].doppler14 = emit3d ? mp6_msm3d_doppler14(emi.doppler) : 8192u;
    g_sfxVoice[slot].curL = g_sfxVoice[slot].gainL * g_sfxVoice[slot].spGain;
    g_sfxVoice[slot].curR = g_sfxVoice[slot].gainR * g_sfxVoice[slot].spGain;
    seNo = g_sfxVoice[slot].no;
    mp6_unlock();

    mp6_pcm_release(&retired);

    return seNo;
}

s32 msmSeStop(int seNo, s32 speed)
{
    MsmPcmRetirement retired = {0};
    MsmSeVoice *v;
    float step;
    int found;
    const int timeline = 0;
    /* Handles start at 1. Some games keep sending requests with the error
     * code from a failed play. The timeline still records those misses. */
    if (seNo <= 0 && !timeline) return MP6_MSM_ERR_INVALIDSE;
    mp6_lock();
    v = find_sfx_voice_by_no(seNo);
    found = v != NULL;
    if (v) {
        step = mp6_fade_step_from_speed(speed);
        if (step <= 0.0f || !v->pcm) {
            v->active = 0;
            mp6_pcm_detach(&retired, &v->pcm);
            v->fadeAction = MP6_FADE_NONE;
            v->fadeStep = 0.0f;
        } else {
            v->paused = 0;
            v->fadeAction = MP6_FADE_TO_STOP;
            v->fadeStep = -step;
        }
    }
    mp6_unlock();
    mp6_pcm_release(&retired);
    return found ? 0 : MP6_MSM_ERR_INVALIDSE;
}

void msmSeStopAll(BOOL checkGrp, s32 speed)
{
    MsmPcmRetirement retired = {0};
    int i, j;
    float step;
    uint16_t baseGids[MP6_MSM_MAX_SE_GROUPS];
    int baseGidCount = 0;
    /* checkGrp: real semantics (msmse.c's msmSysCheckBaseGroup gate):
     * checkGrp=TRUE stops only voices whose group is NOT a resident base
     * group -- exactly what HuAudSndGrpSetSet calls right before a
     * scene's group swap, so the about-to-unload groups' voices stop while
     * common/base UI sounds keep ringing across the transition. The base-gid
     * snapshot is taken under g_grpLock FIRST, never nested with the mixer
     * lock. */
    if (checkGrp) {
        mp6_grp_lock();
        for (i = 0; i < MP6_MSM_MAX_SE_GROUPS; i++) {
            if (g_seGroups[i].inUse && g_seGroups[i].baseGrpF) {
                baseGids[baseGidCount++] = g_seGroups[i].gid;
            }
        }
        mp6_grp_unlock();
    }
    mp6_lock();
    step = mp6_fade_step_from_speed(speed);
    const int voiceCap = mp6_sfx_voice_cap();
    for (i = 0; i < voiceCap; i++) {
        if (checkGrp) {
            int isBase = 0;
            for (j = 0; j < baseGidCount; j++) {
                if (g_sfxVoice[i].gid == baseGids[j]) { isBase = 1; break; }
            }
            if (isBase) continue; /* base-group voice -- keeps playing, real-engine behavior */
        }
        if (step <= 0.0f || !g_sfxVoice[i].pcm) {
            g_sfxVoice[i].active = 0;
            mp6_pcm_detach(&retired, &g_sfxVoice[i].pcm);
            g_sfxVoice[i].fadeAction = MP6_FADE_NONE;
            g_sfxVoice[i].fadeStep = 0.0f;
        } else {
            g_sfxVoice[i].paused = 0;
            g_sfxVoice[i].fadeAction = MP6_FADE_TO_STOP;
            g_sfxVoice[i].fadeStep = -step;
        }
    }
    mp6_unlock();
    mp6_pcm_release(&retired);
}

/* msmse.c: the SE's own table entry, NULL outside the table. The table is
 * built once by msmSysInit and lives until msmSysDone, as se.seData does;
 * selmenu's sound test reads and edits emiComp through it. */
MSM_SE *msmSeGetIndexPtr(s32 seId)
{
    if (g_seDefs == NULL || seId < 0 || seId >= g_seDefCount) {
        return NULL;
    }
    return &g_seDefs[seId];
}

s32 msmSeGetStatus(int seNo)
{
    /* The names in msm.h are misleading for effects. The original
     * msmSePlay and msmSePauseSub use 2 while playing and 3 once a
     * pause is requested. State 1 is a released voice awaiting cleanup.
     * Games test for 2 before reusing a handle or updating its pitch.
     * Our mixer retires stopped voices immediately, so they return 0. */
    enum { SE_PLAYING = MSM_SE_PAUSEIN, SE_PAUSED = MSM_SE_PAUSEOUT };
    MsmSeVoice *v;
    s32 status;
    if (seNo <= 0) return MSM_SE_DONE;
    mp6_lock();
    v = find_sfx_voice_by_no(seNo);
    if (!v) status = MSM_SE_DONE;
    else if (v->paused || v->fadeAction == MP6_FADE_TO_PAUSE) status = SE_PAUSED;
    else status = SE_PLAYING;
    mp6_unlock();
    return status;
}

s32 msmSePause(int seNo, BOOL pause, s32 speed)
{
    MsmSeVoice *v;
    float step;

    if (seNo <= 0) return MP6_MSM_ERR_INVALIDSE;
    mp6_lock();
    v = find_sfx_voice_by_no(seNo);
    if (!v) {
        mp6_unlock();
        return MP6_MSM_ERR_INVALIDSE;
    }

    step = mp6_fade_step_from_speed(speed);
    if (step <= 0.0f) {
        v->paused = pause ? 1 : 0;
        v->fadeAction = MP6_FADE_NONE;
        v->fadeStep = 0.0f;
        v->fadeMul = pause ? 0.0f : 1.0f;
    } else {
        v->paused = 0;
        v->fadeAction = pause ? MP6_FADE_TO_PAUSE : MP6_FADE_TO_PLAY;
        v->fadeStep = pause ? -step : step;
    }
    mp6_unlock();
    return 0;
}

void msmSePauseAll(BOOL pause, s32 speed)
{
    int i;
    float step;
    mp6_lock();
    step = mp6_fade_step_from_speed(speed);
    const int voiceCap = mp6_sfx_voice_cap();
    for (i = 0; i < voiceCap; i++) {
        if (!g_sfxVoice[i].active) continue;
        if (step <= 0.0f) {
            g_sfxVoice[i].paused = pause ? 1 : 0;
            g_sfxVoice[i].fadeAction = MP6_FADE_NONE;
            g_sfxVoice[i].fadeStep = 0.0f;
            g_sfxVoice[i].fadeMul = pause ? 0.0f : 1.0f;
        } else {
            g_sfxVoice[i].paused = 0;
            g_sfxVoice[i].fadeAction = pause ? MP6_FADE_TO_PAUSE : MP6_FADE_TO_PLAY;
            g_sfxVoice[i].fadeStep = pause ? -step : step;
        }
    }
    mp6_unlock();
}

s32 msmSeSetParam(int seNo, MSM_SEPARAM *param)
{
    MsmSeVoice *v;
    s32 result;
    /* Position-only updates come every frame for each moving emitter, so
     * they are not logged. */
    if (mp6_trace_calls && (!param || (param->flag & ~MSM_SEPARAM_POS) != 0)) {
        printf("[AUDIO] msmSeSetParam(seNo=%d, flag=%#x%s)\n", seNo,
               param ? (unsigned)param->flag : 0u, param ? "" : " (param=NULL)");
    }
    if (!param) return 0;
    if (seNo <= 0) return MP6_MSM_ERR_INVALIDSE;
    mp6_lock();
    v = find_sfx_voice_by_no(seNo);
    if (v) {
        if (param->flag & MSM_SEPARAM_VOL) v->vol = param->vol;
        if (v->emit3d) {
            /* msmse.c: an emitter ignores PAN/PITCH/SPAN; a continuous one
             * moves, and its move this frame (emiDir) drives the Doppler. */
            if (v->emitCont && (param->flag & MSM_SEPARAM_POS)) {
                Mp6Msm3dVec to = mp6_se_vec(&param->pos);
                v->emiDir.x = mp6_se_coord(to.x - v->emiPos.x);
                v->emiDir.y = mp6_se_coord(to.y - v->emiPos.y);
                v->emiDir.z = mp6_se_coord(to.z - v->emiPos.z);
                v->emiPos = to;
            }
        } else if (param->flag & MSM_SEPARAM_PAN) {
            int pan = param->pan + g_seDefs[v->seId].pan - 64; /* msmse.c's offset */
            if (pan < 0) pan = 0;
            if (pan > 127) pan = 127;
            v->gainL = (127 - pan) / 127.0f;
            v->gainR = pan / 127.0f;
            v->pan = pan;
        }
        if (param->flag & MSM_SEPARAM_AUXVOLA) v->auxA = param->auxAVol < 0 ? 0 : param->auxAVol;
        if (param->flag & MSM_SEPARAM_AUXVOLB) v->auxB = param->auxBVol < 0 ? 0 : param->auxBVol;
        /* pitch/span: not applied -- no pitch bend beyond an emitter's
         * Doppler ratio, and span only places a voice in the surround
         * channel, which a stereo or mono output does not have
         * (mp6_msm_aux.h). A position without a listener is ignored, as
         * msmse.c ignores it for a non-emitter. */
        result = 0;
    } else {
        result = MP6_MSM_ERR_INVALIDSE;
    }
    mp6_unlock();
    return result;
}

void msmSeSetMasterVolume(s32 vol)
{
    /* Deliberately a SEPARATE scalar from msmStreamSetMasterVolume's own
     * g_masterVol -- the real engine's sndMasterVolume call sites differ
     * per-bus (music vs SFX), and conflating them here would mean a
     * volume change aimed at one incorrectly affects the other. */
    mp6_lock();
    g_seMasterVol = (int)(vol & 127);
    mp6_unlock();
}

/* ---- 3D listener (msmse.c / snd3d.c, arithmetic in msm_3d.c) ---- */
Mp6Msm3dListener g_seListener;

/* Positions come straight from game structs, and m607 even moves its knock
 * emitter to a struct pointer read as a Vec. A NaN or infinite coordinate
 * puts the emitter out of every range (CalcEmitter gives it volume 0), and a
 * huge finite one does exactly the same, so store that instead: the state
 * stays finite for savestates and the sound is the same silence. */
static float mp6_se_coord(float f)
{
    if (f != f) return 3.0e38f;
    return f > 3.0e38f ? 3.0e38f : (f < -3.0e38f ? -3.0e38f : f);
}

static Mp6Msm3dVec mp6_se_vec(const Vec *v)
{
    Mp6Msm3dVec out;
    out.x = mp6_se_coord(v->x);
    out.y = mp6_se_coord(v->y);
    out.z = mp6_se_coord(v->z);
    return out;
}

void mp6_se_emitter_update(MsmSeVoice *v, int advance)
{
    Mp6Msm3dResult r;
    float vol = 0.0f;

    if (!v->active || !v->emitCont) return;
    if (advance) {
        v->emiFade += MP6_MSM3D_FADE_STEP * MP6_MSM3D_HANDLE_HZ / 60.0f;
        if (v->emiFade > 1.0f) v->emiFade = 1.0f;
    }
    if (g_seListener.active && v->seId >= 0 && v->seId < g_seDefCount) {
        mp6_msm3d_calc(&g_seListener, &v->emiPos, &v->emiDir, g_seDefs[v->seId].emiComp / 127.0f, &r);
        vol = r.vol;
        v->pan = mp6_msm3d_pan(r.xPan);
        v->gainL = (127 - v->pan) / 127.0f;
        v->gainR = v->pan / 127.0f;
        v->doppler14 = mp6_msm3d_doppler14(r.doppler);
    }
    /* No listener: CalcEmitter has none to hear it, so it is silent. */
    v->spGain = vol * v->emiFade;
    if (advance) v->emiDir.x = v->emiDir.y = v->emiDir.z = 0.0f;
}

s32 msmSeSetListener(Vec *pos, Vec *heading, float sndDist, float sndSpeed, MSM_SELISTENER *listener)
{
    Mp6Msm3dVec at = mp6_se_vec(pos);
    Mp6Msm3dVec to = mp6_se_vec(heading);
    int32_t flag = listener ? listener->flag : 0;

    mp6_lock();
    mp6_msm3d_listener_set(&g_seListener, &at, &to, sndDist, sndSpeed, flag,
                           listener ? listener->startDis : 0.0f,
                           listener ? listener->frontSurDis : 0.0f,
                           listener ? listener->backSurDis : 0.0f);
    mp6_unlock();
    return 0;
}

s32 msmSeUpdataListener(Vec *pos, Vec *heading)
{
    Mp6Msm3dVec at = mp6_se_vec(pos);
    Mp6Msm3dVec to = mp6_se_vec(heading);
    int r;

    mp6_lock();
    r = mp6_msm3d_listener_update(&g_seListener, &at, &to);
    mp6_unlock();
    return r == 0 ? 0 : MSM_LISTENER_NO_UPDATA;
}

void msmSeDelListener(void)
{
    mp6_lock();
    g_seListener.active = 0;
    mp6_unlock();
}

/* msmse.c: the handles of every playing instance of seId (CharFXStop stops
 * them all). The caller's array is MSM_ENTRY_SENO_MAX long, one per voice. */
s32 msmSeGetEntryID(s32 seId, int *seNo)
{
    int i, num = 0, cap;

    mp6_lock();
    cap = mp6_sfx_voice_cap();
    for (i = 0; i < cap; i++) {
        if (g_sfxVoice[i].active && g_sfxVoice[i].seId == seId) {
            if (seNo != NULL) seNo[num] = g_sfxVoice[i].no;
            num++;
        }
    }
    mp6_unlock();
    return num;
}

/* msmse.c: playing SEs; baseGrp TRUE counts only those outside the resident
 * base groups (HuAudSndGrpSetSet waits for them before a group swap). */
s32 msmSeGetNumPlay(BOOL baseGrp)
{
    uint16_t baseGids[MP6_MSM_MAX_SE_GROUPS];
    int baseGidCount = 0, i, j, num = 0, cap;

    if (baseGrp) {
        mp6_grp_lock();
        for (i = 0; i < MP6_MSM_MAX_SE_GROUPS; i++) {
            if (g_seGroups[i].inUse && g_seGroups[i].baseGrpF) baseGids[baseGidCount++] = g_seGroups[i].gid;
        }
        mp6_grp_unlock();
    }
    mp6_lock();
    cap = mp6_sfx_voice_cap();
    for (i = 0; i < cap; i++) {
        int isBase = 0;
        if (!g_sfxVoice[i].active) continue;
        for (j = 0; baseGrp && j < baseGidCount; j++) {
            if (g_sfxVoice[i].gid == baseGids[j]) { isBase = 1; break; }
        }
        if (!isBase) num++;
    }
    mp6_unlock();
    return num;
}

/* AI family: logging stubs with no audio effect. Four are THP DMA only
 * (behind THPInit's FALSE); the other three are a hardware streaming path the
 * msm engine never calls. */
u32 AIGetDMAStartAddr(void)
{
    return 0;
}

void AIInitDMA(u32 start_addr, u32 length)
{
}

AIDCallback AIRegisterDMACallback(AIDCallback callback)
{
    return NULL;
}

void AISetStreamPlayState(u32 state)
{
}

void AISetStreamVolLeft(u8 vol)
{
}

void AISetStreamVolRight(u8 vol)
{
}

void AIStartDMA(void)
{
}
