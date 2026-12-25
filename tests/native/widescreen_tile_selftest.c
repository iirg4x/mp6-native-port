#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "game/hu3d.h"
#include "mp6_widescreen.h"

HU3D_MODEL *Hu3DData;
Mtx Hu3DCameraMtx;
u16 Hu3DCameraExistF = 1;
long mp6_tick_count;

static float g_projection[7] = {GX_PERSPECTIVE, 2.0f, 0.0f, 3.0f};
static int g_interp;
static int g_freecam;
static uint32_t g_generation = 1;
static float g_replayPadding = 10.0f;
static const void *g_boundPositions;
static uint32_t g_certifiedCount;

static HU3D_MODEL g_models[HU3D_MODEL_MAX];
static HSF_DATA g_hsfs[10];
static HSF_DATA g_hsfNative[10];
static unsigned char g_arenaSentinel[256];
static unsigned char g_arenaNative[sizeof(g_arenaSentinel)];
static float g_scale = 1.0f;
static int g_nextLink;
static int g_linkCalls;
static int g_killCalls;
static int g_cameraCalls;
static int g_layerCalls;
static int g_attrSetCalls;
static int g_attrResetCalls;
static int g_nestedForget;
static int g_nestedForgetCalls;
static int g_linkFailure;

int mp6_draw_census_obj_active(void) { return 0; }
int mp6_freecam_enabled(void) { return g_freecam; }
uint32_t mp6_fi_model_generation(int model) { (void)model; return g_generation; }
int mp6_unlocked_fps_enabled(void) { return g_interp; }
int mp6_tick_interpolation_possible(void) { return g_interp; }

float mp6_fi_rigid_cull_padding(const float view[3][4], float radius)
{
    (void)view;
    (void)radius;
    return g_replayPadding;
}

HuVecF *mp6_ground_vertices(HU3D_MODEL *model, HSF_OBJECT *object)
{
    (void)model;
    return object->mesh.vertex->data;
}

void GXSetArray(GXAttr attr, void *data, u8 stride)
{
    assert(attr == GX_VA_POS && stride == sizeof(HuVecF));
    g_boundPositions = data;
    g_certifiedCount = 0;
}

void GX2CertifyPositionBounds(const float min[3], const float max[3], uint32_t count)
{
    const HuVecF *positions = g_boundPositions;
    assert(positions);
    for (uint32_t i = 0; i < count; ++i) {
        assert(min[0] <= positions[i].x && positions[i].x <= max[0]);
        assert(min[1] <= positions[i].y && positions[i].y <= max[1]);
        assert(min[2] <= positions[i].z && positions[i].z <= max[2]);
    }
    g_certifiedCount = count;
}

void GXGetProjectionv(float *out)
{
    memcpy(out, g_projection, sizeof(g_projection));
}

void PSMTXConcat(const Mtx a, const Mtx b, Mtx out)
{
    Mtx result;
    for (int row = 0; row < 3; ++row) {
        for (int col = 0; col < 4; ++col) {
            result[row][col] = a[row][0] * b[0][col] + a[row][1] * b[1][col] +
                               a[row][2] * b[2][col] + (col == 3 ? a[row][3] : 0.0f);
        }
    }
    memcpy(out, result, sizeof(result));
}

u32 PSMTXInverse(const Mtx in, Mtx out)
{
    for (int row = 0; row < 3; ++row) {
        out[row][3] = 0.0f;
        for (int col = 0; col < 3; ++col) {
            out[row][col] = in[col][row];
            out[row][3] -= in[col][row] * in[col][3];
        }
    }
    return 1;
}

void mp6_widescreen_tile_x(int16_t modelId, float period,
                           float nativeHalfView);
void mp6_widescreen_tile_forget(int16_t modelId);

float mp6_widescreen_scale_factor(void)
{
    return g_scale;
}

HU3D_MODELID Hu3DModelLink(HU3D_MODELID ownerId)
{
    HU3D_MODELID linkId;
    HU3D_MODEL *source;
    HU3D_MODEL *copy;

    ++g_linkCalls;
    if (g_linkFailure || g_nextLink >= HU3D_MODEL_MAX) {
        return HU3D_MODELID_NONE;
    }
    linkId = (HU3D_MODELID)g_nextLink++;
    source = &Hu3DData[ownerId];
    copy = &Hu3DData[linkId];
    memset(copy, 0, sizeof(*copy));
    copy->hsf = source->hsf;
    copy->hsfLink = source->hsf;
    copy->linkMdlId = ownerId;
    copy->cameraBit = source->cameraBit;
    copy->layerNo = source->layerNo;
    copy->pos = source->pos;
    copy->rot = source->rot;
    copy->scale = source->scale;
    copy->motId = source->motId;
    copy->motWork = source->motWork;
    copy->motAttr = source->motAttr;
    return linkId;
}

