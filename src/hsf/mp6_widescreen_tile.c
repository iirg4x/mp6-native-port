/* Scene-owned horizontal repeats for authored, two-tile parallax strips.
 * Links share geometry/textures, but own their pose/material state. Only the
 * newly exposed margins draw companions; native artwork and motion stay intact.
 */
#include "game/hu3d.h"
#include "mp6_diag.h"
#include "mp6_freecam.h"
#include "mp6_fi_model.h"
#include "mp6_grounding.h"
#include "mp6_unlocked_fps.h"
#include "mp6_widescreen.h"
#include <float.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#define TILE_LAYERS 8
#define TILE_NEIGHBORS 16
#define TILE_MESH_BOUNDS 64
#define RIGID_MODEL_CACHES 64

#if defined(_WIN32) && !defined(MP6_HEADLESS_BUILD)
extern void GX2CertifyPositionBounds(const float minimum[3], const float maximum[3], uint32_t vertexCount);
#endif

typedef struct {
    float min[3];
    float max[3];
} TileBounds;

typedef struct {
    const HSF_BUFFER *buffer;
    const void *vertices;
    int count;
    TileBounds box;
    float radius;
} TileMeshBounds;

typedef struct {
    TileBounds bounds;
    float motionPad;
    uint8_t drawCount;
    uint8_t previousCount;
} TileObjectGroup;

typedef struct {
    HSF_DATA *hsf;
    int16_t owner;
    int16_t links[TILE_NEIGHBORS * 2];
    int count;
    float period;
    float nativeHalfView;
    float centerX;
    int mirror;
    int cull;
    int activeCopies;
    TileMeshBounds meshes[TILE_MESH_BOUNDS];
    TileObjectGroup groups[TILE_MESH_BOUNDS];
    TileBounds viewBounds;
    Mtx inverseView;
    Mtx lastCamera;
    float lastProjection[7];
    float motionPad;
    long tick;
    int camera;
    int valid;
    int interp;
} TileLayer;

static TileLayer layers[TILE_LAYERS];
static uint8_t cullLayer[HU3D_MODEL_MAX];
#if defined(_WIN32) && !defined(MP6_HEADLESS_BUILD)
typedef struct {
    long tick;
    Mtx view;
    int repeated;
} RigidMeshPose;

typedef struct {
    const HSF_DATA *hsf;
    TileMeshBounds meshes[TILE_MESH_BOUNDS];
    RigidMeshPose poses[TILE_MESH_BOUNDS];
    Mtx cameraView;
    float projection[7];
    long tick;
    uint32_t generation;
    int positionBounds;
    int materialBounds;
    int raster;
    int rtImmutable;
    int camera;
    int cameraStable;
    int singleView;
} RigidModelBounds;

static RigidModelBounds rigidBounds[RIGID_MODEL_CACHES];
static uint64_t rigidRtEpoch = 1;
static uint8_t rigidModelCache[HU3D_MODEL_MAX];
#endif
#ifndef MP6_HEADLESS_BUILD
static TileLayer *drawLayer;
HU3D_MODEL *mp6_widescreen_tile_draw_model;
static int drawOutside;
static uint64_t outsideGroups;

extern long mp6_tick_count;

static int rigid(const HU3D_MODEL *model)
{
    return model->hsf && !(model->attr & (HU3D_ATTR_HOOKFUNC | HU3D_ATTR_HOOK |
        HU3D_ATTR_PARTICLE | HU3D_ATTR_CLUSTER_ON | HU3D_ATTR_REFLECT_MODEL |
        HU3D_ATTR_SHADOW)) && !model->matHook && !model->hsf->cenvNum &&
        !model->hsf->clusterNum && !model->hsf->shapeNum &&
        model->motIdShift == -1 && model->motIdOvl == -1 && model->motIdShape == -1;
}

static int object_index(const HU3D_MODEL *model, const HSF_OBJECT *object)
{
    const uintptr_t base = (uintptr_t)model->hsf->object;
    const uintptr_t address = (uintptr_t)object;
    if (!base || address < base) return -1;
    const uintptr_t offset = address - base;
    if (offset % sizeof(*object)) return -1;
    const uintptr_t index = offset / sizeof(*object);
    return index < (unsigned)model->hsf->objectNum && index < TILE_MESH_BOUNDS ? (int)index : -1;
}

static void bounds_reset(TileBounds *bounds)
{
    for (int axis = 0; axis < 3; ++axis) {
        bounds->min[axis] = FLT_MAX;
        bounds->max[axis] = -FLT_MAX;
    }
}

static void bounds_add(TileBounds *bounds, const float point[3])
{
    for (int axis = 0; axis < 3; ++axis) {
        bounds->min[axis] = fminf(bounds->min[axis], point[axis]);
        bounds->max[axis] = fmaxf(bounds->max[axis], point[axis]);
    }
}

