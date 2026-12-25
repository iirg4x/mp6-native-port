/* MP6 native port -- the msm engine's aux buses: presets, msmSysSetAux's
 * selection, MusyX's ReverbHI and Delay effects and the 160-sample block bus.
 * Contract in mp6_msm_aux.h.
 *
 * Sources, all in the pinned decomp:
 *  - selection and preset copy: src/msm/msmsys.c (msmSysSetAux,
 *    msmSysSetAuxParam), layouts in include/game/msm_data.h.
 *  - ReverbHI: src/musyx/runtime/StdReverb/reverb.c. ReverbHICreate is C
 *    there and is followed line for line; HandleReverb and DoCrossTalk are
 *    paired-single assembly only (the C fallbacks are empty TODOs), so they
 *    are translated here from that assembly, register for register.
 *  - Delay: src/musyx/runtime/Delay/delay_fx.c, followed line for line.
 *
 * Part of the msm engine: its state belongs to the SDL audio thread, so the
 * file is carved out of savestates like the other msm_*.c files (the chosen
 * presets travel in the audio shadow instead). */

#include "mp6_build.h"
#include "mp6_msm_aux.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Savestate carve-out; after this TU's headers (see mp6_host_section.h). */
#include "mp6_host_section.h"

enum { AUX_REVERBHI = 0, AUX_REVERBSTD = 1, AUX_CHORUS = 2, AUX_DELAY = 3 };

#define AUX_PARAM_BYTES 40 /* MSM_AUXPARAM: s8 type, 3 pad, 36-byte union */
#define AUX_MAX_PARAMS 32

typedef struct {
    int type;
    /* ReverbHI */
    float coloration, mix, time, damping, preDelay, crosstalk;
    uint32_t tempDisableFX;
    /* Delay */
    uint32_t delay[3], feedback[3], output[3];
} AuxParam;

/* _SND_REVHI_DELAYLINE, with its byte offsets kept as sample indexes. */
typedef struct {
    int32_t inPoint, outPoint, length;
    float *inputs;
    float lastOutput;
} RevDelayLine;

/* _SND_REVHI_WORK, channels 0..1 (the surround channel only ever receives
 * silence here: nothing sends to it in a stereo or mono mix). */
typedef struct {
    RevDelayLine AP[9];
    RevDelayLine C[9];
    float allPassCoeff;
    float combCoef[9];
    float lpLastout[3];
    float level;
    float damping;
    int32_t preDelayTime;
    float crosstalk;
    /* See handle_reverb: the hardware's pre-delay is one sample. */
    float preDelaySample[3];
} RevHiWork;

/* SND_AUX_DELAY's working half. */
typedef struct {
    uint32_t currentSize[3], currentPos[3], currentFeedback[3], currentOutput[3];
    int32_t *buf[3];
} DelayWork;

typedef struct {
    int type; /* -1 = no effect on this bus */
    int tempDisableFX;
    RevHiWork rev;
    DelayWork delay;
    /* The DSP feeds a block in and mixes the processed block out one block
     * later: in[] fills while ret[] (last block, processed) plays. */
    int32_t in[2][MP6_MSM_AUX_BLOCK];
    int32_t ret[2][MP6_MSM_AUX_BLOCK];
} AuxBus;

static AuxParam g_param[AUX_MAX_PARAMS];
static int g_paramCount;
static int g_paramNo[MP6_MSM_AUX_BUSES] = { MP6_MSM_AUXNO_NULL, MP6_MSM_AUXNO_NULL };
static AuxBus g_bus[MP6_MSM_AUX_BUSES] = { { .type = -1 }, { .type = -1 } };
static uint32_t g_blockPos;
static int g_outputMode = MP6_MSM_OUTPUT_STEREO;

static void bus_shutdown(AuxBus *bus);
static int aux_apply(void);