void Hu3DModelKill(HU3D_MODELID modelId)
{
    ++g_killCalls;
    if (g_nestedForget) {
        ++g_nestedForgetCalls;
        /* Simulate a teardown callback re-entering the owner's forget path. */
        mp6_widescreen_tile_forget(0);
    }
    Hu3DData[modelId].hsf = NULL;
    Hu3DData[modelId].hsfLink = NULL;
    Hu3DData[modelId].linkMdlId = HU3D_MODELID_NONE;
}

void Hu3DModelCameraSet(HU3D_MODELID modelId, u16 cameraBit)
{
    ++g_cameraCalls;
    Hu3DData[modelId].cameraBit = cameraBit;
}

void Hu3DModelLayerSet(HU3D_MODELID modelId, s16 layerNo)
{
    ++g_layerCalls;
    Hu3DData[modelId].layerNo = layerNo;
}

void Hu3DModelAttrSet(HU3D_MODELID modelId, u32 attr)
{
    ++g_attrSetCalls;
    Hu3DData[modelId].attr |= attr;
}

void Hu3DModelAttrReset(HU3D_MODELID modelId, u32 attr)
{
    ++g_attrResetCalls;
    Hu3DData[modelId].attr &= ~attr;
}

static void setup_source(int id)
{
    memset(&g_models[id], 0, sizeof(g_models[id]));
    memset(&g_hsfs[id], 0, sizeof(g_hsfs[id]));
    g_models[id].hsf = &g_hsfs[id];
    g_models[id].linkMdlId = HU3D_MODELID_NONE;
    g_models[id].pos = (HuVecF){100.0f + id, 3.0f, 7.0f};
    g_models[id].rot = (HuVecF){0.0f, 0.0f, 0.0f};
    g_models[id].scale = (HuVecF){1.0f, 1.0f, 1.0f};
    g_models[id].cameraBit = (u16)(1u << (id & 3));
    g_models[id].layerNo = (s16)(4 + id);
    g_models[id].motId = (HU3D_MOTIONID)(20 + id);
    g_models[id].motWork.time = 12.5f + id;
    g_models[id].motWork.speed = 0.5f;
    g_models[id].motWork.start = 0.0f;
    g_models[id].motWork.end = 40.0f;
    g_models[id].motAttr = HU3D_MOTATTR_LOOP;
    memcpy(&g_hsfNative[id], &g_hsfs[id], sizeof(g_hsfs[id]));
}

static void check_source_native(int id)
{
    assert(memcmp(&g_hsfs[id], &g_hsfNative[id], sizeof(g_hsfs[id])) == 0);
}

static void check_link_phase(int16_t id, int16_t owner, float expectedX,
                             const HU3D_MODEL *source)
{
    const HU3D_MODEL *copy = &g_models[id];
    assert(copy->hsf == source->hsf);
    assert(copy->hsfLink == source->hsf);
    assert(copy->linkMdlId == owner);
    assert(fabsf(copy->pos.x - expectedX) < 0.0001f);
    assert(copy->pos.y == source->pos.y && copy->pos.z == source->pos.z);
    assert(copy->cameraBit == source->cameraBit);
    assert(copy->layerNo == source->layerNo);
    assert(copy->motId == source->motId);
    assert(memcmp(&copy->motWork, &source->motWork,
                  sizeof(copy->motWork)) == 0);
    assert(copy->motAttr == source->motAttr);
}

