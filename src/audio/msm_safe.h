#ifndef MP6_MSM_SAFE_H
#define MP6_MSM_SAFE_H

#include <stdint.h>

/* A malformed but file-contained bank must not turn a tiny header into a
 * multi-gigabyte decoded allocation.  32 Mi PCM frames is over ten minutes
 * at MP6's authored 32 kHz stream rate and comfortably exceeds the retail
 * bank census; the byte ceiling bounds peak stream decode workspace to
 * 256 MiB (8 bytes per PCM frame for stereo output + L/R temporaries). */
#define MP6_MSM_MAX_DECODED_PCM_FRAMES (32u * 1024u * 1024u)
#define MP6_MSM_MAX_DECODED_BYTES      (256u * 1024u * 1024u)

static inline int mp6_msm_decode_budget_valid(uint64_t pcmFrames,
                                               uint32_t peakBytesPerFrame)
{
    return pcmFrames > 0 && pcmFrames <= MP6_MSM_MAX_DECODED_PCM_FRAMES &&
           peakBytesPerFrame > 0 &&
           pcmFrames <= (uint64_t)MP6_MSM_MAX_DECODED_BYTES / peakBytesPerFrame;
}

/* Small, dependency-free helpers shared by the production parser/mixer and
 * its focused regression test.  All arithmetic is widened before addition so
 * malformed 32-bit file offsets cannot wrap back into an apparently-valid
 * span. */
static inline int mp6_msm_span_valid_u32(uint32_t total, uint32_t offset, uint32_t size)
{
    return (uint64_t)offset <= (uint64_t)total &&
           (uint64_t)size <= (uint64_t)total - (uint64_t)offset;
}

/* Validate an authored SAMPLE_HEADER loop.  MuSyX data in MP6 contains a
 * handful of loop lengths that include the terminal sample (end == total+1),
 * so accept that documented on-disc shape and clamp the exclusive native end
 * to total.  Larger overruns are malformed.  Returns 1 for a loop, 0 for a
 * one-shot, and -1 for invalid loop metadata. */
static inline int mp6_msm_loop_bounds(uint32_t total, uint32_t start,
                                      uint32_t length, uint32_t *end_out)
{
    uint64_t end;
    if (length == 0) {
        if (end_out) *end_out = 0;
        return 0;
    }
    if (total == 0 || start >= total) {
        return -1;
    }
    end = (uint64_t)start + (uint64_t)length;
    if (end > (uint64_t)total + 1u || end <= start) {
        return -1;
    }
    if (end > total) end = total;
    if (end_out) *end_out = (uint32_t)end;
    return 1;
}

/* Wrap a Q16.16 source position into [start,end).  Modulo handles a very
 * large resampling step without repeated subtraction or a second OOB read. */
static inline int mp6_msm_wrap_q16(uint64_t *position, uint32_t start, uint32_t end)
{
    uint64_t start_q, end_q, span_q;
    if (position == 0 || start >= end) return 0;
    start_q = (uint64_t)start << 16;
    end_q = (uint64_t)end << 16;
    if (*position < end_q) return 1;
    span_q = end_q - start_q;
    *position = start_q + ((*position - end_q) % span_q);
    return 1;
}

/* Mixer end-of-buffer policy shared by streams and SFX. A clear authored
 * loop flag is terminal (the caller deactivates the voice and reports DONE);
 * a set flag wraps to the validated loop interval. */
static inline int mp6_msm_resolve_end_q16(uint64_t *position, int loop,
                                          uint32_t start, uint32_t end)
{
    return loop ? mp6_msm_wrap_q16(position, start, end) : 0;
}

/* SFX voice capacity: a static table sized for 32 with
 * an active count of 16 or 32 latched per run. Slot index is identity (mixer
 * order, savestate slot, allocation order), so at 16 the first-free scan never
 * looks past slot 15 and allocation is exactly as before; one array size keeps
 * one savestate layout. */
#define MP6_MSM_SFX_VOICES_REDUCED 16
#define MP6_MSM_SFX_VOICES_RETAIL  32