static TileBounds bounds_transform(const TileBounds *box, const float view[3][4])
{
    TileBounds out;
    for (int row = 0; row < 3; ++row) {
        float lo = view[row][3], hi = lo;
        for (int col = 0; col < 3; ++col) {
            const float a = view[row][col] * box->min[col];
            const float b = view[row][col] * box->max[col];
            lo += fminf(a, b);
            hi += fmaxf(a, b);
        }
        out.min[row] = lo;
        out.max[row] = hi;
    }
    return out;
}

static const TileMeshBounds *mesh_bounds(TileMeshBounds meshes[], int index, const HSF_BUFFER *buffer)
{
    if (index < 0 || !buffer || !buffer->data || buffer->count <= 0) return NULL;
    TileMeshBounds *entry = &meshes[index];
    if (entry->buffer) {
        return entry->buffer == buffer && entry->vertices == buffer->data &&
               entry->count == buffer->count ? entry : NULL;
    }
    const HuVecF *vertices = buffer->data;
    entry->buffer = buffer;
    entry->vertices = vertices;
    bounds_reset(&entry->box);
    for (int i = 0; i < buffer->count; ++i) {
        const float pos[3] = {vertices[i].x, vertices[i].y, vertices[i].z};
        if (!isfinite(pos[0]) || !isfinite(pos[1]) || !isfinite(pos[2])) return NULL;
        bounds_add(&entry->box, pos);
    }
    float r2 = 0.0f;
    for (int axis = 0; axis < 3; ++axis) {
        const float extent = fmaxf(fabsf(entry->box.min[axis]), fabsf(entry->box.max[axis]));
        r2 += extent * extent;
    }
    entry->radius = sqrtf(r2);
    entry->count = buffer->count;
    return entry;
}

/* GX's applied perspective already includes the widescreen projection.
 * Expand the full viewport by two native pixels and leave any scissor
 * restriction to GX. Use signed half spaces, including points behind W=0. */
static int outside_view(const TileBounds *box, const float p[7], float pad)
{
    if (p[0] != GX_PERSPECTIVE || !(p[1] > 0.0f && p[3] > 0.0f)) return 0;
    for (int axis = 0; axis < 2; ++axis) {
        const float scale = p[axis * 2 + 1], offset = p[axis * 2 + 2];
        for (int side = -1; side <= 1; side += 2) {
            const float x = side * scale;
            const float z = 1.009f + side * offset;
            const float distance = x * (side > 0 ? box->min[axis] : box->max[axis]) +
                                   z * (z > 0.0f ? box->min[2] : box->max[2]);
            if (distance > pad * hypotf(x, z)) return 1;
        }
    }
    return 0;
}

static int same_pose(const HU3D_MODEL *owner, const HU3D_MODEL *copy)
{
    const HSF_DATA *a = owner->hsf, *b = copy->hsf;
    if (!a->object || !b->object || a->objectNum != b->objectNum ||
        a->objectNum <= 0) return 0;
    for (int i = 0; i < a->objectNum; ++i) {
        const HSF_OBJECT *one = &a->object[i], *other = &b->object[i];
        /* objCall's rigid hierarchy nodes are types 0 through 6. Their
         * common mesh record holds the transforms, including replica nodes. */
        if (one->type > 6 || one->type != other->type || one->flags != other->flags ||
            (one->type == HSF_OBJ_MESH && one->mesh.vertex != other->mesh.vertex)) return 0;
        const HSF_TRANSFORM *t1 = owner->motId < 0 ? &one->mesh.base : &one->mesh.curr;
        const HSF_TRANSFORM *t2 = copy->motId < 0 ? &other->mesh.base : &other->mesh.curr;
        if (memcmp(t1, t2, sizeof(*t1)) != 0) return 0;
    }
    return 1;
}

/* The copy is an isometry of the collected, evaluated source geometry.
 * The bounds from separate replica occurrences must stay grouped: removing
 * just one would change the ambiguity of its sibling's FI object key. */