static void check_companion_bounds(void)
{
    setup_source(0);
    g_scale = 1.4f;
    g_nextLink = 40;
    g_linkFailure = 0;
    HU3D_MODEL *owner = &Hu3DData[0], *left = &Hu3DData[40], *right = &Hu3DData[41];
    owner->motIdShift = owner->motIdOvl = owner->motIdShape = -1;
    mp6_widescreen_tile_x_culled(0, 150.0f, 100.0f);
    left->motIdShift = left->motIdOvl = left->motIdShape = -1;
    right->motIdShift = right->motIdOvl = right->motIdShape = -1;
    HSF_CONSTDATA constant = {.hookMdlId = -1};
    HuVecF vertices[] = {{-20.0f, -3.0f, 0.0f}, {20.0f, 3.0f, 0.0f}};
    HSF_BUFFER buffer = {.data = vertices, .count = 2};
    HSF_OBJECT mesh = {.type = HSF_OBJ_MESH, .constData = &constant, .mesh = {.vertex = &buffer}};
    owner->hsf->object = &mesh;
    owner->hsf->objectNum = 1;
    mp6_widescreen_tile_set_hsf_positions(owner, &mesh);
    assert(g_boundPositions == vertices && g_certifiedCount == 2);
    mesh.mesh.shapeNum = 1;
    mp6_widescreen_tile_set_hsf_positions(owner, &mesh);
    assert(g_boundPositions == vertices && !g_certifiedCount);
    mesh.mesh.shapeNum = 0;
    Mtx view = {{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, -100}};
    Mtx leftView = {{1, 0, 0, -150}, {0, 1, 0, 0}, {0, 0, 1, -100}};
    Mtx rightView = {{-1, 0, 0, 150}, {0, 0, 1, 0}, {0, 1, 0, -100}};
    Mtx visible = {{1, 0, 0, 50}, {0, 1, 0, 0}, {0, 0, 1, -100}};

    mp6_tick_count = 100;
    assert(!mp6_widescreen_tile_draw_begin(left, leftView, 0));
    assert(mp6_widescreen_tile_draw_begin(owner, view, 0));
    assert(!mp6_widescreen_tile_mesh_hidden(owner, &mesh, view, 1));
    mp6_widescreen_tile_draw_end();
    assert(mp6_widescreen_tile_draw_begin(left, leftView, 0));
    assert(mp6_widescreen_tile_mesh_hidden(left, &mesh, leftView, 1));
    mp6_widescreen_tile_draw_end();
    assert(mp6_widescreen_tile_draw_begin(right, rightView, 0));
    assert(mp6_widescreen_tile_mesh_hidden(right, &mesh, rightView, 1));
    mp6_widescreen_tile_draw_end();
    assert(!mp6_widescreen_tile_draw_begin(left, visible, 0));

    g_interp = 1;
    ++mp6_tick_count;
    assert(mp6_widescreen_tile_draw_begin(owner, view, 0));
    assert(!mp6_widescreen_tile_mesh_hidden(owner, &mesh, view, 1));
    mp6_widescreen_tile_draw_end();
    assert(mp6_widescreen_tile_draw_begin(left, leftView, 0));
    mp6_widescreen_tile_draw_end();

    ++mp6_tick_count;
    Hu3DCameraMtx[0][3] = 1000.0f;
    assert(!mp6_widescreen_tile_draw_begin(owner, view, 0));
    assert(!mp6_widescreen_tile_draw_begin(left, leftView, 0));
    ++mp6_tick_count;
    g_projection[1] = 0.4f;
    assert(!mp6_widescreen_tile_draw_begin(owner, view, 0));
    assert(!mp6_widescreen_tile_draw_begin(left, leftView, 0));
    ++mp6_tick_count;
    assert(mp6_widescreen_tile_draw_begin(owner, view, 0));
    assert(!mp6_widescreen_tile_mesh_hidden(owner, &mesh, view, 1));
    mp6_widescreen_tile_draw_end();
    assert(!mp6_widescreen_tile_draw_begin(left, leftView, 0));

    ++mp6_tick_count;
    g_freecam = 1;
    assert(!mp6_widescreen_tile_draw_begin(owner, view, 0));
    assert(!mp6_widescreen_tile_draw_begin(left, leftView, 0));
    g_freecam = g_interp = 0;
    mp6_widescreen_tile_forget(0);
    assert(!mp6_widescreen_tile_draw_begin(left, leftView, 0));
    /* An ordinary rigid billboard uses its final GX matrix. Reusing the
     * model slot after teardown must not carry that certification forward. */
    mesh.flags |= 1;
    mp6_widescreen_certify_rigid_positions(0);
    mp6_widescreen_tile_set_hsf_positions(owner, &mesh);
    assert(g_boundPositions == vertices && g_certifiedCount == 2);
    mp6_widescreen_tile_forget(0);
    mp6_widescreen_tile_set_hsf_positions(owner, &mesh);
    assert(g_boundPositions == vertices && !g_certifiedCount);
}

