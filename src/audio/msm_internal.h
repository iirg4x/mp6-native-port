/* Internals shared by the msm audio engine's four files (not public):
 *   msm_bridge.c    mixer, stream and SFX playback, the game-facing msm API
 *   msm_bank.c      MP6_SND.msm parsing, fx resolution, dynamic groups
 *   msm_diag.c      opt-in censuses, macro dump, leak-stress threads
 *   msm_savestate.c the savestate audio shadow
 * plus two stateless helpers they call: msm_aux.c (aux buses) and msm_3d.c
 * (positional SE arithmetic).
 * Locking is described below. */
#ifndef MP6_MSM_INTERNAL_H
#define MP6_MSM_INTERNAL_H

#include "dolphin.h"
#include "msm.h"
#include "mp6_shim_log.h"
#include "be.h"
#include "dspadpcm.h"
#include "wav_writer.h"
#include "msm_mixer.h"
#include "mp6_msm_aux.h" /* aux buses (reverb/delay) and output mode */
#include "mp6_msm_3d.h"  /* positional SEs: listener/emitter arithmetic */
#include <stdatomic.h>
#include "msm_safe.h"
#include "mp6_audio_out.h"
#include "host.h" /* mp6_host_mutex_* (mixer/group locks), mp6_host_thread_start
                   * + mp6_host_sleep_ns (the opt-in MP6_AUDIO_LEAKTEST_*
                   * stress threads) */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <limits.h>
#include <math.h>

#include "mp6_savestate.h" /* W3: Mp6SsAudioShadow -- the audio re-sync shadow */
#include "mp6_boot.h"      /* mp6_tick_count -- the regular-proc diag keys off the GAME tick (see its comment) */
#include "mp6_events.h"    /* se.play -- "the UI just reacted to input", see msmSePlay */
#include "mp6_diag_probe.h" /* mp6_diag_audio_snapshot -- lock-copy, format outside */
#include "mp6_console.h"    /* the MP6_AUDIO_TIMELINE runtime lever */
#include "mp6_enhancements.h" /* mp6_enh_sfx_voices -- the 16/32 voice-table size */
#include "mp6_diag.h"   /* MP6_LOAD_TRACE: group loads and stream decode */

/* ---- error codes not visible via the msm TUs' preamble (top-level
 * "msm.h" -- see msm_bridge.c's header comment on why matching that
 * exact preamble matters). include/game/msm.h has these two, transcribed
 * directly. */
#define MP6_MSM_ERR_RANGE_STREAM (-140)
#define MP6_MSM_ERR_CHANLIMIT    (-110)

/* Real header value (include/game/msm_data.h's MSM_PDT_FILE_VERSION) --
 * transcribed locally rather than pulling in game/msm_data.h (the msm TUs'
 * preamble deliberately mirrors shims_generated.c's exactly, see
 * msm_bridge.c's header comment). */
#define MSM_PDT_FILE_VERSION_LOCAL 1u

/* See msm_bridge.c's header comment, "FLAG BIT GROUND TRUTH". */
#define MP6_PACK_FLAG_STEREO 0x1
#define MP6_PACK_FLAG_LOOP   0x2

/* Not visible via the msm TUs' resolved "msm.h" (mirrors shims_generated.c's
 * preamble -- resolves to the TOP-LEVEL include/msm.h, not include/game/msm.h;
 * see msm_bridge.c's header comment's discussion of the two competing headers).
 * MSM_ERR_CHANLIMIT/RANGE_STREAM above have this exact same gap; value
 * transcribed directly from include/game/msm.h. */
#define MP6_MSM_ERR_INVALIDSE (-111)

/* Same "not visible via the resolved msm.h" gap as the two
 * above; values transcribed directly from include/game/msm.h (lines
 * 51-52). MSM_ERR_64 is the real engine's own "bad group id" result
 * (msmSysLoadGroupBase's grpId<1 / >=grpMax reject); STACK_OVERFLOW is
 * its "no free group slot". */