int mp6_widescreen_tile_draw_begin(HU3D_MODEL *model, Mtx view, int camera)
{
    const int id = (int)(model - Hu3DData);
    if ((unsigned)id >= HU3D_MODEL_MAX || !cullLayer[id]) return 0;
    TileLayer *layer = &layers[cullLayer[id] - 1];
    /* The legacy cull bit would allow shared source occurrences to be skipped
     * independently in the two placements, invalidating their FI census. */
    if (!layer->activeCopies || !rigid(model) || (model->attr & (1u << 14)) ||
        (unsigned)camera >= HU3D_CAM_MAX ||
        model->cameraBit != (1u << camera) || mp6_freecam_enabled()) return 0;
    float projection[7];
    GXGetProjectionv(projection);
    if (id == layer->owner) {
        if (model->hsf != layer->hsf || model->hsf->objectNum <= 0 ||
            model->hsf->objectNum > TILE_MESH_BOUNDS) return 0;
        layer->interp = mp6_unlocked_fps_enabled() && mp6_tick_interpolation_possible();
        /* A camera/projection transition uses the full authored streams. */
        const int steady = layer->tick == mp6_tick_count - 1 && layer->camera == camera &&
            memcmp(layer->lastCamera, Hu3DCameraMtx, sizeof(Mtx)) == 0 &&
            memcmp(layer->lastProjection, projection, sizeof(projection)) == 0;
        memcpy(layer->lastCamera, Hu3DCameraMtx, sizeof(Mtx));
        memcpy(layer->lastProjection, projection, sizeof(projection));
        layer->tick = mp6_tick_count;
        layer->camera = camera;
        layer->valid = 0;
        for (int i = 0; i < model->hsf->objectNum; ++i) {
            TileObjectGroup *group = &layer->groups[i];
            group->previousCount = steady ? group->drawCount : 0;
            group->drawCount = 0;
            group->motionPad = 0.0f;
        }
        if ((layer->interp && !steady) || !PSMTXInverse(view, layer->inverseView)) return 0;
        bounds_reset(&layer->viewBounds);
        layer->motionPad = 0.0f;
        layer->valid = 1;
    } else {
        const HU3D_MODEL *owner = &Hu3DData[layer->owner];
        if (!layer->valid || layer->viewBounds.min[0] > layer->viewBounds.max[0] ||
            layer->tick != mp6_tick_count || layer->camera != camera ||
            model->hsfLink != layer->hsf || model->linkMdlId != layer->owner ||
            model->motId != owner->motId || model->motWork.time != owner->motWork.time ||
            memcmp(layer->lastProjection, projection, sizeof(projection)) != 0) return 0;
        Mtx relative;
        PSMTXConcat(view, layer->inverseView, relative);
        for (int row = 0; row < 3; ++row) {
            for (int col = 0; col <= row; ++col) {
                float dot = 0.0f;
                for (int k = 0; k < 3; ++k) dot += relative[row][k] * relative[col][k];
                if (!(fabsf(dot - (row == col)) < 0.001f)) return 0;
            }
        }
        const TileBounds bounds = bounds_transform(&layer->viewBounds, relative);
        const int whole = outside_view(&bounds, projection, layer->motionPad * 1.002f + 2.0f);
        for (int i = 0; !whole && i < model->hsf->objectNum; ++i) {
            const TileObjectGroup *group = &layer->groups[i];
            if (!group->drawCount) continue;
            /* Both occurrences have the same visible FI key. Their original
             * stream is therefore unpaired, including on the first tick a
             * culled group is drawn again. The stationary camera fallback
             * leaves those matrices at the real-tick pose. */
            const int duplicate = group->drawCount >= 2 && group->previousCount >= 2;
            const float groupPad = duplicate ? 2.0f : group->motionPad * 1.002f + 2.0f;
            const TileBounds groupBounds = bounds_transform(&group->bounds, relative);
            if (outside_view(&groupBounds, projection, groupPad)) outsideGroups |= UINT64_C(1) << i;
        }
        const int samePose = (whole || outsideGroups) && same_pose(owner, model);
        drawOutside = whole && samePose;
        if (!samePose) outsideGroups = 0;
        if (mp6_draw_census_obj_active()) {
            printf("[CENSUS-OBJ] tile model=%d cull=%d groups=%llx pad=%.2f view=(%.1f,%.1f,%.1f)-(%.1f,%.1f,%.1f)\n",
                   id, drawOutside, (unsigned long long)outsideGroups, layer->motionPad,
                   bounds.min[0], bounds.min[1], bounds.min[2],
                   bounds.max[0], bounds.max[1], bounds.max[2]);
        }
        if (!drawOutside && !outsideGroups) return 0;
    }
    drawLayer = layer;
    mp6_widescreen_tile_draw_model = model;
    return 1;
}

void mp6_widescreen_tile_draw_end(void)
{
    drawLayer = NULL;
    mp6_widescreen_tile_draw_model = NULL;
    drawOutside = 0;
    outsideGroups = 0;
}

