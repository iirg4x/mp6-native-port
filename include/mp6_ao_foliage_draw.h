/* Included inside the port's hsfdraw adaptation, after its private declarations.
 * Foreground coverage reuses the original mesh and particle submissions in
 * draw order. Model and event hooks run only on the original scene path. */
#include "mp6_ambient_occlusion.h"
#include "mp6_ao_foreground_policy.h"
#include "mp6_enhancements.h"
#include "mp6_raytracing.h"
#include "mp6_rt_scene.h"
#ifdef _WIN32
#include "game/object.h"
#ifdef _WIN32
#include "game/gamework.h"
#endif
#endif

#if defined(_WIN32) && !defined(MP6_HEADLESS_BUILD)
static float mp6InvAlpha(HU3D_MODEL *modelP, HSF_MATERIAL *matP);
static inline BOOL mp6FiniteShadowDraw(const HU3D_DRAW_OBJ *draw);
static inline int mp6ProjectedFallback(HU3D_DRAW_OBJ *draw, HSF_MATERIAL *material)
{
    return mp6_rt_stock_map() && !mp6_rt_scene_projected_material(
        draw, material, mp6InvAlpha(draw->model, material));
}

static int mp6AoLayerShadow;
#else
#define mp6AoLayerShadow 0
#endif

/* Match world_shadow_opacity in the lighting composite for a translucent
 * receiver with its own GX shadow strength. Leave the original draw alone. */
static inline unsigned mp6LayerShadowAlpha(unsigned alpha)
{
    return mp6AoLayerShadow ? (alpha * 7 + 5) / 10 : alpha;
}

/* FaceDraw sets matHookCallF once a material hook has drawn, and the next
 * material's setup then undoes the hook's indirect warp. The replays below
 * (foliage coverage, depth-of-field surfaces, ray-traced materials) start
 * each draw afresh, so they undo it here instead of dropping the flag: the
 * file select's card effect is a material hook, and once its warp outlived
 * the replay the wave wipe melted the whole page. Shared by all three. */
static inline void mp6HsfMatHookSettle(void)
{
    int stage;
    if (!matHookCallF) return;
    GXSetNumIndStages(0);
    for (stage = GX_TEVSTAGE0; stage < GX_MAX_TEXCOORD; stage++) {
        GXSetTevDirect((GXTevStageID)stage);
        GXSetTexCoordScaleManually((GXTexCoordID)stage, GX_FALSE, 0, 0);
    }
    for (; stage < GX_MAX_TEVSTAGE; stage++) GXSetTevDirect((GXTevStageID)stage);
    matHookCallF = FALSE;
}

/* A TL32 material reads red and alpha in the first TEV stage and blue
 * in the next. A replay can end there, with no later FaceDraw to undo
 * the swaps before a sprite reads its texture as ordinary RGBA. */
static inline void mp6HsfReplayFinish(void)
{
    mp6HsfMatHookSettle();
    if (TL32F) {
        for (int i = 0; i < GX_MAX_TEVSTAGE; ++i)
            GXSetTevSwapMode((GXTevStageID)i, GX_TEV_SWAP0, GX_TEV_SWAP0);
        TL32F = FALSE;
    }
}

#ifndef MP6_HEADLESS_BUILD
/* Aurora extension; this adaptation uses the decomp's Dolphin headers. */
extern void GX2SetPolygonOffset(f32 frontOffset, f32 frontScale,
                                f32 backOffset, f32 backScale, f32 clamp);
#ifdef _WIN32
#include "../third_party/aurora/include/aurora/gx_fog.h"
extern void GX2SetCoverageBlendAlpha(u32 enabled);
extern void GX2SetForegroundCapture(u32 id);
extern int GX2EndForegroundCapture(void);
extern void GX2MarkForegroundCapture(u32 id);
extern void GX2FinishForegroundCapture(u32 id);
extern void GX2ReplayForegroundCapture(u32 id);
#endif
#define MP6_AO_FOLIAGE_MAX 2048
typedef struct {
    HU3D_DRAW_OBJ draw;
    HSF_FACE *face;
    int batch, batches, camera, water, background, unshaded, character, ui, authoredReceiver;
#ifdef _WIN32
    uint32_t fog[5];
    unsigned captureId;
    unsigned eraseBeforeId;
    int additive;
    int colorLayer;
    int layerShadow;
    Mp6RtCharacterLayer characterLayer;
#endif
} Mp6AoFoliageDraw;
static Mp6AoFoliageDraw mp6AoFoliage[MP6_AO_FOLIAGE_MAX];
static int mp6AoFoliageCount, mp6AoFoliageDrawing;
static int mp6AoWaterDrawing, mp6AoBackgroundDrawing;
static int mp6AoAuthoredReceiverDrawing;
static int mp6AoColorCoverage;
static int mp6AoLayerBlend;
static int mp6AoOverlayDrawing;
static unsigned mp6AoProjectedCameras;
static long mp6AoFoliageTick=-1;
#ifdef _WIN32
static unsigned mp6AoForegroundCaptureId;
static unsigned mp6AoForegroundCaptureCameras;
static int mp6AoForegroundHookCamera=-1;
static unsigned mp6AoForegroundHookId;
static int mp6RtCharacterMaterial;
#endif

static void mp6AoFoliageBeginTick(void)
{
    if (mp6AoFoliageTick==mp6_tick_count) return;
    mp6AoFoliageTick=mp6_tick_count;
    mp6AoFoliageCount=0;
    mp6AoProjectedCameras=0;
#ifdef _WIN32
    mp6AoForegroundCaptureId=0;
    mp6AoForegroundCaptureCameras=0;
#endif
}

#ifdef _WIN32
int mp6_rt_foreground_hook_begin(int camera)
{
    if (mp6AoFoliageDrawing || shadowModelDrawF || (unsigned)camera>=HU3D_CAM_MAX ||
        mp6AoForegroundHookCamera>=0 || !mp6_rt_active()) return 0;
    mp6AoFoliageBeginTick();
    if (mp6AoFoliageCount>=MP6_AO_FOLIAGE_MAX) return 0;

    /* Reserve the ordered slot before the hook emits any GX commands. */
    mp6AoForegroundHookCamera=camera;
    mp6AoForegroundHookId=++mp6AoForegroundCaptureId;
    mp6AoFoliage[mp6AoFoliageCount++]=(Mp6AoFoliageDraw){
        .camera=camera,.captureId=mp6AoForegroundHookId};
    GX2SetForegroundCapture(mp6AoForegroundHookId);
    return 1;
}

