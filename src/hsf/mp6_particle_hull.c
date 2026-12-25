/* MP6 native port -- tight particle shapes for game/hsfanim.c's particle pools.
 * Design and contract: include/mp6_particle_hull.h.
 *
 * Exactness. A pool square's corners are an affine map of its texture
 * coordinates (hsfanim.c: corner k = M * basePos[k] + pos, basePos[k] =
 * (s - 0.5, 0.5 - t, 0) for baseST[k] = (s, t)), so the point at (s, t) is
 * c0 + s (c1 - c0) + t (c3 - c0). A polygon whose corners are made that way
 * lies in the square's plane and hands every pixel it covers the texture
 * coordinate the square handed it. Bilinear sampling (GX_LINEAR, GX_CLAMP, no
 * mips) at u = s w - 0.5 reads texels floor(u) and floor(u) + 1, so texel i
 * contributes only for s w in [i - 0.5, i + 1.5) -- the region a non-zero
 * texel can reach is its cell grown by half a texel each way (plus a margin
 * for the sampler's sub-texel rounding). Outside the union of those regions
 * every tap is zero, the TEV alpha (texture alpha times particle alpha) is
 * 0 and the alpha test (>= 1) rejects the pixel: those are the pixels the
 * polygon leaves out. */
#include "mp6_build.h"
#include "mp6_particle_hull.h"

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* MP6_PARTICLE_HULL_COMPUTE_ONLY: just the pure polygon code
 * (tests/test_particle_hull.py builds it on its own). */
#ifndef MP6_PARTICLE_HULL_COMPUTE_ONLY
#include "game/hu3d.h"
#include "mp6_gxarray_registry.h"
#endif

/* SAVESTATE CARVE-OUT: the polygon draws are host-owned render data of the
 * RUNNING process (host allocations, rebuilt when a pool is created). Must sit
 * AFTER this TU's own includes and at preprocessor TOP LEVEL. */
#include "mp6_host_section.h"

/* The sampler's sub-texel rounding (8 bits on common GPUs) can move a sample
 * by 1/512 texel; a 1/32 texel margin covers it with room to spare. */
#define HULL_MARGIN (1.0f / 32.0f)
/* A polygon must save at least this share of the square to be used. */
#define HULL_MAX_AREA 0.85f
#define HULL_SLOTS 128

static unsigned g_anisotropy = 1;

void mp6_particle_hull_note_anisotropy(unsigned anisotropy) { g_anisotropy = anisotropy; }

static int hull_enabled(void)
{
    static int s_on = -1;
    if (s_on < 0) {
        const char *env = getenv("MP6_PARTICLE_HULL");
        s_on = !(env != NULL && env[0] == '0');
    }
    return s_on;
}

/* ---- non-zero alpha mask of a GC texture ---------------------------------- */

static int rgb5a3_alpha_nonzero(const uint8_t *p)
{
    /* Big-endian u16: top bit set = opaque RGB555, else 3-bit alpha in 14..12. */
    return (p[0] & 0x80) != 0 || (p[0] & 0x70) != 0;
}

/* Fills mask[y * w + x] (1 = alpha above zero). 0 when the format is not
 * handled (the square stays). Block sizes and layouts: GX texture formats. */