int mp6_widescreen_tile_mesh_hidden(HU3D_MODEL *model, HSF_OBJECT *object, Mtx view, int wouldDraw)
{
    TileLayer *layer = drawLayer;
    if (!layer || model != mp6_widescreen_tile_draw_model) return 0;
    if (drawOutside) return 1;
    const int index = object_index(model, object);
    if (outsideGroups) return index >= 0 && ((outsideGroups >> index) & 1);
    if (!wouldDraw) return 0;
    if (!layer->valid) return 0;
    const HSF_MESH *mesh = &object->mesh;
    const HSF_CONSTDATA *constant = object->constData;
    const TileMeshBounds *bounds = mesh_bounds(layer->meshes, index, mesh->vertex);
    if (index < 0 || !bounds || !constant || constant->hook || constant->hookMdlId != -1 ||
        (object->flags & 1u) || mesh->cenvNum || mesh->clusterNum || mesh->shapeNum ||
        mp6_ground_vertices(model, object) != mesh->vertex->data) {
        layer->valid = 0;
        return 0;
    }
    for (int row = 0; row < 3; ++row) {
        for (int col = 0; col < 4; ++col) {
            if (!isfinite(view[row][col])) {
                layer->valid = 0;
                return 0;
            }
        }
    }
    const TileBounds transformed = bounds_transform(&bounds->box, view);
    bounds_add(&layer->viewBounds, transformed.min);
    bounds_add(&layer->viewBounds, transformed.max);
    TileObjectGroup *group = &layer->groups[index];
    if (!group->drawCount) bounds_reset(&group->bounds);
    bounds_add(&group->bounds, transformed.min);
    bounds_add(&group->bounds, transformed.max);
    if (group->drawCount < UINT8_MAX) group->drawCount++;
    if (layer->interp) {
        const float pad = mp6_fi_rigid_cull_padding(view, bounds->radius);
        layer->motionPad = fmaxf(layer->motionPad, pad);
        group->motionPad = fmaxf(group->motionPad, pad);
    }
    return 0;
}
#endif

#if defined(_WIN32) && !defined(MP6_HEADLESS_BUILD)
static int rigid_view_basis_equal(const float a[3][4], const float b[3][4])
{
    for (int axis = 0; axis < 3; ++axis)
        if (memcmp(a[axis], b[axis], 3 * sizeof(float))) return 0;
    return 1;
}

/* Keep all possible FI poses in the box. Stable view space excludes the
 * unpaired camera-motion fallback. With identical linear bases, the paired
 * TRS rotation/scale stays constant and translation ranges over +/- one
 * step. Other eligible pairs keep the existing wider FI motion bound. */
static int rigid_raster_outside(TileBounds box, const float view[3][4],
                                 const float projection[7],
                                 const RigidMeshPose *prev, int interp, float radius)
{
    for (int i = 1; i <= 4; ++i) if (!isfinite(projection[i])) return 0;
    float pad = 2.0f;
    if (interp) {
        const float coarse = mp6_fi_rigid_cull_padding(view, radius);
        if (!isfinite(coarse)) return 0;
        if (!prev->repeated && prev->tick > 0 && prev->tick == mp6_tick_count - 1 &&
            rigid_view_basis_equal(view, prev->view)) {
            for (int row = 0; row < 3; ++row) {
                const float delta = fabsf(view[row][3] - prev->view[row][3]);
                box.min[row] -= delta;
                box.max[row] += delta;
            }
        } else {
            pad += coarse;
        }
    }
    for (int row = 0; row < 3; ++row) {
        if (!isfinite(box.min[row]) || !isfinite(box.max[row]) ||
            !isfinite(view[row][3])) return 0;
        const float magnitude = fabsf(view[row][3]) + radius *
            (fabsf(view[row][0]) + fabsf(view[row][1]) + fabsf(view[row][2]));
        if (!isfinite(magnitude)) return 0;
        /* Keep cancellation and float transform rounding inside the box. */
        const float roundoff = 32.0f * FLT_EPSILON * magnitude;
        box.min[row] -= roundoff;
        box.max[row] += roundoff;
    }
    return outside_view(&box, projection, pad);
}
#endif

int mp6_widescreen_rigid_raster_hidden(HU3D_MODEL *model, HSF_OBJECT *object,
                                     const float view[3][4], int camera)
{
#if defined(_WIN32) && !defined(MP6_HEADLESS_BUILD)
    const int id = (int)(model - Hu3DData);
    if ((unsigned)id >= HU3D_MODEL_MAX || !rigidModelCache[id]) return 0;
    RigidModelBounds *entry = &rigidBounds[rigidModelCache[id] - 1];
    if (!entry->raster || entry->hsf != model->hsf ||
        (unsigned)camera >= HU3D_CAM_MAX ||
        (model->cameraBit & Hu3DCameraExistF) != (1u << camera) ||
        mp6_freecam_enabled() || !rigid(model)) return 0;
    const HSF_CONSTDATA *constant = object->constData;
    const HSF_MESH *mesh = &object->mesh;
    if (!constant || constant->hook || constant->hookMdlId != -1 ||
        (object->flags & 1u) || mesh->cenvNum || mesh->clusterNum || mesh->shapeNum ||
        !mesh->vertex || mp6_ground_vertices(model, object) != mesh->vertex->data)
        return 0;

    const uint32_t generation = mp6_fi_model_generation(id);
    if (entry->generation != generation) {
        if (entry->rtImmutable) ++rigidRtEpoch;
        entry->generation = generation;
        entry->tick = 0;
        memset(entry->meshes, 0, sizeof(entry->meshes));
        memset(entry->poses, 0, sizeof(entry->poses));
    }
    float projection[7];
    GXGetProjectionv(projection);
    const int unchanged = entry->camera == camera &&
        !memcmp(entry->cameraView, Hu3DCameraMtx, sizeof(Mtx)) &&
        !memcmp(entry->projection, projection, sizeof(projection));
    if (entry->tick != mp6_tick_count) {
        entry->cameraStable = unchanged && entry->singleView && entry->tick > 0 &&
            entry->tick == mp6_tick_count - 1;
        entry->camera = camera;
        entry->singleView = 1;
        memcpy(entry->cameraView, Hu3DCameraMtx, sizeof(Mtx));
        memcpy(entry->projection, projection, sizeof(projection));
        entry->tick = mp6_tick_count;
    } else if (!unchanged) {
        /* A second view or projection appeared in this tick. */
        entry->cameraStable = 0;
        entry->singleView = 0;
    }

    const int index = object_index(model, object);
    const TileMeshBounds *bounds = mesh_bounds(entry->meshes, index, mesh->vertex);
    if (!bounds) return 0;
    RigidMeshPose *pose = &entry->poses[index];
    const int interp = mp6_unlocked_fps_enabled() && mp6_tick_interpolation_possible();
    const int repeated = pose->tick > 0 && pose->tick == mp6_tick_count;
    const int hidden = !repeated && (!interp || entry->cameraStable) &&
        rigid_raster_outside(bounds_transform(&bounds->box, view), view,
                             projection, pose, interp, bounds->radius);
    memcpy(pose->view, view, sizeof(pose->view));
    pose->tick = mp6_tick_count;
    pose->repeated = repeated;
    return hidden;
#else
    (void)model; (void)object; (void)view; (void)camera;
    return 0;
#endif
}

