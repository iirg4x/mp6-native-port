/* Included by hsfdraw.c after the AO and depth-of-field replay helpers. */
#if defined(_WIN32) && !defined(MP6_HEADLESS_BUILD)

#include "mp6_build.h"
#include "../third_party/aurora/include/aurora/gx_fog.h"


extern int GX2EfbCoverageViewportSize(float size[2]);
extern int GX2EfbCoverageViewportSizeOf(float logicalWidth, float logicalHeight, float size[2]);
#include "mp6_frame_thread.h"
extern void GX2SetMaterialOutput(u32 bits);

/* GX2SetMaterialOutput bits (third_party/aurora/include/dolphin/gx/GXAurora.h). */
enum {
    MP6_RT_OUTPUT_UNLIT = 2,
    MP6_RT_OUTPUT_LIT = 3,
    MP6_RT_OUTPUT_TAG_254 = 1 << 2,
    MP6_RT_OUTPUT_UNIT_STAGE0 = 1 << 3,
};
#define MP6_RT_OUTPUT_SKIP_STAGES(first, count) ((((unsigned)(first) & 15u) << 4) | (((unsigned)(count) & 3u) << 8))

#define MP6_RT_MATERIAL_DRAWS_MAX 8192
/* Coverage tags read in mp6_raytracing_shader.hpp. A fog tint carries the
 * receiver's already fogged shadow color in RGB. */
enum {
    MP6_RT_MATERIAL_FOG_ALPHA = 192,
    MP6_RT_MATERIAL_FOG_CHARACTER_ALPHA = 193,
    MP6_RT_MATERIAL_CHARACTER_ALPHA = 254,
};
typedef struct {
    HU3D_DRAW_OBJ draw;
    HSF_FACE *face;
    HSF_DATA *hsf;
    uint32_t generation;
    uint32_t replayPosition;
    uint32_t replayTexture;
    AuroraGxFogRegisters fog;
    int batch, batches;
    unsigned char receiver, protectedCharacter, omitRaster;
} Mp6RtMaterialDraw;

/* Camera scratch references live game allocations. Keep it out of savestates. */
#if defined(__clang__)
#pragma clang section bss = ".mp6hbss" data = ".mp6hdat"
#endif
static Mp6RtMaterialDraw mp6RtMaterialDraws[MP6_RT_MATERIAL_DRAWS_MAX];
static size_t mp6RtMaterialCount;
static long mp6RtMaterialTick = -1;
static int mp6RtMaterialCamera = -1;
static int mp6RtMaterialRejected;
static AuroraGxFogRegisters mp6RtMaterialFirstFog;
static int mp6RtMaterialMixedFog;
static int mp6RtMaterialDrawing;
static int mp6RtMaterialFixedRaster;
static int mp6RtMaterialAuthored;
static int mp6RtMaterialFogTint;
static int mp6RtMaterialSolidAlpha;
static GXCompare mp6RtMaterialDepthCompare;
/* How the unlit material differs from the lit one the last setup built:
 * stage 0 scale, and the stages whose color the unlit one does not have. */
static unsigned mp6RtProgramUnitStage0;
static int mp6RtProgramSkipFirst = -1;
static int mp6RtProgramSkipCount;
/* The unlit material cannot be derived from the lit one. */
static int mp6RtProgramSeparate;
/* The lit material has a raster shadow stage, which the material pass leaves out. */
static int mp6RtProgramRasterShadow;
/* A receiver of this camera needs the separate material pass (reason bits). */
static int mp6RtMaterialSeparate;
enum {
    MP6_RT_SEPARATE_MIXED_RUN = 1,   /* lists of one run differ in receiver kind */
    MP6_RT_SEPARATE_AUTHORED = 2,    /* receiver needs a tint instead of its lit material */
    MP6_RT_SEPARATE_HOOK = 4,        /* material set up by a model hook */
    MP6_RT_SEPARATE_PROGRAM = 8,     /* toon, projection, raster shadow or split stages */
    MP6_RT_SEPARATE_NO_TARGET = 16,  /* the pass has no material target */
    MP6_RT_SEPARATE_LATE = 32,       /* captured after its draw call */
    MP6_RT_SEPARATE_FOG = 64,        /* receivers used different fog */
};
/* The capture that the next matching display-list call performs. */
static struct {
    const HU3D_DRAW_OBJ *draw;
    const HSF_FACE *face;
    int remaining;
    uint32_t position;
} mp6RtPendingCapture;
#if defined(__clang__)
#pragma clang section bss = "" data = ""
#endif