#define MP6_MSM_ERR_64             (-100)
#define MP6_MSM_ERR_STACK_OVERFLOW (-101)

/* Game-facing entry points the resolved top-level msm.h does not declare but
 * which another msm TU calls (the savestate re-sync in msm_savestate.c). */
s32 msmSysLoadGroupBase(s32 grpId, void *buf);
void msmStreamSetMasterVolume(s32 arg0);
void msmSeSetMasterVolume(s32 vol);

#define MP6_MSM_MAX_CHAN 8
#define MP6_RENDER_SCRATCH_FRAMES 4096
#define MP6_WAV_CAP_SECONDS 30
#define MP6_WAV_CAP_FRAMES (MP6_MSM_OUT_RATE * MP6_WAV_CAP_SECONDS)

/* =======================================================================
 * .pdt directory state -- parsed once by msmSysInit, kept for the whole
 * process lifetime (a few KB: streamMax*4 + numCoef*32 + packBytes bytes;
 * the real file's own numbers are ~7.5KB total).
 * ======================================================================= */
extern int g_pdtReady;
extern int g_streamMax;
extern int g_chanMax;
extern int g_masterVol;

typedef struct {
    uint8_t flag;
    int8_t vol, pan, span, auxA, auxB;
    uint16_t frq;
    uint32_t loopEndByte;
    uint32_t loopStartByte;
    uint32_t subSampleOfs[2];
    int16_t subCoefIdx[2];
} PdtPack;

/* Fade-envelope action, shared by both MsmChan (BGM) and MsmSeVoice (SFX)
 * below. MP6_FADE_NONE is the default/steady state (no fade in progress --
 * fadeMul sits at exactly 1.0 or exactly 0.0 depending on paused, never in
 * between); the other 3 values are set only while `fadeStep != 0`, i.e.
 * while mp6_msm_render's own per-frame ramp (below) is actively moving
 * fadeMul toward 0 or 1. */
enum {
    MP6_FADE_NONE = 0,
    MP6_FADE_TO_PAUSE, /* fading OUT; on completion, settle into paused=1 (matches MSM_STREAM_PAUSEIN) */
    MP6_FADE_TO_STOP,  /* fading OUT; deactivate on completion, retire PCM on the control thread */
    MP6_FADE_TO_PLAY   /* fading IN (from pause or a startPaused=0 chan); on completion, paused=0, fadeMul=1 (matches MSM_STREAM_PAUSEOUT) */
};

/* =======================================================================
 * Playback channel state -- one per logical msm "stream channel" (matches
 * the `chan`/`streamNo` handle game code already uses, e.g.
 * game/audio.c's HuAudSStreamChanPlay(streamId, chanNo)). Fully decoded
 * PCM, not an incremental ring buffer -- see msm_bridge.c's header comment.
 * ======================================================================= */
typedef struct {
    int active;
    int paused;
    int loop;
    int streamId;
    int16_t *pcm;             /* interleaved stereo, malloc'd, totalFrames*2 samples */
    uint32_t totalFrames;
    uint32_t decodedFrames;    /* frames of pcm decoded so far (streamed decode, msm_bridge.c) */
    uint32_t loopStartFrame;
    uint64_t posFrac;          /* Q16.16 position within pcm, in the stream's OWN native-rate frames */
    uint32_t stepFrac;         /* Q16.16 per-output-sample advance = (nativeFrq<<16)/MP6_MSM_OUT_RATE */
    int baseVol;                /* 0-127, authored (pack->vol) */
    int vol;                    /* 0-127, runtime (MSM_STREAMPARAM.vol, default MSM_VOL_MAX) */
    int auxA, auxB;             /* 0-127 aux bus sends (pack's, or MSM_STREAMPARAM_AUXA/B) */
    /* Fade envelope (see the enum comment above and msm_bridge.c's
     * header comment, "Fade envelopes" -- mp6_msm_render applies these). */
    float fadeMul;               /* current envelope multiplier, always in [0,1] */
    float fadeStep;              /* per-output-frame delta; 0 = no fade in progress */
    int fadeAction;              /* one of the MP6_FADE_* values above */
} MsmChan;