#if defined(_WIN32) && !defined(MP6_HEADLESS_BUILD)
extern float mp6_fi_cull_camera_padding(int camera, float viewRadius);
#endif

int mp6_widescreen_rigid_material_hidden(HU3D_MODEL *model, HSF_OBJECT *object,
        const float view[3][4], int camera, const float projection[7], const float margin[2])
{
#if defined(_WIN32) && !defined(MP6_HEADLESS_BUILD)
    const int id = (int)(model - Hu3DData);
    if ((unsigned)id >= HU3D_MODEL_MAX || !rigidModelCache[id] ||
        (unsigned)camera >= HU3D_CAM_MAX || projection[0] != GX_PERSPECTIVE)
        return 0;
    const RigidModelBounds *entry = &rigidBounds[rigidModelCache[id] - 1];
    if (!entry->materialBounds || !entry->rtImmutable || entry->hsf != model->hsf ||
        entry->generation != mp6_fi_model_generation(id) || mp6_freecam_enabled() || !rigid(model))
        return 0;
    const HSF_CONSTDATA *constant = object->constData;
    const HSF_MESH *mesh = &object->mesh;
    if (!constant || constant->hook || constant->hookMdlId != -1 || (object->flags & 1u) ||
        mesh->cenvNum || mesh->clusterNum || mesh->shapeNum || !mesh->vertex ||
        mp6_ground_vertices(model, object) != mesh->vertex->data)
        return 0;
    const int index = object_index(model, object);
    if (index < 0) return 0;
    const TileMeshBounds *bounds = &entry->meshes[index];
    if (bounds->buffer != mesh->vertex || bounds->vertices != mesh->vertex->data ||
        bounds->count != mesh->vertex->count || !(bounds->radius < 1.0e8f))
        return 0;
    for (int i = 1; i <= 4; ++i) if (!isfinite(projection[i])) return 0;
    for (int i = 0; i < 2; ++i) if (!(margin[i] >= 1.0f && isfinite(margin[i]))) return 0;
    const TileBounds box = bounds_transform(&bounds->box, view);
    float farSquared = 0.0f, roundoff = 0.0f;
    for (int axis = 0; axis < 3; ++axis) {
        if (!isfinite(box.min[axis]) || !isfinite(box.max[axis])) return 0;
        const float far = fmaxf(fabsf(box.min[axis]), fabsf(box.max[axis]));
        farSquared += far * far;
        const float magnitude = fabsf(view[axis][3]) + bounds->radius *
            (fabsf(view[axis][0]) + fabsf(view[axis][1]) + fabsf(view[axis][2]));
        roundoff = fmaxf(roundoff, magnitude);
    }
    const float arithmetic = 2.0f + 64.0f * FLT_EPSILON * roundoff;
    for (int axis = 0; axis < 2; ++axis) {
        const float scale = projection[axis * 2 + 1];
        const float shift = projection[axis * 2 + 2];
        if (!(scale > 0.0f)) return 0;
        for (int side = -1; side <= 1; side += 2) {
            const float x = side * scale;
            const float z = margin[axis] + side * shift;
            const float normalLength = hypotf(x, z);
            const float distance = x * (side > 0 ? box.min[axis] : box.max[axis]) +
                z * (z > 0.0f ? box.min[2] : box.max[2]);
            if (!(distance > arithmetic * normalLength)) continue;
            if (!mp6_unlocked_fps_enabled() || !mp6_tick_interpolation_possible()) return 1;
            const float paired = mp6_fi_rigid_cull_padding(view, bounds->radius);
            const float unpaired = mp6_fi_cull_camera_padding(camera, sqrtf(farSquared));
            /* An absent or non-finite endpoint never changes visibility. */
            if (isfinite(paired) && isfinite(unpaired) &&
                distance > (arithmetic + fmaxf(paired, unpaired)) * normalLength)
                return 1;
        }
    }
    return 0;
#else
    (void)model; (void)object; (void)view; (void)camera; (void)projection; (void)margin;
    return 0;
#endif
}