/* GP6E01's MSM_INFO.sfx is 32. Only an explicit 16 selects the smaller
 * pool. The saved counts and the on-disk slot layout stay unchanged. */
static inline int mp6_msm_voice_cap_clamp(int requested)
{
    return requested == MP6_MSM_SFX_VOICES_REDUCED ? MP6_MSM_SFX_VOICES_REDUCED
                                                   : MP6_MSM_SFX_VOICES_RETAIL;
}

/* The only two values a capture may carry.  Used by the savestate voice
 * marshal's preflight, which must reject a corrupt capacity BEFORE it is
 * used to bound a loop over the on-disk 32-entry voice table. */
static inline int mp6_msm_voice_cap_valid(int cap)
{
    return cap == MP6_MSM_SFX_VOICES_REDUCED || cap == MP6_MSM_SFX_VOICES_RETAIL;
}

/* Cross-capacity savestate rule. The file always holds 32 slots.
 *   16 -> 32: every slot restores in place; the rest are free.
 *   32 -> 16: slots 0..15 restore; voices in 16..31 are dropped and logged,
 *             never remapped, never a load failure (a dropped one-shot looks
 *             finished). The next-handle counter still restores, so a dropped
 *             handle is never reissued. */
static inline int mp6_msm_voice_slot_restorable(int slot, int liveCap)
{
    return slot >= 0 && slot < liveCap;
}

/* ---------------------------------------------------------------------
 * Authored macro volume envelope.
 * Three opcodes move volume, all piecewise-linear in the engine's 16.16
 * domain (synthmacros.c):
 *   0x0d ScaleVolume  instant: volume = base * scale / 127, base = current
 *                     volume, or orgVolume when (u8)(para[1] >> 8) != 0
 *   0x0f Envelope     linear ramp from the current volume to
 *                     (volume * scale) >> 7 over N ms, then held
 *   0x14 FadeIn       the same ramp from zero
 * The ramp advances per millisecond, so N ms is literal.
 *
 * Refused (the whole envelope, never approximated): 0x0c/0x16 ADSR, 0x21
 * ScaleVolumeDLS, the bias byte (u8)(para[0] >> 16), a volume curve other than
 * 0xFFFF, tick-timed ramps, non-linear macro time.
 *
 * All three are multiplicative on the running volume (ScaleVolume's other
 * base is orgVolume), so the curve as a fraction of orgVolume doesn't depend
 * on orgVolume: it is modelled as full scale and the mixer keeps applying the
 * authored volume through baseVol. That makes the engine's 0x7f0000 clamp fire
 * earlier here, and a clamp is a refusal, so this errs conservative. The
 * engine's dB volume table vs the mixer's linear law is an older, separate
 * difference.
 *
 * segCount 0 means nothing to model, and the mixer then leaves the voice's
 * gain bit-identical.
 *
 * MP6_MSM_SE_ENV_MAX_SEGS is a quality knob, not a safety bound: the widest
 * program on the disc has 2 segments, but repeated instant ScaleVolumes can
 * emit a move per macro step and the format bounds steps only loosely.
 * Exceeding it refuses the envelope (flat gain). Programs live in a sparse
 * table (10 disc-wide), so headroom costs 160 bytes. */
#define MP6_MSM_SE_ENV_MAX_SEGS 6

/* Full scale in the engine's 16.16 volume domain: 127.0, the same ceiling
 * mcmdScaleVolume/DoEnvelopeCalculation clamp against (0x7f0000). Also the
 * modelled orgVolume, and the value every multiplier is normalized against. */
#define MP6_MSM_ENV_UNITY 0x7f0000u

typedef struct {
    uint32_t startMs;  /* start of this move, ms after the macro's StartSample */
    uint32_t durMs;    /* 0 == an instantaneous set (mcmdScaleVolume) */
    float from;        /* multiplier at startMs */
    float to;          /* multiplier at startMs+durMs, and held after it */
} Mp6MsmEnvSeg;

typedef struct {
    uint8_t segCount;  /* 0 == nothing modelled; the mixer stays exactly flat */
    Mp6MsmEnvSeg seg[MP6_MSM_SE_ENV_MAX_SEGS];
} Mp6MsmSeEnv;