/* BP FOGPARAM3's selector enables the equation; FOGCLR has RGB in its low 24 bits. */
static const u32 mp6RtFogFunctionMask = 7u << 21;

static int mp6RtMaterialCanReplay(const Mp6RtMaterialDraw *saved)
{
    /* Black fog scales the unlit albedo and therefore commutes with the
     * normalized lighting multiplication. Colored fog adds RGB and needs a
     * separate tint, which the relit material's RGB cannot also carry. */
    return saved->receiver != MP6_RT_RECEIVER_RELIGHT ||
        !(saved->fog.bp[3] & mp6RtFogFunctionMask) || !(saved->fog.bp[4] & 0xffffffu);
}

static uint32_t mp6RtLoadPosition(const HU3D_DRAW_OBJ *draw)
{
    GXLoadPosMtxImm(draw->matrix, GX_PNMTX0);
    if (!mp6_rt_scene_capturing()) return UINT32_MAX;
    const int model = (int)(draw->model - Hu3DData);
    return mp6_fi_rt_position_index(Hu3DCameraNo, model, mp6_fi_model_generation(model));
}

/* Save only visible draws admitted as native ray receivers. */
static void mp6RtMaterialRemember(HU3D_DRAW_OBJ *draw, HSF_FACE *face, int batch, int batches,
                                  uint32_t position, int receiver, int omitRaster)
{
    if (!mp6_rt_shadows_enabled() || shadowModelDrawF) return;
    const AuroraGxFogRegisters fog = aurora_gx_draw_fog_registers();
    if (Hu3DCameraNo != mp6RtMaterialCamera || mp6_tick_count != mp6RtMaterialTick) {
        mp6RtMaterialTick = mp6_tick_count;
        mp6RtMaterialCamera = Hu3DCameraNo;
        mp6RtMaterialCount = 0;
        mp6RtMaterialRejected = 0;
        mp6RtMaterialSeparate = 0;
    }
    if (mp6RtMaterialRejected) return;
    if (!mp6RtMaterialCount) {
        mp6RtMaterialFirstFog = fog;
        mp6RtMaterialMixedFog = 0;
    } else if (!aurora_gx_same_draw_fog(&mp6RtMaterialFirstFog, &fog)) {
        mp6RtMaterialMixedFog = 1;
    }
    if (mp6RtMaterialCount == MP6_RT_MATERIAL_DRAWS_MAX) {
        mp6RtMaterialRejected = 1;
        return;
    }
    const int model = (int)(draw->model - Hu3DData);
    const uint32_t generation = mp6_fi_model_generation(model);
    uint32_t texture = UINT32_MAX;
    mp6_fi_rt_texture_transform(NULL, &texture);
    mp6RtMaterialDraws[mp6RtMaterialCount++] = (Mp6RtMaterialDraw){
        .draw = *draw,
        .face = face,
        .hsf = draw->model->hsf,
        .generation = generation,
        .replayPosition = position,
        .replayTexture = texture,
        .fog = fog,
        .batch = batch,
        .batches = batches,
        .receiver = receiver,
        .omitRaster = omitRaster,
        .protectedCharacter = receiver != MP6_RT_RECEIVER_AUTHORED && mp6RtCharacterMaterial,
    };
}

/* The lit material setup reports how its unlit twin differs. */
static void mp6RtProgramBegin(const HU3D_MODEL *model, int unitStage0, int rasterShadow)
{
    mp6RtProgramRasterShadow = rasterShadow != 0;
    mp6RtProgramUnitStage0 = unitStage0 != 0;
    mp6RtProgramSkipFirst = -1;
    mp6RtProgramSkipCount = 0;
    /* A toon ramp is looked up with the lit color, and a projection or
     * raster shadow stage has no place in the list of skipped stages. */
    mp6RtProgramSeparate = (model->attr & (1 << 9)) || model->projBit != 0 || rasterShadow;
}

static void mp6RtProgramNeedsPass(void)
{
    mp6RtProgramSeparate = 1;
}

