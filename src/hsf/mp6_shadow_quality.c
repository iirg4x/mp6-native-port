/* Shadow Quality scale and the offscreen shadow pass (contract in
 * include/mp6_shadow_quality.h). In src/hsf for game/memory.h; both builds,
 * split by MP6_HEADLESS_BUILD. Not carved out of savestates: the size latch
 * belongs with the shadow allocations in HEAP_MODEL. */
#include "mp6_build.h"
#include "game/memory.h" /* HEAPID, HuMemHeapPtrGet, HuMemMaxMemorySizeGet */
#include "game/hu3d.h"
#include "mp6_boot.h" /* mp6_heap_block_data_size: restored allocation fingerprint */
#include "mp6_shadow_quality.h"
#include "mp6_enhancements.h" /* mp6_enh_shadow_quality -- the switch's one front door */
#include "mp6_raytracing.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>


/* Called between frames. Keep the authored size/frustum and replace only
 * the backing texels. Allocate before retiring the old map so a low-memory
 * failure cannot discard a working shadow or strand a renderer reference. */
void mp6_shadow_apply_quality(void)
{
#ifndef MP6_HEADLESS_BUILD
    int i;
    for (i = 0; i < HU3D_CAM_MAX; ++i) {
        HU3D_SHADOW *shadow = &Hu3DShadowBuf[i];
        int side, bytes;
        void *replacement;
        if (!(Hu3DShadowCamBit & (1 << i)) || !shadow->buf || !shadow->size) continue;
        side = mp6_shadow_effective_size(shadow->size);
        bytes = side * side;
        if (mp6_shadow_latched_size(shadow->buf, shadow->size) == side) continue;
        if (HuMemMaxMemorySizeGet(HuMemHeapPtrGet(HEAP_MODEL)) <= bytes) continue;
        replacement = HuMemDirectMalloc(HEAP_MODEL, bytes);
        if (!replacement) continue;
        mp6_shadow_release_buffer(shadow->buf);
        HuMemDirectFree(shadow->buf);
        shadow->buf = replacement;
        mp6_shadow_latch_size(shadow->buf, side);
    }
#endif
}

int mp6_shadow_effective_size(int size)
{
    int requested = mp6_shadow_quality_scale(size);
    int eff = requested;

    if (requested <= 1) {
        return size; /* native/off: exact pass-through, the byte-identical
                      * contract lives here. */
    }
#ifdef MP6_HEADLESS_BUILD
    /* No renderer, no offscreen shadow pass: the in-EFB pass's own detail
     * ceiling is 2x (dst == the 2x-supersampled src, pixel for pixel).
     * Structurally unreachable today -- mp6_shadow_quality_scale() is
     * fixed 1 headless -- kept as the documented fallback shape should
     * that ever change. */
    if (eff > 2) {
        eff = 2;
    }
#else
    /* Hu3DShadowExec renders into an offscreen target when the destination
     * exceeds the original EFB source. The view, scissor and copy source
     * then use target pixels directly. */
#endif
    return size * eff;
}

/* An effective size belongs to an allocation, not to the current setting, so
 * exec and replay never copy more texels than the buffer holds. A small LRU
 * table keyed by buffer pointer (only a few shadows are live); the create site
 * always runs first and re-latches reused pointers. Capacity is also stored so
 * a mismatched entry is rebuilt from the allocation. */
#define MP6_SHADOW_LATCH_SLOTS 16
static const void *s_latchBuf[MP6_SHADOW_LATCH_SLOTS];
static int s_latchSize[MP6_SHADOW_LATCH_SLOTS];
static uint32_t s_latchCapacity[MP6_SHADOW_LATCH_SLOTS];
static unsigned int s_latchClock[MP6_SHADOW_LATCH_SLOTS];
enum { MAP_EMPTY, MAP_COPIED, MAP_BOUND };
static unsigned char s_latchState[MP6_SHADOW_LATCH_SLOTS];
static GXTexObj s_latchTexture[MP6_SHADOW_LATCH_SLOTS];
static unsigned int s_latchTick;

