/* MP6 native port -- MP6_SND.msm sound-effect bank: header/SE-table
 * parsing, per-group fx->sample resolution (the macro walk that recovers each
 * fx's sample, authored note length, key group and volume envelope), and the
 * dynamic group load/unload core behind msmSysLoadGroup & co.
 *
 * Part of the msm engine split across msm_bridge.c (mixer, streams, SFX
 * playback, game-facing API), msm_bank.c (this file), msm_diag.c (opt-in
 * diagnostics/stress hooks) and msm_savestate.c. Shared state and helpers are
 * declared in msm_internal.h; the format writeup lives with the MsmSeGroup
 * and MsmFxEntry declarations there. */

#include "msm_internal.h"
#include "mp6_dvd_files.h" /* mp6_dvd_prefetch_range: a group's sample pool is fetched ahead */
#include "mp6_host_section.h" /* savestate carve-out -- see msm_bridge.c */

static char g_msmPath[512];
int g_msmReady;
uint32_t g_msmFileSize;
int g_msmSurroundF; /* MSM_INFO.surroundF: Surround output is allowed when nonzero */
MsmSeDef *g_seDefs;
int g_seDefCount;
MsmGrpInfo *g_grpInfo;
int g_grpInfoCount;
static uint32_t g_msmGrpDataOfs;  /* header.grpDataOfs */
static uint32_t g_msmSampOfsHdr;  /* header.sampOfs */
int g_baseGrpIdx[32];
int g_baseGrpNum;
static s32 g_sampSizeMaxBase;     /* max base-group sampSize == real sys.sampSize */
static s32 g_sampSizeMaxDyn;      /* max NON-base sampSize == real sys.sampSizeBase */

MsmSeGroup g_seGroups[MP6_MSM_MAX_SE_GROUPS];
static int g_grpLoadCounter = 1;
Mp6Mutex g_grpLock;

void mp6_grp_lock(void) { mp6_host_mutex_lock(&g_grpLock); }

void mp6_grp_unlock(void) { mp6_host_mutex_unlock(&g_grpLock); }

/* =======================================================================
 * MP6_SND.msm bank access + fx->sample resolution. See the
 * MsmSeGroup/MsmFxEntry declarations above for the full format writeup.
 * ======================================================================= */
BOOL msm_read_range(uint32_t offset, uint32_t length, void *dst)
{
    DVDFileInfo fi;
    BOOL ok;

    if (length == 0) return TRUE;
    if (!DVDOpen(g_msmPath, &fi)) {
        fprintf(stderr, "[AUDIO] msm_bridge: DVDOpen(\"%s\") failed\n", g_msmPath);
        return FALSE;
    }
    if (dst == NULL || length > (uint32_t)INT_MAX ||
        !mp6_msm_span_valid_u32(fi.length, offset, length)) {
        fprintf(stderr, "[AUDIO] msm_bridge: invalid .msm read span "
                "(offset=%u length=%u file=%u)\n",
                (unsigned)offset, (unsigned)length, (unsigned)fi.length);
        DVDClose(&fi);
        return FALSE;
    }
    ok = DVDReadPrio(&fi, dst, (s32)length, (s32)offset, 2);
    DVDClose(&fi);
    if (!ok) {
        fprintf(stderr, "[AUDIO] msm_bridge: DVDReadPrio (msm) failed (offset=%u length=%u)\n",
                (unsigned)offset, (unsigned)length);
    }
    return ok;
}

BOOL msm_read_sample(uint16_t gid, int grpIdx, uint32_t poolFileOfs, uint32_t offset,
                     uint32_t length, void *dst)
{
    MsmSeGroup *G;
    mp6_grp_lock();
    G = msm_se_group_find_by_gid(gid);
    if (G != NULL && G->grpIdx == grpIdx && G->samplePool != NULL &&
        mp6_msm_span_valid_u32(G->poolFilled, offset, length)) {
        memcpy(dst, G->samplePool + offset, length);
        mp6_grp_unlock();
        return TRUE;
    }
    mp6_grp_unlock();
    return msm_read_range(poolFileOfs + offset, length, dst);
}

/* =======================================================================
 * SE decode-ahead: a long sample decoded at play time took up to 3.9 ms on the
 * S22+. Once a group's pool is in memory, samples of at least
 * MP6_SE_DECODE_AHEAD_MIN frames decode ahead, MP6_SE_DECODE_AHEAD_SLICE ADPCM
 * frames per tick, into MsmSeGroup.decoded, and msmSePlay copies them. Same
 * decoder and history, so the PCM is identical (~12 MB for the base groups).
 * ======================================================================= */
#define MP6_SE_DECODE_AHEAD_MIN 32768u
#define MP6_SE_DECODE_AHEAD_SLICE 2048u

/* The coefficient table of an SDIR entry, or FALSE when it is not a
 * decodable ADPCM sample of the pool. */
static BOOL msm_sdir_adpcm(MsmSeGroup *G, uint32_t entry, uint32_t *offsetOut,
                           uint32_t *framesOut, MP6AdpcmCoefTable *coef)
{
    const uint8_t *s = G->blob + G->sdirOfs + (size_t)entry * 32;
    uint32_t hdrLength = be32(s + 0x10);
    uint32_t length = hdrLength & 0xFFFFFFu;
    uint32_t offset = be32(s + 4);
    uint64_t coefOff = (uint64_t)G->sdirOfs + be32(s + 0x1C);
    uint32_t frames = (length + 13) / 14;
    const uint8_t *coefBytes;
    int p;
    if ((hdrLength >> 24) != 0 || length < MP6_SE_DECODE_AHEAD_MIN ||
        !mp6_msm_span_valid_u32(G->sampPoolSize, offset, frames * 8) ||
        coefOff + 40 > G->blobSize || be16(G->blob + (size_t)coefOff) != 8u) {
        return FALSE;
    }
    coefBytes = G->blob + (size_t)coefOff + 8;
    for (p = 0; p < 8; p++) {
        coef->coef[p][0] = (int16_t)be16(coefBytes + (size_t)p * 4 + 0);
        coef->coef[p][1] = (int16_t)be16(coefBytes + (size_t)p * 4 + 2);
    }
    *offsetOut = offset;
    *framesOut = frames;
    return TRUE;
}

/* Bytes of sample pool read per tick, across all groups: the five base
 * groups' 6.2 MB are in within about 12 ticks of boot. */
#define MP6_SE_POOL_FILL_PER_TICK (512u * 1024u)

void msm_se_pool_fill(void)
{
    uint32_t budget = MP6_SE_POOL_FILL_PER_TICK;
    int g;
    mp6_grp_lock();
    for (g = 0; g < MP6_MSM_MAX_SE_GROUPS && budget > 0; g++) {
        MsmSeGroup *G = &g_seGroups[g];
        uint32_t n;
        if (!G->inUse || G->samplePool == NULL || G->poolFilled >= G->sampPoolSize) continue;
        n = G->sampPoolSize - G->poolFilled;
        if (n > budget) n = budget;
        if (!msm_read_range(G->sampPoolFileOfs + G->poolFilled, n, G->samplePool + G->poolFilled)) {
            free(G->samplePool); /* sounds of this group read the disc instead */
            G->samplePool = NULL;
            G->poolFilled = 0;
            continue;
        }
        G->poolFilled += n;
        budget -= n;
    }
    mp6_grp_unlock();
}

void msm_se_decode_ahead(void)
{
    uint32_t budget = MP6_SE_DECODE_AHEAD_SLICE;
    int g;
    mp6_grp_lock();
    for (g = 0; g < MP6_MSM_MAX_SE_GROUPS && budget > 0; g++) {
        MsmSeGroup *G = &g_seGroups[g];
        /* Only once the whole pool is in: entries are visited once. */
        if (!G->inUse || G->decoded == NULL || G->samplePool == NULL ||
            G->poolFilled < G->sampPoolSize) {
            continue;
        }
        while (budget > 0 && G->decodeEntry < G->sdirCount) {
            MP6AdpcmCoefTable coef;
            MP6AdpcmState state;
            uint32_t offset, frames, n;
            if (G->decoded[G->decodeEntry] != NULL ||
                !msm_sdir_adpcm(G, G->decodeEntry, &offset, &frames, &coef)) {
                G->decodeEntry++;
                continue;
            }
            if (G->decodeBuf == NULL) {
                G->decodeBuf = (int16_t *)malloc((size_t)frames * 14u * sizeof(int16_t));
                if (G->decodeBuf == NULL) { /* try again next tick */
                    budget = 0;
                    break;
                }
                G->decodeFrame = 0;
                G->decodeHist[0] = G->decodeHist[1] = 0;
            }
            n = frames - G->decodeFrame;
            if (n > budget) n = budget;
            state.hist1 = G->decodeHist[0];
            state.hist2 = G->decodeHist[1];
            mp6_dspadpcm_decode(G->samplePool + offset + (size_t)G->decodeFrame * 8, n, &coef, &state,
                                G->decodeBuf + (size_t)G->decodeFrame * 14u);
            G->decodeHist[0] = state.hist1;
            G->decodeHist[1] = state.hist2;
            G->decodeFrame += n;
            budget -= n;
            if (G->decodeFrame == frames) {
                G->decoded[G->decodeEntry++] = G->decodeBuf;
                G->decodeBuf = NULL;
            }
        }
    }
    mp6_grp_unlock();
}