static void check_duplicate_groups(void)
{
    setup_source(0);
    g_scale = 1.4f;
    g_projection[1] = 2.0f;
    g_nextLink = 40;
    g_interp = 1;
    g_replayPadding = 100.0f;
    HU3D_MODEL *owner = &Hu3DData[0], *left = &Hu3DData[40];
    owner->motIdShift = owner->motIdOvl = owner->motIdShape = -1;
    HSF_CONSTDATA constant = {.hookMdlId = -1};
    HuVecF vertices[] = {{-10.0f, -3.0f, 0.0f}, {10.0f, 3.0f, 0.0f}};
    HSF_BUFFER buffer = {.data = vertices, .count = 2};
    HSF_OBJECT meshes[2] = {
        {.type = HSF_OBJ_MESH, .constData = &constant, .mesh = {.vertex = &buffer}},
        {.type = HSF_OBJ_MESH, .constData = &constant, .mesh = {.vertex = &buffer}},
    };
    owner->hsf->object = meshes;
    owner->hsf->objectNum = 2;
    mp6_widescreen_tile_x_culled(0, 150.0f, 100.0f);
    left->motIdShift = left->motIdOvl = left->motIdShape = -1;
    Mtx view = {{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, -100}};
    Mtx leftView = {{1, 0, 0, -150}, {0, 1, 0, 0}, {0, 0, 1, -100}};
    Mtx visible = {{1, 0, 0, 150}, {0, 1, 0, 0}, {0, 0, 1, -100}};

    ++mp6_tick_count;
    assert(!mp6_widescreen_tile_draw_begin(owner, view, 0));
    for (int frame = 0; frame < 3; ++frame) {
        ++mp6_tick_count;
        assert(mp6_widescreen_tile_draw_begin(owner, view, 0));
        assert(!mp6_widescreen_tile_mesh_hidden(owner, &meshes[0], view, 1));
        assert(!mp6_widescreen_tile_mesh_hidden(owner, &meshes[0], view, frame != 2));
        assert(!mp6_widescreen_tile_mesh_hidden(owner, &meshes[1], visible, 1));
        mp6_widescreen_tile_draw_end();
        if (frame == 1) {
            assert(mp6_widescreen_tile_draw_begin(left, leftView, 0));
            assert(mp6_widescreen_tile_mesh_hidden(left, &meshes[0], leftView, 1));
            assert(!mp6_widescreen_tile_mesh_hidden(left, &meshes[1], leftView, 1));
            mp6_widescreen_tile_draw_end();
        } else {
            assert(!mp6_widescreen_tile_draw_begin(left, leftView, 0));
        }
    }
    g_interp = 0;
    mp6_widescreen_tile_forget(0);
}

static void check_rigid_raster_replay_bounds(void)
{
    setup_source(0);
    HU3D_MODEL *model = &Hu3DData[0];
    model->motIdShift = model->motIdOvl = model->motIdShape = -1;
    model->cameraBit = 1;
    HSF_CONSTDATA constant = {.hookMdlId = -1};
    HuVecF vertices[] = {{-1.0f, -1.0f, 0.0f}, {1.0f, 1.0f, 0.0f}};
    HSF_BUFFER buffer = {.data = vertices, .count = 2};
    HSF_OBJECT object = {.type = HSF_OBJ_MESH, .constData = &constant, .mesh = {.vertex = &buffer}};
    model->hsf->object = &object;
    model->hsf->objectNum = 1;
    mp6_widescreen_certify_rigid_model(0, MP6_WS_RIGID_RASTER_BOUNDS);

    Mtx view = {{1, 0, 0, 75}, {0, 1, 0, 0}, {0, 0, 1, -100}};
    memset(Hu3DCameraMtx, 0, sizeof(Mtx));
    Hu3DCameraMtx[0][0] = Hu3DCameraMtx[1][1] = Hu3DCameraMtx[2][2] = 1.0f;
    const float projection[7] = {GX_PERSPECTIVE, 2.0f, 0.0f, 3.0f};
    memcpy(g_projection, projection, sizeof(projection));
    g_interp = 1;
    g_replayPadding = 100.0f;
    ++mp6_tick_count;
    assert(!mp6_widescreen_rigid_raster_hidden(model, &object, view, 0));
    ++mp6_tick_count;
    view[0][3] = 56.0f;
    /* Both tick centers are outside, but extrapolation turns visible. */
    assert(!mp6_widescreen_rigid_raster_hidden(model, &object, view, 0));
    ++mp6_tick_count;
    view[0][3] = 55.0f;
    assert(mp6_widescreen_rigid_raster_hidden(model, &object, view, 0));
    assert(!mp6_widescreen_rigid_rt_epoch(model, &object));
    mp6_widescreen_certify_rigid_model(0, MP6_WS_RIGID_RASTER_BOUNDS | MP6_WS_RIGID_IMMUTABLE_MESH);
    const uint64_t first_epoch = mp6_widescreen_rigid_rt_epoch(model, &object);
    assert(first_epoch);
    /* The exact translation trajectory uses the prior 56 and current 55
     * through every Smooth/FI phase. Check both extreme corners across it. */
    for (int step = -64; step <= 64; ++step) {
        const double alpha = step / 64.0;
        const double center = 55.0 + (55.0 - 56.0) * alpha;
        for (unsigned corner = 0; corner < 2; ++corner)
            assert(2.0 * (center + vertices[corner].x) > -view[2][3]);
    }
    ++mp6_tick_count;
    /* Rejection must stop immediately on a view change, including roll. */
    Hu3DCameraMtx[0][1] = 0.01f;
    assert(!mp6_widescreen_rigid_raster_hidden(model, &object, view, 0));
    ++mp6_tick_count;
    g_projection[1] = 1.0f;
    assert(!mp6_widescreen_rigid_raster_hidden(model, &object, view, 0));
    ++mp6_tick_count;
    g_freecam = 1;
    assert(!mp6_widescreen_rigid_raster_hidden(model, &object, view, 0));
    ++mp6_tick_count;
    g_freecam = 0;
    view[0][3] = 250.0f;
    assert(!mp6_widescreen_rigid_raster_hidden(model, &object, view, 0));

    g_interp = 0;
    ++mp6_tick_count;
    assert(mp6_widescreen_rigid_raster_hidden(model, &object, view, 0));
    ++mp6_tick_count;
    /* A save restore can reuse the same addresses for different vertices. */
    ++g_generation;
    assert(!mp6_widescreen_rigid_rt_epoch(model, &object));
    vertices[0].x = NAN;
    assert(!mp6_widescreen_rigid_raster_hidden(model, &object, view, 0));
    assert(!mp6_widescreen_rigid_rt_epoch(model, &object));
    ++g_generation;
    ++mp6_tick_count;
    vertices[0].x = -250.0f;
    assert(!mp6_widescreen_rigid_raster_hidden(model, &object, view, 0));
    const uint64_t restored_epoch = mp6_widescreen_rigid_rt_epoch(model, &object);
    assert(restored_epoch && restored_epoch != first_epoch);
    vertices[0].x = -1.0f;
    ++g_generation;
    ++mp6_tick_count;
    assert(mp6_widescreen_rigid_raster_hidden(model, &object, view, 0));
    g_projection[0] = GX_ORTHOGRAPHIC;
    ++mp6_tick_count;
    assert(!mp6_widescreen_rigid_raster_hidden(model, &object, view, 0));
    mp6_widescreen_tile_forget(0);
    assert(!mp6_widescreen_rigid_rt_epoch(model, &object));
    g_projection[0] = GX_PERSPECTIVE;
    assert(!mp6_widescreen_rigid_raster_hidden(model, &object, view, 0));
    puts("rigid raster replay bounds: PASS");
}