static void mp6RtProgramSkip(int stage, int count)
{
    if (mp6RtProgramSkipFirst < 0) {
        mp6RtProgramSkipFirst = stage;
        mp6RtProgramSkipCount = count;
    } else if (mp6RtProgramSkipFirst + mp6RtProgramSkipCount == stage) {
        mp6RtProgramSkipCount += count;
    } else {
        mp6RtProgramSeparate = 1;
    }
    if (mp6RtProgramSkipFirst > 15 || mp6RtProgramSkipCount > 3) mp6RtProgramSeparate = 1;
}

/* Receiver kind shared by every list of the run, or -1 when they differ. */
static int mp6RtCaptureDraw(HU3D_DRAW_OBJ *draw, HSF_FACE *face, int remaining,
                            int first, int batches, uint32_t position, int omitRaster)
{
    if (!mp6_rt_scene_capturing()) return MP6_RT_RECEIVER_NONE;
    const float inverseAlpha = mp6InvAlpha(draw->model, &draw->object->mesh.material[face->mat & 0xFFF]);
    const int end = first + batches;
    int batch = first;
    int firstBatch = batch;
    HSF_FACE *firstFace = face;
    int previous = MP6_RT_RECEIVER_NONE;
    int common = -2;
    /* Keep the original admission boundary. One list can have no valid
     * receiver even when its neighbors use the same material. */
    for (; batch < end; ++batch) {
        const int count = (face->type & 7) == 4 ? 1 : DrawData[batch].polyCnt;
        if (count <= 0 || count > remaining) break;
        const int receiver = mp6_rt_scene_submit(draw, face, count, inverseAlpha, DrawData[batch].flags, position);
        common = common == -2 || common == receiver ? receiver : -1;
        if (receiver != previous) {
            if (previous != MP6_RT_RECEIVER_NONE)
                mp6RtMaterialRemember(draw, firstFace, firstBatch, batch - firstBatch, position, previous, omitRaster);
            firstBatch = batch;
            firstFace = face;
            previous = receiver;
        }
        face += count;
        remaining -= count;
    }
    if (previous != MP6_RT_RECEIVER_NONE)
        mp6RtMaterialRemember(draw, firstFace, firstBatch, batch - firstBatch, position, previous, omitRaster);
    /* Lists the loop did not reach were not captured and are not receivers. */
    if (batch < end && common != MP6_RT_RECEIVER_NONE) common = -1;
    return common == -2 ? MP6_RT_RECEIVER_NONE : common;
}

/* The capture belongs to the next display-list call for these faces. */
static void mp6RtCaptureArm(const HU3D_DRAW_OBJ *draw, const HSF_FACE *face, int remaining, uint32_t position)
{
    mp6RtPendingCapture.draw = draw;
    mp6RtPendingCapture.face = face;
    mp6RtPendingCapture.remaining = remaining;
    mp6RtPendingCapture.position = position;
}

/* The draw call was not reached, or the capture ran with it already. */
static void mp6RtCaptureFlush(HU3D_DRAW_OBJ *draw, HSF_FACE *face, int batches, int omitRaster)
{
    if (mp6RtPendingCapture.draw != draw || mp6RtPendingCapture.face != face) return;
    mp6RtPendingCapture.draw = NULL;
    if (mp6RtCaptureDraw(draw, face, mp6RtPendingCapture.remaining, drawCnt - batches, batches,
                         mp6RtPendingCapture.position, omitRaster) != MP6_RT_RECEIVER_NONE)
        mp6RtMaterialSeparate |= MP6_RT_SEPARATE_LATE;
}

static int mp6RtSolidProjection(const HU3D_DRAW_OBJ *draw)
{
    const HSF_CONSTDATA *constant = draw->object->constData;
    return (draw->object->flags & MP6_HSF_SOLID_ALPHA_253) && constant &&
           mp6_rt_surface_role(constant->attr) == MP6_RT_CONST_PROJECTOR_LIGHT_ONLY;
}

static int mp6RtProjectOnColor(const HU3D_DRAW_OBJ *draw)
{
    const HSF_CONSTDATA *constant = draw->object->constData;
    return constant && (mp6_rt_surface_role(constant->attr) == MP6_RT_CONST_PROJECTOR_TINT ||
                        mp6RtSolidProjection(draw));
}

/* Internal return value only, never a GX2SetMaterialOutput mode. */
#define MP6_RT_DRAW_RESTORE_DEPTH (1u << 31)

