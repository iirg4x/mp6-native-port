#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include "game/hu3d.h"
#include "mp6_raytracing.h"
#include "mp6_shadow_quality.h"
#include "mp6_enhancements.h"

HU3D_SHADOW Hu3DShadowBuf[HU3D_CAM_MAX];
HU3D_SHADOW *Hu3DShadow;
BOOL Hu3DShadowF;
s16 shadowNum;
s16 Hu3DShadowCamBit;
static s32 available = 1 << 24;
static int failAllocation, released, freed;
static void *retired;

void *HuMemHeapPtrGet(HEAPID heap) { assert(heap == HEAP_MODEL); return &available; }
s32 HuMemMaxMemorySizeGet(void *heap) { assert(heap == &available); return available; }
void *HuMemDirectMalloc(HEAPID heap, s32 size)
{
    assert(heap == HEAP_MODEL && size > 0);
    if (failAllocation) return NULL;
    uint32_t *allocation = malloc(sizeof(uint32_t) + size);
    assert(allocation);
    *allocation = size;
    return allocation + 1;
}
uint32_t mp6_heap_block_data_size(const void *ptr) { return ((const uint32_t *)ptr)[-1]; }
void HuMemDirectFree(void *ptr)
{
    assert(ptr == retired); /* renderer must retire its reference first */
    ++freed;
    free((uint32_t *)ptr - 1);
}
void GXDestroyCopyTex(void *ptr) { retired = ptr; ++released; }
void GXDestroyFrameBufferCache(void) {}
void GX2CopyTexClear(void) {}
void GXCreateFrameBuffer(unsigned int w, unsigned int h) { (void)w; (void)h; }
void GXRestoreFrameBuffer(void) {}
void GXSetTexCopyMipGen(unsigned int enable) { (void)enable; }
void GXSetTexCopyFilter(unsigned int mipGen, unsigned int soften) { (void)mipGen; (void)soften; }
/* Sharp edges unless a check turns them on: soft edges cap the map at 4x. */
static int softEdges = 0;
int mp6_launcher_cfg_shadow_soft(void) { return softEdges; }
static int raytracedLighting, replacementChecks;
int mp6_rt_lighting_active(void) { return raytracedLighting; }
#ifdef _WIN32
int mp6_rt_replace_projected_shadow(void)
{
    ++replacementChecks;
    return raytracedLighting;
}
#endif
void GXSetScissorRender(unsigned int x, unsigned int y, unsigned int w, unsigned int h)
{ (void)x; (void)y; (void)w; (void)h; }

static int textureInitializations, textureLods;
static const void *lastMap;
static unsigned lastSide;
void GXInitTexObj(GXTexObj *obj, void *map, u16 width, u16 height, GXTexFmt format,
                  GXTexWrapMode wrapS, GXTexWrapMode wrapT, u8 mips)
{
    assert(width == height && format == GX_TF_I8 && wrapS == GX_CLAMP && wrapT == GX_CLAMP && !mips);
    lastMap = map;
    lastSide = width;
    *obj = (GXTexObj){0};
    obj->dummy[0] = ++textureInitializations;
}
void GXInitTexObjLOD(GXTexObj *obj, GXTexFilter min, GXTexFilter mag, f32 low, f32 high, f32 bias,
                     GXBool clamp, GXBool edge, GXAnisotropy aniso)
{
    assert(min == GX_LINEAR && mag == GX_LINEAR && !low && !high && !bias && !clamp && !edge && aniso == GX_ANISO_1);
    obj->dummy[1] = ++textureLods;
}

static void test_shadow_binds(void)
{
    GXTexObj texture;
    void *a = HuMemDirectMalloc(HEAP_MODEL, 1920 * 1920);
    void *b = HuMemDirectMalloc(HEAP_MODEL, 240 * 240);
    mp6_shadow_latch_size(a, 1920);
    mp6_shadow_latch_size(b, 240);
    mp6_shadow_sample_texture(&texture, a, 240);
    assert(lastMap != a && lastSide == 8);
    mp6_shadow_sample_texture(&texture, b, 240);
    assert(lastMap == b && lastSide == 240);
    assert(mp6_shadow_exec_size(a, 240) == 1920);
    mp6_shadow_sample_texture(&texture, a, 240);
    assert(lastMap == a && lastSide == 1920);
    unsigned initialized = texture.dummy[0];
    assert(mp6_shadow_exec_size(b, 240) == 240);
    mp6_shadow_sample_texture(&texture, b, 240);
    assert(lastMap == b && lastSide == 240);
    for (int i = 0; i < 300; ++i) {
        texture.dummy[0] = texture.dummy[1] = 0;
        mp6_shadow_sample_texture(&texture, i & 1 ? a : b, 240);
        assert(texture.dummy[0] == initialized + !(i & 1));
        assert(texture.dummy[1] == texture.dummy[0]);
    }
    assert(textureInitializations == 4 && textureLods == 4);
    assert(mp6_shadow_exec_size(a, 240) == 1920);
    mp6_shadow_sample_texture(&texture, a, 240);
    assert(texture.dummy[0] == 5);
    mp6_shadow_latch_size(a, 1920);
    mp6_shadow_sample_texture(&texture, a, 240);
    assert(lastMap != a && lastSide == 8 && texture.dummy[0] == 6);
    mp6_shadow_release_buffer(a);
    HuMemDirectFree(a);
    mp6_shadow_release_buffer(b);
    HuMemDirectFree(b);
}