static float materialCameraPadding;
float mp6_fi_cull_camera_padding(int camera, float radius)
{
    assert(camera >= 0 && camera < HU3D_CAM_MAX && radius > 0.0f);
    return materialCameraPadding;
}

static void check_rigid_material_bounds(void)
{
    setup_source(0);
    HU3D_MODEL *model = &Hu3DData[0];
    model->motIdShift = model->motIdOvl = model->motIdShape = -1;
    model->cameraBit = Hu3DCameraExistF = 15;
    HSF_CONSTDATA constant = {.hookMdlId = -1};
    HuVecF vertices[] = {{-1, -1, 0}, {1, 1, 0}};
    HSF_BUFFER buffer = {.data = vertices, .count = 2};
    HSF_OBJECT object = {.type = HSF_OBJ_MESH, .constData = &constant, .mesh = {.vertex = &buffer}};
    model->hsf->object = &object;
    model->hsf->objectNum = 1;
    Mtx view = {{1, 0, 0, 55}, {0, 1, 0, 0}, {0, 0, 1, -100}};
    float projection[7] = {GX_PERSPECTIVE, 2, 0, 3};
    float margin[2] = {1.01f, 1.01f};
    g_interp = 0;
    mp6_widescreen_certify_rigid_model(0, MP6_WS_RIGID_IMMUTABLE_MESH);
    assert(!mp6_widescreen_rigid_material_hidden(model, &object, view, 0, projection, margin));
    mp6_widescreen_certify_rigid_model(0, MP6_WS_RIGID_MATERIAL_BOUNDS | MP6_WS_RIGID_IMMUTABLE_MESH);
    const uint64_t epoch = mp6_widescreen_rigid_rt_epoch(model, &object);
    assert(epoch);
    for (int camera = 0; camera < 4; ++camera) {
        assert(mp6_widescreen_rigid_material_hidden(model, &object, view, camera, projection, margin));
        assert(!mp6_widescreen_rigid_raster_hidden(model, &object, view, camera));
        assert(mp6_widescreen_rigid_rt_epoch(model, &object) == epoch);
    }
    margin[0] = 1.1f;
    assert(!mp6_widescreen_rigid_material_hidden(model, &object, view, 0, projection, margin));
    margin[0] = 1.01f;
    projection[2] = 0.15f;
    assert(!mp6_widescreen_rigid_material_hidden(model, &object, view, 3, projection, margin));
    projection[2] = 0;
    g_interp = 1;
    view[0][3] = 70;
    materialCameraPadding = g_replayPadding = 0;
    assert(mp6_widescreen_rigid_material_hidden(model, &object, view, 3, projection, margin));
    materialCameraPadding = 100;
    assert(!mp6_widescreen_rigid_material_hidden(model, &object, view, 3, projection, margin));
    materialCameraPadding = INFINITY;
    assert(!mp6_widescreen_rigid_material_hidden(model, &object, view, 3, projection, margin));
    materialCameraPadding = 0;
    g_replayPadding = 100;
    assert(!mp6_widescreen_rigid_material_hidden(model, &object, view, 3, projection, margin));
    g_interp = 0;
    ++g_generation;
    vertices[0].x = -70;
    assert(!mp6_widescreen_rigid_material_hidden(model, &object, view, 3, projection, margin));
    assert(!mp6_widescreen_rigid_rt_epoch(model, &object));
    mp6_widescreen_certify_rigid_model(0, MP6_WS_RIGID_MATERIAL_BOUNDS | MP6_WS_RIGID_IMMUTABLE_MESH);
    assert(!mp6_widescreen_rigid_material_hidden(model, &object, view, 3, projection, margin));
    assert(mp6_widescreen_rigid_rt_epoch(model, &object) != epoch);
    Hu3DCameraExistF = 1;
    mp6_widescreen_tile_forget(0);
    puts("rigid auxiliary material replay bounds: PASS");
}