int mp6_rt_foreground_hook_is_open(int camera)
{
    return camera>=0 && mp6AoForegroundHookCamera==camera && mp6AoFoliageTick==mp6_tick_count;
}

void mp6_rt_foreground_hook_end(int camera)
{
    if (mp6AoForegroundHookCamera!=camera || camera<0) return;
    const int submitted = GX2EndForegroundCapture();
    mp6AoForegroundHookCamera=-1;
    if (mp6AoFoliageTick!=mp6_tick_count) {
        GX2FinishForegroundCapture(0);
        return;
    }
    if (submitted) {
        mp6AoForegroundCaptureCameras|=1u << camera;
        return;
    }
    /* Another camera may have retired its entries during the callback. */
    for (int i=mp6AoFoliageCount-1;i>=0;i--) {
        Mp6AoFoliageDraw *entry=&mp6AoFoliage[i];
        if (entry->captureId!=mp6AoForegroundHookId || entry->camera!=camera) continue;
        --mp6AoFoliageCount;
        memmove(entry,entry+1,(mp6AoFoliageCount-i)*sizeof(*entry));
        return;
    }
}
#endif

static int mp6RtContactSilhouette(void)
{
#ifdef _WIN32
    /* Mount Duel keeps its projected contact shadows. A ray just outside a
     * shoe can hit its far side and replace the shadow on the sand. Keep
     * the original silhouette bias on this surface. */
    return omcurovl==DLL_mgmtournamentdll && mp6_rt_lighting_active();
#else
    return 0;
#endif
}

#ifdef _WIN32
/* Keep an opaque strip run intact at 4x MSAA. Erasing foreground
 * coverage once for the full run is equivalent to erasing each list.
 * The lists share a material and vertex layout, with no hook between
 * them. Breaking up the indexed draw can leave individual background
 * samples along the edges of adjoining triangles. */
static int mp6AoOpaqueRun(const HU3D_DRAW_OBJ *draw, const HSF_FACE *face)
{
    if (mp6_coverage_depth_samples()!=4) return 0;
    HSF_OBJECT *object=draw->object;
    HSF_MATERIAL *material=object->mesh.material+(face->mat&0xFFF);
    unsigned flags=object->flags|material->flags;
    /* Circuit Maximus keeps depth writes and the same alpha test on
     * adjacent strips of the player's dress. Replaying each strip
     * separately can expose the player behind it on the podium. */
    const int cutout=(flags&HSF_MATERIAL_NEAR) && draw->model->timingHook &&
        omcurovl==DLL_m606dll && mp6_rt_ao_active() && !mp6_rt_lighting_active();
    if (draw->model->attr&(HU3D_ATTR_ZCMP_OFF|HU3D_ATTR_ZWRITE_OFF|HU3D_ATTR_COLOR_NOUPDATE|HU3D_ATTR_REFLECT_MODEL|HU3D_ATTR_HOOKFUNC) ||
        ((flags&HSF_MATERIAL_NEAR) && !cutout) ||
        flags&(HSF_MATERIAL_MATHOOK|HSF_MATERIAL_DISABLE_ZWRITE|HSF_MATERIAL_REFLECTMODEL|
               HSF_MATERIAL_INVCOL|HSF_MATERIAL_SRCCOL|HSF_MATERIAL_ADDCOL)) return 0;
    const HSF_CONSTDATA *constant=object->constData;
    return constant && !(constant->attr&HU3D_CONST_ALTBLEND) &&
           !(material->vtxMode==5 && (constant->attr&HU3D_CONST_VERTEX_ALPHA)) &&
           (cutout || !(material->pass&0xF)) && mp6InvAlpha(draw->model,material)==0.0f &&
           !mp6_ground_is_decal(draw->model,object);
}
#endif