int16_t *msm_copy_decoded(uint16_t gid, int grpIdx, uint32_t sdirIndex, uint32_t adpcmFrames,
                          uint8_t *firstByte)
{
    MsmSeGroup *G;
    int16_t *copy = NULL;
    uint32_t offset, frames;
    MP6AdpcmCoefTable coef;
    mp6_grp_lock();
    G = msm_se_group_find_by_gid(gid);
    if (G != NULL && G->grpIdx == grpIdx && G->decoded != NULL && sdirIndex < G->sdirCount &&
        G->decoded[sdirIndex] != NULL &&
        msm_sdir_adpcm(G, sdirIndex, &offset, &frames, &coef) && frames == adpcmFrames) {
        size_t bytes = (size_t)frames * 14u * sizeof(int16_t);
        copy = (int16_t *)malloc(bytes);
        if (copy != NULL) {
            memcpy(copy, G->decoded[sdirIndex], bytes);
            *firstByte = G->samplePool[offset];
        }
    }
    mp6_grp_unlock();
    return copy;
}

BOOL msm_group_span(MsmSeGroup *grp, uint64_t offset, uint64_t size, const char *what)
{
    if (offset > grp->blobSize || size > (uint64_t)grp->blobSize - offset) {
        if (!grp->parseError) {
            fprintf(stderr,
                    "[AUDIO] malformed .msm group idx=%d gid=%u: %s span "
                    "offset=%llu size=%llu escapes %u-byte blob\n",
                    grp->grpIdx, (unsigned)grp->gid, what,
                    (unsigned long long)offset, (unsigned long long)size,
                    (unsigned)grp->blobSize);
        }
        grp->parseError = 1;
        return FALSE;
    }
    return TRUE;
}

/* Appends to the OWNING GROUP's fx index (freed wholesale with the
 * group on unload -- see MsmFxEntry's own comment for why per-group), plus a
 * SPARSE MsmFxEnvRow for the rare fx whose macro compiled a volume program.
 * Takes the macro scan's whole result rather than one positional argument
 * per recovered field: the two structs carry the same facts, and a scalar
 * list this long is where a mis-ordered pair of same-typed flags hides. */
static BOOL add_fx_entry(MsmSeGroup *grp, uint16_t fxId, uint16_t sampleId,
                         uint8_t maxVoices, const MsmMacroScan *life)
{
    MsmFxEntry *e;
    if (grp->fxCount >= grp->fxCap) {
        int newCap = grp->fxCap ? grp->fxCap * 2 : 64;
        MsmFxEntry *n = (MsmFxEntry *)realloc(grp->fx, (size_t)newCap * sizeof(MsmFxEntry));
        if (!n) {
            fprintf(stderr,
                    "[AUDIO] msm group idx=%d gid=%u: out of memory growing FX index to %d entries\n",
                    grp->grpIdx, (unsigned)grp->gid, newCap);
            grp->parseError = 1; /* materialization must not publish a partial index */
            return FALSE;
        }
        grp->fx = n;
        grp->fxCap = newCap;
    }
    /* The envelope row is appended BEFORE fxCount rises, and its failure is
     * the same sticky parseError the fx index uses. A group must never be
     * published carrying an fx whose compiled program went missing: the fx
     * would then play at the pre-envelope FLAT gain, which for seId 1106 is
     * exactly the full-scale beep this feature exists to remove -- a silent
     * downgrade to the bug. The initial capacity is 4 because the whole disc
     * compiles ten programs across 115 groups (four in the widest group). */
    if (life->env.segCount != 0) {
        if (grp->fxEnvCount >= grp->fxEnvCap) {
            int newCap = grp->fxEnvCap ? grp->fxEnvCap * 2 : 4;
            MsmFxEnvRow *n = (MsmFxEnvRow *)realloc(grp->fxEnv,
                                                    (size_t)newCap * sizeof(MsmFxEnvRow));
            if (!n) {
                fprintf(stderr,
                        "[AUDIO] msm group idx=%d gid=%u: out of memory growing FX volume-envelope "
                        "table to %d rows\n", grp->grpIdx, (unsigned)grp->gid, newCap);
                grp->parseError = 1;
                return FALSE;
            }
            grp->fxEnv = n;
            grp->fxEnvCap = newCap;
        }
        grp->fxEnv[grp->fxEnvCount].fxIndex = grp->fxCount;
        grp->fxEnv[grp->fxEnvCount].env = life->env;
        grp->fxEnvCount++;
    }
    e = &grp->fx[grp->fxCount];
    memset(e, 0, sizeof(*e));
    e->fxId = fxId;
    e->sampleId = sampleId;
    e->lifeMs = life->lifeMs;
    e->keyGroup = life->keyGroup;
    e->keyGroupKill = life->keyGroupKill;
    e->maxVoices = maxVoices;
    grp->fxCount++;
    return TRUE;
}

/* The compiled volume program for the fx at `fxIndex` in this group's fx[], or
 * NULL for the overwhelming majority that have none -- which the caller must
 * treat exactly as segCount 0, because that is what an absent row means (see
 * MsmFxEnvRow). Read-only; the caller owns whatever lock protects `grp`. */
const Mp6MsmSeEnv *msm_se_group_fx_env(const MsmSeGroup *grp, int fxIndex)
{
    int i;
    for (i = 0; i < grp->fxEnvCount; i++) {
        if (grp->fxEnv[i].fxIndex == fxIndex) return &grp->fxEnv[i].env;
    }
    return NULL;
}

/* GROUP_DATA linked list @ blob+projOfs -- nextOff is BASE-relative to
 * projOfs (see msm_internal.h's MsmSeGroup format comment). Finds the entry whose own
 * `id` field matches targetGid; *outOff receives its offset (relative to
 * blob+projOfs, i.e. the absolute address is blob+projOfs+*outOff). */
BOOL msm_find_group_data(MsmSeGroup *grp, uint16_t targetGid, uint32_t *outOff)
{
    uint32_t off = 0;
    int guard = 0;

    for (;;) {
        uint64_t abs = (uint64_t)grp->projOfs + off;
        const uint8_t *g;
        if (!msm_group_span(grp, abs, 0x28, "GROUP_DATA")) return FALSE;
        g = grp->blob + (size_t)abs;
        uint32_t nextOff = be32(g + 0);
        uint16_t id = (uint16_t)be16(g + 4);
        if (id == targetGid) {
            *outOff = off;
            return TRUE;
        }
        if (nextOff == 0xFFFFFFFFu) return FALSE;
        if (nextOff == off || ++guard > 64) {
            grp->parseError = 1;
            return FALSE;
        }
        off = nextOff; /* base-relative -- replaces, does not accumulate */
    }
}

/* MEM_DATA pool lists at poolOfs + POOL_DATA.<which>Off (macro 0, curve 4,
 * keymap 8, layer 0xC; 0 = no such list). nextOff is self-relative here
 * (GetPoolAddr). Node ids carry their type tag (0x4000 keymap, 0x8000 layer). */