static void check_rigid_rt_only(void)
{
    setup_source(0);
    HU3D_MODEL *model = &Hu3DData[0];
    model->motIdShift = model->motIdOvl = model->motIdShape = -1;
    model->cameraBit = 1;
    HSF_CONSTDATA constant = {.hookMdlId = -1};
    HuVecF vertices[] = {{-1.0f, -1.0f, 0.0f}, {1.0f, 1.0f, 0.0f}};
    HSF_BUFFER buffer = {.data = vertices, .count = 2};
    HSF_OBJECT object = {.type = HSF_OBJ_MESH, .constData = &constant, .mesh = {.vertex = &buffer}};
    model->hsf->object = &object;
    model->hsf->objectNum = 1;
    mp6_widescreen_certify_rigid_model(0, MP6_WS_RIGID_IMMUTABLE_MESH);
    const uint64_t epoch = mp6_widescreen_rigid_rt_epoch(model, &object);
    assert(epoch);
    Mtx offscreen = {{1, 0, 0, 1000}, {0, 1, 0, 0}, {0, 0, 1, -100}};
    for (int i = 0; i < 3; ++i) {
        ++mp6_tick_count;
        model->pos.z -= 5000.0f;
        assert(!mp6_widescreen_rigid_raster_hidden(model, &object, offscreen, 0));
        assert(mp6_widescreen_rigid_rt_epoch(model, &object) == epoch);
        mp6_widescreen_tile_set_hsf_positions(model, &object);
        assert(g_boundPositions == vertices && !g_certifiedCount);
    }

    object.flags = 1;
    assert(!mp6_widescreen_rigid_rt_epoch(model, &object));
    object.flags = 0;
    object.mesh.clusterNum = 1;
    assert(!mp6_widescreen_rigid_rt_epoch(model, &object));
    object.mesh.clusterNum = 0;
    constant.hookMdlId = 2;
    assert(!mp6_widescreen_rigid_rt_epoch(model, &object));
    constant.hookMdlId = -1;

    /* Explicit late GX bounds are independent and keep their existing policy. */
    mp6_widescreen_certify_rigid_positions(0);
    mp6_widescreen_tile_set_hsf_positions(model, &object);
    assert(g_boundPositions == vertices && g_certifiedCount == 2);
    assert(!mp6_widescreen_rigid_raster_hidden(model, &object, offscreen, 0));

    ++g_generation;
    vertices[0].x = -2.0f; /* Restore in place. */
    assert(!mp6_widescreen_rigid_rt_epoch(model, &object));
    mp6_widescreen_certify_rigid_model(0, MP6_WS_RIGID_IMMUTABLE_MESH);
    const uint64_t restored = mp6_widescreen_rigid_rt_epoch(model, &object);
    assert(restored && restored != epoch);
    mp6_widescreen_tile_forget(0);
    assert(!mp6_widescreen_rigid_rt_epoch(model, &object));
    mp6_widescreen_tile_set_hsf_positions(model, &object);
    assert(g_boundPositions == vertices && !g_certifiedCount);
    puts("RT-only rigid certificate and lifetime: PASS");
}