static int alpha_mask(int fmt, int w, int h, const uint8_t *d, const uint8_t *pal, int palNum, uint8_t *mask)
{
    int bw, bh, bx, by, x, y;
    switch (fmt) {
    case 0: bw = 4; bh = 4; break;  /* RGBA8: 64-byte blocks, AR then GB */
    case 1:
    case 2: bw = 4; bh = 4; break;  /* RGB5A3 */
    case 3: bw = 8; bh = 4; break;  /* C8 */
    case 4: bw = 8; bh = 8; break;  /* C4 */
    case 5: bw = 4; bh = 4; break;  /* IA8: A then I */
    case 6: bw = 8; bh = 4; break;  /* IA4: A in the high nibble */
    case 7: bw = 8; bh = 4; break;  /* I8: alpha = intensity */
    case 8: bw = 8; bh = 8; break;  /* I4: alpha = intensity */
    case 10: bw = 8; bh = 8; break; /* CMPR */
    default: return 0;
    }
    if ((fmt == 3 || fmt == 4) && (pal == NULL || palNum <= 0)) return 0;
    for (by = 0; by < (h + bh - 1) / bh; ++by) {
        for (bx = 0; bx < (w + bw - 1) / bw; ++bx) {
            if (fmt == 10) {
                /* 8x8 = 2x2 DXT1 sub-blocks of 8 bytes; transparent texel:
                 * c0 <= c1 and index 3. */
                int sub;
                for (sub = 0; sub < 4; ++sub) {
                    const uint8_t *b = d + sub * 8;
                    const unsigned c0 = (unsigned)b[0] << 8 | b[1];
                    const unsigned c1 = (unsigned)b[2] << 8 | b[3];
                    for (y = 0; y < 4; ++y) {
                        for (x = 0; x < 4; ++x) {
                            const int px = bx * 8 + (sub & 1) * 4 + x;
                            const int py = by * 8 + (sub >> 1) * 4 + y;
                            const unsigned idx = (b[4 + y] >> (6 - 2 * x)) & 3;
                            if (px < w && py < h) mask[py * w + px] = !(c0 <= c1 && idx == 3);
                        }
                    }
                }
                d += 32;
                continue;
            }
            for (y = 0; y < bh; ++y) {
                for (x = 0; x < bw; ++x) {
                    const int px = bx * bw + x;
                    const int py = by * bh + y;
                    const int i = y * bw + x;
                    int on;
                    switch (fmt) {
                    case 0: on = d[i * 2] != 0; break;
                    case 1:
                    case 2: on = rgb5a3_alpha_nonzero(d + i * 2); break;
                    case 3: on = d[i] < palNum && rgb5a3_alpha_nonzero(pal + d[i] * 2); break;
                    case 4: {
                        const unsigned c = (d[i >> 1] >> ((i & 1) ? 0 : 4)) & 0xF;
                        on = (int)c < palNum && rgb5a3_alpha_nonzero(pal + c * 2);
                        break;
                    }
                    case 5: on = d[i * 2] != 0; break;
                    case 6: on = (d[i] & 0xF0) != 0; break;
                    case 7: on = d[i] != 0; break;
                    default: on = ((d[i >> 1] >> ((i & 1) ? 0 : 4)) & 0xF) != 0; break; /* 8: I4 */
                    }
                    if (px < w && py < h) mask[py * w + px] = (uint8_t)on;
                }
            }
            d += fmt == 0 ? 64 : (fmt == 4 || fmt == 8) ? 32 : 32;
        }
    }
    return 1;
}

/* ---- convex polygon ---------------------------------------------------------- */

typedef struct { float x, y; } P2;

static float cross3(P2 o, P2 a, P2 b) { return (a.x - o.x) * (b.y - o.y) - (a.y - o.y) * (b.x - o.x); }

static int cmp_p2(const void *a, const void *b)
{
    const P2 *p = (const P2 *)a, *q = (const P2 *)b;
    if (p->x != q->x) return p->x < q->x ? -1 : 1;
    if (p->y != q->y) return p->y < q->y ? -1 : 1;
    return 0;
}

/* Andrew's monotone chain; hull in counter-clockwise order of (x, y) =
 * positive area. Returns the corner count. */
static int convex_hull(P2 *pts, int n, P2 *out)
{
    int i, k = 0, lower;
    qsort(pts, (size_t)n, sizeof(P2), cmp_p2);
    for (i = 0; i < n; ++i) {
        while (k >= 2 && cross3(out[k - 2], out[k - 1], pts[i]) <= 0.0f) --k;
        out[k++] = pts[i];
    }
    lower = k + 1;
    for (i = n - 2; i >= 0; --i) {
        while (k >= lower && cross3(out[k - 2], out[k - 1], pts[i]) <= 0.0f) --k;
        out[k++] = pts[i];
    }
    return k > 1 ? k - 1 : k;
}

static float poly_area(const P2 *p, int n)
{
    float a = 0.0f;
    int i;
    for (i = 0; i < n; ++i) {
        const P2 q = p[(i + 1) % n];
        a += p[i].x * q.y - q.x * p[i].y;
    }
    return 0.5f * a;
}