const uint8_t *msm_pool_find_node(MsmSeGroup *grp, uint32_t listOfsField, uint16_t nodeId)
{
    const uint8_t *poolBase;
    uint32_t off;
    int guard = 0;

    if (listOfsField > 0xC || !msm_group_span(grp, grp->poolOfs, 16, "POOL_DATA")) return NULL;
    poolBase = grp->blob + grp->poolOfs;
    off = be32(poolBase + listOfsField);
    if (off == 0) return NULL; /* absent list */
    if (off < 16) {
        grp->parseError = 1; /* must begin after the 4-offset POOL_DATA header */
        return NULL;
    }
    for (;;) {
        uint64_t abs = (uint64_t)grp->poolOfs + off;
        const uint8_t *m;
        if (!msm_group_span(grp, abs, 8, "MEM_DATA")) return NULL;
        m = grp->blob + (size_t)abs;
        uint32_t nextOff = be32(m + 0);
        uint16_t id = (uint16_t)be16(m + 4);
        if (id == nodeId) return m;
        if (nextOff == 0xFFFFFFFFu) return NULL;
        if (++guard > 4096) {
            grp->parseError = 1;
            return NULL;
        }
        if (nextOff == 0 || (uint64_t)off + nextOff > UINT32_MAX) {
            grp->parseError = 1;
            return NULL;
        }
        off += nextOff; /* self-relative -- accumulates */
    }
}

/* First StartSample (0x10) in a macro's MSTEPs: sample id = (para[0] >> 8) &
 * 0xffff. *outLifeMs is the authored note length: the Wait (0x04) / WaitMs
 * (0x07) steps after it, up to EndOfMacro (0x00) or Stop (0x01), the opcodes
 * that free the voice. A wait's duration is (u16)(para[1] >> 16), bit 8 of
 * para[1] selects ms over ticks, 0xFFFF waits for keyoff. Anything not exactly
 * reproducible (keyoff or tick waits, branches, no end in range) leaves 0.
 *
 * The volume envelope compiles on the same walk and clock. Besides the
 * per-opcode rules in msm_safe.h it is dropped (segCount 0) for: any 0x0c/0x16/0x21 (ADSR/DLS), branches after StartSample, a ramp
 * before StartSample (an instant set is fine), a move after time stops being
 * known, more than MP6_MSM_SE_ENV_MAX_SEGS moves or overlapping ones. StopSample
 * and KeyOff (0x11/0x12) are ignored: no fx in the bank sets an ADSR, so they
 * move no volume, and every fx ends with them. */
static BOOL find_macro_first_sample(MsmSeGroup *grp, uint16_t macroId,
                                    uint16_t *outSampleId, MsmMacroScan *outLife)
{
    const uint8_t *m = msm_pool_find_node(grp, 0 /* POOL_DATA.macroOff */, macroId);
    const uint8_t *steps;
    int i;
    int started = 0;
    /* Accumulated straight into the caller's struct rather than into a dozen
     * scalars copied out again at each of the three exits below -- that shape
     * is precisely where a newly-added field gets published on one exit path
     * and silently zeroed on the other two. */
    MsmMacroScan sc;
    uint32_t lifeMs = 0;
    int lifeUsable = 1;
    /* Volume-envelope compilation state; see this function's header comment.
     * The program is built here and published only if nothing refused it. */
    Mp6MsmSeEnv env;
    int envUsable = 1;
    int envTimeKnown = 1;                  /* ms since StartSample is still exact */
    uint32_t envMs = 0;                    /* ms since StartSample */
    uint32_t envPrevEndMs = 0;             /* end of the last emitted move */
    uint32_t curVol = MP6_MSM_ENV_UNITY;   /* running 16.16 volume; starts at the
                                            * modelled orgVolume (full scale) */

    memset(&sc, 0, sizeof(sc));
    memset(&env, 0, sizeof(env));
    if (outLife) *outLife = sc;
    if (!m) return FALSE;
    steps = m + 8;
    for (i = 0; i < 64; i++) {
        uint64_t stepOff = (uint64_t)(steps - grp->blob) + (size_t)i * 8;
        uint32_t p0, p1;
        uint8_t opcode;
        if (started) {
            /* Past the StartSample the walk exists only to MEASURE, so it
             * must be silent and side-effect free: msm_group_span sets the
             * group's sticky parseError, which would reject an otherwise
             * perfectly loadable group just because a macro's step array
             * runs to the very end of the blob. Stop quietly instead --
             * the fx entry is already earned, only lifeMs is lost. */
            if (stepOff > grp->blobSize || (uint64_t)8 > (uint64_t)grp->blobSize - stepOff) break;
        } else if (!msm_group_span(grp, stepOff, 8, "macro MSTEP")) {
            return FALSE;
        }
        p0 = be32(steps + (size_t)i * 8);
        p1 = be32(steps + (size_t)i * 8 + 4);
        opcode = (uint8_t)(p0 & 0x7Fu);
        if (opcode == 0x10 && !started) {
            started = 1;
            *outSampleId = (uint16_t)((p0 >> 8) & 0xFFFFu);
            /* Whatever the pre-StartSample steps left the volume at is the
             * level the sample BEGINS at, so it is the program's first move --
             * an instantaneous one at time zero. This is not a corner case: it
             * is how MP6 authors a muted fx (seId 1106's macro 0x6a scales the
             * volume to 0 from orgVolume in the step immediately before its
             * StartSample), and skipping it is exactly what made that SE a
             * full-scale beep in this port. A level that never moved off full
             * scale emits nothing, so those voices stay bit-identical. */
            if (curVol != MP6_MSM_ENV_UNITY) {
                float mTo = 1.0f;
                if (!mp6_msm_env_mul_from_vol(curVol, &mTo)) {
                    envUsable = 0;
                } else {
                    Mp6MsmEnvSeg *seg = &env.seg[env.segCount++];
                    seg->startMs = 0;
                    seg->durMs = 0;
                    seg->from = 1.0f;
                    seg->to = mTo;
                }
            }
        }
        if (opcode == 0x0 || opcode == 0x1) { /* EndOfMacro / Stop -> voiceFree() */
            if (started && lifeUsable) sc.lifeMs = lifeMs;
            break;
        }
        if (opcode == 0x4 || opcode == 0x7) {
            uint32_t w = (p1 >> 16) & 0xFFFFu;
            /* mcmdWait's own "random duration" bit: the real wait is
             * sndRand() % w, so the authored number is an UPPER bound, not
             * the duration. */
            int randWait = ((p0 >> 16) & 1u) != 0;
            if (w == 0xFFFFu) {
                lifeUsable = 0; /* held -- resumed by keyoff and/or sample end */
                envTimeKnown = 0; /* resumes at an unknowable moment */
            } else if (opcode == 0x7 || ((p1 >> 8) & 1u)) {
                if (started) lifeMs += w;
                /* For the ENVELOPE's clock this is only usable when the wait
                 * is (a) a plain relative one -- mcmdWait's ((u8)para[1] & 1)
                 * bit re-bases the deadline on macStartTime instead of adding
                 * to it -- and (b) not the random variant. A zero duration is
                 * fine: mcmdWait returns without waiting at all. */
                if (started) {
                    if (randWait || (p1 & 1u)) envTimeKnown = 0;
                    else envMs += w;
                }
            } else {
                lifeUsable = 0; /* tempo-scaled tick wait -- not knowable here */
                envTimeKnown = 0;
            }
        } else if (opcode == 0x2 || opcode == 0x3 || opcode == 0x5 ||
                   opcode == 0x6 || opcode == 0x8 || opcode == 0xA ||
                   opcode == 0x13 || opcode == 0x24 || opcode == 0x25) {
            lifeUsable = 0; /* conditional / loop / goto / call -- not linear */
            /* A backward jump can re-run a volume move at a time this
             * straight-line reader never visits, so the program is not
             * merely incomplete past this point -- it is wrong. */
            if (started) envUsable = 0;
        } else if (opcode == 0x59) {
            /* mcmdSetKeyGroup -- see MsmFxEntry.keyGroup. */
            sc.keyGroup = (uint8_t)((p0 >> 8) & 0xFFu);
            sc.keyGroupKill = (uint8_t)(((p0 >> 16) & 0xFFu) != 0);
        } else if (opcode == 0x0C || opcode == 0x16 || opcode == 0x21) {
            /* SetADSR / SetADSRFromCtrl / ScaleVolumeDLS: a real ADSR state
             * machine, not a linear move. */
            envUsable = 0;
        } else if (opcode == 0x0D || opcode == 0x0F || opcode == 0x14) {
            uint32_t vFrom = 0, vTo = 0, durMs = 0;
            if (!mp6_msm_env_vol_step(opcode, p0, p1, curVol, MP6_MSM_ENV_UNITY,
                                      &vFrom, &vTo, &durMs)) {
                envUsable = 0; /* bias byte, real curve, or tick-timed ramp */
            } else if (!started) {
                /* Before the sample exists an instantaneous set only moves the
                 * running level, which the StartSample step above then emits
                 * as the program's move at time zero; a RAMP would still be
                 * moving when the sample begins, which is not expressible as
                 * a segment measured from the StartSample. */
                if (durMs != 0) envUsable = 0;
                else curVol = vTo;
            } else if (!envTimeKnown || env.segCount >= MP6_MSM_SE_ENV_MAX_SEGS) {
                envUsable = 0;
            } else if (envMs < envPrevEndMs) {
                /* The engine would restart this move from wherever the
                 * previous ramp had actually got to (synth.c keeps ramping
                 * envCurrent while the macro runs on), a value this reader
                 * does not compute. */
                envUsable = 0;
            } else {
                float mFrom = 1.0f, mTo = 1.0f;
                if (!mp6_msm_env_mul_from_vol(vFrom, &mFrom) ||
                    !mp6_msm_env_mul_from_vol(vTo, &mTo)) {
                    envUsable = 0;
                } else {
                    Mp6MsmEnvSeg *seg = &env.seg[env.segCount++];
                    seg->startMs = envMs;
                    seg->durMs = durMs;
                    seg->from = mFrom;
                    seg->to = mTo;
                    envPrevEndMs = envMs + durMs;
                    curVol = vTo;
                }
            }
        }
    }
    if (envUsable && env.segCount > 0) sc.env = env;
    if (outLife) *outLife = sc;
    return started ? TRUE : FALSE;
}