extern MsmChan g_chan[MP6_MSM_MAX_CHAN];

/* =======================================================================
 * Sound effects from MP6_SND.msm, a MuSyX group bank (offsets checked against
 * the disc file and the decompiled MuSyX runtime). All big-endian.
 *
 *   MSM_HEADER (0x60): "GSND", version 2, then (ofs, size) pairs for info,
 *     auxParam, grpInfo, mus, se, grpData, samp, dummyMus, grpSet.
 *   MSM_INFO (64 @ infoOfs): baseGrpNum (u8 @ 40) and baseGrp[] (u8 @ 41),
 *     grpInfo indices of the always-loaded groups (5 on this disc); the rest
 *     load and unload with the scene (msmSysLoadGroup / DelGroupAll).
 *   MSM_SE (16 each): gid, fxId, vol, pan, ...; only those four are used.
 *   MSM_GRP_INFO (32 each): gid, stackNo, subGrpId, dataOfs, dataSize,
 *     sampOfs, sampSize (relative to grpDataOfs / sampOfs).
 *   A group's data blob starts with MSM_GRP_HEAD (poolOfs, projOfs, sdirOfs,
 *   sngOfs, relative to the blob):
 *     - GROUP_DATA (0x28 @ projOfs): nextOff (relative to projOfs, not
 *       self-relative), id, type, offsets; type 1 = FX group with
 *       fx.tableOff @ 0x1C.
 *     - FX_DATA: num, then num FX_TAB (10 bytes): id (= MSM_SE.fxId), macro,
 *       maxVoices, priority, volume, panning, key, vGroup.
 *     - POOL_DATA (16 @ poolOfs): macro/curve/keymap/layer offsets. Macros
 *       are a MEM_DATA list whose nextOff IS self-relative (GetPoolAddr),
 *       each a flat array of 8-byte MSTEPs; opcode = para[0] & 0x7f, 0x10 =
 *       StartSample (sample id = (para[0] >> 8) & 0xffff), 0 = end.
 *     - SDIR_DATA (32 each @ sdirOfs, until id 0xffff): id, ref_cnt, offset
 *       (into the group's sample pool), then SAMPLE_HEADER: info (low 16 bits
 *       = rate in Hz, high byte = root key), length (top byte compType, low 24
 *       bits a PCM sample count: bytes = ceil(n / 14) * 8), loop offset and
 *       length in samples, and extraData @ 0x1C: an offset from sdirOfs to the
 *       sample's 40-byte ADPCM block (numCoef, initialPS, loopPS, loopY0,
 *       loopY1, then the 8 coefficient pairs at +8).
 *
 * Scope: only compType 0 (DSP-ADPCM); the first StartSample of the macro
 * (through KEYMAP/LAYER indirection, first covering row only); and the
 * authored volume envelope (0x0d/0x0f/0x14, see msm_safe.h). Positional SEs
 * (an MSM_SEPARAM_POS play while a listener is set) follow mp6_msm_3d.h.
 * ======================================================================= */
/* Voice table capacity (32). The active count is mp6_sfx_voice_cap(): the
 * original 32 or a reduced 16, set at msmSysInit and changed under the mixer lock;
 * every behaviour is bounded by it, only storage uses the capacity (see
 * msm_safe.h). */
