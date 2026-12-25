/* tests/test_particle_hull.py: mp6_particle_hull_compute against brute force.
 * Builds GC-tiled test bitmaps, asks for each one's polygon and checks, on a
 * fine grid of texture positions, that every position whose bilinear sample
 * (GX_LINEAR, GX_CLAMP) touches a non-zero alpha texel lies inside it, that
 * it stays in the unit square, keeps the square's orientation and has at
 * most MP6_PARTICLE_HULL_MAX corners. Prints one line per bitmap. */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mp6_particle_hull.h"

static int fails;

/* Linear mask -> GC tiles. fmt 8 = I4 (8x8, 4 bpp), 5 = IA8 (4x4, A then I),
 * 0 = RGBA8 (4x4, AR then GB), 1 = RGB5A3 (4x4). */
static uint8_t *tile(int fmt, int w, int h, const uint8_t *alpha)
{
    int bw = fmt == 8 ? 8 : 4, bh = fmt == 8 ? 8 : 4, bx, by, x, y;
    size_t blockBytes = fmt == 0 ? 64 : 32;
    uint8_t *out = calloc((size_t)((w + bw - 1) / bw) * ((h + bh - 1) / bh), blockBytes);
    uint8_t *d = out;
    for (by = 0; by < (h + bh - 1) / bh; ++by) {
        for (bx = 0; bx < (w + bw - 1) / bw; ++bx, d += blockBytes) {
            for (y = 0; y < bh; ++y) {
                for (x = 0; x < bw; ++x) {
                    int px = bx * bw + x, py = by * bh + y, i = y * bw + x;
                    uint8_t a = (px < w && py < h) ? alpha[py * w + px] : 0;
                    switch (fmt) {
                    case 8: d[i >> 1] |= (uint8_t)((a >> 4) << ((i & 1) ? 0 : 4)); break;
                    case 5: d[i * 2] = a, d[i * 2 + 1] = 0x80; break;
                    case 0: d[i * 2] = a, d[i * 2 + 1] = 0xFF, d[32 + i * 2] = 0xFF, d[33 + i * 2] = 0xFF; break;
                    default: /* RGB5A3: 3-bit alpha, or opaque at 255 */
                        if (a == 255) d[i * 2] = 0xFF, d[i * 2 + 1] = 0xFF;
                        else d[i * 2] = (uint8_t)(((a >> 5) & 7) << 4), d[i * 2 + 1] = 0xFF;
                        break;
                    }
                }
            }
        }
    }
    return out;
}

/* What the format keeps of an alpha byte: non-zero or not. */
static int kept(int fmt, uint8_t a)
{
    if (fmt == 8) return (a >> 4) != 0;
    if (fmt == 1) return a == 255 || ((a >> 5) & 7) != 0;
    return a != 0;
}

static int inside(const float *st, int n, float s, float t)
{
    int k;
    for (k = 0; k < n; ++k) {
        float ax = st[2 * k], ay = st[2 * k + 1];
        float bx = st[2 * ((k + 1) % n)], by = st[2 * ((k + 1) % n) + 1];
        if ((bx - ax) * (t - ay) - (by - ay) * (s - ax) < -1e-6f) return 0;
    }
    return 1;
}