/* FX_TAB.macro's top two bits pick the object table, as synth.c does:
 *   0x0000 a macro: its first StartSample.
 *   0x4000 a keymap: 128 8-byte entries; take [key & 0x7f], apply its
 *          transpose and recurse (a macro or a layer, never a keymap).
 *   0x8000 a layer: num, then 12-byte rows; the engine starts every row
 *          covering the key, this starts the first only and logs the rest.
 * depth bounds recursion (keymap -> layer -> macro at most). */
BOOL msm_resolve_first_sample(MsmSeGroup *grp, uint16_t objId, int key, int depth,
                          uint16_t *outSampleId, MsmMacroScan *outLife)
{
    if (outLife) memset(outLife, 0, sizeof(*outLife));
    if (depth <= 0) return FALSE;
    if (key < 0) key = 0;
    if (key > 127) key = 127;

    switch (objId & 0xC000) {
    case 0x0000:
        return find_macro_first_sample(grp, objId, outSampleId, outLife);

    case 0x4000: { /* KEYMAP */
        const uint8_t *m = msm_pool_find_node(grp, 8 /* POOL_DATA.keymapOff */, objId);
        const uint8_t *entry;
        uint16_t subId;
        int8_t transpose;
        if (!m) return FALSE;
        entry = m + 8 + (size_t)(key & 0x7f) * 8;
        if (!msm_group_span(grp, (uint64_t)(entry - grp->blob), 8, "KEYMAP entry")) return FALSE;
        subId = (uint16_t)be16(entry + 0);
        transpose = (int8_t)entry[2];
        if (subId == 0xFFFF || (subId & 0xC000) == 0x4000) return FALSE; /* StartKeymap's own guard */
        return msm_resolve_first_sample(grp, subId, key + transpose, depth - 1, outSampleId,
                                    outLife);
    }

    case 0x8000: { /* LAYER */
        const uint8_t *m = msm_pool_find_node(grp, 0xC /* POOL_DATA.layerOff */, objId);
        uint32_t num, i;
        BOOL resolved = FALSE;
        if (!m) return FALSE;
        if (!msm_group_span(grp, (uint64_t)(m - grp->blob), 12, "LAYER header")) return FALSE;
        num = be32(m + 8);
        if (num > 128) {
            grp->parseError = 1;
            return FALSE; /* implausible -- refuse to walk garbage */
        }
        if (!msm_group_span(grp, (uint64_t)(m - grp->blob) + 12,
                        (uint64_t)num * 12, "LAYER rows")) return FALSE;
        for (i = 0; i < num; i++) {
            const uint8_t *row = m + 12 + (size_t)i * 12;
            uint16_t subId = (uint16_t)be16(row + 0);
            uint8_t keyLow = row[2], keyHigh = row[3];
            int8_t transpose = (int8_t)row[4];
            if (subId == 0xFFFF || key < keyLow || key > keyHigh) continue;
            if (!resolved) {
                resolved = msm_resolve_first_sample(grp, subId, key + transpose, depth - 1,
                                               outSampleId, outLife);
            }
        }
        return resolved;
    }

    default: /* 0xC000 -- no such object table in this format */
        return FALSE;
    }
}

/* Reads a type==1 (FX) GROUP_DATA entry's own FX_DATA table (its union @
 * offset 0x1C is fx.tableOff when type==1) and resolves every FX_TAB
 * entry's sample via find_macro_first_sample, appending each successful
 * resolution to the OWNING GROUP's fx index (per-group, so unload takes
 * exactly its own entries with it). */
static void resolve_fx_table(MsmSeGroup *grp, uint32_t groupDataOff)
{
    const uint8_t *prjBase;
    const uint8_t *g;
    uint16_t type;
    uint32_t fxTableOff;
    const uint8_t *fxBase;
    uint16_t fxNum, i;

    if (!msm_group_span(grp, grp->projOfs, 1, "project base") ||
        !msm_group_span(grp, (uint64_t)grp->projOfs + groupDataOff, 0x28, "FX GROUP_DATA")) return;
    prjBase = grp->blob + grp->projOfs;
    g = prjBase + groupDataOff;
    type = (uint16_t)be16(g + 6);
    if (type != 1) return; /* song/sequencer group, not an FX group -- no FX_DATA to read */
    fxTableOff = be32(g + 0x1C);
    if (!msm_group_span(grp, (uint64_t)grp->projOfs + fxTableOff, 4, "FX_DATA header")) return;
    fxBase = prjBase + fxTableOff;
    fxNum = (uint16_t)be16(fxBase + 0);
    if (!msm_group_span(grp, (uint64_t)grp->projOfs + fxTableOff + 4,
                    (uint64_t)fxNum * 10, "FX_DATA entries")) return;
    for (i = 0; i < fxNum; i++) {
        const uint8_t *e = fxBase + 4 + (size_t)i * 10;
        uint16_t fid = (uint16_t)be16(e + 0);
        uint16_t objId = (uint16_t)be16(e + 2); /* macro OR keymap/layer -- see msm_resolve_first_sample */
        uint8_t key = e[8];                     /* FX_TAB.key -- selects keymap entries/layer rows */
        uint16_t sampleId;
        MsmMacroScan life;
        memset(&life, 0, sizeof(life));
        if (msm_resolve_first_sample(grp, objId, key, 4, &sampleId, &life)) {
            if (!add_fx_entry(grp, fid, sampleId, e[4], &life)) return;
        }
    }
}

/* Put an fx's envelope on a starting voice, or leave it neutral. A timed
 * program needs a monotonic sample index, so it is installed only on
 * one-shots (msmSePlay calls this after flattening loops). A constant program
 * also goes on looping voices: the bank's muted fx are one ScaleVolume before
 * a looping sample. */
void mp6_se_install_env(const Mp6MsmSeEnv *env, const MsmSampleInfo *info,
                        int loopMode, Mp6MsmEnvPlan *out)
{
    uint32_t rate;
    memset(out, 0, sizeof(*out));
    if (env == NULL || env->segCount == 0) return;
    if (loopMode != 0 && !mp6_msm_env_is_constant(env)) return;
    rate = info->sampleRateHz ? info->sampleRateHz : MP6_MSM_OUT_RATE;
    if (!mp6_msm_env_plan(env, rate, out)) memset(out, 0, sizeof(*out));
}

/* Authored note length in native frames for a loop-flagged sample with a
 * linear macro duration, else 0 (play as before). msmSePlay flattens the loop
 * with it, and the savestate validator uses the same bound. */
uint32_t mp6_se_authored_note_frames(const MsmSampleInfo *info, uint32_t lifeMs, int loopMode)
{
    uint32_t rate;
    uint64_t frames;
    if (loopMode <= 0 || lifeMs == 0 || info == NULL) return 0;
    rate = info->sampleRateHz ? info->sampleRateHz : MP6_MSM_OUT_RATE;
    frames = ((uint64_t)lifeMs * rate + 999u) / 1000u;
    if (frames == 0 || !mp6_msm_decode_budget_valid(frames, 4u)) return 0;
    return (uint32_t)frames;
}