#define MP6_MSM_MAX_SFX_VOICES MP6_MSM_SFX_VOICES_RETAIL
#if MP6_MSM_MAX_SFX_VOICES != MP6_SS_AUDIO_MAX_VOICES
#error "savestate voice shadow must cover every runtime SFX slot"
#endif
#if MP6_DIAG_SFX_VOICE_MAX < MP6_MSM_MAX_SFX_VOICES
#error "diag audio snapshot must cover every runtime SFX slot"
#endif
/* Cap on ALL simultaneously-loaded groups: 5 init-time base groups + the
 * real engine's own dynamic-stack caps (MSM_INFO.stackDepthA/B = 0/8 on
 * this disc, logged at init) + msmSysLoadGroupBase's own extra-base-group
 * headroom (real cap: baseGrpNo < 0xF, msmsys.c) still fit with margin. */
#define MP6_MSM_MAX_SE_GROUPS 24

extern int g_msmReady;
extern uint32_t g_msmFileSize;
extern int g_msmSurroundF;
extern int g_seMasterVol;

/* The SE table entry is the game's own MSM_SE (game/msm_data.h), byte for
 * byte the disc's 16-byte record decoded to native endianness, so
 * msmSeGetIndexPtr can hand the game a pointer into it as msmse.c does. */
typedef MSM_SE MsmSeDef;
_Static_assert(sizeof(MSM_SE) == 16, "MSM_SE must match the disc's 16-byte SE record");

extern MsmSeDef *g_seDefs;
extern int g_seDefCount;

/* One fx->sample resolution PER GROUP -- a dynamically UNLOADED group
 * must take exactly its own entries away with it, and resolution is
 * gid-scoped (MSM_SE.gid names the group an fx id must be looked up in --
 * fx ids happen to be globally unique across this disc's groups, but
 * scoping by gid is the semantics the SE table actually encodes). */
typedef struct {
    uint16_t fxId;
    uint16_t sampleId;  /* resolved via the fx's macro's first StartSample opcode */
    /* Authored note length in ms (StartSample to the macro's end), 0 if unknown.
         * The real engine frees a voice when its macro ends, and a loop-flagged
         * sample only loops while held; without this, seId 1204 (opening
         * storybook) looped forever. Only linear macros get a value: branches or
         * a wait-for-keyoff step keep 0 (loop until msmSeStop). */
    uint32_t lifeMs;
    /* MusyX KEY GROUP, from the macro's own SetKeyGroup (opcode 0x59,
     * synthmacros.c mcmdSetKeyGroup): starting this fx KILLS (kill=1) or
     * KEYS OFF (kill=0) every voice already sounding in the same group.
     * 0 = no key group. Separate from the per-effect allocation limit. */
    uint8_t keyGroup;
    uint8_t keyGroupKill;
    uint8_t maxVoices; /* FX_TAB.maxVoices, shared by all uses of this FX */
} MsmFxEntry;

/* A group's fx index is a power-of-two grown array over EVERY fx the group
 * resolves: 1472 entries across the five resident base groups, so per-fx state
 * is permanently resident host metadata. The compiled volume program (ten
 * bank-wide) lives in the sparse side table below instead. */
_Static_assert(sizeof(MsmFxEntry) == 12,
               "MsmFxEntry grew -- per-fx state is paid 1472 times across the resident base "
               "groups; a compiled volume envelope belongs in the sparse MsmFxEnvRow table");

/* Authored volume envelopes, from the same macro walk (format in msm_safe.h).
 * No row = nothing to model; the voice's gain is untouched. Copied into the
 * voice at msmSePlay, since the group may unload first. Sparse (10 programs
 * bank-wide, 2 in the resident groups) and keyed by the fx's index in its
 * group, not its fxId, which may repeat. No per-fx flag: the row's absence is
 * the single source of truth. */
typedef struct {
    int fxIndex;      /* index into the owning group's fx[] -- unique per row */
    Mp6MsmSeEnv env;  /* segCount is always non-zero; a refusal writes no row */
} MsmFxEnvRow;