/* Recover the create-time effective side from the direct-malloc block that
 * savestates already capture. HuMemDirectMalloc rounds a requested square up
 * to allocator alignment; testing the supported power-of-two scales from
 * largest to smallest therefore identifies the exact allocation without
 * adding host-only data to the savestate format. */
static int mp6_shadow_size_from_buffer(const void *buf, int nativeSize)
{
    uint32_t capacity = mp6_heap_block_data_size(buf);
    int scale;

    if (nativeSize <= 0 || capacity == 0) {
        return nativeSize;
    }
    for (scale = 16; scale >= 1; scale /= 2) {
        uint64_t side = (uint64_t)(unsigned int)nativeSize * (uint64_t)(unsigned int)scale;
        if (side * side <= (uint64_t)capacity) {
            return (int)side;
        }
    }
    return nativeSize;
}

void mp6_shadow_latch_size(const void *buf, int effSize)
{
    int i, victim;
    uint32_t capacity;
    if (buf == NULL) {
        return;
    }
    capacity = mp6_heap_block_data_size(buf);
    ++s_latchTick;
    for (i = 0; i < MP6_SHADOW_LATCH_SLOTS; ++i) {
        if (s_latchBuf[i] == buf) { /* re-latch a reused buffer */
            s_latchSize[i] = effSize;
            s_latchCapacity[i] = capacity;
            s_latchClock[i] = s_latchTick;
            s_latchState[i] = MAP_EMPTY;
            return;
        }
    }
    victim = 0;
    for (i = 0; i < MP6_SHADOW_LATCH_SLOTS; ++i) {
        if (s_latchBuf[i] == NULL) { /* prefer an empty slot */
            victim = i;
            break;
        }
        if (s_latchClock[i] < s_latchClock[victim]) { /* else evict LRU */
            victim = i;
        }
    }
    s_latchBuf[victim] = buf;
    s_latchSize[victim] = effSize;
    s_latchCapacity[victim] = capacity;
    s_latchClock[victim] = s_latchTick;
    s_latchState[victim] = MAP_EMPTY;
}

int mp6_shadow_latched_size(const void *buf, int nativeSize)
{
    int i;
    uint32_t capacity;
    if (buf == NULL) {
        return nativeSize;
    }
    capacity = mp6_heap_block_data_size(buf);
    for (i = 0; i < MP6_SHADOW_LATCH_SLOTS; ++i) {
        if (s_latchBuf[i] == buf) {
            if (capacity != 0 && capacity == s_latchCapacity[i]) {
                s_latchClock[i] = ++s_latchTick;
                return s_latchSize[i];
            }
            /* Same address, different allocation. Do not let a stale/evicted
             * latch size this copy. */
            s_latchBuf[i] = NULL;
            s_latchSize[i] = 0;
            s_latchCapacity[i] = 0;
            s_latchClock[i] = 0;
            break;
        }
    }
    /* A miss can occur after LRU eviction or pointer reuse. Reconstruct from
     * the allocation, then cache it; consulting live config here can claim
     * more texels than the buffer owns. */
    {
        int restoredSize = mp6_shadow_size_from_buffer(buf, nativeSize);
        mp6_shadow_latch_size(buf, restoredSize);
        return restoredSize;
    }
}

static int mp6_shadow_latch_slot(const void *buf)
{
    int i;
    for (i = 0; i < MP6_SHADOW_LATCH_SLOTS; ++i) {
        if (buf != NULL && s_latchBuf[i] == buf) return i;
    }
    return -1;
}

int mp6_shadow_exec_size(const void *buf, int nativeSize)
{
    int size = mp6_shadow_latched_size(buf, nativeSize);
    int slot = mp6_shadow_latch_slot(buf);
    if (slot >= 0) s_latchState[slot] = MAP_COPIED;
    return size;
}

/* Receivers can draw a frame or two before the first shadow pass of a new
 * map (m652 re-creates its shadow mid-game). The buffer then holds no copy,
 * so the renderer converted its raw bytes as a CPU texture: 3840x3840 at 16x,
 * 50-80 ms on the game thread. A cleared map (the pass clears to black, no
 * shadow) is what that frame should show, so it binds this one instead. */