/* One step of shrinking a convex polygon's corner count while still
 * containing it: drop edge (i, i+1) by extending its two neighbours to their
 * crossing. Picks the edge that adds the least area and keeps the crossing in
 * the unit square. 0 when no edge can go. */
static int drop_one_edge(P2 *p, int n)
{
    int best = -1, i;
    float bestArea = 1e30f;
    P2 bestPt = {0.0f, 0.0f};
    for (i = 0; i < n; ++i) {
        const P2 a = p[(i + n - 1) % n], b = p[i], c = p[(i + 1) % n], d = p[(i + 2) % n];
        const float ux = b.x - a.x, uy = b.y - a.y; /* edge a->b */
        const float vx = d.x - c.x, vy = d.y - c.y; /* edge c->d */
        const float den = ux * vy - uy * vx;
        float t, s, added;
        P2 x;
        if (den <= 1e-9f) continue; /* parallel or turning the wrong way */
        /* a + t u = c + s v: the crossing must lie past b and before c. */
        t = ((c.x - a.x) * vy - (c.y - a.y) * vx) / den;
        s = ((c.x - a.x) * uy - (c.y - a.y) * ux) / den;
        if (t < 1.0f || s > 0.0f) continue;
        x.x = a.x + t * ux;
        x.y = a.y + t * uy;
        if (x.x < 0.0f || x.x > 1.0f || x.y < 0.0f || x.y > 1.0f) continue;
        added = 0.5f * ((c.x - b.x) * (x.y - b.y) - (c.y - b.y) * (x.x - b.x));
        if (added < 0.0f) added = -added;
        if (added < bestArea) {
            bestArea = added;
            best = i;
            bestPt = x;
        }
    }
    if (best < 0) return 0;
    /* b = p[best] becomes the crossing, c = p[best + 1] goes. */
    p[best] = bestPt;
    {
        const int c = (best + 1) % n;
        memmove(p + c, p + c + 1, (size_t)(n - c - 1) * sizeof(P2));
    }
    return 1;
}

int mp6_particle_hull_compute(int fmt, int width, int height, const void *data, const void *pal, int palNum,
                              float *st)
{
    uint8_t *mask;
    P2 *pts, *hull;
    int n = 0, h = 0, x, y, k;
    if (data == NULL || width <= 0 || height <= 0 || width > 1024 || height > 1024) return 0;
    mask = (uint8_t *)calloc((size_t)width * (size_t)height, 1);
    pts = (P2 *)malloc(sizeof(P2) * (size_t)height * 4 + sizeof(P2));
    hull = (P2 *)malloc(sizeof(P2) * ((size_t)height * 4 + 2));
    if (mask == NULL || pts == NULL || hull == NULL ||
        !alpha_mask(fmt, width, height, (const uint8_t *)data, (const uint8_t *)pal, palNum, mask)) {
        free(mask), free(pts), free(hull);
        return 0;
    }
    /* Only each row's outermost non-zero texels can be hull corners: their
     * reach boxes, clipped to the square. */
    for (y = 0; y < height; ++y) {
        int lo = -1, hi = -1;
        for (x = 0; x < width; ++x) {
            if (mask[y * width + x]) {
                if (lo < 0) lo = x;
                hi = x;
            }
        }
        if (lo >= 0) {
            const float grow = 0.5f + HULL_MARGIN;
            float x0 = ((float)lo - grow) / (float)width, x1 = ((float)hi + 1.0f + grow) / (float)width;
            float y0 = ((float)y - grow) / (float)height, y1 = ((float)y + 1.0f + grow) / (float)height;
            if (x0 < 0.0f) x0 = 0.0f;
            if (y0 < 0.0f) y0 = 0.0f;
            if (x1 > 1.0f) x1 = 1.0f;
            if (y1 > 1.0f) y1 = 1.0f;
            pts[n].x = x0, pts[n++].y = y0;
            pts[n].x = x1, pts[n++].y = y0;
            pts[n].x = x1, pts[n++].y = y1;
            pts[n].x = x0, pts[n++].y = y1;
        }
    }
    free(mask);
    if (n >= 3) h = convex_hull(pts, n, hull);
    free(pts);
    while (h > MP6_PARTICLE_HULL_MAX && drop_one_edge(hull, h)) --h;
    if (h < 3 || h > MP6_PARTICLE_HULL_MAX || poly_area(hull, h) > HULL_MAX_AREA) {
        free(hull);
        return 0;
    }
    for (k = 0; k < h; ++k) {
        st[2 * k] = hull[k].x;
        st[2 * k + 1] = hull[k].y;
    }
    free(hull);
    return h;
}