/* The same program with every millisecond boundary resolved ONCE to the
 * voice's own sample-frame clock, so the per-frame evaluator below is a
 * couple of compares and one lerp -- no division, no per-voice mutable
 * state, nothing for a savestate to marshal. */
typedef struct {
    uint8_t  segCount;
    uint64_t startF[MP6_MSM_SE_ENV_MAX_SEGS];
    uint64_t endF[MP6_MSM_SE_ENV_MAX_SEGS];
    float    from[MP6_MSM_SE_ENV_MAX_SEGS];
    float    to[MP6_MSM_SE_ENV_MAX_SEGS];
} Mp6MsmEnvPlan;

/* Fold a compiled 16.16 volume into a multiplier of full scale.  Returns 0 --
 * refuse the program -- for a volume outside the engine's own domain, so no
 * caller has to re-derive the ceiling.  The result is always in [0,1]. */
static inline int mp6_msm_env_mul_from_vol(uint32_t vol, float *out)
{
    if (out == 0 || vol > MP6_MSM_ENV_UNITY) return 0;
    *out = (float)vol / (float)MP6_MSM_ENV_UNITY;
    return 1;
}

/* Decode one volume opcode as synthmacros.c runs it: curVol is the running
 * 16.16 volume, orgVol the voice's orgVolume. Fills the move's endpoints and
 * duration (0 = instant). 0 means not a volume opcode or a refused feature;
 * the caller must then refuse the envelope. */
static inline int mp6_msm_env_vol_step(uint8_t opcode, uint32_t p0, uint32_t p1,
                                       uint32_t curVol, uint32_t orgVol,
                                       uint32_t *outFrom, uint32_t *outTo,
                                       uint32_t *outDurMs)
{
    uint32_t scale = (p0 >> 8) & 0xFFu;
    uint32_t bias  = (p0 >> 16) & 0xFFu;                      /* additive, not modelled */
    uint32_t curve = ((p0 >> 24) & 0xFFu) | ((p1 & 0xFFu) << 8);
    uint64_t v;

    if (outFrom == 0 || outTo == 0 || outDurMs == 0) return 0;
    if (bias != 0) return 0;
    if (curve != 0xFFFFu) return 0; /* TranslateVolume applies a real curve */

    if (opcode == 0x0Du) { /* mcmdScaleVolume -- instantaneous */
        uint32_t base = ((p1 >> 8) & 0xFFu) != 0 ? orgVol : curVol;
        v = ((uint64_t)base * scale) / 127u;
        if (v > MP6_MSM_ENV_UNITY) return 0; /* the engine clamps; a clamp is not linear */
        *outFrom = curVol;
        *outTo = (uint32_t)v;
        *outDurMs = 0;
        return 1;
    }

    if (opcode == 0x0Fu || opcode == 0x14u) { /* mcmdEnvelope / mcmdFadeIn */
        uint32_t durMs;
        if (((p1 >> 8) & 1u) == 0) return 0; /* tick-timed: sndConvertTicks needs live tempo */
        durMs = (p1 >> 16) & 0xFFFFu;
        if (durMs == 0) durMs = 1;           /* DoEnvelopeCalculation's own mstime==0 -> 1 */
        v = ((uint64_t)curVol * scale) >> 7;
        if (v > MP6_MSM_ENV_UNITY) return 0;
        *outFrom = (opcode == 0x14u) ? 0u : curVol;
        *outTo = (uint32_t)v;
        *outDurMs = durMs;
        return 1;
    }

    return 0;
}

/* A constant program (every move instant at time zero) needs no clock, so it
 * may go on looping voices; the bank's muted fx are exactly that. */
static inline int mp6_msm_env_is_constant(const Mp6MsmSeEnv *env)
{
    int i;
    if (env == 0 || env->segCount == 0) return 0;
    for (i = 0; i < (int)env->segCount && i < MP6_MSM_SE_ENV_MAX_SEGS; i++) {
        if (env->seg[i].startMs != 0 || env->seg[i].durMs != 0) return 0;
    }
    return 1;
}