static unsigned char s_noShadowMap[8 * 8] __attribute__((aligned(32)));

#if defined(_WIN32) && !defined(MP6_HEADLESS_BUILD)
#define omit_native_shadow_qa() 0
#endif

/* The stock shadow map is rendered even while ray-traced lighting replaces
 * projected shadows: a receiver a camera draws after its lighting has run (in
 * m603 a character sorted after the photo-frame overlay, which ends the camera
 * early for camera effects) cannot be ray traced in that frame and takes the
 * game's own shadow instead (mp6_rt_replace_projected_shadow returns 0). */
int mp6_rt_stock_map(void)
{
#if defined(_WIN32) && !defined(MP6_HEADLESS_BUILD)
    static int on = -1;
    if (on < 0) {
        const char *v = getenv("MP6_RT_STOCK_MAP"); /* 0: no stock map under RT (A/B) */
        on = !(v && v[0] == '0');
    }
    return on;
#else
    return 1;
#endif
}

int mp6_shadow_native_active(void)
{
#if defined(_WIN32) && !defined(MP6_HEADLESS_BUILD)
    return !omit_native_shadow_qa() && (mp6_rt_stock_map() || !mp6_rt_lighting_active());
#else
    return 1;
#endif
}

int mp6_shadow_receives_raster(const HSF_CONSTDATA *surface)
{
    return surface && (surface->attr & HU3D_CONST_SHADOW_MAP) && Hu3DShadowF && shadowNum &&
#if defined(_WIN32) && !defined(MP6_HEADLESS_BUILD)
           !mp6_rt_lighting_active() &&
#endif
           mp6_shadow_native_active();
}

int mp6_shadow_draw_raster(const HSF_CONSTDATA *surface)
{
    if (!surface || !(surface->attr & HU3D_CONST_SHADOW_MAP) || !Hu3DShadowF || !shadowNum)
        return 0;
#if defined(_WIN32) && !defined(MP6_HEADLESS_BUILD)
    return !omit_native_shadow_qa() && !mp6_rt_replace_projected_shadow();
#else
    return 1;
#endif
}

/* The shadow pass owns the map until the next copy. Hundreds of receivers
 * can bind it without rechecking the same megabytes of backing pages. Keep
 * the descriptor with its allocation, and give GXLoadTexObj a private copy
 * because it patches the texture slot into the register words. */
void mp6_shadow_sample_texture(GXTexObj *texture, const void *buf, int nativeSize)
{
    const void *map = s_noShadowMap;
    int side = 8, slot = -1;
    if (mp6_shadow_native_active()) {
        int size = mp6_shadow_latched_size(buf, nativeSize);
        slot = mp6_shadow_latch_slot(buf);
        if (slot >= 0 && s_latchState[slot] == MAP_BOUND) {
            *texture = s_latchTexture[slot];
            return;
        }
        if (size == nativeSize || slot < 0 || s_latchState[slot] == MAP_COPIED) {
            side = size;
            map = buf;
        }
    }
    GXInitTexObj(texture, (void *)map, (u16)side, (u16)side, GX_TF_I8, GX_CLAMP, GX_CLAMP, GX_FALSE);
    GXInitTexObjLOD(texture, GX_LINEAR, GX_LINEAR, 0.0f, 0.0f, 0.0f, GX_FALSE, GX_FALSE, GX_ANISO_1);
    if (slot >= 0 && s_latchState[slot] == MAP_COPIED) {
        s_latchTexture[slot] = *texture;
        s_latchState[slot] = MAP_BOUND;
    }
}

static void mp6_shadow_forget_latch(const void *buf)
{
    int i;
    if (buf == NULL) {
        return;
    }
    for (i = 0; i < MP6_SHADOW_LATCH_SLOTS; ++i) {
        if (s_latchBuf[i] == buf) {
            s_latchBuf[i] = NULL;
            s_latchSize[i] = 0;
            s_latchCapacity[i] = 0;
            s_latchClock[i] = 0;
            s_latchState[i] = MAP_EMPTY;
        }
    }
}