/* The native HSF loader validates the face vertex indices against each object
 * position buffer. The tile opt-in also promises the linked geometry is rigid
 * and immutable. Bind the usual positions first, then supply their cached box. */
void mp6_widescreen_tile_set_hsf_positions(HU3D_MODEL *model, HSF_OBJECT *object)
{
    HuVecF *positions = mp6_ground_vertices(model, object);
    GXSetArray(GX_VA_POS, positions, sizeof(HuVecF));
#if defined(_WIN32) && !defined(MP6_HEADLESS_BUILD)
    const int id = (int)(model - Hu3DData);
    if ((unsigned)id >= HU3D_MODEL_MAX || (!cullLayer[id] && !rigidModelCache[id]) ||
        mp6_freecam_enabled() || !rigid(model)) return;
    TileMeshBounds *meshes;
    if (cullLayer[id]) {
        TileLayer *layer = &layers[cullLayer[id] - 1];
        if (id == layer->owner ? model->hsf != layer->hsf :
            (model->hsfLink != layer->hsf || model->linkMdlId != layer->owner)) return;
        meshes = layer->meshes;
    } else {
        RigidModelBounds *entry = &rigidBounds[rigidModelCache[id] - 1];
        if (model->hsf != entry->hsf || !entry->positionBounds || entry->raster) return;
        meshes = entry->meshes;
    }
    const HSF_MESH *mesh = &object->mesh;
    const HSF_CONSTDATA *constant = object->constData;
    // A billboard changes the GX pose. Its local vertex buffer stays rigid.
    if (!constant || constant->hook || constant->hookMdlId != -1 ||
        mesh->cenvNum || mesh->clusterNum || mesh->shapeNum ||
        !mesh->vertex || positions != mesh->vertex->data || mesh->vertex->count <= 0) return;
    const TileMeshBounds *bounds = mesh_bounds(meshes, object_index(model, object), mesh->vertex);
    if (bounds) GX2CertifyPositionBounds(bounds->box.min, bounds->box.max, mesh->vertex->count);
#endif
}

/* Call after the scene advances the source's top-level position. Both source
 * and companions then enter Hu3DMotionCalc with exactly the same phase.
 * The opt-in strip is rigid, uses primary motion only, and does not mutate
 * its HSF/materials after linking or use a custom model matrix. */