static int mp6AoFoliageRemember(HU3D_DRAW_OBJ *draw, HSF_FACE *face, int batch, int batches)
{
#ifdef _WIN32
    mp6RtCharacterMaterial=0;
#endif
    if (mp6AoFoliageDrawing || shadowModelDrawF) return 0;
#ifdef _WIN32
    /* Meshes emitted by a raw hook share its ordered GX capture. */
    if (mp6AoForegroundHookCamera>=0 && mp6AoForegroundHookCamera==Hu3DCameraNo) return 0;
#endif
    const int ambientOcclusion=mp6_ao_scene_active();
    if (!ambientOcclusion && !mp6_rt_active()) return 0;
    mp6AoFoliageBeginTick();
    /* Includes event props such as DK's cp37 tree, on every board. Exact W01
     * sky identities are protected too: replay only their private mask
     * coverage, while ordinary background geometry remains untouched. */
    int water=mp6_ao_water_surface(draw);
    int background=mp6_ao_background_surface(draw);
    int ui=0;
    int authoredReceiver=0;
#if defined(_WIN32)
    const int perspective=mp6_rt_scene_perspective_draw();
    const int projected=perspective && mp6_rt_scene_projected_receiver(draw);
    const HSF_CONSTDATA *constant=draw->object->constData;
    /* A baked contact is already part of the receiver's color. Tell
     * FaceDraw it needs no extra foreground capture. Masking the disc
     * separately would block the cloud shadow on top of it. */
    if (constant && (constant->attr & MP6_RT_CONST_RASTER_ONLY) &&
        mp6_rt_surface_role(constant->attr)==MP6_RT_CONST_BAKED_LIGHTING) return 1;
    const int colorLayer=constant && mp6_rt_surface_role(constant->attr) == MP6_RT_CONST_COLOR_LAYER &&
        perspective && mp6_rt_active() && !(draw->model->attr & HU3D_ATTR_COLOR_NOUPDATE);
    if (colorLayer) background=1;
    if (projected && (unsigned)Hu3DCameraNo < HU3D_CAM_MAX) mp6AoProjectedCameras|=1u << Hu3DCameraNo;
    /* UI uses the same opaque foreground exclusion as the sky. Mask its
     * pixels before shading so the depth of glyphs cannot add contact AO. */
    if (mp6_rt_scene_ui_draw(draw) && perspective &&
        (colorLayer || !(draw->model->attr & (HU3D_ATTR_ZCMP_OFF | HU3D_ATTR_COLOR_NOUPDATE)))) {
        ui=1;
        background=1;
        authoredReceiver=projected;
    }
#endif
    /* Exact authored trunk receivers retain their original RGB without
     * erasing scene depth: they still occlude AO on other surfaces. */
    int unshaded=mp6_ground_is_ao_unshaded(draw->model,draw->object);
    /* Character models use a motion timing hook (players, hosts, CPUs).
     * A vehicle can also have one for boarding. Keep its materials out
     * of the character mask so glass and light beams retain their color.
     * Board terrain can be envelope-skinned too.
     * Toon-shaded faces under AO read as dirt at phone resolution. Like the
     * sky panels, they replay only alpha coverage (no textures or RGB), which
     * excludes them from AO; their depth still shades the ground. */
    const int characters=1;
    int actor=mp6_hsf_actor(draw);
#ifdef _WIN32
    /* The two Goombas walking around the mode selection island have
     * scripted motion and no timing hook. Keep the island's green
     * foreground color out of their shoes while retaining their depth. */
    if (!actor && omcurovl==DLL_mdseldll && draw->object->name && !strcmp(draw->object->name,"zen")) {
        const HSF_DATA *hsf=draw->model->hsf;
        actor=hsf && hsf->root && hsf->root->name && !strcmp(hsf->root->name,"kuribo_all");
    }
#endif
    int character=characters && !water && !unshaded && !background && actor &&
        !(draw->model->attr & (HU3D_ATTR_HOOKFUNC|HU3D_ATTR_COLOR_NOUPDATE|HU3D_ATTR_REFLECT_MODEL|
                               HU3D_ATTR_ZWRITE_OFF|HU3D_ATTR_ZCMP_OFF));
#ifdef _WIN32
    /* Distinguish a character from the scenery even with AO off. A ray
     * can land on the floor at the edge of a shoe or skirt. The material
     * tag protects the visible surface without a second draw. */
    mp6RtCharacterMaterial=character && (ambientOcclusion || perspective);
#endif
    int silhouette=ambientOcclusion || mp6RtContactSilhouette();
#ifdef _WIN32
    /* A shoe or skirt can cover one sample of a rug, tile, reel, window
     * or mat. In Dust 'til Dawn a material behind the player can otherwise
     * replace the edge of the character. In Seer Terror the lit pad
     * can show through the front of a shoe. In Jump the Gun the
     * night sky can show through a runner's glove as they land.
     * Keep the character mask consistent with the AO pass when
     * compositing direct light alone. */
    if (character && !silhouette &&
        (omcurovl==DLL_m634dll || omcurovl==DLL_m636dll || omcurovl==DLL_m637dll ||
         omcurovl==DLL_m645dll || omcurovl==DLL_m675dll || omcurovl==DLL_m677dll ||
         (omcurovl==DLL_m643dll && GWMgNightFGet()==1)) &&
        mp6_rt_lighting_active()) {
        /* The runner can overlap the landing smoke even without MSAA. */
        if (omcurovl==DLL_m643dll) silhouette=1;
        else silhouette=mp6_coverage_depth_samples()==4;
    }
    Mp6RtCharacterLayer characterLayer=MP6_RT_LAYER_NONE;
    if (character && perspective && !ui && constant && (constant->attr & MP6_RT_CONST_RASTER_ONLY) &&
        mp6_ao_spectator_detail(draw,face) && mp6_rt_lighting_active()) {
        /* The head owns depth. Replay the eyebrow texture, even with AO on. */
        characterLayer=silhouette ? MP6_RT_LAYER_OVER_CHARACTER : MP6_RT_LAYER_CLEAR;
        character=0;
    }
#endif
    character=character && silhouette;
    int protect=water || background || unshaded || character;
#ifdef _WIN32
    /* A lit receiver behind an additive effect can replace the whole
     * pixel, cutting the glow along the edges of the geometry behind it.
     * Replay just the visible color without covering a landing marker. */
    int additive=0;
    if (!protect) {
        const int blend=mp6_ao_foreground_blend(draw,face);
        if (blend==MP6_AO_COVERAGE_NONE) return 0;
        additive=blend==MP6_AO_COVERAGE_ADDITIVE;
        if (additive && (!perspective || !mp6_rt_active())) return 0;
        /* Sumo of Doom-o draws collision sparks before the cars. At a
         * mixed bumper pixel replaying them as foreground can light the
         * covered samples a second time. Keep the original layer order. */
        if (additive && omcurovl==DLL_m653dll && draw->model->layerNo==0 &&
            draw->object->name && mp6_coverage_depth_samples()==4) {
            const char *name=draw->object->name;
            if (!strcmp(name,"flock3") || !strcmp(name,"flock4") ||
                !strcmp(name,"flock5") || !strcmp(name,"grid1")) return 0;
        }
    }
#else
    if (!protect && !mp6_ao_foreground_eligible(draw,face)) return 0;
#endif
    if (mp6AoFoliageCount<MP6_AO_FOLIAGE_MAX) {
        Mp6AoFoliageDraw *saved=&mp6AoFoliage[mp6AoFoliageCount++];
        *saved=(Mp6AoFoliageDraw){*draw,face,batch,batches,Hu3DCameraNo,water,
                                 background || character,unshaded,character,ui,authoredReceiver};
#ifdef _WIN32
        saved->additive=additive;
        saved->colorLayer=colorLayer;
        saved->characterLayer=characterLayer;
        /* The depth sample belongs to the opaque surface below the paint.
         * Keep the paint's own shadow when reconstructing the foreground.
         * Decide now, while the original material and camera are active. */
        if (projected && !protect && !additive && mp6FiniteShadowDraw(draw) && mp6_shadow_native_active()) {
            HSF_MATERIAL *material=draw->object->mesh.material+(face->mat&0xfff);
            saved->layerShadow=mp6ProjectedFallback(draw,material);
        }
        const AuroraGxFogRegisters fog=aurora_gx_draw_fog_registers();
        memcpy(saved->fog,fog.bp,sizeof(saved->fog));
        if ((unsigned)Hu3DCameraNo < HU3D_CAM_MAX &&
            (mp6AoForegroundCaptureCameras & (1u << Hu3DCameraNo))) {
            saved->eraseBeforeId=++mp6AoForegroundCaptureId;
            return (int)saved->eraseBeforeId+1;
        }
#endif
        return 1;
    }
    return 0;
}