/* The whole grpInfo directory (ALL 115 entries on this disc, not just the
 * 5 base ones), parsed once at init and kept -- msmSysLoadGroup takes a
 * grpInfo INDEX (include/msm_grp.h's MSM_GRP_* constants, e.g.
 * MSM_GRP_MENU=9/MSM_GRP_FILESEL=8; the .msm's grpSet table is EMPTY on
 * this disc -- grpSetSize=0 -- so "group set" ids ARE grpInfo indices),
 * and needs every entry's layout info to load it on demand. ~32 bytes x
 * 115 = trivial. */
typedef struct {
    uint16_t gid;
    int8_t stackNo;    /* which real-engine stack (A=0/B=1) -- informational here */
    int8_t subGrpId;   /* ANOTHER grpInfo INDEX to co-load first (0 = none) --
                          real msmSysLoadGroupSub loads it alongside, msmsys.c */
    uint32_t dataOfs, dataSize;   /* metadata blob, relative to header.grpDataOfs */
    uint32_t sampOfs, sampSize;   /* sample pool, relative to header.sampOfs */
} MsmGrpInfo;

extern MsmGrpInfo *g_grpInfo;
extern int g_grpInfoCount;
extern int g_baseGrpIdx[32];      /* MSM_INFO.baseGrp[] (grpInfo indices) */
extern int g_baseGrpNum;

typedef struct {
    int inUse;
    int baseGrpF;        /* 1 = survives msmSysDelGroupAll (init-time base groups
                            AND msmSysLoadGroupBase-added ones, like the real
                            engine's grp->baseGrpF) */
    int dynBaseF;        /* 1 = added via msmSysLoadGroupBase AFTER init (the only
                            ones msmSysDelGroupBase may remove; the 5 init-time
                            base groups are permanent) */
    int grpIdx;          /* grpInfo INDEX this slot was loaded from */
    uint16_t gid;        /* g_grpInfo[grpIdx].gid -- the SE table's own gid unit */
    int loadOrder;       /* ever-increasing stamp -- msmSysDelGroupBase pops the
                            most recently loaded first (real sys.grpLoadId LIFO) */
    uint8_t *blob;       /* this group's own "data" blob (GRP_HEAD + GROUP_DATA/
                          * FX_DATA under projOfs + POOL_DATA/macros under poolOfs
                          * + SDIR table under sdirOfs), malloc'd; freed on unload */
    uint32_t blobSize;
    uint32_t poolOfs, projOfs, sdirOfs;
    uint32_t sampPoolSize;
    int parseError;      /* sticky: an internal offset/span escaped blobSize */
    uint32_t sampPoolFileOfs; /* header.sampOfs + this group's own grpInfo.sampOfs --
                                  absolute .msm file offset of byte 0 of this group's
                                  OWN sample pool (SDIR_DATA.offset is relative to this) */
    uint8_t *samplePool; /* The group's ADPCM sample pool [sampPoolSize] (what the real engine
                          * DMAs to ARAM), so a sound starts from memory, not disc. Filled over
                          * the ticks after load (msm_se_pool_fill); poolFilled bytes are in.
                          * NULL for a savestate-preflight group or after a failed read, when
                          * msm_read_sample reads the disc. Freed on unload. */
    uint32_t poolFilled;
    int16_t **decoded;   /* [sdirCount]: long samples' PCM (adpcmFrames*14, decoded from
                          * zero history exactly as msmSePlay would), filled a slice per
                          * tick by msm_se_decode_ahead; NULL entries are not (yet)
                          * decoded. Only with samplePool. malloc'd, freed on unload. */
    uint32_t sdirCount;
    uint32_t decodeEntry; /* decode-ahead cursor: SDIR entry in progress, */
    uint32_t decodeFrame; /* ADPCM frames of it done, */
    int16_t *decodeBuf;   /* its buffer until complete, */
    int16_t decodeHist[2];/* and the decoder history between slices */
    MsmFxEntry *fx;      /* this group's OWN fx->sample index, malloc'd; freed on unload */
    int fxCount;
    int fxCap;
    MsmFxEnvRow *fxEnv;  /* SPARSE compiled volume programs for the few entries in
                          * fx[] that have one -- see MsmFxEnvRow. malloc'd, freed
                          * with the group, and grown only when a program compiles,
                          * so a group that authors none never allocates it. */
    int fxEnvCount;
    int fxEnvCap;
} MsmSeGroup;