/* SDIR_DATA linear list @ blob+sdirOfs, terminated by id==0xffff. */
BOOL msm_lookup_sdir(MsmSeGroup *grp, uint16_t sampleId, MsmSampleInfo *out)
{
    uint32_t off = 0;

    for (;;) {
        uint64_t abs = (uint64_t)grp->sdirOfs + off;
        const uint8_t *s;
        if (!msm_group_span(grp, abs, 2, "SDIR terminator/entry")) return FALSE;
        s = grp->blob + grp->sdirOfs;
        uint16_t id = (uint16_t)be16(s + off + 0);
        if (id == 0xFFFFu) return FALSE;
        if (!msm_group_span(grp, abs, 32, "SDIR entry")) return FALSE;
        if (id == sampleId) {
            uint32_t hdrInfo = be32(s + off + 0xC);
            out->sdirIndex = off / 32;
            uint32_t hdrLength = be32(s + off + 0x10);
            out->offset = be32(s + off + 4);
            out->length = hdrLength & 0xFFFFFFu; /* PCM samples -- see MsmSampleInfo */
            out->compType = (uint8_t)(hdrLength >> 24);
            out->coefTableRelOfs = be32(s + off + 0x1C); /* SDIR_DATA.extraData */
            out->sampleRateHz = hdrInfo & 0xFFFFu;
            out->loopStart = be32(s + off + 0x14);  /* SAMPLE_HEADER.loopOffset */
            out->loopLength = be32(s + off + 0x18); /* SAMPLE_HEADER.loopLength */
            return TRUE;
        }
        if (off > UINT32_MAX - 32) {
            grp->parseError = 1;
            return FALSE;
        }
        off += 32;
    }
}

/* Validate every authored SDIR entry while the group is loaded, not merely
 * the first sample a later msmSePlay happens to request. This keeps corrupt
 * offsets in dormant/rare SFX from surviving initialization and turning into
 * a delayed out-of-bounds read. Unsupported compression types are still
 * allowed (msmSePlay reports them as unsupported); their codec-specific byte
 * sizing is unknown here, so only the common 32-byte directory entry is
 * checked for those. */
static BOOL validate_sdir(MsmSeGroup *grp)
{
    uint32_t off = 0;

    for (;;) {
        uint64_t abs = (uint64_t)grp->sdirOfs + off;
        const uint8_t *s;
        uint16_t id;
        uint32_t hdrLength;
        uint32_t length;
        uint8_t compType;

        if (!msm_group_span(grp, abs, 2, "SDIR terminator/entry")) return FALSE;
        s = grp->blob + (size_t)abs;
        id = (uint16_t)be16(s + 0);
        if (id == 0xFFFFu) return TRUE;
        if (!msm_group_span(grp, abs, 32, "SDIR entry")) return FALSE;

        hdrLength = be32(s + 0x10);
        length = hdrLength & 0xFFFFFFu;
        compType = (uint8_t)(hdrLength >> 24);
        if (compType == 0) {
            uint32_t sampleOff = be32(s + 4);
            uint32_t coefRel = be32(s + 0x1C);
            uint32_t adpcmFrames;
            uint32_t byteLen;
            uint32_t loopEnd;
            uint64_t coefOff;

            if (length == 0) {
                fprintf(stderr, "[AUDIO] malformed .msm group idx=%d gid=%u: "
                                "SDIR sample %u has zero length\n",
                        grp->grpIdx, (unsigned)grp->gid, (unsigned)id);
                grp->parseError = 1;
                return FALSE;
            }
            adpcmFrames = (length + 13u) / 14u;
            byteLen = adpcmFrames * 8u; /* length is 24-bit, so this cannot overflow */
            if (!mp6_msm_span_valid_u32(grp->sampPoolSize, sampleOff, byteLen)) {
                fprintf(stderr, "[AUDIO] malformed .msm group idx=%d gid=%u: "
                                "SDIR sample %u span %#x+%#x escapes %#x-byte pool\n",
                        grp->grpIdx, (unsigned)grp->gid, (unsigned)id,
                        (unsigned)sampleOff, (unsigned)byteLen,
                        (unsigned)grp->sampPoolSize);
                grp->parseError = 1;
                return FALSE;
            }
            coefOff = (uint64_t)grp->sdirOfs + coefRel;
            if (!msm_group_span(grp, coefOff, 40, "ADPCM coefficient block")) return FALSE;
            if (be16(grp->blob + (size_t)coefOff) != 8u) {
                fprintf(stderr, "[AUDIO] malformed .msm group idx=%d gid=%u: "
                                "SDIR sample %u coefficient count is not 8\n",
                        grp->grpIdx, (unsigned)grp->gid, (unsigned)id);
                grp->parseError = 1;
                return FALSE;
            }
            if (mp6_msm_loop_bounds(length, be32(s + 0x14), be32(s + 0x18),
                                    &loopEnd) < 0) {
                fprintf(stderr, "[AUDIO] malformed .msm group idx=%d gid=%u: "
                                "SDIR sample %u has invalid loop bounds\n",
                        grp->grpIdx, (unsigned)grp->gid, (unsigned)id);
                grp->parseError = 1;
                return FALSE;
            }
        }
        off += 32u;
    }
}

/* =======================================================================
 * Dynamic groups: the load/unload core behind msmSysLoadGroup & co. and the
 * base-group loads.
 *
 * HuAudSndGrpSetSet does DelGroupAll, GetSampSize, mallocs a staging buffer,
 * LoadGroup, then frees it; the buffer is ignored here (ARAM staging on
 * hardware). Boot loads MSM_GRP_MENU before the opening, and every overlay
 * switch sets its own group (omWatchOverlayProc -> HuAudDllSndGrpSet).
 *
 * grpId is a grpInfo index (MSM_GRP_*), not a gid; this disc's grpSet table is
 * empty. Loading reads the metadata blob, builds the group's fx-to-sample
 * index and records where its samples live; unloading frees them (voices
 * carry their own PCM). The engine's ARAM stack modes don't apply to flat host
 * memory; the game runs MSM_GROUP_LOAD_AUTO, which is find-a-free-slot.
 * ======================================================================= */

/* g_grpLock must be held. Returns the loaded group owning `gid`, or NULL. */
MsmSeGroup *msm_se_group_find_by_gid(uint16_t gid)
{
    int i;
    for (i = 0; i < MP6_MSM_MAX_SE_GROUPS; i++) {
        if (g_seGroups[i].inUse && g_seGroups[i].gid == gid) return &g_seGroups[i];
    }
    return NULL;
}


/* g_grpLock must be held. Frees everything the slot owns. */
void msm_se_group_unload(MsmSeGroup *G)
{
    uint32_t i;
    for (i = 0; G->decoded != NULL && i < G->sdirCount; i++) free(G->decoded[i]);
    free(G->decoded);
    free(G->decodeBuf);
    free(G->blob);
    free(G->samplePool);
    free(G->fx);
    free(G->fxEnv);
    memset(G, 0, sizeof(*G));
}

/* Materialize one grpInfo entry into caller-owned storage without publishing
 * it in g_seGroups.  Runtime loads use this and then publish a slot; savestate
 * preflight uses the same parser on a temporary group to validate an active
 * voice's exact sample/loop bounds even when its captured scene group is not
 * resident in the later live process. */