static void mp6AoFoliageRememberedDraw(int recorded)
{
#ifdef _WIN32
    /* Values above one carry the eraser slot. Close it after the original
     * draw so the mesh can erase older coverage before replaying its own. */
    if (recorded>1) GX2MarkForegroundCapture((u32)(recorded-1));
#else
    (void)recorded;
#endif
}

static void mp6AoSetLayerAlpha(int enabled)
{
#ifdef _WIN32
    static int enabledBefore;
    if (enabled!=enabledBefore) {
        GX2SetCoverageBlendAlpha(enabled);
        enabledBefore=enabled;
    }
#else
    (void)enabled;
#endif
}

static void mp6AoFoliageMaskState(void)
{
    if (!mp6AoFoliageDrawing) return;
    /* Keep original TEV color AND alpha, UV animation, filtering and cull for
     * ordinary foliage and registered unshaded trunks. Test against final scene depth (read-only attachment,
     * or a private seed on compatibility paths), so foreground actors reject
     * background grass without changing the game's depth buffer. Depth writes
     * MUST stay off. Water and exact sky panels instead need unconditional
     * private alpha coverage: their RGB is intentionally omitted because alpha
     * excludes them from AO. */
    GXSetBlendMode(GX_BM_BLEND,GX_BL_SRCALPHA,GX_BL_INVSRCALPHA,GX_LO_NOOP);
    GXSetColorUpdate(GX_TRUE);
    GXSetAlphaUpdate(mp6AoLayerBlend);
    mp6AoSetLayerAlpha(mp6AoLayerBlend);
    GXSetZMode(!mp6AoOverlayDrawing,GX_LEQUAL,GX_FALSE);
    if (mp6AoColorCoverage != MP6_AO_COVERAGE_NONE) {
        /* Keep the original color and opacity of each visible foreground
         * fragment. The composite can then shade the receiver behind it. */
        const int additive=mp6AoColorCoverage==MP6_AO_COVERAGE_ADDITIVE;
        GXSetBlendMode(GX_BM_BLEND,GX_BL_SRCALPHA,additive ? GX_BL_ONE : GX_BL_INVSRCALPHA,GX_LO_NOOP);
        GXSetAlphaUpdate(!additive);
        return;
    }
    if (mp6AoWaterDrawing || mp6AoBackgroundDrawing) {
        /* mizu3 is a continuous water surface and the exact W01 sky panels
         * are background AO exclusions. Their authored alpha is not a mask:
         * mark the full mesh footprint, still rejected by final opaque scene
         * depth. This only changes the private mask, never the game's draw. */
        GXSetBlendMode(GX_BM_BLEND,GX_BL_ONE,GX_BL_ZERO,GX_LO_NOOP);
        /* The opaque UI surface replaces any earlier foreground at its depth. */
        GXSetColorUpdate(mp6AoAuthoredReceiverDrawing);
        GXSetAlphaUpdate(GX_TRUE);
        GXSetNumTevStages(1);
        GXSetTevOrder(GX_TEVSTAGE0,GX_TEXCOORD_NULL,GX_TEXMAP_NULL,GX_COLOR_NULL);
        GXSetTevColorIn(GX_TEVSTAGE0,GX_CC_ZERO,GX_CC_ZERO,GX_CC_ZERO,GX_CC_ZERO);
        GXSetTevColorOp(GX_TEVSTAGE0,GX_TEV_ADD,GX_TB_ZERO,GX_CS_SCALE_1,GX_TRUE,GX_TEVPREV);
        GXSetTevAlphaIn(GX_TEVSTAGE0,GX_CA_ZERO,GX_CA_ZERO,GX_CA_ZERO,GX_CA_KONST);
        /* This protected UI color still supplies depth for its explicitly
         * authored shadow. Any foreground draw can cover that receiver. */
        GXSetTevKAlphaSel(GX_TEVSTAGE0,mp6AoAuthoredReceiverDrawing ? GX_TEV_KASEL_1_4 : GX_TEV_KASEL_1);
        GXSetTevAlphaOp(GX_TEVSTAGE0,GX_TEV_ADD,GX_TB_ZERO,GX_CS_SCALE_1,GX_TRUE,GX_TEVPREV);
        GXSetAlphaCompare(GX_ALWAYS,0,GX_AOP_AND,GX_ALWAYS,0);
    }
}

static void SetHiliteTexMtx(HU3D_DRAW_OBJ *drawObj);
static void mp6AoFoliageMatrices(HU3D_DRAW_OBJ *draw)
{
    /* Same per-object texture transforms as ObjDraw/Hu3DDrawPost. The old
     * black coverage pass did not need these RGB-only shadow/projector inputs. */
    Mtx normal, invCamera, world, projected;
    GXLoadPosMtxImm(draw->matrix,GX_PNMTX0);
    PSMTXInvXpose(draw->matrix,normal);
    GXLoadNrmMtxImm(normal,0);
    const int nativeShadow=mp6AoLayerShadow || mp6_shadow_receives_raster(Hu3DObjInfoP);
    if (nativeShadow || draw->model->projBit) {
        PSMTXInverse(Hu3DCameraMtx,invCamera);
        PSMTXConcat(invCamera,draw->matrix,world);
        if (nativeShadow) {
            PSMTXConcat(Hu3DShadow->projMtx,Hu3DShadow->lookAtMtx,projected);
            PSMTXConcat(projected,world,projected);
            GXLoadTexMtxImm(projected,GX_TEXMTX9,GX_MTX3x4);
        }
        for (int i=0;i<HU3D_PROJ_MAX;i++) if (draw->model->projBit&(1<<i)) {
            PSMTXConcat(Hu3DProjection[i].projMtx,Hu3DProjection[i].lookAtMtx,projected);
            PSMTXConcat(projected,world,projected);
            GXLoadTexMtxImm(projected,texMtxTbl[i+3],GX_MTX3x4);
        }
    }
    if ((draw->model->attr&HU3D_ATTR_HILITE) || (Hu3DObjInfoP->attr&HU3D_CONST_HILITE))
        SetHiliteTexMtx(draw);
}