extern MsmSeGroup g_seGroups[MP6_MSM_MAX_SE_GROUPS];

typedef struct {
    uint32_t offset;   /* relative to the owning group's sampPoolFileOfs (a BYTE offset --
                          frame-0's own PS header byte at exactly this offset matches
                          the coef sub-header's `initialPS` for every sample) */
    uint32_t length;   /* PCM sample count (low 24 bits), not bytes: reading it as bytes decoded
                          garbage onto every SFX tail. */
    uint8_t compType;  /* top byte of SAMPLE_HEADER.length -- only 0 (ADPCM) handled */
    uint32_t coefTableRelOfs; /* == SDIR_DATA.extraData, relative to blob+sdirOfs */
    uint32_t sampleRateHz;    /* low 16 bits of SAMPLE_HEADER.info */
    uint32_t loopStart;       /* SAMPLE_HEADER.loopOffset -- PCM samples (same unit) */
    uint32_t loopLength;      /* SAMPLE_HEADER.loopLength -- PCM samples; 0 = one-shot */
    uint32_t sdirIndex;       /* the entry's position in its group's SDIR table */
} MsmSampleInfo;

typedef struct {
    int active;
    int paused;
    int loop;
    int16_t *pcm;        /* MONO, malloc'd, totalFrames samples */
    uint32_t totalFrames;
    uint32_t loopStartFrame;
    uint32_t loopEndFrame; /* exclusive */
    uint64_t posFrac;    /* Q16.16, in the sample's own native-rate frames */
    uint32_t stepFrac;   /* Q16.16 per-output-sample advance, native rate -> MP6_MSM_OUT_RATE */
    int baseVol, vol;    /* 0-127 each, same authored*runtime*master formula as g_chan */
    float gainL, gainR;  /* from pan (0-127, 64==center), simple linear pan law */
    int pan;             /* retained explicitly so savestates can replay the exact gain */
    int auxA, auxB;      /* 0-127 aux bus sends: the SE's reverb/chorus bytes, or
                          * MSM_SEPARAM_AUXVOLA/B (the scene's HuAudAUXVolSet) */
    int seId;            /* immutable MSM_SE-table replay identity */
    int grpIdx;          /* group that supplied the private decoded PCM */
    int no;              /* unique, ever-increasing handle -- matches the REAL msmSePlay's
                          * own player->no contract (msmSeSearchEntry-by-.no in the decomp) */
    /* MusyX KEY GROUP this voice belongs to (0 = none), from its fx macro's
     * SetKeyGroup opcode. See MsmFxEntry.keyGroup and mp6_se_keygroup_release. */
    int keyGroup;
    uint16_t gid;        /* The owning SE def's group id -- msmSeStopAll(checkGrp=TRUE)
                          * (the real "stop only NON-base-group voices" semantics, msmse.c's
                          * own msmSysCheckBaseGroup gate) needs it. The voice's decoded PCM
                          * is its own private copy, so a voice may safely OUTLIVE its
                          * group's unload. */
    uint16_t fxId;       /* Recovered from the SE definition on every play and restore. */
    /* Fade envelope -- same shape as MsmChan's own 3 fields above, see
     * that struct's own comment and msm_bridge.c's header comment. */
    float fadeMul;
    float fadeStep;
    int fadeAction;
    /* 3D emitter (mp6_msm_3d.h): msmse.c's SE_PLAYER_EMIT flag and emitterF.
     * emit3d voices take their pan from the listener, ignore PAN/PITCH/SPAN in
     * msmSeSetParam, and step at stepFrac * doppler14 / 8192. emitCont voices
     * (the SE's emitterF byte) also follow MSM_SEPARAM_POS moves and take
     * spGain = distance volume * start fade, recomputed by msmSysRegularProc
     * each frame (msmSePeriodicProc + s3dHandle). */
    int emit3d;
    int emitCont;
    Mp6Msm3dVec emiPos, emiDir;
    float emiFade;
    float spGain;
    uint16_t doppler14;
    /* Mixer-only: the gains the last sample used, slewed toward
     * gainL/gainR * spGain so per-frame 3D updates do not click. Not
     * captured: a restore starts them at the target. */
    float curL, curR;
    /* The authored envelope on this voice's frame clock. segCount 0 skips the
         * multiply. Derived from the voice's sample position, which savestates
         * already marshal, so there is no state to capture; only valid while
         * position equals elapsed time, so looping voices get none. */
    Mp6MsmEnvPlan envPlan;
    /* MP6_AUDIO_TIMELINE bookkeeping ONLY -- never read by the mixer's audio
     * path, never captured by a savestate. tlWraps is bumped inside the
     * mixer (which already holds g_mixerLock for the whole render), so the
     * game-thread census in msmSysRegularProc reads it under the same lock. */
    uint64_t tlStartTick;
    uint32_t tlWraps;
    int tlReported;
} MsmSeVoice;