/* Called before the run's display lists are submitted. With the material
 * target in the pass, the capture runs here so a receiver writes its unlit
 * color from this draw. Returns what to pass to mp6RtDrawOutputEnd. */
static unsigned mp6RtDrawOutputBegin(HU3D_DRAW_OBJ *draw, HSF_FACE *face, int batches, int omitRaster)
{
    unsigned output = 0;
    if (mp6RtPendingCapture.draw == draw && mp6RtPendingCapture.face == face) {
        mp6RtPendingCapture.draw = NULL;
        /* Keep the underlying receiver across the blended edges of a
         * track or rug. Its projected shadow tints the final color. */
        if (mp6RtProjectOnColor(draw) && mp6_rt_scene_capturing() && mp6_rt_lighting_active() &&
            mp6_rt_scene_projection_overlay(draw, face->mat & 0xFFF)) {
            GXSetZMode(GX_TRUE, GX_LEQUAL, GX_FALSE);
            return MP6_RT_DRAW_RESTORE_DEPTH;
        }
        const int kind = mp6RtCaptureDraw(draw, face, mp6RtPendingCapture.remaining, drawCnt, batches,
                                          mp6RtPendingCapture.position, omitRaster);
        if (kind != MP6_RT_RECEIVER_NONE) {
            const HSF_MATERIAL *material = &draw->object->mesh.material[face->mat & 0xFFF];
            const int hooked = ((draw->object->flags | material->flags) & HSF_MATERIAL_MATHOOK) &&
                               draw->model->matHook;
            /* A receiver below refracting water needs the tint path even
             * when the run would otherwise write its lit material directly. */
            const int authored = kind == MP6_RT_RECEIVER_AUTHORED;
            const int reasons = (kind < 0 ? MP6_RT_SEPARATE_MIXED_RUN : 0) |
                                (authored && mp6RtProjectOnColor(draw) ? MP6_RT_SEPARATE_AUTHORED : 0) |
                                (hooked ? MP6_RT_SEPARATE_HOOK : 0) |
                                ((authored ? mp6RtProgramRasterShadow : mp6RtProgramSeparate)
                                     ? MP6_RT_SEPARATE_PROGRAM : 0) |
                                (!mp6_rt_single_draw() ? MP6_RT_SEPARATE_NO_TARGET : 0);
            if (reasons) {
                mp6RtMaterialSeparate |= reasons;
            } else if (authored) {
                output = MP6_RT_OUTPUT_LIT;
            } else {
                output = MP6_RT_OUTPUT_UNLIT | (mp6RtProgramUnitStage0 ? MP6_RT_OUTPUT_UNIT_STAGE0 : 0) |
                         (mp6RtCharacterMaterial ? MP6_RT_OUTPUT_TAG_254 : 0);
                if (mp6RtProgramSkipCount)
                    output |= MP6_RT_OUTPUT_SKIP_STAGES(mp6RtProgramSkipFirst, mp6RtProgramSkipCount);
            }
        }
    }
    if (output) GX2SetMaterialOutput(output);
    return output;
}

static void mp6RtDrawOutputEnd(unsigned output)
{
    if (output == MP6_RT_DRAW_RESTORE_DEPTH)
        GXSetZMode(GX_TRUE, GX_LEQUAL, GX_TRUE);
    else if (output)
        GX2SetMaterialOutput(0);
}

/* A mesh can be off the viewer's camera and still cast onto the visible
 * scene. Use its already evaluated transform without submitting any GX draw. */
static void mp6RtCaptureCulledCaster(HU3D_DRAW_OBJ *draw, const HSF_BUFFER *faces, int rasterExcluded)
{
    if (!mp6_rt_scene_capturing() || !mp6_rt_scene_perspective_draw()) return;
    const int world = mp6_rt_scene_culled_world(draw);
    if (!world && !mp6_rt_scene_casts_projected_shadow(draw)) return;
    const HSF_CONSTDATA *constant = draw->object->constData;
    const HSF_FACE *face = faces->faces;
    int remaining = faces->count;
    for (int batch = 0; remaining > 0; ++batch) {
        const int count = face->type == 4 ? 1 : constant->drawData[batch].polyCnt;
        if (count <= 0 || count > remaining) return;
        const float alpha = mp6InvAlpha(draw->model, &draw->object->mesh.material[face->mat & 0xFFF]);
        const unsigned hint = rasterExcluded ? MP6_RT_DRAW_HINT_RASTER_EXCLUDED : 0;
        mp6_rt_scene_submit_culled_caster(draw, face, count, alpha, constant->drawData[batch].flags | hint, world);
        face += count;
        remaining -= count;
    }
}

