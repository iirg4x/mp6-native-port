#include <assert.h>
#include <stdint.h>

typedef uint32_t u32;
typedef uint8_t u8;
typedef struct { u8 r, g, b, a; } GXColor;
typedef struct { GXColor color; } Shadow;
typedef struct { void (*matHook)(void); } Model;

enum {
    GX_FALSE = 0, GX_TRUE = 1, GX_BM_NONE = 2, GX_BM_BLEND = 3,
    GX_BL_ONE = 4, GX_BL_ZERO = 5, GX_BL_SRCALPHA = 6, GX_BL_INVSRCALPHA = 7,
    GX_LO_NOOP = 8, GX_LEQUAL = 9, GX_EQUAL = 10, GX_GEQUAL = 11, GX_AOP_AND = 12,
    GX_ALPHA0 = 13, GX_SRC_REG = 14, GX_LIGHT_NULL = 15, GX_DF_NONE = 16, GX_AF_NONE = 17,
    HSF_MATERIAL_MATHOOK = 1
};

static int mp6RtMaterialDrawing;
static int mp6RtMaterialSolidAlpha;
static int mp6RtMaterialFixedRaster;
static int mp6RtMaterialFogTint;
static int mp6RtMaterialDepthCompare = GX_EQUAL;
static int Hu3DShadowF = 1;
static int shadowNum = 1;
static Shadow shadow = {{0x12, 0x34, 0x56, 255}};
static Shadow *Hu3DShadow = &shadow;

static struct {
    int mode, color, alpha, zCompare, zUpdate, alphaTest, alphaRef;
} gxState;
static unsigned blendWrites, tintAttempts;
static int fogStageAvailable;
static unsigned solidAlphaWrites;

static void GXSetChanCtrl(int channel, int enable, int ambient, int source, int lights, int diffuse, int attenuation)
{
    assert(channel == GX_ALPHA0 && enable == GX_FALSE);
    assert(ambient == GX_SRC_REG && source == GX_SRC_REG && lights == GX_LIGHT_NULL);
    assert(diffuse == GX_DF_NONE && attenuation == GX_AF_NONE);
    ++solidAlphaWrites;
}

static void GXSetBlendMode(int mode, int src, int dst, int logic)
{
    assert(logic == GX_LO_NOOP);
    assert((mode == GX_BM_NONE && src == GX_BL_ONE && dst == GX_BL_ZERO) ||
           (mode == GX_BM_BLEND && src == GX_BL_SRCALPHA && dst == GX_BL_INVSRCALPHA));
    gxState.mode = mode;
    ++blendWrites;
}

static void GXSetColorUpdate(int enabled) { gxState.color = enabled; }
static void GXSetAlphaUpdate(int enabled) { gxState.alpha = enabled; }

static void GXSetZMode(int enabled, int cmp, int update)
{
    assert(enabled == GX_TRUE);
    gxState.zCompare = cmp;
    gxState.zUpdate = update;
}

static void GXSetAlphaCompare(int cmp, int ref, int op, int cmp2, int ref2)
{
    assert(op == GX_AOP_AND && cmp == cmp2 && ref == ref2);
    gxState.alphaTest = cmp;
    gxState.alphaRef = ref;
}

static int aurora_gx_append_fog_tint(u32 rgb)
{
    assert(rgb == 0x123456);
    ++tintAttempts;
    return fogStageAvailable;
}

/* Native material records (mp6_native_draw.c) are not under test: the stock
 * raster state is what this fixture checks. */
static int mp6NativeMaterialBegin(int hooked) { (void)hooked; return 0; }

#include "rt_material_state.inc"

static void assert_material_state(int enabled)
{
    assert(gxState.mode == GX_BM_NONE);
    assert(gxState.zCompare == GX_EQUAL && !gxState.zUpdate);
    assert(gxState.alphaTest == GX_EQUAL && gxState.alphaRef == 255);
    assert(gxState.color == enabled && gxState.alpha == enabled);
}

static void recursive_callback(void)
{
    assert(!mp6RtMaterialFixedRaster);
    assert(gxState.mode == GX_BM_BLEND && gxState.zUpdate);
    const Model ordinary = {0};
    material_face(&ordinary, 0);
    assert_material_state(GX_TRUE);
    GXSetColorUpdate(GX_FALSE);
    GXSetAlphaUpdate(GX_FALSE);
}

int main(void)
{
    const Model ordinary = {0};
    const Model callback = {recursive_callback};

    begin_material(0);
    assert(mp6RtMaterialFixedRaster);
    assert_material_state(GX_TRUE);
    material_face(&ordinary, 0);
    material_face(&ordinary, 0);
    assert(blendWrites == 1);
    material_face(&callback, HSF_MATERIAL_MATHOOK);
    assert_material_state(GX_TRUE);
    assert(!mp6RtMaterialFixedRaster);
    assert(blendWrites == 4);
    material_face(&ordinary, 0);
    assert(blendWrites == 5);
    end_material();
    assert(!mp6RtMaterialDrawing && !mp6RtMaterialFixedRaster);
    assert(gxState.mode == GX_BM_BLEND && gxState.zCompare == GX_LEQUAL && !gxState.zUpdate);
    assert(gxState.color && gxState.alpha && gxState.alphaTest == GX_GEQUAL && gxState.alphaRef == 1);

    begin_material(1);
    assert(!mp6RtMaterialFixedRaster);
    mp6RtMaterialFogTint = 1;
    material_face(&ordinary, 0);
    assert_material_state(GX_FALSE);
    fogStageAvailable = 1;
    material_face(&ordinary, 0);
    assert_material_state(GX_TRUE);
    mp6RtMaterialFogTint = 0;
    material_face(&ordinary, 0);
    assert_material_state(GX_TRUE);
    assert(tintAttempts == 2);
    end_material();

    assert(solidAlphaWrites == 0);
    begin_material(1);
    mp6RtMaterialFogTint = 1;
    mp6RtMaterialSolidAlpha = 1;
    material_face(&ordinary, 0);
    assert_material_state(GX_TRUE);
    assert(solidAlphaWrites == 1);
    mp6RtMaterialFogTint = 0;
    end_material();
    assert(!mp6RtMaterialSolidAlpha);

    begin_material(0);
    assert(mp6RtMaterialFixedRaster);
    assert(solidAlphaWrites == 1);
    assert_material_state(GX_TRUE);
    end_material();
    material_face(&ordinary, 0);
    assert(gxState.mode == GX_BM_BLEND && gxState.zUpdate && gxState.alphaTest == GX_GEQUAL);
    return 0;
}