#ifdef MP6_HEADLESS_BUILD
/* No renderer: the offscreen bracket is unreachable (scale is fixed 1),
 * these exist so the shared hsfman.c patch links -- see the header. */
void mp6_shadow_offscreen_begin(int sidePx, int mapScale) { (void)sidePx; (void)mapScale; }
void mp6_shadow_clear_efb(void) {}
int mp6_shadow_soft_edges(void) { return 0; }
void mp6_shadow_offscreen_end(void) {}
void mp6_shadow_release_buffer(const void *buf) { mp6_shadow_forget_latch(buf); }
void mp6_shadow_offscreen_scissor(int x, int y, int w, int h)
{
    (void)x; (void)y; (void)w; (void)h;
}
#else
/* Aurora GX extensions, declared here because this TU compiles against the
 * decomp's dolphin headers. GXSetScissorRender avoids the 11-bit scissor
 * register overflow. */
extern void GXCreateFrameBuffer(unsigned int width, unsigned int height);
extern void GXRestoreFrameBuffer(void);
extern void GXSetTexCopyMipGen(unsigned int enable);
extern void GXSetTexCopyFilter(unsigned int mipGen, unsigned int softenTexels);
extern int mp6_launcher_cfg_shadow_soft(void);
extern void GXSetScissorRender(unsigned int left, unsigned int top,
                               unsigned int wd, unsigned int ht);
extern void GXDestroyCopyTex(void *dest);
extern void GXDestroyFrameBufferCache(void);
extern void GX2CopyTexClear(void);

void mp6_shadow_clear_efb(void)
{
    GX2CopyTexClear();
}

void mp6_shadow_release_buffer(const void *buf)
{
    if (buf == NULL) {
        return;
    }
    mp6_shadow_forget_latch(buf);
    /* FIFO-ordered renderer retirement: discard every copy geometry for this
     * CPU destination and the quality-sized offscreen color/depth target. */
    GXDestroyCopyTex((void *)buf);
    GXDestroyFrameBufferCache();
}

void mp6_shadow_offscreen_scissor(int x, int y, int w, int h)
{
    GXSetScissorRender((unsigned int)x, (unsigned int)y,
                       (unsigned int)w, (unsigned int)h);
}

int mp6_shadow_soft_edges(void)
{
    const char *env = getenv("MP6_SHADOW_SOFT");
    int cfg;
    if (env != NULL && env[0] != '\0') return atoi(env) != 0;
    cfg = mp6_launcher_cfg_shadow_soft();
    return cfg < 0 ? 1 : cfg; /* automation: the shipped default (soft) */
}

void mp6_shadow_offscreen_begin(int sidePx, int mapScale)
{
    /* Soft edges: blur the resolved map by about one ORIGINAL shadow texel
     * (the scale in map texels), so the edge keeps the retail map's softness
     * without its stair steps. MP6_SHADOW_SOFT_RADIUS (map texels) tunes it. */
    unsigned int soften = 0;
    if (mp6_shadow_soft_edges()) {
        const char *radius = getenv("MP6_SHADOW_SOFT_RADIUS");
        soften = (unsigned int)(radius != NULL && radius[0] != '\0' ? atoi(radius) : mapScale);
    }
    GXCreateFrameBuffer((unsigned int)sidePx, (unsigned int)sidePx);
    GXSetTexCopyFilter(1, soften); /* the resolve inside this bracket carries
                                    * a full mip chain (trilinear-minified
                                    * receiver sampling), softened first when
                                    * soft edges are on; cleared again in
                                    * end() below */
}

void mp6_shadow_offscreen_end(void)
{
    GXSetTexCopyMipGen(0);
    GXRestoreFrameBuffer();
}
#endif

#ifndef MP6_HEADLESS_BUILD
/* The scale the settings ask for, before quality_scale's heap-fit
 * step-down: no heap walk, cheap enough for every call. */