static void check(const char *name, int fmt, int w, int h, const uint8_t *alpha, int wantPolygon)
{
    uint8_t *data = tile(fmt, w, h, alpha);
    float st[2 * MP6_PARTICLE_HULL_MAX];
    int n = mp6_particle_hull_compute(fmt, w, h, data, NULL, 0, st), k, i, j, missed = 0;
    float area = 0.0f;
    const int grid = 512;
    for (k = 0; k < n; ++k) {
        int q = (k + 1) % n;
        area += st[2 * k] * st[2 * q + 1] - st[2 * q] * st[2 * k + 1];
        if (st[2 * k] < 0.0f || st[2 * k] > 1.0f || st[2 * k + 1] < 0.0f || st[2 * k + 1] > 1.0f) {
            printf("FAIL %s: corner %d (%f, %f) outside the square\n", name, k, st[2 * k], st[2 * k + 1]);
            ++fails;
        }
    }
    area *= 0.5f;
    if ((n != 0) != wantPolygon) {
        printf("FAIL %s: %d corners, wanted %s\n", name, n, wantPolygon ? "a polygon" : "the square");
        ++fails;
    }
    if (n != 0 && (n < 3 || n > MP6_PARTICLE_HULL_MAX || area <= 0.0f)) {
        printf("FAIL %s: %d corners, area %f\n", name, n, area);
        ++fails;
    }
    if (n != 0) {
        for (j = 0; j <= grid; ++j) {
            for (i = 0; i <= grid; ++i) {
                float s = (float)i / grid, t = (float)j / grid;
                float u = s * w - 0.5f, v = t * h - 0.5f;
                int x0 = (int)floorf(u), y0 = (int)floorf(v), dx, dy, on = 0;
                for (dy = 0; dy < 2; ++dy) {
                    for (dx = 0; dx < 2; ++dx) {
                        int x = x0 + dx, y = y0 + dy;
                        x = x < 0 ? 0 : x >= w ? w - 1 : x;
                        y = y < 0 ? 0 : y >= h ? h - 1 : y;
                        on |= kept(fmt, alpha[y * w + x]);
                    }
                }
                if (on && !inside(st, n, s, t)) ++missed;
            }
        }
        if (missed) {
            printf("FAIL %s: %d sampled positions with alpha outside the polygon\n", name, missed);
            ++fails;
        }
    }
    printf("%s: fmt %d %dx%d -> %d corners, %.1f%% of the square\n", name, fmt, w, h, n, 100.0 * area);
    free(data);
}

int main(void)
{
    enum { W = 64, H = 64 };
    static uint8_t a[W * H];
    int x, y, f;
    const int fmts[4] = {8, 5, 0, 1};
    for (f = 0; f < 4; ++f) {
        char name[64];
        /* Five-pointed star, soft edge. */
        for (y = 0; y < H; ++y) {
            for (x = 0; x < W; ++x) {
                float dx = (x + 0.5f) / W - 0.5f, dy = (y + 0.5f) / H - 0.5f;
                float r = sqrtf(dx * dx + dy * dy), ang = atan2f(dy, dx);
                float edge = 0.22f + 0.2f * powf(fabsf(cosf(2.5f * ang)), 3.0f);
                a[y * W + x] = r < edge ? 255 : r < edge + 0.03f ? 40 : 0;
            }
        }
        snprintf(name, sizeof name, "star-%d", fmts[f]);
        check(name, fmts[f], W, H, a, 1);
        /* Disc off centre, touching the right edge. */
        for (y = 0; y < H; ++y) {
            for (x = 0; x < W; ++x) {
                float dx = (x + 0.5f) - 48.0f, dy = (y + 0.5f) - 30.0f;
                a[y * W + x] = dx * dx + dy * dy < 16.0f * 16.0f ? 200 : 0;
            }
        }
        snprintf(name, sizeof name, "disc-%d", fmts[f]);
        check(name, fmts[f], W, H, a, 1);
        /* A single texel in a corner, and one in the middle. */
        memset(a, 0, sizeof a);
        a[0] = 255;
        a[33 * W + 20] = 255;
        snprintf(name, sizeof name, "dots-%d", fmts[f]);
        check(name, fmts[f], W, H, a, 1);
        /* Opaque: no saving, the square stays. */
        memset(a, 255, sizeof a);
        snprintf(name, sizeof name, "opaque-%d", fmts[f]);
        check(name, fmts[f], W, H, a, 0);
        /* Nothing visible: the square stays too (a pool of invisible quads). */
        memset(a, 0, sizeof a);
        snprintf(name, sizeof name, "empty-%d", fmts[f]);
        check(name, fmts[f], W, H, a, 0);
    }
    printf(fails ? "particle hull: %d failures\n" : "particle hull: ok\n", fails);
    return fails != 0;
}
