/* Widescreen backdrop and margin helpers (contract in include/mp6_widescreen.h).
 *
 * Every helper registers what it touches (a model's native pos/scale/centre, or
 * a vertex/UV buffer's native snapshot) once, and mp6_widescreen_reapply()
 * re-derives everything from those baselines with the current k each tick, so
 * a live resize never compounds. Registration happens even while widescreen is
 * off, so enabling it later works; k = 1 restores native geometry exactly.
 * Hu3DModelKill drops a model's registrations; entries also check that their
 * HSF owner is still live, because model IDs and arena addresses get reused.
 *
 * Scaling about the visual centre: Hu3DExec scales in local space before the
 * translation, so a model whose geometry is off-centre (Party's pillar centre
 * is (0,500,-750)) would grow away from its middle. The fix folds a position
 * offset into the same Pos/ScaleSet pair:
 *   newPos = oldPos + (1 - k) * scale * centre,  newScale = oldScale * k.
 * The centre comes from mp6_ws_accum_bbox_r, which composes every object's
 * base transform like PGObjCalc (raw min/max are pre-transform). Assumes the
 * model's own top-level transform is unrotated. */
#include "game/hu3d.h"
#include "game/EnvelopeExec.h"
#include "mp6_widescreen.h"
#include "mp6_rt_scene.h"
#include "mp6_savestate.h" /* mp6_widescreen_savestate_rehydrate() */
#include "mp6_gxarray_registry.h" /* grown vertex/ST buffers re-register their real byte size */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static BOOL mp6_ws_model_live(HU3D_MODELID modelId, const HSF_DATA *hsf)
{
    return hsf != NULL && Hu3DData != NULL && modelId >= 0
        && modelId < HU3D_MODEL_MAX && Hu3DData[modelId].hsf == hsf;
}

/* Bounding box through the hierarchy, from the model's origin, composing each
 * node like game/hsfdraw.c's PGObjCalc. Skips cameras and lights and doesn't
 * enter replicas (their min/max slot is a pointer). Runs once per model. */
static void mp6_ws_accum_bbox_r(HSF_OBJECT *object, Mtx parentMtx, HuVecF *bmin, HuVecF *bmax, BOOL *any)
{
    Mtx rotMtx, mtx;
    HSF_TRANSFORM *t;
    u32 i;

    if (object == NULL || object->type == HSF_OBJ_CAMERA || object->type == HSF_OBJ_LIGHT) {
        return;
    }

    t = &object->mesh.base;
    mtxRot(rotMtx, t->rot.x, t->rot.y, t->rot.z);
    PSMTXScale(mtx, t->scale.x, t->scale.y, t->scale.z);
    PSMTXConcat(rotMtx, mtx, mtx);
    mtxTransCat(mtx, t->pos.x, t->pos.y, t->pos.z);
    PSMTXConcat(parentMtx, mtx, mtx); /* mtx: this object's own model-local accumulated transform */

    if (object->type == HSF_OBJ_MESH && object->mesh.vertex != NULL &&
        object->mesh.vertex->data != NULL) {
        /* Retail cull boxes can include earlier objects in the same asset;
         * they are not reliable geometry bounds. Transform actual vertices,
         * not just min/max corners (also incorrect under rotation). This is
         * a registration-time walk, never part of the per-frame reapply. */
        HuVecF *vertices = object->mesh.vertex->data;
        for (s32 vertex = 0; vertex < object->mesh.vertex->count; ++vertex) {
            HuVecF p;
            PSMTXMultVec(mtx, &vertices[vertex], &p);
            if (!*any) {
                *bmin = *bmax = p;
                *any = TRUE;
            }
            if (p.x < bmin->x) bmin->x = p.x;
            if (p.y < bmin->y) bmin->y = p.y;
            if (p.z < bmin->z) bmin->z = p.z;
            if (p.x > bmax->x) bmax->x = p.x;
            if (p.y > bmax->y) bmax->y = p.y;
            if (p.z > bmax->z) bmax->z = p.z;
        }
    }
    if (object->type != HSF_OBJ_REPLICA) {
        for (i = 0; i < object->mesh.childNum; i++) {
            mp6_ws_accum_bbox_r(object->mesh.child[i], mtx, bmin, bmax, any);
        }
    }
}

/* Model-local visual-center lookup shared by both mechanisms. Returns
 * FALSE (center left unset) if the model has no real mesh anywhere in its
 * hierarchy. */
static BOOL mp6_ws_model_center(HSF_DATA *hsf, HuVecF *outCenter)
{
    Mtx identity;
    HuVecF bmin, bmax;
    BOOL any = FALSE;

    if (hsf == NULL || hsf->root == NULL) {
        return FALSE;
    }
    PSMTXIdentity(identity);
    mp6_ws_accum_bbox_r(hsf->root, identity, &bmin, &bmax, &any);
    if (!any) {
        return FALSE;
    }
    outCenter->x = (bmin.x + bmax.x) * 0.5f;
    outCenter->y = (bmin.y + bmax.y) * 0.5f;
    outCenter->z = (bmin.z + bmax.z) * 0.5f;
    return TRUE;
}

/* ---- Model pos/scale registry (CLAMP whole-model treatments) ---- */
typedef enum {
    MP6_WS_MODE_ISO = 0,        /* all three axes -- mp6_widescreen_extrude_model() */
    MP6_WS_MODE_XY,              /* X+Y only -- mp6_widescreen_extrude_model_xy() */
    MP6_WS_MODE_XZ,              /* X+Z only -- mp6_widescreen_extrude_model_xz() (the party floor) */
    MP6_WS_MODE_HORIZONTAL       /* X only -- mp6_widescreen_extrude_model_horizontal() */
} MP6WSExtrudeMode;

typedef struct {
    HU3D_MODELID modelId;
    HSF_DATA *hsf;              /* identity/liveness snapshot -- see file header */
    HuVecF nativePos;
    HuVecF nativeScale;
    HuVecF center;
    MP6WSExtrudeMode mode;
} MP6WSModelEntry;

/* Realistic distinct call sites this project has today: Party (pillar,
 * floor, ring x2 = 4), title (3), file-select (1), mode-select (1 CLAMP +
 * 1 REPEAT, the latter tracked separately below), opening (1) -- 9 total,
 * and normally far fewer than that are simultaneously LIVE (only one scene
 * is ever on-screen at a time). 32 gives comfortable headroom across a
 * long session's worth of scene re-entries before a dead slot is ever
 * needed but unavailable to recycle. */
#define MP6_WS_MODEL_MAX 32
static MP6WSModelEntry g_mp6WsModels[MP6_WS_MODEL_MAX];
static s16 g_mp6WsModelNum = 0;

static MP6WSModelEntry *mp6_ws_model_find(HU3D_MODELID modelId)
{
    s16 i;
    for (i = 0; i < g_mp6WsModelNum; i++) {
        if (g_mp6WsModels[i].modelId == modelId) {
            return &g_mp6WsModels[i];
        }
    }
    return NULL;
}

static MP6WSModelEntry *mp6_ws_model_alloc(void)
{
    s16 i;
    /* Recycle a dead slot first: its OWN modelId's CURRENT Hu3DData[].hsf
     * no longer matches what was live when this slot was registered, i.e.
     * that model instance was killed (or its modelId slot was reused by a
     * different model this registry never touched) -- either way this
     * slot's cached baseline is stale and safe to overwrite, keeping the
     * registry bounded across a long session instead of only ever
     * growing. */
    for (i = 0; i < g_mp6WsModelNum; i++) {
        if (!mp6_ws_model_live(g_mp6WsModels[i].modelId, g_mp6WsModels[i].hsf)) {
            return &g_mp6WsModels[i];
        }
    }
    if (g_mp6WsModelNum < MP6_WS_MODEL_MAX) {
        return &g_mp6WsModels[g_mp6WsModelNum++];
    }
    return NULL; /* exhausted -- see the .h file's own note; not expected
                  * to be hit given this project's real scene count. */
}

static void mp6_ws_apply_model_from_native(MP6WSModelEntry *e, float k)
{
    HuVecF pos = e->nativePos;
    HuVecF scale = e->nativeScale;

    if (k != 1.0f) switch (e->mode) {
        case MP6_WS_MODE_ISO:
            pos.x += (1.0f - k) * scale.x * e->center.x;
            pos.y += (1.0f - k) * scale.y * e->center.y;
            pos.z += (1.0f - k) * scale.z * e->center.z;
            scale.x *= k;
            scale.y *= k;
            scale.z *= k;
            break;
        case MP6_WS_MODE_XY:
            pos.x += (1.0f - k) * scale.x * e->center.x;
            pos.y += (1.0f - k) * scale.y * e->center.y;
            scale.x *= k;
            scale.y *= k;
            break;
        case MP6_WS_MODE_XZ:
            pos.x += (1.0f - k) * scale.x * e->center.x;
            pos.z += (1.0f - k) * scale.z * e->center.z;
            scale.x *= k;
            scale.z *= k;
            break;
        case MP6_WS_MODE_HORIZONTAL:
            pos.x += (1.0f - k) * scale.x * e->center.x;
            scale.x *= k;
            break;
    }
    Hu3DModelPosSet(e->modelId, pos.x, pos.y, pos.z);
    Hu3DModelScaleSet(e->modelId, scale.x, scale.y, scale.z);
}

static void mp6_ws_extrude_generic(HU3D_MODELID modelId, MP6WSExtrudeMode mode)
{
    HSF_DATA *hsf;
    HuVecF center;
    MP6WSModelEntry *e;
    BOOL freshInstance;
    float k;

    if (!Hu3DData || modelId < 0 || modelId >= HU3D_MODEL_MAX) {
        return;
    }
    hsf = Hu3DData[modelId].hsf;
    if (hsf == NULL) {
        return;
    }
    if (!mp6_ws_model_center(hsf, &center)) {
        return;
    }

    e = mp6_ws_model_find(modelId);
    freshInstance = (e == NULL) || (e->hsf != hsf);
    if (e == NULL) {
        e = mp6_ws_model_alloc();
    }
    if (e == NULL) {
        /* Registry exhausted: degrade to a one-shot apply for just this
         * call (once from the model's own current --
         * at this point in every real call site, still native -- pos/
         * scale) so THIS frame is still correct; just not tracked for a
         * later resize. Flagged in the .h file's own doc comment. */
        MP6WSModelEntry tmp;
        tmp.modelId = modelId;
        tmp.hsf = hsf;
        tmp.center = center;
        tmp.mode = mode;
        Hu3DModelPosGet(modelId, &tmp.nativePos);
        Hu3DModelScaleGet(modelId, &tmp.nativeScale);
        mp6_ws_apply_model_from_native(&tmp, mp6_widescreen_scale_factor());
        return;
    }
    if (freshInstance) {
        /* First sight of this (modelId, hsf): pos/scale are still native (every call
                 * site runs right after model creation), so cache them as the baseline. */
        e->modelId = modelId;
        e->hsf = hsf;
        Hu3DModelPosGet(modelId, &e->nativePos);
        Hu3DModelScaleGet(modelId, &e->nativeScale);
    }
    e->center = center; /* pure function of the model's own static mesh data -- safe to refresh */
    e->mode = mode;
    k = mp6_widescreen_scale_factor();
    mp6_ws_apply_model_from_native(e, k);
}

void mp6_widescreen_extrude_model(HU3D_MODELID modelId)
{
    mp6_ws_extrude_generic(modelId, MP6_WS_MODE_ISO);
}

/* X/Y only: file-select's backdrop has real depth, and growing Z pushed
 * sub-objects past the far plane, where ObjCullCheck drops them whole. */
void mp6_widescreen_extrude_model_xy(HU3D_MODELID modelId)
{
    mp6_ws_extrude_generic(modelId, MP6_WS_MODE_XY);
}

/* X/Z only: Party's floor ("yuka") keeps its height, so the play circle and
 * character stands stay registered. */
void mp6_widescreen_extrude_model_xz(HU3D_MODELID modelId)
{
    mp6_ws_extrude_generic(modelId, MP6_WS_MODE_XZ);
}

/* X only: the title collage is one flat composite with no separate
 * background, and isotropic growth zoomed it vertically (Mario's hat
 * clipped). newPos.x = oldPos.x + (1 - k) * scale.x * centre.x,
 * newScale.x = oldScale.x * k; Y and Z untouched. */
void mp6_widescreen_extrude_model_horizontal(HU3D_MODELID modelId)
{
    mp6_ws_extrude_generic(modelId, MP6_WS_MODE_HORIZONTAL);
}

/* ---- REPEAT treatment: scale vertices and UVs together ----
 * For tiling textures (mode-select's ocean): scaling positions and UVs by k
 * about their centres keeps world units per repeat, so more native-size tiles
 * show. The live buffers are rewritten in place (hsfdraw rebinds them every
 * draw) and each object's min/max follows, for culling. The model centre is
 * mapped into each object's local frame through accumulated translation and
 * scale; objects reached through a rotation are skipped rather than guessed. */
typedef struct {
    void *ptr;             /* live target: vb->data, stb->data, or &object->mesh.mesh.min/.max */
    float *native;         /* malloc'd once: pristine (pre-extrude) snapshot, same layout as *ptr */
    s32 count;              /* number of `stride`-sized groups */
    s16 stride;             /* 3 (HuVecF: position/bbox) or 2 (HuVec2f: UV) */
    HuVecF center3;         /* valid when stride == 3 */
    HuVec2f center2;        /* valid when stride == 2 */
    HU3D_MODELID modelId;   /* owner, for the liveness check */
    HSF_DATA *hsf;          /* owner's hsf pointer at registration time */
} MP6WSRepeatEntry;

/* mode-select's ocean ("sea"/"sea1") is the only confirmed REPEAT user
 * today -- 2 sub-objects, each contributing up to 4 entries (a vertex
 * buffer + a min + a max + an ST buffer, some possibly shared/deduped) --
 * comfortably under 32 with headroom for re-entering the scene many times
 * across a session (dead slots are recycled the same way the model
 * registry's are). */
#define MP6_WS_REPEAT_MAX 32
static MP6WSRepeatEntry g_mp6WsRepeat[MP6_WS_REPEAT_MAX];
static s16 g_mp6WsRepeatNum = 0;

typedef struct {
    HuVecF modelCenter;
    HuVec2f stCenter;
    BOOL anySt;
    HU3D_MODELID modelId;
    HSF_DATA *hsf;
} MP6WSRepeatCtx;

/* Match by buffer pointer and by the owning model's HSF still being live. */
static MP6WSRepeatEntry *mp6_ws_repeat_find(void *ptr)
{
    s16 i;
    for (i = 0; i < g_mp6WsRepeatNum; i++) {
        if (g_mp6WsRepeat[i].ptr == ptr && mp6_ws_model_live(g_mp6WsRepeat[i].modelId, g_mp6WsRepeat[i].hsf)) {
            return &g_mp6WsRepeat[i];
        }
    }
    return NULL;
}

static MP6WSRepeatEntry *mp6_ws_repeat_alloc(void)
{
    s16 i;
    for (i = 0; i < g_mp6WsRepeatNum; i++) {
        if (!mp6_ws_model_live(g_mp6WsRepeat[i].modelId, g_mp6WsRepeat[i].hsf)) {
            return &g_mp6WsRepeat[i]; /* recycle a dead slot -- see MP6WSRepeatEntry's own comment */
        }
    }
    if (g_mp6WsRepeatNum < MP6_WS_REPEAT_MAX) {
        return &g_mp6WsRepeat[g_mp6WsRepeatNum++];
    }
    return NULL;
}

static void mp6_ws_repeat_apply(MP6WSRepeatEntry *e, float k)
{
    /* No native snapshot yet (or none restored): leave the geometry as is. */
    if (e->native == NULL || e->count <= 0) {
        return;
    }
    if (k == 1.0f) {
        memcpy(e->ptr, e->native, (size_t)e->count * e->stride * sizeof(float));
        return;
    }
    s32 j;
    if (e->stride == 3) {
        HuVecF *dst = (HuVecF *)e->ptr;
        HuVecF *src = (HuVecF *)e->native;
        for (j = 0; j < e->count; j++) {
            dst[j].x = e->center3.x + k * (src[j].x - e->center3.x);
            dst[j].y = e->center3.y + k * (src[j].y - e->center3.y);
            dst[j].z = e->center3.z + k * (src[j].z - e->center3.z);
        }
    } else {
        HuVec2f *dst = (HuVec2f *)e->ptr;
        HuVec2f *src = (HuVec2f *)e->native;
        for (j = 0; j < e->count; j++) {
            dst[j].x = e->center2.x + k * (src[j].x - e->center2.x);
            dst[j].y = e->center2.y + k * (src[j].y - e->center2.y);
        }
    }
}

/* Register ptr with a fresh native snapshot (once) and apply. */
static void mp6_ws_repeat_register_and_apply(HU3D_MODELID modelId, HSF_DATA *hsf, void *ptr, s32 count, s16 stride,
                                              const HuVecF *center3, const HuVec2f *center2, float k)
{
    MP6WSRepeatEntry *e = mp6_ws_repeat_find(ptr);
    if (e == NULL) {
        size_t bytes = (size_t)count * (size_t)stride * sizeof(float);
        float *native = (float *)malloc(bytes > 0 ? bytes : 1);
        if (native == NULL) {
            return; /* OOM on a tiny alloc -- extremely unlikely; degrade to "not tracked" */
        }
        e = mp6_ws_repeat_alloc();
        if (e == NULL) {
            free(native);
            return; /* registry exhausted -- see MP6WSRepeatEntry's own doc comment */
        }
        if (e->native != NULL && e->count == count && e->stride == stride) {
            free(native); /* recycled slot already has a right-sized buffer -- reuse it */
        } else {
            free(e->native);
            e->native = native;
        }
        memcpy(e->native, ptr, bytes); /* snapshot CURRENT contents -- native, since this is the first touch */
        e->ptr = ptr;
        e->count = count;
        e->stride = stride;
        e->modelId = modelId;
        e->hsf = hsf;
    }
    if (stride == 3) {
        e->center3 = *center3;
    } else {
        e->center2 = *center2;
    }
    mp6_ws_repeat_apply(e, k);
}

static void mp6_ws_repeat_walk_r(HSF_OBJECT *object, HuVecF accumScale, HuVecF accumTrans, BOOL hasRot, MP6WSRepeatCtx *ctx, float k)
{
    HSF_TRANSFORM *t;
    HuVecF newScale, newTrans;
    BOOL newHasRot;
    u32 i;

    if (object == NULL || object->type == HSF_OBJ_CAMERA || object->type == HSF_OBJ_LIGHT) {
        return;
    }
    t = &object->mesh.base;
    newScale.x = accumScale.x * t->scale.x;
    newScale.y = accumScale.y * t->scale.y;
    newScale.z = accumScale.z * t->scale.z;
    newTrans.x = accumTrans.x + accumScale.x * t->pos.x;
    newTrans.y = accumTrans.y + accumScale.y * t->pos.y;
    newTrans.z = accumTrans.z + accumScale.z * t->pos.z;
    newHasRot = hasRot || t->rot.x != 0.0f || t->rot.y != 0.0f || t->rot.z != 0.0f;

    if (object->type == HSF_OBJ_MESH && object->mesh.vertex != NULL
        && !newHasRot && newScale.x != 0.0f && newScale.y != 0.0f && newScale.z != 0.0f) {
        HuVecF objLocalCenter;
        HSF_BUFFER *vb, *stb;

        objLocalCenter.x = (ctx->modelCenter.x - newTrans.x) / newScale.x;
        objLocalCenter.y = (ctx->modelCenter.y - newTrans.y) / newScale.y;
        objLocalCenter.z = (ctx->modelCenter.z - newTrans.z) / newScale.z;

        vb = object->mesh.vertex;
        mp6_ws_repeat_register_and_apply(ctx->modelId, ctx->hsf, vb->data, vb->count, 3, &objLocalCenter, NULL, k);

        /* This object's own authored bbox extends by the identical
         * transform applied to its vertices (a uniform per-axis scale-
         * about-center commutes with an axis-aligned bbox's own corners,
         * so this is exact) -- tracked as two independent 1-element
         * "buffers" (min, max), each object's own fields, never shared
         * with another object, so no dedup is needed for these two. */
        mp6_ws_repeat_register_and_apply(ctx->modelId, ctx->hsf, &object->mesh.mesh.min, 1, 3, &objLocalCenter, NULL, k);
        mp6_ws_repeat_register_and_apply(ctx->modelId, ctx->hsf, &object->mesh.mesh.max, 1, 3, &objLocalCenter, NULL, k);

        if (ctx->anySt) {
            stb = object->mesh.st;
            if (stb != NULL && stb->data != NULL) {
                mp6_ws_repeat_register_and_apply(ctx->modelId, ctx->hsf, stb->data, stb->count, 2, NULL, &ctx->stCenter, k);
            }
        }
    }
    /* A mesh reached through a rotated chain is left untouched above (the
     * `!newHasRot` guard) -- a safe no-op for that one sub-object, not a
     * guess -- see this function's own header comment. */
    if (object->type != HSF_OBJ_REPLICA) {
        for (i = 0; i < object->mesh.childNum; i++) {
            mp6_ws_repeat_walk_r(object->mesh.child[i], newScale, newTrans, newHasRot, ctx, k);
        }
    }
}

void mp6_widescreen_extrude_model_repeat(HU3D_MODELID modelId)
{
    HSF_DATA *hsf;
    HuVecF center;
    HuVec2f stmin, stmax, stcenter;
    s16 i;
    s32 j;
    BOOL anySt = FALSE;
    MP6WSRepeatCtx ctx;
    HuVecF rootScale, rootTrans;
    float k;

    stcenter.x = 0.0f;
    stcenter.y = 0.0f;

    if (!Hu3DData || modelId < 0 || modelId >= HU3D_MODEL_MAX) {
        return;
    }
    hsf = Hu3DData[modelId].hsf;
    if (hsf == NULL) {
        return;
    }
    if (!mp6_ws_model_center(hsf, &center)) {
        return;
    }

    /* UV bbox union across every HSF_OBJ_MESH sub-object's own ST buffer
     * -- UV space has no hierarchy/base-transform concept of its own
     * (texture coordinates are flat 2D data, not scene-graph nodes), so
     * this stays a plain flat union, unlike the position bbox above. */
    for (i = 0; i < hsf->objectNum; i++) {
        HSF_OBJECT *o = &hsf->object[i];
        HSF_BUFFER *st;
        HuVec2f *stData;
        if (o->type != HSF_OBJ_MESH) {
            continue;
        }
        st = o->mesh.st;
        if (st == NULL || st->data == NULL) {
            continue;
        }
        stData = (HuVec2f *)st->data;
        for (j = 0; j < st->count; j++) {
            if (!anySt) {
                stmin = stmax = stData[j];
                anySt = TRUE;
            } else {
                if (stData[j].x < stmin.x) stmin.x = stData[j].x;
                if (stData[j].y < stmin.y) stmin.y = stData[j].y;
                if (stData[j].x > stmax.x) stmax.x = stData[j].x;
                if (stData[j].y > stmax.y) stmax.y = stData[j].y;
            }
        }
    }
    if (anySt) {
        stcenter.x = (stmin.x + stmax.x) * 0.5f;
        stcenter.y = (stmin.y + stmax.y) * 0.5f;
    }

    ctx.modelCenter = center;
    ctx.stCenter = stcenter;
    ctx.anySt = anySt;
    ctx.modelId = modelId;
    ctx.hsf = hsf;

    rootScale.x = rootScale.y = rootScale.z = 1.0f;
    rootTrans.x = rootTrans.y = rootTrans.z = 0.0f;
    k = mp6_widescreen_scale_factor();
    mp6_ws_repeat_walk_r(hsf->root, rootScale, rootTrans, FALSE, &ctx, k);

    /* Matching this engine's own established "mutate live vertex buffer,
     * then invalidate" pattern -- game/EnvelopeExec.c's per-frame skinning
     * write (SetEnvelop) is followed by exactly this same call
     * (game/hsfman.c's per-frame EnvelopeProc dispatch). Cheap and always
     * correct to include here too. mp6_widescreen_reapply()'s own
     * per-frame REPEAT pass (below) calls this again after every
     * registered buffer is re-derived. */
    GXInvalidateVtxCache();
}

/* ---- Selective horizontal extrude ----
 * Grows only the matching direct children of the root about the model centre,
 * by rewriting their vertex buffers: the model's motion owns the objects'
 * transforms, so base.pos/scale writes wouldn't stick. Rotated objects are
 * handled through the full matrix. */
typedef int (*MP6WSNameMatchFn)(const char *name);

#define MP6_WS_COMPONENT_VERTICES 1024
#define MP6_WS_COMPONENT_LIMIT 16
#define MP6_WS_RIGID_LIMIT 8
typedef struct {
    void *ptr;              /* live target: the sub-object's vertex buffer data */
    float *native;          /* malloc'd once: pristine native (x,y,z) snapshot */
    s32 count;
    HuVecF center;           /* shared MODEL-local stretch center (mp6_ws_model_center()'s own hierCenter) */
    Mtx fwdMtx;              /* this object's own native Trans(base.pos)*Rot(base.rot)*Scale(base.scale) */
    Mtx invMtx;              /* cached PSMTXInverse(fwdMtx) */
    HuVecF *liveMin;         /* &object->mesh.mesh.min -- kept in step for culling */
    HuVecF *liveMax;         /* &object->mesh.mesh.max */
    HuVecF nativeMin, nativeMax; /* authored cull bounds, restored at scale 1 */
    HU3D_MODELID modelId;
    HSF_DATA *hsf;
    float outerRadiusSq;    /* optional validated component split in local XZ */
    float marginStart;      /* keep the middle of a finite panorama at native scale */
    u8 rigidPart[MP6_WS_COMPONENT_VERTICES]; /* 0: scale, otherwise rigidCenterX index+1 */
    float rigidCenterX[MP6_WS_RIGID_LIMIT];
    u8 uniform;             /* also scale model-space Y about pivotY (no distortion) */
    float pivotY;
} MP6WSSelectiveEntry;

/* Title's own "grid*"/"hikari" set is 12 vertex buffers this session (see
 * the .patch call site's own per-object census) -- 16 gives headroom for
 * re-entering the title screen many times across a session (dead slots
 * recycled exactly like every other registry in this file). */
#define MP6_WS_SELECTIVE_MAX 16
static MP6WSSelectiveEntry g_mp6WsSelective[MP6_WS_SELECTIVE_MAX];
static s16 g_mp6WsSelectiveNum = 0;

static MP6WSSelectiveEntry *mp6_ws_selective_find(void *ptr)
{
    s16 i;
    for (i = 0; i < g_mp6WsSelectiveNum; i++) {
        if (g_mp6WsSelective[i].ptr == ptr && mp6_ws_model_live(g_mp6WsSelective[i].modelId, g_mp6WsSelective[i].hsf)) {
            return &g_mp6WsSelective[i];
        }
    }
    return NULL;
}

static MP6WSSelectiveEntry *mp6_ws_selective_alloc(void)
{
    s16 i;
    for (i = 0; i < g_mp6WsSelectiveNum; i++) {
        if (!mp6_ws_model_live(g_mp6WsSelective[i].modelId, g_mp6WsSelective[i].hsf)) {
            return &g_mp6WsSelective[i]; /* recycle a dead slot */
        }
    }
    if (g_mp6WsSelectiveNum < MP6_WS_SELECTIVE_MAX) {
        return &g_mp6WsSelective[g_mp6WsSelectiveNum++];
    }
    return NULL;
}

static void mp6_ws_selective_apply(MP6WSSelectiveEntry *e, float k)
{
    /* No native snapshot yet: leave the geometry as is. */
    if (e->native == NULL || e->count <= 0) {
        return;
    }
    if (k == 1.0f) {
        memcpy(e->ptr, e->native, (size_t)e->count * sizeof(HuVecF));
        *e->liveMin = e->nativeMin;
        *e->liveMax = e->nativeMax;
        return;
    }
    HuVecF *dst = (HuVecF *)e->ptr;
    HuVecF *src = (HuVecF *)e->native;
    HuVecF newMin, newMax;
    BOOL any = FALSE;
    s32 j;

    for (j = 0; j < e->count; j++) {
        HuVecF world, grown, back;
        PSMTXMultVec(e->fwdMtx, &src[j], &world);
        grown.x = e->center.x + k * (world.x - e->center.x);
        if (e->marginStart > 0.f) {
            float edge = fmaxf(fabsf(world.x) - e->marginStart, 0.f);
            grown.x = world.x + copysignf(edge, world.x) * (3.f * (k - 1.f));
        }
        if (e->uniform) {
            /* Cover the exact frame edge despite rasterization rounding. */
            float cover = k * 1.01f;
            grown.x = e->center.x + cover * (world.x - e->center.x);
            grown.y = e->pivotY + cover * (world.y - e->pivotY);
        }
        if (j < MP6_WS_COMPONENT_VERTICES && e->rigidPart[j]) {
            float center = e->rigidCenterX[e->rigidPart[j] - 1];
            grown.x = world.x + (k - 1) * (center - e->center.x);
        }
        /* Horizontal-only entries keep vertical framing byte-identical to
         * native; uniform backdrop entries keep their art's proportions. */
        if (!e->uniform) grown.y = world.y;
        grown.z = world.z; /* depth byte-identical to native */
        if (k == 1.0f || (e->outerRadiusSq > 0.0f &&
            src[j].x * src[j].x + src[j].z * src[j].z <= e->outerRadiusSq)) {
            back = src[j]; /* native geometry remains bit-exact */
        } else {
            PSMTXMultVec(e->invMtx, &grown, &back);
        }
        dst[j] = back;
        if (!any) {
            newMin = newMax = back;
            any = TRUE;
        } else {
            if (back.x < newMin.x) newMin.x = back.x;
            if (back.y < newMin.y) newMin.y = back.y;
            if (back.z < newMin.z) newMin.z = back.z;
            if (back.x > newMax.x) newMax.x = back.x;
            if (back.y > newMax.y) newMax.y = back.y;
            if (back.z > newMax.z) newMax.z = back.z;
        }
    }
    if (any) {
        *e->liveMin = newMin;
        *e->liveMax = newMax;
    }
}

static MP6WSSelectiveEntry *mp6_ws_selective_register(HU3D_MODELID modelId,
    HSF_DATA *hsf, HSF_OBJECT *o, HuVecF center, float outerRadiusSq)
{
    MP6WSSelectiveEntry *e = mp6_ws_selective_find(o->mesh.vertex->data);
    if (e) return e; /* Never re-read already widened bounds/vertices. */
    HSF_TRANSFORM *t = &o->mesh.base;
    Mtx rotMtx, scaleMtx, mtx, inverse;
    mtxRot(rotMtx, t->rot.x, t->rot.y, t->rot.z);
    PSMTXScale(scaleMtx, t->scale.x, t->scale.y, t->scale.z);
    PSMTXConcat(rotMtx, scaleMtx, mtx);
    mtxTransCat(mtx, t->pos.x, t->pos.y, t->pos.z);
    if (!PSMTXInverse(mtx, inverse)) return NULL;
    size_t bytes = (size_t)o->mesh.vertex->count * sizeof(HuVecF);
    float *native = malloc(bytes);
    if (!native) return NULL;
    e = mp6_ws_selective_alloc();
    if (!e) { free(native); return NULL; }
    free(e->native);
    memset(e, 0, sizeof(*e));
    memcpy(native, o->mesh.vertex->data, bytes);
    e->native = native;
    e->ptr = o->mesh.vertex->data;
    e->count = o->mesh.vertex->count;
    e->center = center;
    e->modelId = modelId;
    e->hsf = hsf;
    e->liveMin = &o->mesh.mesh.min;
    e->liveMax = &o->mesh.mesh.max;
    e->outerRadiusSq = outerRadiusSq;
    e->nativeMin = o->mesh.mesh.min;
    e->nativeMax = o->mesh.mesh.max;
    PSMTXCopy(mtx, e->fwdMtx);
    PSMTXCopy(inverse, e->invMtx);
    return e;
}

void mp6_widescreen_extrude_model_selective_horizontal(int16_t modelId, MP6WSNameMatchFn match)
{
    HSF_DATA *hsf;
    HuVecF center;
    s16 i;
    float k;

    if (!Hu3DData || modelId < 0 || modelId >= HU3D_MODEL_MAX || match == NULL) {
        return;
    }
    hsf = Hu3DData[modelId].hsf;
    if (hsf == NULL) {
        return;
    }
    if (!mp6_ws_model_center(hsf, &center)) {
        return;
    }
    k = mp6_widescreen_scale_factor();
    for (i = 0; i < hsf->objectNum; i++) {
        HSF_OBJECT *o = &hsf->object[i];
        MP6WSSelectiveEntry *e;

        if (o->type != HSF_OBJ_MESH || o->name == NULL || !match(o->name)) {
            continue;
        }
        if (o->mesh.vertex == NULL || o->mesh.vertex->data == NULL || o->mesh.vertex->count <= 0) {
            continue;
        }
        e = mp6_ws_selective_register(modelId, hsf, o, center, 0.0f);
        if (e == NULL) {
            continue; /* registry exhausted -- degrade to "not tracked", same graceful path every other registry here uses */
        }
        mp6_ws_selective_apply(e, k);
    }
    GXInvalidateVtxCache();
}

/* The center pair ends at X = +/-3836. Leave the painted moon, islands,
 * and the rest of the playable view alone. Adjacent panels get the same
 * piecewise transform at every shared vertex, including the lower haze. */
void mp6_widescreen_extend_bay_horizon(int16_t modelId)
{
    if (!Hu3DData || (unsigned)modelId >= HU3D_MODEL_MAX) return;
    HSF_DATA *hsf = Hu3DData[modelId].hsf;
    if (!hsf) return;
    for (int i = 0; i < hsf->objectNum; ++i) {
        HSF_OBJECT *o = &hsf->object[i];
        const char *name = o->name;
        if (o->type != HSF_OBJ_MESH || !name || !o->mesh.vertex ||
            !o->mesh.vertex->data || o->mesh.vertex->count <= 0) continue;
        if (!strncmp(name, "bgdaylight", 10)) name += 10;
        else if (!strncmp(name, "bgnight", 7)) name += 7;
        else if (!strncmp(name, "bgdk", 4) || !strncmp(name, "bgnk", 4)) name += 4;
        else continue;
        if (!*name || name[1] || !strchr("123678", *name)) continue;
        MP6WSSelectiveEntry *e = mp6_ws_selective_register(modelId, hsf, o, (HuVecF){0}, 0.f);
        if (e) {
            e->marginStart = 4000.f;
            mp6_ws_selective_apply(e, mp6_widescreen_scale_factor());
        }
    }
    GXInvalidateVtxCache();
}

void mp6_widescreen_scale_backdrop(int16_t modelId, const char *objName, int anchor)
{
    HSF_DATA *hsf;
    HuVecF center;
    s16 i;

    if (!Hu3DData || modelId < 0 || modelId >= HU3D_MODEL_MAX || objName == NULL) {
        return;
    }
    hsf = Hu3DData[modelId].hsf;
    if (hsf == NULL || !mp6_ws_model_center(hsf, &center)) {
        return;
    }
    for (i = 0; i < hsf->objectNum; i++) {
        HSF_OBJECT *o = &hsf->object[i];
        MP6WSSelectiveEntry *e;
        float low = 0.0f, high = 0.0f, left = 0.0f, right = 0.0f;
        s32 j;

        if (o->type != HSF_OBJ_MESH || o->name == NULL || strcmp(o->name, objName) != 0 ||
            o->mesh.vertex == NULL || o->mesh.vertex->data == NULL || o->mesh.vertex->count <= 0) {
            continue;
        }
        e = mp6_ws_selective_register(modelId, hsf, o, center, 0.0f);
        if (e == NULL || e->native == NULL) {
            return;
        }
        if (!e->uniform) {
            /* The pivot comes from the native snapshot, never widened data. */
            for (j = 0; j < e->count; j++) {
                HuVecF world;
                PSMTXMultVec(e->fwdMtx, &((HuVecF *)e->native)[j], &world);
                if (j == 0 || world.y < low) low = world.y;
                if (j == 0 || world.y > high) high = world.y;
                if (j == 0 || world.x < left) left = world.x;
                if (j == 0 || world.x > right) right = world.x;
            }
            e->uniform = 1;
            e->center.x = (left + right) * 0.5f;
            e->pivotY = anchor < 0 ? low : anchor > 0 ? high : (low + high) * 0.5f;
        }
        mp6_ws_selective_apply(e, mp6_widescreen_scale_factor());
        GXInvalidateVtxCache();
        return;
    }
}

/* ---- Selective reposition: move rest X only ----
 * Writes mesh.base.pos.x, never curr or vertices: Hu3DMotionExec resets curr
 * from base each frame for channels without keys, so each object's own drift
 * animation survives. Mode-select's clouds and stars stay on their day/night
 * side of the widening split. */
typedef struct {
    HSF_OBJECT *obj;         /* direct pointer into hsf->object[] -- stable for the model instance's lifetime */
    float nativeBaseX;        /* cached native base.pos.x, read once at first registration */
    float centerX;             /* cached native shared model center x (mp6_ws_model_center()'s own x), read once */
    float bias;                /* extra multiplier on the (k-1) term below, see mp6_ws_reposition_apply();
                                 * always refreshed (not just on freshInstance), same as modelId/hsf above -- lets
                                 * two different callers (matching disjoint name sets) push their own matched
                                 * objects by different amounts through the identical mechanism/registry. */
    float clampMinX;           /* hard lower bound on the repositioned base.pos.x, applied AFTER the
                                 * formula in mp6_ws_reposition_apply(). MP6_WS_NO_CLAMP disables it, which is
                                 * what an unclamped caller passes -- see mp6_ws_reposition_apply(). */
    HU3D_MODELID modelId;
    HSF_DATA *hsf;
} MP6WSRepositionEntry;

/* Sentinel "no clamp": far enough below any real world x that the clamp
 * branch can never fire, so a caller that does not opt in behaves exactly as
 * it did before this clamp existed. */
#define MP6_WS_NO_CLAMP (-1.0e30f)

/* Mode-select's own "cloud1".."cloud6"/"star1".."star7" is 13 objects;
 * Tally Me Banana's framing fronds and their shadows are 18. 32 keeps
 * headroom for re-entry, matching this file's sizing rationale. */
#define MP6_WS_REPOSITION_MAX 32
static MP6WSRepositionEntry g_mp6WsReposition[MP6_WS_REPOSITION_MAX];
static s16 g_mp6WsRepositionNum = 0;

static MP6WSRepositionEntry *mp6_ws_reposition_find(HSF_OBJECT *obj)
{
    s16 i;
    for (i = 0; i < g_mp6WsRepositionNum; i++) {
        if (g_mp6WsReposition[i].obj == obj && mp6_ws_model_live(g_mp6WsReposition[i].modelId, g_mp6WsReposition[i].hsf)) {
            return &g_mp6WsReposition[i];
        }
    }
    return NULL;
}

static MP6WSRepositionEntry *mp6_ws_reposition_alloc(void)
{
    s16 i;
    for (i = 0; i < g_mp6WsRepositionNum; i++) {
        if (!mp6_ws_model_live(g_mp6WsReposition[i].modelId, g_mp6WsReposition[i].hsf)) {
            return &g_mp6WsReposition[i]; /* recycle a dead slot */
        }
    }
    if (g_mp6WsRepositionNum < MP6_WS_REPOSITION_MAX) {
        return &g_mp6WsReposition[g_mp6WsRepositionNum++];
    }
    return NULL;
}

static void mp6_ws_reposition_apply(MP6WSRepositionEntry *e, float k)
{
    /* Recomputed from the native baseline every tick:
         * x = native + bias * (k - 1) * (native - centerX); exactly native at k = 1. */
    e->obj->mesh.base.pos.x = k == 1.0f ? e->nativeBaseX
        : e->nativeBaseX + e->bias * (k - 1.0f) * (e->nativeBaseX - e->centerX);

    /* Objects near the divide barely move under any bias, so a day-side floor
         * pushes them across (only when k > 1). */
    if (k > 1.0f && e->obj->mesh.base.pos.x < e->clampMinX) {
        e->obj->mesh.base.pos.x = e->clampMinX;
    }
}

static void mp6_ws_reposition_x_impl(int16_t modelId, MP6WSNameMatchFn match, float bias, float centerX, float clampMinX)
{
    HSF_DATA *hsf;
    s16 i;
    float k;

    if (!Hu3DData || modelId < 0 || modelId >= HU3D_MODEL_MAX || match == NULL) {
        return;
    }
    hsf = Hu3DData[modelId].hsf;
    if (hsf == NULL) {
        return;
    }
    k = mp6_widescreen_scale_factor();
    for (i = 0; i < hsf->objectNum; i++) {
        HSF_OBJECT *o = &hsf->object[i];
        MP6WSRepositionEntry *e;
        BOOL freshInstance;

        if (o->type != HSF_OBJ_MESH || o->name == NULL || !match(o->name)) {
            continue;
        }
        e = mp6_ws_reposition_find(o);
        freshInstance = (e == NULL) || (e->hsf != hsf);
        if (e == NULL) {
            e = mp6_ws_reposition_alloc();
        }
        if (e == NULL) {
            continue; /* registry exhausted -- degrade to "not tracked", same graceful path every other registry here uses */
        }
        e->modelId = modelId;
        e->hsf = hsf;
        e->obj = o;
        e->bias = bias; /* always refreshed (not just on freshInstance), same as modelId/hsf above */
        e->clampMinX = clampMinX; /* same "always refreshed" rule as bias above */
        if (freshInstance) {
            /* Native baseline, read once: this object's own REST x position,
             * genuinely native -- matching every other mechanism's own
             * "cache the native baseline once, at first registration" rule.
             * `centerX` is the caller's: one snapshot per model, passed to
             * every call, since earlier calls move objects. */
            e->nativeBaseX = o->mesh.base.pos.x;
            e->centerX = centerX;
        }
        mp6_ws_reposition_apply(e, k);
    }
}

void mp6_widescreen_extrude_model_selective_reposition_x(int16_t modelId, MP6WSNameMatchFn match, float bias, float centerX)
{
    mp6_ws_reposition_x_impl(modelId, match, bias, centerX, MP6_WS_NO_CLAMP);
}

/* Identical mechanism, plus a hard day-side floor on the resulting
 * base.pos.x -- see mp6_ws_reposition_apply()'s own clamp comment for why a
 * clamp (not a larger bias) is what moves a divide-straddling object. */
void mp6_widescreen_extrude_model_reposition_x_clamped(int16_t modelId, MP6WSNameMatchFn match, float bias, float centerX, float clampMinX)
{
    mp6_ws_reposition_x_impl(modelId, match, bias, centerX, clampMinX);
}

/* ---- Border-only (9-slice) extend of a CLAMP grid ----
 * Only vertices on the object's own min/max X or Z move outward by k, each
 * axis independently; interior vertices and all UVs stay native, so Party's
 * floor tiles and play circle keep their size. */
typedef struct {
    void *ptr;
    float *native;         /* malloc'd once: pristine native (x,y,z) snapshot */
    s32 count;
    HuVecF nativeMin;        /* this object's own native mesh.min, cached once */
    HuVecF nativeMax;        /* this object's own native mesh.max, cached once */
    HuVecF localCenter;      /* (nativeMin+nativeMax)*0.5 -- this object's own pivot */
    HuVecF *liveMin;
    HuVecF *liveMax;
    HU3D_MODELID modelId;
    HSF_DATA *hsf;
} MP6WSBorderEntry;

/* This project has exactly one confirmed border-extend user ("yuka") --
 * 4 gives headroom for re-entering Party Mode many times in a session
 * without ever needing to recycle a slot still actually live. */
#define MP6_WS_BORDER_MAX 4
static MP6WSBorderEntry g_mp6WsBorder[MP6_WS_BORDER_MAX];
static s16 g_mp6WsBorderNum = 0;

static MP6WSBorderEntry *mp6_ws_border_find(void *ptr)
{
    s16 i;
    for (i = 0; i < g_mp6WsBorderNum; i++) {
        if (g_mp6WsBorder[i].ptr == ptr && mp6_ws_model_live(g_mp6WsBorder[i].modelId, g_mp6WsBorder[i].hsf)) {
            return &g_mp6WsBorder[i];
        }
    }
    return NULL;
}

static MP6WSBorderEntry *mp6_ws_border_alloc(void)
{
    s16 i;
    for (i = 0; i < g_mp6WsBorderNum; i++) {
        if (!mp6_ws_model_live(g_mp6WsBorder[i].modelId, g_mp6WsBorder[i].hsf)) {
            return &g_mp6WsBorder[i]; /* recycle a dead slot */
        }
    }
    if (g_mp6WsBorderNum < MP6_WS_BORDER_MAX) {
        return &g_mp6WsBorder[g_mp6WsBorderNum++];
    }
    return NULL;
}

static void mp6_ws_border_apply(MP6WSBorderEntry *e, float k)
{
    /* No native snapshot yet: leave the geometry as is. */
    if (e->native == NULL || e->count <= 0) {
        return;
    }
    if (k == 1.0f) {
        memcpy(e->ptr, e->native, (size_t)e->count * sizeof(HuVecF));
        *e->liveMin = e->nativeMin;
        *e->liveMax = e->nativeMax;
        return;
    }
    HuVecF *dst = (HuVecF *)e->ptr;
    HuVecF *src = (HuVecF *)e->native;
    const float eps = 0.01f;
    s32 j;

    for (j = 0; j < e->count; j++) {
        BOOL atMinX = (src[j].x - e->nativeMin.x < eps) && (src[j].x - e->nativeMin.x > -eps);
        BOOL atMaxX = (src[j].x - e->nativeMax.x < eps) && (src[j].x - e->nativeMax.x > -eps);
        BOOL atMinZ = (src[j].z - e->nativeMin.z < eps) && (src[j].z - e->nativeMin.z > -eps);
        BOOL atMaxZ = (src[j].z - e->nativeMax.z < eps) && (src[j].z - e->nativeMax.z > -eps);
        dst[j].x = (atMinX || atMaxX) ? (e->localCenter.x + k * (src[j].x - e->localCenter.x)) : src[j].x;
        dst[j].y = src[j].y; /* never touched -- this floor's own Y-extent is ~0 */
        dst[j].z = (atMinZ || atMaxZ) ? (e->localCenter.z + k * (src[j].z - e->localCenter.z)) : src[j].z;
    }
    e->liveMin->x = e->localCenter.x + k * (e->nativeMin.x - e->localCenter.x);
    e->liveMin->z = e->localCenter.z + k * (e->nativeMin.z - e->localCenter.z);
    e->liveMax->x = e->localCenter.x + k * (e->nativeMax.x - e->localCenter.x);
    e->liveMax->z = e->localCenter.z + k * (e->nativeMax.z - e->localCenter.z);
}

void mp6_widescreen_extrude_model_border_xz(int16_t modelId, const char *objName)
{
    HSF_DATA *hsf;
    s16 i;
    float k;

    if (!Hu3DData || modelId < 0 || modelId >= HU3D_MODEL_MAX || objName == NULL) {
        return;
    }
    hsf = Hu3DData[modelId].hsf;
    if (hsf == NULL) {
        return;
    }
    k = mp6_widescreen_scale_factor();
    for (i = 0; i < hsf->objectNum; i++) {
        HSF_OBJECT *o = &hsf->object[i];
        MP6WSBorderEntry *e;
        BOOL freshInstance;

        if (o->type != HSF_OBJ_MESH || o->name == NULL || strcmp(o->name, objName) != 0) {
            continue;
        }
        if (o->mesh.vertex == NULL || o->mesh.vertex->data == NULL || o->mesh.vertex->count <= 0) {
            return;
        }
        e = mp6_ws_border_find(o->mesh.vertex->data);
        freshInstance = (e == NULL) || (e->hsf != hsf);
        if (e == NULL) {
            e = mp6_ws_border_alloc();
        }
        if (e == NULL) {
            return; /* registry exhausted -- degrade to "not tracked" */
        }
        e->modelId = modelId;
        e->hsf = hsf;
        e->liveMin = &o->mesh.mesh.min;
        e->liveMax = &o->mesh.mesh.max;
        if (freshInstance) {
            size_t bytes = (size_t)o->mesh.vertex->count * sizeof(HuVecF);
            float *native = (float *)malloc(bytes);
            if (native == NULL) {
                return; /* OOM on a tiny alloc -- extremely unlikely; degrade to "not tracked" */
            }
            free(e->native);
            e->native = native;
            memcpy(e->native, o->mesh.vertex->data, bytes);
            e->ptr = o->mesh.vertex->data;
            e->count = o->mesh.vertex->count;
            e->nativeMin = o->mesh.mesh.min;
            e->nativeMax = o->mesh.mesh.max;
            e->localCenter.x = (e->nativeMin.x + e->nativeMax.x) * 0.5f;
            e->localCenter.y = (e->nativeMin.y + e->nativeMax.y) * 0.5f;
            e->localCenter.z = (e->nativeMin.z + e->nativeMax.z) * 0.5f;
        }
        mp6_ws_border_apply(e, k);
        GXInvalidateVtxCache();
        return; /* objName matches at most one object per model in every real call site */
    }
    /* not found -- silently no-op, matching every other mechanism's graceful degradation */
}

/* ---- Split-separate ----
 * Halves of a symmetric frame translate apart by halfWidth * (k - 1); nothing
 * scales, so no position compensation is needed and the model transform is
 * never written. */
typedef struct {
    void *ptr;
    float *native;          /* malloc'd once: pristine native (x,y,z) snapshot */
    s32 count;
    float localCenterX;     /* (nativeMin.x+nativeMax.x)*0.5 -- this object's own split line */
    float halfWidth;         /* (nativeMax.x-nativeMin.x)*0.5 -- native half-extent, the translate unit */
    HuVecF nativeMin;
    HuVecF nativeMax;
    HuVecF *liveMin;
    HuVecF *liveMax;
    HU3D_MODELID modelId;
    HSF_DATA *hsf;
} MP6WSSplitEntry;

/* One user (the battle results clouds); dead slots are recycled, so 4 is
 * headroom for re-entering the scene. */
#define MP6_WS_SPLIT_MAX 4
static MP6WSSplitEntry g_mp6WsSplit[MP6_WS_SPLIT_MAX];
static s16 g_mp6WsSplitNum = 0;

static MP6WSSplitEntry *mp6_ws_split_find(void *ptr)
{
    s16 i;
    for (i = 0; i < g_mp6WsSplitNum; i++) {
        if (g_mp6WsSplit[i].ptr == ptr && mp6_ws_model_live(g_mp6WsSplit[i].modelId, g_mp6WsSplit[i].hsf)) {
            return &g_mp6WsSplit[i];
        }
    }
    return NULL;
}

static MP6WSSplitEntry *mp6_ws_split_alloc(void)
{
    s16 i;
    for (i = 0; i < g_mp6WsSplitNum; i++) {
        if (!mp6_ws_model_live(g_mp6WsSplit[i].modelId, g_mp6WsSplit[i].hsf)) {
            return &g_mp6WsSplit[i]; /* recycle a dead slot */
        }
    }
    if (g_mp6WsSplitNum < MP6_WS_SPLIT_MAX) {
        return &g_mp6WsSplit[g_mp6WsSplitNum++];
    }
    return NULL;
}

static void mp6_ws_split_apply(MP6WSSplitEntry *e, float k)
{
    /* No native snapshot yet: leave the geometry as is. */
    if (e->native == NULL || e->count <= 0) {
        return;
    }
    if (k == 1.0f) {
        memcpy(e->ptr, e->native, (size_t)e->count * sizeof(HuVecF));
        *e->liveMin = e->nativeMin;
        *e->liveMax = e->nativeMax;
        return;
    }
    HuVecF *dst = (HuVecF *)e->ptr;
    HuVecF *src = (HuVecF *)e->native;
    float delta = e->halfWidth * (k - 1.0f);
    s32 j;

    for (j = 0; j < e->count; j++) {
        dst[j] = src[j];
        dst[j].x += (src[j].x < e->localCenterX) ? -delta : delta;
    }
    *e->liveMin = e->nativeMin;
    *e->liveMax = e->nativeMax;
    e->liveMin->x -= delta;
    e->liveMax->x += delta;
}

static void mp6_ws_split_separate_x_impl(int16_t modelId, const char *objName)
{
    HSF_DATA *hsf;
    s16 i;
    float k;

    if (!Hu3DData || modelId < 0 || modelId >= HU3D_MODEL_MAX) {
        return;
    }
    hsf = Hu3DData[modelId].hsf;
    if (hsf == NULL) {
        return;
    }
    k = mp6_widescreen_scale_factor();
    for (i = 0; i < hsf->objectNum; i++) {
        HSF_OBJECT *o = &hsf->object[i];
        MP6WSSplitEntry *e;
        BOOL freshInstance;

        if (o->type != HSF_OBJ_MESH) {
            continue;
        }
        if (objName != NULL && (o->name == NULL || strcmp(o->name, objName) != 0)) {
            continue;
        }
        if (o->mesh.vertex == NULL || o->mesh.vertex->data == NULL || o->mesh.vertex->count <= 0) {
            continue;
        }
        e = mp6_ws_split_find(o->mesh.vertex->data);
        freshInstance = (e == NULL) || (e->hsf != hsf);
        if (e == NULL) {
            e = mp6_ws_split_alloc();
        }
        if (e == NULL) {
            continue; /* registry exhausted -- degrade to "not tracked", same graceful path every other registry here uses */
        }
        e->modelId = modelId;
        e->hsf = hsf;
        e->liveMin = &o->mesh.mesh.min;
        e->liveMax = &o->mesh.mesh.max;
        if (freshInstance) {
            size_t bytes = (size_t)o->mesh.vertex->count * sizeof(HuVecF);
            float *native = (float *)malloc(bytes);
            if (native == NULL) {
                continue; /* OOM on a tiny alloc -- extremely unlikely; degrade to "not tracked" */
            }
            free(e->native);
            e->native = native;
            memcpy(e->native, o->mesh.vertex->data, bytes);
            e->ptr = o->mesh.vertex->data;
            e->count = o->mesh.vertex->count;
            e->nativeMin = o->mesh.mesh.min;
            e->nativeMax = o->mesh.mesh.max;
            e->localCenterX = (e->nativeMin.x + e->nativeMax.x) * 0.5f;
            e->halfWidth = (e->nativeMax.x - e->nativeMin.x) * 0.5f;
        }
        mp6_ws_split_apply(e, k);
    }
    GXInvalidateVtxCache();
}

void mp6_widescreen_split_separate_x(int16_t modelId)
{
    mp6_ws_split_separate_x_impl(modelId, NULL);
}

void mp6_widescreen_split_object_x(int16_t modelId, const char *objName)
{
    if (objName != NULL) {
        mp6_ws_split_separate_x_impl(modelId, objName);
    }
}

/* ---- Floor border fill on a separate, non-shadow-receiving duplicate ----
 * GX_TG_POS shadows project onto the same vertices border_xz moves, so the
 * mushroom-house and fence shadows would stretch across the margin. A second
 * instance of the floor asset (Hu3DModelCreateData always allocates fresh
 * data) gets the border extension and no shadow map; the original stays the
 * only receiver with native geometry. Shadows that would fall in the margin
 * are absent rather than distorted. */
#define MP6_WS_FLOOR_DUP_Y_BIAS (-2.0f)

/* The duplicate's stretched outer cells sample measured shadow-free bands of
 * the floor texture, so the margins continue the stripes instead of smearing
 * baked shadow blobs. Validated against the exact "yuka" layout (25 verts,
 * 16 quads, 64 STs); anything else is refused. */
#define MP6_WS_FLOOR_ST_EDGE_INSET 0.105f /* clean edge-column runs: texels 0..31 / 228..255 (blob max col 227) */
#define MP6_WS_FLOOR_ST_PIN_T      0.9f   /* texture row 229.5: shadow-free full-width, below the circle decal */

/* Defined in the natural-extension section below; shared here for the
 * same refuse-don't-guess discipline and the same tolerant float compare. */
static void mp6_ws_extend_refuse(const char *objName, const char *why);
static BOOL mp6_ws_pillar_near(float a, float b, float eps);

static void mp6_ws_floor_dup_clean_sts(HU3D_MODELID dupId, const char *objName)
{
    HSF_DATA *hsf = Hu3DData[dupId].hsf;
    HSF_OBJECT *o = NULL;
    HuVecF *verts;
    HuVec2f *sts;
    HSF_FACE *faces;
    float halfX, halfZ;
    BOOL seen[64];
    s16 i, c;

    if (hsf == NULL) {
        return;
    }
    for (i = 0; i < hsf->objectNum; i++) {
        HSF_OBJECT *cand = &hsf->object[i];
        if (cand->type == HSF_OBJ_MESH && cand->name != NULL && strcmp(cand->name, objName) == 0) {
            o = cand;
            break;
        }
    }
    if (o == NULL || o->mesh.vertex == NULL || o->mesh.vertex->data == NULL
        || o->mesh.st == NULL || o->mesh.st->data == NULL
        || o->mesh.face == NULL || o->mesh.face->data == NULL) {
        mp6_ws_extend_refuse(objName, "floor dup: missing buffers");
        return;
    }
    /* These clean bands were measured on the Party floor only. Minigame
     * Mode's ys80_floor has different artwork and must retain its own UVs. */
    if (o->mesh.attribute == NULL || o->mesh.attribute->bitmap == NULL
        || o->mesh.attribute->bitmap->name == NULL
        || strcmp(o->mesh.attribute->bitmap->name, "ys77_floor") != 0) {
        return;
    }
    verts = (HuVecF *)o->mesh.vertex->data;
    sts = (HuVec2f *)o->mesh.st->data;
    faces = (HSF_FACE *)o->mesh.face->data;
    /* The measured layout, refused otherwise: 5x5 grid = 25 verts on the
     * exact {0, +-half/2, +-half} lattice in x and z, 16 QUAD cells, 64
     * per-loop STs indexed bijectively. */
    if (o->mesh.vertex->count != 25 || o->mesh.face->count != 16 || o->mesh.st->count != 64) {
        mp6_ws_extend_refuse(objName, "floor dup: not the 25/16/64 grid layout");
        return;
    }
    halfX = o->mesh.mesh.max.x;
    halfZ = o->mesh.mesh.max.z;
    if (!mp6_ws_pillar_near(o->mesh.mesh.min.x, -halfX, 0.01f)
        || !mp6_ws_pillar_near(o->mesh.mesh.min.z, -halfZ, 0.01f)
        || halfX <= 0.0f || halfZ <= 0.0f) {
        mp6_ws_extend_refuse(objName, "floor dup: box not symmetric");
        return;
    }
    for (i = 0; i < 25; i++) {
        float ax = verts[i].x < 0.0f ? -verts[i].x : verts[i].x;
        float az = verts[i].z < 0.0f ? -verts[i].z : verts[i].z;
        if (!(mp6_ws_pillar_near(ax, 0.0f, 0.01f) || mp6_ws_pillar_near(ax, halfX * 0.5f, 0.01f)
              || mp6_ws_pillar_near(ax, halfX, 0.01f))
            || !(mp6_ws_pillar_near(az, 0.0f, 0.01f) || mp6_ws_pillar_near(az, halfZ * 0.5f, 0.01f)
                 || mp6_ws_pillar_near(az, halfZ, 0.01f))) {
            mp6_ws_extend_refuse(objName, "floor dup: vert off the 5x5 lattice");
            return;
        }
    }
    memset(seen, 0, sizeof(seen));
    for (i = 0; i < 16; i++) {
        if ((u16)(faces[i].typeSrc & HSF_FACE_MASK) != (u16)HSF_FACE_QUAD) {
            mp6_ws_extend_refuse(objName, "floor dup: non-QUAD cell");
            return;
        }
        for (c = 0; c < 4; c++) {
            s16 st = faces[i].index[c].st;
            if (st < 0 || st >= 64 || seen[st]) {
                mp6_ws_extend_refuse(objName, "floor dup: ST indexing not bijective");
                return;
            }
            seen[st] = TRUE;
        }
    }
    /* All checks green -- rewrite the ring cells' loops. Runs BEFORE
     * border_xz (vertex positions still native), so edge membership reads
     * the authored lattice directly. */
    for (i = 0; i < 16; i++) {
        BOOL atXMin = FALSE, atXMax = FALSE, atZFar = FALSE;
        for (c = 0; c < 4; c++) {
            const HuVecF *v = &verts[faces[i].index[c].vertex];
            if (mp6_ws_pillar_near(v->x, -halfX, 0.01f)) atXMin = TRUE;
            if (mp6_ws_pillar_near(v->x, halfX, 0.01f)) atXMax = TRUE;
            if (mp6_ws_pillar_near(v->z, -halfZ, 0.01f)) atZFar = TRUE;
        }
        for (c = 0; c < 4; c++) {
            const HuVecF *v = &verts[faces[i].index[c].vertex];
            HuVec2f *st = &sts[faces[i].index[c].st];
            if (atZFar) {
                st->y = MP6_WS_FLOOR_ST_PIN_T;
            }
            if (atXMin && mp6_ws_pillar_near(v->x, -halfX * 0.5f, 0.01f)) {
                st->x = MP6_WS_FLOOR_ST_EDGE_INSET;
            }
            if (atXMax && mp6_ws_pillar_near(v->x, halfX * 0.5f, 0.01f)) {
                st->x = 1.0f - MP6_WS_FLOOR_ST_EDGE_INSET;
            }
        }
    }
}

typedef struct {
    HU3D_MODELID dupModelId;
    HSF_DATA *dupHsf; /* liveness snapshot, same pattern as every other registry here */
} MP6WSFloorDupEntry;

/* Party and Minigame Mode use this fill -- 4 gives
 * headroom for re-entering Party Mode many times in a session, matching
 * MP6WSBorderEntry/MP6WSSplitEntry's own identical sizing rationale. */
#define MP6_WS_FLOOR_DUP_MAX 4
static MP6WSFloorDupEntry g_mp6WsFloorDup[MP6_WS_FLOOR_DUP_MAX];
static s16 g_mp6WsFloorDupNum = 0;

/* The Minigame floor's bottom 64 rows contain only repeating planks (the
 * emblem and baked tree shadows are above them). RGB565's 4x4 tiles make
 * this an aligned view into the duplicate's existing bitmap, not a new
 * allocation. Keep texels/world-unit constant as the fill grows; never
 * change the original floor, its artwork, or its projected shadows. */
static BOOL mp6_ws_minigame_floor_tile(HSF_DATA *hsf, const char *objName)
{
    HSF_OBJECT *o;
    HSF_ATTRIBUTE *attr;
    HSF_BITMAP *bmp;
    HuVec2f *st;
    s32 i;
    if (!hsf || hsf->objectNum != 1) return FALSE;
    o = &hsf->object[0];
    if (o->type != HSF_OBJ_MESH || !o->name || strcmp(o->name, objName)
        || !o->mesh.st || !o->mesh.st->data || o->mesh.st->count != 64) return FALSE;
    attr = o->mesh.attribute;
    if (!attr || !(bmp = attr->bitmap) || !bmp->name
        || (strcmp(bmp->name, "ys80_floor") && strcmp(bmp->name, "ys78_floor")) || !bmp->data
        || bmp->dataFmt != GX_TF_RGB565 || bmp->sizeX != 256 || bmp->sizeY != 256
        || bmp->maxLod != 0 || (attr->flag & HSF_FLAG_MIPMAP)) return FALSE;
    /* Both measured atlases have clean vertical planks in rows 192..255.
     * Solo's upper rows also contain painted ship shadows and its emblem;
     * only this independent backing copy may use the clean repeating strip. */
    bmp->data = (u8 *)bmp->data + (192 / 4) * (256 / 4) * 32;
    bmp->sizeY = 64;
    attr->wrapS = attr->wrapT = GX_REPEAT;
    st = o->mesh.st->data;
    for (i = 0; i < o->mesh.st->count; ++i) st[i].y *= 4.0f;
    return TRUE;
}

/* Once per scene setup (mdparty's fn_1_861C). */
void mp6_widescreen_floor_border_fill_dup(int32_t dataNum, const char *objName)
{
    HU3D_MODELID dupId;
    HU3D_MOTIONID motId;
    HuVecF pos;
    BOOL tiledMiniFloor;
    s16 slot;

    if (objName == NULL) {
        return;
    }
    for (slot = 0; slot < g_mp6WsFloorDupNum; ++slot) {
        if (!mp6_ws_model_live(g_mp6WsFloorDup[slot].dupModelId,
                               g_mp6WsFloorDup[slot].dupHsf)) break;
    }
    if (slot >= MP6_WS_FLOOR_DUP_MAX) {
        return; /* registry exhausted -- degrade to "no fill duplicate this
                  * entry" rather than crash; not expected given this
                  * project's real Party-Mode re-entry count. */
    }
    dupId = Hu3DModelCreateData(dataNum);
    if (dupId < 0 || Hu3DData[dupId].hsf == NULL) {
        return;
    }
    tiledMiniFloor = mp6_ws_minigame_floor_tile(Hu3DData[dupId].hsf, objName);
    /* Same per-model setup the scene gives its real floor (layer and motion
         * shift), for parity. */
    Hu3DModelLayerSet(dupId, 1);
    motId = Hu3DMotionIDGet(dupId);
    Hu3DMotionShiftSet(dupId, motId, 0.0f, 0.0f, HU3D_MOTATTR_LOOP);

    /* Coplanar-decal offset -- see this section's own file-header comment
     * for the full Z-fight-safety derivation. Hu3DModelCreate's own default
     * pos is (0,0,0), matching the original floor instance's native
     * position exactly; only Y is nudged, once, permanently (not part of
     * the dynamic-reapply system -- this is a fixed rendering-order
     * safety margin, not a widescreen-scale-dependent quantity). */
    Hu3DModelPosGet(dupId, &pos);
    Hu3DModelPosSet(dupId, pos.x, pos.y + (tiledMiniFloor ? -0.1f : MP6_WS_FLOOR_DUP_Y_BIAS), pos.z);

    /* Deliberately NEVER Hu3DModelShadowMapSet(dupId) here -- this instance
     * exists ONLY to provide the border-extended VISUAL fill; it must never
     * become a shadow receiver, so its own extended outer-ring vertices can
     * never feed GX_TG_POS's projected-shadow texcoord generator. */

    /* Retargets the duplicate's ring-cell STs onto the measured
     * shadow-free bands of its own texture BEFORE the border extension
     * moves any vertex (the helper keys cell membership off the authored
     * lattice) -- see mp6_ws_floor_dup_clean_sts' own section comment for
     * the full texel census and rules. The ORIGINAL floor instance is
     * untouched, as ever. */
    if (tiledMiniFloor) {
        mp6_widescreen_extrude_model_repeat(dupId);
    } else {
        mp6_ws_floor_dup_clean_sts(dupId, objName);
        mp6_widescreen_extrude_model_border_xz(dupId, objName);
    }

    g_mp6WsFloorDup[slot].dupModelId = dupId;
    g_mp6WsFloorDup[slot].dupHsf = Hu3DData[dupId].hsf;
    if (slot == g_mp6WsFloorDupNum) ++g_mp6WsFloorDupNum;
    if (mp6_widescreen_scale_factor() <= 1.0f) {
        Hu3DModelAttrSet(dupId, HU3D_ATTR_DISPOFF);
    }
}

/* Once per scene teardown (mdparty's fn_1_87BC). */
void mp6_widescreen_floor_border_fill_dup_kill_all(void)
{
    s16 i;
    for (i = 0; i < g_mp6WsFloorDupNum; i++) {
        MP6WSFloorDupEntry *e = &g_mp6WsFloorDup[i];
        if (mp6_ws_model_live(e->dupModelId, e->dupHsf)) {
            Hu3DModelKill(e->dupModelId);
        }
    }
    g_mp6WsFloorDupNum = 0;
}

/* ---- Natural scene extension ----
 * The curated backdrop stays pixel-native; margins are generated from the
 * scene's own art as quads appended once, to a fixed capacity, into the
 * object's own vertex/ST/face buffers (not a companion model: faces must ride
 * the object's buffers to follow its motion). Appending needs one display-list
 * re-bake (MakeDisplayList) at registration; afterwards each tick rewrites only
 * buffer contents, which the baked indices fetch live. At k = 1 every appended
 * quad is zero-area and min/max read back native. Grown buffers carry the
 * model's HEAP_MODEL tag, so Hu3DModelKill's bulk free reclaims them. Layouts
 * are validated first; a mismatch means no extension (logged with
 * MP6_WS_HSF_DIAG). */
typedef enum {
    MP6_WS_EXTEND_TILES = 0,
    MP6_WS_EXTEND_RING,
    MP6_WS_EXTEND_RING_REFLECT,
    MP6_WS_EXTEND_PILLAR, /* pillar edge extrusion (see its own section below) */
    MP6_WS_EXTEND_RESULTS, /* four independently transformed theater borders */
    MP6_WS_EXTEND_EDGE,
    MP6_WS_EXTEND_SIDES,
    MP6_WS_EXTEND_SOLID_SIDES,
    MP6_WS_EXTEND_STRIP_RIM,
    MP6_WS_EXTEND_FLOOR,
    MP6_WS_EXTEND_COLOR_RIM,
    MP6_WS_EXTEND_REFLECT_FACES,
    /* XY silhouette boundary strips: widen only X; retain endpoint Y/Z and
     * the authored endpoint STs.  This is deliberately separate from the
     * planar wall continuation above, whose Z slope is useful for validated
     * tapered walls but unsafe for non-planar backdrop bands. */
    MP6_WS_EXTEND_WALL_EDGES,
    MP6_WS_EXTEND_SHAPE_MIRROR,
    MP6_WS_EXTEND_SKIRT,
    MP6_WS_EXTEND_FIXED_STRIP,
    MP6_WS_EXTEND_REPEAT_X,
    MP6_WS_EXTEND_WATER_SHEET,
    MP6_WS_EXTEND_CLOUDS,
    MP6_WS_EXTEND_LAVA
} MP6WSExtendMode;

/* Fixed per-side strip capacity for the TILE treatment: ceil(halfW*(kCap-1)
 * / tileW) at registration, bounded by this compile-time maximum (sora at
 * kCap=4.0 needs ceil(9000/1089.84)=9 per side). */
#define MP6_WS_EXTEND_TILE_CAP_MAX 12
/* The native bottom course and the eight tiles of the upper rim. */
#define MP6_WS_CASTLE_ROWS 9
#define MP6_WS_CASTLE_COLUMNS 3
#define MP6_WS_CASTLE_FACES (MP6_WS_CASTLE_COLUMNS * MP6_WS_CASTLE_ROWS)
/* The ring treatment is authored for CP's exact 16-gon fan -- refused
 * (degrade to no extension) for any other chord count. */
#define MP6_WS_EXTEND_RIM_MAX 16
#define MP6_WS_EXTEND_RING_ST_MAX (MP6_WS_EXTEND_RIM_MAX * 2)
/* A shared grid with a two-by-two opening under the arena. */
#define MP6_WS_LAWN_RADIUS 12
#define MP6_WS_LAWN_SIDE (2 * MP6_WS_LAWN_RADIUS + 1)
#define MP6_WS_LAWN_FACES ((MP6_WS_LAWN_SIDE - 1) * (MP6_WS_LAWN_SIDE - 1) - 4)

/* The M675 curb has 17 profile edges at each end, with eight atlas tiles
 * per edge. Keep the bounded registry large enough for that real topology. */
#define MP6_WS_EXTEND_EDGE_MAX 288
#define MP6_WS_EXTEND_REFLECT_FACE_MAX 16
#define MP6_WS_EXTEND_REFLECT_CORNER_MAX (MP6_WS_EXTEND_REFLECT_FACE_MAX * 4)
#define MP6_WS_EXTEND_SHAPE_VERTEX_MAX 128
#define MP6_WS_SHAPE_SEA_COLS 24
#define MP6_WS_SHAPE_SEA_ROWS 12
#define MP6_WS_SHAPE_SEA_FACES (MP6_WS_SHAPE_SEA_COLS * MP6_WS_SHAPE_SEA_ROWS)

typedef struct {
    s32 face;
    s16 corner[2];
    HuVecF pos[2];
    HuVecF posSlope[2]; /* Sloped rim continuation per local-axis unit. */
    HuVec2f uv[2], uvSlope[2];
    HuVec2f tileInnerUV[2]; /* Independent atlas start retains block joints. */
    float tileOffset[2], tileSpan[2]; /* Per-endpoint clamped-atlas continuation. */
    HSF_FACE_INDEX sourceIndex[2]; /* Curved strip endpoints can live in its tail. */
} MP6WSEdge;

typedef struct {
    HU3D_MODELID modelId;
    HSF_DATA *hsf;           /* identity/liveness snapshot -- see file header */
    HSF_OBJECT *obj;         /* the grown object, inside hsf->object[] */
    MP6WSExtendMode mode;
    /* grown live buffers (== obj->mesh.vertex->data / st->data after the
     * swap; re-checked against the object at reapply as a cheap paranoia
     * guard) */
    HuVecF *vtx;
    HuVec2f *st;
    s32 baseVtx;             /* native vertex count == first appended index */
    s32 baseSt;              /* native ST count */
    /* tiles + mirror */
    float halfW;             /* native half extent in object-local x */
    float y0, y1;            /* object-local bottom / top edge */
    float zRef;              /* the plane's own z (0 for all three assets) */
    float tTop, tBot;        /* raw ST t at the top / bottom edge (read off
                              * the native corner records at registration) */
    float tileWL, tileWR;    /* world width of one day / night tile */
    float puL, puR;          /* u-window width: periodPx / texW per side */
    s16 capL, capR;          /* appended strip capacity per side */
    /* ring -- and, since the counts coincide exactly (16), the pillar
     * treatment reuses these same arrays with a different meaning per
     * element i: rimVtx = the SOURCE edge vertex index the duplicate copies,
     * rimX = the side sign (-1 left / +1 right; the per-tick x is
     * sign*halfW*k), rimY/rimZ = the duplicate's fixed y/z (copied verbatim
     * from the source vertex at registration, never scaled). */
    s16 rimCount;
    s16 rimVtx[MP6_WS_EXTEND_RIM_MAX];   /* native rim vertex indices */
    float rimX[MP6_WS_EXTEND_RIM_MAX];   /* native rim positions */
    float rimY[MP6_WS_EXTEND_RIM_MAX];
    float rimZ[MP6_WS_EXTEND_RIM_MAX];
    /* Reflected-UV ring mode snapshots each authored rim/centre ST pair.
     * A shared rim vertex may carry different per-face ST indices at a
     * texture seam, so generated ST records are deduplicated by source-index
     * pair rather than by vertex. The default ring never reads these fields. */
    s16 ringStCount;
    s16 ringStSlot[MP6_WS_EXTEND_RIM_MAX * 2];
    float rimU[MP6_WS_EXTEND_RING_ST_MAX];
    float rimV[MP6_WS_EXTEND_RING_ST_MAX];
    float rimCenterU[MP6_WS_EXTEND_RING_ST_MAX];
    float rimCenterV[MP6_WS_EXTEND_RING_ST_MAX];
    /* cull box bookkeeping: the object's own authored native min/max --
     * written back verbatim at k=1 (byte-identical contract) and extended
     * to the live companion reach otherwise, the same "keep the cull walk
     * honest" duty established by the mechanisms above. */
    HuVecF nativeMin, nativeMax;
    /* Boundary extensions retain all authored geometry. Only these new
     * edge strips change length; UV derivatives preserve texture density. */
    s16 edgeCount, edgeAxis;
    s16 castleRim; /* First added row of the near panel, one-based. */
    s16 edgePlane;           /* terrain/wall planner plane: 1 XY, 2 XZ, 3 both */
    HSF_ATTRIBUTE *cliffTile; /* Native clamp on both axes, tiled only while extended. */
    BOOL edgeSloped;
    BOOL edgeTiled;
    BOOL rimApplied;
    float skyInsetU, skyInsetV;
    float edgeUVLimit;  /* Stop before a painted shadow or a transparent seam. */
    float fixedStripMin; /* Keep added strips folded through this scale. */
    float bayInset; /* Negative for padding at U=1 only. */
    s16 baySeamCount, baySeam[32]; /* At most 26 native UV records along one sea edge. */
    float edgeOverscan; /* A few authored joins are open even at 4:3. */
    float lastRimScale; /* Applied scale of a static rim and its resident arrays. */
    float edgeReach;
    float floorCenterX, floorCenterZ;
    /* Opt-in native-height correction for an XY color plane. Zero/zero
     * leaves the normal widescreen-only color rim completely unchanged. */
    float colorNativeBottomY, colorBottomY;
    MP6WSEdge edges[MP6_WS_EXTEND_EDGE_MAX];
    /* Explicit authored face-range reflection. The source positions are
     * snapshotted before growth so re-apply never treats a generated tail as
     * native. UV/ST indices remain the source indices verbatim. */
    s32 reflectFirstFace;
    s16 reflectFaceCount;
    s16 reflectSeamA, reflectSeamB;
    HuVecF reflectSeamApos, reflectSeamBpos;
    float reflectPlaneNx, reflectPlaneNz;
    HuVecF reflectSourcePos[MP6_WS_EXTEND_REFLECT_CORNER_MAX];
    s32 shapeFaces;
    s16 shapeSeam[2][MP6_WS_EXTEND_SHAPE_VERTEX_MAX];
    float shapeTileX, shapeTileZ, shapePlaneY, shapeCenterX;
    s16 skirtMat; /* Material borrowed for a ground underlay. */
    /* reverse the ring winding to face up */
    /* Repeated face window: its source vertices, laid out again
     * repeatCopies times, one repeatPeriod apart along X. */
    HuVecF *repeatSource;
    s32 repeatUnique;
    float repeatPeriod;
    s16 repeatCopies;
    /* repeat_faces_affine: one row-major 3x4 matrix per copy (NULL for X). */
    float *repeatMtx;
} MP6WSExtendEntry;

/* Endurance Alley can have both castles, the drawbridge and the sky
 * loaded together. Teardown and liveness checks recycle dead slots. */
#define MP6_WS_EXTEND_MAX 32
static MP6WSExtendEntry g_mp6WsExtend[MP6_WS_EXTEND_MAX];
static s16 g_mp6WsExtendNum = 0;

static MP6WSExtendEntry *mp6_ws_extend_find(const HSF_OBJECT *obj)
{
    s16 i;
    for (i = 0; i < g_mp6WsExtendNum; i++) {
        if (g_mp6WsExtend[i].obj == obj && mp6_ws_model_live(g_mp6WsExtend[i].modelId, g_mp6WsExtend[i].hsf)) {
            return &g_mp6WsExtend[i];
        }
    }
    return NULL;
}

static MP6WSExtendEntry *mp6_ws_extend_find_mode(HSF_OBJECT *obj, MP6WSExtendMode mode)
{
    s16 i;
    for (i = 0; i < g_mp6WsExtendNum; i++) {
        if (g_mp6WsExtend[i].obj == obj && g_mp6WsExtend[i].mode == mode
            && mp6_ws_model_live(g_mp6WsExtend[i].modelId, g_mp6WsExtend[i].hsf)) {
            return &g_mp6WsExtend[i];
        }
    }
    return NULL;
}

static MP6WSExtendEntry *mp6_ws_extend_alloc(void)
{
    s16 i;
    for (i = 0; i < g_mp6WsExtendNum; i++) {
        if (!mp6_ws_model_live(g_mp6WsExtend[i].modelId, g_mp6WsExtend[i].hsf)) {
            return &g_mp6WsExtend[i]; /* recycle a dead slot */
        }
    }
    if (g_mp6WsExtendNum < MP6_WS_EXTEND_MAX) {
        return &g_mp6WsExtend[g_mp6WsExtendNum++];
    }
    return NULL;
}

/* Env-gated (MP6_WS_HSF_DIAG, the file's existing diagnostic switch)
 * refusal trace -- a violated layout expectation degrades to "no
 * extension for this object" silently in a normal run, loudly under the
 * diag env, never to a guess. */
static void mp6_ws_extend_refuse(const char *objName, const char *why)
{
}

/* One appended quad's four corners, [TL, BL, TR, BR] with (xl,*) the x-min
 * pair -- see the section header's QUAD AUTHORING FACTS for why this slot
 * pattern reproduces the native winding on either side of the screen. */
static void mp6_ws_extend_write_quad_verts(HuVecF *v, float xl, float xr,
                                           float y0, float y1, float z)
{
    v[0].x = xl; v[0].y = y1; v[0].z = z; /* TL */
    v[1].x = xl; v[1].y = y0; v[1].z = z; /* BL */
    v[2].x = xr; v[2].y = y1; v[2].z = z; /* TR */
    v[3].x = xr; v[3].y = y0; v[3].z = z; /* BR */
}

static void mp6_ws_extend_write_quad_sts(HuVec2f *st, float ul, float ur,
                                         float tTop, float tBot)
{
    st[0].x = ul; st[0].y = tTop;
    st[1].x = ul; st[1].y = tBot;
    st[2].x = ur; st[2].y = tTop;
    st[3].x = ur; st[3].y = tBot;
}

/* MakeDisplayList replaces all mesh constants, even on unmodified sibling
 * meshes. Keep the authored map and asset roles across every rebuild.
 * The camera cull bit belongs to a single traversal. */
static void mp6_ws_rebuild_display_list(HU3D_MODELID modelId, u32 mallocNo)
{
    HSF_DATA *hsf = Hu3DData[modelId].hsf;
    struct ShadowState { u32 attr; u8 alpha; };
    struct ShadowState *keep = calloc((size_t)hsf->objectNum, sizeof(*keep));
    for (int i = 0; i < hsf->objectNum; ++i) {
        HSF_OBJECT *object = &hsf->object[i];
        if (object->type != HSF_OBJ_MESH || !object->constData) continue;
        HSF_CONSTDATA *cd = object->constData;
        if (keep) {
            keep[i].attr = cd->attr & (HU3D_CONST_SHADOW_MAP | HU3D_CONST_SHADOW_MAP_TPLVL |
                                        MP6_RT_CONST_ASSET_FLAGS);
            if (keep[i].attr & HU3D_CONST_SHADOW_MAP_TPLVL) keep[i].alpha = cd->shadowAlpha;
        }
        if (cd->dlBuf) HuMemDirectFree(cd->dlBuf);
        if (cd->drawData) HuMemDirectFree(cd->drawData);
        HuMemDirectFree(cd);
        object->constData = NULL;
    }
    MakeDisplayList(modelId, mallocNo);
    if (!keep) return;
    for (int i = 0; i < hsf->objectNum; ++i) {
        HSF_OBJECT *object = &hsf->object[i];
        if (!keep[i].attr || object->type != HSF_OBJ_MESH || !object->constData) continue;
        HSF_CONSTDATA *cd = object->constData;
        cd->attr |= keep[i].attr;
        if (keep[i].attr & HU3D_CONST_SHADOW_MAP_TPLVL) cd->shadowAlpha = keep[i].alpha;
    }
    free(keep);
}

static BOOL mp6_ws_fixed_rim(const MP6WSExtendEntry *e);
static void mp6_ws_extend_apply(MP6WSExtendEntry *e, float k);

/* The shared grow-and-rebake step. Appends `addVtx` vertices + `addSt` STs
 * (both initialised degenerate by the caller's first apply) and `addQuads`
 * QUAD faces (authored by `writeFaces` into the appended tail) to the
 * object's own buffers, swaps them live, then re-bakes the model's display
 * lists. Returns FALSE (nothing changed) on any allocation failure --
 * degrade to "no extension", same graceful path every registry here uses. */
static BOOL mp6_ws_extend_grow(HU3D_MODELID modelId, HSF_OBJECT *o,
                               s32 addVtx, s32 addSt, s32 addQuads,
                               void (*writeFaces)(MP6WSExtendEntry *e, HSF_FACE *tail, const HSF_FACE *nativeFaces),
                               MP6WSExtendEntry *e)
{
    HSF_BUFFER *vb = o->mesh.vertex;
    HSF_BUFFER *stb = o->mesh.st;
    HSF_BUFFER *fb = o->mesh.face;
    u32 mallocNo = Hu3DData[modelId].mallocNo;
    HuVecF *newV;
    HuVec2f *newSt;
    HSF_FACE *newF;
    s32 i;

    const BOOL hasST = stb && stb->data && stb->count > 0;
    if (!hasST && addSt != 0) return FALSE;
    newV = (HuVecF *)HuMemDirectMallocNum(HEAP_MODEL, (s32)((vb->count + addVtx) * sizeof(HuVecF)), mallocNo);
    newSt = hasST ? (HuVec2f *)HuMemDirectMallocNum(HEAP_MODEL, (s32)((stb->count + addSt) * sizeof(HuVec2f)), mallocNo) : NULL;
    newF = (HSF_FACE *)HuMemDirectMallocNum(HEAP_MODEL, (s32)((fb->count + addQuads) * sizeof(HSF_FACE)), mallocNo);
    if (newV == NULL || (hasST && newSt == NULL) || newF == NULL) {
        if (newV != NULL) HuMemDirectFree(newV);
        if (newSt != NULL) HuMemDirectFree(newSt);
        if (newF != NULL) HuMemDirectFree(newF);
        return FALSE;
    }
    memcpy(newV, vb->data, (size_t)vb->count * sizeof(HuVecF));
    if (hasST) memcpy(newSt, stb->data, (size_t)stb->count * sizeof(HuVec2f));
    memcpy(newF, fb->data, (size_t)fb->count * sizeof(HSF_FACE));
    /* Appended verts/STs start as copies of vertex 0 / ST 0 (any real
     * value works -- the caller's immediate apply overwrites every one;
     * zero-area is guaranteed by THAT write, not by this init). */
    for (i = 0; i < addVtx; i++) {
        newV[vb->count + i] = newV[0];
    }
    for (i = 0; i < addSt; i++) {
        newSt[stb->count + i] = newSt[0];
    }
    memset(newF + fb->count, 0, (size_t)addQuads * sizeof(HSF_FACE));
    writeFaces(e, newF + fb->count, (const HSF_FACE *)fb->data);

    /* Swap live. Draw code fetches these pointers fresh every draw
     * (GXSetArray in FaceDraw; MDObjMesh at the re-bake below), so there
     * is no dangling window -- and the OLD arrays are individual
     * HuMemDirectMallocNum allocations (hsf_load_native.c's
     * LoadVertexArrays/LoadSTArrays/LoadFaceGroups), so freeing them
     * directly is exact, not a heuristic. */
    {
        void *oldV = vb->data, *oldSt = hasST ? stb->data : NULL, *oldF = fb->data;
        vb->data = newV;
        vb->count += addVtx;
        if (hasST) { stb->data = newSt; stb->count += addSt; }
        fb->data = newF;
        fb->count += addQuads;
        mp6_gxarray_register(newV, (uint32_t)(vb->count * sizeof(HuVecF)));
        if (hasST) mp6_gxarray_register(newSt, (uint32_t)(stb->count * sizeof(HuVec2f)));
        HuMemDirectFree(oldV);
        if (oldSt) HuMemDirectFree(oldSt);
        HuMemDirectFree(oldF);
    }

    /* MDObjMesh uploads static arrays during the rebuild. Initialize
     * their new tails first, at the exact scale the renderer will cache. */
    if (e && mp6_ws_fixed_rim(e)) {
        e->vtx = vb->data;
        if (hasST) e->st = stb->data;
        mp6_ws_extend_apply(e, mp6_widescreen_scale_factor());
    }
    mp6_ws_rebuild_display_list(modelId, mallocNo);
    return TRUE;
}

/* Whether a cluster deform (ClusterProc) writes this mesh's vertices. The
 * loader zeroes mesh.clusterNum, so resolve the model's cluster targets like
 * the engine does: object index once ClusterAdjustObject has run, else
 * targetName. Per mesh, because cluster models often also hold plain
 * backdrop meshes. */
static int mp6_ws_mesh_is_cluster_target(const HSF_DATA *hsf, const HSF_OBJECT *o)
{
    s32 idx = (s32)(o - hsf->object);
    s32 j;

    if (hsf->clusterNum <= 0 || hsf->cluster == NULL) {
        return 0;
    }
    for (j = 0; j < hsf->clusterNum; j++) {
        const HSF_CLUSTER *cl = &hsf->cluster[j];
        if (hsf->cluster[0].adjusted) {
            if (cl->target == idx) {
                return 1;
            }
        } else if (cl->targetName != NULL && o->name != NULL
                   && strcmp(cl->targetName, o->name) == 0) {
            return 1;
        }
    }
    return 0;
}

/* Shared registration preamble: liveness/identity, object lookup by exact
 * name, and the layout checks every treatment needs (a real mesh, QUAD/TRI
 * face data, no skinning/cluster/shape channels, and -- because every
 * mechanism here mutates buffers in place -- no OTHER object sharing this
 * object's vertex/ST/face buffer pointers, the exact hazard
 * mp6_widescreen_debug_dump_model()'s vtxBuf census exists to check). */
static HSF_OBJECT *mp6_ws_extend_locate_mesh_impl(HU3D_MODELID modelId, const char *objName,
                                                 BOOL needsST, int occurrence, BOOL allowShape)
{
    HSF_DATA *hsf;
    HSF_OBJECT *o = NULL;
    s16 i;

    if (!Hu3DData || modelId < 0 || modelId >= HU3D_MODEL_MAX || objName == NULL || occurrence < 0) {
        return NULL;
    }
    hsf = Hu3DData[modelId].hsf;
    if (hsf == NULL) {
        return NULL;
    }
    for (i = 0; i < hsf->objectNum; i++) {
        HSF_OBJECT *cand = &hsf->object[i];
        if (cand->type == HSF_OBJ_MESH && cand->name != NULL && strcmp(cand->name, objName) == 0) {
            if (occurrence-- != 0) continue;
            o = cand;
            break;
        }
    }
    if (o == NULL) {
        mp6_ws_extend_refuse(objName, "object not found");
        return NULL;
    }
    if (o->mesh.vertex == NULL || o->mesh.vertex->data == NULL || o->mesh.vertex->count <= 0
        || (needsST && (o->mesh.st == NULL || o->mesh.st->data == NULL || o->mesh.st->count <= 0))
        || o->mesh.face == NULL || o->mesh.face->data == NULL || o->mesh.face->count <= 0
        || o->mesh.normal == NULL || o->mesh.normal->data == NULL || o->mesh.normal->count <= 0) {
        mp6_ws_extend_refuse(objName, "missing vertex/st/face/normal data");
        return NULL;
    }
    /* Refuse deformed meshes; each test reads the same field its deform pass keys
         * on (cenvNum for skinning, shapeNum for morphs, real cluster targets). */
    if (o->mesh.cenvNum != 0 || o->mesh.clusterNum != 0 || (!allowShape && o->mesh.shapeNum != 0)
        || mp6_ws_mesh_is_cluster_target(hsf, o)) {
        mp6_ws_extend_refuse(objName, "skinned/cluster/shape mesh -- buffer growth not designed for it");
        return NULL;
    }
    if (Hu3DData[modelId].attr & HU3D_ATTR_SHADOW) {
        /* Re-running MakeDisplayList would shadowNum++ a second time --
         * see the section header. Not true for any registered model. */
        mp6_ws_extend_refuse(objName, "model is a shadow caster -- re-bake unsafe");
        return NULL;
    }
    for (i = 0; i < hsf->objectNum; i++) {
        HSF_OBJECT *other = &hsf->object[i];
        if (other == o || other->type != HSF_OBJ_MESH) {
            continue;
        }
        if (other->mesh.vertex == o->mesh.vertex || (o->mesh.st && other->mesh.st == o->mesh.st)
            || other->mesh.face == o->mesh.face) {
            mp6_ws_extend_refuse(objName, "buffer shared with another object");
            return NULL;
        }
    }
    return o;
}

static HSF_OBJECT *mp6_ws_extend_locate_mesh_at(HU3D_MODELID modelId, const char *objName,
                                               BOOL needsST, int occurrence)
{
    return mp6_ws_extend_locate_mesh_impl(modelId, objName, needsST, occurrence, FALSE);
}

static HSF_OBJECT *mp6_ws_extend_locate_mesh(HU3D_MODELID modelId, const char *objName, BOOL needsST)
{
    return mp6_ws_extend_locate_mesh_at(modelId, objName, needsST, 0);
}

static HSF_OBJECT *mp6_ws_extend_locate(HU3D_MODELID modelId, const char *objName)
{
    return mp6_ws_extend_locate_mesh(modelId, objName, TRUE);
}

/* A radial gap is useful only if it separates entire pieces. Reject a face
 * crossing it, so a connected shoreline is never partly stretched: unlike
 * a per-vertex falloff this stays aligned with the coarse cave triangles.
 * TRI/QUAD only; rigid animation is allowed, deformation is not. */
void mp6_widescreen_extrude_outer_components(int16_t modelId, const char *objName, float radius)
{
    if (!isfinite(radius) || radius <= 0.0f || !isfinite(radius * radius)) return;
    HSF_OBJECT *o = mp6_ws_extend_locate_mesh(modelId, objName, FALSE);
    if (!o) return;
    MP6WSSelectiveEntry *e = mp6_ws_selective_find(o->mesh.vertex->data);
    if (e) { mp6_ws_selective_apply(e, mp6_widescreen_scale_factor()); return; }
    HSF_DATA *hsf = Hu3DData[modelId].hsf;
    /* XZ radial classification and horizontal widening share the model axes.
     * This caller's root is the mesh. Refuse nested/rotated/scaled layouts. */
    HSF_TRANSFORM *t = &o->mesh.base;
    if (hsf->root != o || t->rot.x != 0 || t->rot.y != 0 || t->rot.z != 0 ||
        t->scale.x != 1 || t->scale.y != 1 || t->scale.z != 1 || t->pos.x != 0 || t->pos.z != 0) return;
    HuVecF *v = o->mesh.vertex->data;
    HSF_FACE *faces = o->mesh.face->data;
    float radiusSq = radius * radius;
    for (s32 i = 0; i < o->mesh.vertex->count; ++i) {
        if (!isfinite(v[i].x) || !isfinite(v[i].y) || !isfinite(v[i].z) ||
            !isfinite(v[i].x*v[i].x + v[i].z*v[i].z)) return;
    }
    BOOL anyOuter = FALSE, anyInner = FALSE;
    for (s32 f = 0; f < o->mesh.face->count; ++f) {
        int type = faces[f].typeSrc & HSF_FACE_MASK;
        int count = type == HSF_FACE_TRI ? 3 : type == HSF_FACE_QUAD ? 4 : 0;
        if (!count) return;
        int side = -1;
        for (int c = 0; c < count; ++c) {
            s16 i = faces[f].index[c].vertex;
            if (i < 0 || i >= o->mesh.vertex->count) return;
            int outer = v[i].x*v[i].x + v[i].z*v[i].z > radiusSq;
            if (side >= 0 && side != outer) return;
            side = outer;
        }
        if (side) anyOuter = TRUE; else anyInner = TRUE;
    }
    if (!anyOuter || !anyInner) return;
    HuVecF center = {0, 0, 0};
    e = mp6_ws_selective_register(modelId, hsf, o, center, radiusSq);
    if (e) {
        mp6_ws_selective_apply(e, mp6_widescreen_scale_factor());
        GXInvalidateVtxCache();
    }
}

typedef struct {
    s16 part[MP6_WS_COMPONENT_VERTICES];
    HuVecF lo[MP6_WS_COMPONENT_LIMIT], hi[MP6_WS_COMPONENT_LIMIT];
    int count;
} MP6WSComponents;

static s16 mp6_ws_component_root(s16 *parents, s16 n)
{
    while (parents[n] != n) { parents[n] = parents[parents[n]]; n = parents[n]; }
    return n;
}

/* Registration-only topology walk. Indices are interleaved in the retail
 * rock asset, so index ranges and screen-space cutoffs are not ownership. */
static BOOL mp6_ws_components(HSF_OBJECT *o, MP6WSSelectiveEntry *e, MP6WSComponents *out)
{
    if (!e || !e->native || e->count <= 0 || e->count > MP6_WS_COMPONENT_VERTICES) return FALSE;
    /* Paired components must share native model XZ axes. Y offsets are fine. */
    for (int row = 0; row < 3; row += 2) for (int col = 0; col < 4; ++col)
        if (e->fwdMtx[row][col] != (row == col ? 1.0f : 0.0f)) return FALSE;
    s16 parent[MP6_WS_COMPONENT_VERTICES], number[MP6_WS_COMPONENT_VERTICES];
    HuVecF *v = (HuVecF *)e->native;
    for (s16 i = 0; i < e->count; ++i) {
        parent[i] = i; number[i] = -1;
        if (!isfinite(v[i].x) || !isfinite(v[i].y) || !isfinite(v[i].z)) return FALSE;
    }
    HSF_FACE *faces = o->mesh.face->data;
    for (s32 f = 0; f < o->mesh.face->count; ++f) {
        int type = faces[f].typeSrc & HSF_FACE_MASK;
        int count = type == HSF_FACE_TRI ? 3 : type == HSF_FACE_QUAD ? 4 : 0;
        if (!count) return FALSE;
        for (int c = 0; c < count; ++c) {
            s16 i = faces[f].index[c].vertex;
            if (i < 0 || i >= e->count) return FALSE;
            if (c) parent[mp6_ws_component_root(parent, i)] = mp6_ws_component_root(parent, faces[f].index[0].vertex);
        }
    }
    out->count = 0;
    for (s16 i = 0; i < e->count; ++i) {
        s16 root = mp6_ws_component_root(parent, i), part = number[root];
        if (part < 0) {
            if (out->count == MP6_WS_COMPONENT_LIMIT) return FALSE;
            part = number[root] = out->count++;
            out->lo[part] = out->hi[part] = v[i];
        }
        out->part[i] = part;
        HuVecF *lo = &out->lo[part], *hi = &out->hi[part];
        if (v[i].x < lo->x) lo->x = v[i].x;
        if (v[i].y < lo->y) lo->y = v[i].y;
        if (v[i].z < lo->z) lo->z = v[i].z;
        if (v[i].x > hi->x) hi->x = v[i].x;
        if (v[i].y > hi->y) hi->y = v[i].y;
        if (v[i].z > hi->z) hi->z = v[i].z;
    }
    return TRUE;
}

void mp6_widescreen_pair_rigid_components(int16_t rockModel, const char *rockName,
    int16_t rimModel, const char *rimName, float maxSpan)
{
    if (!isfinite(maxSpan) || maxSpan <= 0) return;
    HSF_OBJECT *rock = mp6_ws_extend_locate_mesh(rockModel, rockName, FALSE);
    HSF_OBJECT *rim = mp6_ws_extend_locate_mesh(rimModel, rimName, FALSE);
    if (!rock || !rim) return;
    MP6WSSelectiveEntry *a = mp6_ws_selective_find(rock->mesh.vertex->data);
    MP6WSSelectiveEntry *b = mp6_ws_selective_find(rim->mesh.vertex->data);
    MP6WSComponents pa, pb;
    if (a == b || !mp6_ws_components(rock, a, &pa) || !mp6_ws_components(rim, b, &pb)) return;
    if (a->center.x != b->center.x) return;
    u8 rockPart[MP6_WS_COMPONENT_LIMIT] = {0}, rimPart[MP6_WS_COMPONENT_LIMIT] = {0};
    float anchors[MP6_WS_RIGID_LIMIT] = {0};
    int paired = 0;
    for (int p = 0; p < pa.count; ++p) {
        if (pa.hi[p].x - pa.lo[p].x > maxSpan || pa.hi[p].z - pa.lo[p].z > maxSpan) continue;
        HuVecF center = {(pa.lo[p].x + pa.hi[p].x)*.5f, 0, (pa.lo[p].z + pa.hi[p].z)*.5f};
        int match = -1;
        for (int q = 0; q < pb.count; ++q) {
            if (pb.hi[q].x - pb.lo[q].x > maxSpan || pb.hi[q].z - pb.lo[q].z > maxSpan ||
                center.x < pb.lo[q].x || center.x > pb.hi[q].x || center.z < pb.lo[q].z || center.z > pb.hi[q].z) continue;
            if (match >= 0) return; /* ambiguous contact, no partial registration */
            match = q;
        }
        if (match < 0 || rimPart[match] || paired == MP6_WS_RIGID_LIMIT) return;
        /* Never turn an inner gameplay contact into movable scenery. */
        HuVecF *v = (HuVecF *)b->native;
        for (s32 i = 0; i < b->count; ++i)
            if (pb.part[i] == match && v[i].x*v[i].x + v[i].z*v[i].z <= b->outerRadiusSq) return;
        anchors[paired] = center.x;
        rockPart[p] = rimPart[match] = (u8)++paired;
    }
    if (!paired) return;
    memset(a->rigidPart, 0, sizeof(a->rigidPart));
    memset(b->rigidPart, 0, sizeof(b->rigidPart));
    for (s32 i = 0; i < a->count; ++i) a->rigidPart[i] = rockPart[pa.part[i]];
    for (s32 i = 0; i < b->count; ++i) b->rigidPart[i] = rimPart[pb.part[i]];
    memcpy(a->rigidCenterX, anchors, sizeof(anchors));
    memcpy(b->rigidCenterX, anchors, sizeof(anchors));
    mp6_ws_selective_apply(a, mp6_widescreen_scale_factor());
    mp6_ws_selective_apply(b, mp6_widescreen_scale_factor());
    GXInvalidateVtxCache();
}

/* --------------------------------------------------------------------------
 * TILES apply -- positions only (the u windows are constants written once
 * at registration; only the live strip COUNT varies with k).
 * -------------------------------------------------------------------------- */
static void mp6_ws_extend_tiles_apply(MP6WSExtendEntry *e, float k)
{
    float ext = e->halfW * (k - 1.0f);
    s16 side, i;
    s32 q = 0;

    for (side = 0; side < 2; side++) {
        float w = (side == 0) ? e->tileWL : e->tileWR;
        s16 cap = (side == 0) ? e->capL : e->capR;
        float sign = (side == 0) ? -1.0f : 1.0f;
        s16 n = 0;
        if (ext > 0.0f && w > 0.0f) {
            n = (s16)ceilf(ext / w - 1e-6f);
        }
        if (n > cap) {
            n = cap; /* saturate past kCap -- see the section header */
        }
        for (i = 1; i <= cap; i++, q++) {
            HuVecF *v = e->vtx + e->baseVtx + q * 4;
            if (i <= n) {
                float xNear = sign * (e->halfW + (float)(i - 1) * w);
                float xFar = sign * (e->halfW + (float)i * w);
                if (side == 0) {
                    mp6_ws_extend_write_quad_verts(v, xFar, xNear, e->y0, e->y1, e->zRef);
                } else {
                    mp6_ws_extend_write_quad_verts(v, xNear, xFar, e->y0, e->y1, e->zRef);
                }
            } else {
                /* collapsed: all four corners on the seam edge -- zero area */
                mp6_ws_extend_write_quad_verts(v, sign * e->halfW, sign * e->halfW, e->y0, e->y0, e->zRef);
            }
        }
    }
    /* Cull box: native at k=1 (byte-identical), else out to the live strip
     * reach (which meets or exceeds the halfW*k the shipped stretch
     * reached, by ceil()). Only x moves; y/z stay authored-native. */
    e->obj->mesh.mesh.min = e->nativeMin;
    e->obj->mesh.mesh.max = e->nativeMax;
    if (ext > 0.0f) {
        s16 nL = (s16)ceilf(ext / e->tileWL - 1e-6f);
        s16 nR = (s16)ceilf(ext / e->tileWR - 1e-6f);
        if (nL > e->capL) nL = e->capL;
        if (nR > e->capR) nR = e->capR;
        e->obj->mesh.mesh.min.x = -(e->halfW + (float)nL * e->tileWL);
        e->obj->mesh.mesh.max.x = e->halfW + (float)nR * e->tileWR;
    }
}

/* --------------------------------------------------------------------------
 * RING apply -- each outer vertex is its rim vertex's native position scaled
 * by k about the disc's own local origin. Pinned rings keep their authored
 * rim-chord ST indices; reflected rings update their appended ST snapshots
 * from the same radial scale on every reapplication.
 * -------------------------------------------------------------------------- */
static void mp6_ws_extend_ring_apply(MP6WSExtendEntry *e, float k)
{
    s16 i;
    float reflectedDistance = k > 1.0f ? k - 1.0f : 0.0f;
    for (i = 0; i < e->rimCount; i++) {
        HuVecF *v = e->vtx + e->baseVtx + i;
        v->x = e->rimX[i] * k;
        v->y = e->rimY[i] * k;
        v->z = e->rimZ[i];
    }
    if (e->mode == MP6_WS_EXTEND_RING_REFLECT && e->st != NULL) {
        for (i = 0; i < e->ringStCount; i++) {
            HuVec2f *st = e->st + e->baseSt + i;
            /* Mirror the radial UV excursion at the authored rim. At k=1
             * the companion samples exactly the source rim; as the circular
             * geometry grows, its outer sample travels inward by k-1 rather
             * than stretching one edge texel across the whole tail. */
            st->x = e->rimU[i] - (e->rimU[i] - e->rimCenterU[i]) * reflectedDistance;
            st->y = e->rimV[i] - (e->rimV[i] - e->rimCenterV[i]) * reflectedDistance;
        }
    }
    /* The disc is authored about local (0,0): scaling its box about the
     * origin is exact, and collapses to the authored values at k=1. */
    e->obj->mesh.mesh.min = e->nativeMin;
    e->obj->mesh.mesh.max = e->nativeMax;
    e->obj->mesh.mesh.min.x = e->nativeMin.x * k;
    e->obj->mesh.mesh.min.y = e->nativeMin.y * k;
    e->obj->mesh.mesh.max.x = e->nativeMax.x * k;
    e->obj->mesh.mesh.max.y = e->nativeMax.y * k;
}

/* --------------------------------------------------------------------------
 * PILLAR apply: duplicate i sits at x = sign * halfW * k with y/z copied from its
 * source vertex; strip STs are pinned at registration. At k = 1 every quad is
 * zero-area. Native vertices are never written. */
static void mp6_ws_extend_pillar_apply(MP6WSExtendEntry *e, float k)
{
    s16 i;
    for (i = 0; i < e->rimCount; i++) {
        HuVecF *v = e->vtx + e->baseVtx + i;
        v->x = e->rimX[i] * e->halfW * k;   /* rimX = side sign, +-1 */
        v->y = e->rimY[i];
        v->z = e->rimZ[i];
    }
    /* The authored box is symmetric about x=0 (+-halfW) -- only x grows;
     * y/z stay authored-native, exactly like the tiles/mirror boxes. */
    e->obj->mesh.mesh.min = e->nativeMin;
    e->obj->mesh.mesh.max = e->nativeMax;
    e->obj->mesh.mesh.min.x = e->nativeMin.x * k;
    e->obj->mesh.mesh.max.x = e->nativeMax.x * k;
}

static void mp6_ws_extend_results_apply(MP6WSExtendEntry *e, float k)
{
    /* Both mirrored halves point outward along their LOCAL +X. Their
     * original transforms (including the reveal motion) place the strips.
     * Extend by the stage's world half-width, not the small mesh's width. */
    float dx = 800.0f * (k > 1.0f ? k - 1.0f : 0.0f);
    e->obj->mesh.mesh.min = e->nativeMin;
    e->obj->mesh.mesh.max = e->nativeMax;
    for (s16 i = 0; i < e->rimCount; i++) {
        HuVecF *v = e->vtx + e->baseVtx + i;
        v->x = dx == 0.0f ? e->rimX[i] : e->rimX[i] + dx;
        v->y = e->rimY[i];
        v->z = e->rimZ[i];
        if (v->x > e->obj->mesh.mesh.max.x) e->obj->mesh.mesh.max.x = v->x;
    }
}

/* Explicit authored face-range reflection. The seam is an XZ edge extruded
 * along local Y, so reflecting in its vertical plane preserves the authored
 * edge exactly and continues the whole selected strip at native density. */
static void mp6_ws_extend_reflect_faces_apply(MP6WSExtendEntry *e, float k)
{
    HuVecF *tail = e->vtx + e->baseVtx;
    HuVecF priorMin = e->obj->mesh.mesh.min;
    HuVecF priorMax = e->obj->mesh.mesh.max;
    HuVecF collapse = {
        (e->reflectSeamApos.x + e->reflectSeamBpos.x) * 0.5f,
        (e->reflectSeamApos.y + e->reflectSeamBpos.y) * 0.5f,
        (e->reflectSeamApos.z + e->reflectSeamBpos.z) * 0.5f
    };
    BOOL wide = k > 1.0f;
    s32 i;

    /* Several authored extensions may share one mesh (m630's material-7
     * scenery plus this material-6 path tail). `priorMin`/`priorMax` are
     * already wider when an earlier registration ran this frame (or when
     * this entry itself was previously applied wide), so retain them while
     * replacing this entry's own bounds. At native scale the prior box is
     * native again, making this byte-identical. */
    e->obj->mesh.mesh.min = e->nativeMin;
    e->obj->mesh.mesh.max = e->nativeMax;
    for (i = 0; i < (s32)e->reflectFaceCount * 4; ++i) {
        HuVecF p = wide ? e->reflectSourcePos[i] : collapse;
        if (wide) {
            float dx = p.x - e->reflectSeamApos.x;
            float dz = p.z - e->reflectSeamApos.z;
            float distance = dx * e->reflectPlaneNx + dz * e->reflectPlaneNz;
            p.x -= 2.0f * distance * e->reflectPlaneNx;
            p.z -= 2.0f * distance * e->reflectPlaneNz;
            if (p.x < e->obj->mesh.mesh.min.x) e->obj->mesh.mesh.min.x = p.x;
            if (p.y < e->obj->mesh.mesh.min.y) e->obj->mesh.mesh.min.y = p.y;
            if (p.z < e->obj->mesh.mesh.min.z) e->obj->mesh.mesh.min.z = p.z;
            if (p.x > e->obj->mesh.mesh.max.x) e->obj->mesh.mesh.max.x = p.x;
            if (p.y > e->obj->mesh.mesh.max.y) e->obj->mesh.mesh.max.y = p.y;
            if (p.z > e->obj->mesh.mesh.max.z) e->obj->mesh.mesh.max.z = p.z;
        }
        tail[i] = p;
    }
    if (wide && (priorMin.x != e->nativeMin.x || priorMin.y != e->nativeMin.y
                 || priorMin.z != e->nativeMin.z || priorMax.x != e->nativeMax.x
                 || priorMax.y != e->nativeMax.y || priorMax.z != e->nativeMax.z)) {
        if (priorMin.x < e->obj->mesh.mesh.min.x) e->obj->mesh.mesh.min.x = priorMin.x;
        if (priorMin.y < e->obj->mesh.mesh.min.y) e->obj->mesh.mesh.min.y = priorMin.y;
        if (priorMin.z < e->obj->mesh.mesh.min.z) e->obj->mesh.mesh.min.z = priorMin.z;
        if (priorMax.x > e->obj->mesh.mesh.max.x) e->obj->mesh.mesh.max.x = priorMax.x;
        if (priorMax.y > e->obj->mesh.mesh.max.y) e->obj->mesh.mesh.max.y = priorMax.y;
        if (priorMax.z > e->obj->mesh.mesh.max.z) e->obj->mesh.mesh.max.z = priorMax.z;
    }
}

static void mp6_ws_water_sheet_apply(MP6WSExtendEntry *e, float k);
static void mp6_ws_alley_clouds_apply(MP6WSExtendEntry *e, float k);
static void mp6_ws_alley_lava_apply(MP6WSExtendEntry *e, float k);
static void mp6_ws_extend_edge_apply(MP6WSExtendEntry *e, float k);
static void mp6_ws_extend_shape_apply(MP6WSExtendEntry *e, float k);
static void mp6_ws_extend_skirt_apply(MP6WSExtendEntry *e, float k);
static void mp6_ws_extend_repeat_apply(MP6WSExtendEntry *e, float k);

static void mp6_ws_extend_apply(MP6WSExtendEntry *e, float k)
{
    if (e->vtx == NULL || e->obj == NULL || e->obj->mesh.vertex == NULL
        || e->obj->mesh.vertex->data != e->vtx) {
        return; /* buffer no longer ours (paranoia guard) -- never scribble */
    }
    switch (e->mode) {
        case MP6_WS_EXTEND_CLOUDS:
            mp6_ws_alley_clouds_apply(e, k);
            break;
        case MP6_WS_EXTEND_LAVA:
            mp6_ws_alley_lava_apply(e, k);
            break;
        case MP6_WS_EXTEND_WATER_SHEET:
            mp6_ws_water_sheet_apply(e, k);
            break;
        case MP6_WS_EXTEND_TILES:
            mp6_ws_extend_tiles_apply(e, k);
            break;
        case MP6_WS_EXTEND_RING:
        case MP6_WS_EXTEND_RING_REFLECT:
            mp6_ws_extend_ring_apply(e, k);
            break;
        case MP6_WS_EXTEND_PILLAR:
            mp6_ws_extend_pillar_apply(e, k);
            break;
        case MP6_WS_EXTEND_RESULTS:
            mp6_ws_extend_results_apply(e, k);
            break;
        case MP6_WS_EXTEND_EDGE:
        case MP6_WS_EXTEND_SIDES:
        case MP6_WS_EXTEND_SOLID_SIDES:
        case MP6_WS_EXTEND_STRIP_RIM:
        case MP6_WS_EXTEND_FLOOR:
        case MP6_WS_EXTEND_COLOR_RIM:
        case MP6_WS_EXTEND_WALL_EDGES:
        case MP6_WS_EXTEND_FIXED_STRIP:
            mp6_ws_extend_edge_apply(e, k);
            break;
        case MP6_WS_EXTEND_REFLECT_FACES:
            mp6_ws_extend_reflect_faces_apply(e, k);
            break;
        case MP6_WS_EXTEND_SHAPE_MIRROR:
            mp6_ws_extend_shape_apply(e, k);
            break;
        case MP6_WS_EXTEND_SKIRT:
            mp6_ws_extend_skirt_apply(e, k);
            break;
        case MP6_WS_EXTEND_REPEAT_X:
            mp6_ws_extend_repeat_apply(e, k);
            break;
    }
}

/* Face-tail writers, one per treatment (called by mp6_ws_extend_grow with
 * the entry's base counts already final). Every ordinary appended face
 * copies the object's own first native face's mat + nbt (same material batch
 * -- the re-bake merges same-material same-type runs into one GXBegin) and a
 * native corner's normal index; the explicit reflection writer below keeps
 * each source corner's normal index attached to its reversed corner. Color
 * stays -1 (no colour buffer on any of these objects, vtxMode != 5). */
static void mp6_ws_extend_write_faces_quads(MP6WSExtendEntry *e, HSF_FACE *tail, const HSF_FACE *nativeFaces, s32 quadCount)
{
    s16 nrmIdx = nativeFaces[0].index[0].normal;
    s32 q, c;
    for (q = 0; q < quadCount; q++) {
        HSF_FACE *f = &tail[q];
        f->typeSrc = (u16)HSF_FACE_QUAD;
        f->mat = nativeFaces[0].mat;
        f->nbt[0] = nativeFaces[0].nbt[0];
        f->nbt[1] = nativeFaces[0].nbt[1];
        f->nbt[2] = nativeFaces[0].nbt[2];
        for (c = 0; c < 4; c++) {
            f->index[c].vertex = (s16)(e->baseVtx + q * 4 + c);
            f->index[c].normal = nrmIdx;
            f->index[c].color = -1;
            f->index[c].st = (s16)(e->baseSt + q * 4 + c);
        }
    }
}

static void mp6_ws_extend_write_faces_tiles(MP6WSExtendEntry *e, HSF_FACE *tail, const HSF_FACE *nativeFaces)
{
    mp6_ws_extend_write_faces_quads(e, tail, nativeFaces, (s32)e->capL + (s32)e->capR);
    /* The constant u windows are written by the registrar right after the
     * grow swaps the ST buffer live (the writer runs before the swap and
     * cannot see it) -- see mp6_ws_extend_tiles_write_sts(). */
}

/* The tile u windows are constants: day strips sample [0, puL] (u
 * increases with x inside each strip, exactly the periodic continuation
 * u(x) = ((x+halfW)/(2 halfW)) mod puL), night strips [1-puR, 1]. Written
 * ONCE, at registration -- STs never change for tiles afterwards. */
static void mp6_ws_extend_tiles_write_sts(MP6WSExtendEntry *e)
{
    s32 q = 0;
    s16 side, i;
    for (side = 0; side < 2; side++) {
        for (i = 0; i < ((side == 0) ? e->capL : e->capR); i++, q++) {
            HuVec2f *st = e->st + e->baseSt + q * 4;
            if (side == 0) {
                mp6_ws_extend_write_quad_sts(st, 0.0f, e->puL, e->tTop, e->tBot);
            } else {
                mp6_ws_extend_write_quad_sts(st, 1.0f - e->puR, 1.0f, e->tTop, e->tBot);
            }
        }
    }
}

/* HSF QUAD storage is emitted as slots 0,2,3,1. Reflection reverses the
 * geometric winding, so swap source slots 1 and 2 in the stored tail; the
 * emitted sequence is then source 0,1,3,2, the reverse of native 0,2,3,1.
 * ST/normal/color records stay attached to their source corner exactly. */
static void mp6_ws_extend_write_faces_reflect(MP6WSExtendEntry *e, HSF_FACE *tail,
                                               const HSF_FACE *nativeFaces)
{
    static const s16 reverseSlot[4] = {0, 2, 1, 3};
    s32 f;
    for (f = 0; f < e->reflectFaceCount; ++f) {
        const HSF_FACE *source = &nativeFaces[e->reflectFirstFace + f];
        HSF_FACE *out = &tail[f];
        s16 c;
        *out = *source;
        out->typeSrc = (source->typeSrc & ~HSF_FACE_MASK) | HSF_FACE_QUAD;
        for (c = 0; c < 4; ++c) {
            out->index[c] = source->index[reverseSlot[c]];
            out->index[c].vertex = (s16)(e->baseVtx + f * 4 + reverseSlot[c]);
        }
    }
}

static void mp6_ws_extend_write_faces_ring(MP6WSExtendEntry *e, HSF_FACE *tail, const HSF_FACE *nativeFaces)
{
    /* One quad per fan chord: for native TRI [p, q, centre] the ring quad is
         * index = {outer(q), rim q, outer(p), rim p}, each carrying its rim vertex's
         * normal and ST indices. Inner corners are the rim vertices themselves, so
         * the seam is watertight. */
    s32 f;
    for (f = 0; f < MP6_WS_EXTEND_RIM_MAX; f++) {
        const HSF_FACE *tri = &nativeFaces[f];
        HSF_FACE *quad = &tail[f];
        s16 ci = -1, pSlot, qSlot, m, pOut = -1, qOut = -1;
        s16 c;
        for (c = 0; c < 3; c++) {
            BOOL isRim = FALSE;
            for (m = 0; m < e->rimCount; m++) {
                if (e->rimVtx[m] == tri->index[c].vertex) {
                    isRim = TRUE;
                    break;
                }
            }
            if (!isRim) {
                ci = c; /* the fan-centre corner */
            }
        }
        if (ci < 0) {
            continue; /* registration validated this cannot happen */
        }
        pSlot = (s16)((ci + 1) % 3);
        qSlot = (s16)((ci + 2) % 3);
        for (m = 0; m < e->rimCount; m++) {
            if (e->rimVtx[m] == tri->index[pSlot].vertex) pOut = m;
            if (e->rimVtx[m] == tri->index[qSlot].vertex) qOut = m;
        }
        if (pOut < 0 || qOut < 0) {
            continue; /* registration validated this cannot happen */
        }
        quad->typeSrc = (u16)HSF_FACE_QUAD;
        quad->mat = tri->mat;
        quad->nbt[0] = tri->nbt[0];
        quad->nbt[1] = tri->nbt[1];
        quad->nbt[2] = tri->nbt[2];
        quad->index[0].vertex = (s16)(e->baseVtx + qOut);
        quad->index[0].normal = tri->index[qSlot].normal;
        quad->index[0].color = -1;
        quad->index[0].st = e->mode == MP6_WS_EXTEND_RING_REFLECT
            ? (s16)(e->baseSt + e->ringStSlot[f * 2 + 1]) : tri->index[qSlot].st;
        quad->index[1] = tri->index[qSlot];
        quad->index[1].color = -1;
        quad->index[2].vertex = (s16)(e->baseVtx + pOut);
        quad->index[2].normal = tri->index[pSlot].normal;
        quad->index[2].color = -1;
        quad->index[2].st = e->mode == MP6_WS_EXTEND_RING_REFLECT
            ? (s16)(e->baseSt + e->ringStSlot[f * 2]) : tri->index[pSlot].st;
        quad->index[3] = tri->index[pSlot];
        quad->index[3].color = -1;
    }
}

/* --------------------------------------------------------------------------
 * Public registration entry points (spec section 5.1's call shapes).
 * Each: once per (modelId, hsf) pairing -- a repeat call on the same live
 * instance just re-applies from the cached registration; a reused HU3D
 * slot is a fresh registration (grow + re-bake again on the NEW decode).
 * -------------------------------------------------------------------------- */
void mp6_widescreen_extend_tiles(int16_t modelId, const char *objName,
                                 float halfW, int32_t texW,
                                 int32_t periodPxL, int32_t periodPxR, float kCap)
{
    HSF_OBJECT *o = mp6_ws_extend_locate(modelId, objName);
    MP6WSExtendEntry *e;
    float k;

    if (o == NULL) {
        return;
    }
    e = mp6_ws_extend_find(o);
    if (e == NULL) {
        HuVecF *verts = (HuVecF *)o->mesh.vertex->data;
        HSF_FACE *faces = (HSF_FACE *)o->mesh.face->data;
        float minX = verts[0].x, maxX = verts[0].x, minY = verts[0].y, maxY = verts[0].y;
        float tTop = -1.0f, tBot = -1.0f;
        s32 i;
        s16 c;

        if (texW <= 0 || periodPxL <= 0 || periodPxR <= 0 || halfW <= 0.0f || kCap <= 1.0f) {
            mp6_ws_extend_refuse(objName, "bad tile parameters");
            return;
        }
        for (i = 1; i < o->mesh.vertex->count; i++) {
            if (verts[i].x < minX) minX = verts[i].x;
            if (verts[i].x > maxX) maxX = verts[i].x;
            if (verts[i].y < minY) minY = verts[i].y;
            if (verts[i].y > maxY) maxY = verts[i].y;
        }
        /* The measured layout this treatment was designed on (spec 1.1):
         * a symmetric plane spanning exactly +-halfW, split at x=0, QUAD
         * faces, u 0..1 across. Anything else: refuse, never guess. */
        if (minX != -halfW || maxX != halfW) {
            mp6_ws_extend_refuse(objName, "x span != +-halfW");
            return;
        }
        for (i = 0; i < o->mesh.face->count; i++) {
            if ((faces[i].typeSrc & HSF_FACE_MASK) != HSF_FACE_QUAD) {
                mp6_ws_extend_refuse(objName, "non-QUAD native face");
                return;
            }
        }
        /* Read the raw t at the top/bottom edge off the native corner
         * records (raw ST space -- NOT assumed; sora authors t=0 at the
         * TOP edge, measured this session). */
        {
            HuVec2f *sts = (HuVec2f *)o->mesh.st->data;
            for (i = 0; i < o->mesh.face->count; i++) {
                for (c = 0; c < 4; c++) {
                    const HuVecF *pv = &verts[faces[i].index[c].vertex];
                    const HuVec2f *ps = &sts[faces[i].index[c].st];
                    if (pv->y == maxY) tTop = ps->y;
                    if (pv->y == minY) tBot = ps->y;
                }
            }
        }
        if (tTop < 0.0f || tBot < 0.0f || tTop == tBot) {
            mp6_ws_extend_refuse(objName, "could not read edge t values");
            return;
        }
        e = mp6_ws_extend_alloc();
        if (e == NULL) {
            return; /* registry exhausted -- degrade to "no extension" */
        }
        memset(e, 0, sizeof(*e));
        e->modelId = modelId;
        e->hsf = Hu3DData[modelId].hsf;
        e->obj = o;
        e->mode = MP6_WS_EXTEND_TILES;
        e->halfW = halfW;
        e->y0 = minY;
        e->y1 = maxY;
        e->zRef = verts[0].z;
        e->tTop = tTop;
        e->tBot = tBot;
        e->puL = (float)periodPxL / (float)texW;
        e->puR = (float)periodPxR / (float)texW;
        e->tileWL = e->puL * 2.0f * halfW;
        e->tileWR = e->puR * 2.0f * halfW;
        {
            s32 capL = (s32)ceilf(halfW * (kCap - 1.0f) / e->tileWL - 1e-6f);
            s32 capR = (s32)ceilf(halfW * (kCap - 1.0f) / e->tileWR - 1e-6f);
            if (capL > MP6_WS_EXTEND_TILE_CAP_MAX) capL = MP6_WS_EXTEND_TILE_CAP_MAX;
            if (capR > MP6_WS_EXTEND_TILE_CAP_MAX) capR = MP6_WS_EXTEND_TILE_CAP_MAX;
            if (capL < 1) capL = 1;
            if (capR < 1) capR = 1;
            e->capL = (s16)capL;
            e->capR = (s16)capR;
        }
        e->nativeMin = o->mesh.mesh.min;
        e->nativeMax = o->mesh.mesh.max;
        e->baseVtx = o->mesh.vertex->count;
        e->baseSt = o->mesh.st->count;
        if (!mp6_ws_extend_grow(modelId, o, (e->capL + e->capR) * 4, (e->capL + e->capR) * 4,
                                e->capL + e->capR, mp6_ws_extend_write_faces_tiles, e)) {
            e->obj = NULL; /* mark dead: allocation failed, nothing grew */
            e->hsf = NULL;
            return;
        }
        e->vtx = (HuVecF *)o->mesh.vertex->data;
        e->st = (HuVec2f *)o->mesh.st->data;
        mp6_ws_extend_tiles_write_sts(e);
    }
    k = mp6_widescreen_scale_factor();
    mp6_ws_extend_apply(e, k);
    GXInvalidateVtxCache();
}

/* Append one reflected copy of an explicitly-authored QUAD face range. The
 * seam vertices define an oblique XZ edge; its vertical plane is the mirror
 * plane. This is deliberately index/range driven rather than a mesh-wide
 * boundary heuristic: callers must identify the authored tail themselves. */
void mp6_widescreen_extend_reflected_face_range(int16_t modelId, const char *objName,
                                                int32_t firstFace, int32_t lastFace,
                                                int16_t seamVertexA, int16_t seamVertexB)
{
    const float eps = 0.05f;
    static const int emissionOrder[4] = {0, 2, 3, 1};
    HSF_OBJECT *o = mp6_ws_extend_locate(modelId, objName);
    MP6WSExtendEntry *e;
    MP6WSExtendEntry pending;
    MP6WSExtendEntry *previous;
    HuVecF *vertices;
    HuVec2f *uvs;
    HSF_FACE *faces;
    s32 faceCount;
    s32 f;
    int sideSign = 0;
    int capEdges = 0;
    BOOL foundA = FALSE, foundB = FALSE;
    float dx, dz, seamLength;

    if (o == NULL) return;
    e = mp6_ws_extend_find_mode(o, MP6_WS_EXTEND_REFLECT_FACES);
    if (e != NULL) {
        mp6_ws_extend_reflect_faces_apply(e, mp6_widescreen_scale_factor());
        GXInvalidateVtxCache();
        return;
    }
    if (firstFace < 0 || lastFace < firstFace || lastFace >= o->mesh.face->count) {
        mp6_ws_extend_refuse(objName, "reflected face range out of bounds");
        return;
    }
    faceCount = lastFace - firstFace + 1;
    if (faceCount <= 0 || faceCount > MP6_WS_EXTEND_REFLECT_FACE_MAX
        || o->mesh.vertex->count + faceCount * 4 > 32767
        || o->mesh.face->count + faceCount > 32767) {
        mp6_ws_extend_refuse(objName, "reflected face range too large");
        return;
    }
    if (seamVertexA < 0 || seamVertexB < 0 || seamVertexA == seamVertexB
        || seamVertexA >= o->mesh.vertex->count || seamVertexB >= o->mesh.vertex->count) {
        mp6_ws_extend_refuse(objName, "invalid reflected seam vertices");
        return;
    }
    /* The source is local XZ art. A rotated/scaled base transform would make
     * an XZ reflection no longer describe the authored end-cap plane. */
    if (fabsf(o->mesh.base.rot.x) > eps || fabsf(o->mesh.base.rot.y) > eps
        || fabsf(o->mesh.base.rot.z) > eps || fabsf(o->mesh.base.scale.x - 1.0f) > eps
        || fabsf(o->mesh.base.scale.y - 1.0f) > eps || fabsf(o->mesh.base.scale.z - 1.0f) > eps) {
        mp6_ws_extend_refuse(objName, "reflected seam needs identity mesh transform");
        return;
    }

    vertices = (HuVecF *)o->mesh.vertex->data;
    uvs = (HuVec2f *)o->mesh.st->data;
    faces = (HSF_FACE *)o->mesh.face->data;
    if (!isfinite(vertices[seamVertexA].x) || !isfinite(vertices[seamVertexA].y)
        || !isfinite(vertices[seamVertexA].z) || !isfinite(vertices[seamVertexB].x)
        || !isfinite(vertices[seamVertexB].y) || !isfinite(vertices[seamVertexB].z)
        || fabsf(vertices[seamVertexA].y - vertices[seamVertexB].y) > eps) {
        mp6_ws_extend_refuse(objName, "reflected seam is not a finite XZ edge");
        return;
    }
    dx = vertices[seamVertexB].x - vertices[seamVertexA].x;
    dz = vertices[seamVertexB].z - vertices[seamVertexA].z;
    seamLength = sqrtf(dx * dx + dz * dz);
    if (!isfinite(seamLength) || seamLength <= eps) {
        mp6_ws_extend_refuse(objName, "reflected seam edge is degenerate");
        return;
    }

    memset(&pending, 0, sizeof(pending));
    pending.reflectSeamApos = vertices[seamVertexA];
    pending.reflectSeamBpos = vertices[seamVertexB];
    pending.reflectPlaneNx = -dz / seamLength;
    pending.reflectPlaneNz = dx / seamLength;
    for (f = 0; f < faceCount; ++f) {
        HSF_FACE *face = &faces[firstFace + f];
        int c;
        if ((face->typeSrc & HSF_FACE_MASK) != HSF_FACE_QUAD) {
            mp6_ws_extend_refuse(objName, "reflected range contains non-QUAD face");
            return;
        }
        for (c = 0; c < 4; ++c) {
            HSF_FACE_INDEX id = face->index[c];
            HuVecF p;
            float distance;
            if (id.vertex < 0 || id.vertex >= o->mesh.vertex->count
                || id.st < 0 || id.st >= o->mesh.st->count
                || id.normal < 0 || id.normal >= o->mesh.normal->count) {
                mp6_ws_extend_refuse(objName, "reflected range contains invalid index");
                return;
            }
            p = vertices[id.vertex];
            if (!isfinite(p.x) || !isfinite(p.y) || !isfinite(p.z)
                || !isfinite(uvs[id.st].x) || !isfinite(uvs[id.st].y)) {
                mp6_ws_extend_refuse(objName, "reflected range contains non-finite data");
                return;
            }
            if (fabsf(p.y - pending.reflectSeamApos.y) > eps) {
                mp6_ws_extend_refuse(objName, "reflected range is not flat XZ art");
                return;
            }
            {
                HuVecF n;
                if (Hu3DData[modelId].hsf->cenvNum != 0) {
                    n = ((HuVecF *)o->mesh.normal->data)[id.normal];
                } else {
                    HSF_S8VEC *packed = (HSF_S8VEC *)o->mesh.normal->data;
                    /* GX's packed normal stream is signed 8-bit fixed point
                     * (six fractional bits); decode it before applying the
                     * same vertical-flat-art guard used for F32 normals. */
                    n.x = (float)packed[id.normal].x / 64.0f;
                    n.y = (float)packed[id.normal].y / 64.0f;
                    n.z = (float)packed[id.normal].z / 64.0f;
                }
                /* The packed stream may carry a 127 magnitude while F32
                 * assets usually carry a unit normal; compare direction,
                 * not length, and reject only a missing Y direction. */
                if (!isfinite(n.x) || !isfinite(n.y) || !isfinite(n.z)
                    || fabsf(n.y) <= eps
                    || fabsf(n.x) > eps * fabsf(n.y)
                    || fabsf(n.z) > eps * fabsf(n.y)) {
                    mp6_ws_extend_refuse(objName, "reflected range normal is not vertical");
                    return;
                }
            }
            pending.reflectSourcePos[f * 4 + c] = p;
            if (id.vertex == seamVertexA) foundA = TRUE;
            if (id.vertex == seamVertexB) foundB = TRUE;
            distance = (p.x - pending.reflectSeamApos.x) * pending.reflectPlaneNx
                     + (p.z - pending.reflectSeamApos.z) * pending.reflectPlaneNz;
            if (fabsf(distance) > eps) {
                int thisSide = distance > 0.0f ? 1 : -1;
                if (sideSign == 0) sideSign = thisSide;
                else if (sideSign != thisSide) {
                    mp6_ws_extend_refuse(objName, "reflected range crosses seam plane");
                    return;
                }
            }
        }
        for (c = 0; c < 4; ++c) {
            int a = emissionOrder[c], b = emissionOrder[(c + 1) % 4];
            s16 va = face->index[a].vertex, vb = face->index[b].vertex;
            if ((va == seamVertexA && vb == seamVertexB)
                || (va == seamVertexB && vb == seamVertexA)) {
                ++capEdges;
            }
        }
    }
    if (!foundA || !foundB || capEdges != 1 || sideSign == 0) {
        mp6_ws_extend_refuse(objName, "reflected range has no unique authored end-cap");
        return;
    }

    previous = mp6_ws_extend_find(o);
    pending.modelId = modelId;
    pending.hsf = Hu3DData[modelId].hsf;
    pending.obj = o;
    pending.mode = MP6_WS_EXTEND_REFLECT_FACES;
    pending.reflectFirstFace = firstFace;
    pending.reflectFaceCount = (s16)faceCount;
    pending.reflectSeamA = seamVertexA;
    pending.reflectSeamB = seamVertexB;
    pending.baseVtx = o->mesh.vertex->count;
    pending.baseSt = o->mesh.st->count;
    if (previous != NULL) {
        pending.nativeMin = previous->nativeMin;
        pending.nativeMax = previous->nativeMax;
    } else {
        pending.nativeMin = o->mesh.mesh.min;
        pending.nativeMax = o->mesh.mesh.max;
    }
    e = mp6_ws_extend_alloc();
    if (e == NULL) return;
    *e = pending;
    if (!mp6_ws_extend_grow(modelId, o, faceCount * 4, 0, faceCount,
                            mp6_ws_extend_write_faces_reflect, e)) {
        e->obj = NULL;
        e->hsf = NULL;
        return;
    }
    e->vtx = (HuVecF *)o->mesh.vertex->data;
    e->st = (HuVec2f *)o->mesh.st->data;
    mp6_ws_extend_reflect_faces_apply(e, mp6_widescreen_scale_factor());
    GXInvalidateVtxCache();
}

/* Reflect a single finite XY billboard at its authored left/right edge.
 * Unlike extrapolating a sloped rim, reflection preserves both the painted
 * hill silhouette and its texel density. Non-unit axis scales are harmless;
 * rotated, nonplanar, skinned or multi-face art is deliberately not accepted. */
void mp6_widescreen_extend_billboard_mirror(int16_t modelId, const char *objName, int side)
{
    const float eps = 0.05f;
    const int order[4] = {0, 2, 3, 1};
    HSF_OBJECT *o = mp6_ws_extend_locate(modelId, objName);
    MP6WSExtendEntry pending = {0}, *e;
    HuVecF *v;
    HuVec2f *uv;
    HSF_FACE *f;
    float lo, hi;
    int seam[2], count = 0, edgeCount = 0;
    if (!o || (side != -1 && side != 1)) return;
    e = mp6_ws_extend_find_mode(o, MP6_WS_EXTEND_REFLECT_FACES);
    if (e) {
        mp6_ws_extend_reflect_faces_apply(e, mp6_widescreen_scale_factor());
        GXInvalidateVtxCache();
        return;
    }
    if (mp6_ws_extend_find(o) || o->mesh.vertex->count != 4 || o->mesh.face->count != 1
        || fabsf(o->mesh.base.rot.x) > eps || fabsf(o->mesh.base.rot.y) > eps
        || fabsf(o->mesh.base.rot.z) > eps) return;
    v = o->mesh.vertex->data; uv = o->mesh.st->data; f = o->mesh.face->data;
    if ((f->typeSrc & HSF_FACE_MASK) != HSF_FACE_QUAD) return;
    lo = hi = v[0].x;
    for (int i = 0; i < 4; ++i) {
        HSF_FACE_INDEX id = f->index[i];
        HuVecF n;
        if (id.vertex < 0 || id.vertex >= 4 || id.st < 0 || id.st >= o->mesh.st->count
            || id.normal < 0 || id.normal >= o->mesh.normal->count) return;
        if (!isfinite(v[i].x) || !isfinite(v[i].y) || !isfinite(v[i].z)
            || fabsf(v[i].z - v[0].z) > eps
            || !isfinite(uv[id.st].x) || !isfinite(uv[id.st].y)) return;
        if (Hu3DData[modelId].hsf->cenvNum) n = ((HuVecF *)o->mesh.normal->data)[id.normal];
        else {
            HSF_S8VEC p = ((HSF_S8VEC *)o->mesh.normal->data)[id.normal];
            n = (HuVecF){p.x / 64.0f, p.y / 64.0f, p.z / 64.0f};
        }
        if (!isfinite(n.x) || !isfinite(n.y) || !isfinite(n.z) || fabsf(n.z) <= eps
            || fabsf(n.x) > eps * fabsf(n.z) || fabsf(n.y) > eps * fabsf(n.z)) return;
        pending.reflectSourcePos[i] = v[id.vertex];
        lo = fminf(lo, v[i].x); hi = fmaxf(hi, v[i].x);
    }
    if (hi - lo <= eps) return;
    for (int i = 0; i < 4; ++i) {
        if (fabsf(v[i].x - (side < 0 ? lo : hi)) <= eps) {
            if (count == 2) return;
            seam[count++] = i;
        }
        int a = f->index[order[i]].vertex, b = f->index[order[(i+1)%4]].vertex;
        if (fabsf(v[a].x - (side < 0 ? lo : hi)) <= eps
            && fabsf(v[b].x - (side < 0 ? lo : hi)) <= eps) ++edgeCount;
    }
    if (count != 2 || edgeCount != 1 || fabsf(v[seam[0]].y - v[seam[1]].y) <= eps) return;
    pending.modelId = modelId; pending.hsf = Hu3DData[modelId].hsf; pending.obj = o;
    pending.mode = MP6_WS_EXTEND_REFLECT_FACES; pending.reflectFaceCount = 1;
    pending.reflectSeamApos = v[seam[0]]; pending.reflectSeamBpos = v[seam[1]];
    pending.reflectPlaneNx = 1.0f;
    pending.baseVtx = 4; pending.baseSt = o->mesh.st->count;
    pending.nativeMin = o->mesh.mesh.min; pending.nativeMax = o->mesh.mesh.max;
    e = mp6_ws_extend_alloc();
    if (!e) return;
    *e = pending;
    if (!mp6_ws_extend_grow(modelId, o, 4, 0, 1, mp6_ws_extend_write_faces_reflect, e)) {
        e->obj = NULL; e->hsf = NULL; return;
    }
    e->vtx = o->mesh.vertex->data; e->st = o->mesh.st->data;
    mp6_ws_extend_reflect_faces_apply(e, mp6_widescreen_scale_factor());
    GXInvalidateVtxCache();
}

/* Boundary-edge extension: QUAD order is 0,2,3,1 in the engine. Adding
 * B,A,A',B' outside an A->B boundary keeps the native face's winding.
 * This only accepts rectangular, axis-aligned boundary edges with real
 * inward neighbours. Native positions, UVs, materials and collision data
 * are never changed. Metadata contains only values and arena pointers. */
static float mp6_ws_edge_coord(HuVecF p, int axis)
{
    return axis == 0 ? p.x : axis == 1 ? p.y : p.z;
}

static BOOL mp6_ws_fixed_rim(const MP6WSExtendEntry *e)
{
    return e->mode == MP6_WS_EXTEND_FLOOR || e->mode == MP6_WS_EXTEND_STRIP_RIM ||
           e->mode == MP6_WS_EXTEND_CLOUDS || e->mode == MP6_WS_EXTEND_LAVA ||
           e->mode == MP6_WS_EXTEND_SKIRT || e->mode == MP6_WS_EXTEND_FIXED_STRIP ||
           e->mode == MP6_WS_EXTEND_WATER_SHEET ||
           (e->mode == MP6_WS_EXTEND_COLOR_RIM && e->edgeAxis == 1);
}

static void mp6_ws_extend_edge_apply(MP6WSExtendEntry *e, float k)
{
    if (mp6_ws_fixed_rim(e) && e->rimApplied && e->lastRimScale == k) return;
    float distance = (k - 1 > e->edgeOverscan ? k - 1 : e->edgeOverscan) * e->edgeReach;
    /* Fixed strips unfold completely or collapse onto their initial edge. */
    if (e->mode == MP6_WS_EXTEND_FIXED_STRIP)
        distance = k > 1.0f && k > e->fixedStripMin ? 1.0f : 0.0f;
    if (e->cliffTile)
        e->cliffTile->wrapS = e->cliffTile->wrapT = distance > 0 ? GX_REPEAT : GX_CLAMP;
    /* Move only the original seams. An unrelated UV can have exactly
     * the inset value. Never move it when returning to a narrow view. */
    for (int i = 0; i < e->baySeamCount; ++i) {
        float *u = &e->st[e->baySeam[i]].x;
        const float inset = distance ? fabsf(e->bayInset) : 0;
        *u = *u > 0.5f ? 1 - inset : inset;
    }
    e->obj->mesh.mesh.min = e->nativeMin;
    e->obj->mesh.mesh.max = e->nativeMax;
    for (int i = 0; i < e->edgeCount; ++i) {
        MP6WSEdge *edge = &e->edges[i];
        for (int j = 0; j < 2; ++j) {
            float move = distance, uvDistance = distance;
            if (e->edgeUVLimit && uvDistance > e->edgeUVLimit)
                uvDistance = e->edgeUVLimit;
            if (e->edgeTiled) {
                move = copysignf(fminf(fabsf(distance), edge->tileOffset[j] + edge->tileSpan[j]), distance);
                uvDistance = fmaxf(0, fminf(fabsf(distance) - edge->tileOffset[j], edge->tileSpan[j]));
            }
            HuVecF p = edge->pos[j];
            if (e->edgeSloped) {
                p.x += move * edge->posSlope[j].x;
                p.y += move * edge->posSlope[j].y;
                p.z += move * edge->posSlope[j].z;
                /* Beyond 2.4:1 (1.8 times 4:3), the outside rays look
                 * along the wall. Turn the added panels toward the camera
                 * together, keeping the original seam and every join fixed. */
                if (e->cliffTile && k > 1.8f)
                    p.z += (k - 1.8f) * fabsf(edge->posSlope[j].x);
            }
            else if (e->mode == MP6_WS_EXTEND_FLOOR) {
                p.x += (p.x - e->floorCenterX) * distance;
                p.z += (p.z - e->floorCenterZ) * distance;
            }
            else if (e->mode == MP6_WS_EXTEND_COLOR_RIM || e->mode == MP6_WS_EXTEND_SIDES ||
                     e->mode == MP6_WS_EXTEND_WALL_EDGES ||
                     e->mode == MP6_WS_EXTEND_SOLID_SIDES)
                p.x += (p.x - e->floorCenterX) * distance;
            else if (e->edgeAxis == 0) p.x += distance;
            else if (e->edgeAxis == 1) p.y += distance;
            else p.z += distance;
            if (e->mode == MP6_WS_EXTEND_COLOR_RIM &&
                e->colorBottomY < e->colorNativeBottomY &&
                fabsf(p.y - e->colorNativeBottomY) < 0.01f)
                p.y = e->colorBottomY;
            e->vtx[e->baseVtx + i * 2 + j] = p;
            if (e->mode != MP6_WS_EXTEND_COLOR_RIM && e->mode != MP6_WS_EXTEND_SOLID_SIDES) {
                int stIndex = e->baseSt + i * 2 + j;
                if (e->edgeTiled) {
                    e->st[e->baseSt + i * 4 + j] = edge->tileInnerUV[j];
                    stIndex = e->baseSt + i * 4 + 2 + j;
                }
                HuVec2f uv = edge->uv[j];
                if (e->skyInsetU || e->skyInsetV) {
                    if (k > 1) {
                        if (e->skyInsetU && edge->posSlope[j].x)
                            uv.x = edge->posSlope[j].x > 0 ? 1 - e->skyInsetU : e->skyInsetU;
                        if (e->skyInsetV && edge->posSlope[j].y > 0) uv.y = e->skyInsetV;
                    }
                    e->st[edge->sourceIndex[j].st] = uv;
                }
                e->st[stIndex].x = uv.x + uvDistance * edge->uvSlope[j].x;
                e->st[stIndex].y = uv.y + uvDistance * edge->uvSlope[j].y;
            }
            HuVecF *lo = &e->obj->mesh.mesh.min, *hi = &e->obj->mesh.mesh.max;
            if (p.x < lo->x) lo->x = p.x;
            if (p.y < lo->y) lo->y = p.y;
            if (p.z < lo->z) lo->z = p.z;
            if (p.x > hi->x) hi->x = p.x;
            if (p.y > hi->y) hi->y = p.y;
            if (p.z > hi->z) hi->z = p.z;
        }
    }
    if (e->castleRim) {
        /* Face 9 is the last full panel. Its two sides have opposite local
         * Z directions. Copy each live row, including a partial top tile,
         * and use the same seam coordinate on both sides of each joint. */
        const HSF_BUFFER *fb = e->obj->mesh.face;
        const HSF_FACE *base = fb->data;
        const HSF_FACE *rim = base + fb->count - MP6_WS_CASTLE_FACES - e->edgeCount + e->castleRim - 1;
        const float end = e->vtx[1].z, step = end - e->vtx[8].z;
        HuVecF *out = e->vtx + e->baseVtx + e->edgeCount * 2;
        for (int i = 0; i < MP6_WS_CASTLE_FACES; ++i) {
            int row = i % MP6_WS_CASTLE_ROWS;
            const HSF_FACE *src = row ? &rim[row - 1] : &base[9];
            for (int j = 0; j < 4; ++j) {
                HuVecF p = e->vtx[src->index[j].vertex];
                int column = i / MP6_WS_CASTLE_ROWS + (fabsf(p.z - end) < 0.01f);
                p.z = k > 1.65f ? end + column * step : end;
                *out++ = p;
            }
        }
        if (k > 1.65f) {
            float limit = end + MP6_WS_CASTLE_COLUMNS * step;
            if (limit < e->obj->mesh.mesh.min.z) e->obj->mesh.mesh.min.z = limit;
            if (limit > e->obj->mesh.mesh.max.z) e->obj->mesh.mesh.max.z = limit;
        }
    }
    if (mp6_ws_fixed_rim(e)) {
        e->lastRimScale = k;
        e->rimApplied = TRUE;
    }
}

static void mp6_ws_extend_write_faces_edge(MP6WSExtendEntry *e, HSF_FACE *tail,
                                          const HSF_FACE *nativeFaces)
{
    for (int i = 0; i < e->edgeCount; ++i) {
        MP6WSEdge *edge = &e->edges[i];
        const HSF_FACE *source = &nativeFaces[edge->face];
        tail[i] = *source;
        tail[i].typeSrc = (source->typeSrc & ~HSF_FACE_MASK) | HSF_FACE_QUAD;
        tail[i].index[0] = source->index[edge->corner[1]]; /* B */
        tail[i].index[2] = source->index[edge->corner[0]]; /* A */
        if (e->edgeTiled || e->mode == MP6_WS_EXTEND_SOLID_SIDES ||
            e->mode == MP6_WS_EXTEND_STRIP_RIM || e->mode == MP6_WS_EXTEND_LAVA) {
            tail[i].index[0] = edge->sourceIndex[1];
            tail[i].index[2] = edge->sourceIndex[0];
        }
        if (e->edgeTiled) {
            tail[i].index[0].st = (s16)(e->baseSt + i * 4 + 1);
            tail[i].index[2].st = (s16)(e->baseSt + i * 4);
        }
        tail[i].index[3] = tail[i].index[2];              /* A' */
        tail[i].index[1] = tail[i].index[0];              /* B' */
        tail[i].index[3].vertex = (s16)(e->baseVtx + i * 2);
        if (e->mode != MP6_WS_EXTEND_COLOR_RIM && e->mode != MP6_WS_EXTEND_SOLID_SIDES)
            tail[i].index[3].st = (s16)(e->baseSt + i * (e->edgeTiled ? 4 : 2) + (e->edgeTiled ? 2 : 0));
        tail[i].index[1].vertex = (s16)(e->baseVtx + i * 2 + 1);
        if (e->mode != MP6_WS_EXTEND_COLOR_RIM && e->mode != MP6_WS_EXTEND_SOLID_SIDES)
            tail[i].index[1].st = (s16)(e->baseSt + i * (e->edgeTiled ? 4 : 2) + (e->edgeTiled ? 3 : 1));
    }
    if (e->castleRim) {
        /* Keep the original winding, normals, vertex colors and atlas
         * coordinates. Only positions need their own storage. */
        HSF_FACE *extra = tail + e->edgeCount;
        int vertex = e->baseVtx + e->edgeCount * 2;
        for (int i = 0; i < MP6_WS_CASTLE_FACES; ++i) {
            int row = i % MP6_WS_CASTLE_ROWS;
            extra[i] = row ? tail[e->castleRim + row - 2] : nativeFaces[9];
            for (int j = 0; j < 4; ++j)
                extra[i].index[j].vertex = (s16)vertex++;
        }
    }
}

/* Set only around mp6_widescreen_extend_mirror_tiled_rim's call (tiled only):
 * every other tile runs back across the boundary band, so neighbouring tiles
 * meet on the same texels (no seam). */
static BOOL g_mp6WsRectMirrorTiles;

static void mp6_ws_extend_rect_mode(int16_t modelId, const char *objName, int occurrence, int axis,
                               float boundary, float span, BOOL bothSides, BOOL mirror,
                               int material, BOOL sloped, float tolerance, BOOL tiled, BOOL castle)
{
    const BOOL mirrorTiles = g_mp6WsRectMirrorTiles;
    if (axis < 0 || axis > 2 || !isfinite(boundary) || !isfinite(span) || span < 0) return;
    if (!isfinite(tolerance) || tolerance < 0.01f || tolerance > 1.0f) return;
    HSF_OBJECT *o = mp6_ws_extend_locate_mesh_at(modelId, objName, TRUE, occurrence);
    if (!o) return;
    MP6WSExtendEntry *e = mp6_ws_extend_find(o);
    if (e) {
        if (e->mode == MP6_WS_EXTEND_EDGE || e->mode == MP6_WS_EXTEND_SIDES)
            mp6_ws_extend_edge_apply(e, mp6_widescreen_scale_factor());
        return;
    }
    MP6WSExtendEntry pending = {0};
    HuVecF *vertices = o->mesh.vertex->data;
    HuVec2f *uvs = o->mesh.st->data;
    HSF_FACE *faces = o->mesh.face->data;
    float lo = mp6_ws_edge_coord(vertices[0], axis), hi = lo;
    for (s32 i = 0; i < o->mesh.vertex->count; ++i) {
        if (!isfinite(vertices[i].x) || !isfinite(vertices[i].y) || !isfinite(vertices[i].z)) return;
        float coord = mp6_ws_edge_coord(vertices[i], axis);
        if (coord < lo) lo = coord;
        if (coord > hi) hi = coord;
    }
    /* A mixed mesh can contain foreground paths beyond the floor's edge.
     * Derive the selected surface's bounds from its own face corners only. */
    if (material >= 0) {
        BOOL found = FALSE;
        for (s32 f = 0; f < o->mesh.face->count; ++f) {
            HSF_FACE *face = &faces[f];
            if ((face->mat & 0xFFF) != material) continue;
            if ((face->typeSrc & HSF_FACE_MASK) != HSF_FACE_QUAD) return;
            for (int c = 0; c < 4; ++c) {
                s16 index = face->index[c].vertex;
                if (index < 0 || index >= o->mesh.vertex->count) return;
                float coord = mp6_ws_edge_coord(vertices[index], axis);
                if (!found) { lo = hi = coord; found = TRUE; }
                if (coord < lo) lo = coord;
                if (coord > hi) hi = coord;
            }
        }
        if (!found) return;
    }
    if (hi - lo < 0.01f) return;
    if (bothSides) { pending.edgeReach = 1; pending.floorCenterX = (hi + lo) * 0.5f; }
    else if (fabsf(boundary - hi) < tolerance) pending.edgeReach = hi - lo;
    else if (fabsf(boundary - lo) < tolerance) pending.edgeReach = lo - hi;
    else { mp6_ws_extend_refuse(objName, "boundary is not an outer plane"); return; }
    if (span > 0) pending.edgeReach = copysignf(span, pending.edgeReach);
    const int order[4] = {0, 2, 3, 1};
    for (s32 f = 0; f < o->mesh.face->count; ++f) {
        HSF_FACE *face = &faces[f];
        if (material >= 0 && (face->mat & 0xFFF) != material) continue;
        if ((face->typeSrc & HSF_FACE_MASK) != HSF_FACE_QUAD) continue;
        for (int c = 0; c < 4; ++c) {
            if (face->index[c].vertex < 0 || face->index[c].vertex >= o->mesh.vertex->count ||
                face->index[c].st < 0 || face->index[c].st >= o->mesh.st->count) {
                mp6_ws_extend_refuse(objName, "invalid quad indices"); return;
            }
        }
        for (int c = 0; c < 4; ++c) {
            int a = order[c], b = order[(c + 1) % 4];
            int inner[2] = {order[(c + 3) % 4], order[(c + 2) % 4]};
            int outer[2] = {a, b};
            float plane = boundary, reach = pending.edgeReach;
            if (bothSides) {
                float coord = vertices[face->index[a].vertex].x;
                if (fabsf(coord - lo) < 0.01f) plane = lo;
                else if (fabsf(coord - hi) < 0.01f) plane = hi;
                else continue;
                reach = plane - pending.floorCenterX;
            }
            if (fabsf(mp6_ws_edge_coord(vertices[face->index[a].vertex], axis) - plane) > tolerance ||
                fabsf(mp6_ws_edge_coord(vertices[face->index[b].vertex], axis) - plane) > tolerance) continue;
            MP6WSEdge edge = {0};
            HuVec2f insideUV[2];
            float tileSpan[2] = {0};
            int valid = 1;
            edge.face = f;
            for (int j = 0; j < 2; ++j) {
                HuVecF p = vertices[face->index[outer[j]].vertex];
                HuVecF q = vertices[face->index[inner[j]].vertex];
                float span = mp6_ws_edge_coord(p, axis) - mp6_ws_edge_coord(q, axis);
                if (span * reach <= 0.01f) { valid = 0; break; }
                /* The extension stays in the source surface's plane. */
                if (!sloped && ((axis != 0 && fabsf(p.x - q.x) > 0.01f) ||
                    (axis != 1 && fabsf(p.y - q.y) > 0.01f) ||
                    (axis != 2 && fabsf(p.z - q.z) > 0.01f))) { valid = 0; break; }
                edge.corner[j] = outer[j]; edge.pos[j] = p;
                if (sloped) {
                    edge.posSlope[j].x = (p.x - q.x) / span;
                    edge.posSlope[j].y = (p.y - q.y) / span;
                    edge.posSlope[j].z = (p.z - q.z) / span;
                    if (bothSides) {
                        float direction = copysignf(1.0f, reach);
                        edge.posSlope[j].x *= direction;
                        edge.posSlope[j].y *= direction;
                        edge.posSlope[j].z *= direction;
                    }
                }
                edge.uv[j] = uvs[face->index[outer[j]].st];
                HuVec2f innerUV = uvs[face->index[inner[j]].st];
                insideUV[j] = innerUV;
                tileSpan[j] = fabsf(span);
                if (!isfinite(edge.uv[j].x) || !isfinite(edge.uv[j].y) ||
                    !isfinite(innerUV.x) || !isfinite(innerUV.y)) return;
                edge.uvSlope[j].x = (edge.uv[j].x - innerUV.x) / span;
                edge.uvSlope[j].y = (edge.uv[j].y - innerUV.y) / span;
                if (bothSides) {
                    float rate = reach * (mirror ? -1 : 1);
                    edge.uvSlope[j].x *= rate; edge.uvSlope[j].y *= rate;
                }
                else if (mirror) {
                    edge.uvSlope[j].x = -edge.uvSlope[j].x;
                    edge.uvSlope[j].y = -edge.uvSlope[j].y;
                }
            }
            if (!valid) continue;
            if (tiled) {
                /* Eight native-density repeated tiles, grown one at a time.
                 * Each tile stays inside the authored atlas band; extrapolating
                 * one huge CLAMP quad would smear the brickwork at its edge.
                 * Independent ST corners retain the source end/start joint:
                 * reflecting across an atlas endpoint erases concrete seams. */
                if (pending.edgeCount + 8 > MP6_WS_EXTEND_EDGE_MAX ||
                    tileSpan[0] < 0.01f || tileSpan[1] < 0.01f) {
                    mp6_ws_extend_refuse(objName, "tiled boundary exceeds capacity or has a degenerate span");
                    return;
                }
                if (castle && f == 9 && o->mesh.vertex->count == 24 && o->mesh.face->count == 12 &&
                    ((face->index[a].vertex == 1 && face->index[b].vertex == 8) ||
                     (face->index[a].vertex == 8 && face->index[b].vertex == 1))) {
                    pending.castleRim = (s16)(pending.edgeCount + 1);
                }
                for (int tile = 0; tile < 8; ++tile) {
                    MP6WSEdge copy = edge;
                    for (int j = 0; j < 2; ++j) {
                        /* Shared source vertices must retain identical tile
                         * seams even when adjacent profile spans differ. */
                        copy.tileOffset[j] = tile * tileSpan[j];
                        copy.tileSpan[j] = tileSpan[j];
                        copy.sourceIndex[j] = face->index[outer[j]];
                        if (tile) {
                            copy.sourceIndex[j].vertex = (s16)(o->mesh.vertex->count + (pending.edgeCount-1)*2+j);
                        }
                        copy.tileInnerUV[j] = copy.uv[j] = insideUV[j];
                        copy.uvSlope[j].x = (edge.uv[j].x-insideUV[j].x) / tileSpan[j];
                        copy.uvSlope[j].y = (edge.uv[j].y-insideUV[j].y) / tileSpan[j];
                        if (mirrorTiles && (tile & 1) == 0) {
                            copy.tileInnerUV[j] = copy.uv[j] = edge.uv[j];
                            copy.uvSlope[j].x = -copy.uvSlope[j].x;
                            copy.uvSlope[j].y = -copy.uvSlope[j].y;
                        }
                    }
                    pending.edges[pending.edgeCount++] = copy;
                }
                continue;
            }
            if (pending.edgeCount == MP6_WS_EXTEND_EDGE_MAX) {
                mp6_ws_extend_refuse(objName, "too many boundary edges"); return;
            }
            pending.edges[pending.edgeCount++] = edge;
        }
    }
    if (!pending.edgeCount) { mp6_ws_extend_refuse(objName, "no rectangular boundary edges"); return; }
    const int extra = pending.castleRim ? MP6_WS_CASTLE_FACES : 0;
    if (o->mesh.vertex->count + pending.edgeCount * 2 + extra * 4 > 32767 ||
        o->mesh.st->count + pending.edgeCount * (tiled ? 4 : 2) > 32767) return;
    e = mp6_ws_extend_alloc();
    if (!e) return;
    pending.modelId = modelId; pending.hsf = Hu3DData[modelId].hsf;
    pending.obj = o; pending.mode = bothSides ? MP6_WS_EXTEND_SIDES : MP6_WS_EXTEND_EDGE; pending.edgeAxis = axis;
    pending.edgeSloped = sloped;
    pending.edgeTiled = tiled;
    pending.baseVtx = o->mesh.vertex->count; pending.baseSt = o->mesh.st->count;
    pending.nativeMin = o->mesh.mesh.min; pending.nativeMax = o->mesh.mesh.max;
    *e = pending;
    if (!mp6_ws_extend_grow(modelId, o, e->edgeCount * 2 + extra * 4, e->edgeCount * (tiled ? 4 : 2),
                            e->edgeCount + extra, mp6_ws_extend_write_faces_edge, e)) {
        e->obj = NULL; e->hsf = NULL; return;
    }
    e->vtx = o->mesh.vertex->data; e->st = o->mesh.st->data;
    mp6_ws_extend_edge_apply(e, mp6_widescreen_scale_factor());
    GXInvalidateVtxCache();
}

void mp6_widescreen_extend_castle_walls(int16_t modelId)
{
    /* The first cube23 is the lower wall. Both upper walls have the same
     * panel layout, rotated opposite ways along the hall. */
    mp6_ws_extend_rect_mode(modelId, "cube23", 1, 1, 1128.73f, 0, FALSE, FALSE,
                            -1, TRUE, 1.0f, TRUE, TRUE);
    mp6_ws_extend_rect_mode(modelId, "cube30", 0, 1, 1128.73f, 0, FALSE, FALSE,
                            -1, TRUE, 1.0f, TRUE, TRUE);
}

void mp6_widescreen_extend_mirror_tiled_rim(int16_t modelId, const char *objName,
                                            int axis, float boundary, float reach, float tolerance)
{
    g_mp6WsRectMirrorTiles = TRUE;
    mp6_ws_extend_rect_mode(modelId, objName, 0, axis, boundary, reach, FALSE, FALSE,
                            -1, TRUE, tolerance, TRUE, FALSE);
    g_mp6WsRectMirrorTiles = FALSE;
}

static void mp6_ws_extend_rect(int16_t modelId, const char *objName, int axis,
                               float boundary, float span, BOOL bothSides, BOOL mirror,
                               int material, BOOL sloped)
{
    mp6_ws_extend_rect_mode(modelId, objName, 0, axis, boundary, span,
                            bothSides, mirror, material, sloped, 0.01f, FALSE, FALSE);
}

void mp6_widescreen_extend_tiled_sloped_rim(int16_t modelId, const char *objName,
                                           int axis, float boundary, float reach, float tolerance)
{
    mp6_ws_extend_rect_mode(modelId, objName, 0, axis, boundary, reach, FALSE, FALSE,
                            -1, TRUE, tolerance, TRUE, FALSE);
}

void mp6_widescreen_extend_tiled_sloped_rim_at(int16_t modelId, const char *objName,
                                              int occurrence, int axis, float boundary,
                                              float reach, float tolerance)
{
    if (occurrence < 0) return;
    mp6_ws_extend_rect_mode(modelId, objName, occurrence, axis, boundary, reach, FALSE, FALSE,
                            -1, TRUE, tolerance, TRUE, FALSE);
}

void mp6_widescreen_extend_tiled_rim_sides(int16_t modelId, const char *objName,
                                          float reach, float tolerance)
{
    mp6_ws_extend_rect_mode(modelId, objName, 0, 0, 0.0f, reach, TRUE, FALSE,
                            -1, TRUE, tolerance, TRUE, FALSE);
}

void mp6_widescreen_extend_sides(int16_t modelId, const char *objName, int mirror)
{
    mp6_ws_extend_rect(modelId, objName, 0, 0, 0, TRUE, mirror != 0, -1, FALSE);
}

void mp6_widescreen_extend_backdrop_frame(int16_t modelId, const char *objName)
{
    enum { MP6_WS_FRAME_MAX_FACES = (MP6_WS_EXTEND_EDGE_MAX - 2) / 2 };
    const float eps = 0.01f;
    HSF_OBJECT *o = mp6_ws_extend_locate(modelId, objName);
    if (!o) return;
    MP6WSExtendEntry *e = mp6_ws_extend_find(o);
    if (e) {
        if (e->mode == MP6_WS_EXTEND_SIDES && e->edgeSloped)
            mp6_ws_extend_edge_apply(e, mp6_widescreen_scale_factor());
        return;
    }
    if (o->mesh.face->count <= 0 ||
        o->mesh.face->count > MP6_WS_FRAME_MAX_FACES) return;
    if (o->mesh.vertex->count < o->mesh.face->count * 2 + 2 ||
        o->mesh.vertex->count > o->mesh.face->count * 4 ||
        o->mesh.st->count <= 0 || o->mesh.normal->count <= 0) return;

    HSF_FACE *faces = o->mesh.face->data;
    HuVecF *v = o->mesh.vertex->data;
    HuVec2f *uv = o->mesh.st->data;
    const int faceCount = o->mesh.face->count;
    const int vertexCount = o->mesh.vertex->count;
    const int stCount = o->mesh.st->count;
    const int normalCount = o->mesh.normal->count;
    s16 corners[MP6_WS_FRAME_MAX_FACES][2][2];
    s16 faceOrder[MP6_WS_FRAME_MAX_FACES];
    float faceLoY[MP6_WS_FRAME_MAX_FACES];
    float faceHiY[MP6_WS_FRAME_MAX_FACES];
    unsigned char vertexUsed[MP6_WS_FRAME_MAX_FACES * 4] = {0};
    float loX = 0, hiX = 0, loY = 0, hiY = 0;

    for (int i = 0; i < vertexCount; ++i) {
        if (!isfinite(v[i].x) || !isfinite(v[i].y) || !isfinite(v[i].z)) return;
    }
    for (int f = 0; f < faceCount; ++f) {
        HSF_FACE *face = &faces[f];
        if ((face->typeSrc & HSF_FACE_MASK) != HSF_FACE_QUAD) return;
        int seen[4] = {-1, -1, -1, -1};
        float fLoX = 0, fHiX = 0, fLoY = 0, fHiY = 0;
        unsigned mask = 0;
        for (int i = 0; i < 4; ++i) {
            HSF_FACE_INDEX id = face->index[i];
            if (id.vertex < 0 || id.vertex >= vertexCount ||
                id.st < 0 || id.st >= stCount ||
                id.normal < 0 || id.normal >= normalCount) return;
            for (int j = 0; j < i; ++j) if (seen[j] == id.vertex) return;
            seen[i] = id.vertex;
            vertexUsed[id.vertex] = 1;
            HuVecF p = v[id.vertex];
            if (i == 0) {
                fLoX = fHiX = p.x;
                fLoY = fHiY = p.y;
            } else {
                if (p.x < fLoX) fLoX = p.x;
                if (p.x > fHiX) fHiX = p.x;
                if (p.y < fLoY) fLoY = p.y;
                if (p.y > fHiY) fHiY = p.y;
            }
            if (!isfinite(uv[id.st].x) || !isfinite(uv[id.st].y)) return;
        }
        if (fHiX - fLoX <= eps || fHiY - fLoY <= eps) return;
        for (int y = 0; y < 2; ++y)
            for (int x = 0; x < 2; ++x) corners[f][y][x] = -1;
        for (int i = 0; i < 4; ++i) {
            HSF_FACE_INDEX id = face->index[i];
            HuVecF p = v[id.vertex];
            int x = fabsf(p.x - fHiX) <= eps ? 1 : 0;
            int y = fabsf(p.y - fHiY) <= eps ? 1 : 0;
            if (fabsf(p.x - fLoX) > eps && fabsf(p.x - fHiX) > eps) return;
            if (fabsf(p.y - fLoY) > eps && fabsf(p.y - fHiY) > eps) return;
            if (corners[f][y][x] >= 0 || (mask & (1u << (y * 2 + x)))) return;
            corners[f][y][x] = (s16)i;
            mask |= 1u << (y * 2 + x);
        }
        if (mask != 15) return;
        faceLoY[f] = fLoY; faceHiY[f] = fHiY;
        faceOrder[f] = (s16)f;
        if (f == 0) {
            loX = fLoX; hiX = fHiX; loY = fLoY; hiY = fHiY;
        } else {
            if (fabsf(fLoX - loX) > eps || fabsf(fHiX - hiX) > eps) return;
            if (fLoY < loY) loY = fLoY;
            if (fHiY > hiY) hiY = fHiY;
        }
    }
    for (int i = 0; i < vertexCount; ++i) if (!vertexUsed[i]) return;
    for (int i = 1; i < faceCount; ++i) {
        s16 f = faceOrder[i];
        int j = i;
        while (j > 0 && faceLoY[faceOrder[j - 1]] > faceLoY[f]) {
            faceOrder[j] = faceOrder[j - 1];
            --j;
        }
        faceOrder[j] = f;
    }
    for (int i = 1; i < faceCount; ++i) {
        s16 prev = faceOrder[i - 1], curr = faceOrder[i];
        if (fabsf(faceLoY[curr] - faceHiY[prev]) > eps) return;
        for (int x = 0; x < 2; ++x) {
            HSF_FACE_INDEX a = faces[prev].index[corners[prev][1][x]];
            HSF_FACE_INDEX b = faces[curr].index[corners[curr][0][x]];
            HuVecF pa = v[a.vertex], pb = v[b.vertex];
            if (fabsf(pa.x - pb.x) > eps || fabsf(pa.y - pb.y) > eps ||
                fabsf(pa.z - pb.z) > eps ||
                fabsf(uv[a.st].x - uv[b.st].x) > eps ||
                fabsf(uv[a.st].y - uv[b.st].y) > eps) return;
        }
    }
    for (int i = 0; i < faceCount; ++i) {
        s16 f = faceOrder[i];
        HSF_FACE_INDEX lowL = faces[f].index[corners[f][0][0]];
        HSF_FACE_INDEX lowR = faces[f].index[corners[f][0][1]];
        HSF_FACE_INDEX highL = faces[f].index[corners[f][1][0]];
        HSF_FACE_INDEX highR = faces[f].index[corners[f][1][1]];
        if (fabsf(v[lowL.vertex].z - v[lowR.vertex].z) > eps ||
            fabsf(v[highL.vertex].z - v[highR.vertex].z) > eps) return;
    }
    HuVec2f uvCenter = {0};
    int uvSamples = 0;
    float leftU = 0, rightU = 0;
    if (faceCount == 1) {
        for (int i = 0; i < 4; ++i) {
            HSF_FACE_INDEX id = faces[0].index[i];
            uvCenter.x += uv[id.st].x * 0.25f;
            uvCenter.y += uv[id.st].y * 0.25f;
        }
        uvSamples = 1;
    }
    for (int oi = 0; oi < faceCount && faceCount > 1; ++oi) {
        s16 f = faceOrder[oi];
        HSF_FACE_INDEX lowL = faces[f].index[corners[f][0][0]];
        HSF_FACE_INDEX lowR = faces[f].index[corners[f][0][1]];
        HSF_FACE_INDEX highL = faces[f].index[corners[f][1][0]];
        HSF_FACE_INDEX highR = faces[f].index[corners[f][1][1]];
        if (faceCount > 1) {
            if (fabsf(uv[lowL.st].x - uv[lowR.st].x) <= eps ||
                fabsf(uv[highL.st].x - uv[highR.st].x) <= eps ||
                fabsf(uv[lowL.st].y - uv[lowR.st].y) > eps ||
                fabsf(uv[highL.st].y - uv[highR.st].y) > eps) return;
            if (oi == 0) { leftU = uv[lowL.st].x; rightU = uv[lowR.st].x; }
            if (fabsf(uv[lowL.st].x - leftU) > eps ||
                fabsf(uv[lowR.st].x - rightU) > eps ||
                fabsf(uv[highL.st].x - leftU) > eps ||
                fabsf(uv[highR.st].x - rightU) > eps) return;
        }
        if (oi == 0) {
            uvCenter.x += uv[lowL.st].x; uvCenter.y += uv[lowL.st].y; ++uvSamples;
            uvCenter.x += uv[lowR.st].x; uvCenter.y += uv[lowR.st].y; ++uvSamples;
        }
        uvCenter.x += uv[highL.st].x; uvCenter.y += uv[highL.st].y; ++uvSamples;
        uvCenter.x += uv[highR.st].x; uvCenter.y += uv[highR.st].y; ++uvSamples;
    }
    if (!uvSamples) return;
    if (faceCount > 1) {
        uvCenter.x /= (float)uvSamples; uvCenter.y /= (float)uvSamples;
    }

    MP6WSExtendEntry pending = {0};
    const int order[4] = {0, 2, 3, 1};
    const float centerX = (loX + hiX) * 0.5f, centerY = (loY + hiY) * 0.5f;
    for (int oi = 0; oi < faceCount; ++oi) {
        s16 f = faceOrder[oi];
        for (int i = 0; i < 4; ++i) {
            int aSlot = order[i], bSlot = order[(i + 1) % 4];
            HSF_FACE_INDEX aId = faces[f].index[aSlot], bId = faces[f].index[bSlot];
            HuVecF a = v[aId.vertex], b = v[bId.vertex];
            BOOL vertical = fabsf(a.x - b.x) <= eps;
            BOOL horizontal = fabsf(a.y - b.y) <= eps;
            if (!vertical && !horizontal) return;
            BOOL outside = (vertical &&
                (fabsf(a.x - loX) <= eps || fabsf(a.x - hiX) <= eps)) ||
                (horizontal && (fabsf(a.y - loY) <= eps || fabsf(a.y - hiY) <= eps));
            if (!outside) continue;
            if (horizontal && fabsf(a.y - loY) > eps && fabsf(a.y - hiY) > eps) continue;
            if (pending.edgeCount >= MP6_WS_EXTEND_EDGE_MAX) return;
            MP6WSEdge *edge = &pending.edges[pending.edgeCount++];
            edge->face = f;
            edge->corner[0] = (s16)aSlot; edge->corner[1] = (s16)bSlot;
            for (int j = 0; j < 2; ++j) {
                HSF_FACE_INDEX id = j == 0 ? aId : bId;
                HuVecF p = v[id.vertex];
                edge->pos[j] = p;
                edge->posSlope[j] = (HuVecF){p.x - centerX, p.y - centerY, 0};
                edge->uv[j] = uv[id.st];
                edge->uvSlope[j] = (HuVec2f){uvCenter.x - edge->uv[j].x,
                                              uvCenter.y - edge->uv[j].y};
            }
        }
    }
    if (pending.edgeCount != faceCount * 2 + 2 || pending.edgeCount <= 0 ||
        o->mesh.vertex->count + pending.edgeCount * 2 > 32767 ||
        o->mesh.st->count + pending.edgeCount * 2 > 32767) return;
    e = mp6_ws_extend_alloc();
    if (!e) return;
    pending.modelId = modelId; pending.hsf = Hu3DData[modelId].hsf; pending.obj = o;
    pending.mode = MP6_WS_EXTEND_SIDES; pending.edgeSloped = TRUE;
    pending.edgeReach = 1;
    pending.baseVtx = o->mesh.vertex->count; pending.baseSt = o->mesh.st->count;
    pending.nativeMin = o->mesh.mesh.min; pending.nativeMax = o->mesh.mesh.max;
    *e = pending;
    if (!mp6_ws_extend_grow(modelId, o, e->edgeCount * 2, e->edgeCount * 2,
                            e->edgeCount, mp6_ws_extend_write_faces_edge, e)) {
        *e = (MP6WSExtendEntry){0}; return;
    }
    e->vtx = o->mesh.vertex->data; e->st = o->mesh.st->data;
    mp6_ws_extend_edge_apply(e, mp6_widescreen_scale_factor());
    GXInvalidateVtxCache();
}

void mp6_widescreen_extend_material_sides(int16_t modelId, const char *objName,
                                         int material, int mirror)
{
    if (material < 0 || material > 0xFFF) return;
    mp6_ws_extend_rect(modelId, objName, 0, 0, 0, TRUE, mirror != 0, material, FALSE);
}

void mp6_widescreen_extend_edge_span(int16_t modelId, const char *objName, int axis,
                                    float boundary, float span)
{
    mp6_ws_extend_rect(modelId, objName, axis, boundary, span, FALSE, FALSE, -1, FALSE);
}

/* Continue the outer ends of sloping QUAD walls along their own side edges.
 * Flat cap faces and all surfaces below the boundary remain native. */
void mp6_widescreen_extend_sloped_rim(int16_t modelId, const char *objName, int axis,
                                    float boundary)
{
    mp6_ws_extend_rect(modelId, objName, axis, boundary, 0, FALSE, TRUE, -1, TRUE);
}

void mp6_widescreen_extend_edge(int16_t modelId, const char *objName, int axis, float boundary)
{
    mp6_widescreen_extend_edge_span(modelId, objName, axis, boundary, 0);
}

static void mp6_ws_finish_edges(int16_t modelId, HSF_OBJECT *o, MP6WSExtendEntry *pending,
                                 MP6WSExtendMode mode)
{
    const int addedST = pending->edgeCount * (pending->edgeTiled ? 4 : 2);
    if (!pending->edgeCount || o->mesh.vertex->count + pending->edgeCount * 2 > 32767 ||
        o->mesh.st->count + addedST > 32767) return;
    MP6WSExtendEntry *e = mp6_ws_extend_alloc();
    if (!e) return;
    pending->modelId = modelId; pending->hsf = Hu3DData[modelId].hsf; pending->obj = o;
    pending->mode = mode;
    pending->baseVtx = o->mesh.vertex->count; pending->baseSt = o->mesh.st->count;
    pending->nativeMin = o->mesh.mesh.min; pending->nativeMax = o->mesh.mesh.max;
    *e = *pending;
    if (!mp6_ws_extend_grow(modelId, o, e->edgeCount * 2, addedST, e->edgeCount,
                            mp6_ws_extend_write_faces_edge, e)) {
        e->obj = NULL; e->hsf = NULL; return;
    }
    e->vtx = o->mesh.vertex->data; e->st = o->mesh.st->data;
    mp6_ws_extend_edge_apply(e, mp6_widescreen_scale_factor());
    GXInvalidateVtxCache();
}

/* MDObjMesh feeds the leading HSF triangle to GX in 0,2,1 order.
 * Retain complete corner records: the same position can have different
 * texture coordinates or normals on adjacent strips. */
static int mp6_ws_perimeter_indices(const HSF_OBJECT *o, const HSF_FACE *face,
                                     HSF_FACE_INDEX *indices, int capacity, BOOL allowOdd)
{
    static const int order[] = {0, 2, 1};
    int kind = face->typeSrc & HSF_FACE_MASK;
    int count = kind == HSF_FACE_QUAD ? 4 : kind == HSF_FACE_TRI ? 3 : 0;
    if (kind == HSF_FACE_TRISTRIP) {
        if (!face->strip.data || face->strip.count < 1 || face->strip.count > capacity - 3) return 0;
        count = face->strip.count + 3;
        if (!allowOdd && (count & 1)) return 0;
    }
    if (!count || count > capacity) return 0;
    const HuVecF *v = o->mesh.vertex->data;
    const HuVec2f *st = o->mesh.st->data;
    for (int i = 0; i < count; ++i) {
        HSF_FACE_INDEX id = i < 3 ? face->index[order[i]] :
                            kind == HSF_FACE_QUAD ? face->index[3] : face->strip.data[i - 3];
        if (id.vertex < 0 || id.vertex >= o->mesh.vertex->count ||
            id.st < 0 || id.st >= o->mesh.st->count ||
            id.normal < 0 || id.normal >= o->mesh.normal->count) return 0;
        HuVecF p = v[id.vertex];
        if (!isfinite(p.x) || !isfinite(p.y) || !isfinite(p.z) ||
            !isfinite(st[id.st].x) || !isfinite(st[id.st].y)) return 0;
        indices[i] = id;
    }
    return count;
}

static int mp6_ws_rim_indices(const HSF_OBJECT *o, const HSF_FACE *face,
                              HSF_FACE_INDEX *indices, int capacity)
{
    return mp6_ws_perimeter_indices(o, face, indices, capacity, FALSE);
}

/* The two end caps close the even and odd rails. This also traverses a
 * QUAD in the native 0,2,3,1 winding without touching its diagonal. */
static int mp6_ws_rim_next(int i, int count)
{
    if (count == 3) return (i + 1) % 3;
    if (i == 0) return 1;
    if (i == count - 1) return count - 2;
    return (i & 1) ? i + 2 : i - 2;
}

static MP6WSEdge *mp6_ws_rim_add(MP6WSExtendEntry *pending, const HSF_OBJECT *o, int face,
                                 HSF_FACE_INDEX a, HSF_FACE_INDEX b)
{
    if (pending->edgeCount == MP6_WS_EXTEND_EDGE_MAX) return NULL;
    MP6WSEdge *edge = &pending->edges[pending->edgeCount++];
    edge->face = face;
    for (int j = 0; j < 2; ++j) {
        HSF_FACE_INDEX ix = j ? b : a;
        edge->sourceIndex[j] = ix;
        edge->pos[j] = ((HuVecF *)o->mesh.vertex->data)[ix.vertex];
        edge->uv[j] = ((HuVec2f *)o->mesh.st->data)[ix.st];
    }
    return edge;
}

static HuVecF mp6_ws_alley_overlap(float x, float reach)
{
    return (HuVecF){x * 0.0008f / reach, -0.3f / reach, 3 / reach};
}

/* Successive sections are separate models. A common edge can round to
 * opposite sides of one sample when transformed independently. Continue
 * the exit cross section a few units behind the next piece, even where
 * the exporter turned the strips sideways at a bend. */
static BOOL mp6_ws_alley_join(MP6WSExtendEntry *pending, HSF_OBJECT *o, int face,
                               const HSF_FACE_INDEX *indices, int count, float reach, BOOL bend)
{
    const HuVecF *v = o->mesh.vertex->data;
    /* A bend's exit can lie entirely to one side of the model origin.
     * Widen around the exit itself so neither lip covers the painted
     * wall on the other side of the seam. */
    float center = 0;
    if (bend) {
        float left = 0, right = 0;
        BOOL found = FALSE;
        for (int i = 0; i < count; ++i) {
            const HuVecF p = v[indices[i].vertex];
            if (fabsf(p.z) > 0.01f) continue;
            if (!found || p.x < left) left = p.x;
            if (!found || p.x > right) right = p.x;
            found = TRUE;
        }
        if (!found) return TRUE;
        center = (left + right) * 0.5f;
    }
    for (int i = 0; i < count; ++i) {
        HSF_FACE_INDEX a = indices[i], b = indices[mp6_ws_rim_next(i, count)];
        if (fabsf(v[a.vertex].z) > 0.01f || fabsf(v[b.vertex].z) > 0.01f) continue;
        MP6WSEdge *edge = mp6_ws_rim_add(pending, o, face, a, b);
        if (!edge) return FALSE;
        for (int j = 0; j < 2; ++j) {
            const float x = edge->pos[j].x;
            edge->posSlope[j] = bend ? (HuVecF){(x - center) * 0.0032f, -1.1f, 1}
                                     : mp6_ws_alley_overlap(x, reach);
        }
    }
    return TRUE;
}

static void mp6_ws_strip_rim(int16_t modelId, const char *objName, float minHeight,
                              float reach, BOOL joinExit)
{
    if (!isfinite(minHeight) || !isfinite(reach) || reach <= 0) return;
    HSF_OBJECT *o = mp6_ws_extend_locate(modelId, objName);
    if (!o) return;
    MP6WSExtendEntry *e = mp6_ws_extend_find(o);
    if (e) {
        if (e->mode == MP6_WS_EXTEND_STRIP_RIM)
            mp6_ws_extend_edge_apply(e, mp6_widescreen_scale_factor());
        return;
    }
    MP6WSExtendEntry pending = {0};
    HuVecF *vertices = o->mesh.vertex->data;
    HuVec2f *uvs = o->mesh.st->data;
    HSF_FACE *faces = o->mesh.face->data;
    for (s32 f = 0; f < o->mesh.face->count; ++f) {
        HSF_FACE *face = &faces[f];
        if ((face->typeSrc & HSF_FACE_MASK) != HSF_FACE_TRISTRIP) continue;
        HSF_FACE_INDEX indices[1024];
        int count = mp6_ws_rim_indices(o, face, indices, 1024);
        if (!count) return;
        if (joinExit && !mp6_ws_alley_join(&pending, o, f, indices, count, reach, FALSE)) return;
        float y[2] = {vertices[indices[0].vertex].y, vertices[indices[1].vertex].y};
        int top = y[0] > y[1] ? 0 : 1, inner = 1 - top;
        if (y[top] < minHeight || y[inner] >= minHeight) continue;
        float height = y[top] - y[inner];
        if (height < 0.01f) return;
        float firstZ = vertices[indices[top].vertex].z;
        float lastZ = vertices[indices[count - 2 + top].vertex].z;
        if (fabsf(lastZ - firstZ) < 0.01f) return;
        for (int i = 0; i < count; i += 2) {
            HuVecF p = vertices[indices[i + top].vertex];
            HuVecF q = vertices[indices[i + inner].vertex];
            if (fabsf(p.y - y[top]) > 0.01f || fabsf(q.y - y[inner]) > 0.01f ||
                fabsf(p.z - q.z) > 0.01f || (i &&
                (p.z - vertices[indices[i - 2 + top].vertex].z) * (lastZ - firstZ) <= 0.01f)) return;
        }
        for (int i = 0; i < count - 2; i += 2) {
            if (pending.edgeCount == MP6_WS_EXTEND_EDGE_MAX) return;
            MP6WSEdge *edge = &pending.edges[pending.edgeCount++];
            edge->face = f;
            for (int j = 0; j < 2; ++j) {
                /* Reverse the original boundary winding for the new seam. */
                int pair = i + 2 * (top == 0 ? 1 - j : j);
                HSF_FACE_INDEX outer = indices[pair + top];
                HSF_FACE_INDEX inside = indices[pair + inner];
                HuVecF p = vertices[outer.vertex], q = vertices[inside.vertex];
                edge->sourceIndex[j] = outer;
                edge->pos[j] = p;
                edge->posSlope[j].x = (p.x - q.x) / height;
                edge->posSlope[j].y = 1;
                edge->uv[j] = uvs[outer.st];
                edge->uvSlope[j].x = (uvs[inside.st].x - uvs[outer.st].x) / height;
                edge->uvSlope[j].y = (uvs[inside.st].y - uvs[outer.st].y) / height;
                if (joinExit && fabsf(p.z) < 0.01f) {
                    /* Continue the exit join up the new wall. Tilting
                     * just its top leaves a pinhole at the old rail.
                     * Share both endpoints with the raised edge. */
                    MP6WSEdge *cap = mp6_ws_rim_add(&pending, o, f, outer, outer);
                    if (!cap) return;
                    const int corner = 2 * (int)(edge - pending.edges) + j;
                    cap->sourceIndex[1 - j].vertex = (s16)(o->mesh.vertex->count + corner);
                    cap->sourceIndex[1 - j].st = (s16)(o->mesh.st->count + corner);
                    cap->uvSlope[1 - j] = edge->uvSlope[j];
                    HuVecF overlap = mp6_ws_alley_overlap(p.x, reach);
                    cap->posSlope[j] = overlap;
                    cap->posSlope[1 - j] = (HuVecF){edge->posSlope[j].x + overlap.x,
                                                     1 + overlap.y, overlap.z};
                }
            }
        }
    }
    pending.edgeSloped = TRUE;
    pending.edgeReach = reach;
    if (joinExit) pending.edgeOverscan = 0.15f;
    mp6_ws_finish_edges(modelId, o, &pending, MP6_WS_EXTEND_STRIP_RIM);
}

void mp6_widescreen_extend_strip_rim(int16_t modelId, const char *objName,
                                   float minHeight, float reach)
{
    mp6_ws_strip_rim(modelId, objName, minHeight, reach, FALSE);
}

/* Continue the ends of an untextured vertical curtain. Its native curved
 * triangle strip, lighting normals and placement stay intact. Refuse anything
 * other than one monotonic strip of paired bottom/top vertices. */
void mp6_widescreen_extend_backdrop_strip(int16_t modelId, const char *objName, float reach)
{
    if (!isfinite(reach) || reach <= 0) return;
    HSF_OBJECT *o = mp6_ws_extend_locate_mesh(modelId, objName, FALSE);
    if (!o) return;
    MP6WSExtendEntry *e = mp6_ws_extend_find(o);
    if (e) {
        if (e->mode == MP6_WS_EXTEND_SOLID_SIDES) mp6_ws_extend_edge_apply(e, mp6_widescreen_scale_factor());
        return;
    }
    HSF_DATA *hsf = Hu3DData[modelId].hsf;
    if (o->mesh.face->count != 1 || (o->mesh.st && o->mesh.st->count) || !o->mesh.material) return;
    HSF_FACE *face = o->mesh.face->data;
    int material = face->mat & 0xFFF;
    if ((face->typeSrc & HSF_FACE_MASK) != HSF_FACE_TRISTRIP || !face->strip.data ||
        face->strip.count < 1 || face->strip.count > 1021 || material >= hsf->materialNum) return;
    HSF_MATERIAL *mat = &o->mesh.material[material];
    if (mat->attrNum || mat->vtxMode == 5 || mat->invAlpha != 0 || (mat->pass & 15)) return;
    int count = 3 + face->strip.count;
    if ((count & 1) || count != o->mesh.vertex->count) return;
    HSF_FACE_INDEX indices[1024];
    u8 used[1024] = {0};
    HuVecF *v = o->mesh.vertex->data;
    const int first[3] = {0, 2, 1}; /* Native GX strip emission order. */
    for (int i = 0; i < count; ++i) {
        HSF_FACE_INDEX id = i < 3 ? face->index[first[i]] : face->strip.data[i-3];
        if (id.vertex < 0 || id.vertex >= count || used[id.vertex] ||
            id.normal < 0 || id.normal >= o->mesh.normal->count) return;
        used[id.vertex] = 1;
        indices[i] = id;
        HuVecF p = v[id.vertex];
        if (!isfinite(p.x) || !isfinite(p.y) || !isfinite(p.z)) return;
    }
    HuVecF start = v[indices[0].vertex], top = v[indices[1].vertex];
    HuVecF end = v[indices[count-2].vertex];
    if (fabsf(top.y-start.y) < 0.01f || fabsf(end.x-start.x) < 0.01f) return;
    for (int i = 0; i < count; i += 2) {
        HuVecF a = v[indices[i].vertex], b = v[indices[i+1].vertex];
        if (fabsf(a.x-b.x) > 0.01f || fabsf(a.z-b.z) > 0.01f ||
            fabsf(a.y-start.y) > 0.01f || fabsf(b.y-top.y) > 0.01f) return;
        if (i && (a.x-v[indices[i-2].vertex].x)*(end.x-start.x) <= 0.01f) return;
    }
    MP6WSExtendEntry pending = {0};
    pending.edgeCount = 2;
    pending.floorCenterX = (start.x + end.x) * 0.5f;
    pending.edgeReach = reach;
    for (int side = 0; side < 2; ++side) {
        MP6WSEdge *edge = &pending.edges[side];
        for (int j = 0; j < 2; ++j) {
            edge->sourceIndex[j] = indices[side ? count-1-j : j];
            edge->pos[j] = v[edge->sourceIndex[j].vertex];
        }
    }
    e = mp6_ws_extend_alloc();
    if (!e) return;
    pending.modelId = modelId; pending.hsf = hsf; pending.obj = o;
    pending.mode = MP6_WS_EXTEND_SOLID_SIDES;
    pending.baseVtx = o->mesh.vertex->count;
    pending.nativeMin = o->mesh.mesh.min; pending.nativeMax = o->mesh.mesh.max;
    *e = pending;
    if (!mp6_ws_extend_grow(modelId, o, 4, 0, 2, mp6_ws_extend_write_faces_edge, e)) {
        e->obj = NULL; e->hsf = NULL; return;
    }
    e->vtx = o->mesh.vertex->data;
    mp6_ws_extend_edge_apply(e, mp6_widescreen_scale_factor());
    GXInvalidateVtxCache();
}

/* Return the corner count of a validated horizontal TRI/QUAD. The owning object's native
 * arrays may also contain vertical walls; none of those participate. */
static int mp6_ws_floor_corners(HSF_OBJECT *o, HSF_FACE *f, float y)
{
    int type = f->typeSrc & HSF_FACE_MASK;
    int count = type == HSF_FACE_TRI ? 3 : type == HSF_FACE_QUAD ? 4 : 0;
    if (!count) return 0;
    HuVecF *v = o->mesh.vertex->data;
    for (int c = 0; c < count; ++c) {
        HSF_FACE_INDEX id = f->index[c];
        if (id.vertex < 0 || id.vertex >= o->mesh.vertex->count ||
            id.st < 0 || id.st >= o->mesh.st->count ||
            !isfinite(v[id.vertex].x) || !isfinite(v[id.vertex].y) || !isfinite(v[id.vertex].z) ||
            !isfinite(((HuVec2f *)o->mesh.st->data)[id.st].x) ||
            !isfinite(((HuVec2f *)o->mesh.st->data)[id.st].y) ||
            fabsf(v[id.vertex].y - y) > 0.01f) return 0;
    }
    return count;
}

static BOOL mp6_ws_floor_same(HuVecF a, HuVecF b)
{
    return fabsf(a.x - b.x) < 0.01f && fabsf(a.z - b.z) < 0.01f;
}

static int mp6_ws_terrain_corners(const HSF_FACE *face)
{
    int type = face->typeSrc & HSF_FACE_MASK;
    return type == HSF_FACE_TRI ? 3 : type == HSF_FACE_QUAD ? 4 : 0;
}

static BOOL mp6_ws_terrain_same(HuVecF a, HuVecF b)
{
    return mp6_ws_floor_same(a, b) && fabsf(a.y - b.y) < 0.01f;
}

typedef enum { WS_PLANE, WS_BOUNDARY_STRIP, WS_RAFTS_CLIFF } MP6WSWallMode;

/* Both versions of the cliff use one clamped brick tile. Only take the
 * sampler from the actual lower face, never from the grass or rainbow. */
static HSF_ATTRIBUTE *mp6_ws_rafts_tile(HSF_DATA *hsf, const HSF_FACE *face)
{
    int m = face->mat & 0xFFF;
    if (!hsf || !hsf->material || !hsf->attribute || m >= hsf->materialNum) return NULL;
    const HSF_MATERIAL *mat = &hsf->material[m];
    if (mat->attrNum != 1 || !mat->attr || mat->attr[0] < 0 ||
        mat->attr[0] >= hsf->attributeNum) return NULL;
    HSF_ATTRIBUTE *attr = &hsf->attribute[mat->attr[0]];
    const HSF_BITMAP *bmp = attr->bitmap;
    if (!bmp || !bmp->name || strcmp(bmp->name, "kabe") || bmp->sizeX != 256 ||
        bmp->sizeY != 128 || attr->wrapS != GX_CLAMP || attr->wrapT != GX_CLAMP) return NULL;
    return attr;
}

static void mp6_ws_extend_terrain(int16_t modelId, const char *objName,
                                  float centerX, float reach, int mirror, BOOL outerOnly,
                                  int material, int planeAxis, MP6WSWallMode wallMode)
{
    const BOOL wallBoundaryStrip = wallMode == WS_BOUNDARY_STRIP;
    if (!isfinite(centerX) || !isfinite(reach) || reach <= 0) return;
    HSF_OBJECT *o = mp6_ws_extend_locate(modelId, objName);
    if (!o) return;
    if (material < -1 || material >= 0x1000) {
        mp6_ws_extend_refuse(objName, "invalid terrain material filter");
        return;
    }
    if (material >= 0) {
        HSF_DATA *hsf = Hu3DData[modelId].hsf;
        if (hsf == NULL || material >= hsf->materialNum) {
            mp6_ws_extend_refuse(objName, "terrain material filter out of range");
            return;
        }
    }
    MP6WSExtendEntry *e = mp6_ws_extend_find(o);
    if (e) {
        /* One object holds one extension. A second, different treatment
         * would silently do nothing (Cashapult's brick front behind its
         * already-extended top): combine both planes with
         * mp6_widescreen_extend_box_outer_sides instead. */
        if ((e->mode == MP6_WS_EXTEND_SIDES || e->mode == MP6_WS_EXTEND_WALL_EDGES) &&
            e->edgePlane == planeAxis)
            mp6_ws_extend_edge_apply(e, mp6_widescreen_scale_factor());
        else
            mp6_ws_extend_refuse(objName, "object already has a different extension");
        return;
    }
    if (o->mesh.face->count > 2048) return;
    HuVecF *v = o->mesh.vertex->data;
    HuVec2f *uv = o->mesh.st->data;
    HSF_FACE *faces = o->mesh.face->data;
    float lo = INFINITY, hi = -INFINITY;
    BOOL anyMaterialFace = material < 0;
    /* Validate the selected adjacency domain before touching any buffer. */
    for (int f = 0; f < o->mesh.face->count; ++f) {
        if (material >= 0 && (faces[f].mat & 0xFFF) != material) continue;
        anyMaterialFace = TRUE;
        int count = mp6_ws_terrain_corners(&faces[f]);
        if (!count) return;
        for (int c = 0; c < count; ++c) {
            HSF_FACE_INDEX id = faces[f].index[c];
            if (id.vertex < 0 || id.vertex >= o->mesh.vertex->count ||
                id.st < 0 || id.st >= o->mesh.st->count) return;
            HuVecF p = v[id.vertex]; HuVec2f t = uv[id.st];
            if (!isfinite(p.x) || !isfinite(p.y) || !isfinite(p.z) ||
                !isfinite(t.x) || !isfinite(t.y)) return;
            if (p.x < lo) lo = p.x;
            if (p.x > hi) hi = p.x;
        }
    }
    if (!anyMaterialFace || !isfinite(lo) || !isfinite(hi)) {
        mp6_ws_extend_refuse(objName, "terrain material has no valid faces");
        return;
    }
    MP6WSExtendEntry pending = {0};
    const int order[2][4] = {{0, 2, 1, 0}, {0, 2, 3, 1}};
    for (int f = 0; f < o->mesh.face->count; ++f) {
        HSF_FACE *face = &faces[f];
        if (material >= 0 && (face->mat & 0xFFF) != material) continue;
        int count = mp6_ws_terrain_corners(face);
        const int *winding = order[count - 3];
        for (int c = 0; c < count; ++c) {
            int ia = winding[c], ib = winding[(c + 1) % count], iq = winding[(c + 2) % count];
            HuVecF a = v[face->index[ia].vertex], b = v[face->index[ib].vertex];
            /* planeAxis 3 is a box: its XZ top/bottom (axis 2) and its XY
             * front/back (axis 1) both continue outward in one registration. */
            for (int pass = 0; pass < (planeAxis == 3 ? 2 : 1); ++pass) {
                const int axis = planeAxis == 3 ? (pass ? 1 : 2) : planeAxis;
                /* Terrain can contain river banks, holes and seams shared with
                 * another object. Restrict it to the two outside X planes; walls
                 * use the height-band silhouette test below for tapered sides. */
                /* A box's top and front both end at the 4:3 edge, inside its
                 * overall X extent: it uses the silhouette test for both. */
                if (outerOnly && axis != 1 && planeAxis != 3 &&
                    !((fabsf(a.x-lo) < 0.02f && fabsf(b.x-lo) < 0.02f) ||
                                   (fabsf(a.x-hi) < 0.02f && fabsf(b.x-hi) < 0.02f))) continue;
                HuVecF q = v[face->index[iq].vertex];
                float bx = b.x-a.x, bz = mp6_ws_edge_coord(b, axis)-mp6_ws_edge_coord(a, axis);
                float qx = q.x-a.x, qz = mp6_ws_edge_coord(q, axis)-mp6_ws_edge_coord(a, axis);
                float det = bx*qz-bz*qx;
                /* A horizontal extension must point away from the owning face.
                 * Front/back edges and vertical walls add no ground coverage. */
                if (fabsf(det) < 0.01f || fabsf(bz) < 0.01f ||
                    (a.x-centerX)*(b.x-centerX) < 0 ||
                    det*(-bz*((a.x+b.x)*0.5f-centerX)) >= -0.01f) continue;
                if (outerOnly && (axis == 1 || planeAxis == 3)) {
                    /* A wall can flare outward with height. Its exposed XY support
                     * edge need not lie on a constant-X plane (S03's sky shell).
                     * Keep vertices in this height band on the inward side; never extend
                     * an interior joint, concave cutout or overlapping layer. */
                    BOOL outside = FALSE;
                    for (int g = 0; g < o->mesh.face->count && !outside; ++g) {
                        if (material >= 0 && (faces[g].mat & 0xFFF) != material) continue;
                        int n = mp6_ws_terrain_corners(&faces[g]);
                        for (int j = 0; j < n; ++j) {
                            HuVecF p = v[faces[g].index[j].vertex];
                            float pc = mp6_ws_edge_coord(p, axis);
                            float ac = mp6_ws_edge_coord(a, axis), bc = mp6_ws_edge_coord(b, axis);
                            if (pc < fminf(ac,bc)-0.01f || pc > fmaxf(ac,bc)+0.01f) continue;
                            float side = bx*(pc-ac)-bz*(p.x-a.x);
                            if (side*det < -0.01f) { outside = TRUE; break; }
                        }
                    }
                    if (outside) continue;
                }
                BOOL shared = FALSE;
                for (int other = 0; other < o->mesh.face->count && !shared; ++other) {
                    if (other == f) continue;
                    if (material >= 0 && (faces[other].mat & 0xFFF) != material) continue;
                    int n = mp6_ws_terrain_corners(&faces[other]);
                    const int *ow = order[n - 3];
                    for (int k = 0; k < n; ++k) {
                        HuVecF p0 = v[faces[other].index[ow[k]].vertex];
                        HuVecF p1 = v[faces[other].index[ow[(k+1)%n]].vertex];
                        if ((mp6_ws_terrain_same(a,p0) && mp6_ws_terrain_same(b,p1)) ||
                            (mp6_ws_terrain_same(a,p1) && mp6_ws_terrain_same(b,p0))) shared = TRUE;
                    }
                }
                if (shared) continue;
                if (pending.edgeCount == MP6_WS_EXTEND_EDGE_MAX) return;
                MP6WSEdge *edge = &pending.edges[pending.edgeCount++];
                edge->face = f; edge->corner[0] = ia; edge->corner[1] = ib;
                edge->pos[0] = a; edge->pos[1] = b;
                if (axis == 1 && !wallBoundaryStrip) {
                    /* XY wall projection: continue its actual 3D plane, including
                     * walls leaning in Z, rather than leaving a corner wedge. */
                    float depthSlope = ((b.z-a.z)*qz-(q.z-a.z)*bz)/det;
                    if (!isfinite(depthSlope)) return;
                    for (int j = 0; j < 2; ++j) {
                        float span = edge->pos[j].x - centerX;
                        edge->posSlope[j] = (HuVecF){span, 0.0f, span * depthSlope};
                    }
                } else if (planeAxis == 3) {
                    /* A box entry is sloped as a whole; its ground edges keep
                     * the plain outward X push of terrain sides. */
                    for (int j = 0; j < 2; ++j)
                        edge->posSlope[j] = (HuVecF){edge->pos[j].x - centerX, 0.0f, 0.0f};
                }
                HuVec2f ua = uv[face->index[ia].st], ub = uv[face->index[ib].st];
                HuVec2f uq = uv[face->index[iq].st];
                edge->uv[0] = ua; edge->uv[1] = ub;
                HuVec2f dx = {((ub.x-ua.x)*qz-(uq.x-ua.x)*bz)/det,
                             ((ub.y-ua.y)*qz-(uq.y-ua.y)*bz)/det};
                HuVec2f dz = {(bx*(uq.x-ua.x)-qx*(ub.x-ua.x))/det,
                             (bx*(uq.y-ua.y)-qx*(ub.y-ua.y))/det};
                for (int j = 0; j < 2; ++j) {
                    float x = edge->pos[j].x-centerX, z = 0;
                    if (wallMode == WS_RAFTS_CLIFF &&
                        fabsf(edge->pos[j].y - o->mesh.mesh.min.y) < 0.01f) {
                        /* The angled camera sees below the wall on tall phones
                         * in landscape. Lower only the new outer corners by one
                         * unit per unit of horizontal reach. Project that drop
                         * through the same plane and UV gradients as the wall. */
                        HSF_ATTRIBUTE *tile = mp6_ws_rafts_tile(Hu3DData[modelId].hsf, face);
                        if (tile && (!pending.cliffTile || pending.cliffTile == tile)) {
                            pending.cliffTile = tile;
                            z = -fabsf(x);
                            edge->posSlope[j].y = z;
                            edge->posSlope[j].z += z * ((bx*(q.z-a.z)-qx*(b.z-a.z))/det);
                            if (!isfinite(edge->posSlope[j].z)) return;
                        }
                    }
                    if (mirror) {
                        float across = -x*bz/(bx*bx+bz*bz);
                        x += 2*across*bz; z -= 2*across*bx;
                    }
                    edge->uvSlope[j].x = dx.x*x + dz.x*z;
                    edge->uvSlope[j].y = dx.y*x + dz.y*z;
                    if (wallBoundaryStrip) {
                        /* The strip is a boundary cap, not a planar texture
                         * extrapolation. Pin both loop coordinates to the
                         * authored endpoint so a near-parallel XY edge cannot
                         * turn a tiny determinant into UV spikes. */
                        edge->uvSlope[j].x = 0.0f;
                        edge->uvSlope[j].y = 0.0f;
                    }
                }
                break;
            }
        }
    }
    if (!pending.edgeCount) { mp6_ws_extend_refuse(objName, "no exposed terrain sides"); return; }
    if (o->mesh.vertex->count + pending.edgeCount*2 > 32767 ||
        o->mesh.st->count + pending.edgeCount*2 > 32767) return;
    e = mp6_ws_extend_alloc();
    if (!e) return;
    pending.modelId = modelId; pending.hsf = Hu3DData[modelId].hsf; pending.obj = o;
    pending.mode = wallBoundaryStrip ? MP6_WS_EXTEND_WALL_EDGES : MP6_WS_EXTEND_SIDES;
    pending.edgeReach = reach; pending.floorCenterX = centerX;
    pending.edgeSloped = (planeAxis == 1 || planeAxis == 3) && !wallBoundaryStrip;
    pending.edgePlane = (s16)planeAxis;
    pending.baseVtx = o->mesh.vertex->count; pending.baseSt = o->mesh.st->count;
    pending.nativeMin = o->mesh.mesh.min; pending.nativeMax = o->mesh.mesh.max;
    *e = pending;
    if (!mp6_ws_extend_grow(modelId, o, e->edgeCount*2, e->edgeCount*2, e->edgeCount,
                            mp6_ws_extend_write_faces_edge, e)) {
        e->obj = NULL; e->hsf = NULL; return;
    }
    e->vtx = o->mesh.vertex->data; e->st = o->mesh.st->data;
    mp6_ws_extend_edge_apply(e, mp6_widescreen_scale_factor());
    GXInvalidateVtxCache();
}

/* Reflect a row-structured shape mesh across its ACTUAL animated side edges.
 * A single rigid mirror plane leaves wedges when the shoreline steps in X
 * between Z rows. Each original vertex instead follows its own row endpoint.
 * Only appended positions are written. ShapeProc continues to interpolate its
 * untouched native shape arrays, whose counts remain the native vertex count.
 * No envelopes/clusters or shared shape/live buffers are accepted here. */
static void mp6_ws_extend_shape_apply(MP6WSExtendEntry *e, float k)
{
    /* Whole reflected tiles retain the native texel/wave density. They lie
     * outside the source edge; aspect changes never stretch the native sea. */
    float amount = k > 1.0f ? 1.0f : 0.0f;
    HuVecF lo = e->nativeMin, hi = e->nativeMax;
    for (int side = 0; side < 2; ++side) {
        for (int i = 0; i < e->baseVtx; ++i) {
            HuVecF source = e->vtx[i];
            HuVecF seam = e->vtx[e->shapeSeam[side][i]];
            HuVecF p = {seam.x + amount * (seam.x - source.x),
                        seam.y + amount * (source.y - seam.y), source.z};
            e->vtx[e->baseVtx * (side + 1) + i] = p;
            if (p.x < lo.x) lo.x = p.x;
            if (p.y < lo.y) lo.y = p.y;
            if (p.z < lo.z) lo.z = p.z;
            if (p.x > hi.x) hi.x = p.x;
            if (p.y > hi.y) hi.y = p.y;
            if (p.z > hi.z) hi.z = p.z;
        }
    }
    for (int row = 0; row < MP6_WS_SHAPE_SEA_ROWS; ++row) {
        for (int col = 0; col < MP6_WS_SHAPE_SEA_COLS; ++col) {
            int base = e->baseVtx * 3 + (row * MP6_WS_SHAPE_SEA_COLS + col) * 4;
            float x = e->shapeCenterX + (col - MP6_WS_SHAPE_SEA_COLS / 2) * e->shapeTileX;
            float z = (row - 10) * e->shapeTileZ;
            for (int c = 0; c < 4; ++c) {
                HuVecF p = {x + (c & 1) * e->shapeTileX, e->shapePlaneY,
                            z + ((c & 2) ? 0.0f : e->shapeTileZ)};
                if (k <= 1.0f) p = e->vtx[0];
                e->vtx[base + c] = p;
                if (p.x < lo.x) lo.x = p.x;
                if (p.y < lo.y) lo.y = p.y;
                if (p.z < lo.z) lo.z = p.z;
                if (p.x > hi.x) hi.x = p.x;
                if (p.y > hi.y) hi.y = p.y;
                if (p.z > hi.z) hi.z = p.z;
            }
        }
    }
    e->obj->mesh.mesh.min = k > 1.0f ? lo : e->nativeMin;
    e->obj->mesh.mesh.max = k > 1.0f ? hi : e->nativeMax;
}

static void mp6_ws_extend_shape_faces(MP6WSExtendEntry *e, HSF_FACE *tail,
                                      const HSF_FACE *nativeFaces)
{
    for (int side = 0; side < 2; ++side) {
        for (int f = 0; f < e->shapeFaces; ++f) {
            HSF_FACE face = nativeFaces[f];
            HSF_FACE_INDEX swap = face.index[1];
            face.index[1] = face.index[2];
            face.index[2] = swap; /* Reflection reverses winding, not UVs. */
            int count = (face.type & 7) == HSF_FACE_TRI ? 3 : 4;
            for (int c = 0; c < count; ++c)
                face.index[c].vertex += e->baseVtx * (side + 1);
            tail[side * e->shapeFaces + f] = face;
        }
    }
    /* The shore texture has transparent wave bands. A deep-water sheet under
     * them supplies real depth-tested ocean, including beyond the finite Z
     * extent. Reuse only its opaque deep-water interval, not the shore art. */
    for (int f = 0; f < MP6_WS_SHAPE_SEA_FACES; ++f) {
        HSF_FACE face = nativeFaces[1];
        face.type = HSF_FACE_QUAD;
        for (int c = 0; c < 4; ++c) {
            face.index[c].vertex = e->baseVtx * 3 + f * 4 + c;
            face.index[c].st = e->baseSt + f * 4 + c;
        }
        tail[e->shapeFaces * 2 + f] = face;
    }
}

void mp6_widescreen_extend_shape_mirror(int16_t modelId, const char *objName)
{
    if (!Hu3DData || modelId < 0 || modelId >= HU3D_MODEL_MAX ||
        (Hu3DData[modelId].attr & (HU3D_ATTR_HOOKFUNC | HU3D_ATTR_PARTICLE |
                                  HU3D_ATTR_CAMERA | HU3D_ATTR_HOOK)) ||
        Hu3DData[modelId].linkMdlId != HU3D_MODELID_NONE) return;
    HSF_OBJECT *o = mp6_ws_extend_locate_mesh_impl(modelId, objName, TRUE, 0, TRUE);
    if (!o) return;
    MP6WSExtendEntry *e = mp6_ws_extend_find(o);
    if (e) return;
    HSF_DATA *hsf = Hu3DData[modelId].hsf;
    int count = o->mesh.vertex->count;
    if (count < 4 || count > MP6_WS_EXTEND_SHAPE_VERTEX_MAX ||
        !o->mesh.shape || o->mesh.shapeNum <= 0 || hsf->cenvNum ||
        hsf->clusterNum || o->mesh.cenvNum || o->mesh.vtxtop ||
        o->mesh.face->count < 2 || o->mesh.face->count > 2000) {
        mp6_ws_extend_refuse(objName, "unsupported shape-mirror layout"); return;
    }
    HuVecF *v = o->mesh.vertex->data;
    HSF_FACE *faces = o->mesh.face->data;
    if ((faces[1].type & 7) != HSF_FACE_QUAD) return;
    MP6WSExtendEntry pending = {0};
    pending.modelId = modelId; pending.hsf = hsf; pending.obj = o;
    pending.mode = MP6_WS_EXTEND_SHAPE_MIRROR;
    pending.baseVtx = count; pending.baseSt = o->mesh.st->count;
    pending.shapeFaces = o->mesh.face->count;
    pending.nativeMin = o->mesh.mesh.min; pending.nativeMax = o->mesh.mesh.max;
    float xMin = v[0].x, xMax = v[0].x, zMin = v[0].z, zMax = v[0].z;
    for (int i = 1; i < count; ++i) {
        xMin = fminf(xMin, v[i].x); xMax = fmaxf(xMax, v[i].x);
        zMin = fminf(zMin, v[i].z); zMax = fmaxf(zMax, v[i].z);
    }
    pending.shapeTileX = (xMax - xMin) * 0.2f;
    pending.shapeTileZ = zMax - zMin;
    pending.shapeCenterX = (xMax + xMin) * 0.5f;
    pending.shapePlaneY = v[0].y - 10.0f;
    if (pending.shapeTileX < 1.0f || pending.shapeTileZ < 1.0f) return;
    for (int i = 0; i < count; ++i) {
        int left = i, right = i;
        for (int j = 0; j < count; ++j) {
            if (fabsf(v[j].z - v[i].z) > 0.01f) continue;
            if (v[j].x < v[left].x) left = j;
            if (v[j].x > v[right].x) right = j;
        }
        if (v[right].x - v[left].x < 1.0f) return;
        pending.shapeSeam[0][i] = left;
        pending.shapeSeam[1][i] = right;
    }
    for (int s = 0; s < o->mesh.shapeNum; ++s) {
        HSF_BUFFER *shape = o->mesh.shape[s];
        if (!shape || shape == o->mesh.vertex || shape->count != count ||
            !shape->data || shape->data == v) {
            mp6_ws_extend_refuse(objName, "aliased shape source"); return;
        }
        HuVecF *points = shape->data;
        for (int i = 0; i < count; ++i) {
            if (!isfinite(points[i].x) || !isfinite(points[i].y) ||
                fabsf(points[i].z - v[i].z) > 0.01f ||
                points[i].x < points[pending.shapeSeam[0][i]].x - 0.01f ||
                points[i].x > points[pending.shapeSeam[1][i]].x + 0.01f) {
                mp6_ws_extend_refuse(objName, "shape rows change topology"); return;
            }
        }
    }
    for (int f = 0; f < pending.shapeFaces; ++f) {
        int n = (faces[f].type & 7) == HSF_FACE_TRI ? 3 :
                (faces[f].type & 7) == HSF_FACE_QUAD ? 4 : 0;
        if (!n) return;
        for (int c = 0; c < n; ++c)
            if (faces[f].index[c].vertex < 0 || faces[f].index[c].vertex >= count)
                return;
    }
    e = mp6_ws_extend_alloc();
    if (!e) return;
    *e = pending;
    if (!mp6_ws_extend_grow(modelId, o, count * 2 + MP6_WS_SHAPE_SEA_FACES * 4,
                            MP6_WS_SHAPE_SEA_FACES * 4,
                            pending.shapeFaces * 2 + MP6_WS_SHAPE_SEA_FACES,
                            mp6_ws_extend_shape_faces, e)) {
        e->hsf = NULL; e->obj = NULL; return;
    }
    e->vtx = o->mesh.vertex->data;
    e->st = o->mesh.st->data;
    for (int row = 0; row < MP6_WS_SHAPE_SEA_ROWS; ++row)
        for (int col = 0; col < MP6_WS_SHAPE_SEA_COLS; ++col)
            for (int c = 0; c < 4; ++c) {
                /* hama_umi's measured S=.8..1 interval is alpha=255 for
                 * every row. S=0 is entirely transparent shoreline. */
                float u = (c & 1) ? 1.0f : 0.8f;
                float t = (c & 2) ? 1.0f : 0.0f;
                if (col & 1) u = 1.8f - u;
                if (row & 1) t = 1.0f - t;
                e->st[e->baseSt + (row * MP6_WS_SHAPE_SEA_COLS + col) * 4 + c] =
                    (HuVec2f){u, t};
            }
    mp6_ws_extend_shape_apply(e, mp6_widescreen_scale_factor());
    GXInvalidateVtxCache();
}

/* Called after native shape/cluster/envelope evaluation and before draw.
 * Usually there are no registered shape extensions: that fast path is empty. */
void mp6_widescreen_shape_update(int16_t modelId)
{
    for (int i = 0; i < g_mp6WsExtendNum; ++i) {
        MP6WSExtendEntry *e = &g_mp6WsExtend[i];
        if (e->mode != MP6_WS_EXTEND_SHAPE_MIRROR || e->modelId != modelId ||
            !mp6_ws_model_live(modelId, e->hsf)) continue;
        mp6_ws_extend_apply(e, mp6_widescreen_scale_factor());
    }
}

void mp6_widescreen_extend_terrain_sides(int16_t modelId, const char *objName,
                                        float centerX, int mirror)
{
    mp6_ws_extend_terrain(modelId, objName, centerX, 1, mirror, FALSE, -1, 2, WS_PLANE);
}

void mp6_widescreen_extend_terrain_outer_sides(int16_t modelId, const char *objName,
                                              float centerX, float reach, int mirror)
{
    mp6_ws_extend_terrain(modelId, objName, centerX, reach, mirror, TRUE, -1, 2, WS_PLANE);
}

void mp6_widescreen_extend_terrain_outer_sides_material(int16_t modelId,
                                                        const char *objName,
                                                        float centerX, float reach,
                                                        int mirror, int material)
{
    if (material < 0 || material >= 0x1000) return;
    mp6_ws_extend_terrain(modelId, objName, centerX, reach, mirror, TRUE, material, 2, WS_PLANE);
}

void mp6_widescreen_extend_wall_outer_sides(int16_t modelId, const char *objName,
                                           float centerX, float reach, int mirror)
{
    mp6_ws_extend_terrain(modelId, objName, centerX, reach, mirror, TRUE, -1, 1, WS_PLANE);
}

void mp6_widescreen_extend_rafts_cliff(int16_t modelId)
{
    mp6_ws_extend_terrain(modelId, "obj2", 0, 3, FALSE, TRUE, -1, 1, WS_RAFTS_CLIFF);
}

void mp6_widescreen_extend_box_outer_sides(int16_t modelId, const char *objName,
                                          float centerX, float reach, int mirror)
{
    mp6_ws_extend_terrain(modelId, objName, centerX, reach, mirror, TRUE, -1, 3, WS_PLANE);
}

void mp6_widescreen_extend_wall_edges(int16_t modelId, const char *objName,
                                      float centerX, float reach, int mirror)
{
    /* Reuse the wall planner's XY silhouette/adjacency checks, but keep the
     * appended strip horizontal in X.  In particular, do not infer a Z
     * plane from a near-parallel edge: source endpoint Y/Z and STs remain
     * fixed while only the generated X positions follow the live aspect. */
    mp6_ws_extend_terrain(modelId, objName, centerX, reach, mirror, TRUE, -1, 1, WS_BOUNDARY_STRIP);
}

void mp6_widescreen_static_margins(int16_t modelId,
                                  const MP6WSStaticMargin *surfaces, int count)
{
    if (!Hu3DData || modelId < 0 || modelId >= HU3D_MODEL_MAX ||
        !surfaces || count <= 0 || count > 16) return;
    HU3D_MODEL *model = &Hu3DData[modelId];
    HSF_DATA *hsf = model->hsf;
    if (!hsf || model->linkMdlId != HU3D_MODELID_NONE ||
        (model->attr & (HU3D_ATTR_HOOKFUNC | HU3D_ATTR_PARTICLE | HU3D_ATTR_CAMERA |
                        HU3D_ATTR_MOTION_MODEL))) return;
    for (int i = 0; i < HU3D_MODEL_MAX; ++i) {
        if (i != modelId && Hu3DData[i].hsf == hsf) return;
    }
    for (int s = 0; s < count; ++s) {
        const MP6WSStaticMargin *surface = &surfaces[s];
        if (!surface->object || surface->plane < MP6_WS_MARGIN_TERRAIN ||
            surface->plane > MP6_WS_MARGIN_RECT || surface->material < -1 ||
            surface->material >= hsf->materialNum || !isfinite(surface->centerX) ||
            !isfinite(surface->reach) || surface->reach <= 0) return;
    }
    /* This operation consumes a fresh companion exactly once. In particular,
     * a repeated call must not treat appended faces as a new native prefix. */
    for (int i = 0; i < hsf->objectNum; ++i)
        if (hsf->object[i].type == HSF_OBJ_MESH &&
            mp6_ws_extend_find(&hsf->object[i])) return;
    /* Bake the independent copy's bind-pose positions AND normals before
     * freezing it. The imported pre-envelope normals are not render-ready. */
    if (hsf->cenvNum) {
        InitVtxParm(hsf);
        EnvelopeProc(hsf);
    }
    /* Skinning/cluster execution must stay disabled through the native model
     * attribute.  Keep the HSF-wide format counts intact: hsfdraw selects
     * F32 versus packed S8 normal arrays from cenvNum, and changing that
     * global would reinterpret a valid F32 normal buffer as bytes. */
    Hu3DModelAttrSet(modelId, HU3D_ATTR_ENVELOPE_OFF);
    for (int i = 0; i < hsf->objectNum; ++i) {
        HSF_OBJECT *object = &hsf->object[i];
        if (object->type != HSF_OBJ_MESH) continue;
        object->flags |= HSF_MATERIAL_DISPOFF;
        for (int s = 0; s < count; ++s) {
            const MP6WSStaticMargin *surface = &surfaces[s];
            if (!object->name || !surface->object ||
                strcmp(object->name, surface->object)) continue;
            if (!object->mesh.face || !object->mesh.face->data) break;
            /* The owner is now frozen, so the static planner may grow its
             * buffers. Restore render metadata afterwards: cenvNum selects
             * the baked mesh matrix as well as the deformation path. */
            int cenv = object->mesh.cenvNum;
            int cluster = object->mesh.clusterNum;
            int shape = object->mesh.shapeNum;
            object->mesh.cenvNum = object->mesh.clusterNum = object->mesh.shapeNum = 0;
            int nativeFaces = object->mesh.face->count;
            if (surface->plane == MP6_WS_MARGIN_RECT)
                mp6_ws_extend_rect(modelId, object->name, 0, 0, 0, TRUE,
                                   surface->mirror, surface->material, FALSE);
            else if (surface->plane == MP6_WS_MARGIN_TERRAIN || surface->plane == MP6_WS_MARGIN_WALL)
                mp6_ws_extend_terrain(modelId, object->name, surface->centerX,
                    surface->reach, surface->mirror, TRUE, surface->material,
                    surface->plane == MP6_WS_MARGIN_WALL ? 1 : 2, WS_PLANE);
            object->mesh.cenvNum = cenv;
            object->mesh.clusterNum = cluster;
            object->mesh.shapeNum = shape;
            if (object->mesh.face->count == nativeFaces) break;
            object->flags &= ~HSF_MATERIAL_DISPOFF;
            HSF_FACE *faces = object->mesh.face->data;
            /* Degenerate the copied prefix, never alias an allocation base or
             * overlap the original scenery. Original owner data is untouched. */
            for (int f = 0; f < nativeFaces; ++f)
                for (int c = 1; c < 4; ++c) faces[f].index[c] = faces[f].index[0];
            break;
        }
    }
    mp6_ws_rebuild_display_list(modelId, model->mallocNo);
}

/* Open far ends of QUAD strips running along (dirX, dirZ): each end grows
 * along its own side edges, in repeats of the strip's last section, so CLAMP
 * art keeps its density and rows of different lengths all carry on. With a
 * period, the last section is the cut-off start of one that long: the first
 * repeat finishes it and the rest are whole ones. */
void mp6_widescreen_extend_strip_ends_period(int16_t modelId, const char *objName, int occurrence,
                                             float dirX, float dirZ, float reach, int tiles,
                                             float period)
{
    float length = sqrtf(dirX * dirX + dirZ * dirZ);
    if (occurrence < 0 || !isfinite(length) || length < 0.001f || !isfinite(reach) || reach <= 0 ||
        tiles < 1 || tiles > 8 || !isfinite(period) || period < 0) return;
    HSF_OBJECT *o = mp6_ws_extend_locate_mesh_at(modelId, objName, TRUE, occurrence);
    if (!o) return;
    MP6WSExtendEntry *e = mp6_ws_extend_find(o);
    if (e) {
        if (e->mode == MP6_WS_EXTEND_EDGE) mp6_ws_extend_edge_apply(e, mp6_widescreen_scale_factor());
        return;
    }
    /* Registration-time adjacency scan only, never per frame. */
    if (o->mesh.face->count > 2048) return;
    MP6WSExtendEntry pending = {0};
    HuVecF *vertices = o->mesh.vertex->data;
    HuVec2f *uvs = o->mesh.st->data;
    HSF_FACE *faces = o->mesh.face->data;
    const int order[4] = {0, 2, 3, 1};
    dirX /= length; dirZ /= length;
    for (s32 f = 0; f < o->mesh.face->count; ++f) {
        HSF_FACE *face = &faces[f];
        BOOL usable = (face->typeSrc & HSF_FACE_MASK) == HSF_FACE_QUAD;
        for (int c = 0; c < 4 && usable; ++c)
            usable = face->index[c].vertex >= 0 && face->index[c].vertex < o->mesh.vertex->count &&
                     face->index[c].st >= 0 && face->index[c].st < o->mesh.st->count;
        for (int c = 0; c < 4 && usable; ++c) {
            int outer[2] = {order[c], order[(c + 1) % 4]};
            int inner[2] = {order[(c + 3) % 4], order[(c + 2) % 4]};
            MP6WSEdge edge = {0};
            HuVec2f insideUV[2];
            float span[2];
            BOOL end = TRUE;
            for (int j = 0; j < 2 && end; ++j) {
                HuVecF p = vertices[face->index[outer[j]].vertex];
                HuVecF q = vertices[face->index[inner[j]].vertex];
                HuVecF side = {p.x - q.x, p.y - q.y, p.z - q.z};
                span[j] = side.x * dirX + side.z * dirZ;
                /* Both side edges lead to this edge along the strip. */
                end = span[j] > 1.0f &&
                      span[j] > 0.95f * sqrtf(side.x * side.x + side.y * side.y + side.z * side.z);
                if (!end) break;
                edge.pos[j] = p;
                edge.posSlope[j].x = side.x / span[j];
                edge.posSlope[j].y = side.y / span[j];
                edge.posSlope[j].z = side.z / span[j];
                edge.uv[j] = uvs[face->index[outer[j]].st];
                insideUV[j] = uvs[face->index[inner[j]].st];
            }
            /* An edge another face also has is a joint between two sections. */
            for (s32 other = 0; other < o->mesh.face->count && end; ++other) {
                int n = other == f ? 0 : mp6_ws_terrain_corners(&faces[other]);
                for (int k = 0; k < n && end; ++k) {
                    HuVecF a = vertices[faces[other].index[k].vertex];
                    for (int m = 0; m < n && end; ++m) {
                        HuVecF b = vertices[faces[other].index[m].vertex];
                        end = !(fabsf(a.y - edge.pos[0].y) < 0.01f && mp6_ws_floor_same(a, edge.pos[0]) &&
                                fabsf(b.y - edge.pos[1].y) < 0.01f && mp6_ws_floor_same(b, edge.pos[1]));
                    }
                }
            }
            if (!end) continue;
            if (pending.edgeCount + tiles > MP6_WS_EXTEND_EDGE_MAX) {
                mp6_ws_extend_refuse(objName, "strip ends exceed capacity"); return;
            }
            edge.face = f;
            for (int tile = 0; tile < tiles; ++tile) {
                MP6WSEdge copy = edge;
                for (int j = 0; j < 2; ++j) {
                    float whole = period > 0 ? period : span[j];
                    float rest = whole - span[j] > 1.0f ? whole - span[j] : 0;
                    BOOL finish = rest > 0 && tile == 0;
                    copy.corner[j] = outer[j];
                    copy.tileOffset[j] = finish ? 0 : rest + (tile - (rest > 0)) * whole;
                    copy.tileSpan[j] = finish ? rest : whole;
                    copy.sourceIndex[j] = face->index[outer[j]];
                    if (tile) copy.sourceIndex[j].vertex = (s16)(o->mesh.vertex->count + (pending.edgeCount - 1) * 2 + j);
                    copy.tileInnerUV[j] = copy.uv[j] = finish ? edge.uv[j] : insideUV[j];
                    copy.uvSlope[j].x = (edge.uv[j].x - insideUV[j].x) / span[j];
                    copy.uvSlope[j].y = (edge.uv[j].y - insideUV[j].y) / span[j];
                }
                pending.edges[pending.edgeCount++] = copy;
            }
        }
    }
    if (!pending.edgeCount) { mp6_ws_extend_refuse(objName, "no open strip ends along the direction"); return; }
    if (o->mesh.vertex->count + pending.edgeCount * 2 > 32767 ||
        o->mesh.st->count + pending.edgeCount * 4 > 32767) return;
    e = mp6_ws_extend_alloc();
    if (!e) return;
    pending.modelId = modelId; pending.hsf = Hu3DData[modelId].hsf;
    pending.obj = o; pending.mode = MP6_WS_EXTEND_EDGE;
    pending.edgeSloped = TRUE; pending.edgeTiled = TRUE; pending.edgeReach = reach;
    pending.baseVtx = o->mesh.vertex->count; pending.baseSt = o->mesh.st->count;
    pending.nativeMin = o->mesh.mesh.min; pending.nativeMax = o->mesh.mesh.max;
    *e = pending;
    if (!mp6_ws_extend_grow(modelId, o, e->edgeCount * 2, e->edgeCount * 4, e->edgeCount,
                            mp6_ws_extend_write_faces_edge, e)) {
        e->obj = NULL; e->hsf = NULL; return;
    }
    e->vtx = o->mesh.vertex->data; e->st = o->mesh.st->data;
    mp6_ws_extend_edge_apply(e, mp6_widescreen_scale_factor());
    GXInvalidateVtxCache();
}

void mp6_widescreen_extend_floor_at(int16_t modelId, const char *objName, int occurrence,
                                      float y, float centerX, float centerZ, float reach)
{
    HSF_OBJECT *o = mp6_ws_extend_locate_mesh_at(modelId, objName, TRUE, occurrence);
    if (!o || !isfinite(y) || !isfinite(centerX) || !isfinite(centerZ) ||
        !isfinite(reach) || reach <= 0) return;
    MP6WSExtendEntry *e = mp6_ws_extend_find(o);
    if (e) {
        if (e->mode == MP6_WS_EXTEND_FLOOR) mp6_ws_extend_edge_apply(e, mp6_widescreen_scale_factor());
        return;
    }
    /* Registration-time adjacency scan only, never per frame. */
    if (o->mesh.face->count > 2048) return;
    HuVecF *v = o->mesh.vertex->data;
    HuVec2f *uv = o->mesh.st->data;
    HSF_FACE *faces = o->mesh.face->data;
    MP6WSExtendEntry pending = {0};
    for (s32 f = 0; f < o->mesh.face->count; ++f) {
        HSF_FACE *face = &faces[f];
        int count = mp6_ws_floor_corners(o, face, y);
        if (!count) continue;
        /* MDObjMesh emits native triangles as 0,2,1 (not 0,1,2), while
         * appended quads emit 0,2,3,1. Follow the actual draw winding. */
        const int orders[2][4] = {{0, 2, 1, 0}, {0, 2, 3, 1}};
        const int *order = orders[count == 4];
        for (int c = 0; c < count; ++c) {
            int first = order[c], next = order[(c + 1) % count], inner = order[(c + 2) % count];
            HuVecF a = v[face->index[first].vertex], b = v[face->index[next].vertex];
            HuVecF q = v[face->index[inner].vertex];
            float bx = b.x - a.x, bz = b.z - a.z, qx = q.x - a.x, qz = q.z - a.z;
            float det = bx * qz - bz * qx;
            float centerSide = bx * (centerZ - a.z) - bz * (centerX - a.x);
            /* Reject degenerate faces and inward-facing (hole) rims. */
            if (fabsf(det) < 0.01f || det * centerSide <= 0.01f) continue;
            BOOL shared = FALSE;
            for (s32 other = 0; other < o->mesh.face->count && !shared; ++other) {
                if (other == f) continue;
                int n = mp6_ws_floor_corners(o, &faces[other], y);
                if (!n) continue;
                const int *ow = orders[n == 4];
                for (int k = 0; k < n; ++k) {
                    HuVecF p0 = v[faces[other].index[ow[k]].vertex];
                    HuVecF p1 = v[faces[other].index[ow[(k + 1) % n]].vertex];
                    if ((mp6_ws_floor_same(a, p0) && mp6_ws_floor_same(b, p1)) ||
                        (mp6_ws_floor_same(a, p1) && mp6_ws_floor_same(b, p0))) shared = TRUE;
                }
            }
            if (shared) continue;
            if (pending.edgeCount == MP6_WS_EXTEND_EDGE_MAX) {
                mp6_ws_extend_refuse(objName, "too many floor boundary edges"); return;
            }
            MP6WSEdge *edge = &pending.edges[pending.edgeCount++];
            edge->face = f; edge->corner[0] = first; edge->corner[1] = next;
            edge->pos[0] = a; edge->pos[1] = b;
            HuVec2f ua = uv[face->index[first].st], ub = uv[face->index[next].st];
            HuVec2f uq = uv[face->index[inner].st];
            edge->uv[0] = ua; edge->uv[1] = ub;
            /* Mirror sampling across the border, not the existing floor.
             * Extrapolating directly outside a CLAMP atlas can hit transparent
             * padding. Reflection preserves texel density and continuity at
             * the seam while keeping samples on the authored side. */
            HuVec2f dx = {((ub.x-ua.x)*qz - (uq.x-ua.x)*bz)/det,
                         ((ub.y-ua.y)*qz - (uq.y-ua.y)*bz)/det};
            HuVec2f dz = {(bx*(uq.x-ua.x) - qx*(ub.x-ua.x))/det,
                         (bx*(uq.y-ua.y) - qx*(ub.y-ua.y))/det};
            for (int j = 0; j < 2; ++j) {
                float x = edge->pos[j].x - centerX, z = edge->pos[j].z - centerZ;
                float across = (x * -bz + z * bx) / (bx * bx + bz * bz);
                x -= 2 * across * -bz;
                z -= 2 * across * bx;
                edge->uvSlope[j].x = dx.x*x + dz.x*z;
                edge->uvSlope[j].y = dx.y*x + dz.y*z;
            }
        }
    }
    if (!pending.edgeCount) { mp6_ws_extend_refuse(objName, "no outer floor edges"); return; }
    pending.floorCenterX = centerX; pending.floorCenterZ = centerZ;
    pending.edgeReach = reach;
    mp6_ws_finish_edges(modelId, o, &pending, MP6_WS_EXTEND_FLOOR);
}

void mp6_widescreen_extend_floor(int16_t modelId, const char *objName,
                                float y, float centerX, float centerZ)
{
    mp6_widescreen_extend_floor_at(modelId, objName, 0, y, centerX, centerZ, 1);
}

/* Untextured planar backdrop: preserve the authored gradient and continue
 * each outer edge's own colors horizontally. Never stretch the source faces,
 * invent UVs, or extend an internal diagonal/hole. axis is the fixed plane
 * coordinate (Y for an XZ disc, Z for an XY backdrop). Registration only. */
void mp6_widescreen_extend_color_rim(int16_t modelId, const char *objName,
                                    int axis, float centerX, float centerOther)
{
    if ((axis != 1 && axis != 2) || !isfinite(centerX) || !isfinite(centerOther)) return;
    HSF_OBJECT *o = mp6_ws_extend_locate_mesh(modelId, objName, FALSE);
    if (!o) return;
    MP6WSExtendEntry *e = mp6_ws_extend_find(o);
    if (e) {
        if (e->mode == MP6_WS_EXTEND_COLOR_RIM) mp6_ws_extend_edge_apply(e, mp6_widescreen_scale_factor());
        return;
    }
    if ((o->mesh.st && o->mesh.st->count > 0) ||
        !o->mesh.color || !o->mesh.color->data || o->mesh.color->count <= 0 ||
        o->mesh.face->count > 2048) {
        mp6_ws_extend_refuse(objName, "color rim requires an untextured colored plane"); return;
    }
    HuVecF *v = o->mesh.vertex->data;
    HSF_FACE *faces = o->mesh.face->data;
    const int otherAxis = 3 - axis;
    const float plane = mp6_ws_edge_coord(v[0], axis);
    for (s32 i = 0; i < o->mesh.vertex->count; ++i) {
        if (!isfinite(v[i].x) || !isfinite(v[i].y) || !isfinite(v[i].z) ||
            fabsf(mp6_ws_edge_coord(v[i], axis) - plane) > 0.01f) return;
    }
    /* Validate the complete face set before the adjacency walk. */
    for (s32 f = 0; f < o->mesh.face->count; ++f) {
        int type = faces[f].typeSrc & HSF_FACE_MASK;
        if (type != HSF_FACE_TRI && type != HSF_FACE_QUAD) return;
        for (int c = 0; c < (type == HSF_FACE_TRI ? 3 : 4); ++c) {
            HSF_FACE_INDEX id = faces[f].index[c];
            if (id.vertex < 0 || id.vertex >= o->mesh.vertex->count ||
                id.normal < 0 || id.normal >= o->mesh.normal->count ||
                id.color < 0 || id.color >= o->mesh.color->count) return;
        }
    }
    MP6WSExtendEntry pending = {0};
    const int orders[2][4] = {{0,2,1,0}, {0,2,3,1}};
    for (s32 f = 0; f < o->mesh.face->count; ++f) {
        HSF_FACE *face = &faces[f];
        int count = (face->typeSrc & HSF_FACE_MASK) == HSF_FACE_TRI ? 3 : 4;
        const int *order = orders[count == 4];
        for (int c = 0; c < count; ++c) {
            int ca = order[c], cb = order[(c+1)%count], ci = order[(c+2)%count];
            HuVecF a = v[face->index[ca].vertex], b = v[face->index[cb].vertex];
            HuVecF inner = v[face->index[ci].vertex];
            float ax = a.x, ay = mp6_ws_edge_coord(a, otherAxis);
            float bx = b.x - ax, by = mp6_ws_edge_coord(b, otherAxis) - ay;
            float det = bx * (mp6_ws_edge_coord(inner, otherAxis)-ay) - by * (inner.x-ax);
            float side = bx * (centerOther-ay) - by * (centerX-ax);
            if (fabsf(det) < 0.01f || det * side <= 0.01f) continue;
            BOOL shared = FALSE;
            for (s32 g = 0; g < o->mesh.face->count && !shared; ++g) {
                if (g == f) continue;
                int n = (faces[g].typeSrc & HSF_FACE_MASK) == HSF_FACE_TRI ? 3 : 4;
                const int *ord = orders[n == 4];
                for (int j = 0; j < n; ++j) {
                    HuVecF p = v[faces[g].index[ord[j]].vertex];
                    HuVecF q = v[faces[g].index[ord[(j+1)%n]].vertex];
                    /* Position comparison also recognizes duplicated seam vertices. */
                    float py = mp6_ws_edge_coord(p, otherAxis), qy = mp6_ws_edge_coord(q, otherAxis);
                    float byAbs = ay + by;
                    if ((fabsf(p.x-ax)<0.01f && fabsf(py-ay)<0.01f && fabsf(q.x-b.x)<0.01f && fabsf(qy-byAbs)<0.01f) ||
                        (fabsf(q.x-ax)<0.01f && fabsf(qy-ay)<0.01f && fabsf(p.x-b.x)<0.01f && fabsf(py-byAbs)<0.01f)) shared = TRUE;
                }
            }
            if (shared) continue;
            if (pending.edgeCount == MP6_WS_EXTEND_EDGE_MAX) return;
            MP6WSEdge *edge = &pending.edges[pending.edgeCount++];
            edge->face = f; edge->corner[0] = ca; edge->corner[1] = cb;
            edge->pos[0] = a; edge->pos[1] = b;
        }
    }
    if (!pending.edgeCount || o->mesh.vertex->count + pending.edgeCount * 2 > 32767) return;
    e = mp6_ws_extend_alloc();
    if (!e) return;
    pending.modelId = modelId; pending.hsf = Hu3DData[modelId].hsf; pending.obj = o;
    pending.mode = MP6_WS_EXTEND_COLOR_RIM; pending.edgeReach = 1; pending.edgeAxis = (s16)axis;
    pending.floorCenterX = centerX;
    pending.baseVtx = o->mesh.vertex->count;
    pending.nativeMin = o->mesh.mesh.min; pending.nativeMax = o->mesh.mesh.max;
    *e = pending;
    if (!mp6_ws_extend_grow(modelId, o, e->edgeCount * 2, 0, e->edgeCount,
                            mp6_ws_extend_write_faces_edge, e)) {
        e->obj = NULL; e->hsf = NULL; return;
    }
    e->vtx = o->mesh.vertex->data;
    mp6_ws_extend_edge_apply(e, mp6_widescreen_scale_factor());
    GXInvalidateVtxCache();
}

/* Continue only the bottom boundary's own color indices. This is an explicit
 * native asset repair, not an aspect multiplier: it remains filled at k=1.
 * All original positions/faces/colors are retained by the shared rim writer. */
void mp6_widescreen_extend_color_rim_bottom(int16_t modelId, const char *objName,
                                           float centerX, float centerY, float bottomY)
{
    if (!isfinite(bottomY)) return;
    mp6_widescreen_extend_color_rim(modelId, objName, 2, centerX, centerY);
    HSF_OBJECT *o = mp6_ws_extend_locate_mesh(modelId, objName, FALSE);
    MP6WSExtendEntry *e = o ? mp6_ws_extend_find(o) : NULL;
    if (!e || e->mode != MP6_WS_EXTEND_COLOR_RIM) return;
    HuVecF *v = o->mesh.vertex->data;
    float nativeBottom = v[0].y;
    for (s32 i = 1; i < e->baseVtx; ++i)
        if (v[i].y < nativeBottom) nativeBottom = v[i].y;
    if (bottomY >= nativeBottom) return;
    e->colorNativeBottomY = nativeBottom;
    e->colorBottomY = bottomY;
    mp6_ws_extend_edge_apply(e, mp6_widescreen_scale_factor());
    GXInvalidateVtxCache();
}

/* The cave water is a 5x5 grid with a single vertex color. A continuous
 * sheet just below it fills the wide margins and the subpixel cracks at
 * four-way joints, without replacing any of the original tiles. */
static void mp6_ws_water_sheet_apply(MP6WSExtendEntry *e, float k)
{
    if (e->rimApplied && e->lastRimScale == k) return;
    e->obj->mesh.mesh.min = e->nativeMin;
    e->obj->mesh.mesh.max = e->nativeMax;
    for (int i = 0; i < 4; ++i) {
        HuVecF p = e->vtx[e->rimVtx[i]];
        if (k > 1) {
            p.x *= k;
            p.y -= 0.001f;
            if (p.x < e->obj->mesh.mesh.min.x) e->obj->mesh.mesh.min.x = p.x;
            if (p.x > e->obj->mesh.mesh.max.x) e->obj->mesh.mesh.max.x = p.x;
            if (p.y < e->obj->mesh.mesh.min.y) e->obj->mesh.mesh.min.y = p.y;
        } else p.x = 0;
        e->vtx[e->baseVtx + i] = p;
    }
    e->lastRimScale = k;
    e->rimApplied = TRUE;
}

static void mp6_ws_write_water_sheet(MP6WSExtendEntry *e, HSF_FACE *tail, const HSF_FACE *faces)
{
    *tail = faces[0];
    for (int i = 0; i < 4; ++i) tail->index[i].vertex = (s16)(e->baseVtx + i);
}

static void mp6_ws_rapids_cave(int16_t modelId)
{
    HSF_OBJECT *o = mp6_ws_extend_locate_mesh(modelId, "grid7", FALSE);
    if (!o || mp6_ws_extend_find(o) || o->mesh.vertex->count != 36 ||
        o->mesh.face->count != 25 || !o->mesh.color || !o->mesh.color->data) return;
    HSF_FACE *faces = o->mesh.face->data;
    HuVecF *v = o->mesh.vertex->data;
    static const s16 corners[4] = {0, 5, 30, 35};
    if ((faces[0].typeSrc & HSF_FACE_MASK) != HSF_FACE_QUAD) return;
    for (int i = 0; i < 4; ++i) {
        HSF_FACE_INDEX id = faces[0].index[i];
        if (id.normal < 0 || id.normal >= o->mesh.normal->count ||
            id.color < 0 || id.color >= o->mesh.color->count) return;
        HuVecF p = v[corners[i]];
        if (p.x != (i & 2 ? 2.5f : -2.5f) || p.z != (i & 1 ? 2.5f : -2.5f) || p.y != 0)
            return;
    }
    MP6WSExtendEntry *e = mp6_ws_extend_alloc();
    if (!e) return;
    memset(e, 0, sizeof(*e));
    e->modelId = modelId; e->hsf = Hu3DData[modelId].hsf; e->obj = o;
    e->mode = MP6_WS_EXTEND_WATER_SHEET; e->baseVtx = o->mesh.vertex->count;
    e->nativeMin = o->mesh.mesh.min; e->nativeMax = o->mesh.mesh.max;
    memcpy(e->rimVtx, corners, sizeof(corners));
    if (!mp6_ws_extend_grow(modelId, o, 4, 0, 1, mp6_ws_write_water_sheet, e)) {
        e->obj = NULL; e->hsf = NULL; return;
    }
    e->vtx = o->mesh.vertex->data;
    mp6_ws_water_sheet_apply(e, mp6_widescreen_scale_factor());
    GXInvalidateVtxCache();
}

/* Wrasslin' Rapids uses the same banks for day and night. Continue the
 * upper grass lip at y = 45 and tuck the two open stretches of wall under
 * the water at y = -3.01. Leave the animated foam and collision mesh alone. */
static void mp6_ws_rapids_bank(int16_t modelId, BOOL caveWall)
{
    HSF_OBJECT *o = mp6_ws_extend_locate(modelId, caveWall ? "obj2" : "sougen");
    if (!o) return;
    MP6WSExtendEntry *e = mp6_ws_extend_find(o);
    if (e) {
        if (e->mode == MP6_WS_EXTEND_FLOOR)
            mp6_ws_extend_edge_apply(e, mp6_widescreen_scale_factor());
        return;
    }
    HuVecF *v = o->mesh.vertex->data;
    HuVec2f *uv = o->mesh.st->data;
    HSF_FACE *faces = o->mesh.face->data;
    MP6WSExtendEntry pending = {0};
    for (s32 f = 0; f < o->mesh.face->count; ++f) {
        HSF_FACE *face = &faces[f];
        int count = mp6_ws_terrain_corners(face);
        const int orders[2][4] = {{0, 2, 1, 0}, {0, 2, 3, 1}};
        if (!count) continue;
        const int *order = orders[count - 3];
        for (int k = 0; k < count; ++k) {
            int ia = order[k], ib = order[(k + 1) % count];
            HSF_FACE_INDEX a = face->index[ia], b = face->index[ib];
            if (a.vertex < 0 || a.vertex >= o->mesh.vertex->count ||
                b.vertex < 0 || b.vertex >= o->mesh.vertex->count) return;
            HuVecF p = v[a.vertex], q = v[b.vertex];
            if (!isfinite(p.x) || !isfinite(p.y) || !isfinite(p.z) ||
                !isfinite(q.x) || !isfinite(q.y) || !isfinite(q.z)) return;
            BOOL lower = fabsf(p.y + 3.01f) < 0.01f && fabsf(q.y + 3.01f) < 0.01f;
            if (!lower && (caveWall || fabsf(p.y - 45) > 0.01f || fabsf(q.y - 45) > 0.01f)) continue;
            if (a.st < 0 || a.st >= o->mesh.st->count ||
                b.st < 0 || b.st >= o->mesh.st->count) return;
            if (lower) {
                BOOL cave = caveWall && p.x < -590 && p.x > -760 && p.z > 250 && q.z < 430;
                BOOL tracks = !caveWall && p.x > 545 && p.x < 585 && p.z > -380 && q.z < -325;
                if (p.z >= q.z || (!cave && !tracks)) continue;
            }
            /* The inner bank is visible only where the train rounds the
             * corner. Stop the two short strips before the track bed. */
            BOOL inner = !lower && fabsf(p.x) < 500 && p.z > -700;
            if (inner && (fminf(p.x, q.x) < 100 || fmaxf(p.z, q.z) > -100)) continue;
            if (pending.edgeCount >= MP6_WS_EXTEND_EDGE_MAX) return;
            MP6WSEdge *edge = &pending.edges[pending.edgeCount++];
            edge->face = f;
            edge->corner[0] = ia; edge->corner[1] = ib;
            edge->pos[0] = p; edge->pos[1] = q;
            edge->uv[0] = uv[a.st]; edge->uv[1] = uv[b.st];
            /* Both banks share the same repeating planar grass mapping.
             * Shared endpoints must move identically across model seams. */
            for (int j = 0; j < 2; ++j) {
                HuVecF r = edge->pos[j];
                HuVecF delta = inner ? (HuVecF){-64, 0, 64} : (HuVecF){r.x, 0, r.z + 200};
                if (lower) delta = (HuVecF){48, 0, 0};
                edge->posSlope[j] = delta;
                if (!lower)
                    edge->uvSlope[j] = (HuVec2f){delta.x * 0.005210f, delta.z * -0.005567f};
            }
        }
    }
    if (!pending.edgeCount) return;
    pending.edgeReach = 0.65f;
    pending.edgeSloped = TRUE;
    mp6_ws_finish_edges(modelId, o, &pending, MP6_WS_EXTEND_FLOOR);
}

/* Endurance Alley. Only explicitly listed course meshes are extended.
 * Its wall strips run lengthwise in straight sections and across the
 * tunnel in bends, so their open edges live on different strip rails. */
typedef enum {
    MP6_ALLEY_BEND, MP6_ALLEY_EXIT, MP6_ALLEY_WALLED_EXIT, MP6_ALLEY_CLIFF,
    MP6_ALLEY_LEDGE, MP6_ALLEY_SKY, MP6_ALLEY_STARS
} MP6WSAlleySurface;

static void mp6_ws_alley_surface(int16_t id, const char *name, MP6WSAlleySurface surface)
{
    HSF_OBJECT *o = mp6_ws_extend_locate(id, name);
    if (!o || mp6_ws_extend_find(o)) return;
    HSF_FACE *faces = o->mesh.face->data;
    const HuVecF *v = o->mesh.vertex->data;
    const int count = o->mesh.face->count;
    const BOOL isExit = surface == MP6_ALLEY_EXIT || surface == MP6_ALLEY_WALLED_EXIT;
    const BOOL arch = surface == MP6_ALLEY_BEND || isExit;
    if (count != (arch ? 5 : surface == MP6_ALLEY_CLIFF ? 79 : 1)) return;

    MP6WSExtendEntry pending = {0};
    pending.edgeSloped = TRUE;
    pending.edgeReach = 1;
    for (int f = 0; f < count; ++f) {
        HSF_FACE_INDEX indices[34];
        int n = mp6_ws_rim_indices(o, &faces[f], indices, 34);
        if (n < 4 || (arch && n != 22) || (surface == MP6_ALLEY_LEDGE && n != 4) ||
            (surface == MP6_ALLEY_SKY && n != 18) || (surface == MP6_ALLEY_STARS && n != 34)) return;
        if (surface == MP6_ALLEY_BEND && !mp6_ws_alley_join(&pending, o, f, indices, n, 1, TRUE)) return;
        for (int i = 0; i < n; ++i) {
            int next = mp6_ws_rim_next(i, n);
            HSF_FACE_INDEX a = indices[i], b = indices[next];
            HuVecF p = v[a.vertex], q = v[b.vertex];
            BOOL lip = i == 0 || i == n - 1;
            if (arch) {
                if (lip) {
                    if (p.y < 499 || q.y < 499) return;
                } else if (!isExit || f != 4 || p.z > -3010 || q.z > -3010) {
                    continue;
                } else if (surface == MP6_ALLEY_WALLED_EXIT && p.x <= 0 && q.x <= 0) {
                    /* Section 2 has the cliff behind the left rim. Section 4
                     * uses the same arch without the cliff and needs both sides. */
                    continue;
                }
            } else if (surface == MP6_ALLEY_CLIFF) {
                if (!((p.x < -2941 && q.x < -2941) || (p.x > 1052 && q.x > 1052) ||
                      (p.z >= 13009 && q.z >= 13009))) continue;
            }
            MP6WSEdge *edge = mp6_ws_rim_add(&pending, o, f, a, b);
            if (!edge) return;
            for (int j = 0; j < 2; ++j) {
                int c = j ? next : i;
                HuVecF pos = edge->pos[j];
                HuVecF *d = &edge->posSlope[j];
                HuVec2f *uv = &edge->uvSlope[j];
                if (arch && lip) {
                    d->y = 850;
                    uv->x = i ? -0.8f : 0.8f;
                } else if (arch) {
                    d->x = pos.x * 0.6f;
                    d->z = -50;
                    uv->y = -0.7f;
                } else if (surface == MP6_ALLEY_CLIFF) {
                    d->x = pos.x < -2941 ? -1500 : pos.x > 1052 ? 9500 : 0;
                    d->z = pos.z >= 13009 ? 11200 : 0;
                    uv->x = d->x * 0.006f;
                } else if (surface == MP6_ALLEY_LEDGE) {
                    /* The rocky shoulder is outside the battlements. Give
                     * adjacent instances a narrow overlap at both ends. */
                    d->x = pos.x < -1400 ? -2 : 480;
                    d->z = (pos.z - 1000) * 0.003f;
                    uv->x = -d->x / 433.043f;
                    uv->y = -d->z / 600;
                } else if (surface == MP6_ALLEY_STARS) {
                    if (c < 2 || c >= n - 2) {
                        d->x = c < 2 ? 8800 : -8800;
                        d->z = 4700;
                        uv->x = -d->x * 0.000054f;
                    }
                    d->y = (c & 1) ? -1400 : 1000;
                    uv->y = d->y / 15000;
                } else {
                    /* The curved horizon repeats once per strip segment. */
                    if (c < 2) {
                        d->x = -380; d->z = 2220; uv->x = -2.85f;
                    } else if (c >= n - 2) {
                        d->x = 12200; d->z = -1220; uv->x = 15.64f;
                        if (!(c & 1)) { d->y = -2200; uv->y = -0.12f; }
                    }
                    if (c & 1) { d->y = 2700; uv->y = 0.58f; }
                }
            }
        }
    }
    /* Keep the padded border of the sky textures out of the join. The
     * original UVs are saved on the edges for restoring 4:3 on resize. */
    if (arch) pending.edgeOverscan = 0.15f;
    if (surface == MP6_ALLEY_LEDGE) pending.edgeOverscan = 0.05f;
    if (surface == MP6_ALLEY_STARS) pending.edgeOverscan = 0.10f;
    if (surface == MP6_ALLEY_SKY) pending.edgeOverscan = 0.02f;
    pending.skyInsetU = surface == MP6_ALLEY_STARS ? 0.025f : 0;
    pending.skyInsetV = surface == MP6_ALLEY_SKY ? 0.01f : 0;
    mp6_ws_finish_edges(id, o, &pending, MP6_WS_EXTEND_STRIP_RIM);
}

/* The bridge passes through the plane of the distant clouds. Mirror
 * whole panels on the exposed side only. Stretching a rim diagonally
 * bends the stripes, and growing both sides cuts through the walkway.
 * The last bridge also needs a distant layer behind the moving panels. */
static void mp6_ws_alley_clouds_apply(MP6WSExtendEntry *e, float k)
{
    if (e->rimApplied && e->lastRimScale == k) return;
    HuVecF *lo = &e->obj->mesh.mesh.min, *hi = &e->obj->mesh.mesh.max;
    *lo = e->nativeMin;
    *hi = e->nativeMax;
    float side = e->edgeCount == 1 ? 5000 : -5000;
    for (int tile = 0; tile < e->edgeCount; ++tile) {
        for (int i = 0; i < 4; ++i) {
            /* The gap above the far clouds is also visible at 4:3.
             * The near panel has no upper copy, so this never crosses the road. */
            BOOL active = k > 1 || tile == 1;
            HuVecF p = e->vtx[active ? i : 0];
            if (active && tile == 5) {
                p.x = 14 * p.x + 3000;
                p.y = 8 * p.y - 14400;
                p.z -= 14900;
            } else if (active) {
                if (tile == 0 || tile >= 3) p.x = side - p.x;
                if (tile) {
                    /* Follow the slight pitch of the source quad. */
                    float sign = (tile & 1) ? 1 : -1;
                    p.y = sign * 2 * fabsf(p.y) - p.y;
                    p.z = sign * 2 * fabsf(p.z) - p.z;
                }
            }
            e->vtx[e->baseVtx + tile * 4 + i] = p;
            if (p.x < lo->x) lo->x = p.x;
            if (p.y < lo->y) lo->y = p.y;
            if (p.z < lo->z) lo->z = p.z;
            if (p.x > hi->x) hi->x = p.x;
            if (p.y > hi->y) hi->y = p.y;
            if (p.z > hi->z) hi->z = p.z;
        }
    }
    e->rimApplied = TRUE;
    e->lastRimScale = k;
}

static void mp6_ws_alley_cloud_faces(MP6WSExtendEntry *e, HSF_FACE *tail, const HSF_FACE *faces)
{
    for (int tile = 0; tile < e->edgeCount; ++tile) {
        tail[tile] = faces[0];
        HSF_FACE_INDEX *ix = tail[tile].index;
        for (int i = 0; i < 4; ++i) ix[i].vertex += (s16)(e->baseVtx + tile * 4);
        if (tile < 3) {
            /* A single reflection reverses the draw winding. */
            HSF_FACE_INDEX tmp = ix[1];
            ix[1] = ix[2];
            ix[2] = tmp;
        }
    }
}

static void mp6_ws_alley_clouds(int16_t id, const char *name, int tiles)
{
    HSF_OBJECT *o = mp6_ws_extend_locate(id, name);
    if (!o || mp6_ws_extend_find(o) || o->mesh.face->count != 1 || o->mesh.vertex->count != 4) return;
    HSF_FACE *f = o->mesh.face->data;
    HSF_FACE_INDEX indices[4];
    if ((f->typeSrc & HSF_FACE_MASK) != HSF_FACE_QUAD || mp6_ws_rim_indices(o, f, indices, 4) != 4) return;
    for (int i = 0; i < 4; ++i) {
        HuVecF p = ((HuVecF *)o->mesh.vertex->data)[i];
        if (fabsf(fabsf(p.x) - 2500) > 0.01f || fabsf(fabsf(p.y) - 2500) > 0.01f ||
            fabsf(p.z) > 4 || p.z * p.y < 0) return;
    }
    MP6WSExtendEntry *e = mp6_ws_extend_alloc();
    if (!e) return;
    memset(e, 0, sizeof(*e));
    e->modelId = id; e->hsf = Hu3DData[id].hsf; e->obj = o;
    e->mode = MP6_WS_EXTEND_CLOUDS; e->baseVtx = 4; e->edgeCount = tiles;
    e->nativeMin = o->mesh.mesh.min; e->nativeMax = o->mesh.mesh.max;
    if (!mp6_ws_extend_grow(id, o, 4 * tiles, 0, tiles, mp6_ws_alley_cloud_faces, e)) {
        e->obj = NULL; e->hsf = NULL; return;
    }
    e->vtx = o->mesh.vertex->data;
    mp6_ws_alley_clouds_apply(e, mp6_widescreen_scale_factor());
    GXInvalidateVtxCache();
}

/* Opaque lava below the moving tiles, then the original translucent
 * distance fade, then its outer edges. Appending the opaque layer last
 * would cover the gradient where the original tiles end. */
enum {
    MP6_LAVA_W = 43, MP6_LAVA_H = 63,
    MP6_LAVA_FACES = (MP6_LAVA_W - 1) * (MP6_LAVA_H - 1)
};

/* The lava repeats every five cells. Its UVs wander at individual
 * corners, so a single flat quad leaves a line through bright ripples.
 * Save one period from the original strip in the UV scratch arrays. */
static BOOL mp6_ws_lava_period(HSF_OBJECT *tiles, MP6WSExtendEntry *e)
{
    if (!tiles || tiles->mesh.vertex->count != 121 || tiles->mesh.face->count != 10 ||
        tiles->mesh.st->count != 400) return FALSE;
    const HSF_FACE *faces = tiles->mesh.face->data;
    const HuVecF *v = tiles->mesh.vertex->data;
    const HuVec2f *uv = tiles->mesh.st->data;
    unsigned seen = 0;
    for (int f = 0; f < 10; ++f) {
        HSF_FACE_INDEX ix[22];
        if (faces[f].mat != faces[0].mat || mp6_ws_rim_indices(tiles, faces+f, ix, 22) != 22) return FALSE;
        for (int i = 0; i < 22; ++i) {
            HuVecF p = v[ix[i].vertex];
            int x = ix[i].vertex / 11, z = ix[i].vertex % 11;
            if (fabsf(p.x - (x-5)*200) > 0.01f || fabsf(p.z - (z-5)*200) > 0.01f) return FALSE;
            int j = (x % 5)*5 + z % 5;
            HuVec2f st = uv[ix[i].st];
            e->rimU[j] = st.x - 1 - p.x/1000;
            e->rimV[j] = st.y - p.z/1000;
            seen |= 1u << j;
        }
    }
    return seen == (1u << 25) - 1;
}

static void mp6_ws_alley_lava_faces(MP6WSExtendEntry *e, HSF_FACE *tail, const HSF_FACE *faces)
{
    int n = e->obj->mesh.face->count;
    mp6_ws_extend_write_faces_edge(e, tail + MP6_LAVA_FACES, faces);
    HSF_FACE *base = tail - n;
    memcpy(base + MP6_LAVA_FACES, faces, n * sizeof(*faces));
    const int offset[] = {1, MP6_LAVA_H + 1, 0, MP6_LAVA_H};
    for (int x = 0; x < MP6_LAVA_W - 1; ++x) {
        for (int z = 0; z < MP6_LAVA_H - 1; ++z, ++base) {
            *base = faces[0];
            base->typeSrc = (faces[0].typeSrc & ~HSF_FACE_MASK) | HSF_FACE_QUAD;
            base->mat = e->skirtMat;
            for (int i = 0; i < 4; ++i) {
                int j = 2*e->edgeCount + x*MP6_LAVA_H + z + offset[i];
                base->index[i] = faces[0].index[0];
                base->index[i].vertex = (s16)(e->baseVtx + j);
                base->index[i].st = (s16)(e->baseSt + j);
            }
        }
    }
}

static void mp6_ws_alley_lava_apply(MP6WSExtendEntry *e, float k)
{
    if (e->rimApplied && e->lastRimScale == k) return;
    mp6_ws_extend_edge_apply(e, k);
    /* Match every cell along the original perimeter. Beyond the last
     * tile a single row continues beneath the distant fade. */
    HuVecF *lo = &e->obj->mesh.mesh.min, *hi = &e->obj->mesh.mesh.max;
    for (int i = 0; i < MP6_LAVA_W; ++i) {
        int x = i == 0 ? -65 : i == MP6_LAVA_W-1 ? 35 : i-16;
        for (int j = 0; j < MP6_LAVA_H; ++j) {
            int z = j == 0 ? -65 : j == MP6_LAVA_H-1 ? 40 : j-26;
            int slot = ((x+65)%5)*5 + (z+65)%5;
            int offset = 2*e->edgeCount + i*MP6_LAVA_H + j;
            HuVecF p = {0, -20.15f, 0};
            if (k > 1) {
                p.x = (x*200 + 700) / 1.407477f;
                p.z = (z*200 + 50) / 1.898831f;
                if (p.x < lo->x) lo->x = p.x;
                if (p.x > hi->x) hi->x = p.x;
                if (p.z < lo->z) lo->z = p.z;
                if (p.z > hi->z) hi->z = p.z;
                if (p.y < lo->y) lo->y = p.y;
            }
            e->vtx[e->baseVtx + offset] = p;
            e->st[e->baseSt + offset] = (HuVec2f){1 + x*0.2f + e->rimU[slot], z*0.2f + e->rimV[slot]};
        }
    }
}

static void mp6_ws_alley_fade(int16_t id, BOOL lava)
{
    HSF_OBJECT *o = mp6_ws_extend_locate(id, lava ? "grid373" : "grid383");
    if (!o || mp6_ws_extend_find(o) || o->mesh.face->count != (lava ? 8 : 6) ||
        o->mesh.vertex->count != (lava ? 11 : 8) || o->mesh.st->count != (lava ? 26 : 18)) return;
    MP6WSExtendEntry pending = {0};
    HSF_FACE *faces = o->mesh.face->data;
    const HuVecF *v = o->mesh.vertex->data;
    pending.edgeSloped = TRUE;
    pending.edgeReach = 1;
    for (int f = 0; f < 6; ++f) {
        HSF_FACE_INDEX indices[3];
        if (mp6_ws_rim_indices(o, &faces[f], indices, 3) != 3) return;
        for (int i = 0; i < 3; ++i) {
            HSF_FACE_INDEX a = indices[i], b = indices[(i + 1) % 3];
            HuVecF p = v[a.vertex], q = v[b.vertex];
            BOOL right = p.x == 2500 && q.x == 2500;
            BOOL left = p.x == -2500 && q.x == -2500;
            BOOL far = p.z == -2500 && q.z == -2500;
            if (!right && !(lava && (left || far))) continue;
            MP6WSEdge *edge = mp6_ws_rim_add(&pending, o, f, a, b);
            if (!edge) return;
            for (int j = 0; j < 2; ++j) {
                HuVecF pos = edge->pos[j];
                edge->posSlope[j].x = pos.x == 2500 ? 6200 : pos.x == -2500 ? -7600 : 0;
                edge->posSlope[j].z = pos.z == -2500 ? -8800 : 0;
            }
        }
    }
    if (!pending.edgeCount) return;
    if (!lava) {
        mp6_ws_finish_edges(id, o, &pending, MP6_WS_EXTEND_STRIP_RIM);
        return;
    }
    HSF_OBJECT *tiles = mp6_ws_extend_locate(id, "grid371");
    if (!mp6_ws_lava_period(tiles, &pending)) return;
    MP6WSExtendEntry *e = mp6_ws_extend_alloc();
    if (!e) return;
    *e = pending;
    e->modelId = id; e->hsf = Hu3DData[id].hsf; e->obj = o;
    e->mode = MP6_WS_EXTEND_LAVA;
    e->baseVtx = o->mesh.vertex->count; e->baseSt = o->mesh.st->count;
    e->nativeMin = o->mesh.mesh.min; e->nativeMax = o->mesh.mesh.max;
    e->skirtMat = ((HSF_FACE *)tiles->mesh.face->data)[0].mat;
    int added = MP6_LAVA_W * MP6_LAVA_H + 2 * e->edgeCount;
    if (!mp6_ws_extend_grow(id, o, added, added, MP6_LAVA_FACES + e->edgeCount, mp6_ws_alley_lava_faces, e)) {
        e->obj = NULL; e->hsf = NULL; return;
    }
    e->vtx = o->mesh.vertex->data; e->st = o->mesh.st->data;
    mp6_ws_alley_lava_apply(e, mp6_widescreen_scale_factor());
    GXInvalidateVtxCache();
}

/* Adjacent castle sections are separate instances. Their transformed
 * edges can quantize to opposite sides of the same sample. Tuck a narrow
 * lip below each shared end, without changing the walkable surface. */
static void mp6_ws_alley_walk(int16_t id, const char *name, int occurrence)
{
    HSF_OBJECT *o = mp6_ws_extend_locate_mesh_at(id, name, TRUE, occurrence);
    if (!o || mp6_ws_extend_find(o) || o->mesh.face->count > 160) return;
    const BOOL wall = o->mesh.vertex->count == 147 && o->mesh.face->count == 130;
    /* Match the top of the pit lining to the bevel on the broken path.
     * Keep the entire opening and the drop below it. */
    const BOOL pit = o->mesh.vertex->count == 50 && o->mesh.face->count == 10;
    const float rim = pit ? -10 : 0;
    MP6WSExtendEntry pending = {0};
    pending.edgeSloped = TRUE;
    pending.edgeReach = 0.45f;
    pending.edgeOverscan = 1;
    const HSF_FACE *faces = o->mesh.face->data;
    const HuVecF *v = o->mesh.vertex->data;
    for (int f = 0; f < o->mesh.face->count; ++f) {
        HSF_FACE_INDEX ix[128];
        int n = mp6_ws_rim_indices(o, &faces[f], ix, 128);
        if (n < 3) return;
        for (int i = 0; i < n; ++i) {
            HSF_FACE_INDEX a = ix[i], b = ix[mp6_ws_rim_next(i, n)];
            HuVecF p = v[a.vertex], q = v[b.vertex];
            if (fabsf(p.y - rim) > 0.01f || fabsf(q.y - rim) > 0.01f) continue;
            BOOL end = fabsf(p.z-q.z) < 0.01f &&
                       (fabsf(p.z) < 0.01f || fabsf(p.z+3000) < 0.01f);
            BOOL side = fabsf(p.x-q.x) < 0.01f && fabsf(p.x) >= 500 && fabsf(p.z-q.z) > 2700;
            BOOL foot = wall && fabsf(p.x - q.x) < 0.01f && fabsf(p.z - q.z) > 30;
            if (!end && !side && !foot && !pit) continue;
            MP6WSEdge *edge = mp6_ws_rim_add(&pending, o, f, a, b);
            if (!edge) return;
            for (int j = 0; j < 2; ++j) {
                HuVecF pos = edge->pos[j];
                edge->posSlope[j] = (HuVecF){
                    side ? copysignf(1, pos.x) : 0,
                    pit ? 0.5f : wall ? -1 : -0.125f,
                    end ? (pos.z < -1500 ? -1 : 1) : 0
                };
            }
        }
    }
    mp6_ws_finish_edges(id, o, &pending, MP6_WS_EXTEND_STRIP_RIM);
}

/* The drawbridge pivots on its top edge. Continue its end grain one
 * unit below the deck to meet the stone ledge as the bridge turns.
 * Extending the stationary ledge instead would cover the wood. */
static void mp6_ws_alley_bridge(int16_t id)
{
    HSF_OBJECT *o = mp6_ws_extend_locate_mesh(id, "cube390", TRUE);
    if (!o || mp6_ws_extend_find(o) || o->mesh.vertex->count != 8 || o->mesh.face->count != 6) return;
    const HSF_FACE *faces = o->mesh.face->data;
    const HuVecF *v = o->mesh.vertex->data;
    MP6WSExtendEntry pending = {0};
    pending.edgeSloped = TRUE;
    for (int f = 0; f < o->mesh.face->count; ++f) {
        HSF_FACE_INDEX ix[4];
        if (mp6_ws_rim_indices(o, &faces[f], ix, 4) != 4) return;
        int at = -1;
        for (int i = 0; i < 4; ++i) {
            HuVecF a = v[ix[i].vertex], b = v[ix[mp6_ws_rim_next(i, 4)].vertex];
            if (fabsf(a.z) > 0.01f) {
                at = -1;
                break;
            }
            if (fabsf(a.y + 80) < 0.01f && fabsf(b.y + 80) < 0.01f) at = i;
        }
        if (at < 0) continue;
        MP6WSEdge *edge = mp6_ws_rim_add(&pending, o, f, ix[at], ix[mp6_ws_rim_next(at, 4)]);
        if (!edge) return;
        /* Taper the ends so the side faces keep their original outline. */
        for (int j = 0; j < 2; ++j) {
            edge->pos[j].x -= copysignf(140, edge->pos[j].x);
            edge->pos[j].y -= 1;
        }
        mp6_ws_finish_edges(id, o, &pending, MP6_WS_EXTEND_STRIP_RIM);
        return;
    }
}

/* The sign and post sit under the course model. They have finished
 * their exit before the victory music starts. Only hide their meshes,
 * leaving the motion and the moon's shadow receiver in place. */
void mp6_widescreen_alley_finish(int16_t id)
{
    HSF_OBJECT *post = mp6_ws_extend_locate(id, "cube148");
    HSF_OBJECT *board = mp6_ws_extend_locate(id, "cube149");
    if (!post || !board || post->mesh.vertex->count != 8 || post->mesh.face->count != 5 ||
        board->mesh.vertex->count != 8 || board->mesh.face->count != 6) return;
    post->flags |= HSF_MATERIAL_DISPOFF;
    board->flags |= HSF_MATERIAL_DISPOFF;
}

/* The animated color wash behind the moon ends at a 32-sided rim.
 * Continue its outer texels horizontally. Leave the inner gradient and
 * the moon's landing surface untouched. */
static void mp6_ws_alley_finale(int16_t id)
{
    HSF_OBJECT *o = mp6_ws_extend_locate(id, "cyl146");
    if (!o || mp6_ws_extend_find(o) || o->mesh.vertex->count != 321 ||
        o->mesh.face->count != 41) return;
    const HSF_FACE *faces = o->mesh.face->data;
    const HuVecF *v = o->mesh.vertex->data;
    HSF_FACE_INDEX indices[66];
    int n = mp6_ws_rim_indices(o, &faces[40], indices, 66);
    if (n != 66) return;
    MP6WSExtendEntry pending = {0};
    pending.edgeSloped = TRUE;
    pending.edgeReach = 1;
    for (int i = 0; i < n; ++i) {
        HSF_FACE_INDEX a = indices[i], b = indices[mp6_ws_rim_next(i, n)];
        if (fabsf(v[a.vertex].z) > 0.01f || fabsf(v[b.vertex].z) > 0.01f) continue;
        MP6WSEdge *edge = mp6_ws_rim_add(&pending, o, 40, a, b);
        if (!edge) return;
        for (int j = 0; j < 2; ++j)
            edge->posSlope[j].x = edge->pos[j].x;
    }
    if (pending.edgeCount == 32)
        mp6_ws_finish_edges(id, o, &pending, MP6_WS_EXTEND_STRIP_RIM);
}

void mp6_widescreen_extend_alley(int16_t id, int section, int stop)
{
    static const char *const first[] = {
        "grid267", "grid274", "grid275", "grid276", "grid277", "grid278",
        "grid279", "grid280", "grid281", "grid282", "grid283"
    };
    static const char *const second[] = {
        "grid352", "grid354", "grid355", "grid356", "grid357", "grid358",
        "grid359", "grid360", "grid361", "grid369"
    };
    static const char *const shoulder[][5] = {
        {"grid458", "grid586", "grid590", "grid594", "grid636"},
        {"grid444", "grid451", "grid541", "grid591", "grid599"}
    };

    switch (section) {
    case 0:
        /* The entrance continues past local z = 0 in the same strip. */
        mp6_ws_strip_rim(id, "grid537", 500, 550, FALSE);
        mp6_ws_alley_surface(id, "grid609", MP6_ALLEY_BEND);
        mp6_ws_alley_surface(id, "grid610", MP6_ALLEY_BEND);
        mp6_ws_alley_surface(id, "grid611", MP6_ALLEY_BEND);
        mp6_ws_alley_surface(id, "grid612", MP6_ALLEY_BEND);
        break;
    case 1:
        for (int i = 0; i < (int)(sizeof(first) / sizeof(first[0])); ++i)
            mp6_ws_strip_rim(id, first[i], 500, 550, TRUE);
        break;
    case 2:
        mp6_ws_alley_surface(id, "grid325", MP6_ALLEY_CLIFF);
        mp6_ws_alley_surface(id, "grid326", MP6_ALLEY_WALLED_EXIT);
        mp6_ws_strip_rim(id, "grid312", 500, 720, TRUE);
        mp6_ws_strip_rim(id, "grid324", 500, 720, TRUE);
        break;
    case 3:
        for (int i = 0; i < (int)(sizeof(second) / sizeof(second[0])); ++i)
            mp6_ws_strip_rim(id, second[i], 500, 950, TRUE);
        mp6_ws_strip_rim(id, "grid370", 2500, 950, TRUE);
        break;
    case 4:
        mp6_ws_alley_surface(id, "grid326", MP6_ALLEY_EXIT);
        mp6_ws_strip_rim(id, "grid312", 500, 950, TRUE);
        break;
    case 5:
        mp6_widescreen_extend_terrain_outer_sides(id, "grid2", 0, 1.45f, FALSE);
        mp6_widescreen_extend_terrain_outer_sides(id, "grid403", 30000, 1.45f, FALSE);
        break;
    case 9:
        mp6_widescreen_extend_terrain_outer_sides(id, "grid402", 0, 1.45f, FALSE);
        mp6_widescreen_extend_terrain_outer_sides(id, "grid418", 60000, 1.45f, FALSE);
        break;
    case 10:
    case 15:
        for (int i = 0; i < 5; ++i)
            mp6_ws_alley_surface(id, shoulder[section == 15][i], MP6_ALLEY_LEDGE);
        mp6_ws_alley_walk(id, "grid441", 0);
        mp6_ws_alley_walk(id, "cube476", 0);
        mp6_ws_alley_walk(id, "cube476", 1);
        if (section == 10) {
            mp6_ws_alley_walk(id, "cube476", 2);
            mp6_ws_alley_walk(id, "cube480", 0);
            mp6_ws_alley_clouds(id, "grid600", 1);
        } else {
            mp6_ws_alley_walk(id, "cube370", 0);
            mp6_ws_alley_walk(id, "cube441", 0);
            mp6_ws_alley_walk(id, "cube448", 0);
            mp6_ws_alley_walk(id, "cube368", 0);
            mp6_ws_alley_walk(id, "cube378", 0);
            mp6_ws_alley_walk(id, "cube421", 0);
        }
        break;
    case 11:
        mp6_ws_alley_clouds(id, "grid597", 5);
        break;
    case 12:
        mp6_ws_alley_bridge(id);
        break;
    case 13:
        /* The course loads the horizon through stop 69 and the stars
         * from 80 onwards. Only the intervening bridge has no sky. */
        mp6_ws_alley_clouds(id, "grid598", stop >= 70 && stop < 80 ? 6 : 5);
        break;
    case 16:
        mp6_ws_alley_walk(id, "cube457", 0);
        break;
    case 19:
        mp6_ws_alley_fade(id, TRUE);
        break;
    case 20:
        mp6_ws_alley_fade(id, FALSE);
        mp6_ws_alley_surface(id, "cyl95", MP6_ALLEY_SKY);
        break;
    case 21:
        mp6_ws_alley_surface(id, "grid461", MP6_ALLEY_STARS);
        break;
    case 22:
        mp6_ws_alley_finale(id);
        break;
    }
}

/* The Mount Duel camera pulls back far enough to reveal the cut ends
 * of the cliffs. The two sides have different elevations. Continue the
 * actual outline, keeping the ledges and their original texture seams. */
static void mp6_ws_mount_surface(int16_t id, const char *name, int vertices, int faces,
                                 int left, int right, float limit, float reach, float span)
{
    HSF_OBJECT *o = mp6_ws_extend_locate(id, name);
    if (!o || mp6_ws_extend_find(o) || o->mesh.vertex->count != vertices ||
        o->mesh.face->count != faces) return;
    const HSF_FACE *src = o->mesh.face->data;
    const HuVecF *v = o->mesh.vertex->data;
    MP6WSExtendEntry pending = {0};
    pending.edgeSloped = TRUE;
    pending.edgeReach = 1;
    /* Stretch only the clean part of the texture on very wide displays.
     * The sky wraps, so its two repeats can extend indefinitely. */
    if (span <= 1) pending.edgeUVLimit = 1;
    for (int f = 0; f < faces; ++f) {
        HSF_FACE_INDEX ix[46];
        int n = mp6_ws_rim_indices(o, &src[f], ix, 46);
        if (n == 0) return;
        for (int i = 0; i < n; ++i) {
            HSF_FACE_INDEX a = ix[i], b = ix[mp6_ws_rim_next(i, n)];
            float x = v[a.vertex].x;
            if (fabsf(fabsf(x) - limit) > 0.01f || fabsf(v[b.vertex].x - x) > 0.01f)
                continue;
            MP6WSEdge *edge = mp6_ws_rim_add(&pending, o, f, a, b);
            if (!edge) return;
            float dx = copysignf(reach, x);
            if (x < 0) --left;
            else --right;
            for (int j = 0; j < 2; ++j) {
                edge->posSlope[j].x = dx;
                edge->uvSlope[j].x = -copysignf(span, x);
            }
        }
    }
    if (!left && !right)
        mp6_ws_finish_edges(id, o, &pending, MP6_WS_EXTEND_STRIP_RIM);
}

void mp6_widescreen_extend_mount(int16_t stageId, int16_t skyId)
{
    /* Match the sky's two horizontal repeats without folding the cloud layers. */
    mp6_ws_mount_surface(skyId, "grid83", 6, 2, 2, 2, 2350, 2500, 2500.0f / 2350);
    /* The front wall meets the cave floor along the same texture seam. */
    mp6_ws_mount_surface(stageId, "grid440", 158, 62, 5, 5, 1260, 1550, 0.22f);
    mp6_ws_mount_surface(stageId, "grid248", 51, 2, 1, 1, 1260, 1550, 0.22f);
    /* Only the outer sand is unoccupied. Mirroring the middle also copies
     * the painted shadows under the podiums. */
    mp6_ws_mount_surface(stageId, "grid214", 150, 27, 9, 9, 1850, 2400, 0.125f);
    mp6_ws_mount_surface(stageId, "grid267", 42, 3, 1, 1, 1160, 2100, 0.45f);
    /* Opposite rotations put both mountain panels' outer edges at local -X. */
    mp6_ws_mount_surface(stageId, "yamama1", 4, 1, 1, 0, 828.60f, 2000, 0.97f);
    mp6_ws_mount_surface(stageId, "yamama2", 4, 1, 1, 0, 788.04f, 2000, 0.97f);
}

/* A display list can batch an original face with new margin quads.
 * Submit only the original faces to the ray scene. Scenery outside
 * the playfield must not throw new shadows onto the board or water. */
int mp6_widescreen_native_batch(const HSF_OBJECT *object, const HSF_FACE *first, int count)
{
    const MP6WSExtendEntry *e = mp6_ws_extend_find(object);
    if (!e || (!e->castleRim && !mp6_ws_fixed_rim(e) && e->mode != MP6_WS_EXTEND_SIDES)) return count;
    const HSF_BUFFER *fb = object->mesh.face;
    const uintptr_t offset = (uintptr_t)first - (uintptr_t)fb->data;
    if (offset % sizeof(*first) || offset / sizeof(*first) >= fb->count) return count;
    /* The lawn and lava underlays precede the original artwork, in
     * separate material batches. The garden paths follow it. */
    if (e->mode == MP6_WS_EXTEND_SKIRT)
        return offset / sizeof(*first) < MP6_WS_LAWN_FACES ? 0 : count;
    /* The prefix can be split into multiple draw lists. */
    if (e->mode == MP6_WS_EXTEND_LAVA && offset / sizeof(*first) < MP6_LAVA_FACES) return 0;
    int tail = e->mode == MP6_WS_EXTEND_WATER_SHEET ? 1 : e->edgeCount;
    /* Both the upper rows and the near columns are scenery added for
     * wide views. Tracing the rows darkens the left balcony and carpet
     * as the view widens, even at the center of the original picture. */
    if (e->castleRim) tail += MP6_WS_CASTLE_FACES;
    int remaining = fb->count - tail - (int)(offset / sizeof(*first));
    if (remaining <= 0) return 0;
    return remaining < count ? remaining : count;
}

void mp6_widescreen_extend_rapids(int16_t cliff, int16_t firstBank, int16_t bend,
                                  int16_t river, int16_t finish)
{
    mp6_ws_rapids_bank(cliff, TRUE);
    mp6_ws_rapids_bank(firstBank, FALSE);
    mp6_ws_rapids_bank(bend, FALSE);
    mp6_ws_rapids_cave(river);
    /* Both objects are named grid8. The second carries the moving ripples. */
    mp6_widescreen_extend_color_rim(finish, "grid8", 1, 0, -300);
    mp6_widescreen_extend_floor_at(finish, "grid8", 1, 0, 0, -300, 1);
}

static void mp6_ws_extend_ring_mode(int16_t modelId, const char *objName, BOOL reflectUv)
{
    HSF_OBJECT *o = mp6_ws_extend_locate(modelId, objName);
    MP6WSExtendEntry *e;
    float k;

    if (o == NULL) {
        return;
    }
    e = mp6_ws_extend_find(o);
    if (e != NULL && ((reflectUv && e->mode != MP6_WS_EXTEND_RING_REFLECT) ||
                      (!reflectUv && e->mode != MP6_WS_EXTEND_RING))) {
        return;
    }
    if (e == NULL) {
        HuVecF *verts = (HuVecF *)o->mesh.vertex->data;
        HuVec2f *uvs = o->mesh.st ? (HuVec2f *)o->mesh.st->data : NULL;
        HSF_FACE *faces = (HSF_FACE *)o->mesh.face->data;
        float maxR2 = 0.0f;
        s32 i;
        s16 c;
        s16 rimCount = 0;
        s16 rimVtx[MP6_WS_EXTEND_RIM_MAX];
        s16 ringStCount = 0;
        s16 ringStSlot[MP6_WS_EXTEND_RIM_MAX * 2] = {0};
        s16 ringRimSt[MP6_WS_EXTEND_RING_ST_MAX] = {0};
        s16 ringCenterSt[MP6_WS_EXTEND_RING_ST_MAX] = {0};
        float ringU[MP6_WS_EXTEND_RING_ST_MAX] = {0};
        float ringV[MP6_WS_EXTEND_RING_ST_MAX] = {0};
        float ringCenterU[MP6_WS_EXTEND_RING_ST_MAX] = {0};
        float ringCenterV[MP6_WS_EXTEND_RING_ST_MAX] = {0};

        if (reflectUv && (uvs == NULL || o->mesh.st->count <= 0)) {
            mp6_ws_extend_refuse(objName, "reflected ring has no ST buffer");
            return;
        }

        if (o->mesh.face->count != MP6_WS_EXTEND_RIM_MAX) {
            mp6_ws_extend_refuse(objName, "fan is not exactly 16 chords");
            return;
        }
        for (i = 0; i < o->mesh.vertex->count; i++) {
            float r2 = verts[i].x * verts[i].x + verts[i].y * verts[i].y;
            if (r2 > maxR2) maxR2 = r2;
        }
        for (i = 0; i < o->mesh.face->count; i++) {
            s16 ci = -1;
            float bestR2 = -1.0f;
            if ((faces[i].typeSrc & HSF_FACE_MASK) != HSF_FACE_TRI) {
                mp6_ws_extend_refuse(objName, "non-TRI fan face");
                return;
            }
            for (c = 0; c < 3; c++) {
                const HuVecF *pv = &verts[faces[i].index[c].vertex];
                float r2 = pv->x * pv->x + pv->y * pv->y;
                if (bestR2 < 0.0f || r2 < bestR2) {
                    bestR2 = r2;
                    ci = c;
                }
            }
            /* The centre corner must genuinely be a fan centre (well
             * inside the rim), and the other two must be rim vertices --
             * the same "no centre vertex -> refuse" check the design's
             * own generator asserts. */
            if (bestR2 > maxR2 * 0.25f) {
                mp6_ws_extend_refuse(objName, "face without a fan-centre corner");
                return;
            }
            for (c = 0; c < 3; c++) {
                s16 vi;
                s16 m;
                BOOL seen = FALSE;
                if (c == ci) {
                    continue;
                }
                vi = faces[i].index[c].vertex;
                for (m = 0; m < rimCount; m++) {
                    if (rimVtx[m] == vi) {
                        seen = TRUE;
                        break;
                    }
                }
                if (!seen) {
                    if (rimCount >= MP6_WS_EXTEND_RIM_MAX) {
                        mp6_ws_extend_refuse(objName, "more than 16 rim vertices");
                        return;
                    }
                    rimVtx[rimCount++] = vi;
                }
            }
        }
        if (rimCount != MP6_WS_EXTEND_RIM_MAX) {
            mp6_ws_extend_refuse(objName, "rim vertex count != 16");
            return;
        }
        if (reflectUv) {
            /* Cache each authored fan-centre/rim loop pair. A shared rim
             * vertex can carry different ST indices in adjacent chords, so
             * deduplicate by the pair of source ST indices, not by vertex.
             * This keeps the common 16-record case compact while preserving
             * texture seams (up to two loops per each of the 16 chords). */
            for (s32 f = 0; f < o->mesh.face->count; f++) {
                s16 ci = -1;
                s16 pSlot, qSlot;
                for (c = 0; c < 3; c++) {
                    BOOL isRim = FALSE;
                    for (s16 m = 0; m < rimCount; m++) {
                        if (rimVtx[m] == faces[f].index[c].vertex) {
                            isRim = TRUE;
                            break;
                        }
                    }
                    if (!isRim) ci = c;
                }
                if (ci < 0) {
                    mp6_ws_extend_refuse(objName, "reflected ring has no fan centre");
                    return;
                }
                pSlot = (s16)((ci + 1) % 3);
                qSlot = (s16)((ci + 2) % 3);
                for (s16 pair = 0; pair < 2; pair++) {
                    HSF_FACE_INDEX rim = faces[f].index[pair == 0 ? pSlot : qSlot];
                    HSF_FACE_INDEX center = faces[f].index[ci];
                    s16 slot = -1;
                    if (rim.st < 0 || rim.st >= o->mesh.st->count ||
                        center.st < 0 || center.st >= o->mesh.st->count ||
                        !isfinite(uvs[rim.st].x) || !isfinite(uvs[rim.st].y) ||
                        !isfinite(uvs[center.st].x) || !isfinite(uvs[center.st].y)) {
                        mp6_ws_extend_refuse(objName, "reflected ring has invalid ST");
                        return;
                    }
                    for (s16 m = 0; m < ringStCount; m++) {
                        if (ringRimSt[m] == rim.st && ringCenterSt[m] == center.st) {
                            slot = m;
                            break;
                        }
                    }
                    if (slot < 0) {
                        if (ringStCount >= MP6_WS_EXTEND_RING_ST_MAX) {
                            mp6_ws_extend_refuse(objName, "reflected ring has too many ST loops");
                            return;
                        }
                        slot = ringStCount++;
                        ringRimSt[slot] = rim.st;
                        ringCenterSt[slot] = center.st;
                        ringU[slot] = uvs[rim.st].x;
                        ringV[slot] = uvs[rim.st].y;
                        ringCenterU[slot] = uvs[center.st].x;
                        ringCenterV[slot] = uvs[center.st].y;
                    }
                    ringStSlot[f * 2 + pair] = slot;
                }
            }
        }
        e = mp6_ws_extend_alloc();
        if (e == NULL) {
            return;
        }
        memset(e, 0, sizeof(*e));
        e->modelId = modelId;
        e->hsf = Hu3DData[modelId].hsf;
        e->obj = o;
        e->mode = reflectUv ? MP6_WS_EXTEND_RING_REFLECT : MP6_WS_EXTEND_RING;
        e->rimCount = rimCount;
        e->ringStCount = ringStCount;
        for (i = 0; i < MP6_WS_EXTEND_RIM_MAX * 2; i++) {
            e->ringStSlot[i] = ringStSlot[i];
        }
        for (i = 0; i < rimCount; i++) {
            e->rimVtx[i] = rimVtx[i];
            e->rimX[i] = verts[rimVtx[i]].x;
            e->rimY[i] = verts[rimVtx[i]].y;
            e->rimZ[i] = verts[rimVtx[i]].z;
        }
        for (i = 0; i < ringStCount; i++) {
            e->rimU[i] = ringU[i];
            e->rimV[i] = ringV[i];
            e->rimCenterU[i] = ringCenterU[i];
            e->rimCenterV[i] = ringCenterV[i];
        }
        e->nativeMin = o->mesh.mesh.min;
        e->nativeMax = o->mesh.mesh.max;
        e->baseVtx = o->mesh.vertex->count;
        e->baseSt = o->mesh.st->count;
        if (!mp6_ws_extend_grow(modelId, o, MP6_WS_EXTEND_RIM_MAX,
                                reflectUv ? ringStCount : 0,
                                MP6_WS_EXTEND_RIM_MAX,
                                mp6_ws_extend_write_faces_ring, e)) {
            e->obj = NULL;
            e->hsf = NULL;
            return;
        }
        e->vtx = (HuVecF *)o->mesh.vertex->data;
        e->st = (HuVec2f *)o->mesh.st->data;
    }
    k = mp6_widescreen_scale_factor();
    mp6_ws_extend_apply(e, k);
    GXInvalidateVtxCache();
}

void mp6_widescreen_extend_ring(int16_t modelId, const char *objName)
{
    mp6_ws_extend_ring_mode(modelId, objName, FALSE);
}

void mp6_widescreen_extend_ring_reflect_uv(int16_t modelId, const char *objName)
{
    mp6_ws_extend_ring_mode(modelId, objName, TRUE);
}

/* ---- Party pillar edge extrusion ----
 * The pillar stays fully native. The 7 outermost vertices per side (|x| = 800
 * in three chains) are duplicated into the object's grown buffers and only the
 * duplicates move (x = +-800k), bridged by 10 quads that carry the source
 * edges' own STs, so the border art continues at native density. Unlike the
 * split, nothing moves in front of the floor, so no parallax gap opens.
 * Registration checks the measured layout and refuses anything else. */
#define MP6_WS_PILLAR_HALF_W   800.0f  /* |x| of the outer edge columns (measured, exact) */
#define MP6_WS_PILLAR_COL_Z    (-750.0f) /* column front fill sheet */
#define MP6_WS_PILLAR_ARCH_Z   (-700.0f) /* arch front fill sheet */
#define MP6_WS_PILLAR_BACK_Z   (-800.0f) /* rim back plane (one authored z has a -800.00006 wobble) */
#define MP6_WS_PILLAR_EDGE_EPS 0.5f    /* nearest interior vert is at |x|=693.595 */
#define MP6_WS_PILLAR_Z_EPS    0.01f
#define MP6_WS_PILLAR_EDGE_PER_SIDE 7
#define MP6_WS_PILLAR_DUPS     16      /* 8 per side: 3 column + 3 arch + 2 rim */
#define MP6_WS_PILLAR_QUADS    10      /* 5 per side: 2 column + 2 arch + 1 rim */

/* The pillar's 10 quads are fully decided at registration and handed to the
 * face writer here, in GX storage order (emission cycle p -> slot
 * {0,2,3,1}[p]). */
typedef struct {
    s16 vertex[MP6_WS_PILLAR_QUADS][4];
    s16 st[MP6_WS_PILLAR_QUADS][4];
    s16 normal[MP6_WS_PILLAR_QUADS][4];
    s16 srcFace[MP6_WS_PILLAR_QUADS];
} MP6WSPillarScratch;
static MP6WSPillarScratch g_mp6WsPillarScratch;

static BOOL mp6_ws_pillar_near(float a, float b, float eps)
{
    float d = a - b;
    return d < eps && d > -eps;
}

/* TRI/QUAD corner access; returns corner count, 0 for TRISTRIP/other (the
 * caller decides whether a strip is a refusal or a skip). */
static s16 mp6_ws_pillar_face_corners(const HSF_FACE *f)
{
    u16 kind = (u16)(f->typeSrc & HSF_FACE_MASK);
    if (kind == HSF_FACE_TRI) return 3;
    if (kind == HSF_FACE_QUAD) return 4;
    return 0;
}

/* The face's GX emission cycle, as corner-slot indices (game/hsfdraw.c's
 * FaceDraw: TRI emits index[0],[2],[1]; QUAD emits index[0],[2],[3],[1]). */
static s16 mp6_ws_pillar_emission_slot(s16 corners, s16 cyclePos)
{
    static const s16 triOrder[3] = { 0, 2, 1 };
    static const s16 quadOrder[4] = { 0, 2, 3, 1 };
    return (corners == 3) ? triOrder[cyclePos] : quadOrder[cyclePos];
}

/* Is every corner vertex of this face on the given z sheet? (The fill
 * faces of one sheet -- rim walls always bridge two sheets and are
 * excluded by construction, the same per-sheet rule the design module's
 * _vert_uv_on_sheet anchors on.) */
static BOOL mp6_ws_pillar_face_on_sheet(const HSF_FACE *f, s16 corners, const HuVecF *verts, float sheetZ)
{
    s16 c;
    for (c = 0; c < corners; c++) {
        if (!mp6_ws_pillar_near(verts[f->index[c].vertex].z, sheetZ, MP6_WS_PILLAR_Z_EPS)) {
            return FALSE;
        }
    }
    return TRUE;
}

/* The loop (st index / normal index) vertex `vi` carries on the front FILL
 * of one z sheet -- demands every such loop agrees on the ST VALUE within
 * 1e-4 (per-loop UVs are face-dependent; "the edge vert's UV" only means
 * something per sheet). Returns FALSE if no fill loop exists or they
 * disagree. */
static BOOL mp6_ws_pillar_sheet_loop(const HSF_FACE *faces, s32 faceCount,
                                     const HuVecF *verts, const HuVec2f *sts,
                                     s16 vi, float sheetZ,
                                     s16 *outSt, s16 *outNormal, s32 *outFace)
{
    BOOL found = FALSE;
    HuVec2f val;
    s32 fi;
    s16 c;
    for (fi = 0; fi < faceCount; fi++) {
        const HSF_FACE *f = &faces[fi];
        s16 corners = mp6_ws_pillar_face_corners(f);
        if (corners == 0 || !mp6_ws_pillar_face_on_sheet(f, corners, verts, sheetZ)) {
            continue;
        }
        for (c = 0; c < corners; c++) {
            if (f->index[c].vertex != vi) {
                continue;
            }
            if (!found) {
                found = TRUE;
                val = sts[f->index[c].st];
                *outSt = f->index[c].st;
                *outNormal = f->index[c].normal;
                *outFace = fi;
            } else {
                const HuVec2f *v2 = &sts[f->index[c].st];
                if (!mp6_ws_pillar_near(v2->x, val.x, 1e-4f) || !mp6_ws_pillar_near(v2->y, val.y, 1e-4f)) {
                    return FALSE; /* conflicting sheet UVs -- not the measured layout */
                }
            }
        }
    }
    return found;
}

/* Does the native face's emission cycle traverse a->b (TRUE) or b->a
 * (FALSE)? `*found` reports whether the edge appears at all. */
static BOOL mp6_ws_pillar_cycle_dir(const HSF_FACE *f, s16 corners, s16 a, s16 b, BOOL *found)
{
    s16 p;
    for (p = 0; p < corners; p++) {
        s16 v0 = f->index[mp6_ws_pillar_emission_slot(corners, p)].vertex;
        s16 v1 = f->index[mp6_ws_pillar_emission_slot(corners, (s16)((p + 1) % corners))].vertex;
        if (v0 == a && v1 == b) { *found = TRUE; return TRUE; }
        if (v0 == b && v1 == a) { *found = TRUE; return FALSE; }
    }
    *found = FALSE;
    return FALSE;
}

/* Stage one strip quad into the scratch. `cycle*` are the four corners in
 * the desired EMISSION order (each: vertex index + st index + normal
 * index); the mapping to storage slots is the QUAD emission order inverted
 * (cycle position p lands in slot {0,2,3,1}[p]). */
static void mp6_ws_pillar_stage_quad(s32 q, s32 srcFace,
                                     const s16 cycleVtx[4], const s16 cycleSt[4], const s16 cycleNrm[4])
{
    s16 p;
    for (p = 0; p < 4; p++) {
        s16 slot = mp6_ws_pillar_emission_slot(4, p);
        g_mp6WsPillarScratch.vertex[q][slot] = cycleVtx[p];
        g_mp6WsPillarScratch.st[q][slot] = cycleSt[p];
        g_mp6WsPillarScratch.normal[q][slot] = cycleNrm[p];
    }
    g_mp6WsPillarScratch.srcFace[q] = (s16)srcFace;
}

static void mp6_ws_extend_write_faces_pillar(MP6WSExtendEntry *e, HSF_FACE *tail, const HSF_FACE *nativeFaces)
{
    s32 q;
    s16 c;
    (void)e;
    for (q = 0; q < MP6_WS_PILLAR_QUADS; q++) {
        HSF_FACE *f = &tail[q];
        const HSF_FACE *src = &nativeFaces[g_mp6WsPillarScratch.srcFace[q]];
        f->typeSrc = (u16)HSF_FACE_QUAD;
        f->mat = src->mat;
        f->nbt[0] = src->nbt[0];
        f->nbt[1] = src->nbt[1];
        f->nbt[2] = src->nbt[2];
        for (c = 0; c < 4; c++) {
            f->index[c].vertex = g_mp6WsPillarScratch.vertex[q][c];
            f->index[c].st = g_mp6WsPillarScratch.st[q][c];
            f->index[c].normal = g_mp6WsPillarScratch.normal[q][c];
            f->index[c].color = -1; /* no colour buffer on this object -- validated at registration */
        }
    }
}

void mp6_widescreen_extend_pillar_edge(int16_t modelId, const char *objName)
{
    HSF_OBJECT *o = mp6_ws_extend_locate(modelId, objName);
    MP6WSExtendEntry *e;
    float k;

    if (o == NULL) {
        return;
    }
    e = mp6_ws_extend_find(o);
    if (e == NULL) {
        HuVecF *verts = (HuVecF *)o->mesh.vertex->data;
        HuVec2f *sts = (HuVec2f *)o->mesh.st->data;
        HSF_FACE *faces = (HSF_FACE *)o->mesh.face->data;
        s32 faceCount = o->mesh.face->count;
        float halfW = 0.0f;
        s16 edge[2][MP6_WS_PILLAR_EDGE_PER_SIDE]; /* [0]=left, [1]=right */
        s16 edgeNum[2] = { 0, 0 };
        /* Per side: chain vertex indices + their sheet/rim loop data. */
        s16 chainVtx[2][8];      /* col0..2, arch0..2, rimF, rimB */
        s16 chainSt[2][8];
        s16 chainNrm[2][8];
        s32 chainFace[2][8];     /* source face for each loop (fills: sheet fill; rim: rim wall) */
        s32 i, fi;
        s16 side, c, j;

        if (o->mesh.color != NULL && o->mesh.color->data != NULL && o->mesh.color->count > 0) {
            mp6_ws_extend_refuse(objName, "unexpected colour buffer");
            return;
        }
        for (i = 0; i < o->mesh.vertex->count; i++) {
            float ax = verts[i].x < 0.0f ? -verts[i].x : verts[i].x;
            if (ax > halfW) halfW = ax;
        }
        if (!mp6_ws_pillar_near(halfW, MP6_WS_PILLAR_HALF_W, 0.01f)) {
            mp6_ws_extend_refuse(objName, "half width != 800 -- not the measured pillar layout");
            return;
        }
        for (i = 0; i < o->mesh.vertex->count; i++) {
            side = -1;
            if (mp6_ws_pillar_near(-verts[i].x, halfW, MP6_WS_PILLAR_EDGE_EPS)) side = 0;
            else if (mp6_ws_pillar_near(verts[i].x, halfW, MP6_WS_PILLAR_EDGE_EPS)) side = 1;
            if (side < 0) {
                continue;
            }
            if (edgeNum[side] >= MP6_WS_PILLAR_EDGE_PER_SIDE) {
                mp6_ws_extend_refuse(objName, "more than 7 edge verts on one side");
                return;
            }
            edge[side][edgeNum[side]++] = (s16)i;
        }
        if (edgeNum[0] != MP6_WS_PILLAR_EDGE_PER_SIDE || edgeNum[1] != MP6_WS_PILLAR_EDGE_PER_SIDE) {
            mp6_ws_extend_refuse(objName, "edge vert count != 7 per side");
            return;
        }
        /* No TRISTRIP face may touch an edge vert (none does in the real
         * data -- the 6 strips are interior rim walls); the loop scans
         * below only read TRI/QUAD faces, so an edge-touching strip would
         * be an unmodelled loop source. */
        for (fi = 0; fi < faceCount; fi++) {
            if (mp6_ws_pillar_face_corners(&faces[fi]) == 0) {
                s16 sc;
                const HSF_FACE *f = &faces[fi];
                s32 stripN;
                if ((u16)(f->typeSrc & HSF_FACE_MASK) != (u16)HSF_FACE_TRISTRIP) {
                    mp6_ws_extend_refuse(objName, "face of unmodelled kind");
                    return;
                }
                stripN = (s32)f->strip.count;
                for (sc = 0; sc < 3; sc++) {
                    for (side = 0; side < 2; side++) {
                        for (j = 0; j < MP6_WS_PILLAR_EDGE_PER_SIDE; j++) {
                            if (f->strip.index[sc].vertex == edge[side][j]) {
                                mp6_ws_extend_refuse(objName, "TRISTRIP touches an edge vert");
                                return;
                            }
                        }
                    }
                }
                for (i = 0; i < stripN; i++) {
                    for (side = 0; side < 2; side++) {
                        for (j = 0; j < MP6_WS_PILLAR_EDGE_PER_SIDE; j++) {
                            if (f->strip.data[i].vertex == edge[side][j]) {
                                mp6_ws_extend_refuse(objName, "TRISTRIP touches an edge vert");
                                return;
                            }
                        }
                    }
                }
            }
        }
        /* Structure each side's 7 edge verts into the three chains
         * (3/3/1 z census, y-ascending within a chain) and read each
         * chain vert's loop STs off the faces the strips continue. */
        for (side = 0; side < 2; side++) {
            s16 col[3], arch[3], back = -1;
            s16 nCol = 0, nArch = 0, nBack = 0;
            for (j = 0; j < MP6_WS_PILLAR_EDGE_PER_SIDE; j++) {
                s16 vi = edge[side][j];
                float z = verts[vi].z;
                if (mp6_ws_pillar_near(z, MP6_WS_PILLAR_COL_Z, MP6_WS_PILLAR_Z_EPS)) {
                    if (nCol >= 3) { mp6_ws_extend_refuse(objName, "column chain > 3"); return; }
                    col[nCol++] = vi;
                } else if (mp6_ws_pillar_near(z, MP6_WS_PILLAR_ARCH_Z, MP6_WS_PILLAR_Z_EPS)) {
                    if (nArch >= 3) { mp6_ws_extend_refuse(objName, "arch chain > 3"); return; }
                    arch[nArch++] = vi;
                } else if (mp6_ws_pillar_near(z, MP6_WS_PILLAR_BACK_Z, MP6_WS_PILLAR_Z_EPS)) {
                    back = vi;
                    nBack++;
                } else {
                    mp6_ws_extend_refuse(objName, "edge vert on unexpected z sheet");
                    return;
                }
            }
            if (nCol != 3 || nArch != 3 || nBack != 1) {
                mp6_ws_extend_refuse(objName, "edge z census != 3/3/1");
                return;
            }
            /* y-ascending insertion sort (3 elements). */
            for (i = 0; i < 2; i++) {
                for (j = 0; j < 2 - (s16)i; j++) {
                    s16 t;
                    if (verts[col[j]].y > verts[col[j + 1]].y) { t = col[j]; col[j] = col[j + 1]; col[j + 1] = t; }
                    if (verts[arch[j]].y > verts[arch[j + 1]].y) { t = arch[j]; arch[j] = arch[j + 1]; arch[j + 1] = t; }
                }
            }
            /* The arch front corner IS the rim front vert; the rim pair
             * shares its y. */
            if (!mp6_ws_pillar_near(verts[arch[0]].y, verts[back].y, 0.01f)) {
                mp6_ws_extend_refuse(objName, "rim pair y mismatch");
                return;
            }
            for (j = 0; j < 3; j++) {
                chainVtx[side][j] = col[j];
                chainVtx[side][3 + j] = arch[j];
            }
            chainVtx[side][6] = arch[0]; /* rim front (duplicates a second time) */
            chainVtx[side][7] = back;    /* rim back */
            for (j = 0; j < 3; j++) {
                if (!mp6_ws_pillar_sheet_loop(faces, faceCount, verts, sts, col[j],
                                              MP6_WS_PILLAR_COL_Z,
                                              &chainSt[side][j], &chainNrm[side][j], &chainFace[side][j])) {
                    mp6_ws_extend_refuse(objName, "column vert has no agreeing sheet loop");
                    return;
                }
                if (!mp6_ws_pillar_sheet_loop(faces, faceCount, verts, sts, arch[j],
                                              MP6_WS_PILLAR_ARCH_Z,
                                              &chainSt[side][3 + j], &chainNrm[side][3 + j], &chainFace[side][3 + j])) {
                    mp6_ws_extend_refuse(objName, "arch vert has no agreeing sheet loop");
                    return;
                }
            }
            /* The ONE rim-wall face joining the pair (measured: quad
             * [86,72,71,85] on the left, its mirror on the right); its own
             * loops author the rim-lip band UV for both verts. */
            {
                s32 rimFace = -1;
                for (fi = 0; fi < faceCount; fi++) {
                    const HSF_FACE *f = &faces[fi];
                    s16 corners = mp6_ws_pillar_face_corners(f);
                    BOOL hasF = FALSE, hasB = FALSE;
                    if (corners == 0) continue;
                    for (c = 0; c < corners; c++) {
                        if (f->index[c].vertex == chainVtx[side][6]) hasF = TRUE;
                        if (f->index[c].vertex == chainVtx[side][7]) hasB = TRUE;
                    }
                    if (hasF && hasB) {
                        if (rimFace >= 0) { mp6_ws_extend_refuse(objName, "ambiguous rim face"); return; }
                        rimFace = fi;
                    }
                }
                if (rimFace < 0) {
                    mp6_ws_extend_refuse(objName, "no rim face joins the rim pair");
                    return;
                }
                {
                    const HSF_FACE *f = &faces[rimFace];
                    s16 corners = mp6_ws_pillar_face_corners(f);
                    for (c = 0; c < corners; c++) {
                        if (f->index[c].vertex == chainVtx[side][6]) {
                            chainSt[side][6] = f->index[c].st;
                            chainNrm[side][6] = f->index[c].normal;
                            chainFace[side][6] = rimFace;
                        }
                        if (f->index[c].vertex == chainVtx[side][7]) {
                            chainSt[side][7] = f->index[c].st;
                            chainNrm[side][7] = f->index[c].normal;
                            chainFace[side][7] = rimFace;
                        }
                    }
                }
            }
        }
        /* Mirror symmetry: every left edge vert has a right partner at the
         * same (y, z) -- the layout the whole treatment was measured on. */
        for (j = 0; j < MP6_WS_PILLAR_EDGE_PER_SIDE; j++) {
            BOOL matched = FALSE;
            for (i = 0; i < MP6_WS_PILLAR_EDGE_PER_SIDE; i++) {
                if (mp6_ws_pillar_near(verts[edge[0][j]].y, verts[edge[1][i]].y, 0.01f)
                    && mp6_ws_pillar_near(verts[edge[0][j]].z, verts[edge[1][i]].z, MP6_WS_PILLAR_Z_EPS)) {
                    matched = TRUE;
                    break;
                }
            }
            if (!matched) {
                mp6_ws_extend_refuse(objName, "edge verts not mirror-symmetric");
                return;
            }
        }

        e = mp6_ws_extend_alloc();
        if (e == NULL) {
            return; /* registry exhausted -- degrade to "no extension" */
        }
        memset(e, 0, sizeof(*e));
        e->modelId = modelId;
        e->hsf = Hu3DData[modelId].hsf;
        e->obj = o;
        e->mode = MP6_WS_EXTEND_PILLAR;
        e->halfW = halfW;
        e->rimCount = MP6_WS_PILLAR_DUPS;
        e->nativeMin = o->mesh.mesh.min;
        e->nativeMax = o->mesh.mesh.max;
        e->baseVtx = o->mesh.vertex->count;
        e->baseSt = o->mesh.st->count;
        /* Duplicate table: slot side*8+j duplicates chainVtx[side][j]
         * (y/z copied verbatim; x re-derived per tick as sign*halfW*k). */
        for (side = 0; side < 2; side++) {
            for (j = 0; j < 8; j++) {
                s16 slot = (s16)(side * 8 + j);
                s16 vi = chainVtx[side][j];
                e->rimVtx[slot] = vi;
                e->rimX[slot] = (side == 0) ? -1.0f : 1.0f;
                e->rimY[slot] = verts[vi].y;
                e->rimZ[slot] = verts[vi].z;
            }
        }
        /* Stage the 10 strip quads. Emission cycles are derived from the
         * native faces' own traversal of each shared edge (opposite
         * direction = same facing), so both sides reproduce the authored
         * winding without any hand-coded left/right cases. */
        {
            s32 q = 0;
            for (side = 0; side < 2; side++) {
                /* fill strips: column chain (slots 0..2), arch chain (3..5) */
                static const s16 segBase[4] = { 0, 1, 3, 4 };
                for (i = 0; i < 4; i++) {
                    s16 aSlot = segBase[i];
                    s16 bSlot = (s16)(aSlot + 1);
                    s16 a = chainVtx[side][aSlot], b = chainVtx[side][bSlot];
                    s16 da = (s16)(e->baseVtx + side * 8 + aSlot);
                    s16 db = (s16)(e->baseVtx + side * 8 + bSlot);
                    s16 sa = chainSt[side][aSlot], sb = chainSt[side][bSlot];
                    s16 dsa = (s16)(e->baseSt + side * 8 + aSlot);
                    s16 dsb = (s16)(e->baseSt + side * 8 + bSlot);
                    s16 na = chainNrm[side][aSlot], nb = chainNrm[side][bSlot];
                    s32 srcFi = chainFace[side][aSlot];
                    const HSF_FACE *sf = &faces[srcFi];
                    BOOL found = FALSE;
                    BOOL ab = mp6_ws_pillar_cycle_dir(sf, mp6_ws_pillar_face_corners(sf), a, b, &found);
                    s16 cv[4], cs[4], cn[4];
                    if (!found) {
                        /* the loop-source face does not contain the edge --
                         * find the sheet face that does */
                        float sheetZ = (aSlot < 3) ? MP6_WS_PILLAR_COL_Z : MP6_WS_PILLAR_ARCH_Z;
                        s32 fj;
                        for (fj = 0; fj < faceCount && !found; fj++) {
                            const HSF_FACE *f2 = &faces[fj];
                            s16 corners = mp6_ws_pillar_face_corners(f2);
                            if (corners == 0 || !mp6_ws_pillar_face_on_sheet(f2, corners, verts, sheetZ)) {
                                continue;
                            }
                            ab = mp6_ws_pillar_cycle_dir(f2, corners, a, b, &found);
                            if (found) {
                                srcFi = fj;
                            }
                        }
                        if (!found) {
                            mp6_ws_extend_refuse(objName, "no sheet face traverses a chain segment");
                            e->obj = NULL;
                            e->hsf = NULL;
                            return;
                        }
                    }
                    if (ab) { /* native a->b => strip cycle b, a, da, db */
                        cv[0] = b; cv[1] = a; cv[2] = da; cv[3] = db;
                        cs[0] = sb; cs[1] = sa; cs[2] = dsa; cs[3] = dsb;
                        cn[0] = nb; cn[1] = na; cn[2] = na; cn[3] = nb;
                    } else {  /* native b->a => strip cycle a, b, db, da */
                        cv[0] = a; cv[1] = b; cv[2] = db; cv[3] = da;
                        cs[0] = sa; cs[1] = sb; cs[2] = dsb; cs[3] = dsa;
                        cn[0] = na; cn[1] = nb; cn[2] = nb; cn[3] = na;
                    }
                    mp6_ws_pillar_stage_quad(q, srcFi, cv, cs, cn);
                    q++;
                }
                /* rim strip (slots 6/7 = front/back pair) */
                {
                    s16 vf = chainVtx[side][6], vb = chainVtx[side][7];
                    s16 df = (s16)(e->baseVtx + side * 8 + 6);
                    s16 db2 = (s16)(e->baseVtx + side * 8 + 7);
                    s16 sf2 = chainSt[side][6], sb2 = chainSt[side][7];
                    s16 dsf = (s16)(e->baseSt + side * 8 + 6);
                    s16 dsb2 = (s16)(e->baseSt + side * 8 + 7);
                    s16 nf = chainNrm[side][6], nb2 = chainNrm[side][7];
                    s32 srcFi = chainFace[side][6];
                    const HSF_FACE *sfc = &faces[srcFi];
                    BOOL found = FALSE;
                    BOOL fb = mp6_ws_pillar_cycle_dir(sfc, mp6_ws_pillar_face_corners(sfc), vf, vb, &found);
                    s16 cv[4], cs[4], cn[4];
                    if (!found) {
                        mp6_ws_extend_refuse(objName, "rim face does not traverse the rim pair");
                        e->obj = NULL;
                        e->hsf = NULL;
                        return;
                    }
                    if (fb) { /* native vf->vb => strip cycle vb, vf, df, db */
                        cv[0] = vb; cv[1] = vf; cv[2] = df; cv[3] = db2;
                        cs[0] = sb2; cs[1] = sf2; cs[2] = dsf; cs[3] = dsb2;
                        cn[0] = nb2; cn[1] = nf; cn[2] = nf; cn[3] = nb2;
                    } else {  /* native vb->vf => strip cycle vf, vb, db, df */
                        cv[0] = vf; cv[1] = vb; cv[2] = db2; cv[3] = df;
                        cs[0] = sf2; cs[1] = sb2; cs[2] = dsb2; cs[3] = dsf;
                        cn[0] = nf; cn[1] = nb2; cn[2] = nb2; cn[3] = nf;
                    }
                    mp6_ws_pillar_stage_quad(q, srcFi, cv, cs, cn);
                    q++;
                }
            }
        }
        if (!mp6_ws_extend_grow(modelId, o, MP6_WS_PILLAR_DUPS, MP6_WS_PILLAR_DUPS,
                                MP6_WS_PILLAR_QUADS, mp6_ws_extend_write_faces_pillar, e)) {
            e->obj = NULL; /* mark dead: allocation failed, nothing grew */
            e->hsf = NULL;
            return;
        }
        e->vtx = (HuVecF *)o->mesh.vertex->data;
        e->st = (HuVec2f *)o->mesh.st->data;
        /* Pin the 16 appended STs ONCE: each duplicate's ST is a verbatim
         * copy of its source loop's own ST value (the strip's inner column
         * IS the native edge -- positions and UVs bit-identical, C0
         * watertight; the outer column repeats the same value, which is
         * what makes the strip horizontally constant). Written after the
         * grow swapped the ST buffer live, exactly like the tile
         * registrar's own post-grow ST write; never touched again. */
        for (side = 0; side < 2; side++) {
            for (j = 0; j < 8; j++) {
                e->st[e->baseSt + side * 8 + j] = e->st[chainSt[side][j]];
            }
        }
    }
    k = mp6_widescreen_scale_factor();
    mp6_ws_extend_apply(e, k);
    GXInvalidateVtxCache();
}

/* Results DATA_mdpresult[0] packs the floor, props and proscenium into one
 * asset. Only these four border meshes continue sideways. Like Party's
 * pillar, native vertices/UVs stay untouched; appended quads pin each
 * source edge's own UVs/normals and inherit its material and winding.
 * Unlike Party's one symmetric mesh, each results half has a local +X
 * outer edge and the left half is rotated 180 degrees by the asset.
 * The measured cut is world X = +/-800. No floor/prop duplication. */
typedef struct {
    const char *name;
    s32 vertexCount, edgeCount, quadCount;
    float edgeX, posX, rotY;
} MP6WSResultsBorder;

static void mp6_ws_extend_write_faces_results(MP6WSExtendEntry *e, HSF_FACE *tail,
                                             const HSF_FACE *nativeFaces)
{
    for (s32 q = 0; q < e->rimCount / 2; q++) {
        HSF_FACE *f = &tail[q];
        const HSF_FACE *src = &nativeFaces[g_mp6WsPillarScratch.srcFace[q]];
        *f = *src;
        f->typeSrc = HSF_FACE_QUAD;
        for (s16 c = 0; c < 4; c++) {
            f->index[c].vertex = g_mp6WsPillarScratch.vertex[q][c];
            f->index[c].st = g_mp6WsPillarScratch.st[q][c];
            f->index[c].normal = g_mp6WsPillarScratch.normal[q][c];
            f->index[c].color = -1;
        }
    }
}

static BOOL mp6_ws_results_border_edges(HSF_OBJECT *o, const MP6WSResultsBorder *profile,
                                        MP6WSExtendEntry *e)
{
    HuVecF *v = (HuVecF *)o->mesh.vertex->data;
    HSF_FACE *faces = (HSF_FACE *)o->mesh.face->data;
    HSF_TRANSFORM *t = &o->mesh.base;
    s32 edgeCount = 0, q = 0;
    if (o->mesh.vertex->count != profile->vertexCount
        || o->mesh.face->count > 32767
        || (o->mesh.color && o->mesh.color->count > 0)
        || !mp6_ws_pillar_near(t->pos.x, profile->posX, 0.02f)
        || !mp6_ws_pillar_near(t->rot.y, profile->rotY, 0.001f)
        || t->rot.x != 0.0f || t->rot.z != 0.0f
        || t->scale.x != 1.0f || t->scale.y != 1.0f || t->scale.z != 1.0f) return FALSE;
    for (s32 i = 0; i < o->mesh.vertex->count; i++) {
        if (v[i].x > profile->edgeX + 0.02f) return FALSE;
        if (mp6_ws_pillar_near(v[i].x, profile->edgeX, 0.02f)) edgeCount++;
    }
    if (edgeCount != profile->edgeCount) return FALSE;
    for (s32 fi = 0; fi < o->mesh.face->count; fi++) {
        HSF_FACE *f = &faces[fi];
        s16 n = mp6_ws_pillar_face_corners(f);
        if (!n) {
            if ((f->typeSrc & HSF_FACE_MASK) != HSF_FACE_TRISTRIP) return FALSE;
            /* The measured outer edges are TRI/QUAD boundaries. Never
             * silently omit an edge if a future asset uses a strip there. */
            for (s32 c = 0; c < 3 + (s32)f->strip.count; c++) {
                HSF_FACE_INDEX *p = c < 3 ? &f->strip.index[c] : &f->strip.data[c - 3];
                if (p->vertex < 0 || p->vertex >= o->mesh.vertex->count
                    || mp6_ws_pillar_near(v[p->vertex].x, profile->edgeX, 0.02f)) return FALSE;
            }
            continue;
        }
        for (s16 c = 0; c < n; c++) {
            HSF_FACE_INDEX *p = &f->index[c];
            if (p->vertex < 0 || p->vertex >= o->mesh.vertex->count
                || p->st < 0 || p->st >= o->mesh.st->count
                || p->normal < 0 || p->normal >= o->mesh.normal->count) return FALSE;
        }
        for (s16 c = 0; c < n; c++) {
            HSF_FACE_INDEX a = f->index[mp6_ws_pillar_emission_slot(n, c)];
            HSF_FACE_INDEX b = f->index[mp6_ws_pillar_emission_slot(n, (c + 1) % n)];
            if (!mp6_ws_pillar_near(v[a.vertex].x, profile->edgeX, 0.02f)
                || !mp6_ws_pillar_near(v[b.vertex].x, profile->edgeX, 0.02f)) continue;
            if (q >= profile->quadCount || q >= MP6_WS_EXTEND_RIM_MAX / 2) return FALSE;
            /* A shared/internal edge must not be extruded twice. */
            for (s32 j = 0; j < q; j++) {
                s16 va = e->rimVtx[2*j], vb = e->rimVtx[2*j+1];
                if ((va == a.vertex && vb == b.vertex) || (va == b.vertex && vb == a.vertex)) return FALSE;
            }
            s16 da = (s16)(e->baseVtx + 2*q), db = da + 1;
            /* Native cycle a->b: continuation runs b->a->da->db. */
            s16 cv[4] = {b.vertex, a.vertex, da, db};
            s16 cs[4] = {b.st, a.st, a.st, b.st};
            s16 cn[4] = {b.normal, a.normal, a.normal, b.normal};
            mp6_ws_pillar_stage_quad(q, fi, cv, cs, cn);
            for (s16 j = 0; j < 2; j++) {
                s16 vi = j ? b.vertex : a.vertex, d = (s16)(2*q+j);
                e->rimVtx[d] = vi;
                e->rimX[d] = v[vi].x;
                e->rimY[d] = v[vi].y;
                e->rimZ[d] = v[vi].z;
            }
            q++;
        }
    }
    e->rimCount = (s16)(2*q);
    return q == profile->quadCount;
}

void mp6_widescreen_extend_results_set(int16_t modelId)
{
    static const MP6WSResultsBorder borders[] = {
        {"obj28",       67, 5, 4, 237.645f, -562.355f, 180.0f},
        {"obj29",       67, 5, 4, 237.645f,  562.355f,   0.0f},
        {"stage_base",  68, 3, 2, 262.671f,  537.329f,   0.0f},
        {"stage_base2", 68, 3, 2, 262.671f, -537.329f, 180.0f},
    };
    for (s32 i = 0; i < 4; i++) {
        const MP6WSResultsBorder *p = &borders[i];
        HSF_OBJECT *o = mp6_ws_extend_locate(modelId, p->name);
        if (o == NULL) continue;
        MP6WSExtendEntry *e = mp6_ws_extend_find(o);
        if (e == NULL) {
            MP6WSExtendEntry pending = {0};
            pending.modelId = modelId;
            pending.hsf = Hu3DData[modelId].hsf;
            pending.obj = o;
            pending.mode = MP6_WS_EXTEND_RESULTS;
            pending.nativeMin = o->mesh.mesh.min;
            pending.nativeMax = o->mesh.mesh.max;
            pending.baseVtx = o->mesh.vertex->count;
            pending.baseSt = o->mesh.st->count;
            if (!mp6_ws_results_border_edges(o, p, &pending)) {
                mp6_ws_extend_refuse(p->name, "not the measured results border layout");
                continue;
            }
            e = mp6_ws_extend_alloc();
            if (e == NULL) continue;
            *e = pending;
            if (!mp6_ws_extend_grow(modelId, o, e->rimCount, 0, p->quadCount,
                                    mp6_ws_extend_write_faces_results, e)) {
                e->obj = NULL;
                e->hsf = NULL;
                continue;
            }
            e->vtx = (HuVecF *)o->mesh.vertex->data;
            e->st = (HuVec2f *)o->mesh.st->data;
        }
        mp6_ws_extend_apply(e, mp6_widescreen_scale_factor());
    }
    GXInvalidateVtxCache();
}

/* Decoration placement retains the earlier convention of measuring the
 * centre after hypothetically widening the named backdrop. Tile extension
 * leaves its native vertices unchanged, so derive that centre without
 * mutating the mesh. Both branches use actual transformed vertices, not
 * the assets' sometimes-cumulative culling boxes. At k=1 this is the
 * ordinary native model centre. */
typedef struct {
    const char *name;
    HuVecF otherMin, otherMax;
    BOOL anyOther;
    float objMinX, objMaxX;
    BOOL anyObj;
} MP6WSCenterWidenCtx;

static void mp6_ws_center_widened_r(HSF_OBJECT *object, Mtx parentMtx, MP6WSCenterWidenCtx *ctx)
{
    Mtx rotMtx, mtx;
    HSF_TRANSFORM *t;
    u32 i;

    if (object == NULL || object->type == HSF_OBJ_CAMERA || object->type == HSF_OBJ_LIGHT) {
        return;
    }
    t = &object->mesh.base;
    mtxRot(rotMtx, t->rot.x, t->rot.y, t->rot.z);
    PSMTXScale(mtx, t->scale.x, t->scale.y, t->scale.z);
    PSMTXConcat(rotMtx, mtx, mtx);
    mtxTransCat(mtx, t->pos.x, t->pos.y, t->pos.z);
    PSMTXConcat(parentMtx, mtx, mtx);

    if (object->type == HSF_OBJ_MESH && object->mesh.vertex != NULL
        && object->mesh.vertex->data != NULL && object->mesh.vertex->count > 0) {
        BOOL isTarget = (object->name != NULL && strcmp(object->name, ctx->name) == 0);
        HuVecF p;
        HuVecF *vertices = object->mesh.vertex->data;
        s32 vertex;
        for (vertex = 0; vertex < object->mesh.vertex->count; vertex++) {
            PSMTXMultVec(mtx, &vertices[vertex], &p);
            if (isTarget) {
                if (!ctx->anyObj) {
                    ctx->objMinX = ctx->objMaxX = p.x;
                    ctx->anyObj = TRUE;
                } else {
                    if (p.x < ctx->objMinX) ctx->objMinX = p.x;
                    if (p.x > ctx->objMaxX) ctx->objMaxX = p.x;
                }
            } else {
                if (!ctx->anyOther) {
                    ctx->otherMin = p;
                    ctx->otherMax = p;
                    ctx->anyOther = TRUE;
                } else {
                    if (p.x < ctx->otherMin.x) ctx->otherMin.x = p.x;
                    if (p.y < ctx->otherMin.y) ctx->otherMin.y = p.y;
                    if (p.z < ctx->otherMin.z) ctx->otherMin.z = p.z;
                    if (p.x > ctx->otherMax.x) ctx->otherMax.x = p.x;
                    if (p.y > ctx->otherMax.y) ctx->otherMax.y = p.y;
                    if (p.z > ctx->otherMax.z) ctx->otherMax.z = p.z;
                }
            }
        }
    }
    if (object->type != HSF_OBJ_REPLICA) {
        for (i = 0; i < object->mesh.childNum; i++) {
            mp6_ws_center_widened_r(object->mesh.child[i], mtx, ctx);
        }
    }
}

float mp6_widescreen_model_center_x_widened(int16_t modelId, const char *objName)
{
    HSF_DATA *hsf;
    HuVecF center;
    MP6WSCenterWidenCtx ctx;
    Mtx identity;
    float k, w0, w1, u0, u1;

    if (!Hu3DData || modelId < 0 || modelId >= HU3D_MODEL_MAX || objName == NULL) {
        return 0.0f;
    }
    hsf = Hu3DData[modelId].hsf;
    if (hsf == NULL || !mp6_ws_model_center(hsf, &center)) {
        return 0.0f;
    }
    memset(&ctx, 0, sizeof(ctx));
    ctx.name = objName;
    PSMTXIdentity(identity);
    mp6_ws_center_widened_r(hsf->root, identity, &ctx);
    if (!ctx.anyObj || !ctx.anyOther) {
        return center.x; /* degenerate model -- the plain centre is all there is */
    }
    k = mp6_widescreen_scale_factor();
    w0 = center.x + k * (ctx.objMinX - center.x);
    w1 = center.x + k * (ctx.objMaxX - center.x);
    u0 = (ctx.otherMin.x < w0) ? ctx.otherMin.x : w0;
    u1 = (ctx.otherMax.x > w1) ? ctx.otherMax.x : w1;
    return (u0 + u1) * 0.5f;
}

/* Per-frame re-apply for the extension registry -- same "flat loop,
 * no re-walk" shape as every other *_reapply_all() here. Only array
 * CONTENTS change (the baked display lists index into them live), so this
 * is pure arithmetic + one vertex-cache invalidate. */
static void mp6_ws_extend_reapply_all(float k)
{
    s16 i;
    BOOL any = FALSE;
    for (i = 0; i < g_mp6WsExtendNum; i++) {
        MP6WSExtendEntry *e = &g_mp6WsExtend[i];
        if (!mp6_ws_model_live(e->modelId, e->hsf)) {
            continue; /* dead / reused modelId slot -- never resurrect */
        }
        if (mp6_ws_fixed_rim(e) && e->rimApplied && e->lastRimScale == k) continue;
        mp6_ws_extend_apply(e, k);
        any = TRUE;
    }
    if (any) {
        GXInvalidateVtxCache();
    }
}

/* ---- Per-tick reapply (from VIWaitForRetrace) ----
 * Returning to native aspect restores the baselines once; later native ticks
 * skip geometry work. */
static void mp6_ws_repeat_reapply_all(float k)
{
    s16 i;
    BOOL any = FALSE;
    for (i = 0; i < g_mp6WsRepeatNum; i++) {
        MP6WSRepeatEntry *e = &g_mp6WsRepeat[i];
        if (!mp6_ws_model_live(e->modelId, e->hsf)) {
            continue; /* dead / reused modelId slot -- never resurrect */
        }
        mp6_ws_repeat_apply(e, k);
        any = TRUE;
    }
    if (any) {
        GXInvalidateVtxCache();
    }
}

/* Per-frame re-apply for the two selective/border registries above --
 * same "flat loop over the already-flattened registry, no re-walk"
 * shape as mp6_ws_repeat_reapply_all(). */
static void mp6_ws_selective_reapply_all(float k)
{
    s16 i;
    BOOL any = FALSE;
    for (i = 0; i < g_mp6WsSelectiveNum; i++) {
        MP6WSSelectiveEntry *e = &g_mp6WsSelective[i];
        if (!mp6_ws_model_live(e->modelId, e->hsf)) {
            continue; /* dead / reused modelId slot -- never resurrect */
        }
        mp6_ws_selective_apply(e, k);
        any = TRUE;
    }
    if (any) {
        GXInvalidateVtxCache();
    }
}

static void mp6_ws_border_reapply_all(float k)
{
    s16 i;
    BOOL any = FALSE;
    for (i = 0; i < g_mp6WsBorderNum; i++) {
        MP6WSBorderEntry *e = &g_mp6WsBorder[i];
        if (!mp6_ws_model_live(e->modelId, e->hsf)) {
            continue; /* dead / reused modelId slot -- never resurrect */
        }
        mp6_ws_border_apply(e, k);
        any = TRUE;
    }
    if (any) {
        GXInvalidateVtxCache();
    }
}

/* Per-frame re-apply for the reposition-only registry above -- same
 * "flat loop over the already-flattened registry, no re-walk" shape as
 * every other *_reapply_all() in this file. */
static void mp6_ws_reposition_reapply_all(float k)
{
    s16 i;
    for (i = 0; i < g_mp6WsRepositionNum; i++) {
        MP6WSRepositionEntry *e = &g_mp6WsReposition[i];
        if (!mp6_ws_model_live(e->modelId, e->hsf)) {
            continue; /* dead / reused modelId slot -- never resurrect */
        }
        mp6_ws_reposition_apply(e, k);
        /* No GXInvalidateVtxCache() here -- unlike every other mechanism in
         * this file, this one writes a plain mesh.base.pos.x struct field,
         * never vertex-array memory, so there is no GX vertex cache to
         * invalidate. */
    }
}

/* Per-frame re-apply for the split-separate registry above -- same
 * "flat loop over the already-flattened registry, no re-walk" shape as
 * every other *_reapply_all() in this file. */
static void mp6_ws_split_reapply_all(float k)
{
    s16 i;
    BOOL any = FALSE;
    for (i = 0; i < g_mp6WsSplitNum; i++) {
        MP6WSSplitEntry *e = &g_mp6WsSplit[i];
        if (!mp6_ws_model_live(e->modelId, e->hsf)) {
            continue; /* dead / reused modelId slot -- never resurrect */
        }
        mp6_ws_split_apply(e, k);
        any = TRUE;
    }
    if (any) {
        GXInvalidateVtxCache();
    }
}

/* ---- Outer-X extension of cards, wall strips and beds ---- */
#define MP6_WS_OUTER_X_MAX 8
#define MP6_WS_OUTER_X_VERTS 128
typedef struct {
    HU3D_MODELID modelId;
    HSF_DATA *hsf;
    HSF_OBJECT *obj;
    HSF_ATTRIBUTE *attr;   /* switched to REPEAT while widened (tile only) */
    u32 nativeWrapS;
    float reach, limit;
    s32 axis;              /* local axis that maps to model X */
    s32 vtxCount, stCount;
    HuVecF *vtx;
    HuVec2f *st;
    float nativeC[MP6_WS_OUTER_X_VERTS];   /* native coordinate on `axis` */
    s8 side[MP6_WS_OUTER_X_VERTS];         /* -1 low plane, +1 high, 0 interior */
    HuVec2f nativeSt[MP6_WS_OUTER_X_VERTS];
    HuVec2f stSlope[MP6_WS_OUTER_X_VERTS]; /* ST change per outward unit */
    HuVecF nativeMin, nativeMax;
} MP6WSOuterXEntry;
static MP6WSOuterXEntry g_mp6WsOuterX[MP6_WS_OUTER_X_MAX];
static s16 g_mp6WsOuterXNum = 0;

static float *mp6_ws_outer_x_coord(HuVecF *v, s32 axis)
{
    return axis == 0 ? &v->x : axis == 1 ? &v->y : &v->z;
}

static void mp6_ws_outer_x_apply(MP6WSOuterXEntry *e, float k)
{
    float d = k > 1.0f ? e->reach * (k - 1.0f) : 0.0f;
    s32 i;
    if (e->limit > 0.0f && d > e->limit) d = e->limit;
    for (i = 0; i < e->vtxCount; ++i)
        *mp6_ws_outer_x_coord(&e->vtx[i], e->axis) = e->nativeC[i] + e->side[i] * d;
    for (i = 0; i < e->stCount; ++i) {
        e->st[i].x = e->nativeSt[i].x + e->stSlope[i].x * d;
        e->st[i].y = e->nativeSt[i].y + e->stSlope[i].y * d;
    }
    /* Conservative culling box. */
    *mp6_ws_outer_x_coord(&e->obj->mesh.mesh.min, e->axis) = *mp6_ws_outer_x_coord(&e->nativeMin, e->axis) - d;
    *mp6_ws_outer_x_coord(&e->obj->mesh.mesh.max, e->axis) = *mp6_ws_outer_x_coord(&e->nativeMax, e->axis) + d;
    if (e->attr) e->attr->wrapS = d > 0.0f ? TRUE : e->nativeWrapS;
}

static void mp6_ws_outer_x_reapply_all(float k)
{
    BOOL any = FALSE;
    s16 i;
    for (i = 0; i < g_mp6WsOuterXNum; ++i) {
        MP6WSOuterXEntry *e = &g_mp6WsOuterX[i];
        if (e->obj == NULL || !mp6_ws_model_live(e->modelId, e->hsf)) continue;
        mp6_ws_outer_x_apply(e, k);
        any = TRUE;
    }
    if (any) GXInvalidateVtxCache();
}

/* Planar ST gradient along `axis` for one TRI/QUAD: least squares of
 * st = a*u + b*w + c, where u is the axis coordinate and w the face's
 * other in-plane axis. */
static BOOL mp6_ws_outer_x_face_slope(HuVecF *v, const HuVec2f *st, const HSF_FACE *face,
                                      int count, s32 axis, HuVec2f *out)
{
    HuVecF p0 = v[face->index[0].vertex], p1 = v[face->index[1].vertex], p2 = v[face->index[2].vertex];
    HuVecF a = {p1.x - p0.x, p1.y - p0.y, p1.z - p0.z}, b = {p2.x - p0.x, p2.y - p0.y, p2.z - p0.z};
    HuVecF n = {fabsf(a.y * b.z - a.z * b.y), fabsf(a.z * b.x - a.x * b.z), fabsf(a.x * b.y - a.y * b.x)};
    s32 other1 = (axis + 1) % 3, other2 = (axis + 2) % 3, w;
    double m[3][3] = {{0}}, rs[3] = {0}, rt[3] = {0};
    int c, i, j;
    out->x = out->y = 0.0f;
    if (*mp6_ws_outer_x_coord(&n, axis) >= *mp6_ws_outer_x_coord(&n, other1) &&
        *mp6_ws_outer_x_coord(&n, axis) >= *mp6_ws_outer_x_coord(&n, other2))
        return TRUE; /* end cap: the axis coordinate is constant, nothing to continue */
    /* The in-plane partner is the remaining axis the normal leans on least. */
    w = *mp6_ws_outer_x_coord(&n, other1) >= *mp6_ws_outer_x_coord(&n, other2) ? other2 : other1;
    for (c = 0; c < count; ++c) {
        HuVecF p = v[face->index[c].vertex];
        HuVec2f t = st[face->index[c].st];
        double r[3] = {*mp6_ws_outer_x_coord(&p, axis), *mp6_ws_outer_x_coord(&p, w), 1.0};
        for (i = 0; i < 3; ++i) {
            for (j = 0; j < 3; ++j) m[i][j] += r[i] * r[j];
            rs[i] += r[i] * t.x;
            rt[i] += r[i] * t.y;
        }
    }
    /* Cramer's rule for the axis coefficient only. */
    double det = m[0][0] * (m[1][1] * m[2][2] - m[1][2] * m[2][1])
               - m[0][1] * (m[1][0] * m[2][2] - m[1][2] * m[2][0])
               + m[0][2] * (m[1][0] * m[2][1] - m[1][1] * m[2][0]);
    if (fabs(det) < 1e-6) return FALSE;
    double ds = rs[0] * (m[1][1] * m[2][2] - m[1][2] * m[2][1])
              - m[0][1] * (rs[1] * m[2][2] - m[1][2] * rs[2])
              + m[0][2] * (rs[1] * m[2][1] - m[1][1] * rs[2]);
    double dt = rt[0] * (m[1][1] * m[2][2] - m[1][2] * m[2][1])
              - m[0][1] * (rt[1] * m[2][2] - m[1][2] * rt[2])
              + m[0][2] * (rt[1] * m[2][1] - m[1][1] * rt[2]);
    out->x = (float)(ds / det);
    out->y = (float)(dt / det);
    return isfinite(out->x) && isfinite(out->y);
}

void mp6_widescreen_extend_outer_x(int16_t modelId, const char *objName, int occurrence,
                                   int sides, float reach, float limit, int tile)
{
    MP6WSOuterXEntry pending;
    MP6WSOuterXEntry *e = NULL;
    HSF_OBJECT *o;
    HSF_DATA *hsf;
    HuVecF *v;
    HuVec2f *st;
    HSF_FACE *faces;
    Mtx rot;
    float lo = INFINITY, hi = -INFINITY, best = -1.0f;
    BOOL stSet[MP6_WS_OUTER_X_VERTS] = {0};
    BOOL stInner[MP6_WS_OUTER_X_VERTS] = {0};
    s32 i, axis = 0, stCount;
    s16 n;

    if (!isfinite(reach) || reach <= 0.0f || !isfinite(limit) || limit < 0.0f) return;
    o = mp6_ws_extend_locate_mesh_at(modelId, objName, FALSE, occurrence);
    if (o == NULL) return;
    hsf = Hu3DData[modelId].hsf;
    for (n = 0; n < g_mp6WsOuterXNum; ++n) {
        e = &g_mp6WsOuterX[n];
        if (e->obj == o && mp6_ws_model_live(e->modelId, e->hsf)) {
            mp6_ws_outer_x_apply(e, mp6_widescreen_scale_factor());
            return;
        }
    }
    e = NULL;
    /* An untextured (vertex-coloured) card has no ST buffer; only its
     * positions move. */
    stCount = o->mesh.st && o->mesh.st->data ? o->mesh.st->count : 0;
    if (o->mesh.vertex->count > MP6_WS_OUTER_X_VERTS || stCount > MP6_WS_OUTER_X_VERTS) {
        mp6_ws_extend_refuse(objName, "outer-x: too many vertices");
        return;
    }
    v = o->mesh.vertex->data;
    st = stCount > 0 ? o->mesh.st->data : NULL;
    faces = o->mesh.face->data;
    memset(&pending, 0, sizeof(pending));
    /* sides names the model-space side. Pick the local axis the object's
     * rotation turns closest to model X; a turned-around or mirrored axis
     * points left, so its sides swap. */
    mtxRot(rot, o->mesh.base.rot.x, o->mesh.base.rot.y, o->mesh.base.rot.z);
    for (i = 0; i < 3; ++i) {
        if (fabsf(rot[0][i]) > best) {
            best = fabsf(rot[0][i]);
            axis = i;
        }
    }
    if (best < 0.9f) {
        mp6_ws_extend_refuse(objName, "outer-x: no local axis along model X");
        return;
    }
    if (rot[0][axis] * *mp6_ws_outer_x_coord(&o->mesh.base.scale, axis) < 0.0f) sides = -sides;
    for (i = 0; i < o->mesh.vertex->count; ++i) {
        float c = *mp6_ws_outer_x_coord(&v[i], axis);
        if (!isfinite(c)) return;
        if (c < lo) lo = c;
        if (c > hi) hi = c;
    }
    if (!(hi - lo > 1.0f)) return;
    for (i = 0; i < o->mesh.vertex->count; ++i) {
        float c = *mp6_ws_outer_x_coord(&v[i], axis);
        pending.nativeC[i] = c;
        pending.side[i] = sides >= 0 && fabsf(c - hi) < 0.02f ? 1
                        : sides <= 0 && fabsf(c - lo) < 0.02f ? -1 : 0;
    }
    for (i = 0; i < stCount; ++i) pending.nativeSt[i] = st[i];
    for (i = 0; i < o->mesh.face->count; ++i) {
        HSF_FACE *face = &faces[i];
        HSF_ATTRIBUTE *attr = NULL;
        int count = mp6_ws_terrain_corners(face), c;
        HuVec2f slope;
        if (!count) { mp6_ws_extend_refuse(objName, "outer-x: TRI/QUAD faces only"); return; }
        for (c = 0; c < count; ++c) {
            HSF_FACE_INDEX id = face->index[c];
            if (id.vertex < 0 || id.vertex >= o->mesh.vertex->count ||
                (stCount > 0 && (id.st < 0 || id.st >= stCount))) return;
        }
        if (stCount <= 0) continue;
        if (!mp6_ws_outer_x_face_slope(v, st, face, count, axis, &slope)) {
            mp6_ws_extend_refuse(objName, "outer-x: degenerate face");
            return;
        }
        if (o->mesh.material && (face->mat & 0xFFF) < hsf->materialNum) {
            HSF_MATERIAL *m = &o->mesh.material[face->mat & 0xFFF];
            if (m->attrNum && m->attr[0] >= 0 && m->attr[0] < hsf->attributeNum)
                attr = &hsf->attribute[m->attr[0]];
        }
        if (!tile && attr && attr->wrapS != TRUE)
            slope.x = slope.y = 0.0f; /* CLAMP art: stretch the end panel instead */
        if (tile && attr && pending.attr == NULL) pending.attr = attr;
        for (c = 0; c < count; ++c) {
            HSF_FACE_INDEX id = face->index[c];
            s8 side = pending.side[id.vertex];
            HuVec2f s = {slope.x * side, slope.y * side};
            if (side == 0) { stInner[id.st] = TRUE; continue; }
            if (stSet[id.st] && (fabsf(pending.stSlope[id.st].x - s.x) > 1e-5f ||
                                 fabsf(pending.stSlope[id.st].y - s.y) > 1e-5f)) {
                mp6_ws_extend_refuse(objName, "outer-x: ST shared across gradients");
                return;
            }
            stSet[id.st] = TRUE;
            pending.stSlope[id.st] = s;
        }
    }
    for (i = 0; i < stCount; ++i) {
        if (stSet[i] && stInner[i] && (pending.stSlope[i].x != 0.0f || pending.stSlope[i].y != 0.0f)) {
            mp6_ws_extend_refuse(objName, "outer-x: ST shared with an interior corner");
            return;
        }
    }
    for (n = 0; n < g_mp6WsOuterXNum && !e; ++n)
        if (g_mp6WsOuterX[n].obj == NULL || !mp6_ws_model_live(g_mp6WsOuterX[n].modelId, g_mp6WsOuterX[n].hsf))
            e = &g_mp6WsOuterX[n];
    if (!e && g_mp6WsOuterXNum < MP6_WS_OUTER_X_MAX) e = &g_mp6WsOuterX[g_mp6WsOuterXNum++];
    if (!e) return;
    pending.modelId = modelId;
    pending.hsf = hsf;
    pending.obj = o;
    pending.reach = reach;
    pending.limit = limit;
    pending.axis = axis;
    pending.vtxCount = o->mesh.vertex->count;
    pending.stCount = stCount;
    pending.vtx = v;
    pending.st = st;
    pending.nativeMin = o->mesh.mesh.min;
    pending.nativeMax = o->mesh.mesh.max;
    if (pending.attr) pending.nativeWrapS = pending.attr->wrapS;
    *e = pending;
    mp6_ws_outer_x_apply(e, mp6_widescreen_scale_factor());
    GXInvalidateVtxCache();
}

/* ---- Stems for flower heads only a wide view shows ---- */
#define MP6_WS_STEM_VERTS 256
#define MP6_WS_STEM_PIECES 32
#define MP6_WS_STEM_NEW 32
#define MP6_WS_STEM_SEAT 0.4f /* fraction of the head quad's height */
typedef struct {
    s32 baseVtx, baseFace;
    s32 pieces;                         /* copies to append */
    s32 source[MP6_WS_STEM_NEW];        /* stem piece each copy duplicates */
    HuVecF localMove[MP6_WS_STEM_NEW];  /* stem-local translation of the copy */
    HuVecF modelTop[MP6_WS_STEM_NEW];   /* model-space top of the copy */
    s16 pieceOf[MP6_WS_STEM_VERTS];     /* vertex -> piece */
    s16 vertexMap[MP6_WS_STEM_NEW][MP6_WS_STEM_VERTS];
    s32 faceCount[MP6_WS_STEM_PIECES];
    s32 vtxCount[MP6_WS_STEM_PIECES];
} MP6WSStemPlan;
static MP6WSStemPlan g_mp6WsStemPlan;

/* The object's rest transform composed with every parent's, i.e. its
 * vertices' model-space mapping (same composition as mp6_ws_accum_bbox_r). */
static BOOL mp6_ws_stem_object_mtx_r(HSF_OBJECT *object, Mtx parentMtx, const HSF_OBJECT *target, Mtx out)
{
    Mtx rotMtx, mtx;
    HSF_TRANSFORM *t;
    u32 i;

    if (object == NULL || object->type == HSF_OBJ_CAMERA || object->type == HSF_OBJ_LIGHT) return FALSE;
    t = &object->mesh.base;
    mtxRot(rotMtx, t->rot.x, t->rot.y, t->rot.z);
    PSMTXScale(mtx, t->scale.x, t->scale.y, t->scale.z);
    PSMTXConcat(rotMtx, mtx, mtx);
    mtxTransCat(mtx, t->pos.x, t->pos.y, t->pos.z);
    PSMTXConcat(parentMtx, mtx, mtx);
    if (object == target) {
        PSMTXCopy(mtx, out);
        return TRUE;
    }
    if (object->type == HSF_OBJ_REPLICA) return FALSE;
    for (i = 0; i < object->mesh.childNum; i++)
        if (mp6_ws_stem_object_mtx_r(object->mesh.child[i], mtx, target, out)) return TRUE;
    return FALSE;
}

static BOOL mp6_ws_stem_object_mtx(HSF_DATA *hsf, HSF_OBJECT *o, Mtx out)
{
    Mtx identity;
    PSMTXIdentity(identity);
    return hsf->root != NULL && mp6_ws_stem_object_mtx_r(hsf->root, identity, o, out);
}

static void mp6_ws_stem_write_faces(MP6WSExtendEntry *unused, HSF_FACE *tail, const HSF_FACE *nativeFaces)
{
    MP6WSStemPlan *plan = &g_mp6WsStemPlan;
    s32 copy, f, c, out = 0;
    (void)unused;
    for (copy = 0; copy < plan->pieces; ++copy) {
        for (f = 0; f < plan->baseFace; ++f) {
            const HSF_FACE *src = &nativeFaces[f];
            int count = mp6_ws_terrain_corners(src);
            if (plan->pieceOf[src->index[0].vertex] != plan->source[copy]) continue;
            tail[out] = *src;
            for (c = 0; c < count; ++c)
                tail[out].index[c].vertex = plan->vertexMap[copy][src->index[c].vertex];
            ++out;
        }
    }
}

static BOOL mp6_ws_stem_near(HuVecF top, HuVecF centre, float radius)
{
    float dx = top.x - centre.x, dz = top.z - centre.z;
    return dx * dx + dz * dz <= radius * radius;
}

void mp6_widescreen_add_stems(int16_t modelId, const char *stemName, const char *headName,
                              float headRadius)
{
    MP6WSStemPlan *plan = &g_mp6WsStemPlan;
    HSF_DATA *hsf;
    HSF_OBJECT *stem, *head = NULL;
    HuVecF *sv, *hv;
    HSF_FACE *faces;
    Mtx stemMtx, stemInv, headMtx;
    HuVecF topModel[MP6_WS_STEM_PIECES], topLocal[MP6_WS_STEM_PIECES];
    s16 remap[MP6_WS_STEM_VERTS];
    s32 pieceCount = 0, newVtx = 0, newFaces = 0, i, f, c, h, copy, next;
    BOOL changed = TRUE;

    if (!isfinite(headRadius) || headRadius <= 0.0f || headName == NULL) return;
    stem = mp6_ws_extend_locate_mesh_at(modelId, stemName, FALSE, 0);
    if (stem == NULL) return;
    hsf = Hu3DData[modelId].hsf;
    for (i = 0; i < hsf->objectNum; ++i) {
        HSF_OBJECT *o = &hsf->object[i];
        if (o->type == HSF_OBJ_MESH && o->name && strcmp(o->name, headName) == 0 &&
            o->mesh.vertex && o->mesh.vertex->data && o->mesh.face && o->mesh.face->data) {
            head = o;
            break;
        }
    }
    if (head == NULL || stem->mesh.vertex->count > MP6_WS_STEM_VERTS) return;
    memset(plan, 0, sizeof(*plan));
    sv = stem->mesh.vertex->data;
    faces = stem->mesh.face->data;
    plan->baseVtx = stem->mesh.vertex->count;
    plan->baseFace = stem->mesh.face->count;
    /* Split the stem mesh into connected pieces: every face's corners join
     * the lowest piece id among them until nothing changes. */
    for (i = 0; i < plan->baseVtx; ++i) plan->pieceOf[i] = (s16)i;
    while (changed) {
        changed = FALSE;
        for (f = 0; f < plan->baseFace; ++f) {
            int count = mp6_ws_terrain_corners(&faces[f]);
            s16 low = 0x7FFF;
            if (!count) { mp6_ws_extend_refuse(stemName, "stems: TRI/QUAD faces only"); return; }
            for (c = 0; c < count; ++c) {
                s16 id = faces[f].index[c].vertex;
                if (id < 0 || id >= plan->baseVtx) return;
                if (plan->pieceOf[id] < low) low = plan->pieceOf[id];
            }
            for (c = 0; c < count; ++c) {
                s16 id = faces[f].index[c].vertex;
                if (plan->pieceOf[id] != low) { plan->pieceOf[id] = low; changed = TRUE; }
            }
        }
    }
    /* Dense piece ids, and each piece's top (highest model-space vertex). */
    if (!mp6_ws_stem_object_mtx(hsf, stem, stemMtx) || !PSMTXInverse(stemMtx, stemInv)) return;
    for (i = 0; i < plan->baseVtx; ++i) remap[i] = -1;
    for (i = 0; i < plan->baseVtx; ++i) {
        s16 root = plan->pieceOf[i];
        HuVecF world;
        if (remap[root] < 0) {
            if (pieceCount == MP6_WS_STEM_PIECES) return;
            remap[root] = (s16)pieceCount;
            topModel[pieceCount].y = -INFINITY;
            pieceCount++;
        }
        plan->pieceOf[i] = remap[root];
        PSMTXMultVec(stemMtx, &sv[i], &world);
        if (world.y > topModel[plan->pieceOf[i]].y) {
            topModel[plan->pieceOf[i]] = world;
            topLocal[plan->pieceOf[i]] = sv[i];
        }
        plan->vtxCount[plan->pieceOf[i]]++;
    }
    for (f = 0; f < plan->baseFace; ++f) plan->faceCount[plan->pieceOf[faces[f].index[0].vertex]]++;
    /* Every head quad without a stem top under it gets the best-height copy. */
    hv = head->mesh.vertex->data;
    if (!mp6_ws_stem_object_mtx(hsf, head, headMtx)) return;
    for (h = 0; h < head->mesh.face->count; ++h) {
        const HSF_FACE *face = &((HSF_FACE *)head->mesh.face->data)[h];
        int corners = mp6_ws_terrain_corners(face);
        HuVecF centre = {0.0f, INFINITY, 0.0f}, corner, target, local;
        float headTop = -INFINITY, seat;
        s32 best = -1;
        float bestGap = INFINITY;
        BOOL seated = FALSE;
        if (!corners) continue;
        for (c = 0; c < corners; ++c) {
            s16 id = face->index[c].vertex;
            if (id < 0 || id >= head->mesh.vertex->count) break;
            PSMTXMultVec(headMtx, &hv[id], &corner);
            centre.x += corner.x / corners;
            centre.z += corner.z / corners;
            if (corner.y < centre.y) centre.y = corner.y;
            if (corner.y > headTop) headTop = corner.y;
        }
        if (c < corners) continue;
        /* The bloom's visible petals start a little above its quad's base and
         * cover its middle; a stem tip there hides behind them. */
        seat = centre.y + MP6_WS_STEM_SEAT * (headTop - centre.y);
        for (i = 0; i < pieceCount && !seated; ++i) seated = mp6_ws_stem_near(topModel[i], centre, headRadius);
        for (i = 0; i < plan->pieces && !seated; ++i) seated = mp6_ws_stem_near(plan->modelTop[i], centre, headRadius);
        if (seated) continue;
        for (i = 0; i < pieceCount; ++i) {
            float gap = fabsf(topModel[i].y - seat);
            if (gap < bestGap) { bestGap = gap; best = i; }
        }
        if (best < 0 || plan->pieces == MP6_WS_STEM_NEW) break;
        /* Move the copy's top under the head centre; a stem taller than the
         * seat sinks into the bed rather than poking through the bloom. */
        target.x = centre.x;
        target.y = topModel[best].y < seat ? topModel[best].y : seat;
        target.z = centre.z;
        PSMTXMultVec(stemInv, &target, &local);
        plan->source[plan->pieces] = best;
        plan->localMove[plan->pieces].x = local.x - topLocal[best].x;
        plan->localMove[plan->pieces].y = local.y - topLocal[best].y;
        plan->localMove[plan->pieces].z = local.z - topLocal[best].z;
        plan->modelTop[plan->pieces] = target;
        newVtx += plan->vtxCount[best];
        newFaces += plan->faceCount[best];
        plan->pieces++;
    }
    if (plan->pieces == 0) return;
    if (plan->baseVtx + newVtx > MP6_WS_STEM_VERTS) {
        mp6_ws_extend_refuse(stemName, "stems: too many vertices");
        return;
    }
    next = plan->baseVtx;
    for (copy = 0; copy < plan->pieces; ++copy)
        for (i = 0; i < plan->baseVtx; ++i)
            if (plan->pieceOf[i] == plan->source[copy]) plan->vertexMap[copy][i] = (s16)next++;
    if (!mp6_ws_extend_grow(modelId, stem, newVtx, 0, newFaces, mp6_ws_stem_write_faces, NULL)) return;
    sv = stem->mesh.vertex->data;
    for (copy = 0; copy < plan->pieces; ++copy) {
        HuVecF move = plan->localMove[copy];
        for (i = 0; i < plan->baseVtx; ++i) {
            HuVecF p;
            if (plan->pieceOf[i] != plan->source[copy]) continue;
            p = sv[i];
            p.x += move.x;
            p.y += move.y;
            p.z += move.z;
            sv[plan->vertexMap[copy][i]] = p;
            if (p.x < stem->mesh.mesh.min.x) stem->mesh.mesh.min.x = p.x;
            if (p.z < stem->mesh.mesh.min.z) stem->mesh.mesh.min.z = p.z;
            if (p.x > stem->mesh.mesh.max.x) stem->mesh.mesh.max.x = p.x;
            if (p.z > stem->mesh.mesh.max.z) stem->mesh.mesh.max.z = p.z;
        }
    }
    GXInvalidateVtxCache();
}

/* ---- Mirrored continuation of scenery cut just past 4:3 ---- */
#define MP6_WS_MIRROR_MESH_MAX 8
typedef struct {
    HU3D_MODELID modelId;
    HSF_DATA *hsf;
    HSF_OBJECT *obj;
} MP6WSMirroredMesh;
static MP6WSMirroredMesh g_mp6WsMirrored[MP6_WS_MIRROR_MESH_MAX];
static s32 g_mp6WsMirrorBaseVtx, g_mp6WsMirrorFaceCount;

static void mp6_ws_mirror_write_faces(MP6WSExtendEntry *unused, HSF_FACE *tail, const HSF_FACE *nativeFaces)
{
    s32 f, c, count = g_mp6WsMirrorFaceCount;
    (void)unused;
    for (f = 0; f < count; ++f) {
        HSF_FACE_INDEX swap;
        int corners = mp6_ws_terrain_corners(&nativeFaces[f]);
        tail[f] = nativeFaces[f];
        for (c = 0; c < corners; ++c) tail[f].index[c].vertex += (s16)g_mp6WsMirrorBaseVtx;
        /* TRIs and strip-ordered QUADs both reverse by swapping corners 1 and 2. */
        swap = tail[f].index[1];
        tail[f].index[1] = tail[f].index[2];
        tail[f].index[2] = swap;
    }
}

void mp6_widescreen_mirror_mesh(int16_t modelId, const char *objName, int occurrence,
                                int axis, float plane)
{
    HSF_OBJECT *o;
    HSF_DATA *hsf;
    HSF_FACE *faces;
    HuVecF *v;
    s32 i, slot = -1, count;

    if (axis < 0 || axis > 2 || !isfinite(plane)) return;
    o = mp6_ws_extend_locate_mesh_at(modelId, objName, FALSE, occurrence);
    if (o == NULL) return;
    hsf = Hu3DData[modelId].hsf;
    for (i = 0; i < MP6_WS_MIRROR_MESH_MAX; ++i) {
        MP6WSMirroredMesh *m = &g_mp6WsMirrored[i];
        BOOL live = m->obj != NULL && mp6_ws_model_live(m->modelId, m->hsf);
        if (live && m->obj == o) return;
        if (slot < 0 && !live) slot = i;
    }
    if (slot < 0) return;
    faces = o->mesh.face->data;
    count = o->mesh.face->count;
    if (o->mesh.vertex->count * 2 > 32767) return;
    for (i = 0; i < count; ++i) {
        if (!mp6_ws_terrain_corners(&faces[i])) {
            mp6_ws_extend_refuse(objName, "mirror: TRI/QUAD faces only");
            return;
        }
    }
    g_mp6WsMirrorBaseVtx = o->mesh.vertex->count;
    g_mp6WsMirrorFaceCount = count;
    if (!mp6_ws_extend_grow(modelId, o, o->mesh.vertex->count, 0, count, mp6_ws_mirror_write_faces, NULL)) return;
    v = o->mesh.vertex->data;
    for (i = 0; i < g_mp6WsMirrorBaseVtx; ++i) {
        HuVecF p = v[i];
        float *coord = axis == 0 ? &p.x : axis == 1 ? &p.y : &p.z;
        *coord = 2.0f * plane - *coord;
        v[g_mp6WsMirrorBaseVtx + i] = p;
    }
    {
        float *lo = axis == 0 ? &o->mesh.mesh.min.x : axis == 1 ? &o->mesh.mesh.min.y : &o->mesh.mesh.min.z;
        float *hi = axis == 0 ? &o->mesh.mesh.max.x : axis == 1 ? &o->mesh.mesh.max.y : &o->mesh.mesh.max.z;
        float rlo = 2.0f * plane - *hi, rhi = 2.0f * plane - *lo;
        if (rlo < *lo) *lo = rlo;
        if (rhi > *hi) *hi = rhi;
    }
    g_mp6WsMirrored[slot].modelId = modelId;
    g_mp6WsMirrored[slot].hsf = hsf;
    g_mp6WsMirrored[slot].obj = o;
    GXInvalidateVtxCache();
}

/* mp6_widescreen_mirror_mesh for meshes that also hold triangle strips (m671's
 * stair blocks), reflected across the mesh's own outer plane on `axis`: its
 * minimum (side < 0) or maximum (side > 0). A mirrored strip is re-emitted
 * with its first corner doubled, which flips the winding of every triangle
 * after the leading degenerate one. The strip index arrays come from one
 * pool on the model's heap, freed with it. */
static HSF_FACE_INDEX *g_mp6WsMirrorStripPool;

static void mp6_ws_mirror_strip_write_faces(MP6WSExtendEntry *unused, HSF_FACE *tail,
                                            const HSF_FACE *nativeFaces)
{
    s32 f, c, count = g_mp6WsMirrorFaceCount;
    s16 base = (s16)g_mp6WsMirrorBaseVtx;
    HSF_FACE_INDEX *pool = g_mp6WsMirrorStripPool;
    (void)unused;
    for (f = 0; f < count; ++f) {
        const HSF_FACE *src = &nativeFaces[f];
        tail[f] = *src;
        if ((src->typeSrc & HSF_FACE_MASK) == HSF_FACE_TRISTRIP) {
            /* GX order: index[0], index[2], index[1], data[0..count). */
            HSF_FACE_INDEX s0 = src->strip.index[0], s1 = src->strip.index[2];
            HSF_FACE_INDEX s2 = src->strip.index[1];
            u32 n = src->strip.count;
            s0.vertex += base; s1.vertex += base; s2.vertex += base;
            tail[f].strip.index[0] = s0;
            tail[f].strip.index[2] = s0;
            tail[f].strip.index[1] = s1;
            pool[0] = s2;
            for (u32 i = 0; i < n; ++i) {
                pool[1 + i] = src->strip.data[i];
                pool[1 + i].vertex += base;
            }
            tail[f].strip.data = pool;
            tail[f].strip.count = n + 1;
            pool += n + 1;
        } else {
            HSF_FACE_INDEX swap;
            int corners = mp6_ws_terrain_corners(src);
            for (c = 0; c < corners; ++c) tail[f].index[c].vertex += base;
            swap = tail[f].index[1];
            tail[f].index[1] = tail[f].index[2];
            tail[f].index[2] = swap;
        }
    }
}

void mp6_widescreen_mirror_mesh_at_bound(int16_t modelId, const char *objName, int occurrence,
                                         int axis, int side)
{
    HSF_OBJECT *o;
    HSF_DATA *hsf;
    HSF_FACE *faces;
    HuVecF *v;
    HSF_FACE_INDEX *pool = NULL;
    s32 i, slot = -1, count, stripEntries = 0;
    float plane;

    if (axis < 0 || axis > 2 || side == 0) return;
    o = mp6_ws_extend_locate_mesh_at(modelId, objName, FALSE, occurrence);
    if (o == NULL) return;
    hsf = Hu3DData[modelId].hsf;
    for (i = 0; i < MP6_WS_MIRROR_MESH_MAX; ++i) {
        MP6WSMirroredMesh *m = &g_mp6WsMirrored[i];
        BOOL live = m->obj != NULL && mp6_ws_model_live(m->modelId, m->hsf);
        if (live && m->obj == o) return;
        if (slot < 0 && !live) slot = i;
    }
    if (slot < 0) return;
    faces = o->mesh.face->data;
    count = o->mesh.face->count;
    if (o->mesh.vertex->count * 2 > 32767) return;
    for (i = 0; i < count; ++i) {
        if ((faces[i].typeSrc & HSF_FACE_MASK) == HSF_FACE_TRISTRIP) {
            if (faces[i].strip.data == NULL || faces[i].strip.count < 1 ||
                faces[i].strip.count > 1021) {
                mp6_ws_extend_refuse(objName, "mirror: malformed strip");
                return;
            }
            stripEntries += (s32)faces[i].strip.count + 1;
        } else if (!mp6_ws_terrain_corners(&faces[i])) {
            mp6_ws_extend_refuse(objName, "mirror: TRI/QUAD/TRISTRIP faces only");
            return;
        }
    }
    v = o->mesh.vertex->data;
    plane = side < 0 ? INFINITY : -INFINITY;
    for (i = 0; i < o->mesh.vertex->count; ++i) {
        float c = axis == 0 ? v[i].x : axis == 1 ? v[i].y : v[i].z;
        if (!isfinite(c)) return;
        plane = side < 0 ? fminf(plane, c) : fmaxf(plane, c);
    }
    if (stripEntries > 0) {
        pool = (HSF_FACE_INDEX *)HuMemDirectMallocNum(HEAP_MODEL,
            (s32)(stripEntries * sizeof(HSF_FACE_INDEX)), Hu3DData[modelId].mallocNo);
        if (pool == NULL) return;
    }
    g_mp6WsMirrorBaseVtx = o->mesh.vertex->count;
    g_mp6WsMirrorFaceCount = count;
    g_mp6WsMirrorStripPool = pool;
    if (!mp6_ws_extend_grow(modelId, o, o->mesh.vertex->count, 0, count,
                            mp6_ws_mirror_strip_write_faces, NULL)) {
        if (pool != NULL) HuMemDirectFree(pool);
        return;
    }
    v = o->mesh.vertex->data;
    for (i = 0; i < g_mp6WsMirrorBaseVtx; ++i) {
        HuVecF p = v[i];
        float *coord = axis == 0 ? &p.x : axis == 1 ? &p.y : &p.z;
        *coord = 2.0f * plane - *coord;
        v[g_mp6WsMirrorBaseVtx + i] = p;
    }
    {
        float *lo = axis == 0 ? &o->mesh.mesh.min.x : axis == 1 ? &o->mesh.mesh.min.y : &o->mesh.mesh.min.z;
        float *hi = axis == 0 ? &o->mesh.mesh.max.x : axis == 1 ? &o->mesh.mesh.max.y : &o->mesh.mesh.max.z;
        float rlo = 2.0f * plane - *hi, rhi = 2.0f * plane - *lo;
        if (rlo < *lo) *lo = rlo;
        if (rhi > *hi) *hi = rhi;
    }
    g_mp6WsMirrored[slot].modelId = modelId;
    g_mp6WsMirrored[slot].hsf = hsf;
    g_mp6WsMirrored[slot].obj = o;
    GXInvalidateVtxCache();
}

/* Trap Ease Artist. The lawn starts under the ring and stays below the
 * bottom of the pond. The outermost cells reach the old far boundary.
 * Within a 32:9 view the cells retain the same texel density as at 16:9. */
static float mp6_ws_lawn_offset(int i)
{
    if (!i) return -12000.0f;
    if (i == MP6_WS_LAWN_SIDE - 1) return 12000.0f;
    return (i - MP6_WS_LAWN_RADIUS) * 367.0f;
}

static void mp6_ws_extend_skirt_apply(MP6WSExtendEntry *e, float k)
{
    /* A fully painted patch between the cutout and the shadow in gro_out_h.
     * Adjacent cells meet at the same texel, including at the corners. */
    static const HuVec2f grass[] = {
        {0.267f, 0.291f}, {0.571f, 0.291f}, {0.267f, 0.594f}, {0.571f, 0.594f}
    };
    memcpy(e->st + e->baseSt, grass, sizeof(grass));
    HuVecF origin = e->obj->mesh.base.pos;
    HuVecF *lo = &e->obj->mesh.mesh.min, *hi = &e->obj->mesh.mesh.max;
    *lo = e->nativeMin;
    *hi = e->nativeMax;
    for (int z = 0; z < MP6_WS_LAWN_SIDE; ++z) {
        for (int x = 0; x < MP6_WS_LAWN_SIDE; ++x) {
            HuVecF p = e->vtx[0];
            if (k > 1.0f) {
                p.x = mp6_ws_lawn_offset(x) - origin.x;
                p.y = -70.0f - origin.y;
                p.z = mp6_ws_lawn_offset(z) - origin.z;
            }
            e->vtx[e->baseVtx + z * MP6_WS_LAWN_SIDE + x] = p;
        }
    }
    if (k > 1.0f) {
        HuVecF a = e->vtx[e->baseVtx];
        HuVecF b = e->vtx[e->baseVtx + MP6_WS_LAWN_SIDE * MP6_WS_LAWN_SIDE - 1];
        lo->x = fminf(lo->x, a.x);
        lo->y = fminf(lo->y, a.y);
        lo->z = fminf(lo->z, a.z);
        hi->x = fmaxf(hi->x, b.x);
        hi->z = fmaxf(hi->z, b.z);
    }
    e->rimApplied = TRUE;
    e->lastRimScale = k;
}

static void mp6_ws_extend_write_faces_skirt(MP6WSExtendEntry *e, HSF_FACE *tail,
                                           const HSF_FACE *nativeFaces)
{
    /* The first patch has a soft cutout. Draw the grass underneath first
     * so the transparent fringe blends over grass instead of the clear. */
    int n = e->obj->mesh.face->count;
    tail -= n;
    memcpy(tail + MP6_WS_LAWN_FACES, nativeFaces, n * sizeof(*tail));
    const HSF_FACE *source = &nativeFaces[44];
    for (int z = 0; z < MP6_WS_LAWN_SIDE - 1; ++z) {
        for (int x = 0; x < MP6_WS_LAWN_SIDE - 1; ++x) {
            if ((x == MP6_WS_LAWN_RADIUS || x == MP6_WS_LAWN_RADIUS - 1) &&
                (z == MP6_WS_LAWN_RADIUS || z == MP6_WS_LAWN_RADIUS - 1)) continue;
            *tail = *source;
            tail->mat = e->skirtMat;
            for (int c = 0; c < 4; ++c) {
                int i = x + (c & 1), j = z + 1 - (c >> 1);
                tail->index[c] = source->index[0];
                tail->index[c].vertex = (s16)(e->baseVtx + j * MP6_WS_LAWN_SIDE + i);
                tail->index[c].st = (s16)(e->baseSt + (j & 1) * 2 + (i & 1));
            }
            ++tail;
        }
    }
}

static void mp6_ws_fixed_corner(MP6WSEdge *edge, int j, HuVecF p, HuVec2f a, HuVec2f b)
{
    edge->posSlope[j] = (HuVecF){p.x - edge->pos[j].x, p.y - edge->pos[j].y, p.z - edge->pos[j].z};
    edge->tileSpan[j] = 1.0f;
    edge->tileInnerUV[j] = edge->uv[j] = a;
    edge->uvSlope[j] = (HuVec2f){b.x - a.x, b.y - a.y};
}

/* Light Breeze. The backdrop, beach and sea share the same local X
 * limits. Keep the sea on its own animated material. Folding the outer
 * quarter of its texture avoids a second copy of the moon's reflection.
 * On shore use only the empty beach beyond the villages. */
enum { MP6_BAY_SKY, MP6_BAY_SHORE, MP6_BAY_SEA, MP6_BAY_RIDGE };

static HuVec2f mp6_ws_bay_uv(HuVec2f uv, int surface, int column, float inset)
{
    if (surface == MP6_BAY_SHORE) {
        /* Bend the waterline within the painted beach band. Leave both
         * ends of the strip and the joins to the sea unchanged. */
        static const float drift[] = {0, -0.024f, 0.018f, -0.012f, 0};
        float t = fminf(1, fmaxf(0, uv.y * 1.5f));
        uv.y += drift[column] * (4 * t * (1 - t));
    }
    if (inset) {
        if (uv.x == 1) uv.x = 1 - fabsf(inset);
        else if (uv.x == 0 && inset > 0) uv.x = inset;
    }
    if (column & 1) {
        const float width = surface == MP6_BAY_SEA ? 0.25f :
                            surface == MP6_BAY_SHORE ? (uv.x > 0.5f ? 0.021f : 0.055f) : 0.2f;
        uv.x += uv.x < 0.5f ? width : -width;
    }
    return uv;
}

/* The left hill stops above the beach. Roll the near slope down into
 * the sand, retaining the native grass and the two short cliff edges. */
static HuVecF mp6_ws_bay_foot(HuVecF p)
{
    p.z += fmaxf(0, p.y - 2.74f) * 1.75f;
    p.y = -15;
    return p;
}

static HuVec2f mp6_ws_bay_foot_uv(HuVec2f uv, BOOL cliff)
{
    if (cliff) uv.x -= 0.22f;
    else uv.y -= 0.22f;
    return uv;
}

static void mp6_ws_bay_surface(int16_t model, const char *name, int surface,
                               int vertexCount, int faceCount, int expected)
{
    HSF_OBJECT *o = mp6_ws_extend_locate(model, name);
    if (!o || mp6_ws_extend_find(o) || o->mesh.vertex->count != vertexCount ||
        o->mesh.face->count != faceCount) return;
    const HSF_FACE *src = o->mesh.face->data;
    const HuVecF *v = o->mesh.vertex->data;
    MP6WSExtendEntry pending = {0};
    pending.edgeTiled = pending.edgeSloped = TRUE;
    pending.fixedStripMin = 1.334f;
    /* The sky's two outer texels and the rightmost shore and sea
     * columns are padding. Inset the native seam and its copies alike. */
    pending.bayInset = surface == MP6_BAY_SKY ? 0.012f :
                       surface == MP6_BAY_SHORE ? -0.05f : surface == MP6_BAY_SEA ? -0.016f : 0;
    if (pending.bayInset) {
        const HuVec2f *st = o->mesh.st->data;
        if (o->mesh.st->count > 32767) return;
        for (int i = 0; i < o->mesh.st->count; ++i) {
            if (st[i].x != 1 && !(pending.bayInset > 0 && st[i].x == 0)) continue;
            if (pending.baySeamCount == sizeof(pending.baySeam) / sizeof(*pending.baySeam)) return;
            pending.baySeam[pending.baySeamCount++] = (s16)i;
        }
    }
    const BOOL ridge = surface == MP6_BAY_RIDGE;
    const int columns = surface == MP6_BAY_SKY ? 1 : surface == MP6_BAY_SEA ? 3 : 4;
    const float width = surface == MP6_BAY_SKY ? 6400 : surface == MP6_BAY_SEA ? 1627.6985f : 1200;
    for (int f = 0; f < faceCount; ++f) {
        HSF_FACE_INDEX ix[64];
        int n = mp6_ws_perimeter_indices(o, &src[f], ix, 64, TRUE);
        if (!n) return;
        for (int i = 0; i < n; ++i) {
            int next = mp6_ws_rim_next(i, n);
            /* Odd strips finish on the even rail. */
            if (n > 3 && (n & 1) && i >= n - 2) next = i == n - 2 ? n - 1 : n - 3;
            HSF_FACE_INDEX a = ix[i], b = ix[next];
            HuVecF p = v[a.vertex], q = v[b.vertex];
            if (ridge) {
                if (p.z > 2950 && q.z > 2950) {
                    MP6WSEdge *edge = mp6_ws_rim_add(&pending, o, f, a, b);
                    if (!edge) return;
                    for (int j = 0; j < 2; ++j) {
                        HuVec2f uv = edge->uv[j];
                        mp6_ws_fixed_corner(edge, j, mp6_ws_bay_foot(edge->pos[j]), uv,
                                             mp6_ws_bay_foot_uv(uv, (src[f].mat & 0xfff) == 3));
                    }
                    continue;
                }
                if (p.x >= 0 || q.x >= 0) continue;
            } else if (fabsf(p.x) < 3255 || fabsf(p.x - q.x) > 0.01f) continue;
            int previous = -1;
            HuVecF last = p;
            for (int c = 1; c <= columns; ++c) {
                int first = vertexCount + pending.edgeCount * 2;
                MP6WSEdge *edge = mp6_ws_rim_add(&pending, o, f, a, b);
                if (!edge) return;
                HuVecF current = p;
                for (int j = 0; j < 2; ++j) {
                    HuVecF point = edge->pos[j];
                    /* The outermost shore and ridge meet the sea beyond
                     * the widest fly-in. Keep the rolling water tiles even. */
                    point.x += copysignf(width * c + (c == 4 ? 1800 : 0), point.x);
                    if (ridge) {
                        static const float rise[] = {0, 33, -41, -65, -22};
                        point.y += rise[c];
                    }
                    if (!j) current = point;
                    if (previous >= 0) edge->sourceIndex[j].vertex = (s16)(previous + j);
                    HuVec2f uv = edge->uv[j];
                    mp6_ws_fixed_corner(edge, j, point, mp6_ws_bay_uv(uv, surface, c - 1, pending.bayInset),
                                         mp6_ws_bay_uv(uv, surface, c, pending.bayInset));
                }
                if (ridge && a.vertex == 32) {
                    /* Continue the beach-facing slope around the corner.
                     * The top vertices follow the ridge even when the
                     * extra columns collapse back to the original edge. */
                    MP6WSEdge *front = mp6_ws_rim_add(&pending, o, f, a, a);
                    if (!front) return;
                    if (previous >= 0) front->sourceIndex[0].vertex = (s16)previous;
                    front->sourceIndex[1].vertex = (s16)first;
                    for (int j = 0; j < 2; ++j) {
                        HuVec2f uv = mp6_ws_bay_uv(front->uv[j], surface, c - 1 + j, 0);
                        mp6_ws_fixed_corner(front, j, mp6_ws_bay_foot(j ? current : last), uv,
                                             mp6_ws_bay_foot_uv(uv, FALSE));
                    }
                    last = current;
                }
                previous = first;
            }
        }
    }
    if (pending.edgeCount == expected)
        mp6_ws_finish_edges(model, o, &pending, MP6_WS_EXTEND_FIXED_STRIP);
}

/* The old 16:9 mirror repeats the lighthouse promontory over open
 * water. Above that width keep its first grassy slope under the fence
 * and continue toward the beach instead of repeating the cliff tip.
 * Each cross section is ordered from the beach up to the skyline. */
static void mp6_ws_bay_headland(int16_t model)
{
    HSF_OBJECT *o = mp6_ws_extend_locate(model, "island01");
    if (!o || mp6_ws_extend_find(o) || o->mesh.vertex->count != 38 || o->mesh.face->count != 28) return;
    const HSF_FACE *faces = o->mesh.face->data;
    const HuVecF *v = o->mesh.vertex->data;
    const HuVec2f *st = o->mesh.st->data;
    static const float slopes[][5] = {
        /* X, middle Y, crest Y, middle Z, crest Z */
        {-1100, 100, 309, -858, -313}, {-1640, 117, 242, -882, -348},
        {-2210,  76, 199, -806, -414}, {-2840,  67, 214, -826, -372},
        {-3490, 121, 271, -914, -333}, {-4250, 135, 323, -943, -345},
        {-4960, 104, 264, -907, -302}, {-5510,  81, 180, -853, -340}, {-6280, 99, 215, -917, -361}
    };
    MP6WSExtendEntry pending = {0};
    pending.edgeTiled = pending.edgeSloped = TRUE;
    pending.fixedStripMin = 1.334f;
    for (int f = 10; f <= 11; ++f) {
        HSF_FACE_INDEX ix[4];
        if (mp6_ws_rim_indices(o, &faces[f], ix, 4) != 4 ||
            ix[3].vertex != f + 5 || ix[2].vertex != f + 4) return;
        HuVec2f last[2] = {st[ix[3].st], st[ix[2].st]};
        for (int c = 0; c <= (int)(sizeof(slopes) / sizeof(slopes[0])); ++c) {
            int first = o->mesh.vertex->count + pending.edgeCount * 2;
            MP6WSEdge *edge = mp6_ws_rim_add(&pending, o, f, ix[3], ix[2]);
            if (!edge) return;
            for (int j = 0; j < 2; ++j) {
                int level = f - 9 - j;
                HuVecF p = v[ix[1 - j].vertex];
                p.x = 2 * edge->pos[j].x - p.x;
                HuVec2f uv = st[ix[1 - j].st];
                if (c) {
                    const float *section = slopes[c - 1];
                    p.x = section[0];
                    p.y = level ? section[level] : -12;
                    p.z = level ? section[level + 2] : -1275;
                    if (c & 1) uv.x = 0.313f;
                    edge->sourceIndex[j].vertex = (s16)(first - 2 + j);
                }
                mp6_ws_fixed_corner(edge, j, p, last[j], uv);
                last[j] = uv;
            }
        }
    }
    mp6_ws_finish_edges(model, o, &pending, MP6_WS_EXTEND_FIXED_STRIP);
}

void mp6_widescreen_extend_bay(int16_t sky, int16_t map)
{
    mp6_ws_bay_headland(map);
    mp6_ws_bay_surface(sky, "bg", MP6_BAY_SKY, 20, 1, 2);
    mp6_ws_bay_surface(map, "sea01", MP6_BAY_SEA, 140, 13, 78);
    mp6_ws_bay_surface(map, "riku01", MP6_BAY_SHORE, 247, 79, 96);
    mp6_ws_bay_surface(map, "island02", MP6_BAY_RIDGE, 76, 49, 35);
}

static void mp6_ws_garden_path(int16_t id, BOOL right)
{
    HSF_OBJECT *o = mp6_ws_extend_locate(id, right ? "road_b" : "road_a");
    if (!o || mp6_ws_extend_find(o) || o->mesh.face->count != (right ? 10 : 7) ||
        o->mesh.vertex->count != (right ? 19 : 13)) return;
    const HSF_FACE *src = o->mesh.face->data;
    const HuVecF *v = o->mesh.vertex->data;
    const HuVec2f *st = o->mesh.st->data;
    /* At the right turn a corner of the grass lies above the last four
     * panels. Carry those same panels over the grass before continuing.
     * Neither the road nor the grass used by the game is moved. */
    int end = right ? 3 : 5, cover = right ? 4 : 0;
    HSF_FACE_INDEX ix[4], anchor[4];
    if (mp6_ws_rim_indices(o, &src[end], ix, 4) != 4 ||
        ix[0].vertex != 0 || ix[1].vertex != (right ? 9 : 6)) return;
    if (mp6_ws_rim_indices(o, &src[right ? end + cover - 1 : end], anchor, 4) != 4) return;
    MP6WSExtendEntry pending = {0};
    pending.edgeSloped = pending.edgeTiled = TRUE;
    for (int i = -cover; i < 26; ++i) {
        int face = i < 0 ? end - 1 - i : end;
        if (mp6_ws_rim_indices(o, &src[face], ix, 4) != 4) return;
        MP6WSEdge *edge = mp6_ws_rim_add(&pending, o, face, anchor[right ? 2 : 0], anchor[right ? 3 : 1]);
        if (!edge) return;
        for (int j = 0; j < 2; ++j) {
            if (i + cover) edge->sourceIndex[j].vertex = (s16)(o->mesh.vertex->count + 2 * (i + cover - 1) + j);
            float along = i < 0 ? 0.0f : (i + 1) * (right ? 104.0f : 118.0f);
            HuVecF p = v[ix[j].vertex];
            p.x += along * (right ? 0.24f : -1.0f);
            p.z += along * (right ? 1.0f : -0.66f);
            if (right) p.y += 5.0f;
            BOOL reversed = i < 0 || (i & 1);
            mp6_ws_fixed_corner(edge, j, p, st[ix[j + (reversed ? 2 : 0)].st],
                                 st[ix[j + (reversed ? 0 : 2)].st]);
        }
    }
    mp6_ws_finish_edges(id, o, &pending, MP6_WS_EXTEND_FIXED_STRIP);
}

static void mp6_ws_garden_gable(int16_t id)
{
    HSF_OBJECT *o = mp6_ws_extend_locate(id, "pink");
    if (!o || mp6_ws_extend_find(o) || o->mesh.face->count != 153 ||
        o->mesh.vertex->count != 267) return;
    /* The far end of the pink roof has only trim. Close the gable, the
     * underside of the eave and the wall with the plain siding between
     * the two windows. Keep the original facade and windows intact. */
    const HuVecF *v = o->mesh.vertex->data;
    const HSF_FACE *f = o->mesh.face->data;
    HSF_FACE_INDEX wall[4], rim[4], eave[4];
    if (mp6_ws_rim_indices(o, &f[0], wall, 4) != 4 || wall[2].vertex != 2 || wall[3].vertex != 3 ||
        mp6_ws_rim_indices(o, &f[14], rim, 4) != 4 || rim[0].vertex != 24 || rim[2].vertex != 22 ||
        mp6_ws_rim_indices(o, &f[12], eave, 4) != 4 || eave[2].vertex != 23) return;
    MP6WSExtendEntry pending = {0};
    pending.edgeTiled = pending.edgeSloped = TRUE;
    for (int face = 0; face < 3; ++face) {
        MP6WSEdge *edge = mp6_ws_rim_add(&pending, o, 0, rim[2], face ? eave[2] : rim[0]);
        if (!edge) return;
        for (int j = 0; j < 2; ++j) {
            edge->sourceIndex[j].normal = wall[j * 2].normal;
            if (face == 2) edge->sourceIndex[j].vertex = (s16)(o->mesh.vertex->count + 2 + j);
            HuVecF p = v[23];
            float u = j ? 0.345f : 0.515f;
            HuVec2f a = {u, face == 1 ? 0.70f : 0.03f};
            HuVec2f b = {u, face == 1 ? 0.86f : 0.96f};
            if (!face) {
                a = j ? (HuVec2f){0.43f, 0.03f} : (HuVec2f){0.515f, 0.96f};
                b.x = 0.345f;
            } else {
                p = v[face == 1 ? 3 : 2];
                if (!j) {
                    p.x += 0.69f * (v[22].x - v[23].x);
                    p.z += 0.69f * (v[22].z - v[23].z);
                }
            }
            mp6_ws_fixed_corner(edge, j, p, a, b);
        }
    }
    mp6_ws_finish_edges(id, o, &pending, MP6_WS_EXTEND_FIXED_STRIP);
}

void mp6_widescreen_extend_garden(int16_t id)
{
    HSF_OBJECT *o = mp6_ws_extend_locate(id, "gro_out_a");
    HSF_OBJECT *art = mp6_ws_extend_locate(id, "gro_out_h");
    if (!o || !art || mp6_ws_extend_find(o) || o->mesh.face->count != 78 ||
        o->mesh.vertex->count != 83 || o->mesh.st->count != 280 ||
        art->mesh.face->count != 16 || art->mesh.vertex->count != 25) return;
    const HSF_TRANSFORM *t = &o->mesh.base;
    const HSF_FACE *f = o->mesh.face->data;
    HSF_FACE_INDEX ix[4];
    if (t->rot.x || t->rot.y || t->rot.z || t->scale.x != 1 || t->scale.y != 1 || t->scale.z != 1 ||
        (f[44].typeSrc & HSF_FACE_MASK) != HSF_FACE_QUAD ||
        mp6_ws_rim_indices(o, &f[44], ix, 4) != 4 || ix[0].vertex != 2 || ix[1].vertex != 11) return;
    MP6WSExtendEntry *e = mp6_ws_extend_alloc();
    if (!e) return;
    memset(e, 0, sizeof(*e));
    e->modelId = id; e->hsf = Hu3DData[id].hsf; e->obj = o;
    e->mode = MP6_WS_EXTEND_SKIRT;
    e->baseVtx = o->mesh.vertex->count; e->baseSt = o->mesh.st->count;
    e->nativeMin = o->mesh.mesh.min; e->nativeMax = o->mesh.mesh.max;
    e->skirtMat = ((HSF_FACE *)art->mesh.face->data)->mat;
    if (!mp6_ws_extend_grow(id, o, MP6_WS_LAWN_SIDE * MP6_WS_LAWN_SIDE, 4, MP6_WS_LAWN_FACES,
                            mp6_ws_extend_write_faces_skirt, e)) {
        e->obj = NULL; e->hsf = NULL; return;
    }
    mp6_ws_garden_path(id, FALSE);
    mp6_ws_garden_path(id, TRUE);
    mp6_ws_garden_gable(id);
    GXInvalidateVtxCache();
}

/* Repeated face window: copies of the faces inside an authored box, laid
 * out along X at a fixed period (a crenellated wall continuing past the
 * 4:3 edge). Copies share the source's ST, normal and colour records. */
static s32 *g_mp6WsRepeatFaces;
static s32 g_mp6WsRepeatFaceCount;
static s16 *g_mp6WsRepeatMap;

static void mp6_ws_extend_repeat_apply(MP6WSExtendEntry *e, float k)
{
    HuVecF *lo = &e->obj->mesh.mesh.min, *hi = &e->obj->mesh.mesh.max;
    for (int c = 0; c < e->repeatCopies; ++c) {
        for (s32 u = 0; u < e->repeatUnique; ++u) {
            HuVecF p = e->repeatSource[k > 1.0f ? u : 0];
            if (k > 1.0f && e->repeatMtx) {
                const float *m = e->repeatMtx + 12 * c;
                HuVecF s = p;
                p.x = m[0] * s.x + m[1] * s.y + m[2] * s.z + m[3];
                p.y = m[4] * s.x + m[5] * s.y + m[6] * s.z + m[7];
                p.z = m[8] * s.x + m[9] * s.y + m[10] * s.z + m[11];
            } else if (k > 1.0f) p.x += e->repeatPeriod * (float)(c + 1);
            e->vtx[e->baseVtx + c * e->repeatUnique + u] = p;
            if (p.x < lo->x) lo->x = p.x;
            if (p.y < lo->y) lo->y = p.y;
            if (p.z < lo->z) lo->z = p.z;
            if (p.x > hi->x) hi->x = p.x;
            if (p.y > hi->y) hi->y = p.y;
            if (p.z > hi->z) hi->z = p.z;
        }
    }
}

static void mp6_ws_extend_write_faces_repeat(MP6WSExtendEntry *e, HSF_FACE *tail,
                                            const HSF_FACE *nativeFaces)
{
    for (int c = 0; c < e->repeatCopies; ++c) {
        for (s32 f = 0; f < g_mp6WsRepeatFaceCount; ++f) {
            HSF_FACE *out = &tail[c * g_mp6WsRepeatFaceCount + f];
            const HSF_FACE *source = &nativeFaces[g_mp6WsRepeatFaces[f]];
            int count = mp6_ws_terrain_corners(source);
            *out = *source;
            for (int k = 0; k < count; ++k) {
                out->index[k].vertex = (s16)(e->baseVtx + c * e->repeatUnique +
                                             g_mp6WsRepeatMap[source->index[k].vertex]);
            }
        }
    }
}

void mp6_widescreen_repeat_faces_x(int16_t modelId, const char *objName, const float boxMin[3],
                                   const float boxMax[3], float period, int copies)
{
    if (!boxMin || !boxMax || !isfinite(period) || fabsf(period) < 1.0f ||
        copies < 1 || copies > 16) return;
    HSF_OBJECT *o = mp6_ws_extend_locate(modelId, objName);
    if (!o) return;
    for (s16 i = 0; i < g_mp6WsExtendNum; i++) {
        MP6WSExtendEntry *e = &g_mp6WsExtend[i];
        if (e->obj == o && e->mode == MP6_WS_EXTEND_REPEAT_X && e->repeatPeriod == period &&
            mp6_ws_model_live(e->modelId, e->hsf)) {
            mp6_ws_extend_apply(e, mp6_widescreen_scale_factor());
            return;
        }
    }
    HuVecF *v = o->mesh.vertex->data;
    HSF_FACE *faces = o->mesh.face->data;
    s32 vertexCount = o->mesh.vertex->count;
    u32 mallocNo = Hu3DData[modelId].mallocNo;
    s32 *picked = HuMemDirectMallocNum(HEAP_MODEL, o->mesh.face->count * sizeof(s32), mallocNo);
    s16 *map = HuMemDirectMallocNum(HEAP_MODEL, vertexCount * sizeof(s16), mallocNo);
    if (picked == NULL || map == NULL) {
        if (picked) HuMemDirectFree(picked);
        if (map) HuMemDirectFree(map);
        return;
    }
    for (s32 i = 0; i < vertexCount; ++i) map[i] = -1;
    s32 faceCount = 0, unique = 0;
    for (s32 f = 0; f < o->mesh.face->count; ++f) {
        int count = mp6_ws_terrain_corners(&faces[f]);
        BOOL inside = count >= 3;
        for (int c = 0; c < count && inside; ++c) {
            s16 id = faces[f].index[c].vertex;
            if (id < 0 || id >= vertexCount) { inside = FALSE; break; }
            HuVecF p = v[id];
            inside = p.x >= boxMin[0] - 0.05f && p.x <= boxMax[0] + 0.05f &&
                     p.y >= boxMin[1] - 0.05f && p.y <= boxMax[1] + 0.05f &&
                     p.z >= boxMin[2] - 0.05f && p.z <= boxMax[2] + 0.05f;
        }
        if (!inside) continue;
        picked[faceCount++] = f;
        for (int c = 0; c < count; ++c) {
            s16 id = faces[f].index[c].vertex;
            if (map[id] < 0) map[id] = (s16)unique++;
        }
    }
    MP6WSExtendEntry *e = NULL;
    HuVecF *source = NULL;
    if (faceCount == 0 || vertexCount + unique * copies > 32767 ||
        (source = HuMemDirectMallocNum(HEAP_MODEL, unique * sizeof(HuVecF), mallocNo)) == NULL ||
        (e = mp6_ws_extend_alloc()) == NULL) {
        if (faceCount == 0) mp6_ws_extend_refuse(objName, "repeat: no faces inside the box");
        if (source) HuMemDirectFree(source);
        HuMemDirectFree(picked);
        HuMemDirectFree(map);
        return;
    }
    for (s32 i = 0; i < vertexCount; ++i) {
        if (map[i] >= 0) source[map[i]] = v[i];
    }
    MP6WSExtendEntry pending = {0};
    pending.modelId = modelId; pending.hsf = Hu3DData[modelId].hsf; pending.obj = o;
    pending.mode = MP6_WS_EXTEND_REPEAT_X;
    pending.baseVtx = vertexCount; pending.baseSt = o->mesh.st->count;
    pending.nativeMin = o->mesh.mesh.min; pending.nativeMax = o->mesh.mesh.max;
    pending.repeatSource = source;
    pending.repeatUnique = unique;
    pending.repeatPeriod = period;
    pending.repeatCopies = (s16)copies;
    *e = pending;
    g_mp6WsRepeatFaces = picked;
    g_mp6WsRepeatFaceCount = faceCount;
    g_mp6WsRepeatMap = map;
    BOOL grown = mp6_ws_extend_grow(modelId, o, unique * copies, 0, faceCount * copies,
                                    mp6_ws_extend_write_faces_repeat, e);
    g_mp6WsRepeatFaces = NULL;
    g_mp6WsRepeatMap = NULL;
    HuMemDirectFree(picked);
    HuMemDirectFree(map);
    if (!grown) {
        HuMemDirectFree(source);
        e->obj = NULL; e->hsf = NULL; return;
    }
    /* Another extension already on this object keeps working on the new
     * buffers: its own appended range is unchanged, only the arrays moved. */
    for (s16 i = 0; i < g_mp6WsExtendNum; i++) {
        MP6WSExtendEntry *other = &g_mp6WsExtend[i];
        if (other != e && other->obj == o && mp6_ws_model_live(other->modelId, other->hsf)) {
            other->vtx = o->mesh.vertex->data;
            other->st = o->mesh.st->data;
        }
    }
    e->vtx = o->mesh.vertex->data; e->st = o->mesh.st->data;
    mp6_ws_extend_repeat_apply(e, mp6_widescreen_scale_factor());
    GXInvalidateVtxCache();
}

void mp6_widescreen_repeat_faces_affine(int16_t modelId, const char *objName, const float boxMin[3],
                                        const float boxMax[3], const float (*mtx)[3][4], int copies)
{
    if (!boxMin || !boxMax || !mtx || copies < 1 || copies > 16) return;
    for (int c = 0; c < copies; ++c) {
        for (int r = 0; r < 3; ++r) {
            for (int col = 0; col < 4; ++col) {
                if (!isfinite(mtx[c][r][col])) return;
            }
        }
    }
    HSF_OBJECT *o = mp6_ws_extend_locate(modelId, objName);
    if (!o) return;
    for (s16 i = 0; i < g_mp6WsExtendNum; i++) {
        MP6WSExtendEntry *e = &g_mp6WsExtend[i];
        if (e->obj == o && e->mode == MP6_WS_EXTEND_REPEAT_X && e->repeatMtx &&
            e->repeatCopies == copies && memcmp(e->repeatMtx, mtx, sizeof(float) * 12 * copies) == 0 &&
            mp6_ws_model_live(e->modelId, e->hsf)) {
            mp6_ws_extend_apply(e, mp6_widescreen_scale_factor());
            return;
        }
    }
    HuVecF *v = o->mesh.vertex->data;
    HSF_FACE *faces = o->mesh.face->data;
    s32 vertexCount = o->mesh.vertex->count;
    u32 mallocNo = Hu3DData[modelId].mallocNo;
    s32 *picked = HuMemDirectMallocNum(HEAP_MODEL, o->mesh.face->count * sizeof(s32), mallocNo);
    s16 *map = HuMemDirectMallocNum(HEAP_MODEL, vertexCount * sizeof(s16), mallocNo);
    if (picked == NULL || map == NULL) {
        if (picked) HuMemDirectFree(picked);
        if (map) HuMemDirectFree(map);
        return;
    }
    for (s32 i = 0; i < vertexCount; ++i) map[i] = -1;
    s32 faceCount = 0, unique = 0;
    for (s32 f = 0; f < o->mesh.face->count; ++f) {
        int count = mp6_ws_terrain_corners(&faces[f]);
        BOOL inside = count >= 3;
        for (int c = 0; c < count && inside; ++c) {
            s16 id = faces[f].index[c].vertex;
            if (id < 0 || id >= vertexCount) { inside = FALSE; break; }
            HuVecF p = v[id];
            inside = p.x >= boxMin[0] - 0.05f && p.x <= boxMax[0] + 0.05f &&
                     p.y >= boxMin[1] - 0.05f && p.y <= boxMax[1] + 0.05f &&
                     p.z >= boxMin[2] - 0.05f && p.z <= boxMax[2] + 0.05f;
        }
        if (!inside) continue;
        picked[faceCount++] = f;
        for (int c = 0; c < count; ++c) {
            s16 id = faces[f].index[c].vertex;
            if (map[id] < 0) map[id] = (s16)unique++;
        }
    }
    MP6WSExtendEntry *e = NULL;
    HuVecF *source = NULL;
    float *matrices = NULL;
    if (faceCount == 0 || vertexCount + unique * copies > 32767 ||
        (source = HuMemDirectMallocNum(HEAP_MODEL, unique * sizeof(HuVecF), mallocNo)) == NULL ||
        (matrices = HuMemDirectMallocNum(HEAP_MODEL, sizeof(float) * 12 * copies, mallocNo)) == NULL ||
        (e = mp6_ws_extend_alloc()) == NULL) {
        if (faceCount == 0) mp6_ws_extend_refuse(objName, "repeat affine: no faces inside the box");
        if (source) HuMemDirectFree(source);
        if (matrices) HuMemDirectFree(matrices);
        HuMemDirectFree(picked);
        HuMemDirectFree(map);
        return;
    }
    for (s32 i = 0; i < vertexCount; ++i) {
        if (map[i] >= 0) source[map[i]] = v[i];
    }
    memcpy(matrices, mtx, sizeof(float) * 12 * copies);
    MP6WSExtendEntry pending = {0};
    pending.modelId = modelId; pending.hsf = Hu3DData[modelId].hsf; pending.obj = o;
    pending.mode = MP6_WS_EXTEND_REPEAT_X;
    pending.baseVtx = vertexCount; pending.baseSt = o->mesh.st ? o->mesh.st->count : 0;
    pending.nativeMin = o->mesh.mesh.min; pending.nativeMax = o->mesh.mesh.max;
    pending.repeatSource = source;
    pending.repeatUnique = unique;
    pending.repeatPeriod = 0.0f;
    pending.repeatCopies = (s16)copies;
    pending.repeatMtx = matrices;
    *e = pending;
    g_mp6WsRepeatFaces = picked;
    g_mp6WsRepeatFaceCount = faceCount;
    g_mp6WsRepeatMap = map;
    BOOL grown = mp6_ws_extend_grow(modelId, o, unique * copies, 0, faceCount * copies,
                                    mp6_ws_extend_write_faces_repeat, e);
    g_mp6WsRepeatFaces = NULL;
    g_mp6WsRepeatMap = NULL;
    HuMemDirectFree(picked);
    HuMemDirectFree(map);
    if (!grown) {
        HuMemDirectFree(source);
        HuMemDirectFree(matrices);
        e->obj = NULL; e->hsf = NULL; return;
    }
    for (s16 i = 0; i < g_mp6WsExtendNum; i++) {
        MP6WSExtendEntry *other = &g_mp6WsExtend[i];
        if (other != e && other->obj == o && mp6_ws_model_live(other->modelId, other->hsf)) {
            other->vtx = o->mesh.vertex->data;
            other->st = o->mesh.st ? o->mesh.st->data : NULL;
        }
    }
    e->vtx = o->mesh.vertex->data; e->st = o->mesh.st ? o->mesh.st->data : NULL;
    mp6_ws_extend_repeat_apply(e, mp6_widescreen_scale_factor());
    GXInvalidateVtxCache();
}

void mp6_widescreen_reapply(void)
{
    static float previousScale = -1.0f;
    float k;
    s16 i;

    mp6_widescreen_camera_reapply();
    mp6_widescreen_motion_reapply();

    k = mp6_widescreen_scale_factor();
    /* Native registrations already applied their exact baselines. Do no
     * repeated geometry work while off, but restore once when leaving wide. */
    if (k == 1.0f && previousScale == 1.0f) return;
    previousScale = k;

    for (i = 0; i < g_mp6WsFloorDupNum; ++i) {
        MP6WSFloorDupEntry *e = &g_mp6WsFloorDup[i];
        if (!mp6_ws_model_live(e->dupModelId, e->dupHsf)) continue;
        if (k > 1.0f) Hu3DModelAttrReset(e->dupModelId, HU3D_ATTR_DISPOFF);
        else Hu3DModelAttrSet(e->dupModelId, HU3D_ATTR_DISPOFF);
    }

    for (i = 0; i < g_mp6WsModelNum; i++) {
        MP6WSModelEntry *e = &g_mp6WsModels[i];
        if (!mp6_ws_model_live(e->modelId, e->hsf)) {
            continue; /* dead / reused modelId slot -- never resurrect */
        }
        mp6_ws_apply_model_from_native(e, k);
    }

    mp6_ws_repeat_reapply_all(k);
    mp6_ws_selective_reapply_all(k);
    mp6_ws_border_reapply_all(k);
    mp6_ws_split_reapply_all(k);
    mp6_ws_reposition_reapply_all(k);
    mp6_ws_extend_reapply_all(k); /* tile/mirror/ring companions */
    mp6_ws_outer_x_reapply_all(k);
}

void mp6_widescreen_forget_model(int16_t modelId)
{
    s16 i;
    mp6_widescreen_tile_forget(modelId);
    mp6_widescreen_motion_forget(modelId);
    mp6_widescreen_native_fade(modelId, 0, 0.0f);
    /* Never touch the arena arrays here: links can still share them, and
     * Hu3DModelKill owns their lifetime. Only these native snapshots use
     * malloc. Invalidation must happen even when widescreen is now off. */
    for (i = 0; i < g_mp6WsModelNum; ++i) {
        if (g_mp6WsModels[i].modelId == modelId) {
            g_mp6WsModels[i].hsf = NULL;
        }
    }
    for (i = 0; i < g_mp6WsRepeatNum; ++i) {
        MP6WSRepeatEntry *e = &g_mp6WsRepeat[i];
        if (e->modelId == modelId) {
            free(e->native);
            e->native = NULL;
            e->hsf = NULL;
            e->ptr = NULL;
        }
    }
    for (i = 0; i < g_mp6WsSelectiveNum; ++i) {
        MP6WSSelectiveEntry *e = &g_mp6WsSelective[i];
        if (e->modelId == modelId) {
            free(e->native);
            e->native = NULL;
            e->hsf = NULL;
            e->ptr = NULL;
        }
    }
    for (i = 0; i < g_mp6WsBorderNum; ++i) {
        MP6WSBorderEntry *e = &g_mp6WsBorder[i];
        if (e->modelId == modelId) {
            free(e->native);
            e->native = NULL;
            e->hsf = NULL;
            e->ptr = NULL;
        }
    }
    for (i = 0; i < g_mp6WsSplitNum; ++i) {
        MP6WSSplitEntry *e = &g_mp6WsSplit[i];
        if (e->modelId == modelId) {
            free(e->native);
            e->native = NULL;
            e->hsf = NULL;
            e->ptr = NULL;
        }
    }
    for (i = 0; i < g_mp6WsRepositionNum; ++i) {
        if (g_mp6WsReposition[i].modelId == modelId) {
            g_mp6WsReposition[i].hsf = NULL;
            g_mp6WsReposition[i].obj = NULL;
        }
    }
    for (i = 0; i < g_mp6WsExtendNum; ++i) {
        if (g_mp6WsExtend[i].modelId == modelId) {
            g_mp6WsExtend[i].hsf = NULL;
            g_mp6WsExtend[i].obj = NULL;
        }
    }
    for (i = 0; i < MP6_WS_MIRROR_MESH_MAX; ++i) {
        if (g_mp6WsMirrored[i].modelId == modelId) {
            g_mp6WsMirrored[i].hsf = NULL;
            g_mp6WsMirrored[i].obj = NULL;
        }
    }
    for (i = 0; i < g_mp6WsOuterXNum; ++i) {
        if (g_mp6WsOuterX[i].modelId == modelId) {
            g_mp6WsOuterX[i].hsf = NULL;
            g_mp6WsOuterX[i].obj = NULL;
        }
    }
    for (i = 0; i < g_mp6WsFloorDupNum; ++i) {
        if (g_mp6WsFloorDup[i].dupModelId == modelId) {
            g_mp6WsFloorDup[i].dupHsf = NULL;
        }
    }
}


/* ---- Savestates ----
 * Each registry entry is half game state (arena pointers, model ids, cached
 * native bbox and centre: restored with the image) and half host state (the
 * malloc'd native vertex snapshot). This TU is therefore not carved out. */
/* The native snapshots travel in the state file: the restored arena holds
 * already-widened vertices, so re-snapshotting would widen twice. Capture
 * serializes every snapshot, the pre-restore step frees this process's own,
 * and they are rebuilt from the blob after the image restore.
 * Blob (little-endian u32): [entryCount], then per entry [registryId]
 * [slotIndex][floatCount][floatCount * f32]. Registry ids: 0 repeat,
 * 1 selective, 2 border, 3 split. */

static uint32_t mp6_ws_entry_float_count(int registry, int slot)
{
    switch (registry) {
    case 0: return (uint32_t)g_mp6WsRepeat[slot].count * (uint32_t)g_mp6WsRepeat[slot].stride;
    case 1: return (uint32_t)g_mp6WsSelective[slot].count * 3u;
    case 2: return (uint32_t)g_mp6WsBorder[slot].count * 3u;
    case 3: return (uint32_t)g_mp6WsSplit[slot].count * 3u;
    default: return 0;
    }
}

static float *mp6_ws_entry_native(int registry, int slot)
{
    switch (registry) {
    case 0: return g_mp6WsRepeat[slot].native;
    case 1: return (float *)g_mp6WsSelective[slot].native;
    case 2: return (float *)g_mp6WsBorder[slot].native;
    case 3: return (float *)g_mp6WsSplit[slot].native;
    default: return NULL;
    }
}

static void mp6_ws_entry_set_native(int registry, int slot, float *p)
{
    switch (registry) {
    case 0: g_mp6WsRepeat[slot].native = p; break;
    case 1: g_mp6WsSelective[slot].native = (void *)p; break;
    case 2: g_mp6WsBorder[slot].native = (void *)p; break;
    case 3: g_mp6WsSplit[slot].native = (void *)p; break;
    default: break;
    }
}

static int mp6_ws_registry_num(int registry)
{
    switch (registry) {
    case 0: return g_mp6WsRepeatNum;
    case 1: return g_mp6WsSelectiveNum;
    case 2: return g_mp6WsBorderNum;
    case 3: return g_mp6WsSplitNum;
    default: return 0;
    }
}

size_t mp6_widescreen_savestate_blob_size(void)
{
    size_t total = sizeof(uint32_t);
    int r, i;
    for (r = 0; r < 4; r++) {
        for (i = 0; i < mp6_ws_registry_num(r); i++) {
            if (mp6_ws_entry_native(r, i) != NULL &&
                mp6_ws_entry_float_count(r, i) != 0) {
                total += 3 * sizeof(uint32_t) + (size_t)mp6_ws_entry_float_count(r, i) * sizeof(float);
            }
        }
    }
    return total;
}

void mp6_widescreen_savestate_blob_write(void *buf)
{
    unsigned char *p = (unsigned char *)buf;
    uint32_t n = 0;
    int r, i;
    unsigned char *countAt = p;
    p += sizeof(uint32_t);
    for (r = 0; r < 4; r++) {
        for (i = 0; i < mp6_ws_registry_num(r); i++) {
            float *nat = mp6_ws_entry_native(r, i);
            uint32_t fc = mp6_ws_entry_float_count(r, i);
            uint32_t hdr3[3];
            if (nat == NULL || fc == 0) {
                continue;
            }
            hdr3[0] = (uint32_t)r;
            hdr3[1] = (uint32_t)i;
            hdr3[2] = fc;
            memcpy(p, hdr3, sizeof(hdr3));
            p += sizeof(hdr3);
            memcpy(p, nat, (size_t)fc * sizeof(float));
            p += (size_t)fc * sizeof(float);
            n++;
        }
    }
    memcpy(countAt, &n, sizeof(n));
}

void mp6_widescreen_savestate_prerestore(void)
{
    /* Free THIS process's own snapshots before the image restore overwrites
     * the registry entries with the capturing process's pointers -- without
     * this, every load leaks the live scene's full snapshot set (S5), and a
     * long repro-grinding session walks into the RSS watchdog. */
    int r, i;
    for (r = 0; r < 4; r++) {
        for (i = 0; i < mp6_ws_registry_num(r); i++) {
            float *nat = mp6_ws_entry_native(r, i);
            free(nat);
            mp6_ws_entry_set_native(r, i, NULL);
        }
    }
}

int mp6_widescreen_savestate_validate_natives(const void *blob, size_t blobSize)
{
    static const uint32_t maxSlots[4] = {
        MP6_WS_REPEAT_MAX, MP6_WS_SELECTIVE_MAX, MP6_WS_BORDER_MAX, MP6_WS_SPLIT_MAX
    };
    unsigned char seen[4][MP6_WS_REPEAT_MAX] = {{0}};
    const unsigned char *bytes = (const unsigned char *)blob;
    size_t off = 0;
    uint32_t n, k;

    if (blob == NULL || blobSize < sizeof(uint32_t)) return 0;
    memcpy(&n, bytes, sizeof(n));
    off = sizeof(n);
    if (n > MP6_WS_REPEAT_MAX + MP6_WS_SELECTIVE_MAX +
            MP6_WS_BORDER_MAX + MP6_WS_SPLIT_MAX) return 0;
    for (k = 0; k < n; k++) {
        uint32_t hdr3[3];
        size_t floatBytes;
        if (off > blobSize || sizeof(hdr3) > blobSize - off) return 0;
        memcpy(hdr3, bytes + off, sizeof(hdr3));
        off += sizeof(hdr3);
        if (hdr3[0] >= 4 || hdr3[1] >= maxSlots[hdr3[0]] || hdr3[2] == 0 ||
            seen[hdr3[0]][hdr3[1]]) return 0;
        seen[hdr3[0]][hdr3[1]] = 1;
        if ((size_t)hdr3[2] > (blobSize - off) / sizeof(float)) return 0;
        floatBytes = (size_t)hdr3[2] * sizeof(float);
        off += floatBytes;
    }
    return off == blobSize;
}

void mp6_widescreen_savestate_apply_natives(const void *blob, size_t blobSize)
{
    const unsigned char *p;
    uint32_t n, k;

    /* The image restore just installed the CAPTURING process's native
     * pointers into every entry -- they are foreign heap addresses and must
     * not survive regardless of what the blob contains. Null them all
     * first, so an entry the blob does not cover (or fails validation)
     * degrades to the apply early-out (frozen, not corrupt). */
    {
        int r, i;
        for (r = 0; r < 4; r++) {
            for (i = 0; i < mp6_ws_registry_num(r); i++) {
                mp6_ws_entry_set_native(r, i, NULL);
            }
        }
    }

    if (blob == NULL || blobSize < sizeof(uint32_t)) {
        return;
    }
    if (!mp6_widescreen_savestate_validate_natives(blob, blobSize)) {
        fprintf(stderr, "[SAVESTATE] malformed widescreen snapshot blob -- all entries left disabled\n");
        return;
    }
    p = (const unsigned char *)blob; /* validated above: every read below is in bounds */
    memcpy(&n, p, sizeof(n));
    p += sizeof(n);
    for (k = 0; k < n; k++) {
        uint32_t hdr3[3];
        uint32_t fc, expect;
        float *fresh;
        memcpy(hdr3, p, sizeof(hdr3));
        p += sizeof(hdr3);
        fc = hdr3[2];
        if (hdr3[0] >= 4 || (int)hdr3[1] >= mp6_ws_registry_num((int)hdr3[0])) {
            p += (size_t)fc * sizeof(float);
            continue; /* registry slot the restored image does not have -- skip */
        }
        /* The restored entry's own counts are the source of truth for how
         * big its native snapshot must be -- a mismatch means the blob and
         * the image disagree, and installing it would read/write out of
         * bounds in the per-frame apply. */
        expect = mp6_ws_entry_float_count((int)hdr3[0], (int)hdr3[1]);
        if (fc != expect || fc == 0) {
            fprintf(stderr, "[SAVESTATE] widescreen blob entry %u size mismatch (%u vs %u) -- skipped\n",
                    k, fc, expect);
            p += (size_t)fc * sizeof(float);
            continue;
        }
        fresh = (float *)malloc((size_t)fc * sizeof(float));
        if (fresh == NULL) {
            p += (size_t)fc * sizeof(float);
            continue; /* entry stays NULL -> apply early-out, frozen not corrupt */
        }
        memcpy(fresh, p, (size_t)fc * sizeof(float));
        p += (size_t)fc * sizeof(float);
        mp6_ws_entry_set_native((int)hdr3[0], (int)hdr3[1], fresh);
    }
}

/* Query the data uploaded by the native renderer. In-place edits and
 * animated geometry require live arrays. For a static rim, compare the
 * scale actually applied to its vertices, even during a window resize. */
float mp6_widescreen_array_scale(const HSF_DATA *hsf, const HSF_OBJECT *object)
{
    s16 i;
    float scale = 0;
    if (hsf == NULL) return 0;
#define MP6_WS_EDITED_IN(arr, num)                                                   \
    for (i = 0; i < (num); i++) {                                                    \
        if ((arr)[i].hsf == hsf && mp6_ws_model_live((arr)[i].modelId, (arr)[i].hsf)) \
            return -1;                                                                \
    }
    MP6_WS_EDITED_IN(g_mp6WsModels, g_mp6WsModelNum)
    MP6_WS_EDITED_IN(g_mp6WsRepeat, g_mp6WsRepeatNum)
    MP6_WS_EDITED_IN(g_mp6WsSelective, g_mp6WsSelectiveNum)
    MP6_WS_EDITED_IN(g_mp6WsReposition, g_mp6WsRepositionNum)
    MP6_WS_EDITED_IN(g_mp6WsBorder, g_mp6WsBorderNum)
    MP6_WS_EDITED_IN(g_mp6WsSplit, g_mp6WsSplitNum)
    for (i = 0; i < g_mp6WsExtendNum; ++i) {
        const MP6WSExtendEntry *e = &g_mp6WsExtend[i];
        if (e->hsf != hsf || !mp6_ws_model_live(e->modelId, hsf)) continue;
        if (!mp6_ws_fixed_rim(e) || !e->rimApplied) return -1;
        /* Growth gives the rim private arrays. Unrelated meshes in the
         * same model have no resize dependency. */
        if (object == e->obj || (object->mesh.vertex && object->mesh.vertex->data == e->vtx) ||
            (e->st && object->mesh.st && object->mesh.st->data == e->st))
            scale = e->lastRimScale;
    }
    MP6_WS_EDITED_IN(g_mp6WsOuterX, g_mp6WsOuterXNum)
    MP6_WS_EDITED_IN(g_mp6WsMirrored, MP6_WS_MIRROR_MESH_MAX)
#undef MP6_WS_EDITED_IN
    for (i = 0; i < g_mp6WsFloorDupNum; i++) {
        if (g_mp6WsFloorDup[i].dupHsf == hsf && mp6_ws_model_live(g_mp6WsFloorDup[i].dupModelId, hsf)) return -1;
    }
    return scale;
}