/* Relighting needs the GX material input. Authored shadows use the fully lit
 * raster material with just the projected shadow and fog removed. */
static int mp6RtRelightMaterial(void)
{
    return mp6RtMaterialDrawing && !mp6RtMaterialAuthored;
}

static int mp6RtMaterialChannels(const HSF_MATERIAL *material)
{
    if (!mp6RtRelightMaterial()) return 0;
    const GXColorSrc source = material->vtxMode == 5 ? GX_SRC_VTX : GX_SRC_REG;
    GXSetNumChans(1);
    GXSetChanCtrl(GX_COLOR0, GX_FALSE, GX_SRC_REG, source, GX_LIGHT_NULL, GX_DF_NONE, GX_AF_NONE);
    GXSetChanCtrl(GX_ALPHA0, GX_FALSE, GX_SRC_REG, GX_SRC_VTX, GX_LIGHT_NULL, GX_DF_NONE, GX_AF_NONE);
    return 1;
}

static void mp6RtMaterialState(void)
{
    if (!mp6RtMaterialDrawing) return;
    GXSetBlendMode(GX_BM_NONE, GX_BL_ONE, GX_BL_ZERO, GX_LO_NOOP);
    GXSetColorUpdate(GX_TRUE);
    GXSetAlphaUpdate(GX_TRUE);
    GXSetZMode(GX_TRUE, mp6RtMaterialDepthCompare, GX_FALSE);
    /* Word Herd's solid ground uses vertex alpha 253. Use the material
     * register's full alpha for coverage in the private tint pass only.
     * The original draw keeps its vertex colors and the texture alpha
     * test still rejects holes. */
    if (mp6RtMaterialSolidAlpha)
        GXSetChanCtrl(GX_ALPHA0, GX_FALSE, GX_SRC_REG, GX_SRC_REG, GX_LIGHT_NULL, GX_DF_NONE, GX_AF_NONE);
    /* Native TEV alpha still samples the cutout texture. Opaque texels pass
     * both native cutout thresholds and write alpha 1 as the coverage marker.
     * Partly transparent leaf edges retain their source-alpha EFB blend. */
    GXSetAlphaCompare(GX_EQUAL, 255, GX_AOP_AND, GX_EQUAL, 255);
    if (mp6RtMaterialFogTint) {
        const GXColor color = Hu3DShadowF && shadowNum && Hu3DShadow
            ? Hu3DShadow->color : (GXColor){0};
        const u32 rgb = (u32)color.r << 16 | (u32)color.g << 8 | color.b;
        if (!aurora_gx_append_fog_tint(rgb)) {
            /* No room to append the tint without changing material alpha. */
            GXSetColorUpdate(GX_FALSE);
            GXSetAlphaUpdate(GX_FALSE);
        }
    }
}

/* Test-only control for proving that the composite does not depend on GX
 * lighting. Leave geometry, alpha, TEV textures, and the private draws alone. */
#define mp6RtRasterTint(draw, face, flags) ((void)0)