/* Character coverage needs geometry only. FaceDraw's material, texture and
 * lighting setup was half the replay's CPU time on the S22+ (2026-10-22).
 * Bind the same vertex layout FaceDraw binds for these display lists
 * and draw them under a constant-alpha TEV; colour writes are off. */
static void mp6AoCoverageFaceDraw(HU3D_DRAW_OBJ *draw, HSF_FACE *face, int batch, int batches)
{
    HSF_OBJECT *o=draw->object;
    HU3D_MODEL *m=draw->model;
    HSF_MATERIAL *mat=&o->mesh.material[face->mat & 0xFFF];
    s16 vtxMode=mat->attrNum==0 ? (mat->vtxMode==5 ? 4 : 0) :
        (s16)(((mat->vtxMode==5) ? 5 : 1) | ((DrawData[batch].flags & 2) ? 2 : 0));
    if (vtxMode!=vtxModeBak) {
        vtxModeBak=vtxMode;
        GXClearVtxDesc();
        GXSetVtxDesc(GX_VA_POS,GX_INDEX16);
        GXSetVtxAttrFmt(GX_VTXFMT0,GX_VA_POS,GX_POS_XYZ,GX_F32,0);
        GXSetArray(GX_VA_POS,mp6_ground_vertices(m,o),sizeof(HuVecF));
        if (vtxMode & 2) {
            GXSetVtxDesc(GX_VA_NBT,GX_DIRECT);
            GXSetVtxAttrFmt(GX_VTXFMT0,GX_VA_NBT,GX_NRM_NBT,GX_S16,8);
        } else {
            GXSetVtxDesc(GX_VA_NRM,GX_INDEX16);
            if (m->hsf->cenvNum==0) {
                GXSetVtxAttrFmt(GX_VTXFMT0,GX_VA_NRM,GX_NRM_XYZ,GX_S8,0);
                GXSetArray(GX_VA_NRM,o->mesh.normal->data,3*sizeof(s8));
            } else {
                GXSetVtxAttrFmt(GX_VTXFMT0,GX_VA_NRM,GX_NRM_XYZ,GX_F32,0);
                GXSetArray(GX_VA_NRM,o->mesh.normal->data,sizeof(HuVecF));
            }
        }
        if (mat->attrNum) {
            GXSetVtxDesc(GX_VA_TEX0,GX_INDEX16);
            GXSetVtxAttrFmt(GX_VTXFMT0,GX_VA_TEX0,GX_TEX_ST,GX_F32,0);
            GXSetArray(GX_VA_TEX0,o->mesh.st->data,sizeof(HuVec2f));
        }
        if (vtxMode & 4) {
            GXSetVtxDesc(GX_VA_CLR0,GX_INDEX16);
            GXSetVtxAttrFmt(GX_VTXFMT0,GX_VA_CLR0,GX_CLR_RGBA,GX_RGBA8,0);
            GXSetArray(GX_VA_CLR0,o->mesh.color->data,sizeof(GXColor));
        }
    }
    GXCallDisplayList((u8 *)DLBufStartP+DrawData[batch].dlOfs,
                      mp6HsfDrawBytes(DrawData,batch,batches));
}

static void mp6AoCoverageState(int character, int camera, unsigned depthSamples)
{
    GXSetNumTexGens(0);
    GXSetNumChans(1);
    GXSetChanCtrl(GX_COLOR0A0,GX_FALSE,GX_SRC_REG,GX_SRC_REG,GX_LIGHT_NULL,GX_DF_NONE,GX_AF_NONE);
    GXSetCullMode(GX_CULL_NONE); /* scene depth still rejects hidden faces */
    mp6AoBackgroundDrawing=1;
    mp6AoFoliageMaskState();
    if (!character) return;
    /* 0.25, not 1: AO depth preparation erases only alpha > 0.5 (water and
     * sky), so characters still occlude the ground around them. */
    GXSetTevKAlphaSel(GX_TEVSTAGE0,GX_TEV_KASEL_1_4);
    if (mp6_rt_active() && !mp6RtContactSilhouette()) {
        /* Match the material replay. Testing behind the visible depth also
         * marked letters in front of players and platforms above them. */
        if (depthSamples==4)
            mp6_coverage_camera(camera,-MP6_MSAA4_SAMPLE_ZERO_X,-MP6_MSAA4_SAMPLE_ZERO_Y);
        if (depthSamples==4 && !mp6_rt_lighting_active()) {
            /* Without direct lighting there is no material tag to fill
             * single-step depth rounding gaps at the same MSAA sample. */
            GXSetZMode(GX_TRUE,GX_LEQUAL,GX_FALSE);
            GX2SetPolygonOffset(-1.0f,0.0f,-1.0f,0.0f,0.0f);
        } else {
            GXSetZMode(GX_TRUE,GX_EQUAL,GX_FALSE);
        }
        return;
    }
    /* Keep the existing screen-space AO silhouette bias. */
    GXSetZMode(GX_TRUE,GX_GEQUAL,GX_FALSE);
    GX2SetPolygonOffset(2.0f,0.5f,2.0f,0.5f,0.0f);
}

static void mp6AoFinishCharacterCoverage(int camera, unsigned depthSamples)
{
    /* The next normal draw can use the default constant alpha without
     * setting it. Leaving the quarter mask here fades Insectiride's tunnel. */
    if (mp6_rt_active()) {
        GXSetTevKAlphaSel(GX_TEVSTAGE0,GX_TEV_KASEL_1);
#ifdef _WIN32
        /* Mole-It! reuses the character blend state for its glowing pipes
         * at night. The 4x AO coverage pass replaces alpha unconditionally.
         * Restore source alpha before drawing the rim over the shoes. */
        if (depthSamples==4 && !mp6_rt_lighting_active() &&
            omcurovl==DLL_m641dll && GWMgNightFGet()==1)
            GXSetBlendMode(GX_BM_BLEND,GX_BL_SRCALPHA,GX_BL_INVSRCALPHA,GX_LO_NOOP);
#endif
        if (depthSamples==4) mp6_coverage_camera(camera,0.0f,0.0f);
    }
    GX2SetPolygonOffset(0.0f,0.0f,0.0f,0.0f,0.0f);
}