s32 msm_se_group_materialize(MsmSeGroup *G, int grpIdx, int baseGrpF,
                         int dynBaseF, const char *why)
{
    const MsmGrpInfo *gi;
    uint32_t groupDataOff;

    if (G == NULL || grpIdx <= 0 || grpIdx >= g_grpInfoCount) return MP6_MSM_ERR_64;
    gi = &g_grpInfo[grpIdx];
    if (gi->dataSize < 12 ||
        (uint64_t)g_msmGrpDataOfs + gi->dataOfs > UINT32_MAX ||
        !mp6_msm_span_valid_u32(g_msmFileSize,
                                (uint32_t)((uint64_t)g_msmGrpDataOfs + gi->dataOfs),
                                gi->dataSize)) {
        fprintf(stderr, "[AUDIO] se_group_materialize(%s): grpIdx=%d gid=%u has an invalid data blob\n",
                why, grpIdx, (unsigned)gi->gid);
        return MSM_ERR_INVALIDFILE;
    }

    memset(G, 0, sizeof(*G));
    G->blob = (uint8_t *)malloc(gi->dataSize);
    if (!G->blob) return MSM_ERR_OUTOFMEM;
    if (!msm_read_range((uint32_t)((uint64_t)g_msmGrpDataOfs + gi->dataOfs),
                        gi->dataSize, G->blob)) {
        msm_se_group_unload(G);
        return MSM_ERR_READFAIL;
    }
    G->gid = gi->gid;
    G->grpIdx = grpIdx;
    G->blobSize = gi->dataSize;
    G->poolOfs = be32(G->blob + 0);
    G->projOfs = be32(G->blob + 4);
    G->sdirOfs = be32(G->blob + 8);
    G->sampPoolFileOfs = g_msmSampOfsHdr + gi->sampOfs;
    G->sampPoolSize = gi->sampSize;
    G->baseGrpF = baseGrpF;
    G->dynBaseF = dynBaseF;

    if (G->poolOfs < 12 || G->projOfs < 12 || G->sdirOfs < 12 ||
        !msm_group_span(G, G->poolOfs, 16, "POOL_DATA") ||
        !msm_group_span(G, G->projOfs, 0x28, "project GROUP_DATA") ||
        !msm_group_span(G, G->sdirOfs, 2, "SDIR table") ||
        !validate_sdir(G)) {
        msm_se_group_unload(G);
        return MSM_ERR_INVALIDFILE;
    }
    if (msm_find_group_data(G, gi->gid, &groupDataOff)) {
        resolve_fx_table(G, groupDataOff);
    }
    if (G->parseError) {
        msm_se_group_unload(G);
        return MSM_ERR_INVALIDFILE;
    }
    G->inUse = 1;
    return 0;
}

/* g_grpLock must be held. Loads grpInfo[grpIdx] into a free slot (dedup'd
 * by gid, matching the real msmSysCheckLoadGroupID). Returns 0 or a real
 * MSM_ERR_* value. `why` tags the log line with the caller. */
static s32 se_group_load(int grpIdx, int baseGrpF, int dynBaseF, const char *why)
{
    const MsmGrpInfo *gi;
    MsmSeGroup *G;
    MsmSeGroup *existing;
    s32 materializeResult;
    int slot;

    if (grpIdx <= 0 || grpIdx >= g_grpInfoCount) {
        /* index 0 is the reserved/sentinel grpInfo slot on real hardware too
         * (src/msm/msmsys.c's msmSysLoadGroupBase rejects grpId<1) */
        fprintf(stderr, "[AUDIO] se_group_load(%s): grpIdx=%d out of range (1..%d) -- MSM_ERR_64\n",
                why, grpIdx, g_grpInfoCount - 1);
        return MP6_MSM_ERR_64;
    }
    gi = &g_grpInfo[grpIdx];

    existing = msm_se_group_find_by_gid(gi->gid);
    if (existing) {
        /* Already loaded -- the real engine's msmSysCheckLoadGroupID returns
         * success without reloading. If a plain-loaded group is re-requested
         * as a BASE group, promote the flags (keeps msmSysDelGroupAll from
         * dropping something the game just declared always-resident). */
        if (baseGrpF && !existing->baseGrpF) {
            existing->baseGrpF = 1;
            existing->dynBaseF = dynBaseF;
        }
        return 0;
    }

    for (slot = 0; slot < MP6_MSM_MAX_SE_GROUPS; slot++) {
        if (!g_seGroups[slot].inUse) break;
    }
    if (slot == MP6_MSM_MAX_SE_GROUPS) {
        fprintf(stderr, "[AUDIO] se_group_load(%s): all %d group slots busy -- MSM_ERR_STACK_OVERFLOW "
                "(real caps: %d base + stackA/B, see init log)\n", why, MP6_MSM_MAX_SE_GROUPS, g_baseGrpNum);
        return MP6_MSM_ERR_STACK_OVERFLOW;
    }

    G = &g_seGroups[slot];
    {
        uint64_t traceStart = mp6_load_trace_begin();
        materializeResult = msm_se_group_materialize(G, grpIdx, baseGrpF, dynBaseF, why);
        if (materializeResult == 0 && G->sampPoolSize != 0 &&
            mp6_msm_span_valid_u32(g_msmFileSize, G->sampPoolFileOfs, G->sampPoolSize)) {
            /* The sample pool comes in with the group, as the real engine
             * loads it into ARAM, but over the next ticks (msm_se_pool_fill)
             * rather than inside this load; where reads are round trips (the
             * web) the whole range is fetched ahead now. Until a sample's
             * bytes are in, starting it reads the disc as before. */
            G->samplePool = (uint8_t *)malloc(G->sampPoolSize);
            G->poolFilled = 0;
            if (G->samplePool != NULL) {
                mp6_dvd_prefetch_range(g_msmPath, G->sampPoolFileOfs, G->sampPoolSize);
            }
        }
        if (G->samplePool != NULL) {
            const uint8_t *sdir = G->blob + G->sdirOfs;
            while (be16(sdir + (size_t)G->sdirCount * 32) != 0xFFFFu) G->sdirCount++; /* validate_sdir walked it */
            G->decoded = (int16_t **)calloc(G->sdirCount ? G->sdirCount : 1, sizeof(int16_t *));
        }
        mp6_load_trace_end(traceStart, MP6_LOAD_SEGROUP, gi->dataSize);
    }
    if (materializeResult != 0) return materializeResult;
    G->loadOrder = g_grpLoadCounter++;

    return 0;
}

/* Parses MP6_SND.msm (header -> MSM_INFO's baseGrp[] -> SE table -> each
 * base group's own data blob -> its FX_DATA -> per-group fx index). Called
 * once from msmSysInit, alongside the existing .pdt parse. Failure is loud
 * (stderr) but never fatal -- SFX simply stay silent, matching msmSysInit's
 * own existing "never block boot over an optional audio feature" policy. */