#ifndef MP6_PARTICLE_HULL_COMPUTE_ONLY
/* ---- per-pool polygon draws ----------------------------------------------- */

/* One pool's polygon draw: positions (maxCnt * n), the display list of
 * GX_TRIANGLES fans, and the n texture coordinates. Host memory, grown only,
 * never handed back while the slot lives (a slot is reused round-robin). */
typedef struct HullPool {
    const HU3D_PARTICLE *particle; /* identity: the pool ... */
    const void *dlOwner;           /* ... with this square display list ... */
    const void *bmpData;           /* ... drawing this bitmap ... */
    const ANIMDATA *anim;
    s16 maxCnt;
    s16 n;
    float st[2 * MP6_PARTICLE_HULL_MAX];
    HuVecF *vtx;
    uint32_t vtxCap;
    uint8_t *dlBase; /* allocation; dl = 32-byte aligned inside it */
    uint8_t *dl;
    uint32_t dlCap, dlSize;
} HullPool;

static HullPool g_pools[HULL_SLOTS];
static int g_nextSlot;


static HullPool *find_pool(const HU3D_PARTICLE *particle)
{
    int i;
    for (i = 0; i < HULL_SLOTS; ++i) {
        if (g_pools[i].particle == particle) return &g_pools[i];
    }
    return NULL;
}

/* Colour textures Aurora gives a generated mip chain to while anisotropic
 * filtering is on (lib/gfx/tex_upscale.cpp auto_mip_levels): not palette or
 * intensity formats, 16 px and up. */
static int may_get_mips(int fmt, int w, int h)
{
    if (g_anisotropy <= 1) return 0;
    if (fmt == 3 || fmt == 4 || (fmt >= 5 && fmt <= 8)) return 0;
    return w >= 16 && h >= 16;
}

void mp6_particle_hull_create(HU3D_PARTICLE *particle)
{
    HullPool *pool = find_pool(particle);
    const ANIMBMP *bmp;
    float st[2 * MP6_PARTICLE_HULL_MAX];
    int n, p, k, fmt;
    uint32_t verts, dlNeed;
    if (pool == NULL) {
        pool = &g_pools[g_nextSlot];
        g_nextSlot = (g_nextSlot + 1) % HULL_SLOTS;
    }
    pool->particle = NULL; /* until it is complete */
    pool->n = 0;
#ifdef MP6_HEADLESS_BUILD
    return;
#endif
    if (!hull_enabled() || particle->anim == NULL || particle->anim->bmp == NULL || particle->maxCnt <= 0) return;
    bmp = &particle->anim->bmp[0];
    fmt = bmp->dataFmt & 0xF;
    n = mp6_particle_hull_compute(fmt, bmp->sizeX, bmp->sizeY, bmp->data, bmp->palData, bmp->palNum, st);
    if (n < 3) return;
    verts = (uint32_t)particle->maxCnt * (uint32_t)n;
    /* GX_INDEX16 positions and a u16 vertex count per GXBegin. */
    if (verts > 0xFFFFu || (uint32_t)particle->maxCnt * (uint32_t)(n - 2) * 3u > 0xFFFFu) return;
    if (pool->vtxCap < verts) {
        HuVecF *v = (HuVecF *)malloc(sizeof(HuVecF) * verts);
        if (v == NULL) return;
        if (pool->vtx != NULL) {
            mp6_gxarray_before_direct_free(pool->vtx);
            free(pool->vtx);
        }
        pool->vtx = v;
        pool->vtxCap = verts;
    }
    memset(pool->vtx, 0, sizeof(HuVecF) * verts);
    /* Per vertex: three u16 indices; GXBegin's 3 bytes; padding to 32. */
    dlNeed = (uint32_t)particle->maxCnt * (uint32_t)(n - 2) * 3u * 6u + 64u;
    dlNeed = (dlNeed + 31u) & ~31u;
    if (pool->dlCap < dlNeed) {
        uint8_t *base = (uint8_t *)malloc(dlNeed + 32u);
        if (base == NULL) return;
        free(pool->dlBase);
        pool->dlBase = base;
        pool->dl = (uint8_t *)(((uintptr_t)base + 31u) & ~(uintptr_t)31u);
        pool->dlCap = dlNeed;
    }
    GXBeginDisplayList(pool->dl, pool->dlCap);
    GXBegin(GX_TRIANGLES, GX_VTXFMT0, (u16)((uint32_t)particle->maxCnt * (uint32_t)(n - 2) * 3u));
    for (p = 0; p < particle->maxCnt; ++p) {
        for (k = 1; k + 1 < n; ++k) {
            const int fan[3] = {0, k, k + 1};
            int v;
            for (v = 0; v < 3; ++v) {
                GXPosition1x16((u16)(p * n + fan[v]));
                GXColor1x16((u16)p);
                GXTexCoord1x16((u16)fan[v]);
            }
        }
    }
    GXEnd();
    pool->dlSize = GXEndDisplayList();
    if (pool->dlSize == 0) return;
    memcpy(pool->st, st, sizeof(float) * 2u * (unsigned)n);
    pool->n = (s16)n;
    pool->maxCnt = particle->maxCnt;
    pool->anim = particle->anim;
    pool->bmpData = bmp->data;
    pool->dlOwner = particle->dlBuf;
    pool->particle = particle;
}