static int mp6_shadow_requested_scale(void)
{
    /* MP6_SHADOW_QUALITY wins (an off-ladder value means 1); otherwise the
     * enhancements seam (MP6_ENH_SHADOW_QUALITY, preset, config, retail), which
     * is 1 in automation. */
    const char *envSq = getenv("MP6_SHADOW_QUALITY");
    int requested;
    if (envSq != NULL && envSq[0] != '\0') {
        int v = atoi(envSq);
        requested = (v == 1 || v == 2 || v == 4 || v == 8 || v == 16) ? v : 1;
    } else {
        requested = mp6_enh_shadow_quality();
    }
    /* No detail ceiling: 8x and 16x dumps show full-scene maps. The earlier
     * corner-sliver/empty maps came from the 11-bit scissor packing, now avoided
     * by mp6_shadow_offscreen_scissor. Only the heap-fit step-down remains.
     *
     * Soft edges blur the map by one ORIGINAL texel (mp6_shadow_offscreen_begin):
     * whatever is finer than a quarter of that is blurred away, so a map past
     * 4x looks the same at 4x. Drawn at 16x it cost 256 times the original
     * texels for nothing: m653's 6144-pixel shadow pass held a phone's GPU at
     * 100% and the game at 30 steps a second (4x and 16x screenshots match).
     * MP6_SHADOW_SOFT_CAP=0 draws the full scale. */
    if (requested > 4 && mp6_shadow_soft_edges()) {
        const char *cap = getenv("MP6_SHADOW_SOFT_CAP");
        if (!(cap != NULL && cap[0] == '0')) requested = 4;
    }
    return requested;
}
#endif

int mp6_shadow_quality_scale(int baseSize)
{
#ifdef MP6_HEADLESS_BUILD
    /* Fixed native -- and deliberately NOT a read of the enhancements seam,
     * even though that seam links here (it is in build.py's
     * PLATFORM_SOURCES_COMMON). There is no shadow renderer in this build at
     * all: mp6_shadow_offscreen_begin/end/scissor above are empty in the
     * headless half of this very file, so a scale above 1 would size a map
     * nothing ever draws into. The switch has no consumer here to wire to.
     * Every automated headless gate (docs/TESTING.md) is therefore unaffected
     * by this feature by construction, exactly as before. */
    (void)baseSize;
    return 1;
#else
    int requested = mp6_shadow_requested_scale();
    int scale;

    if (requested <= 1 || baseSize <= 0) {
        return 1; /* native/off: zero heap queries, zero [SHADOW] log noise */
    }
    /* requested is 2, 4, 8 or 16 here. Step down until the map fits HEAP_MODEL's
         * largest free block (the check game/audio.c makes before a variable-size
         * HEAP_MODEL allocation). 1x is never queried, so it stays the native path. */
    for (scale = requested; scale > 1; scale /= 2) {
        s32 side = (s32)baseSize * (s32)scale;
        s32 need = side * side;
        if (HuMemMaxMemorySizeGet(HuMemHeapPtrGet(HEAP_MODEL)) > need) {
            return scale;
        }
    }
    return 1;
#endif
}

/* Snow Brawl (m626) sets the shadow size every tick. The decomp frees and
 * reallocates a same-size map each time; here that also cost a heap walk
 * (the fit check) and the renderer's offscreen targets, rebuilt every frame.
 * A buffer already latched at the side this size asks for is kept as is:
 * the shadow pass rewrites its texels before anything samples them.
 * MP6_SHADOW_KEEP=0 reallocates as before. */
int mp6_shadow_keep_buffer(const void *buf, int size)
{
#ifdef MP6_HEADLESS_BUILD
    (void)buf; (void)size;
    return 0; /* headless keeps the decomp's allocation sequence */
#else
    static int enabled = -1;
    int slot, requested;
    if (enabled < 0) {
        const char *env = getenv("MP6_SHADOW_KEEP");
        enabled = !(env != NULL && env[0] == '0');
    }
    if (!enabled || buf == NULL || size <= 0) return 0;
    slot = mp6_shadow_latch_slot(buf);
    if (slot < 0 || s_latchCapacity[slot] == 0 || s_latchCapacity[slot] != mp6_heap_block_data_size(buf)) return 0;
    requested = mp6_shadow_requested_scale();
    return s_latchSize[slot] == (requested <= 1 ? size : size * requested);
#endif
}