static uint32_t be32(const uint8_t *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static float bef(const uint8_t *p)
{
    uint32_t u = be32(p);
    float f;
    memcpy(&f, &u, sizeof f);
    return f;
}

int mp6_msm_aux_load(const uint8_t *raw, uint32_t size, int infoAuxA, int infoAuxB)
{
    int i, j;
    g_paramCount = 0;
    /* msmSysInit: a NULL slot stays off for good, any other waits for its
     * first msmSysSetAux. */
    g_paramNo[0] = infoAuxA == MP6_MSM_AUXNO_NULL ? MP6_MSM_AUXNO_NULL : MP6_MSM_AUXNO_UNSET;
    g_paramNo[1] = infoAuxB == MP6_MSM_AUXNO_NULL ? MP6_MSM_AUXNO_NULL : MP6_MSM_AUXNO_UNSET;
    /* MP6_MSM_AUX=0: both buses off, the dry mix only (A/B listening). */
    {
        const char *lever = getenv("MP6_MSM_AUX");
        if (lever != NULL && strcmp(lever, "0") == 0) {
            g_paramNo[0] = g_paramNo[1] = MP6_MSM_AUXNO_NULL;
            return 0;
        }
    }
    if (size == 0) return 0;
    /* The table is padded to the file's 32-byte alignment (MP6_SND.msm: 288
     * bytes, seven 40-byte presets); msmsys.c just indexes it. */
    if (raw == NULL || size < AUX_PARAM_BYTES || size / AUX_PARAM_BYTES > AUX_MAX_PARAMS) {
        fprintf(stderr, "[AUDIO] aux: malformed aux parameter table (%u bytes) -- no effects\n",
                (unsigned)size);
        g_paramNo[0] = g_paramNo[1] = MP6_MSM_AUXNO_NULL;
        return -1;
    }
    g_paramCount = (int)(size / AUX_PARAM_BYTES);
    for (i = 0; i < g_paramCount; i++) {
        const uint8_t *e = raw + (size_t)i * AUX_PARAM_BYTES;
        const uint8_t *u = e + 4;
        AuxParam *p = &g_param[i];
        memset(p, 0, sizeof *p);
        p->type = (int8_t)e[0];
        if (p->type == AUX_REVERBHI || p->type == AUX_REVERBSTD) {
            p->tempDisableFX = be32(u);
            p->coloration = bef(u + 4);
            p->mix = bef(u + 8);
            p->time = bef(u + 12);
            p->damping = bef(u + 16);
            p->preDelay = bef(u + 20);
            p->crosstalk = bef(u + 24);
        } else if (p->type == AUX_DELAY) {
            for (j = 0; j < 3; j++) {
                p->delay[j] = be32(u + 4 * j);
                p->feedback[j] = be32(u + 12 + 4 * j);
                p->output[j] = be32(u + 24 + 4 * j);
            }
        }
    }
    /* msmSysInit ends with msmSysSetAuxParam(info->auxParamA, info->auxParamB):
     * the file's own presets play until a scene picks another (MP6_SND.msm:
     * bus A preset 0, a light ReverbHI; game/audio.c only calls msmSysSetAux
     * when a scene's choice differs from the last, starting from preset 0). */
    for (i = 0; i < MP6_MSM_AUX_BUSES; i++) bus_shutdown(&g_bus[i]);
    if (g_paramNo[0] != MP6_MSM_AUXNO_NULL && infoAuxA >= 0) g_paramNo[0] = infoAuxA;
    if (g_paramNo[1] != MP6_MSM_AUXNO_NULL && infoAuxB >= 0) g_paramNo[1] = infoAuxB;
    if (aux_apply() != 0) {
        fprintf(stderr, "[AUDIO] aux: the file's default presets are invalid -- no effects\n");
        g_paramNo[0] = g_paramNo[1] = MP6_MSM_AUXNO_NULL;
        return -1;
    }
    return 0;
}

/* ---------------------------------------------------------------------
 * ReverbHI (reverb.c)
 * --------------------------------------------------------------------- */

static int dl_create(RevDelayLine *dl, int32_t length)
{
    dl->length = length;
    dl->inputs = (float *)calloc((size_t)length, sizeof(float));
    dl->lastOutput = 0.0f;
    dl->inPoint = 0;
    dl->outPoint = 0;
    return dl->inputs != NULL;
}

static void dl_setdelay(RevDelayLine *dl, int32_t len)
{
    dl->outPoint = dl->inPoint - len;
    while (dl->outPoint < 0) dl->outPoint += dl->length;
}

static void revhi_free(RevHiWork *rev)
{
    int i;
    for (i = 0; i < 9; i++) {
        free(rev->AP[i].inputs);
        free(rev->C[i].inputs);
        rev->AP[i].inputs = rev->C[i].inputs = NULL;
    }
}

/* ReverbHICreate: same ranges, delay lengths, coefficients and damping. */
static int revhi_create(RevHiWork *rev, float coloration, float time, float mix, float damping,
                        float preDelay, float crosstalk)
{
    static const int lens[] = { 1789, 1999, 2333, 433, 149, 47, 73, 67 };
    int i, k;
    if (coloration < 0.f || coloration > 1.f || time < 0.01f || time > 10.f || mix < 0.f ||
        mix > 1.f || crosstalk < 0.f || crosstalk > 1.f || damping < 0.f || damping > 1.f ||
        preDelay < 0.f || preDelay > 0.1f) {
        return 0;
    }
    memset(rev, 0, sizeof *rev);
    for (k = 0; k < 3; ++k) {
        for (i = 0; i < 3; ++i) {
            if (!dl_create(&rev->C[i + k * 3], lens[i] + 2)) goto oom;
            dl_setdelay(&rev->C[i + k * 3], lens[i]);
            rev->combCoef[i + k * 3] = powf(10.f, (lens[i] * -3) / (32000.f * time));
        }
        for (i = 0; i < 2; ++i) {
            if (!dl_create(&rev->AP[i + k * 3], lens[i + 3] + 2)) goto oom;
            dl_setdelay(&rev->AP[i + k * 3], lens[i + 3]);
        }
        if (!dl_create(&rev->AP[k * 3 + 2], lens[k + 5] + 2)) goto oom;
        dl_setdelay(&rev->AP[k * 3 + 2], lens[k + 5]);
        rev->lpLastout[k] = 0.f;
    }
    rev->allPassCoeff = coloration;
    rev->level = mix;
    rev->crosstalk = crosstalk;
    rev->damping = damping;
    if (rev->damping < 0.05f) rev->damping = 0.05f;
    rev->damping = 1.f - (rev->damping * 0.8f + 0.05f);
    rev->preDelayTime = preDelay != 0.f ? (int32_t)(preDelay * 32000.f) : 0;
    return 1;
oom:
    revhi_free(rev);
    return 0;
}

/* Writes one comb or all-pass input and reads its delayed output, advancing
 * both points with the assembly's wrap (compare after the step, then 0). */
static float dl_step(RevDelayLine *dl, float input)
{
    float out;
    dl->inputs[dl->inPoint] = input;
    if (++dl->inPoint == dl->length) dl->inPoint = 0;
    out = dl->inputs[dl->outPoint];
    if (++dl->outPoint == dl->length) dl->outPoint = 0;
    return out;
}

static int32_t f2i_trunc(float v)
{
    /* fctiwz: toward zero, saturating. */
    if (v >= 2147483647.0f) return 2147483647;
    if (v <= -2147483648.0f) return (-2147483647 - 1);
    return (int32_t)v;
}

static int32_t f2i_round(float v)
{
    /* fctiw under the default FPSCR: nearest, ties to even, saturating. */
    if (v >= 2147483647.0f) return 2147483647;
    if (v <= -2147483648.0f) return (-2147483647 - 1);
    return (int32_t)lrintf(v);
}

/* HandleReverb(buf, rev, k), from the assembly. Per sample: three combs on
 * the (pre-delayed) input, summed; two all-passes; x0.3 and the damping
 * low-pass; a third all-pass; then out = 0.6*level*wet + (0.6-0.6*level)*in,
 * truncated back into the buffer.
 *
 * Pre-delay: the assembly reads preDelayPtr[k] from the struct, steps it, and
 * stores the stepped pointer with `stw r29, 440(r30)` -- r30 holding
 * preDelayLine[k], not the struct -- so the struct's pointer never moves and
 * every sample swaps through preDelayLine[k][0]: a one-sample delay whatever
 * the preset asks. That is what the hardware played; it is reproduced (the
 * stray pointer store into the line, which nothing reads, is not). */
static void handle_reverb(int32_t *buf, RevHiWork *rv, int k)
{
    const float coeff = rv->allPassCoeff;
    const float wet = rv->level * 0.6f;
    const float dry = 0.6f - wet;
    RevDelayLine *c0 = &rv->C[3 * k], *c1 = &rv->C[3 * k + 1], *c2 = &rv->C[3 * k + 2];
    RevDelayLine *a0 = &rv->AP[3 * k], *a1 = &rv->AP[3 * k + 1], *a2 = &rv->AP[3 * k + 2];
    float lp = rv->lpLastout[k];
    int n;
    for (n = 0; n < MP6_MSM_AUX_BLOCK; n++) {
        const float in = (float)buf[n];
        float x = in, sum, w, y, r;
        if (rv->preDelayTime != 0) {
            x = rv->preDelaySample[k];
            rv->preDelaySample[k] = in;
        }
        r = dl_step(c0, rv->combCoef[3 * k] * c0->lastOutput + x);
        c0->lastOutput = r;
        sum = r;
        r = dl_step(c1, rv->combCoef[3 * k + 1] * c1->lastOutput + x);
        c1->lastOutput = r;
        sum += r;
        r = dl_step(c2, rv->combCoef[3 * k + 2] * c2->lastOutput + x);
        c2->lastOutput = r;
        sum += r;

        w = coeff * a0->lastOutput + sum;
        y = a0->lastOutput - coeff * w;
        a0->lastOutput = dl_step(a0, w);

        w = coeff * a1->lastOutput + y;
        y = a1->lastOutput - coeff * w;
        a1->lastOutput = dl_step(a1, w);

        y *= 0.3f;
        y = rv->damping * lp + y;
        lp = y;

        w = coeff * a2->lastOutput + y;
        y = a2->lastOutput - coeff * w;
        a2->lastOutput = dl_step(a2, w);

        buf[n] = f2i_trunc(wet * y + dry * in);
    }
    rv->lpLastout[k] = lp;
}

/* DoCrossTalk(a, b, start, end), from the assembly (MusyX 2.0.4: no 0.6
 * scale): each pair becomes a' = a*end + b*start, b' = a*start + b*end. */
static void do_crosstalk(int32_t *a, int32_t *b, float start, float end)
{
    int n;
    for (n = 0; n < MP6_MSM_AUX_BLOCK; n++) {
        const float x = (float)a[n], y = (float)b[n];
        a[n] = f2i_round(x * end + y * start);
        b[n] = f2i_round(x * start + y * end);
    }
}

/* ReverbHICallback, channels 0 and 1. */
static void revhi_process(AuxBus *bus)
{
    RevHiWork *rv = &bus->rev;
    if (bus->tempDisableFX) return;
    if (rv->crosstalk != 0.f) {
        do_crosstalk(bus->in[0], bus->in[1], rv->crosstalk * 0.5f, 1.f - rv->crosstalk * 0.5f);
    }
    handle_reverb(bus->in[0], rv, 0);
    handle_reverb(bus->in[1], rv, 1);
}

/* ---------------------------------------------------------------------
 * Delay (delay_fx.c)
 * --------------------------------------------------------------------- */

static void delay_free(DelayWork *d)
{
    int i;
    for (i = 0; i < 3; i++) {
        free(d->buf[i]);
        d->buf[i] = NULL;
    }
}

static int delay_create(DelayWork *d, const AuxParam *p)
{
    int i;
    memset(d, 0, sizeof *d);
    for (i = 0; i < 3; ++i) {
        if (p->delay[i] < 5) return 0; /* would size a negative ring */
        d->currentSize[i] = ((p->delay[i] - 5) * 32 + 159) / 160;
        if (d->currentSize[i] == 0) d->currentSize[i] = 1;
        d->currentPos[i] = 0;
        d->currentFeedback[i] = (p->feedback[i] << 7) / 100;
        d->currentOutput[i] = (p->output[i] << 7) / 100;
        d->buf[i] = (int32_t *)calloc((size_t)d->currentSize[i] * MP6_MSM_AUX_BLOCK, sizeof(int32_t));
        if (d->buf[i] == NULL) {
            delay_free(d);
            return 0;
        }
    }
    return 1;
}

/* sndAuxCallbackDelay: the products are s32 * u32 (unsigned, wrapping), cast
 * back to s32, then shifted. */
static void delay_process(AuxBus *bus)
{
    DelayWork *c = &bus->delay;
    int ch, i;
    for (ch = 0; ch < 2; ch++) {
        int32_t *io = bus->in[ch];
        int32_t *line = c->buf[ch] + c->currentPos[ch] * MP6_MSM_AUX_BLOCK;
        for (i = 0; i < MP6_MSM_AUX_BLOCK; ++i) {
            const int32_t v = line[i];
            line[i] = io[i] + ((int32_t)((uint32_t)v * c->currentFeedback[ch]) >> 7);
            io[i] = (int32_t)((uint32_t)v * c->currentOutput[ch]) >> 7;
        }
    }
    for (ch = 0; ch < 3; ch++) {
        c->currentPos[ch] = (c->currentPos[ch] + 1) % c->currentSize[ch];
    }
}

/* ---------------------------------------------------------------------
 * Selection (msmsys.c)
 * --------------------------------------------------------------------- */

static void bus_shutdown(AuxBus *bus)
{
    if (bus->type == AUX_REVERBHI) revhi_free(&bus->rev);
    if (bus->type == AUX_DELAY) delay_free(&bus->delay);
    bus->type = -1;
    memset(bus->in, 0, sizeof bus->in);
    memset(bus->ret, 0, sizeof bus->ret);
}

static int bus_prepare(AuxBus *bus, const AuxParam *p)
{
    switch (p->type) {
    case AUX_REVERBHI:
        /* sndAuxCallbackPrepareReverbHI clears tempDisableFX. */
        bus->tempDisableFX = 0;
        if (!revhi_create(&bus->rev, p->coloration, p->time, p->mix, p->damping, p->preDelay, p->crosstalk))
            return 0;
        break;
    case AUX_DELAY:
        if (!delay_create(&bus->delay, p)) return 0;
        break;
    default:
        /* ReverbSTD and Chorus: MP6_SND.msm has none (aux_types test). */
        fprintf(stderr, "[AUDIO] aux: preset type %d is not one MP6_SND.msm uses -- bus off\n", p->type);
        return 0;
    }
    bus->type = p->type;
    return 1;
}

static int aux_apply(void)
{
    int i;
    for (i = 0; i < MP6_MSM_AUX_BUSES; i++) {
        if (g_paramNo[i] < 0) continue;
        if (g_paramNo[i] >= g_paramCount || !bus_prepare(&g_bus[i], &g_param[g_paramNo[i]])) {
            fprintf(stderr, "[AUDIO] aux: preset %d for bus %c is invalid\n", g_paramNo[i], 'A' + i);
            return 1;
        }
    }
    return 0;
}

int mp6_msm_aux_select(int auxA, int auxB)
{
    int i;
    /* msmSysSetAux: every installed effect is shut down first. */
    for (i = 0; i < MP6_MSM_AUX_BUSES; i++) bus_shutdown(&g_bus[i]);
    if (g_paramNo[0] != MP6_MSM_AUXNO_NULL && auxA >= 0) g_paramNo[0] = auxA;
    if (g_paramNo[1] != MP6_MSM_AUXNO_NULL && auxB >= 0) g_paramNo[1] = auxB;
    return aux_apply();
}

void mp6_msm_aux_current(int32_t out[MP6_MSM_AUX_BUSES])
{
    out[0] = g_paramNo[0];
    out[1] = g_paramNo[1];
}

void mp6_msm_aux_restore(const int32_t in[MP6_MSM_AUX_BUSES])
{
    int i;
    for (i = 0; i < MP6_MSM_AUX_BUSES; i++) bus_shutdown(&g_bus[i]);
    for (i = 0; i < MP6_MSM_AUX_BUSES; i++) {
        /* A NULL bus is a property of the file, not of the state. */
        if (g_paramNo[i] != MP6_MSM_AUXNO_NULL && in[i] >= MP6_MSM_AUXNO_UNSET && in[i] < g_paramCount)
            g_paramNo[i] = in[i];
    }
    g_blockPos = 0;
    (void)aux_apply();
}

int mp6_msm_aux_active(int bus)
{
    return bus >= 0 && bus < MP6_MSM_AUX_BUSES && g_bus[bus].type >= 0;
}

static int16_t clamp16(int32_t v)
{
    return (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
}

void mp6_msm_aux_mix(int32_t *const send[MP6_MSM_AUX_BUSES], int16_t *out, uint32_t frames)
{
    uint32_t f;
    int b;
    if (!mp6_msm_aux_active(0) && !mp6_msm_aux_active(1)) {
        g_blockPos = 0;
        return;
    }
    for (f = 0; f < frames; f++) {
        int32_t l = out[f * 2], r = out[f * 2 + 1];
        for (b = 0; b < MP6_MSM_AUX_BUSES; b++) {
            AuxBus *bus = &g_bus[b];
            if (bus->type < 0) continue;
            l += bus->ret[0][g_blockPos];
            r += bus->ret[1][g_blockPos];
            if (send[b] != NULL) {
                bus->in[0][g_blockPos] += send[b][f * 2];
                bus->in[1][g_blockPos] += send[b][f * 2 + 1];
            }
        }
        out[f * 2] = clamp16(l);
        out[f * 2 + 1] = clamp16(r);
        if (++g_blockPos == MP6_MSM_AUX_BLOCK) {
            g_blockPos = 0;
            for (b = 0; b < MP6_MSM_AUX_BUSES; b++) {
                AuxBus *bus = &g_bus[b];
                if (bus->type < 0) continue;
                if (bus->type == AUX_REVERBHI) revhi_process(bus);
                else if (bus->type == AUX_DELAY) delay_process(bus);
                memcpy(bus->ret, bus->in, sizeof bus->ret);
                memset(bus->in, 0, sizeof bus->in);
            }
        }
    }
}

void mp6_msm_set_output_mode(int mode)
{
    g_outputMode = mode;
}

int mp6_msm_output_mode(void)
{
    return g_outputMode;
}