int main(void)
{
    int16_t links[4];
    int oldLinkCalls;
    int oldKills;
    int id;

    memset(g_models, 0, sizeof(g_models));
    memset(g_hsfs, 0, sizeof(g_hsfs));
    memset(g_hsfNative, 0, sizeof(g_hsfNative));
    memset(g_arenaSentinel, 0xA5, sizeof(g_arenaSentinel));
    memcpy(g_arenaNative, g_arenaSentinel, sizeof(g_arenaSentinel));
    Hu3DData = g_models;
    for (id = 0; id < HU3D_MODEL_MAX; ++id) {
        g_models[id].linkMdlId = HU3D_MODELID_NONE;
    }
    setup_source(0);

    /* Native aspect creates no companion and does not touch the HSF/arena. */
    g_scale = 1.0f;
    g_nextLink = 100;
    g_linkCalls = g_cameraCalls = g_layerCalls = 0;
    mp6_widescreen_tile_x(0, 50.0f, 100.0f);
    assert(g_linkCalls == 0 && g_cameraCalls == 0 && g_layerCalls == 0);
    check_source_native(0);
    assert(memcmp(g_arenaSentinel, g_arenaNative,
                  sizeof(g_arenaSentinel)) == 0);

    /* Wide view needs two copies on each side. Links share HSF storage but
     * copy the source's current animation phase and layer/camera state. */
    g_scale = 2.0f;
    mp6_widescreen_tile_x(0, 50.0f, 100.0f);
    assert(g_linkCalls == 4 && g_cameraCalls == 4 && g_layerCalls == 4);
    links[0] = 100;
    links[1] = 101;
    links[2] = 102;
    links[3] = 103;
    check_link_phase(links[0], 0, 50.0f, &g_models[0]);
    check_link_phase(links[1], 0, 150.0f, &g_models[0]);
    check_link_phase(links[2], 0, 0.0f, &g_models[0]);
    check_link_phase(links[3], 0, 200.0f, &g_models[0]);
    check_source_native(0);

    /* Returning to native aspect hides (rather than destroys) links so a
     * resize back to wide can reuse them without allocating a new layer. */
    g_scale = 1.0f;
    mp6_widescreen_tile_x(0, 50.0f, 100.0f);
    for (id = 0; id < 4; ++id) {
        assert((g_models[links[id]].attr & HU3D_ATTR_DISPOFF) != 0);
    }
    oldLinkCalls = g_linkCalls;
    g_scale = 2.0f;
    mp6_widescreen_tile_x(0, 50.0f, 100.0f);
    assert(g_linkCalls == oldLinkCalls);
    for (id = 0; id < 4; ++id) {
        assert((g_models[links[id]].attr & HU3D_ATTR_DISPOFF) == 0);
    }

    /* Teardown retires the layer before Hu3DModelKill; nested forget calls
     * therefore cannot recurse into the same link list. */
    g_nestedForget = 1;
    oldKills = g_killCalls;
    mp6_widescreen_tile_forget(0);
    g_nestedForget = 0;
    assert(g_killCalls == oldKills + 4);
    assert(g_nestedForgetCalls == 4);
    for (id = 0; id < 4; ++id) {
        assert(g_models[links[id]].hsf == NULL);
        assert(g_models[links[id]].hsfLink == NULL);
    }
    check_source_native(0);
    assert(memcmp(g_arenaSentinel, g_arenaNative,
                  sizeof(g_arenaSentinel)) == 0);
    oldKills = g_killCalls;
    mp6_widescreen_tile_forget(0);
    assert(g_killCalls == oldKills);

    /* Invalid inputs and source state reject without consuming a layer. */
    setup_source(9);
    oldLinkCalls = g_linkCalls;
    mp6_widescreen_tile_x(-1, 50.0f, 100.0f);
    mp6_widescreen_tile_x(HU3D_MODEL_MAX, 50.0f, 100.0f);
    mp6_widescreen_tile_x(9, 0.0f, 100.0f);
    mp6_widescreen_tile_x(9, 50.0f, 0.0f);
    g_models[9].hsf = NULL;
    mp6_widescreen_tile_x(9, 50.0f, 100.0f);
    g_models[9].hsf = &g_hsfs[9];
    g_models[9].linkMdlId = 8;
    mp6_widescreen_tile_x(9, 50.0f, 100.0f);
    g_models[9].linkMdlId = HU3D_MODELID_NONE;
    g_models[9].attr = HU3D_ATTR_CAMERA;
    mp6_widescreen_tile_x(9, 50.0f, 100.0f);
    g_models[9].attr = HU3D_ATTR_HOOK;
    mp6_widescreen_tile_x(9, 50.0f, 100.0f);
    g_models[9].attr = 0;
    g_models[9].rot.x = 1.0f;
    mp6_widescreen_tile_x(9, 50.0f, 100.0f);
    g_models[9].rot.x = 0.0f;
    g_scale = NAN;
    mp6_widescreen_tile_x(9, 50.0f, 100.0f);
    g_scale = 2.0f;
    assert(g_linkCalls == oldLinkCalls);
    check_source_native(9);

    /* A nonfinite aspect must not reserve one of the bounded layers. */
    oldLinkCalls = g_linkCalls;
    for (id = 1; id <= 8; ++id) {
        setup_source(id);
        mp6_widescreen_tile_x((int16_t)id, 50.0f, 100.0f);
    }
    assert(g_linkCalls == oldLinkCalls + 32);
    for (id = 1; id <= 8; ++id) mp6_widescreen_tile_forget((int16_t)id);
    mp6_widescreen_tile_forget(9);

    /* A failed Hu3DModelLink must likewise leave its layer slot reusable. */
    setup_source(9);
    g_linkFailure = 1;
    oldLinkCalls = g_linkCalls;
    mp6_widescreen_tile_x(9, 50.0f, 100.0f);
    assert(g_linkCalls == oldLinkCalls + 1);
    g_linkFailure = 0;
    oldLinkCalls = g_linkCalls;
    for (id = 1; id <= 8; ++id) {
        setup_source(id);
        mp6_widescreen_tile_x((int16_t)id, 50.0f, 100.0f);
    }
    assert(g_linkCalls == oldLinkCalls + 32);
    for (id = 1; id <= 8; ++id) mp6_widescreen_tile_forget((int16_t)id);
    mp6_widescreen_tile_forget(9);
    check_source_native(9);

    /* Exhaust all bounded layer slots, then verify a new model fails without
     * mutating its source slot. */
    for (id = 1; id <= 8; ++id) {
        setup_source(id);
        mp6_widescreen_tile_x((int16_t)id, 50.0f, 100.0f);
    }
    setup_source(9);
    oldLinkCalls = g_linkCalls;
    {
        HU3D_MODEL before = g_models[9];
        mp6_widescreen_tile_x(9, 50.0f, 100.0f);
        assert(g_linkCalls == oldLinkCalls);
        assert(memcmp(&g_models[9], &before, sizeof(before)) == 0);
    }
    check_source_native(9);
    assert(memcmp(g_arenaSentinel, g_arenaNative,
                  sizeof(g_arenaSentinel)) == 0);

    for (id = 1; id <= 8; ++id) mp6_widescreen_tile_forget((int16_t)id);
    setup_source(0);
    g_scale = 1.5f;
    int mirrorLeft = g_nextLink;
    mp6_widescreen_tile_mirror_x(0, -20.0f, 60.0f, 100.0f);
    check_link_phase(mirrorLeft, 0, 60.0f, &g_models[0]);
    check_link_phase(mirrorLeft + 1, 0, 220.0f, &g_models[0]);
    assert(g_models[mirrorLeft].scale.x == -1.0f);
    assert(g_models[mirrorLeft + 1].scale.x == -1.0f);
    assert(g_models[mirrorLeft].attr & HU3D_ATTR_CULL_FRONT);
    /* Reflected endpoints meet the original at both off-center seams. */
    assert(g_models[mirrorLeft].pos.x - (-20.0f) == g_models[0].pos.x - 20.0f);
    assert(g_models[mirrorLeft + 1].pos.x - 60.0f == g_models[0].pos.x + 60.0f);
    g_models[0].attr |= HU3D_ATTR_CULL_FRONT;
    mp6_widescreen_tile_mirror_x(0, -20.0f, 60.0f, 100.0f);
    assert(!(g_models[mirrorLeft].attr & HU3D_ATTR_CULL_FRONT));
    g_scale = 1.0f;
    mp6_widescreen_tile_mirror_x(0, -20.0f, 60.0f, 100.0f);
    assert(g_models[mirrorLeft].attr & HU3D_ATTR_DISPOFF);
    check_source_native(0);
    mp6_widescreen_tile_forget(0);

    check_companion_bounds();
    check_duplicate_groups();
    check_rigid_raster_replay_bounds();
    check_rigid_rt_only();
    check_rigid_material_bounds();
    puts("widescreen tile native probe: PASS");
    return 0;
}