static void tile_apply(int16_t modelId, float period, float nativeHalfView,
                       int mirror, float centerX, MP6WSNameMatchFn show, int cull)
{
    TileLayer *entry = NULL;
    TileLayer *empty = NULL;
    if (modelId < 0 || modelId >= HU3D_MODEL_MAX || !Hu3DData ||
        !isfinite(period) || period <= 0 ||
        !isfinite(nativeHalfView) || nativeHalfView <= 0 ||
        !isfinite(centerX)) return;
    HU3D_MODEL *source = &Hu3DData[modelId];
    if (!source->hsf || source->linkMdlId != HU3D_MODELID_NONE ||
        (source->attr & (HU3D_ATTR_HOOKFUNC | HU3D_ATTR_PARTICLE |
                         HU3D_ATTR_CAMERA | HU3D_ATTR_SHADOW | HU3D_ATTR_HOOK))) return;
    /* Translation-only repeats: rotating/scaling the period would require a
     * different tiling axis. Never silently approximate it. */
    if (source->rot.x != 0 || source->rot.y != 0 || source->rot.z != 0 ||
        source->scale.x != 1 || source->scale.y != 1 || source->scale.z != 1)
        return;
    float scale = mp6_widescreen_scale_factor();
    if (!isfinite(scale) || scale <= 0) return;
    for (int i = 0; i < TILE_LAYERS; ++i) {
        if (layers[i].hsf == source->hsf && layers[i].owner == modelId)
            entry = &layers[i];
        if (!layers[i].hsf && !empty) empty = &layers[i];
    }
    if (!entry) {
        if (!empty) return;
        entry = empty;
        memset(entry, 0, sizeof(*entry));
        entry->hsf = source->hsf;
        entry->owner = modelId;
        entry->period = period;
        entry->nativeHalfView = nativeHalfView;
        entry->centerX = centerX;
        entry->mirror = mirror;
        entry->cull = cull;
    }
    if (entry->period != period || entry->nativeHalfView != nativeHalfView ||
        entry->centerX != centerX || entry->mirror != mirror || entry->cull != cull) return;
    int neighbors = scale <= 1 ? 0 :
        (int)ceilf(fminf(TILE_NEIGHBORS,
                         nativeHalfView * (scale - 1) / period));
    int wanted = neighbors * 2;
    while (entry->count < wanted) {
        HU3D_MODELID link = Hu3DModelLink(modelId);
        if (link == HU3D_MODELID_NONE) break;
        entry->links[entry->count++] = link;
        Hu3DModelCameraSet(link, source->cameraBit);
        Hu3DModelLayerSet(link, source->layerNo);
        /* A link owns its object records, so a companion can leave meshes out. */
        for (int n = 0; show && n < Hu3DData[link].hsf->objectNum; ++n) {
            HSF_OBJECT *object = &Hu3DData[link].hsf->object[n];
            if (object->type == HSF_OBJ_MESH && !(object->name && show(object->name)))
                object->flags |= HSF_MATERIAL_DISPOFF;
        }
    }
    /* A failed first allocation must not consume a bounded registry slot. */
    if (wanted && !entry->count) {
        memset(entry, 0, sizeof(*entry));
        return;
    }
    entry->activeCopies = wanted && entry->count;
    const uint8_t layerId = (uint8_t)(entry - layers + 1);
    if (cull) cullLayer[modelId] = layerId;
    for (int i = 0; i < entry->count; ++i) {
        int16_t id = entry->links[i];
        HU3D_MODEL *copy = &Hu3DData[id];
        if (!copy->hsf || copy->hsfLink != entry->hsf ||
            copy->linkMdlId != modelId) continue;
        if (cull) cullLayer[id] = layerId;
        if (i >= wanted || (source->attr & HU3D_ATTR_DISPOFF)) {
            Hu3DModelAttrSet(id, HU3D_ATTR_DISPOFF);
            continue;
        }
        Hu3DModelAttrReset(id, HU3D_ATTR_DISPOFF);
        copy->cameraBit = source->cameraBit;
        if (copy->layerNo != source->layerNo)
            Hu3DModelLayerSet(id, source->layerNo);
        copy->pos = source->pos;
        int distance = i / 2 + 1;
        int reflected = mirror && (distance & 1);
        copy->pos.x += ((i & 1) ? 1 : -1) * distance * period;
        if (reflected) copy->pos.x += 2.0f * centerX;
        copy->scale.x = reflected ? -1.0f : 1.0f;
        /* Reflection reverses winding, not visibility. Preserve the owner's
         * cull policy, reversing only its front/back selection. */
        copy->attr = (copy->attr & ~HU3D_ATTR_CULL_FRONT) |
            ((source->attr & HU3D_ATTR_CULL_FRONT) ^
             (reflected ? HU3D_ATTR_CULL_FRONT : 0));
        copy->motId = source->motId;
        copy->motWork = source->motWork;
        copy->motAttr = source->motAttr;
    }
}

void mp6_widescreen_tile_x(int16_t modelId, float period, float nativeHalfView)
{
    tile_apply(modelId, period, nativeHalfView, 0, 0.0f, NULL, 0);
}

void mp6_widescreen_tile_x_culled(int16_t modelId, float period, float nativeHalfView)
{
    tile_apply(modelId, period, nativeHalfView, 0, 0.0f, NULL, 1);
}

void mp6_widescreen_tile_x_meshes(int16_t modelId, float period, float nativeHalfView,
                                  MP6WSNameMatchFn show)
{
    tile_apply(modelId, period, nativeHalfView, 0, 0.0f, show, 0);
}

void mp6_widescreen_tile_mirror_x(int16_t modelId, float left, float right,
                                  float nativeHalfView)
{
    if (!isfinite(left) || !isfinite(right) || right <= left) return;
    tile_apply(modelId, right - left, nativeHalfView, 1, (left + right) * 0.5f, NULL, 0);
}

#if defined(_WIN32) && !defined(MP6_HEADLESS_BUILD)
static RigidModelBounds *rigid_model_bounds(int16_t modelId, const HSF_DATA *hsf)
{
    if (!hsf || hsf->objectNum <= 0 || hsf->objectNum > TILE_MESH_BOUNDS) return NULL;
    if (rigidModelCache[modelId]) {
        RigidModelBounds *entry = &rigidBounds[rigidModelCache[modelId] - 1];
        return entry->hsf == hsf ? entry : NULL;
    }
    for (int i = 0; i < RIGID_MODEL_CACHES; ++i) {
        if (rigidBounds[i].hsf) continue;
        rigidBounds[i].hsf = hsf;
        rigidModelCache[modelId] = (uint8_t)(i + 1);
        return &rigidBounds[i];
    }
    return NULL;
}
#endif