/* Reuse only adjacent FaceDraw material/texture cache state. Evaluate these
 * checks before FaceDraw: a material callback may modify its own state, so
 * eligibility must not be inferred after it runs. Unused model/object hook
 * pointers are not callbacks in this direct replay path. */
static HSF_MATERIAL *mp6AoFoliageReuseMaterial(const Mp6AoFoliageDraw *saved)
{
    if (!saved->draw.object || !saved->face) return NULL;
    return &saved->draw.object->mesh.material[saved->face->mat & 0xFFF];
}

static int mp6AoFoliageReuseEligible(const Mp6AoFoliageDraw *saved,
                                     HSF_MATERIAL *material)
{
    HU3D_MODEL *model=saved->draw.model;
    HSF_OBJECT *object=saved->draw.object;
    HSF_CONSTDATA *constData=object ? object->constData : NULL;
    unsigned flags;
    if (!model || !object || !material) return 0;
    flags=object->flags|material->flags;

    /* Keep reuse bounded to ordinary replayed meshes, without callbacks. */
    if (model->attr & HU3D_ATTR_HOOKFUNC) return 0;
    if ((flags & HSF_MATERIAL_MATHOOK) && model->matHook) return 0;
    if (material->refAlpha != 0.0f) return 0;
    if ((model->attr & HU3D_ATTR_HILITE) ||
        (constData && (constData->attr & HU3D_CONST_HILITE)) ||
        (flags & HSF_MATERIAL_HILITE)) return 0;
    if (model->projBit || (model->attr & HU3D_ATTR_TOON_MAP)) return 0;
    if (Hu3DShadowF && shadowNum && constData &&
        (constData->attr & HU3D_CONST_SHADOW_MAP)) return 0;

    if (!object->mesh.attribute) return 1;
    for (int i=0; i<material->attrNum; i++) {
        HSF_ATTRIBUTE *attribute=&object->mesh.attribute[material->attr[i]];
        if (attribute->animWorkP) return 0;
        if (attribute->bitmap && attribute->bitmap->dataFmt==HSF_BMPFMT_CI_IA8)
            return 0;
    }
    /* Oversized bitmaps intentionally remain eligible. FaceDraw invalidates
     * BmpPtrBak for their upload, not the bound texture or materialBak. Its
     * existing same-material fast path already preserves that binding. */
    return 1;
}

static unsigned mp6AoFoliageReuseBatchFlags(const Mp6AoFoliageDraw *saved)
{
    HSF_CONSTDATA *constData=saved->draw.object ? saved->draw.object->constData : NULL;
    if (!constData || !constData->drawData || saved->batch<0) return 0;
    return constData->drawData[saved->batch].flags & 2;
}
#else
#define mp6AoFoliageDrawing 0
#define mp6AoFoliageRemember(draw,face,batch,batches) 0
#define mp6AoFoliageRememberedDraw(recorded) ((void)(recorded))
#define mp6AoFoliageMaskState() ((void)0)
#endif