extern MsmSeVoice g_sfxVoice[MP6_MSM_MAX_SFX_VOICES];
/* msmSeSetListener's listener (one, as msm keeps). Written by the game
 * thread under the mixer lock; the savestate shadow carries it. */
extern Mp6Msm3dListener g_seListener;
/* Recompute an emitter voice's pan/doppler/spGain from g_seListener (mixer
 * lock held). advance: one frame of msmSePeriodicProc (start fade step, then
 * the move is used up). */
void mp6_se_emitter_update(MsmSeVoice *v, int advance);
extern int g_seNoCounter;

/* Read the latch, resolving it on first use if msmSysInit has not run yet.
 * The lazy path exists only so a caller that runs before init (nothing does
 * today -- msmSePlay needs g_msmReady and the mixer needs g_mixerLockInit)
 * cannot read a zero cap and silently behave as if there were no voices. The
 * store is idempotent: mp6_enh_sfx_voices() is a pure function of the
 * process environment/config, so a benign race writes the same value. */
int mp6_sfx_voice_cap(void);

extern Mp6Mutex g_mixerLock; /* The host seam's caller-storage mutex (win32
                              * backend is the same CRITICAL_SECTION inside) */
extern int g_mixerLockInit;
/* Restore-only render gate.  SFX replay decodes outside g_mixerLock, so the
 * callback must emit silence until every recreated voice has had its exact
 * slot/position/fade/handle published; otherwise it can play frame zero in
 * the short window after msmSePlay publishes the temporary voice. */
extern int g_savestateMixerMuted;

void mp6_lock(void);
void mp6_unlock(void);

/* A control transaction detaches at most every voice/channel plus one
 * replacement. Ownership moves under the mixer lock; heap work never does. */
typedef struct {
    int16_t *pcm[MP6_MSM_MAX_SFX_VOICES + MP6_MSM_MAX_CHAN + 1];
    size_t count;
} MsmPcmRetirement;

void mp6_pcm_detach(MsmPcmRetirement *retired, int16_t **pcm);

void mp6_pcm_release(MsmPcmRetirement *retired);

/* A separate lock for the loaded-group table, so group loads (file I/O)
 * never stall the audio callback, which never touches groups. Only the
 * opt-in leak-test threads call in from a second thread; msmSePlay copies
 * what it needs under the lock and decodes outside it. */
extern Mp6Mutex g_grpLock; /* Same CRITICAL_SECTION-backed mutex as g_mixerLock above */

void mp6_grp_lock(void);
void mp6_grp_unlock(void);

/* Everything ONE macro walk recovers: the note length, the volume envelope
 * and the key group. Filled by msm_bank.c's find_macro_first_sample, whose
 * header comment is the ground truth for every field. */
