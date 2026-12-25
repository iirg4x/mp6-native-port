/* fi_def_motion (src/gx/frame_interp.c, included as fi_def_motion.inc) gives
 * the answer the per-float largest-|difference| loop it replaced gave. */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define FI_TRANS_SNAP_U 50.0
#include "fi_def_motion.inc"

/* The loop fi_def_find_moving ran before. */
static int reference_motion(const float *n1, const float *n0, uint32_t floats)
{
    float maxMove = 0.0f;
    uint32_t k;
    for (k = 0; k < floats; ++k) {
        float d = fabsf(n1[k] - n0[k]);
        if (d > maxMove) maxMove = d;
    }
    if (maxMove == 0.0f) return 0;
    if (maxMove >= (float)FI_TRANS_SNAP_U) return 2;
    return 1;
}

static uint32_t s_rng = 12345u;
static uint32_t next(void)
{
    s_rng = s_rng * 1664525u + 1013904223u;
    return s_rng >> 8;
}

int main(void)
{
    static float a[1100], b[1100];
    const float specials[] = {0.0f, -0.0f, 1.0f, -1.0f, 49.999996f, 50.0f, 50.000004f, -50.0f,
                              INFINITY, -INFINITY, NAN, 1e-30f, 1e30f, 3.0f};
    long checked = 0, counts[3] = {0, 0, 0};
    int trial;
    for (trial = 0; trial < 200000; ++trial) {
        const uint32_t n = next() % 1100u;
        const int mode = (int)(next() % 6u);
        uint32_t k;
        for (k = 0; k < n; ++k) {
            a[k] = (float)((int)(next() % 20001u) - 10000) * 0.01f;
            b[k] = a[k];
        }
        /* a few differences: none, small, a jump, NaN/inf, at chunk edges */
        if (mode > 0 && n > 0) {
            const int changes = 1 + (int)(next() % 4u);
            int c;
            for (c = 0; c < changes; ++c) {
                uint32_t at = next() % n;
                if (mode == 5) at = (uint32_t)((next() % 5u) * 256u + (next() % 3u)) % n;
                if (mode == 1) b[at] += (float)(next() % 1000u) * 0.001f;
                else if (mode == 2) b[at] += (float)(next() % 100u);
                else if (mode == 3 || mode == 5) b[at] = specials[next() % (sizeof(specials) / sizeof(specials[0]))];
                else a[at] = specials[next() % (sizeof(specials) / sizeof(specials[0]))];
            }
        }
        {
            const int want = reference_motion(a, b, n), got = fi_def_motion(a, b, n);
            if (want != got) {
                printf("MISMATCH trial %d n=%u mode %d: reference %d, fi_def_motion %d\n", trial, n, mode, want, got);
                return 1;
            }
            counts[want]++;
            checked++;
        }
    }
    printf("fi_def_motion: %ld cases agree (still %ld, moving %ld, jumped %ld)\n", checked, counts[0], counts[1],
           counts[2]);
    return 0;
}