void mp6_widescreen_certify_rigid_positions(int16_t modelId)
{
#if defined(_WIN32) && !defined(MP6_HEADLESS_BUILD)
    if ((unsigned)modelId >= HU3D_MODEL_MAX || !Hu3DData) return;
    RigidModelBounds *entry = rigid_model_bounds(modelId, Hu3DData[modelId].hsf);
    if (entry) entry->positionBounds = 1;
#else
    (void)modelId;
#endif
}

void mp6_widescreen_certify_rigid_model(int16_t modelId, unsigned capabilities)
{
#if defined(_WIN32) && !defined(MP6_HEADLESS_BUILD)
    if ((unsigned)modelId >= HU3D_MODEL_MAX || !Hu3DData) return;
    const HU3D_MODEL *model = &Hu3DData[modelId];
    if (!rigid(model)) return;
    const HSF_DATA *hsf = model->hsf;
    if (!hsf->object || hsf->objectNum <= 0 || hsf->objectNum > TILE_MESH_BOUNDS) return;
    for (int i = 0; i < hsf->objectNum; ++i) {
        /* One history record per object cannot name multiple occurrences. */
        if (hsf->object[i].type == HSF_OBJ_REPLICA) return;
    }
    RigidModelBounds *entry = rigid_model_bounds(modelId, hsf);
    if (!entry) return;
    if (capabilities & MP6_WS_RIGID_RASTER_BOUNDS) entry->raster = 1;
    if (capabilities & MP6_WS_RIGID_MATERIAL_BOUNDS) entry->materialBounds = 1;
    if (capabilities & MP6_WS_RIGID_IMMUTABLE_MESH) {
        if (!entry->raster) {
            /* RT-only registrations do not issue GX bounds certificates.
             * A restore or new model generation needs a fresh registration. */
            const uint32_t generation = mp6_fi_model_generation(modelId);
            if (entry->generation != generation)
                memset(entry->meshes, 0, sizeof(entry->meshes));
            entry->generation = generation;
            for (int i = 0; i < hsf->objectNum; ++i) {
                const HSF_OBJECT *object = &hsf->object[i];
                if (object->type == HSF_OBJ_MESH)
                    mesh_bounds(entry->meshes, i, object->mesh.vertex);
            }
        }
        entry->rtImmutable = 1;
        ++rigidRtEpoch;
    }
#else
    (void)modelId; (void)capabilities;
#endif
}

uint64_t mp6_widescreen_rigid_rt_epoch(const HU3D_MODEL *model, const HSF_OBJECT *object)
{
#if defined(_WIN32) && !defined(MP6_HEADLESS_BUILD)
    const int id = (int)(model - Hu3DData);
    if ((unsigned)id >= HU3D_MODEL_MAX || !rigidModelCache[id]) return 0;
    const RigidModelBounds *entry = &rigidBounds[rigidModelCache[id] - 1];
    const HSF_MESH *mesh = &object->mesh;
    const HSF_CONSTDATA *constant = object->constData;
    if (!entry->rtImmutable || entry->hsf != model->hsf ||
        entry->generation != mp6_fi_model_generation(id) || !rigid(model) ||
        !constant || constant->hook || constant->hookMdlId != -1 ||
        (object->flags & 1u) || mesh->cenvNum || mesh->clusterNum || mesh->shapeNum)
        return 0;
    const int index = object_index(model, object);
    if (index < 0) return 0;
    const TileMeshBounds *bounds = &entry->meshes[index];
    if (!mesh->vertex || bounds->buffer != mesh->vertex || bounds->vertices != mesh->vertex->data ||
        bounds->count != mesh->vertex->count || !(bounds->radius < 1.0e8f))
        return 0;
    return rigidRtEpoch;
#else
    (void)model;
    (void)object;
    return 0;
#endif
}

void mp6_widescreen_tile_forget(int16_t modelId)
{
    if ((unsigned)modelId >= HU3D_MODEL_MAX) return;
    cullLayer[modelId] = 0;
#if defined(_WIN32) && !defined(MP6_HEADLESS_BUILD)
    if (rigidModelCache[modelId]) {
        if (rigidBounds[rigidModelCache[modelId] - 1].rtImmutable) ++rigidRtEpoch;
        memset(&rigidBounds[rigidModelCache[modelId] - 1], 0, sizeof(rigidBounds[0]));
        rigidModelCache[modelId] = 0;
    }
#endif
    for (int i = 0; i < TILE_LAYERS; ++i) {
        TileLayer *entry = &layers[i];
        if (!entry->hsf || entry->owner != modelId) continue;
        /* Retire before killing links: model teardown calls us recursively. */
        HSF_DATA *hsf = entry->hsf;
        entry->hsf = NULL;
        for (int j = 0; j < entry->count; ++j) {
            int16_t id = entry->links[j];
            if (cullLayer[id] == i + 1) cullLayer[id] = 0;
            if (Hu3DData && Hu3DData[id].hsf && Hu3DData[id].hsfLink == hsf &&
                Hu3DData[id].linkMdlId == modelId) Hu3DModelKill(id);
        }
        entry->count = 0;
    }
}
