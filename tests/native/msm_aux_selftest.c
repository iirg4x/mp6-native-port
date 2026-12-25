/* src/audio/msm_aux.c: msmSysSetAux's selection rules and the two effects
 * MP6_SND.msm uses, driven through the mixer-facing calls. Presets are two
 * of the disc's own (aux table entries 1 and 2). */
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "../../src/audio/mp6_msm_aux.h"

static int fail(const char *what)
{
    printf("FAIL: %s\n", what);
    return 1;
}

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}

static void putf(uint8_t *p, float f)
{
    uint32_t u;
    memcpy(&u, &f, sizeof u);
    put32(p, u);
}

#define FRAMES (32000 * 2) /* two seconds */
static int16_t out[FRAMES * 2];
static int32_t send[FRAMES * 2];

/* One impulse of `amp` on bus A's left input at frame 0, then silence. */
static void run_impulse(int amp)
{
    int32_t *sends[MP6_MSM_AUX_BUSES] = { send, NULL };
    memset(out, 0, sizeof out);
    memset(send, 0, sizeof send);
    send[0] = amp;
    mp6_msm_aux_mix(sends, out, FRAMES);
}

static double energy(int from, int to)
{
    double e = 0.0;
    for (int f = from; f < to; f++) e += (double)out[f * 2] * out[f * 2] + (double)out[f * 2 + 1] * out[f * 2 + 1];
    return e;
}

int main(void)
{
    uint8_t raw[2 * 40];
    int32_t cur[2];
    memset(raw, 0, sizeof raw);
    /* [0] ReverbHI: coloration .5, mix .85, time 2, damping .2, preDelay .025, crosstalk .2 */
    raw[0] = 0;
    putf(raw + 8, 0.5f); putf(raw + 12, 0.85f); putf(raw + 16, 2.0f);
    putf(raw + 20, 0.2f); putf(raw + 24, 0.025f); putf(raw + 28, 0.2f);
    /* [1] Delay: 240/240/220 ms, feedback 15/15/10 %, output 47/47/42 % */
    raw[40] = 3;
    put32(raw + 44, 240); put32(raw + 48, 240); put32(raw + 52, 220);
    put32(raw + 56, 15); put32(raw + 60, 15); put32(raw + 64, 10);
    put32(raw + 68, 47); put32(raw + 72, 47); put32(raw + 76, 42);

    /* The disc marks bus B NULL. */
    /* msmSysInit installs the file's own choice (bus A preset 0) at once. */
    if (mp6_msm_aux_load(raw, sizeof raw, 0, MP6_MSM_AUXNO_NULL) != 0) return fail("load");
    mp6_msm_aux_current(cur);
    if (cur[0] != 0 || cur[1] != MP6_MSM_AUXNO_NULL || !mp6_msm_aux_active(0) || mp6_msm_aux_active(1))
        return fail("the file's presets run from init");
    if (mp6_msm_aux_select(-1, -1) != 0) return fail("negative requests");
    mp6_msm_aux_current(cur);
    if (cur[0] != 0 || !mp6_msm_aux_active(0)) return fail("negative requests keep the preset");

    /* Delay on A; B stays off whatever it is asked. */
    if (mp6_msm_aux_select(1, 0) != 0) return fail("select delay");
    if (!mp6_msm_aux_active(0) || mp6_msm_aux_active(1)) return fail("NULL bus stays off");
    mp6_msm_aux_current(cur);
    if (cur[0] != 1 || cur[1] != MP6_MSM_AUXNO_NULL) return fail("current presets");
    run_impulse(10000);
    /* ((240 - 5) * 32 + 159) / 160 = 47 blocks of ring: the impulse comes back
     * when block 47 is processed and plays during block 48, scaled by
     * (47 << 7) / 100 = 60 and >> 7. */
    for (int f = 0; f < 48 * 160; f++) {
        if (out[f * 2] != 0 || out[f * 2 + 1] != 0) {
            printf("frame %d: %d %d\n", f, out[f * 2], out[f * 2 + 1]);
            return fail("delay is silent before its first echo");
        }
    }
    if (out[48 * 160 * 2] != (10000 * 60) >> 7) {
        printf("first echo %d\n", out[48 * 160 * 2]);
        return fail("delay first echo level and time");
    }
    /* Feedback 15% -> (15 << 7) / 100 = 19: the second echo, 47 blocks on. */
    if (out[(48 + 47) * 160 * 2] != ((((10000 * 19) >> 7) * 60) >> 7)) {
        printf("second echo %d\n", out[(48 + 47) * 160 * 2]);
        return fail("delay feedback");
    }

    /* ReverbHI on A: switching frees the delay and starts from silence. */
    if (mp6_msm_aux_select(0, -1) != 0 || !mp6_msm_aux_active(0)) return fail("select reverb");
    run_impulse(10000);
    for (int f = 0; f < 160; f++) {
        if (out[f * 2] != 0) return fail("reverb return is one block late");
    }
    /* Crosstalk .2 moves 10% of the left impulse to the right before the
     * reverb; the dry tap is (0.6 - 0.6 * 0.85) of each. */
    {
        float l = (float)lrintf(10000.0f * 0.9f), r = (float)lrintf(10000.0f * 0.1f);
        int16_t wantL = (int16_t)(int32_t)(l * (0.6f - 0.85f * 0.6f));
        int16_t wantR = (int16_t)(int32_t)(r * (0.6f - 0.85f * 0.6f));
        if (out[160 * 2] != wantL || out[160 * 2 + 1] != wantR) {
            printf("dry tap %d %d, want %d %d\n", out[160 * 2], out[160 * 2 + 1], wantL, wantR);
            return fail("reverb dry tap and crosstalk");
        }
    }
    {
        double early = energy(3200, 16000);  /* 0.1 - 0.5 s */
        double late = energy(48000, 64000);  /* 1.5 - 2 s */
        if (!(early > 0.0)) return fail("reverb has a tail");
        if (!(late < early)) return fail("reverb tail decays");
        printf("reverb tail energy %.0f early, %.0f late\n", early, late);
    }

    /* An invalid preset index is refused like MSM_ERR_INVALID_AUXPARAM. */
    if (mp6_msm_aux_select(9, -1) == 0) return fail("invalid preset");

    /* Savestate restore puts the preset back without the game asking. */
    {
        int32_t want[2] = { 1, MP6_MSM_AUXNO_NULL };
        mp6_msm_aux_restore(want);
        mp6_msm_aux_current(cur);
        if (cur[0] != 1 || !mp6_msm_aux_active(0) || mp6_msm_aux_active(1)) return fail("restore");
    }
    printf("msm aux: PASS\n");
    return 0;
}