void mp6_rt_material_render(int camera, int enabled)
{
    if (camera != mp6RtMaterialCamera || mp6_tick_count != mp6RtMaterialTick) return;
    const size_t count = mp6RtMaterialCount;
    mp6RtMaterialCount = 0;
    const int rejected = mp6RtMaterialRejected;
    mp6RtMaterialRejected = 0;
    const int separate = mp6RtMaterialSeparate;
    mp6RtMaterialSeparate = 0;
    if (!enabled || rejected || !count) return;
    const AuroraGxFogRegisters fog = aurora_gx_draw_fog_registers();
    const int mixedFog = mp6RtMaterialMixedFog;
    const int reasons = separate | (mixedFog ? MP6_RT_SEPARATE_FOG : 0) |
                        (!mp6_rt_single_draw() ? MP6_RT_SEPARATE_NO_TARGET : 0);
    if (!reasons) {
        /* Every receiver wrote the material target from its own draw. Hooks
         * can restore GX_FOG_NONE after drawing: report what they used. */
        const int usedOtherFog = !aurora_gx_same_draw_fog(&fog, &mp6RtMaterialFirstFog);
        if (usedOtherFog) aurora_gx_replay_fog_registers(&mp6RtMaterialFirstFog);
        const int taken = mp6_rt_material_from_target(camera);
        if (usedOtherFog) aurora_gx_replay_fog_registers(&fog);
        if (taken) return;
    }
    if (mixedFog) {
        size_t first = 0;
        while (first < count && !mp6RtMaterialCanReplay(&mp6RtMaterialDraws[first])) ++first;
        if (first == count) return;
    }
    const u32 dstAlpha = aurora_gx_dst_alpha_register();

    /* Hooks can restore GX_FOG_NONE after drawing. Seed the uniform from
     * what the receivers used. Mixed fog is evaluated per replayed draw. */
    AuroraGxFogRegisters replayFog = mixedFog ? fog : mp6RtMaterialFirstFog;
    if (mixedFog) replayFog.bp[3] &= ~mp6RtFogFunctionMask;
    const int changedFog = !aurora_gx_same_draw_fog(&fog, &replayFog);
    if (changedFog) aurora_gx_replay_fog_registers(&replayFog);
    if (!mp6_rt_material_begin(camera)) {
        if (changedFog) aurora_gx_replay_fog_registers(&fog);
        return;
    }

    const u32 savedPoly = totalPolyCnt, savedMat = totalMatCnt;
    const u32 savedTex = totalTexCnt, savedCache = totalTexCacheCnt;
    HSF_CONSTDATA *savedObject = Hu3DObjInfoP;
    HSF_DRAWDATA *savedDrawData = DrawData;
    u8 *savedDlBuffer = DLBufStartP;
    const s32 savedDrawCount = drawCnt;
    const unsigned depthSamples = mp6_coverage_depth_samples();
    const int alignSampleZero = depthSamples == 4;
    const int msaaSeed = depthSamples > 1;
    const Mp6RtMaterialDraw *previous = NULL;

    mp6RtMaterialDrawing = 1;
    u32 materialDstAlpha = dstAlpha;
    Hu3DCameraSet(camera, Hu3DCameraMtx);
    /* Move the single-sample replay so its pixel center evaluates at the
     * original sample-zero position that seeded the depth attachment. */
    mp6_coverage_camera(camera, alignSampleZero ? -MP6_MSAA4_SAMPLE_ZERO_X : 0.0f,
                        alignSampleZero ? -MP6_MSAA4_SAMPLE_ZERO_Y : 0.0f);
    float clipProjection[7], clipMargin[2] = {1.0f, 1.0f};
    /* The viewport the pass was just given, in render pixels: from the
     * camera's own viewport, not asked back from the renderer. */
    float coverageViewport[6];
    GXGetViewportv(coverageViewport);
    const int cullMaterial = GX2EfbCoverageViewportSizeOf(coverageViewport[2], coverageViewport[3], clipMargin);
    if (mp6_ft_verify()) {
        extern void aurora_gx_drain(void);
        float decoded[2] = {0.0f, 0.0f};
        aurora_gx_drain();
        const int decodedValid = GX2EfbCoverageViewportSize(decoded);
        mp6_ft_check(MP6_FT_COVER_SIZE, decodedValid == cullMaterial &&
                     (!cullMaterial || (fabsf(decoded[0] - clipMargin[0]) <= 0.01f &&
                                        fabsf(decoded[1] - clipMargin[1]) <= 0.01f)));
    }
    if (cullMaterial) {
        GXGetProjectionv(clipProjection);
        /* Include reconstruction jitter and the coverage sample shift. The
         * physical viewport is a recorded command and is reused by FI. */
        clipMargin[0] = 1.0f + 4.0f / clipMargin[0];
        clipMargin[1] = 1.0f + 4.0f / clipMargin[1];
    }
    size_t lastValid = count;
    if (cullMaterial) {
        while (lastValid) {
            const Mp6RtMaterialDraw *last = &mp6RtMaterialDraws[lastValid - 1];
            if (last->draw.model->hsf == last->hsf &&
                mp6_fi_model_generation((int)(last->draw.model - Hu3DData)) == last->generation)
                break;
            --lastValid;
        }
    }
    const Mp6RtMaterialDraw *cullObject = NULL;
    int materialHidden = 0;
    mp6RtMaterialDepthCompare = msaaSeed ? GX_LEQUAL : GX_EQUAL;
    if (alignSampleZero) {
        /* The two rasterizations can round depth to different neighboring
         * float values. Allow one depth-bias unit without a slope allowance. */
        GX2SetPolygonOffset(-1.0f, 0.0f, -1.0f, 0.0f, 0.0f);
    } else if (msaaSeed) {
        /* Retain the center-to-sample slope allowance for other patterns. */
        GX2SetPolygonOffset(-2.0f, -0.5f, -2.0f, -0.5f, 0.0f);
    }

    TL32F = TRUE;
    matHookCallF = TRUE;
    /* Uniform fog has no per-material tint that can change the write mask. */
    mp6RtMaterialFixedRaster = !mixedFog;
    if (mp6RtMaterialFixedRaster) mp6RtMaterialState();
    for (size_t i = 0; i < count; ++i) {
        Mp6RtMaterialDraw *saved = &mp6RtMaterialDraws[i];
        HU3D_DRAW_OBJ *draw = &saved->draw;
        const int model = (int)(draw->model - Hu3DData);
        /* Layer hooks can remove a model after its original face submission. */
        if (draw->model->hsf != saved->hsf ||
            mp6_fi_model_generation(model) != saved->generation) continue;
        if (cullMaterial) {
            if (!cullObject || cullObject->replayPosition != saved->replayPosition ||
                cullObject->draw.model != draw->model || cullObject->draw.object != draw->object ||
                memcmp(cullObject->draw.matrix, draw->matrix, sizeof(Mtx))) {
                materialHidden = mp6_widescreen_rigid_material_hidden(draw->model, draw->object,
                    draw->matrix, camera, clipProjection, clipMargin);
                cullObject = saved;
            }
        }
        if (mixedFog && !aurora_gx_same_draw_fog(&saved->fog, &replayFog)) {
            aurora_gx_replay_fog_registers(&saved->fog);
            replayFog = saved->fog;
        }
        mp6RtMaterialAuthored = saved->receiver == MP6_RT_RECEIVER_AUTHORED;
        mp6RtMaterialSolidAlpha = mp6RtMaterialAuthored && mp6RtSolidProjection(draw);
        mp6RtMaterialFogTint = mixedFog && saved->receiver != MP6_RT_RECEIVER_RELIGHT;
        /* The fog-tint path shades the existing framebuffer without
         * reconstructing the receiver from its pre-refraction material. */
        if (mp6RtMaterialAuthored && mp6RtProjectOnColor(draw)) {
            mp6RtMaterialFixedRaster = 0;
            mp6RtMaterialFogTint = 1;
        }
        u32 alpha = dstAlpha & 0xff;
        if (mp6RtMaterialFogTint) {
            alpha = 0x100 | (saved->protectedCharacter
                ? MP6_RT_MATERIAL_FOG_CHARACTER_ALPHA : MP6_RT_MATERIAL_FOG_ALPHA);
        } else if (mixedFog && !mp6RtMaterialCanReplay(saved)) {
            /* Keep the original EFB color and erase overlapping coverage
             * from earlier receivers at this draw's depth. */
            alpha = 0x100;
        } else if (saved->protectedCharacter) {
            alpha = 0x100 | MP6_RT_MATERIAL_CHARACTER_ALPHA;
        }
        if (alpha != materialDstAlpha) {
            GXSetDstAlpha((alpha & 0x100) != 0, (u8)alpha);
            materialDstAlpha = alpha;
        }
        const int objectChanged = !previous || draw->model != previous->draw.model ||
            draw->object != previous->draw.object ||
            saved->replayPosition != previous->replayPosition ||
            memcmp(draw->matrix, previous->draw.matrix, sizeof(Mtx));
        if (objectChanged) {
            Hu3DObjInfoP = draw->object->constData;
            DLBufStartP = Hu3DObjInfoP->dlBuf;
            DrawData = Hu3DObjInfoP->drawData;
            mp6_fi_capture_material_begin(model, mp6_fi_object_index(model, draw->object));
            if (mp6RtMaterialAuthored) {
                mp6AoFoliageMatrices(draw);
            } else {
                Mtx normal;
                GXLoadPosMtxImm(draw->matrix, GX_PNMTX0);
                PSMTXInvXpose(draw->matrix, normal);
                GXLoadNrmMtxImm(normal, 0);
            }
            mp6_fi_rt_material_source(saved->replayPosition);
            materialBak = PTR_INVALID;
            shadingBak = vtxModeBak = -1;
            for (int t = 0; t < 8; ++t) BmpPtrBak[t] = PTR_INVALID;
        } else if (((DrawData[saved->batch].flags ^ DrawData[previous->batch].flags) & 2) ||
                   saved->replayTexture != previous->replayTexture || saved->receiver != previous->receiver) {
            materialBak = PTR_INVALID;
            shadingBak = -1;
        }
        /* The frame stream uses these PN loads and aliases to match poses.
         * Keep the last material setup so the main EFB resumes in the same state. */
        if (materialHidden && i + 1 != lastValid) {
            previous = saved;
            continue;
        }
        mp6HsfMatHookSettle();
        drawCnt = saved->batch;
        const uint32_t textureWatermark = saved->replayTexture == UINT32_MAX
            ? UINT32_MAX : mp6_fi_rt_texture_watermark();
        FaceDrawVisibility(draw, saved->face, saved->batches, saved->omitRaster || materialHidden);
        if (textureWatermark != UINT32_MAX)
            mp6_fi_rt_material_texture_source(saved->replayTexture, textureWatermark);
        previous = saved;
    }
    mp6_fi_capture_model_end();
    mp6HsfReplayFinish();
    if (msaaSeed) GX2SetPolygonOffset(0.0f, 0.0f, 0.0f, 0.0f, 0.0f);
    mp6RtMaterialDrawing = 0;
    mp6RtMaterialSolidAlpha = 0;
    mp6RtMaterialFixedRaster = 0;
    mp6RtMaterialAuthored = 0;
    mp6RtMaterialFogTint = 0;
    if (materialDstAlpha != dstAlpha) GXSetDstAlpha((dstAlpha & 0x100) != 0, (u8)dstAlpha);
    mp6_rt_material_end(camera);
    if (mixedFog || changedFog) aurora_gx_replay_fog_registers(&fog);
    Hu3DCameraSet(camera, Hu3DCameraMtx);
    GXSetBlendMode(GX_BM_BLEND, GX_BL_SRCALPHA, GX_BL_INVSRCALPHA, GX_LO_NOOP);
    GXSetColorUpdate(GX_TRUE);
    GXSetAlphaUpdate(GX_TRUE);
    GXSetZMode(GX_TRUE, GX_LEQUAL, GX_FALSE);
    GXSetAlphaCompare(GX_GEQUAL, 1, GX_AOP_AND, GX_GEQUAL, 1);

    Hu3DObjInfoP = savedObject;
    DrawData = savedDrawData;
    DLBufStartP = savedDlBuffer;
    drawCnt = savedDrawCount;
    materialBak = PTR_INVALID;
    shadingBak = vtxModeBak = -1;
    for (int t = 0; t < 8; ++t) BmpPtrBak[t] = PTR_INVALID;
    totalPolyCnt = savedPoly;
    totalMatCnt = savedMat;
    totalTexCnt = savedTex;
    totalTexCacheCnt = savedCache;
}

#else
#define mp6RtMaterialDrawing 0
#define mp6RtMaterialFixedRaster 0
#define mp6RtRelightMaterial() 0
#define mp6RtLoadPosition(draw) (GXLoadPosMtxImm((draw)->matrix, GX_PNMTX0), UINT32_MAX)
#define mp6RtCaptureArm(draw, face, remaining, position) ((void)(position))
#define mp6RtCaptureFlush(draw, face, batches, omitRaster) ((void)0)
#define mp6RtDrawOutputBegin(draw, face, batches, omitRaster) 0u
#define mp6RtDrawOutputEnd(output) ((void)(output))
#define mp6RtProgramBegin(model, unitStage0, rasterShadow) ((void)0)
#define mp6RtProgramSkip(stage, count) ((void)0)
#define mp6RtProgramNeedsPass() ((void)0)
#define mp6RtCaptureCulledCaster(draw, faces, rasterExcluded) ((void)0)
#define mp6RtMaterialState() ((void)0)
#define mp6RtMaterialChannels(material) 0
#define mp6RtRasterTint(draw, face, flags) ((void)0)
#endif