typedef struct {
    uint32_t lifeMs;   /* 0 unless the macro was fully linear + ms-timed */
    uint8_t keyGroup;  /* SetKeyGroup (0x59) group id, 0 = none */
    uint8_t keyGroupKill; /* SetKeyGroup kill flag */
    Mp6MsmSeEnv env;   /* the compiled volume program -- segCount 0 == none */
} MsmMacroScan;

/* ---- defined in msm_bridge.c */
void mp6_msm_stream_decode_ahead(void);
void mp6_msm_stream_finish_decode(int ch);
BOOL msm_audio_file_size(const char *path, uint32_t *sizeOut);
BOOL msm_pdt_get_pack(int streamId, PdtPack *out);
uint32_t msm_pdt_pack_frame_count(const PdtPack *pack);
MsmSeVoice *find_sfx_voice_by_no(int seNo);

/* ---- defined in msm_bank.c */
BOOL msm_read_range(uint32_t offset, uint32_t length, void *dst);
/* Game thread, once per tick (msmSysRegularProc): read the next piece of
 * the loaded groups' sample pools, then decode the next slice of their long
 * samples into MsmSeGroup.decoded. */
void msm_se_pool_fill(void);
void msm_se_decode_ahead(void);
/* Copies [offset, offset+length) of loaded group gid's sample pool (grpIdx
 * must still be the group in that slot) into dst, from its resident pool, or
 * from the disc at poolFileOfs when the pool is not resident. Takes
 * g_grpLock itself. */
BOOL msm_read_sample(uint16_t gid, int grpIdx, uint32_t poolFileOfs, uint32_t offset,
                     uint32_t length, void *dst);
/* A malloc'd copy of loaded group gid's (slot grpIdx) SDIR entry sdirIndex as
 * decoded ahead (adpcmFrames*14 samples), with the sample's first ADPCM byte
 * in *firstByte; NULL when it has not been decoded ahead. Takes g_grpLock. */
int16_t *msm_copy_decoded(uint16_t gid, int grpIdx, uint32_t sdirIndex, uint32_t adpcmFrames,
                          uint8_t *firstByte);
BOOL msm_group_span(MsmSeGroup *grp, uint64_t offset, uint64_t size, const char *what);
const Mp6MsmSeEnv *msm_se_group_fx_env(const MsmSeGroup *grp, int fxIndex);
BOOL msm_find_group_data(MsmSeGroup *grp, uint16_t targetGid, uint32_t *outOff);
const uint8_t *msm_pool_find_node(MsmSeGroup *grp, uint32_t listOfsField, uint16_t nodeId);
BOOL msm_resolve_first_sample(MsmSeGroup *grp, uint16_t objId, int key, int depth,
                          uint16_t *outSampleId, MsmMacroScan *outLife);
void mp6_se_install_env(const Mp6MsmSeEnv *env, const MsmSampleInfo *info,
                        int loopMode, Mp6MsmEnvPlan *out);
uint32_t mp6_se_authored_note_frames(const MsmSampleInfo *info, uint32_t lifeMs, int loopMode);
BOOL msm_lookup_sdir(MsmSeGroup *grp, uint16_t sampleId, MsmSampleInfo *out);
MsmSeGroup *msm_se_group_find_by_gid(uint16_t gid);
void msm_se_group_unload(MsmSeGroup *G);
s32 msm_se_group_materialize(MsmSeGroup *G, int grpIdx, int baseGrpF,
                         int dynBaseF, const char *why);
void msm_se_bank_init(const char *msmPath);

/* ---- defined in msm_diag.c */
void mp6_env_program_str(const Mp6MsmSeEnv *env, char *buf, size_t bufSize);
void mp6_grpswap_leaktest_maybe_start(void);
void mp6_se_leaktest_maybe_start(void);
void mp6_leaktest_maybe_start(void);
void mp6_se_timeline_census(void);

#endif /* MP6_MSM_INTERNAL_H */