void msm_se_bank_init(const char *msmPath)
{
    uint8_t hdr[0x60];
    uint8_t infoBuf[64];
    uint32_t infoOfs, infoSize, seOfs, seSize, grpInfoOfs, grpInfoSize;
    uint32_t grpDataOfs, grpDataSize, sampOfsHdr, sampSizeHdr;
    int baseGrpNum, i;
    uint8_t baseGrpIdx[32];

    mp6_grp_lock();
    g_msmReady = 0;
    free(g_seDefs); g_seDefs = NULL; g_seDefCount = 0;
    free(g_grpInfo); g_grpInfo = NULL; g_grpInfoCount = 0;
    g_baseGrpNum = 0;
    g_msmFileSize = 0;
    g_sampSizeMaxBase = g_sampSizeMaxDyn = 0;
    for (i = 0; i < MP6_MSM_MAX_SE_GROUPS; i++) {
        if (g_seGroups[i].inUse) msm_se_group_unload(&g_seGroups[i]);
    }
    mp6_grp_unlock();

    if (!msmPath) {
        printf("[AUDIO] msm_se_bank_init: no msmPath given -- SFX stay silent\n");
        return;
    }
    {
        size_t n = strlen(msmPath);
        if (n >= sizeof(g_msmPath)) {
            fprintf(stderr, "[AUDIO] msm_se_bank_init: msmPath too long (%zu bytes) -- SFX stay silent\n", n);
            return;
        }
        memcpy(g_msmPath, msmPath, n + 1);
    }

    if (!msm_audio_file_size(g_msmPath, &g_msmFileSize) || g_msmFileSize < sizeof(hdr)) {
        fprintf(stderr, "[AUDIO] msm_se_bank_init: .msm is missing or shorter than its header\n");
        return;
    }

    if (!msm_read_range(0, sizeof(hdr), hdr)) {
        printf("[AUDIO] msm_se_bank_init: couldn't read the .msm header -- SFX stay silent\n");
        return;
    }
    if (be32(hdr + 0) != 0x47534E44u /* "GSND" */) {
        fprintf(stderr, "[AUDIO] msm_se_bank_init: bad magic (expected \"GSND\") -- SFX stay silent\n");
        return;
    }
    if (be32(hdr + 4) != 2u) {
        fprintf(stderr, "[AUDIO] msm_se_bank_init: unexpected .msm version %u (expected 2) -- SFX stay silent\n",
                (unsigned)be32(hdr + 4));
        return;
    }
    infoOfs    = be32(hdr + 16); infoSize = be32(hdr + 20);
    grpInfoOfs = be32(hdr + 32); grpInfoSize = be32(hdr + 36);
    seOfs      = be32(hdr + 48); seSize      = be32(hdr + 52);
    grpDataOfs = be32(hdr + 56); grpDataSize = be32(hdr + 60);
    sampOfsHdr = be32(hdr + 64); sampSizeHdr = be32(hdr + 68);

    if (infoOfs < sizeof(hdr) ||
        (uint64_t)grpInfoOfs < (uint64_t)infoOfs + infoSize ||
        (uint64_t)seOfs < (uint64_t)grpInfoOfs + grpInfoSize ||
        (uint64_t)grpDataOfs < (uint64_t)seOfs + seSize ||
        (uint64_t)sampOfsHdr < (uint64_t)grpDataOfs + grpDataSize ||
        infoSize < sizeof(infoBuf) ||
        !mp6_msm_span_valid_u32(g_msmFileSize, infoOfs, infoSize) ||
        grpInfoSize < 64 || (grpInfoSize % 32) != 0 || grpInfoSize > (uint32_t)INT_MAX ||
        !mp6_msm_span_valid_u32(g_msmFileSize, grpInfoOfs, grpInfoSize) ||
        seSize == 0 || (seSize % 16) != 0 || seSize > (uint32_t)INT_MAX ||
        !mp6_msm_span_valid_u32(g_msmFileSize, seOfs, seSize) ||
        !mp6_msm_span_valid_u32(g_msmFileSize, grpDataOfs, grpDataSize) ||
        !mp6_msm_span_valid_u32(g_msmFileSize, sampOfsHdr, sampSizeHdr)) {
        fprintf(stderr, "[AUDIO] msm_se_bank_init: malformed top-level table span(s) "
                "(file=%u info=%#x+%#x grpInfo=%#x+%#x se=%#x+%#x "
                "grpData=%#x+%#x samp=%#x+%#x) -- SFX stay silent\n",
                (unsigned)g_msmFileSize, (unsigned)infoOfs, (unsigned)infoSize,
                (unsigned)grpInfoOfs, (unsigned)grpInfoSize,
                (unsigned)seOfs, (unsigned)seSize,
                (unsigned)grpDataOfs, (unsigned)grpDataSize,
                (unsigned)sampOfsHdr, (unsigned)sampSizeHdr);
        return;
    }

    if (!msm_read_range(infoOfs, sizeof(infoBuf), infoBuf)) {
        fprintf(stderr, "[AUDIO] msm_se_bank_init: failed reading MSM_INFO -- SFX stay silent\n");
        return;
    }
    baseGrpNum = infoBuf[40];
    if (baseGrpNum > (int)sizeof(infoBuf) - 41 || baseGrpNum > (int)sizeof(baseGrpIdx)) {
        fprintf(stderr, "[AUDIO] msm_se_bank_init: base-group list count %d escapes MSM_INFO\n",
                baseGrpNum);
        return;
    }
    for (i = 0; i < baseGrpNum; i++) baseGrpIdx[i] = infoBuf[41 + i];
    g_msmSurroundF = (int8_t)infoBuf[11];
    /* The aux effect presets (msmSysInit reads MSM_INFO.auxParamA/B and the
     * MSM_HEADER aux table the same way; msm_aux.c). */
    {
        uint32_t auxOfs = be32(hdr + 24), auxSize = be32(hdr + 28);
        uint8_t *auxRaw = NULL;
        if (auxSize != 0) {
            if (!mp6_msm_span_valid_u32(g_msmFileSize, auxOfs, auxSize) ||
                (auxRaw = (uint8_t *)malloc(auxSize)) == NULL || !msm_read_range(auxOfs, auxSize, auxRaw)) {
                fprintf(stderr, "[AUDIO] msm_se_bank_init: aux parameter table unreadable -- no effects\n");
                free(auxRaw);
                auxRaw = NULL;
                auxSize = 0;
            }
        }
        mp6_lock();
        (void)mp6_msm_aux_load(auxRaw, auxSize, (int8_t)infoBuf[14], (int8_t)infoBuf[15]);
        mp6_unlock();
        free(auxRaw);
    }
    g_seDefCount = (int)(seSize / 16);
    g_seDefs = (MsmSeDef *)malloc((size_t)g_seDefCount * sizeof(MsmSeDef));
    if (!g_seDefs) {
        fprintf(stderr, "[AUDIO] msm_se_bank_init: out of memory allocating %d SE defs\n", g_seDefCount);
        g_seDefCount = 0;
        return;
    }
    {
        uint8_t *raw = (uint8_t *)malloc(seSize);
        if (!raw || !msm_read_range(seOfs, seSize, raw)) {
            fprintf(stderr, "[AUDIO] msm_se_bank_init: failed reading SE table -- SFX stay silent\n");
            free(raw); free(g_seDefs); g_seDefs = NULL; g_seDefCount = 0;
            return;
        }
        for (i = 0; i < g_seDefCount; i++) {
            const uint8_t *e = raw + (size_t)i * 16;
            memset(&g_seDefs[i], 0, sizeof(g_seDefs[i]));
            g_seDefs[i].gid = (uint16_t)be16(e + 0);
            g_seDefs[i].fxId = (uint16_t)be16(e + 2);
            g_seDefs[i].vol = (int8_t)e[4];
            g_seDefs[i].pan = (int8_t)e[5];
            g_seDefs[i].pitchBend = (int16_t)be16(e + 6);
            g_seDefs[i].span = e[8];
            g_seDefs[i].reverb = e[9];
            g_seDefs[i].chorus = e[10];
            g_seDefs[i].emitterF = (int8_t)e[11];
            g_seDefs[i].emiComp = (int8_t)e[12];
            memcpy(g_seDefs[i].unk_0D, e + 13, sizeof(g_seDefs[i].unk_0D));
        }
        free(raw);
    }

    /* Parse + KEEP the whole grpInfo directory (not just the base
     * entries) -- msmSysLoadGroup needs every entry's layout to load any
     * group on demand -- then route the base groups through the exact same
     * se_group_load path dynamic loads use. */
    {
        uint8_t *giRaw = (uint8_t *)malloc(grpInfoSize);
        int numGroupsTotal = (int)(grpInfoSize / 32);
        int loadedBase = 0;

        if (!giRaw || !msm_read_range(grpInfoOfs, grpInfoSize, giRaw)) {
            fprintf(stderr, "[AUDIO] msm_se_bank_init: failed reading group-info table -- SFX stay silent\n");
            free(giRaw);
            return;
        }
        g_grpInfo = (MsmGrpInfo *)malloc((size_t)numGroupsTotal * sizeof(MsmGrpInfo));
        if (!g_grpInfo) {
            fprintf(stderr, "[AUDIO] msm_se_bank_init: out of memory for %d grpInfo entries -- "
                    "SFX stay silent\n", numGroupsTotal);
            free(giRaw);
            return;
        }
        for (i = 0; i < numGroupsTotal; i++) {
            const uint8_t *gi = giRaw + (size_t)i * 32;
            g_grpInfo[i].gid = (uint16_t)be16(gi + 0);
            g_grpInfo[i].stackNo = (int8_t)gi[2];
            g_grpInfo[i].subGrpId = (int8_t)gi[3];
            g_grpInfo[i].dataOfs = be32(gi + 4);
            g_grpInfo[i].dataSize = be32(gi + 8);
            g_grpInfo[i].sampOfs = be32(gi + 12);
            g_grpInfo[i].sampSize = be32(gi + 16);
            if (g_grpInfo[i].dataSize > (uint32_t)INT_MAX ||
                g_grpInfo[i].sampSize > (uint32_t)INT_MAX ||
                !mp6_msm_span_valid_u32(grpDataSize, g_grpInfo[i].dataOfs,
                                        g_grpInfo[i].dataSize) ||
                !mp6_msm_span_valid_u32(sampSizeHdr, g_grpInfo[i].sampOfs,
                                        g_grpInfo[i].sampSize)) {
                fprintf(stderr, "[AUDIO] msm_se_bank_init: grpInfo[%d] has an out-of-range "
                        "data/sample span -- SFX stay silent\n", i);
                free(giRaw);
                free(g_grpInfo); g_grpInfo = NULL; g_grpInfoCount = 0;
                free(g_seDefs); g_seDefs = NULL; g_seDefCount = 0;
                return;
            }
        }
        free(giRaw);
        g_grpInfoCount = numGroupsTotal;
        g_msmGrpDataOfs = grpDataOfs;
        g_msmSampOfsHdr = sampOfsHdr;
        g_baseGrpNum = baseGrpNum;
        for (i = 0; i < baseGrpNum && i < (int)(sizeof(g_baseGrpIdx) / sizeof(g_baseGrpIdx[0])); i++) {
            if (baseGrpIdx[i] == 0 || baseGrpIdx[i] >= numGroupsTotal) {
                fprintf(stderr, "[AUDIO] msm_se_bank_init: baseGrp[%d]=%u is outside grpInfo\n",
                        i, (unsigned)baseGrpIdx[i]);
                free(g_grpInfo); g_grpInfo = NULL; g_grpInfoCount = 0;
                free(g_seDefs); g_seDefs = NULL; g_seDefCount = 0;
                return;
            }
            g_baseGrpIdx[i] = baseGrpIdx[i];
        }

        /* Real msmSysGroupInit computes both staging-buffer maxima
         * (src/msm/msmsys.c: sys.sampSize = max BASE-group sampSize,
         * sys.sampSizeBase = max over every OTHER group) -- msmSysGetSampSize
         * below reports these honestly so the game's own staging mallocs are
         * sized exactly as on real hardware. */
        {
            int isBase, j;
            for (i = 1; i < numGroupsTotal; i++) {
                isBase = 0;
                for (j = 0; j < baseGrpNum; j++) {
                    if (baseGrpIdx[j] == i) { isBase = 1; break; }
                }
                if (isBase) {
                    if ((s32)g_grpInfo[i].sampSize > g_sampSizeMaxBase)
                        g_sampSizeMaxBase = (s32)g_grpInfo[i].sampSize;
                } else {
                    if ((s32)g_grpInfo[i].sampSize > g_sampSizeMaxDyn)
                        g_sampSizeMaxDyn = (s32)g_grpInfo[i].sampSize;
                }
            }
        }

        mp6_grp_lock();
        for (i = 0; i < baseGrpNum; i++) {
            if (se_group_load(baseGrpIdx[i], /*baseGrpF=*/1, /*dynBaseF=*/0, "init-base") == 0) {
                loadedBase++;
            }
        }
        g_msmReady = (loadedBase == baseGrpNum);
        if (!g_msmReady) {
            for (i = 0; i < MP6_MSM_MAX_SE_GROUPS; i++) {
                if (g_seGroups[i].inUse) msm_se_group_unload(&g_seGroups[i]);
            }
        }
        mp6_grp_unlock();

        if (!g_msmReady) {
            fprintf(stderr, "[AUDIO] msm_se_bank_init: rejected bank because only %d/%d "
                    "base groups parsed cleanly -- SFX stay silent\n", loadedBase, baseGrpNum);
            return;
        }

    }

}