/* Resolve a compiled program onto a voice whose playback clock ticks in
 * `rateHz` sample frames.  Returns 1 when `out` carries a usable plan, 0 when
 * it carries the neutral one (segCount 0 -- the mixer leaves gain alone).
 * Fails closed on a non-monotonic or wrapping program rather than trusting
 * the compiler upstream. */
static inline int mp6_msm_env_plan(const Mp6MsmSeEnv *env, uint32_t rateHz,
                                   Mp6MsmEnvPlan *out)
{
    int i;
    uint64_t prevEnd = 0;
    if (out == 0) return 0;
    out->segCount = 0;
    for (i = 0; i < MP6_MSM_SE_ENV_MAX_SEGS; i++) {
        out->startF[i] = 0; out->endF[i] = 0;
        out->from[i] = 1.0f; out->to[i] = 1.0f;
    }
    if (env == 0 || rateHz == 0 || env->segCount == 0) return 0;
    if (env->segCount > MP6_MSM_SE_ENV_MAX_SEGS) return 0;
    for (i = 0; i < (int)env->segCount; i++) {
        uint64_t startF = ((uint64_t)env->seg[i].startMs * rateHz) / 1000u;
        uint64_t endF = (((uint64_t)env->seg[i].startMs + (uint64_t)env->seg[i].durMs)
                         * rateHz) / 1000u;
        float from = env->seg[i].from, to = env->seg[i].to;
        if (endF < startF || startF < prevEnd) return 0; /* not monotonic in time */
        /* The !(>=) forms also reject NaN, which a garbled bank could reach
         * only through a corrupted in-memory program -- but this is the last
         * gate before a float goes into the audio callback's gain. */
        if (!(from >= 0.0f) || from > 1.0f) return 0;
        if (!(to >= 0.0f) || to > 1.0f) return 0;
        out->startF[i] = startF;
        out->endF[i] = endF;
        out->from[i] = from;
        out->to[i] = to;
        prevEnd = endF;
    }
    out->segCount = env->segCount;
    return 1;
}

/* The multiplier at sample frame `frame`.  Exactly 1.0f before the first
 * move and for an empty plan, so a caller can apply it unconditionally
 * without changing a voice that has no envelope. */
static inline float mp6_msm_env_mul(const Mp6MsmEnvPlan *plan, uint64_t frame)
{
    int i;
    float level = 1.0f;
    if (plan == 0 || plan->segCount == 0) return 1.0f;
    for (i = 0; i < (int)plan->segCount && i < MP6_MSM_SE_ENV_MAX_SEGS; i++) {
        if (frame >= plan->endF[i]) {   /* finished -- also the instantaneous case */
            level = plan->to[i];
            continue;
        }
        if (frame < plan->startF[i]) return level; /* not started yet */
        /* At or inside the move. The boundary belongs to the MOVE, not to the
         * level before it: DoEnvelopeCalculation assigns svoice->volume =
         * start_vol the instant it runs, so a mcmdFadeIn at time zero is
         * SILENT on its first frame. Treating startF as "not started" instead
         * emitted one frame at the pre-fade level -- a full-scale sample in
         * front of every fade-in. endF > frame >= startF here, so the span
         * below is non-zero. */
        return plan->from[i] + (plan->to[i] - plan->from[i]) *
               ((float)(frame - plan->startF[i]) /
                (float)(plan->endF[i] - plan->startF[i]));
    }
    return level;
}

/* Convert a positive millisecond fade duration to output frames without a
 * narrowing wrap.  INT_MAX milliseconds at 48 kHz exceeds uint32_t; a
 * saturated duration remains monotonic and simply approaches a zero step. */
static inline uint32_t mp6_msm_fade_frames_from_ms(int32_t speedMs, uint32_t rateHz)
{
    uint64_t frames;
    if (speedMs <= 0 || rateHz == 0) return 0;
    frames = ((uint64_t)(uint32_t)speedMs * rateHz) / 1000u;
    if (frames == 0) frames = 1;
    if (frames > UINT32_MAX) frames = UINT32_MAX;
    return (uint32_t)frames;
}

#endif /* MP6_MSM_SAFE_H */