void mp6_ao_foliage_render(int camera, int enabled)
{
#ifndef MP6_HEADLESS_BUILD
    mp6_rt_foreground_hook_end(camera);
    if (mp6AoFoliageTick!=mp6_tick_count) { mp6AoFoliageCount=0; return; }
    const unsigned cameraBit=(unsigned)camera < HU3D_CAM_MAX ? 1u << camera : 0;
    const int authoredReceiverCamera=(mp6AoProjectedCameras & cameraBit)!=0;
    mp6AoProjectedCameras&=~cameraBit;
    int count=mp6AoFoliageCount, found=0;
    for (int i=0;i<count;i++) if (mp6AoFoliage[i].camera==camera) found++;
#ifdef _WIN32
    unsigned finalCaptureId=0;
    if (mp6AoForegroundCaptureCameras & cameraBit) {
        if (enabled && found) finalCaptureId=++mp6AoForegroundCaptureId;
        GX2FinishForegroundCapture(finalCaptureId);
        mp6AoForegroundCaptureCameras&=~cameraBit;
    }
#endif
    if (enabled && found && mp6_ao_foliage_begin(camera)) {
        u32 savedPoly=totalPolyCnt,savedMat=totalMatCnt,savedTex=totalTexCnt,savedCache=totalTexCacheCnt;
        mp6AoFoliageDrawing=1;
        const unsigned depthSamples=mp6_coverage_depth_samples();
        const int msaaSeed=depthSamples>1;
        int restoreAlpha=GX_TRUE;
#ifdef _WIN32
        /* A later camera can reuse the original EFB alpha for a partial
         * sample. Preserve the incoming write mask across the private AO
         * pass so the hanging chain in Clockwork Castle keeps its width. */
        if (depthSamples==4 && mp6_rt_ao_active() && !mp6_rt_lighting_active())
            restoreAlpha=aurora_gx_alpha_update();
#endif
        Hu3DCameraSet(camera,Hu3DCameraMtx);
        mp6_coverage_camera(camera,0.0f,0.0f);
        HU3D_MODEL *lastModel=NULL;
        HSF_OBJECT *lastObject=NULL;
        const Mp6AoFoliageDraw *previousSaved=NULL;
        HSF_MATERIAL *previousMaterial=NULL;
        unsigned previousBatchFlags=0;
        int previousEligible=0;
#ifdef _WIN32
        const int panelArena=omcurovl==DLL_m601dll && mp6_rt_ao_active() && !mp6_rt_lighting_active();
        const int scoreStars=depthSamples==4 && omcurovl==DLL_m602dll && mp6_rt_active();
        const int slotPaint=depthSamples==4 && omcurovl==DLL_m637dll &&
            mp6_rt_ao_active() && !mp6_rt_lighting_active();
        const int seesawPaint=depthSamples==4 && omcurovl==DLL_m642dll &&
            mp6_rt_ao_active() && !mp6_rt_lighting_active();
        const int keepEdgeAlpha=depthSamples==4 &&
            (omcurovl==DLL_m608dll || omcurovl==DLL_m626dll || omcurovl==DLL_m627dll ||
             omcurovl==DLL_m653dll || omcurovl==DLL_m675dll) &&
            mp6_rt_ao_active() && !mp6_rt_lighting_active();
        const AuroraGxFogRegisters originalFog=aurora_gx_draw_fog_registers();
        AuroraGxFogRegisters currentFog=originalFog;
#endif
        for (int i=0;i<count;i++) {
            Mp6AoFoliageDraw *saved=mp6AoFoliage+i;
            if (saved->camera!=camera) continue;
#ifdef _WIN32
            if (saved->captureId || saved->eraseBeforeId) {
                mp6_fi_capture_model_end();
                lastModel=NULL;
                lastObject=NULL;
                GX2ReplayForegroundCapture(saved->captureId ? saved->captureId : saved->eraseBeforeId);
                if (saved->captureId) continue;
            }
#endif
            HU3D_DRAW_OBJ *draw=&saved->draw;
#ifdef _WIN32
            /* Slot Trot's colored reel shadows are painted into the
             * receiver already. Adding their tint again in the AO mask
             * turns yellow trim blue at partially covered pixels. */
            if (slotPaint && draw->object->name && !strncmp(draw->object->name,"m637_kage_",10)) {
                previousEligible=0;
                continue;
            }
#endif
            HSF_MATERIAL *currentMaterial=mp6AoFoliageReuseMaterial(saved);
            unsigned currentBatchFlags=mp6AoFoliageReuseBatchFlags(saved);
            int currentEligible=mp6AoFoliageReuseEligible(saved,currentMaterial);
            int reuse=previousSaved && previousEligible && currentEligible &&
                draw->model==previousSaved->draw.model &&
                draw->object==previousSaved->draw.object &&
                currentMaterial==previousMaterial &&
                memcmp(&draw[0],&previousSaved->draw,sizeof(HU3D_DRAW_OBJ))==0 &&
                saved->water==previousSaved->water &&
                saved->background==previousSaved->background &&
                saved->unshaded==previousSaved->unshaded &&
                saved->ui==previousSaved->ui &&
                saved->authoredReceiver==previousSaved->authoredReceiver &&
#ifdef _WIN32
                saved->additive==previousSaved->additive &&
                saved->characterLayer==previousSaved->characterLayer &&
                saved->layerShadow==previousSaved->layerShadow &&
#endif
                !saved->character && !previousSaved->character &&
                currentBatchFlags==previousBatchFlags &&
                materialBak==currentMaterial;
            mp6AoWaterDrawing=saved->water;
            mp6AoBackgroundDrawing=saved->background;
            mp6AoAuthoredReceiverDrawing=saved->authoredReceiver;
            mp6AoColorCoverage=MP6_AO_COVERAGE_NONE;
            int colorLayer=0;
#ifdef _WIN32
            /* Jump the Gun draws both teams' cursors without a depth
             * test. Keep the ring's alpha, including its open center,
             * so relighting a tower cannot erase the aiming arrows. */
            mp6AoOverlayDrawing=saved->colorLayer && saved->ui && (draw->model->attr & HU3D_ATTR_ZCMP_OFF);
            colorLayer=saved->colorLayer && !mp6AoOverlayDrawing;
            if (mp6AoOverlayDrawing) mp6AoColorCoverage=MP6_AO_COVERAGE_ALPHA;
            if (saved->characterLayer) {
                mp6AoColorCoverage=MP6_AO_COVERAGE_ALPHA;
                mp6_rt_scene_character_layer(camera,saved->characterLayer);
            }
            mp6AoLayerShadow=saved->layerShadow;
            if (saved->additive) mp6AoColorCoverage=MP6_AO_COVERAGE_ADDITIVE;
#endif
            /* Circuit Maximus adds its flash without testing depth.
             * Keep additive overlays bright even on cameras without
             * a shadow map. The aiming rings still use source alpha. */
            if ((mp6AoOverlayDrawing || authoredReceiverCamera) && saved->ui &&
                !saved->authoredReceiver && !saved->water) {
                const unsigned flags=draw->object->flags|currentMaterial->flags;
                if (flags & HSF_MATERIAL_ADDCOL) mp6AoColorCoverage=MP6_AO_COVERAGE_ADDITIVE;
                else if (!(flags & (HSF_MATERIAL_SRCCOL | HSF_MATERIAL_INVCOL)))
                    mp6AoColorCoverage=MP6_AO_COVERAGE_ALPHA;
            }
            mp6AoLayerBlend=mp6AoColorCoverage==MP6_AO_COVERAGE_ALPHA ||
                (authoredReceiverCamera && mp6AoColorCoverage==MP6_AO_COVERAGE_NONE &&
                 !saved->water && !saved->background && !saved->unshaded);
#ifdef _WIN32
            /* Odd Card Out lights the two halves of each score star
             * independently. A single replay sample must not add a whole
             * half's glow at the seam. Preserve the opacity of the poles
             * and the translucent ground beside the stands in AO too. */
            if (scoreStars && !saved->character) {
                const char *name=draw->object->name;
                if (saved->ui && mp6AoColorCoverage==MP6_AO_COVERAGE_ADDITIVE && name &&
                    (!strcmp(name,"lite1") || !strcmp(name,"lite2"))) {
                    mp6AoColorCoverage=MP6_AO_COVERAGE_ALPHA;
                    mp6AoLayerBlend=1;
                } else if (!mp6_rt_lighting_active() && !saved->additive && !saved->water &&
                           !saved->background && !saved->unshaded) {
                    mp6AoLayerBlend=1;
                }
            }
            /* Cashapult paints translucent stripes on the moving seesaws.
             * Preserve their original contribution at the outer edges. */
            if (seesawPaint && !saved->character && !saved->additive && !saved->water &&
                !saved->background && !saved->unshaded && draw->object->name &&
                !strncmp(draw->object->name,"642seesaw",9)) mp6AoLayerBlend=1;
            /* At a rail, peg, lamp, smoke or shoreline edge the foreground
             * color may cover only one sample. Keep its opacity so AO
             * cannot tint the other samples. Transparent holes still
             * expose the ground. The collision sparks are additive. */
            if (keepEdgeAlpha && !mp6AoLayerBlend && !saved->character && !saved->additive &&
                !saved->water && !saved->background && !saved->unshaded && draw->object->name) {
                const char *name=draw->object->name;
                if ((omcurovl==DLL_m608dll && (!strcmp(name,"woodpla1_all") || !strcmp(name,"woodpla2_all"))) ||
                    (omcurovl==DLL_m626dll && (!strcmp(name,"lanp_a") || !strcmp(name,"lanp_b"))) ||
                    (omcurovl==DLL_m627dll && !strcmp(name,"obs_n_kui")) ||
                    (omcurovl==DLL_m653dll && draw->model->layerNo==0 && !strncmp(name,"flock",5)) ||
                    (omcurovl==DLL_m675dll && (!strcmp(name,"umi") || !strcmp(name,"siba3"))))
                    mp6AoLayerBlend=1;
            }
            /* Smashdance's "glass" mesh is grass. The lit panels and
             * torch halos also carry their own painted color. On the AO
             * pass preserve the original blend only where the texture
             * contributed, leaving holes open to the stone below. */
            if (panelArena && !mp6AoLayerBlend && !saved->character && draw->object->name) {
                const char *name=draw->object->name;
                if (!saved->additive && (!strcmp(name,"glass") ||
                    (currentMaterial && currentMaterial->vtxMode==2 && !strncmp(name,"face",4))))
                    mp6AoLayerBlend=1;
                if (saved->additive && !strcmp(name,"m601_n_akari")) {
                    mp6AoColorCoverage=MP6_AO_COVERAGE_ALPHA;
                    mp6AoLayerBlend=1;
                }
            }
            if (authoredReceiverCamera || saved->additive || (previousSaved && previousSaved->additive)) {
                AuroraGxFogRegisters fragmentFog=originalFog;
                if (authoredReceiverCamera || saved->additive)
                    memcpy(fragmentFog.bp,saved->fog,sizeof(saved->fog));
                if (!aurora_gx_same_draw_fog(&fragmentFog,&currentFog)) {
                    aurora_gx_replay_fog_registers(&fragmentFog);
                    currentFog=fragmentFog;
                }
            }
#endif
            Hu3DObjInfoP=draw->object->constData;
            DLBufStartP=Hu3DObjInfoP->dlBuf;
            DrawData=Hu3DObjInfoP->drawData;
            drawCnt=saved->batch;
            if (!reuse) {
                materialBak=PTR_INVALID;
                for (int t=0;t<8;t++) BmpPtrBak[t]=PTR_INVALID;
                shadingBak=vtxModeBak=-1;
                mp6HsfMatHookSettle();
            }
            if (draw->model!=lastModel || draw->object!=lastObject) {
                int modelId=(int)(draw->model-Hu3DData);
                mp6_fi_capture_auxiliary_begin(modelId,mp6_fi_object_index(modelId,draw->object));
                lastModel=draw->model; lastObject=draw->object;
            }
            mp6AoFoliageMatrices(draw);
            if (previousSaved && previousSaved->character && !saved->character)
                mp6AoFinishCharacterCoverage(camera,depthSamples);
            /* The 4x-MSAA seed uses sample zero, while this private mask is
             * rasterized at the pixel center. On a sloping receiver they differ
             * by up to half a pixel of depth slope. Cover that sampling
             * displacement plus two depth ULPs, without moving geometry or
             * writing depth. Nearer scene geometry still rejects the replay.
             * Only exact registered sky and opaque unshaded trunks receive
             * this tolerance; ordinary transparent foliage does not. */
            const int receiverSampleBias=msaaSeed && !saved->character && !colorLayer && !mp6AoOverlayDrawing &&
                (saved->background || saved->unshaded);
            if (receiverSampleBias) GX2SetPolygonOffset(-2.0f,-0.5f,-2.0f,-0.5f,0.0f);
            if (saved->character || colorLayer) {
                /* Preserve the final EFB under a moving color layer.
                 * Replay only the mesh, never its material hook. */
                if (colorLayer || !previousSaved || !previousSaved->character)
                    mp6AoCoverageState(saved->character,camera,depthSamples);
                mp6AoCoverageFaceDraw(draw,saved->face,saved->batch,saved->batches);
                materialBak=PTR_INVALID;
            } else {
                if (previousSaved && previousSaved->character) shadingBak=vtxModeBak=-1;
                if (reuse) mp6AoFoliageMaskState();
                FaceDraw(draw,saved->face,saved->batches);
            }
            if (receiverSampleBias) GX2SetPolygonOffset(0.0f,0.0f,0.0f,0.0f,0.0f);
            previousSaved=saved;
            previousMaterial=currentMaterial;
            previousBatchFlags=currentBatchFlags;
            previousEligible=currentEligible;
        }
        mp6_fi_capture_model_end();
        mp6HsfReplayFinish();
#ifdef _WIN32
        if (finalCaptureId) GX2ReplayForegroundCapture(finalCaptureId);
#endif
        if (previousSaved && previousSaved->character) mp6AoFinishCharacterCoverage(camera,depthSamples);
        mp6AoFoliageDrawing=0;
        mp6AoWaterDrawing=0;
        mp6AoBackgroundDrawing=0;
        mp6AoAuthoredReceiverDrawing=0;
        mp6AoColorCoverage=MP6_AO_COVERAGE_NONE;
        mp6AoLayerBlend=0;
        mp6AoOverlayDrawing=0;
        mp6AoSetLayerAlpha(0);
#ifdef _WIN32
        mp6AoLayerShadow=0;
        if (!aurora_gx_same_draw_fog(&originalFog,&currentFog))
            aurora_gx_replay_fog_registers(&originalFog);
#endif
        mp6_ao_foliage_end(camera);
        Hu3DCameraSet(camera,Hu3DCameraMtx);
        GXSetColorUpdate(GX_TRUE);
        GXSetAlphaUpdate(restoreAlpha);
        materialBak=PTR_INVALID;
        for (int t=0;t<8;t++) BmpPtrBak[t]=PTR_INVALID;
        totalPolyCnt=savedPoly; totalMatCnt=savedMat; totalTexCnt=savedTex; totalTexCacheCnt=savedCache;
    }
    int kept=0;
    for (int i=0;i<count;i++) if (mp6AoFoliage[i].camera!=camera) mp6AoFoliage[kept++]=mp6AoFoliage[i];
    mp6AoFoliageCount=kept;
#else
    (void)camera; (void)enabled;
#endif
}