/* =======================================================================
 * The game-facing dynamic-group API. Semantics mirror src/msm/msmsys.c
 * minus the ARAM stack machinery -- see the "DYNAMIC GROUPS" section
 * comment above.
 * ======================================================================= */

/* Real signature from include/msm.h. `buf` is the game's own STAGING
 * buffer (DVD->ARAM bounce on real hardware) -- this port reads the .msm
 * directly and never touches it; the NULL check is kept because the real
 * engine's is load-bearing (real msmSysLoadGroup returns 0 -- success,
 * no-op -- on NULL, and the game really can pass NULL when its heap
 * malloc fails). `flag` is unused by the real implementation too. */
s32 msmSysLoadGroup(s32 grp, void *buf, BOOL flag)
{
    s32 result;

    if (!g_msmReady) {
        return 0;
    }
    if (buf == NULL) {
        /* Mirrors the real engine exactly -- and deserves a loud log, since
         * it means the game-side staging malloc failed and real hardware
         * would ALSO have silently skipped this load. */
        fprintf(stderr, "[AUDIO] msmSysLoadGroup: buf==NULL (game-side staging malloc failed?) -- "
                "returning 0 without loading, exactly as the real engine does\n");
        return 0;
    }
    if (grp == 0) {
        /* grpId 0 = "(re)load the base groups" (real msmSysLoadBaseGroup) --
         * this port's base groups are permanently resident, so this is
         * honestly a no-op success (boot.c:309 calls this on the cold-boot
         * path right before HuAudSndGrpSetSet(MSM_GRP_MENU)). */
        return 0;
    }

    mp6_grp_lock();
    /* Real msmSysLoadGroupSub co-loads grpInfo[grp].subGrpId first (a
     * second grpInfo INDEX, e.g. a minigame group's shared common bank);
     * dedupe inside se_group_load makes this idempotent. */
    if (grp < g_grpInfoCount && grp > 0 && g_grpInfo[grp].subGrpId > 0) {
        result = se_group_load(g_grpInfo[grp].subGrpId, 0, 0, "msmSysLoadGroup-subGrp");
        if (result != 0) {
            mp6_grp_unlock();
            return result;
        }
    }
    result = se_group_load(grp, 0, 0, "msmSysLoadGroup");
    mp6_grp_unlock();
    return result;
}

s32 msmSysDelGroupAll(void)
{
    int i;

    if (!g_msmReady) return 0;
    mp6_grp_lock();
    for (i = 0; i < MP6_MSM_MAX_SE_GROUPS; i++) {
        MsmSeGroup *G = &g_seGroups[i];
        if (G->inUse && !G->baseGrpF) {
            msm_se_group_unload(G);
        }
    }
    mp6_grp_unlock();
    return 0;
}

/* Loads a group as an ADDITIONAL always-resident base group (the game's
 * HuAudSndCommonGrpSet path -- per-character voice banks on boards). Real
 * msmSysLoadGroupBase (msmsys.c:551) DelGroupAll()s first, dedupes against
 * the base list, then pushes with baseGrpF=1; mirrored here. NOT exercised
 * by the boot->menu flow. No header prototype exists anywhere (the real
 * game calls it via MWCC implicit declaration); signature matches the
 * decomp definition + the previous generated stub. */
s32 msmSysLoadGroupBase(s32 grpId, void *buf)
{
    s32 result;

    (void)buf; /* staging only, same as msmSysLoadGroup -- never dereferenced */
    if (!g_msmReady) return 0;
    msmSysDelGroupAll();
    mp6_grp_lock();
    result = se_group_load(grpId, /*baseGrpF=*/1, /*dynBaseF=*/1, "msmSysLoadGroupBase");
    mp6_grp_unlock();
    return result;
}

/* Removes dynamically-ADDED base groups (msmSysLoadGroupBase's) -- never
 * the 5 init-time ones. grpNum==0 (or out of range) = all of them;
 * otherwise the `grpNum` most recently loaded, after a DelGroupAll(),
 * mirroring msmsys.c's own LIFO pop over sys.grpLoadId. Board-flow only,
 * like msmSysLoadGroupBase above. */
s32 msmSysDelGroupBase(s32 grpNum)
{
    int i, dynBaseCount = 0, removed = 0;

    if (!g_msmReady) return 0;

    mp6_grp_lock();
    for (i = 0; i < MP6_MSM_MAX_SE_GROUPS; i++) {
        if (g_seGroups[i].inUse && g_seGroups[i].dynBaseF) dynBaseCount++;
    }
    if (dynBaseCount == 0) {
        mp6_grp_unlock();
        return 0;
    }
    if (grpNum <= 0 || grpNum >= dynBaseCount) grpNum = dynBaseCount;
    mp6_grp_unlock();

    /* Real msmSysDelGroupBase clears the plain dynamic groups first when
     * popping a specific count (msmsys.c:455) -- and DelGroupAll takes the
     * same lock, so call it OUTSIDE ours. */
    msmSysDelGroupAll();

    mp6_grp_lock();
    while (removed < grpNum) {
        MsmSeGroup *newest = NULL;
        for (i = 0; i < MP6_MSM_MAX_SE_GROUPS; i++) {
            MsmSeGroup *G = &g_seGroups[i];
            if (G->inUse && G->dynBaseF && (!newest || G->loadOrder > newest->loadOrder)) {
                newest = G;
            }
        }
        if (!newest) break;
        msm_se_group_unload(newest);
        removed++;
    }
    mp6_grp_unlock();
    return 0;
}

/* As msmsys.c: TRUE -> the largest non-base group's sample size (dynamic
 * loads), FALSE -> the largest base group's, so the game's staging mallocs
 * match hardware (0x2b4560 / 0x158400 on this disc). */
s32 msmSysGetSampSize(BOOL baseGrp)
{
    s32 v = baseGrp ? g_sampSizeMaxDyn : g_sampSizeMaxBase;
    return v;
}

/* Recorded + logged only: both real modes exist to manage a FIXED ARAM
 * window (MANUAL juggles two group stacks; boot.c:311 switches the shipped
 * game to AUTO right after the cold-boot base reload). This port's flat
 * host-RAM slot table behaves identically either way. */
void msmSysSetGroupLoadMode(s32 mode)
{
}