static void test_projector_replacement(void)
{
    HSF_CONSTDATA surface = {0};
    raytracedLighting = 1;
    assert(!mp6_shadow_draw_raster(NULL));
    assert(!mp6_shadow_draw_raster(&surface));
    surface.attr = HU3D_CONST_SHADOW_MAP;
    assert(!mp6_shadow_draw_raster(&surface));
    Hu3DShadowF = 1;
    assert(!mp6_shadow_draw_raster(&surface));
    assert(replacementChecks == 0);
    shadowNum = 1;
#ifdef _WIN32
    /* The stock map is still rendered: receivers drawn after a camera's
     * lighting fall back to it. */
    assert(mp6_shadow_native_active());
    assert(!mp6_shadow_receives_raster(&surface));
    assert(replacementChecks == 0);
    assert(!mp6_shadow_draw_raster(&surface));
    assert(replacementChecks == 1);
#endif
    raytracedLighting = 0;
    assert(mp6_shadow_receives_raster(&surface));
    assert(mp6_shadow_draw_raster(&surface));
    Hu3DShadowF = 0;
    shadowNum = 0;
}

int main(void)
{
    test_projector_replacement();
    assert(mp6_shadow_camera_contributes(30.0f, 640, 480));
    assert(!mp6_shadow_camera_contributes(-1.0f, 640, 480));
    assert(!mp6_shadow_camera_contributes(30.0f, 0, 480));
    assert(!mp6_shadow_camera_contributes(30.0f, 640, 0));
    assert(!mp6_shadow_camera_contributes(30.0f, -1, 480));
    Mp6EnhValues settings;
    mp6_enh_defaults(&settings);
    Hu3DShadowCamBit = 1;
    HU3D_SHADOW *shadow = &Hu3DShadowBuf[0];
    shadow->size = 192;
    shadow->buf = HuMemDirectMalloc(HEAP_MODEL, 192 * 192);
    mp6_shadow_latch_size(shadow->buf, 192);
    const int scales[] = {4, 8, 1, 2};
    for (unsigned i = 0; i < sizeof(scales)/sizeof(scales[0]); ++i) {
        settings.shadowQuality = scales[i];
        mp6_enh_set_values(&settings);
        mp6_shadow_apply_quality();
        assert(shadow->size == 192); /* authored projection must not change */
        assert(mp6_shadow_latched_size(shadow->buf, 192) == 192 * scales[i]);
        assert(released == (int)i + 1 && freed == released);
    }
    void *working = shadow->buf;
    settings.shadowQuality = 16;
    mp6_enh_set_values(&settings);
    failAllocation = 1;
    mp6_shadow_apply_quality();
    assert(shadow->buf == working && released == 4);
    failAllocation = 0;
    available = 1;
    mp6_shadow_apply_quality();
    assert(shadow->buf == working && released == 4);
    Hu3DShadowCamBit = 0;
    mp6_shadow_apply_quality();
    assert(shadow->buf == working);
    mp6_shadow_release_buffer(working);
    HuMemDirectFree(working);
    /* Soft edges blur by one original texel: past 4x looks the same at 4x. */
    available = 64 * 1024 * 1024;
    softEdges = 1;
    for (unsigned i = 0; i < 5; ++i) {
        static const int requested[] = {1, 2, 4, 8, 16};
        settings.shadowQuality = requested[i];
        mp6_enh_set_values(&settings);
        assert(mp6_shadow_quality_scale(192) == (requested[i] > 4 ? 4 : requested[i]));
    }
    softEdges = 0;
    assert(mp6_shadow_quality_scale(192) == 16);
    test_shadow_binds();
    puts("live shadow allocation: PASS");
    return 0;
}