const void *mp6_particle_hull_begin(HU3D_PARTICLE *particle, uint32_t *dlSize)
{
    HullPool *pool;
    const ANIMBMP *bmp;
    const HuVecF *sq;
    HuVecF *out;
    int p, k, n;
    if (!hull_enabled() || (particle->attr & (1 << 3))) return NULL;
    pool = find_pool(particle);
    if (pool == NULL || pool->n < 3 || pool->dlOwner != particle->dlBuf || pool->maxCnt != particle->maxCnt ||
        pool->anim != particle->anim || particle->anim == NULL)
        return NULL;
    bmp = &particle->anim->bmp[0];
    if (pool->bmpData != bmp->data || may_get_mips(bmp->dataFmt & 0xF, bmp->sizeX, bmp->sizeY)) return NULL;
    /* Each polygon corner from its square: c0 + s (c1 - c0) + t (c3 - c0).
     * A hidden particle's square is all zeros, and so is its polygon. */
    n = pool->n;
    sq = particle->vtxBuf;
    out = pool->vtx;
    for (p = 0; p < pool->maxCnt; ++p, sq += 4) {
        const float ux = sq[1].x - sq[0].x, uy = sq[1].y - sq[0].y, uz = sq[1].z - sq[0].z;
        const float vx = sq[3].x - sq[0].x, vy = sq[3].y - sq[0].y, vz = sq[3].z - sq[0].z;
        for (k = 0; k < n; ++k, ++out) {
            const float s = pool->st[2 * k], t = pool->st[2 * k + 1];
            out->x = sq[0].x + s * ux + t * vx;
            out->y = sq[0].y + s * uy + t * vy;
            out->z = sq[0].z + s * uz + t * vz;
        }
    }
    mp6_gxarray_bind_span(GX_VA_POS, pool->vtx, (uint32_t)(sizeof(HuVecF) * (size_t)pool->maxCnt * (size_t)n),
                          (uint8_t)sizeof(HuVecF));
    *dlSize = pool->dlSize;
    return pool->dl;
}

void mp6_particle_hull_bind_st(HU3D_PARTICLE *particle)
{
    HullPool *pool = find_pool(particle);
    if (pool != NULL)
        mp6_gxarray_bind_span(GX_VA_TEX0, pool->st, (uint32_t)(sizeof(float) * 2u * (unsigned)pool->n),
                              (uint8_t)(sizeof(float) * 2u));
}
#endif /* !MP6_PARTICLE_HULL_COMPUTE_ONLY */
