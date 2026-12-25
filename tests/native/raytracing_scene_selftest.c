#include "game/hu3d.h"
#include "game/omovl.h"
#include "datanum/filesel.h"
#include "mp6_rt_scene.h"
#include "mp6_grounding.h"
#include "mp6_water.h"
#include "mp6_ambient_occlusion.h"
#include "mp6_ao_foreground_policy.h"
#include "mp6_widescreen.h"
#include "parallel_for.h"
#include <aurora/gx_fog.h>

#include <assert.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

OMOVL omcurovl = -1;
s16 lbl_802C0278;
static const u32 file_ids[] = {
    DATANUM(0x970000, 36),
    0, /* Linked to model 0. */
    DATANUM(0x960000, 36),
    DATANUM(0x970000, 35),
    DATANUM(0x970000, 87),
    DATANUM(0x050000, 0),
    DATANUM(0x060000, 0),
    DATANUM(0x050000, 11),
    DATANUM(0x060000, 20),
    DATANUM(0x060000, 23),
    DATANUM(0x990000, 9),
    DATANUM(0xd70000, 4),
    DATANUM(0x110000, 27),
};
#define TEST_MODEL_COUNT (sizeof(file_ids) / sizeof(file_ids[0]))
static HSF_DATA assets[TEST_MODEL_COUNT];
static HU3D_MODEL models[HU3D_MODEL_MAX];
static int draw_root = -1;
static const HSF_OBJECT *rigid_objects[2];
static uint64_t rigid_epoch;
static unsigned rigid_jobs;
static float proxy_fade = 1.0f;

float mp6_widescreen_native_fade_model(int model)
{
    return model == 3 ? proxy_fade : 1.0f;
}

static const HSF_FACE *margin;
int mp6_widescreen_native_batch(const HSF_OBJECT *object, const HSF_FACE *first, int count)
{
    (void)object;
    if (margin && first == margin) return 0;
    if (margin && count > 1 && first + 1 == margin) return 1;
    return count;
}

uint64_t mp6_widescreen_rigid_rt_epoch(const HU3D_MODEL *model, const HSF_OBJECT *object)
{
    (void)model;
    return object == rigid_objects[0] || object == rigid_objects[1] ? rigid_epoch : 0;
}

void mp6_parallel_for(int count, Mp6ParallelJob job, void *context)
{
    rigid_jobs += count;
    for (int i = count; i-- > 0;) job(i, context);
}

static int orthographic;
static int ground_decal;
static int ray_shadows = 1;
static int scene_enabled = 1;

HU3D_MODEL *Hu3DData = models;
HU3D_CAMERA Hu3DCamera[16];
HU3D_LIGHT Hu3DGlobalLight[8];
HU3D_LIGHT lbl_80261674[48];
HU3D_TEXANIM Hu3DTexAnimData[256];
HU3D_TEXSCROLL Hu3DTexScrData[16];
HU3D_SHADOW *Hu3DShadow;
HU3D_SHADOW Hu3DShadowBuf[HU3D_CAM_MAX];
BOOL Hu3DShadowF;
s16 shadowNum;
Mtx Hu3DCameraMtx = {{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}};
Mtx lbl_80261424 = {{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}};
s16 Hu3DCameraNo;
HSF_SCENE FogData;
BOOL lbl_802C0184;
float lbl_802C0190 = 1.0f, lbl_802C018C = 0.5f, lbl_802C0188 = 1.0f;
long mp6_tick_count;

/* Same SDK aliases as the production Aurora bridge. */
u32 PSMTXInvXpose(const Mtx src, Mtx out) { return C_MTXInvXpose(src, out); }
u32 PSMTXInverse(const Mtx src, Mtx out) { return C_MTXInverse(src, out); }
void PSMTXConcat(const Mtx a, const Mtx b, Mtx out) { C_MTXConcat(a, b, out); }
void mtxRotCat(Mtx dst, float x, float y, float z) { assert(x == 0 && y == 0 && z == 0); }
void mtxScaleCat(Mtx dst, float x, float y, float z)
{
    for (unsigned row = 0; row < 3; ++row) {
        dst[row][0] *= x;
        dst[row][1] *= y;
        dst[row][2] *= z;
    }
}
void PSVECAdd(const Vec *a, const Vec *b, Vec *out) { C_VECAdd(a, b, out); }
void PSVECCrossProduct(const Vec *a, const Vec *b, Vec *out) { C_VECCrossProduct(a, b, out); }
float PSVECDotProduct(const Vec *a, const Vec *b) { return C_VECDotProduct(a, b); }

int mp6_rt_active(void) { return scene_enabled; }
int mp6_rt_lighting_active(void) { return ray_shadows; }
static int diffuse_enabled;
int mp6_rt_gi_enabled(void) { return diffuse_enabled; }
static int pbr_enabled;
int mp6_rt_pbr_enabled(void) { return diffuse_enabled && pbr_enabled; }
static int ambient_enabled;
int mp6_enh_ambient_occlusion(void) { return 0; }
int mp6_rt_ao_active(void) { return ambient_enabled; }
static int native_projection = 1;
int mp6_rt_stock_map(void) { return native_projection; }
int mp6_rt_shadows_enabled(void) { return ray_shadows; }
int mp6_event_matches(const char *key, const char *value) { return 0; }
static unsigned fixture_generation;
static uint64_t fixture_asset_epoch = 1;
uint32_t mp6_fi_model_generation(int model) { return model + 100 + fixture_generation; }
uint64_t mp6_fi_model_asset_epoch(void) { return fixture_asset_epoch; }
int mp6_fi_capture_root_model(void) { return draw_root; }
static float test_projection_x = 1.7320508f;
void GXGetProjectionv(float *projection)
{
    const float view[7] = {orthographic ? 1.0f : 0.0f, test_projection_x, 0, 1.7320508f};
    memcpy(projection, view, sizeof(view));
}
static int pose_needed = 1;
int mp6_fi_rt_pose_needed(void) { return pose_needed; }
static uint32_t replay_position = UINT32_MAX;
static uint32_t replay_texture = UINT32_MAX;
static unsigned texture_queries;
static float test_texture_matrix[2][4] = {{1, 0, 0, 0}, {0, 1, 0, 0}};
int mp6_fi_rt_texture_transform(float matrix[2][4], uint32_t *index)
{
    ++texture_queries;
    memcpy(matrix, test_texture_matrix, sizeof(test_texture_matrix));
    *index = replay_texture;
    return 1;
}
static unsigned ground_file[HU3D_MODEL_MAX];
void mp6_ground_board_asset(HU3D_MODELID model, unsigned file)
{
    assert((unsigned)model < HU3D_MODEL_MAX);
    ground_file[model] = file;
}
int mp6_ground_is_decal(HU3D_MODEL *model, HSF_OBJECT *object) { return ground_decal; }
int mp6_ground_is_background(HU3D_MODEL *model, HSF_OBJECT *object) { return 0; }
HuVecF *mp6_ground_vertices(HU3D_MODEL *model, HSF_OBJECT *object)
{
    return object->mesh.vertex->positions;
}

static HSF_FACE face = {
    .type = 2, .index = {{.vertex = 0}, {.vertex = 1}, {.vertex = 2}},
};
static HuVecF positions[] = {{0, 0, 0}, {1, 0, 0}, {0, 1, 0}};
static HSF_BUFFER vertices = {.count = 3, .positions = positions};
static HSF_CONSTDATA state;
static HSF_MATERIAL material;
static HSF_OBJECT panel = {
    .name = "panel", .constData = &state,
    .mesh = {.vertex = &vertices, .material = &material},
};
static HSF_OBJECT rod = {
    .name = "rod", .constData = &state,
    .mesh = {.vertex = &vertices, .material = &material},
};

static Mp6RtSceneSnapshot *take_scene(void)
{
    const Mp6AoView view = {.camera = 0};
    return mp6_rt_scene_take(&view, 0, 0);
}

static int submit(int model)
{
    HU3D_DRAW_OBJ draw = {
        .model = &models[model],
        .object = assets[model].root,
        .matrix = {{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, -10}},
    };
    assert(mp6_rt_scene_capturing());
    return mp6_rt_scene_submit(&draw, &face, 1, 0, 0, replay_position);
}

static void test_selector_cards(int diagnostics)
{
    const u32 file_picker_models[] = {
        FILESEL_HSF_BOOK, FILESEL_HSF_BACKGROUND, FILESEL_HSF_SIORI, FILESEL_HSF_SIORI_MOJI,
        FILESEL_HSF_DATA_SELECT, FILESEL_HSF_SIORI_HIKARI, FILESEL_HSF_SIORI_HIKARI2, FILESEL_HSF_OBJ1,
    };
    mp6_rt_scene_camera_begin(0);
    for (size_t i = 0; i < sizeof(file_picker_models) / sizeof(file_picker_models[0]); ++i) {
        mp6_rt_scene_classify_asset(2, file_picker_models[i]);
        assert(mp6_rt_scene_ui_model(&models[2]));
        assert(!submit(2));
    }
    assert(!take_scene());
    mp6_rt_scene_classify_asset(2, file_ids[2]);

    mp6_rt_scene_camera_begin(0);
    submit(0);
    submit(1);
    assert(take_scene() == NULL);

    mp6_rt_scene_camera_begin(0);
    for (int model = 0; model < 5; ++model) submit(model);
    Mp6RtSceneSnapshot *scene = take_scene();
    assert(scene && scene->triangle_count == 3 && scene->caster_count == 3);
    assert(scene->dump_tick == (diagnostics ? mp6_tick_count : -1));
    assert(scene->casters[0].model == 2 && scene->casters[1].model == 3 && scene->casters[2].model == 4);
    if (diagnostics) {
        assert(strcmp(scene->casters[0].object, "panel") == 0);
        assert(strcmp(scene->casters[1].object, "panel") == 0);
        assert(strcmp(scene->casters[2].object, "rod") == 0);
        assert(!scene->casters[0].flags && !scene->casters[1].flags);
        assert(scene->casters[2].flags == (MP6_RT_CASTER_TWILA_STAFF | MP6_RT_CASTER_QA_OBJECT));
    } else {
        for (size_t i = 0; i < scene->caster_count; ++i) {
            assert(!scene->casters[i].flags && !scene->casters[i].object[0]);
        }
    }
    mp6_rt_scene_release(scene);
}

static void test_board_camera_culled_mesh(void)
{
    HSF_MATERIAL mesh_material = {0};
    HSF_CONSTDATA mesh_state = {0};
    HSF_OBJECT mesh = {
        .flags = HSF_MATERIAL_DISPOFF, .constData = &mesh_state,
        .mesh = {.vertex = &vertices, .material = &mesh_material},
    };
    HU3D_DRAW_OBJ draw = {
        .model = &models[2], .object = &mesh,
        .matrix = {{1, 0, 0, 55}, {0, 1, 0, 0}, {0, 0, 1, -10}},
    };
    mp6_rt_scene_camera_begin(0);
    mp6_rt_scene_submit_culled_caster(&draw, &face, 1, 0, 0, 1);
    assert(!take_scene()); /* The display flag alone can be authored. */

    mp6_rt_scene_camera_begin(0);
    mesh_state.attr = MP6_RT_CONST_CAMERA_CULLED;
    mesh_material.flags = HSF_MATERIAL_DISPOFF;
    mp6_rt_scene_submit_culled_caster(&draw, &face, 1, 0, 0, 1);
    assert(!take_scene()); /* The material's visibility still applies. */

    mp6_rt_scene_camera_begin(0);
    mesh_material.flags = 0;
    mp6_rt_scene_submit_culled_caster(&draw, &face, 1, 0, 0, 1);
    const Mp6RtSceneSnapshot *scene = take_scene();
    assert(scene && scene->triangle_count == 1 && scene->casters[0].flags == MP6_RT_CASTER_CAMERA_CULLED);
    assert(!scene->receivers[0].lightMask && (mesh.flags & HSF_MATERIAL_DISPOFF));
    mp6_rt_scene_release(scene);
}

static void test_gameplay_guides_are_not_world_casters(void)
{
    const uint32_t guides[] = {
        DATANUM(0x3f0000, 24), DATANUM(0x3f0000, 47),
        DATANUM(0x410000, 20),
        DATANUM(0x570000, 7),
        DATANUM(0x660000, 26), DATANUM(0x660000, 27),
        DATANUM(0x6d0000, 4), DATANUM(0xa40000, 38), DATANUM(0xa40000, 49),
        DATANUM(0xa40000, 50), DATANUM(0xa50000, 49), DATANUM(0xd60000, 6),
        /* Rope and dessert pointers, menu gloves and selector cards. */
        0x88000e, 0x880013, 0x8b002b, 0x940008, 0x950013, 0x960014, 0x97001a,
        0x980060, 0x990009, 0x9a000e, 0x9a008f, 0x9d0031, 0xa2004a, 0xbe0008,
        0x94001b, 0x95001a, 0x960019, 0x970024, 0x9a0015, 0x9c0024, 0xbe0002,
    };
    mp6_rt_scene_camera_begin(0);
    for (size_t i = 0; i < sizeof(guides) / sizeof(guides[0]); ++i) {
        mp6_rt_scene_classify_asset(2, guides[i]);
        assert(mp6_rt_scene_ui_model(&models[2]));
        assert(submit(2) == MP6_RT_RECEIVER_NONE);
    }
    mp6_rt_scene_classify_asset(2, 0x9a008e); /* Solo's falling coins */
    assert(!mp6_rt_scene_ui_model(&models[2]));
    /* Battle Bridge's tie-break display uses the die followed by ten digits. */
    for (int entry = 62; entry <= 74; ++entry) {
        mp6_rt_scene_classify_asset(2, DATANUM(0x9c0000, entry));
        if (entry == 62 || entry == 74) {
            assert(!mp6_rt_scene_ui_model(&models[2]));
        } else {
            assert(mp6_rt_scene_ui_model(&models[2]));
            assert(submit(2) == MP6_RT_RECEIVER_NONE);
        }
    }
    /* Decathlon Park's score graphics must not shade other rows. */
    for (int entry = 3; entry <= 31; ++entry) {
        mp6_rt_scene_classify_asset(2, DATANUM(0x9e0000, entry));
        if (entry < 5 || entry == 31) {
            assert(!mp6_rt_scene_ui_model(&models[2]));
        } else {
            assert(mp6_rt_scene_ui_model(&models[2]));
            assert(submit(2) == MP6_RT_RECEIVER_NONE);
        }
    }
    /* Keep the whole Speak Up grid on screen, including flipped tiles
     * and feedback. The presenters, desks and trophy still cast. */
    const int quiz_art[] = {16, 17, 18, 19, 23, 24, 25, 26, 47, 48, 49, 74, 95, 96, 97};
    const int quiz_set[] = {0, 1, 2, 15, 20, 22, 27, 46, 50, 66, 73, 75, 82, 94, 98, 99};
    for (size_t i = 0; i < sizeof(quiz_art) / sizeof(quiz_art[0]); ++i) {
        mp6_rt_scene_classify_asset(2, DATANUM(0xa20000, quiz_art[i]));
        assert(mp6_rt_scene_ui_model(&models[2]));
        assert(submit(2) == MP6_RT_RECEIVER_NONE);
    }
    for (size_t i = 0; i < sizeof(quiz_set) / sizeof(quiz_set[0]); ++i) {
        mp6_rt_scene_classify_asset(2, DATANUM(0xa20000, quiz_set[i]));
        assert(!mp6_rt_scene_ui_model(&models[2]));
    }
    /* The photo is between the stage and the first house model. */
    mp6_rt_scene_classify_asset(2, DATANUM(0xa50000, 48));
    assert(!mp6_rt_scene_ui_model(&models[2]));
    mp6_rt_scene_classify_asset(2, DATANUM(0xa50000, 50));
    assert(!mp6_rt_scene_ui_model(&models[2]));
    /* Party Results has separate models for score graphics and the star
     * awarded to the player. Check the adjacent entries in each range. */
    const int result_icons[] = {58, 59, 60, 63, 64, 65, 66, 67, 68, 69, 70, 71, 72, 73, 79, 80, 81};
    const int result_neighbors[] = {57, 61, 62, 74, 78, 82};
    for (size_t i = 0; i < sizeof(result_icons) / sizeof(result_icons[0]); ++i) {
        mp6_rt_scene_classify_asset(2, DATANUM(0x980000, result_icons[i]));
        assert(mp6_rt_scene_ui_model(&models[2]));
        assert(submit(2) == MP6_RT_RECEIVER_NONE);
    }
    for (size_t i = 0; i < sizeof(result_neighbors) / sizeof(result_neighbors[0]); ++i) {
        mp6_rt_scene_classify_asset(2, DATANUM(0x980000, result_neighbors[i]));
        assert(!mp6_rt_scene_ui_model(&models[2]));
    }
    /* The clue eyes are a separate run between the result floor and the
     * trees. The gemstone follows the trees. */
    for (int entry = 10; entry <= 21; ++entry) {
        const int eyes = entry >= 11 && entry <= 15;
        mp6_rt_scene_classify_asset(2, DATANUM(0x7a0000, entry));
        assert(mp6_rt_scene_ui_model(&models[2]) == eyes);
        if (eyes) assert(submit(2) == MP6_RT_RECEIVER_NONE);
    }
    for (int entry = 0; entry <= 25; ++entry) {
        const int label = (entry >= 3 && entry <= 11) || (entry >= 15 && entry <= 23);
        mp6_rt_scene_classify_asset(2, DATANUM(0x7d0000, entry));
        assert(mp6_rt_scene_ui_model(&models[2]) == label);
        if (label) assert(submit(2) == MP6_RT_RECEIVER_NONE);
    }
    /* The timer housings, gate and first colored block are physical.
     * The meter fills, markers, glove and scoreboard are separate. */
    for (int entry = 13; entry <= 28; ++entry) {
        const int guide = entry == 14 || entry == 16 || entry == 20 || entry == 21 ||
                          (entry >= 25 && entry <= 27);
        mp6_rt_scene_classify_asset(2, DATANUM(0x890000, entry));
        assert(mp6_rt_scene_ui_model(&models[2]) == guide);
        if (guide) assert(submit(2) == MP6_RT_RECEIVER_NONE);
    }
    assert(!take_scene());

    /* The lit room, actor and menu sets remain in world space. */
    const uint32_t scenery[] = {
        0x3f0016, 0x3f0017, 0x3f002d, 0x3f002e, /* Jump and launch clouds */
        0x880000, 0x880003, 0x940017, 0x950000, 0x9a0002, 0x9d0000,
    };
    for (size_t i = 0; i < sizeof(scenery) / sizeof(scenery[0]); ++i) {
        mp6_rt_scene_classify_asset(2, scenery[i]);
        assert(!mp6_rt_scene_ui_model(&models[2]));
    }
    mp6_rt_scene_camera_begin(0);
    mp6_rt_scene_classify_asset(2, DATANUM(0x6d0000, 3));
    mp6_rt_scene_classify_asset(3, DATANUM(0x6d0000, 9));
    assert(!mp6_rt_scene_ui_model(&models[2]) && !mp6_rt_scene_ui_model(&models[3]));
    submit(2);
    submit(3);
    Mp6RtSceneSnapshot *scene = take_scene();
    assert(scene && scene->triangle_count == 2 && scene->caster_count == 2);
    mp6_rt_scene_release(scene);
    mp6_rt_scene_classify_asset(2, file_ids[2]);
    mp6_rt_scene_classify_asset(3, file_ids[3]);
}

static void test_hidden_serving_pieces(void)
{
    Mp6RtSceneSnapshot *scene;
    /* Lids above the kitchen cannot cast. The first visible step of
     * the drop and a different prop at the same height still can. */
    const OMOVL previous = omcurovl;
    HSF_OBJECT *lid = assets[2].root;
    char *old_name = lid->name;
    const float old_y = models[2].pos.y;
    omcurovl = DLL_m680dll;
    mp6_rt_scene_camera_begin(0);
    lid->name = "m680_cover";
    models[2].pos.y = 800;
    submit(2);
    models[2].pos.y = 743;
    submit(2);
    assert(!take_scene());
    mp6_rt_scene_camera_begin(0);
    models[2].pos.y = 728;
    submit(2);
    scene = take_scene();
    assert(scene && scene->triangle_count == 1);
    mp6_rt_scene_release(scene);
    mp6_rt_scene_camera_begin(0);
    lid->name = "m680_obon_ok";
    models[2].pos.y = 800;
    submit(2);
    scene = take_scene();
    assert(scene && scene->triangle_count == 1);
    mp6_rt_scene_release(scene);
    models[2].pos.y = old_y;
    const float old_time = models[2].motWork.time;
    /* At the covered pose both kinds of tray remain visible. The
     * contents only participate before covering and on reveal. */
    char *parts[] = {"m680_cake", "m680_bom", "m680_obon_ok", "m680_obon_ng", "m680_cover"};
    for (int part = 0; part < 5; ++part) {
        lid->name = parts[part];
        for (int step = 0; step <= 2; ++step) {
            models[2].motWork.time = step * 5.0f;
            mp6_rt_scene_camera_begin(0);
            submit(2);
            scene = take_scene();
            if (part < 2 && step == 1) {
                assert(!scene);
            } else {
                assert(scene && scene->triangle_count == 1);
                mp6_rt_scene_release(scene);
            }
        }
    }
    models[2].motWork.time = old_time;
    lid->name = old_name;
    omcurovl = previous;
}

static void test_widescreen_scenery(OMOVL overlay)
{
    const OMOVL previous = omcurovl;
    HSF_FACE faces[2] = {face, face};
    HU3D_DRAW_OBJ draw = {
        .model = &models[2], .object = &panel,
        .matrix = {{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, -10}},
    };
    omcurovl = overlay;
    margin = faces + 1;
    mp6_rt_scene_camera_begin(0);
    mp6_rt_scene_submit(&draw, faces, 2, 0, 0, 7);
    assert(!mp6_rt_scene_submit(&draw, margin, 1, 0, 0, 8));
    Mp6RtSceneSnapshot *scene = take_scene();
    assert(scene && scene->triangle_count == 1);
    mp6_rt_scene_release(scene);
    margin = NULL;
    omcurovl = previous;
}

static void test_miracle_book_card(void)
{
    const OMOVL previous = omcurovl;
    HSF_CONSTDATA card_state = {.attr = MP6_RT_CONST_SMOOTH_CONVEX};
    HSF_OBJECT card = panel;
    card.constData = &card_state;
    /* A folded card can have one half facing each way in one batch. */
    HSF_FACE halves[2] = {face, face};
    halves[1].index[1].vertex = 2;
    halves[1].index[2].vertex = 1;
    HU3D_DRAW_OBJ draw = {
        .model = &models[2], .object = &card,
        .matrix = {{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, -10}},
    };
    omcurovl = DLL_miraclebookdll;
    for (int turn = 0; turn < 2; ++turn) {
        draw.matrix[0][0] = turn ? -1 : 1;
        mp6_rt_scene_camera_begin(0);
        mp6_rt_scene_submit(&draw, halves, 2, 0, 0, 7);
        Mp6RtSceneSnapshot *scene = take_scene();
        assert(scene && scene->triangle_count == 1);
        assert(scene->replay_triangles[0].position_index[1] == (turn ? 1 : 2));
        mp6_rt_scene_release(scene);
    }
    omcurovl = previous;
}

static void test_lift_leapers_finish(void)
{
    const OMOVL previous = omcurovl;
    HuVecF points[622] = {0};
    memcpy(points, positions, sizeof(positions));
    memcpy(points + 292, positions, sizeof(positions));
    HSF_BUFFER buffer = {.count = 622, .positions = points};
    HSF_OBJECT goal = panel;
    goal.name = "4st_obj00";
    goal.mesh.vertex = &buffer;
    HSF_FACE mixed[] = {face, face, face};
    for (int i = 0; i < 3; ++i) mixed[1].index[i].vertex += 292;
    HU3D_DRAW_OBJ draw = {
        .model = &models[2], .object = &goal,
        .matrix = {{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, -10}},
    };
    omcurovl = DLL_m618dll;
    for (int pass = 0; pass < 2; ++pass) {
        mp6_rt_scene_camera_begin(0);
        mp6_rt_scene_submit(&draw, mixed, 3, 0, 0, 7);
        Mp6RtSceneSnapshot *scene = take_scene();
        assert(scene && scene->triangle_count == (pass ? 3 : 1));
        assert(scene->replay_triangles[0].position_index[0] == (pass ? 0 : 292));
        mp6_rt_scene_release(scene);
        goal.name = "other";
    }
    omcurovl = previous;
}

static void test_capture_owns_local_replay_geometry(void)
{
    replay_position = 7;
    mp6_rt_scene_camera_begin(0);
    submit(2);
    Mp6RtSceneSnapshot *scene = take_scene();
    replay_position = UINT32_MAX;
    assert(scene && scene->triangle_count == 1 && scene->replay_triangles);
    assert(scene->casters[0].replay_position == 7);
    assert(scene->casters[0].position_array == (uintptr_t)positions);
    assert(scene->replay_triangles[0].position_index[1] == 2);
    positions[2].y = 10;
    assert(scene->replay_triangles[0].position[1][1] == 1);
    positions[2].y = 1;

    /* An exact-tick recording still has valid load ordinals and the same
     * ray geometry. A subsequent replayable tick can use local data again. */
    replay_position = 7;
    pose_needed = 0;
    mp6_rt_scene_camera_begin(0);
    submit(2);
    Mp6RtSceneSnapshot *tick = take_scene();
    assert(tick && tick->triangle_count == 1 && !tick->replay_triangles);
    assert(tick->casters[0].replay_position == 7);
    assert(!memcmp(scene->triangles, tick->triangles, sizeof(*tick->triangles)));
    assert(!memcmp(scene->receivers, tick->receivers, sizeof(*tick->receivers)));
    mp6_rt_scene_release(tick);
    pose_needed = 1;
    mp6_rt_scene_camera_begin(0);
    submit(2);
    Mp6RtSceneSnapshot *next = take_scene();
    assert(next && next->triangle_count == 1 && next->replay_triangles);
    assert(!memcmp(scene->replay_triangles, next->replay_triangles, sizeof(*next->replay_triangles)));
    mp6_rt_scene_release(next);
    replay_position = UINT32_MAX;
    mp6_rt_scene_release(scene);
}

static void test_board_ui_models_and_projection(void)
{
    mp6_rt_scene_camera_begin(0);
    for (int model = 5; model <= 10; ++model) submit(model);
    assert(!take_scene());

    mp6_rt_scene_camera_begin(0);
    orthographic = 1;
    submit(11);
    orthographic = 0;
    submit(11);
    Mp6RtSceneSnapshot *scene = take_scene();
    assert(scene && scene->caster_count == 1 && scene->casters[0].model == 11);
    mp6_rt_scene_release(scene);
}

static void test_screen_guide_and_staff(int diagnostics)
{
    draw_root = 12;
    mp6_rt_scene_mark_ui(draw_root, 1);
    mp6_rt_scene_camera_begin(0);
    submit(draw_root);
    submit(4);
    assert(!take_scene());

    mp6_rt_scene_mark_ui(draw_root, 0);
    mp6_rt_scene_camera_begin(0);
    submit(draw_root);
    submit(4);
    draw_root = -1;
    Mp6RtSceneSnapshot *scene = take_scene();
    assert(scene && scene->caster_count == 2);
    const unsigned flags = diagnostics ? MP6_RT_CASTER_TWILA_STAFF | MP6_RT_CASTER_QA_OBJECT : 0;
    assert(scene->casters[1].flags == flags && !scene->casters[1].object[0]);
    mp6_rt_scene_release(scene);
}

static void test_ui_role_is_per_instance(void)
{
    HSF_DATA *const saved_asset = models[3].hsf;
    models[3].hsf = models[2].hsf;
    mp6_rt_scene_mark_ui(2, 1);
    models[3].attr = models[2].attr; /* Hu3DModelLink copies the role. */
    assert(mp6_rt_scene_ui_model(&models[2]) && mp6_rt_scene_ui_model(&models[3]));

    mp6_rt_scene_camera_begin(0);
    submit(2);
    submit(3);
    assert(!take_scene());

    models[3].attr = 0; /* A reused slot begins with new model attributes. */
    mp6_rt_scene_classify_asset(3, file_ids[2]);
    assert(mp6_rt_scene_ui_model(&models[2]) && !mp6_rt_scene_ui_model(&models[3]));
    mp6_rt_scene_camera_begin(0);
    submit(2);
    submit(3);
    Mp6RtSceneSnapshot *scene = take_scene();
    assert(scene && scene->caster_count == 1 && scene->casters[0].model == 3);
    mp6_rt_scene_release(scene);

    mp6_rt_scene_mark_ui(2, 0);
    assert(!mp6_rt_scene_ui_model(&models[2]));
    models[3].hsf = saved_asset;
}

static void test_scan_budget_recovers(void)
{
    const size_t rgba_bytes = 1024 * 1024 * 4;
    uint8_t *pixels = malloc(5 * rgba_bytes);
    assert(pixels);
    memset(pixels, 255, 5 * rgba_bytes);
    HSF_BITMAP bitmaps[5];
    for (int i = 0; i < 5; ++i) {
        bitmaps[i] = (HSF_BITMAP){.dataFmt = 6, .sizeX = 1024, .sizeY = 1024, .data = pixels + i * rgba_bytes};
    }
    HSF_ATTRIBUTE attribute = {0};
    s32 attribute_index = 0;
    material.attr = &attribute_index;
    material.attrNum = 1;
    panel.mesh.attribute = &attribute;

    mp6_rt_scene_camera_begin(0);
    for (int i = 0; i < 5; ++i) {
        attribute.bitmap = &bitmaps[i];
        submit(2);
    }
    Mp6RtSceneSnapshot *scene = take_scene();
    assert(scene && scene->triangle_count == 4);
    mp6_rt_scene_release(scene);

    mp6_rt_scene_camera_begin(0);
    submit(2);
    scene = take_scene();
    assert(scene && scene->triangle_count == 1);
    mp6_rt_scene_release(scene);
    ++fixture_asset_epoch;
    free(pixels);
}

static int near(float a, float b)
{
    return fabsf(a - b) < 0.00001f;
}

static void test_linked_cutout_atlas_lifetime(void)
{
    uint8_t pixels[32] = {0x01};
    uint8_t palette[] = {0x00, 0, 0x80, 0};
    uint8_t replacement[] = {0x80, 0, 0x00, 0};
    HSF_BITMAP bitmap = {.data = pixels, .palData = (void *)palette, .sizeX = 4, .sizeY = 4,
                         .dataFmt = 10, .pixSize = 4, .palSize = 2};
    HSF_ATTRIBUTE attribute = {.bitmap = &bitmap, .textureEnable = 1, .colorCombineMode = 1};
    s32 index = 0;
    HSF_MATERIAL masked = {.attr = &index, .attrNum = 1};
    HuVec2f uv[] = {{0, 0}, {1, 0}, {0, 1}};
    HSF_BUFFER st = {.count = 3, .data = uv};
    HSF_OBJECT object = {.flags = HSF_MATERIAL_DISABLE_ZWRITE, .constData = &state,
                         .mesh = {.vertex = &vertices, .st = &st, .material = &masked, .attribute = &attribute}};
    HU3D_DRAW_OBJ draw = {.model = &models[2], .object = &object,
                         .matrix = {{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, -10}}};
    HU3D_MODEL linked = models[3];
    models[3].linkMdlId = 2;
    models[3].hsf = models[2].hsf;
    assert(mp6_fi_model_generation(2) != mp6_fi_model_generation(3));

    mp6_rt_scene_camera_begin(0);
    mp6_rt_scene_submit(&draw, &face, 1, 0, 0, UINT32_MAX);
    draw.model = &models[3];
    mp6_rt_scene_submit(&draw, &face, 1, 0, 0, UINT32_MAX);
    bitmap.palData = (void *)replacement;
    mp6_rt_scene_submit(&draw, &face, 1, 0, 0, UINT32_MAX);
    /* Same addresses recycled after a model lifetime transition or restore. */
    ++fixture_asset_epoch;
    replacement[0] = 0x40;
    pixels[0] = 0x10;
    mp6_rt_scene_submit(&draw, &face, 1, 0, 0, UINT32_MAX);
    const Mp6RtSceneSnapshot *scene = take_scene();
    assert(scene && scene->triangle_count == 4 && scene->opacity_mask_count == 3);
    assert(scene->opacity_texel_count == 48);
    assert(scene->masked_triangles[0].maskIndex == 0 && scene->masked_triangles[1].maskIndex == 0);
    assert(scene->masked_triangles[2].maskIndex == 1 && scene->masked_triangles[3].maskIndex == 2);
    assert(scene->opacity_texels[0] == 0 && scene->opacity_texels[1] == 255);
    assert(scene->opacity_texels[16] == 255 && scene->opacity_texels[17] == 0);
    assert(scene->opacity_texels[32] == 0 && scene->opacity_texels[33] == 146);
    mp6_rt_scene_release(scene);

    /* Repeat a camera-visible C4 cutout across snapshots. Edits to the last
     * tile and the palette must reach the next capture immediately, including
     * an in-place edit with no model lifetime transition. A worker can still
     * own the earlier atlas while those bytes and the cache are retired. */
    uint8_t sheet[64 * 64 / 2];
    memset(sheet, 0x01, sizeof(sheet));
    bitmap.sizeX = bitmap.sizeY = 64;
    bitmap.data = sheet;
    bitmap.palData = (void *)palette;
    const Mp6RtSceneSnapshot *held = NULL;
    for (int frame = 0; frame < 7; ++frame) {
        if (frame == 3) sheet[sizeof(sheet) - 1] = 0x10;
        if (frame == 4) palette[2] = 0x40;
        if (frame == 5) {
            ++fixture_asset_epoch;
            palette[0] = 0x80;
            palette[2] = 0x00;
        }
        draw.model = &models[2 + (frame & 1)];
        mp6_rt_scene_camera_begin(0);
        mp6_rt_scene_submit(&draw, &face, 1, 0, 0, UINT32_MAX);
        scene = take_scene();
        assert(scene && scene->opacity_texel_count == 4096 && scene->opacity_mask_count == 1);
        const unsigned alpha0 = frame < 5 ? 0 : 255;
        const unsigned alpha1 = frame < 4 ? 255 : frame == 4 ? 146 : 0;
        for (unsigned i = 0; i < 4096; ++i) {
            const unsigned reversed = (frame >= 3 && i >= 4094);
            assert(scene->opacity_texels[i] == (((i & 1) ^ reversed) ? alpha1 : alpha0));
        }
        if (frame == 2) held = scene;
        else mp6_rt_scene_release(scene);
    }
    mp6_rt_scene_drop_storage();
    assert(held && held->opacity_texels[4094] == 0 && held->opacity_texels[4095] == 255);
    mp6_rt_scene_release(held);
    models[3] = linked;
    ++fixture_asset_epoch;
}

static void test_cutout_capacity_fallback(void)
{
    uint8_t leaf[32] = {0x80};
    uint8_t invisible[32] = {0};
    uint8_t blended[32] = {0x40};
    /* Only the last pixel of the last RGBA8 tile passes the cutoff. */
    uint8_t sparse[64 * 64 * 4] = {[64 * 64 * 4 - 64 + 30] = 255};
    uint8_t cmpr[32] = {[4] = 0xc0};
    uint8_t uninspected_transparent[32] = {0};
    uint8_t uninspected_blended[32] = {0x40};
    HSF_BITMAP maps[] = {
        {.data = leaf, .sizeX = 4, .sizeY = 4, .dataFmt = 5},
        {.data = invisible, .sizeX = 4, .sizeY = 4, .dataFmt = 5},
        {.data = blended, .sizeX = 4, .sizeY = 4, .dataFmt = 5},
        {.data = sparse, .sizeX = 64, .sizeY = 64, .dataFmt = 6},
        {.data = cmpr, .sizeX = 8, .sizeY = 8, .dataFmt = 7},
        {.data = uninspected_transparent, .sizeX = 4, .sizeY = 4, .dataFmt = 5},
        {.data = uninspected_blended, .sizeX = 4, .sizeY = 4, .dataFmt = 5},
    };
    HSF_ATTRIBUTE attribute = {.textureEnable = 1, .colorCombineMode = 1};
    s32 index = 0;
    HSF_MATERIAL masked = {.attr = &index, .attrNum = 1};
    HuVec2f uv[] = {{0, 0}, {1, 0}, {0, 1}};
    HSF_BUFFER st = {.count = 3, .data = uv};
    HSF_OBJECT object = {.constData = &state, .mesh = {.vertex = &vertices, .st = &st,
                         .material = &masked, .attribute = &attribute}};
    HU3D_DRAW_OBJ draw = {.model = &models[2], .object = &object,
                         .matrix = {{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, -10}}};

    /* Keep the three seeded bitmaps in separate cache slots from the
     * 4 MiB scan buffers. Otherwise a heap buffer can randomly evict the
     * invisible cutout before its fallback is tested. In a 32 KiB aligned
     * span their low slot bits differ even after the address hash folds. */
    const size_t rgba_bytes = 1024 * 1024 * 4;
    const size_t alignment = 32 * 1024;
    uint8_t *storage = malloc(4 * rgba_bytes + alignment + 3 * sizeof(leaf));
    assert(storage);
    uint8_t *seed = storage + (-(uintptr_t)storage & (alignment - 1));
    for (unsigned i = 0; i < 3; ++i) {
        memcpy(seed + i * sizeof(leaf), maps[i].data, sizeof(leaf));
        maps[i].data = seed + i * sizeof(leaf);
    }
    uint8_t *budget = seed + 3 * sizeof(leaf);

    /* Seed exact alpha classifications for one visible cutout, a completely
     * transparent cutout, and intermediate alpha without a hard threshold. */
    mp6_rt_scene_camera_begin(0);
    for (unsigned i = 0; i < 3; ++i) {
        object.flags = i < 2 ? HSF_MATERIAL_DISABLE_ZWRITE : 0;
        attribute.bitmap = &maps[i];
        mp6_rt_scene_submit(&draw, &face, 1, 0, 0, UINT32_MAX);
    }
    Mp6RtSceneSnapshot *scene = take_scene();
    assert(scene && scene->triangle_count == 1 && scene->opacity_mask_count == 1);
    mp6_rt_scene_release(scene);

    memset(budget, 255, 4 * rgba_bytes);
    /* An opaque class is kept while a bitmap's bytes are unchanged, and the
     * allocator may hand back the address of the all-white bitmaps freed
     * above. These have to be scanned: give each a green byte of its own
     * (byte 32 of an RGBA8 tile is G; alpha stays 255). */
    for (unsigned i = 0; i < 4; ++i) budget[i * rgba_bytes + 32] = (uint8_t)(0x40 + i);
    HSF_BITMAP opaque = {.sizeX = 1024, .sizeY = 1024, .dataFmt = 6};
    mp6_rt_scene_camera_begin(0);
    object.flags = 0;
    attribute.bitmap = &opaque;
    for (unsigned i = 0; i < 4; ++i) {
        opaque.data = budget + i * rgba_bytes;
        mp6_rt_scene_submit(&draw, &face, 1, 0, 0, UINT32_MAX);
    }
    /* No scan bytes remain. Retain the known cutout across model generations
     * and retain first-use hard/binary sources, even when sparsely covered. */
    draw.model = &models[3];
    for (unsigned i = 0; i < sizeof(maps) / sizeof(maps[0]); ++i) {
        object.flags = i == 2 || i == 4 || i == 6 ? 0 : HSF_MATERIAL_DISABLE_ZWRITE;
        attribute.bitmap = &maps[i];
        draw.matrix[0][3] = 10 + i;
        mp6_rt_scene_submit(&draw, &face, 1, 0, 0, UINT32_MAX);
    }
    scene = take_scene();
    assert(scene && scene->triangle_count == 8 && !scene->opacity_mask_count && !scene->masked_triangles);
    assert(scene->triangles[4].position[0][0] == 10);
    assert(scene->triangles[5].position[0][0] == 13);
    assert(scene->triangles[6].position[0][0] == 14);
    assert(scene->triangles[7].position[0][0] == 15);
    mp6_rt_scene_release(scene);

    /* Capacity fallback is transient. Decode the sparse mask, and drop the
     * formerly unknown hard source once proved fully transparent. */
    object.flags = HSF_MATERIAL_DISABLE_ZWRITE;
    attribute.bitmap = &maps[3];
    mp6_rt_scene_camera_begin(0);
    mp6_rt_scene_submit(&draw, &face, 1, 0, 0, UINT32_MAX);
    attribute.bitmap = &maps[5];
    mp6_rt_scene_submit(&draw, &face, 1, 0, 0, UINT32_MAX);
    scene = take_scene();
    assert(scene && scene->triangle_count == 1 && scene->opacity_mask_count == 1);
    assert(scene->masked_triangles[0].maskIndex == 0);
    assert(scene->opacity_texel_count == 4096 && scene->opacity_texels[0] == 0 && scene->opacity_texels[4095] == 255);
    mp6_rt_scene_release(scene);

    /* Fill the actual mask record limit while remaining far below the scan
     * limit. A new supported source is proved but cannot get a mask slot. */
    const size_t textures = MP6RT_MAX_OPACITY_MASKS + 1;
    uint8_t *tiny = calloc(textures, sizeof(leaf));
    assert(tiny);
    HSF_BITMAP cutout = maps[0];
    attribute.bitmap = &cutout;
    object.flags = HSF_MATERIAL_DISABLE_ZWRITE;
    mp6_rt_scene_camera_begin(0);
    for (size_t i = 0; i < textures; ++i) {
        uint8_t *data = tiny + i * sizeof(leaf);
        data[0] = 0x80;
        cutout.data = data;
        mp6_rt_scene_submit(&draw, &face, 1, 0, 0, UINT32_MAX);
    }
    scene = take_scene();
    assert(scene && scene->triangle_count == textures && scene->opacity_mask_count == textures - 1);
    assert(scene->masked_triangles[textures - 2].maskIndex == textures - 2);
    assert(scene->masked_triangles[textures - 1].maskIndex == MP6_RT_OPAQUE_MASK);
    mp6_rt_scene_release(scene);
    ++fixture_asset_epoch;
    free(tiny);
    free(storage);
}

static void test_cutout_capture(void)
{
    HuVecF corners[] = {{0, 0, 0}, {1, 0, 0}, {0, 1, 0}, {1, 1, 0}};
    HuVec2f uv[] = {{0.1f, 0.2f}, {0.5f, 0.2f}, {0.1f, 0.9f}, {0.5f, 0.9f}};
    HSF_BUFFER corner_buffer = {.count = 4, .data = corners};
    HSF_BUFFER st_buffer = {.count = 4, .data = uv};
    int8_t packed[][3] = {{0, 0, 64}};
    HSF_BUFFER normal_buffer = {.count = 1, .data = packed};
    HSF_FACE quad = {.type = 3, .index = {
        {.vertex = 0, .st = 0}, {.vertex = 1, .st = 1},
        {.vertex = 2, .st = 2}, {.vertex = 3, .st = 3},
    }};
    uint8_t rgb5a3[32] = {0x00, 0, 0x40, 0, 0x70, 0, 0x80, 0};
    HSF_BITMAP leaf = {.dataFmt = 5, .sizeX = 4, .sizeY = 4, .data = rgb5a3};
    HSF_ATTRIBUTE attribute = {.bitmap = &leaf, .textureEnable = 1, .colorCombineMode = 1, .wrapS = 1};
    s32 attribute_index = 0;
    HSF_MATERIAL leaf_material = {.pass = 1, .vtxMode = 1, .attrNum = 1, .attr = &attribute_index};
    HSF_CONSTDATA leaf_draw = {0};
    HSF_OBJECT object = {.name = "ha10", .flags = HSF_MATERIAL_DISABLE_ZWRITE, .constData = &leaf_draw,
        .mesh = {.vertex = &corner_buffer, .normal = &normal_buffer, .st = &st_buffer,
                 .material = &leaf_material, .attribute = &attribute}};
    HU3D_DRAW_OBJ draw = {
        .model = &models[2], .object = &object,
        .matrix = {{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, -10}},
    };
    models[2].lightBit = 1;
    Hu3DGlobalLight[0] = (HU3D_LIGHT){
        .type = 1, .dir = {0, 0, -1}, .color = {255, 255, 255, 255},
    };
    panel.mesh = (HSF_MESH){.vertex = &vertices, .material = &material};
    material = (HSF_MATERIAL){0};
    replay_position = UINT32_MAX;
    replay_texture = 37;
    test_texture_matrix[0][0] = -2;
    test_texture_matrix[0][2] = 0.25f;
    test_texture_matrix[0][3] = 0.75f;
    test_texture_matrix[1][1] = 0.5f;
    mp6_rt_scene_camera_begin(0);
    submit(2);
    assert(mp6_rt_scene_submit(&draw, &quad, 1, 0, 0, replay_position));
    assert(mp6_rt_scene_submit(&draw, &quad, 1, 0, 0, replay_position));
    attribute.flag = 0x40;
    assert(mp6_rt_scene_submit(&draw, &quad, 1, 0, 0, replay_position));
    object.flags = 0;
    assert(!mp6_rt_scene_submit(&draw, &quad, 1, 0, 0, replay_position)); /* Ordinary blended pass. */
    object.flags = HSF_MATERIAL_DISABLE_ZWRITE | HSF_MATERIAL_REFLECTMODEL;
    assert(!mp6_rt_scene_submit(&draw, &quad, 1, 0, 0, replay_position));
    object.flags = HSF_MATERIAL_DISABLE_ZWRITE;
    assert(!mp6_rt_scene_submit(&draw, &quad, 1, 0.4f, 0, replay_position));
    mp6_rt_scene_mark_ui(2, 1);
    assert(!mp6_rt_scene_submit(&draw, &quad, 1, 0, 0, replay_position));
    mp6_rt_scene_mark_ui(2, 0);
    mp6_rt_scene_preserve_sample_colors(0);
    Mp6RtSceneSnapshot *scene = take_scene();
    assert(scene && scene->triangle_count == 7 && scene->caster_count == 4);
    assert(scene->preserve_sample_colors);
    assert(scene->opacity_mask_count == 2 && scene->opacity_texel_count == 16);
    const Mp6RtOpacityMask *masks = scene->opacity_masks;
    assert(masks[0].texelOffset == 0 && masks[1].texelOffset == 0);
    assert(masks[0].width == 4 && masks[0].height == 4);
    assert(masks[0].wrapS == GX_REPEAT && masks[0].wrapT == GX_CLAMP);
    assert(masks[0].filter == GX_LINEAR && masks[1].filter == GX_NEAR);
    assert(masks[0].compare0 == GX_GEQUAL && masks[0].compare1 == GX_GEQUAL);
    assert(masks[0].reference0 == 128 && masks[0].reference1 == 128 && masks[0].operation == GX_AOP_OR);
    assert(scene->masked_triangles[0].maskIndex == MP6_RT_OPAQUE_MASK);
    assert(scene->masked_triangles[1].maskIndex == 0 && scene->masked_triangles[4].maskIndex == 0);
    assert(scene->masked_triangles[5].maskIndex == 1);
    assert(scene->casters[1].replay_texture == 37 && scene->casters[0].replay_texture == UINT32_MAX);
    assert(scene->casters[1].replay_position == UINT32_MAX);
    assert(near(scene->masked_triangles[1].uv[0][0], 0.8f) &&
           near(scene->masked_triangles[1].uv[1][1], 0.45f) &&
           near(scene->masked_triangles[1].uv[2][0], 0));
    assert(near(scene->masked_triangles[2].uv[0][1], 0.45f) &&
           near(scene->masked_triangles[2].uv[1][1], 0.1f) &&
           near(scene->masked_triangles[2].uv[2][0], 0.8f));
    assert(near(scene->replay_triangles[1].uv[2][0], 0.5f));
    assert(scene->receivers[1].lightMask == 1);
    Mp6RtWritableGeometry geometry;
    const Mp6RtSceneSnapshot *clone = mp6_rt_scene_clone(scene, &geometry);
    assert(clone && clone->masked_triangles != scene->masked_triangles);
    assert(clone->preserve_sample_colors);
    assert(clone->opacity_masks == masks && clone->opacity_texels == scene->opacity_texels);
    geometry.masked_triangles[1].uv[0][0] = 42.0f;
    assert(near(scene->masked_triangles[1].uv[0][0], 0.8f));
    mp6_rt_scene_release(scene);
    memset(rgb5a3, 0, sizeof(rgb5a3));
    ++fixture_asset_epoch;
    assert(clone->opacity_texels[0] == 0 && clone->opacity_texels[1] == 146 &&
           clone->opacity_texels[2] == 255 && clone->opacity_texels[3] == 255);
    mp6_rt_scene_release(clone);

    mp6_rt_scene_camera_begin(0);
    submit(2);
    st_buffer.count = 1;
    assert(!mp6_rt_scene_submit(&draw, &quad, 1, 0, 0, replay_position));
    scene = take_scene();
    assert(scene && scene->triangle_count == 1 && !scene->masked_triangles);
    assert(!scene->opacity_texel_count && !scene->opacity_mask_count &&
           !scene->opacity_texels && !scene->opacity_masks);
    mp6_rt_scene_release(scene);

    /* A projected artwork texture does not fill holes in the base cutout. */
    st_buffer.count = 4;
    rgb5a3[4] = 0x70;
    ++fixture_asset_epoch;
    models[2].projBit = 1;
    mp6_rt_scene_camera_begin(0);
    assert(mp6_rt_scene_submit(&draw, &quad, 1, 0, 0, replay_position) == MP6_RT_RECEIVER_BAKED);
    scene = take_scene();
    assert(scene && scene->triangle_count == 2 && scene->has_shadow_only_receivers);
    assert(scene->opacity_mask_count == 1 && scene->masked_triangles[0].maskIndex == 0);
    assert(scene->opacity_texels[0] == 0 && scene->opacity_texels[2] == 255);
    assert(scene->receivers[0].attenuation == MP6RT_RECEIVER_SHADOW_ONLY);
    mp6_rt_scene_release(scene);
    models[2].projBit = 0;

    /* Clean Team's mop fringe blends onto the floor without writing
     * depth. Only the opaque texels can block rays. */
    HSF_DATA *original = models[2].hsf;
    HSF_DATA mop = {.object = &object, .objectNum = 1, .root = &object};
    models[2].hsf = &mop;
    object.type = HSF_OBJ_MESH;
    object.flags = 0;
    mp6_rt_scene_classify_asset(2, 0x680011);
    mp6_rt_scene_camera_begin(0);
    assert(mp6_rt_scene_submit(&draw, &quad, 1, 0, 0, replay_position) == MP6_RT_RECEIVER_NONE);
    scene = take_scene();
    assert(scene && scene->triangle_count == 2 && !scene->receivers[0].lightMask);
    assert(scene->opacity_mask_count == 1 && scene->masked_triangles[0].maskIndex == 0);
    assert(scene->opacity_masks[0].reference0 == 128);
    assert(scene->opacity_texels[0] == 0 && scene->opacity_texels[2] == 255);
    mp6_rt_scene_release(scene);
    /* Ball Dozers casts from the visible wood, while the peg tops
     * receive the original projection. A collision hull cannot opt in. */
    object.name = "obs_n_kui";
    object.flags = 0;
    mp6_rt_scene_classify_asset(2, 0x56000e);
    assert(!object.flags);
    mp6_rt_scene_classify_asset(2, 0x56000d);
    assert(mp6_rt_surface_role(leaf_draw.attr) == MP6_RT_CONST_NATIVE_PROJECTOR);
    mp6_rt_scene_camera_begin(0);
    assert(!mp6_rt_scene_projected_material(&draw, &leaf_material, 0));
    assert(mp6_rt_scene_submit(&draw, &quad, 1, 0, 0, replay_position) == MP6_RT_RECEIVER_NONE);
    scene = take_scene();
    assert(scene && scene->triangle_count == 2 && !scene->receivers[0].lightMask);
    assert(scene->opacity_mask_count == 1 && scene->opacity_masks[0].reference0 == 128);
    mp6_rt_scene_release(scene);
    leaf_draw.attr = 0;
    object.name = "ha10";
    models[2].hsf = original;

    leaf_material.pass = 0;
    object.flags = 0;
    /* Four selector rows in the first block, all selectors in opaque mode
     * in the second block, and one valid column in the final tile. */
    uint8_t cmpr[64] = {
        [3] = 1, [4] = 0xc0, [5] = 0x30, [6] = 0x0c, [7] = 0x03,
        [8] = 1, [12] = 0xff, [13] = 0xff, [14] = 0xff, [15] = 0xff,
        [36] = 0xc0, [55] = 0xc0,
    };
    HSF_BITMAP leaves = {.dataFmt = 7, .sizeX = 9, .sizeY = 8, .data = cmpr};
    HSF_BITMAP old_opaque = {.dataFmt = 4, .sizeX = 4, .sizeY = 4, .data = rgb5a3};
    HU3D_ATTR_ANIM work = {.attr = 1 << 3, .bitMapPtr = &leaves};
    attribute.bitmap = &old_opaque;
    attribute.animWorkP = &work;
    mp6_rt_scene_camera_begin(0);
    assert(mp6_rt_scene_submit(&draw, &quad, 1, 0, 0, replay_position));
    scene = take_scene();
    assert(scene && scene->triangle_count == 2 && scene->opacity_mask_count == 1);
    assert(scene->opacity_masks[0].reference0 == 1 && scene->opacity_masks[0].operation == GX_AOP_AND);
    assert(scene->opacity_texel_count == 9 * 8);
    for (unsigned y = 0; y < 8; ++y) {
        for (unsigned x = 0; x < 9; ++x) {
            const int transparent = (x == y && y < 4) || (x == 8 && (y == 0 || y == 7));
            assert(scene->opacity_texels[y * 9 + x] == (transparent ? 0 : 255));
        }
    }
    mp6_rt_scene_release(scene);

    /* Culled foliage uses the same UV/alpha values as a real draw and does
     * not borrow whichever TEX0 matrix was last loaded by a visible mesh. */
    attribute.scale = (HuVec2f){2.0f, 0.5f};
    attribute.trans = (HuVec2f){0.25f, -0.5f};
    const float leaf_uv[2][4] = {{0.5f, 0, 0, -0.25f}, {0, 2.0f, 0, 0.5f}};
    memcpy(test_texture_matrix, leaf_uv, sizeof(leaf_uv));
    draw.matrix[0][3] = 55.0f;
    mp6_rt_scene_camera_begin(0);
    assert(mp6_rt_scene_submit(&draw, &quad, 1, 0, 0, replay_position));
    const Mp6RtSceneSnapshot *visible = take_scene();
    assert(visible && visible->triangle_count == 2 && visible->receivers[0].lightMask == 1);
    memset(test_texture_matrix, 0, sizeof(test_texture_matrix));
    const unsigned before = texture_queries;
    mp6_rt_scene_camera_begin(0);
    assert(mp6_rt_scene_culled_world(&draw));
    mp6_rt_scene_submit_culled_caster(&draw, &quad, 1, 0, 0, 1);
    scene = take_scene();
    assert(scene && scene->triangle_count == visible->triangle_count && scene->opacity_mask_count == 1);
    assert(memcmp(scene->triangles, visible->triangles, 2 * sizeof(*scene->triangles)) == 0);
    assert(memcmp(scene->masked_triangles, visible->masked_triangles, 2 * sizeof(*scene->masked_triangles)) == 0);
    assert(!scene->light_count && !scene->receivers[0].lightMask && before == texture_queries);
    assert(scene->casters[0].flags == MP6_RT_CASTER_CAMERA_CULLED);
    assert(scene->casters[0].replay_texture == UINT32_MAX);
    mp6_rt_scene_release(scene);
    mp6_rt_scene_release(visible);
    models[2].lightBit = 0;
    replay_position = replay_texture = UINT32_MAX;
    const float identity[2][4] = {{1, 0, 0, 0}, {0, 1, 0, 0}};
    memcpy(test_texture_matrix, identity, sizeof(identity));
}

static void test_culled_world_capture(void)
{
    HU3D_DRAW_OBJ draw = {
        .model = &models[2], .object = &panel,
        .matrix = {{1, 0, 0, 55}, {0, 1, 0, 0}, {0, 0, 1, -10}},
    };
    mp6_rt_scene_camera_begin(0);
    ray_shadows = 0;
    assert(!mp6_rt_scene_culled_world(&draw)); /* Outside the AO reach. */
    test_projection_x = 0.7f;
    assert(mp6_rt_scene_culled_world(&draw));  /* The widescreen projection reaches farther. */
    test_projection_x = 1.7320508f;
    ray_shadows = 1;
    assert(mp6_rt_scene_culled_world(&draw));  /* In reach of direct shadow rays. */
    draw.matrix[0][3] = 500;
    assert(!mp6_rt_scene_culled_world(&draw));
    draw.matrix[0][3] = 55;
    mp6_rt_scene_mark_ui(2, 1);
    assert(!mp6_rt_scene_culled_world(&draw));
    mp6_rt_scene_mark_ui(2, 0);

    mp6_rt_scene_submit_culled_caster(&draw, &face, 1, 0, 0, 1);
    const Mp6RtSceneSnapshot *scene = take_scene();
    assert(scene && scene->caster_count == 1 && scene->triangle_count == 1);
    assert(scene->casters[0].flags == MP6_RT_CASTER_CAMERA_CULLED);
    assert(scene->triangles[0].position[0][0] == 55 && !scene->receivers[0].lightMask);
    assert(scene->casters[0].replay_position == UINT32_MAX);
    mp6_rt_scene_release(scene);
}

static void player_timing(HU3D_MODELID model, HU3D_MOTIONID motion, BOOL lag)
{
    (void)model;
    (void)motion;
    (void)lag;
}

static void test_receiver_capture(void)
{
    const int model = 2;
    const HU3D_MODEL saved_model = models[model];
    const HSF_MATERIAL saved_material = material;
    const HSF_FACE saved_face = face;
    HSF_BUFFER *const saved_normals = panel.mesh.normal;
    const int saved_skin = assets[model].cenvNum;
    const HU3D_LIGHT saved3 = Hu3DGlobalLight[3], saved4 = Hu3DGlobalLight[4];
    HU3D_DRAW_OBJ draw = {
        .model = &models[model],
        .object = &panel,
        .matrix = {{2, 0, 0, 9}, {0, 4, 0, 6}, {0, 0, -8, -10}},
    };
    int8_t packed[][3] = {{-64, 64, 0}, {0, 0, 64}, {0, 64, 0}};
    HSF_BUFFER normals = {.count = 3, .data = packed};
    panel.mesh.normal = &normals;
    assets[model].cenvNum = 0;
    material = (HSF_MATERIAL){.vtxMode = 1, .litColor = {100, 99, 75}};
    models[model].ambR = 0.8f;
    models[model].ambG = 0.75f;
    models[model].ambB = 1.0f;
    models[model].lightBit = 1u << 3;
    Hu3DGlobalLight[3] = (HU3D_LIGHT){
        .type = 2, .func = GX_DA_MEDIUM, .pos = {1, 2, 3},
        .cutoff = 10.0f, .brightness = 0.5f, .color = {64, 128, 255, 255},
    };
    Hu3DGlobalLight[4] = Hu3DGlobalLight[3];
    face.index[0].normal = 0;
    face.index[1].normal = 1;
    face.index[2].normal = 2;

    mp6_rt_scene_camera_begin(0);
    mp6_rt_scene_submit(&draw, &face, 1, 0, 0, replay_position);
    Mp6RtSceneSnapshot *first = take_scene();
    assert(first && first->triangle_count == 1 && first->light_count == 1);
    assert(!first->has_shadow_only_receivers && !first->has_authored_shadow_receivers);
    assert(!first->shadow_tint[0] && near(first->shadow_tint[3], 128.f / 255.f));
    assert(first->lights[0].slot == 3 && first->lights[0].kind == MP6_RT_LIGHT_POINT);
    assert(near(first->lights[0].color[0], 64.0f/255.0f));
    assert(near(first->lights[0].color[1], 128.0f/255.0f));
    assert(near(first->lights[0].color[2], 1.0f));
    assert(near(first->lights[0].dist_atten[0], 1.0f));
    assert(near(first->lights[0].dist_atten[1], 0.05f));
    assert(near(first->lights[0].dist_atten[2], 0.005f));
    const Mp6RtReceiver *receiver = first->receivers;
    assert(receiver->lightMask == (1u << 3) && receiver->attenuation == MP6_RT_ATTENUATION_SPOT);
    assert(near(receiver->ambient[0], 80.0f / 255.0f));
    assert(near(receiver->ambient[1], 37.0f / 255.0f));
    assert(near(receiver->ambient[2], 75.0f / 255.0f));
    assert(near(receiver->normal[0][0], -2.0f / sqrtf(5.0f)));
    assert(near(receiver->normal[0][1], 1.0f / sqrtf(5.0f)));
    assert(near(receiver->normal[1][1], 1.0f));
    assert(near(receiver->normal[2][2], -1.0f));
    assert(!first->global_illumination && !receiver->diffuse && !receiver->pbr);

    /* Actor fill must leave the light pool and the scene key untouched. */
    const OMOVL saved_overlay = omcurovl;
    const unsigned saved_flags = panel.flags;
    const struct { OMOVL overlay; int timed; unsigned flags; int baked; int actor; } cases[] = {
        {DLL_m602dll, 1, 0, 0, 1},
        {DLL_m602dll, 0, MP6_HSF_SPECTATOR, 0, 1},
        {DLL_m602dll, 0, MP6_HSF_SPECTATOR, 1, 1},
        {DLL_m602dll, 0, 0, 0, 0},
        {DLL_m601dll, 1, 0, 0, 1},
        {DLL_m681dll, 1, 0, 0, 1},
        {DLL_m644dll, 1, MP6_HSF_TIMED_PROP, 0, 0},
        {DLL_w01dll, 1, 0, 0, 0},
        {DLL_mdseldll, 1, 0, 0, 0},
    };
    for (unsigned i = 0; i < sizeof(cases) / sizeof(*cases); ++i) {
        omcurovl = cases[i].overlay;
        panel.flags = saved_flags | cases[i].flags;
        models[model].timingHook = cases[i].timed ? player_timing : NULL;
        material.vtxMode = cases[i].baked ? 0 : 1;
        mp6_rt_scene_camera_begin(0);
        int kind = mp6_rt_scene_submit(&draw, &face, 1, 0, 0, replay_position);
        assert(kind == (cases[i].baked ? MP6_RT_RECEIVER_BAKED : MP6_RT_RECEIVER_RELIGHT));
        const Mp6RtCharacterLayer layer = !(cases[i].flags & MP6_HSF_SPECTATOR) ? MP6_RT_LAYER_NONE :
            (cases[i].baked ? MP6_RT_LAYER_OVER_CHARACTER : MP6_RT_LAYER_CLEAR);
        if (layer) mp6_rt_scene_character_layer(0, layer);
        mp6_rt_scene_character_layer(1, MP6_RT_LAYER_OVER_CHARACTER);
        const Mp6RtSceneSnapshot *lit = take_scene();
        assert(lit && lit->triangle_count == 1 && lit->light_count == 1);
        assert(lit->character_layer == layer);
        if (layer) {
            Mp6RtWritableGeometry geometry;
            const Mp6RtSceneSnapshot *pose = mp6_rt_scene_clone(lit, &geometry);
            assert(pose && pose->character_layer == layer);
            mp6_rt_scene_release(pose);
        }
        assert(lit->receivers[0].lightMask == receiver->lightMask);
        assert(!!(lit->receivers[0].attenuation & MP6RT_RECEIVER_CHARACTER_FILL) == cases[i].actor);
        assert(!memcmp(lit->lights, first->lights, sizeof(*lit->lights)));
        mp6_rt_scene_release(lit);
    }
    material.vtxMode = 1;
    models[model].timingHook = saved_model.timingHook;
    panel.flags = saved_flags;
    omcurovl = saved_overlay;

    /* Throw Me a Bone uses the scene switch in sunlight. Individual
     * models can request the same combiner stage, and the two switches
     * together still select a single 2x stage. */
    const unsigned saved_attr = models[model].attr;
    for (int flags = 1; flags <= 3; ++flags) {
        lbl_802C0184 = flags & 1;
        models[model].attr = saved_attr | ((flags & 2) ? (1u << 28) : 0);
        mp6_rt_scene_camera_begin(0);
        assert(mp6_rt_scene_submit(&draw, &face, 1, 0, 0, replay_position) == MP6_RT_RECEIVER_RELIGHT);
        const Mp6RtSceneSnapshot *scaled = take_scene();
        assert(scaled && scaled->triangle_count == 1);
        const Mp6RtReceiver *r = scaled->receivers;
        assert(r->attenuation == (MP6_RT_ATTENUATION_SPOT | MP6RT_RECEIVER_COLOR_SCALE_2));
        assert(!memcmp(r->ambient, receiver->ambient, sizeof(r->ambient)));
        mp6_rt_scene_release(scaled);
    }
    lbl_802C0184 = 0;
    models[model].attr = saved_attr;

    /* An off-screen draw can precede the first visible light. Its surface
     * returns colored light without becoming a new camera receiver. */
    diffuse_enabled = 1;
    material.color[0] = 255;
    material.color[1] = 128;
    material.color[2] = 0;
    mp6_rt_scene_camera_begin(0);
    mp6_rt_scene_submit_culled_caster(&draw, &face, 1, 0, 0, 1);
    mp6_rt_scene_submit(&draw, &face, 1, 0, 0, replay_position);
    const Mp6RtSceneSnapshot *lit = take_scene();
    assert(lit && lit->global_illumination && lit->triangle_count == 2 && lit->light_count == 1);
    assert(!lit->receivers[0].lightMask && lit->receivers[1].lightMask == 8);
    assert(!lit->receivers[0].pbr && !lit->receivers[1].pbr);
    assert(lit->receivers[0].diffuse == 0x080040ff && lit->receivers[1].diffuse == 0x080040ff);
    assert(!memcmp(lit->receivers[0].normal, receiver->normal, sizeof(receiver->normal)));
    assert(!memcmp(&lit->receivers[1], receiver, offsetof(Mp6RtReceiver, diffuse)));
    /* Interpolated and game-tick frames must light the same surfaces. */
    Mp6RtWritableGeometry gi_geometry;
    const Mp6RtSceneSnapshot *gi_pose = mp6_rt_scene_clone(lit, &gi_geometry);
    assert(gi_pose && gi_pose->global_illumination);
    assert(!memcmp(gi_pose->receivers, lit->receivers, 2 * sizeof(*lit->receivers)));
    mp6_rt_scene_release(gi_pose);
    mp6_rt_scene_release(lit);

    pbr_enabled = 1;
    mp6_rt_scene_camera_begin(0);
    mp6_rt_scene_submit_culled_caster(&draw, &face, 1, 0, 0, 1);
    mp6_rt_scene_submit(&draw, &face, 1, 0, 0, replay_position);
    lit = take_scene();
    assert(lit && lit->triangle_count == 2 && !lit->receivers[0].lightMask);
    assert(lit->receivers[0].pbr == (MP6RT_MATERIAL_PBR | 173u));
    assert(lit->receivers[0].pbr == lit->receivers[1].pbr);
    assert(lit->receivers[0].diffuse == 0x080040ff);
    mp6_rt_scene_release(lit);

    /* A black physical surface reflects the light through its dielectric
     * lobe, even off camera. A quiz silhouette must stay ink black. */
    const OMOVL before_quiz = omcurovl;
    material.color[0] = material.color[1] = 0;
    lbl_802C0184 = 1;
    for (int clue = 0; clue <= 1; ++clue) {
        omcurovl = clue ? DLL_micquizishidll : DLL_m650dll;
        mp6_rt_scene_camera_begin(0);
        mp6_rt_scene_submit_culled_caster(&draw, &face, 1, 0, 0, 1);
        mp6_rt_scene_submit(&draw, &face, 1, 0, 0, replay_position);
        lit = take_scene();
        assert(lit && lit->triangle_count == 2);
        for (unsigned i = 0; i < 2; ++i) {
            const Mp6RtReceiver *r = &lit->receivers[i];
            assert(r->attenuation & MP6RT_RECEIVER_COLOR_SCALE_2);
            assert(r->pbr == (clue ? 0u : MP6RT_MATERIAL_PBR | 173u));
            assert(r->diffuse == (clue ? 0u : 0x08000000u));
        }
        mp6_rt_scene_release(lit);
    }
    omcurovl = before_quiz;
    lbl_802C0184 = 0;
    material.color[0] = 255;
    material.color[1] = 128;
    pbr_enabled = 0;

    /* Validate tiled color decoding, not only the material register.
     * RGB565, planar RGBA8, a C4 TLUT and CMPR use distinct byte layouts. */
    uint8_t red[32] = {0}, green[64] = {0}, indices[32] = {0}, blue[] = {0, 31};
    uint8_t cmpr[32] = {0};
    for (unsigned i = 0; i < 16; ++i) {
        red[2 * i] = 0xf8;
        green[2 * i] = green[32 + 2 * i] = 255;
    }
    for (unsigned i = 0; i < 4; ++i) cmpr[i * 8] = 0xf8;
    HSF_BITMAP textures[] = {
        {.sizeX=4, .sizeY=4, .dataFmt=4, .pixSize=16, .data=red},
        {.sizeX=4, .sizeY=4, .dataFmt=6, .pixSize=32, .data=green},
        {.sizeX=8, .sizeY=8, .dataFmt=9, .pixSize=4, .data=indices, .palData=(uint16_t *)blue, .palSize=1},
        {.sizeX=8, .sizeY=8, .dataFmt=7, .pixSize=4, .data=cmpr},
    };
    const unsigned expected[] = {0x080000ff, 0x0800ff00, 0x08ff0000, 0x080000ff};
    HSF_ATTRIBUTE attr = {.textureEnable = 1, .colorCombineMode = 1};
    HSF_ATTRIBUTE *const original_attributes = panel.mesh.attribute;
    int attr_index = 0;
    panel.mesh.attribute = &attr;
    material.color[1] = material.color[2] = 255;
    material.attrNum = 1;
    material.attr = &attr_index;
    for (unsigned i = 0; i < sizeof(textures) / sizeof(*textures); ++i) {
        attr.bitmap = &textures[i];
        mp6_rt_scene_camera_begin(0);
        mp6_rt_scene_submit(&draw, &face, 1, 0, 0, replay_position);
        lit = take_scene();
        assert(lit && lit->triangle_count == 1 && lit->receivers[0].diffuse == expected[i]);
        mp6_rt_scene_release(lit);
    }
    /* Two colors in the same RGB565 texture must survive a UV transform,
     * a second draw, and the lifetime of the captured game tick. */
    ++fixture_asset_epoch;
    for (int i = 0; i < 16; ++i) {
        red[2 * i] = (i % 4 < 2) ? 0xf8 : 0;
        red[2 * i + 1] = (i % 4 < 2) ? 0 : 31;
    }
    HuVec2f samples[] = {{0, 0}, {1, 0}, {0, 1}};
    HSF_BUFFER sample_st = {.count = 3, .data = samples};
    panel.mesh.st = &sample_st;
    HSF_FACE mapped_face = face;
    for (int i = 0; i < 3; ++i) mapped_face.index[i].st = i;
    attr.bitmap = &textures[0];
    attr.wrapS = TRUE;
    attr.scale = (HuVec2f){2, 1};
    attr.trans = (HuVec2f){0.25f, 0};
    mp6_rt_scene_camera_begin(0);
    mp6_rt_scene_submit(&draw, &mapped_face, 1, 0, 0, replay_position);
    mp6_rt_scene_submit(&draw, &mapped_face, 1, 0, 0, replay_position);
    lit = take_scene();
    assert(lit && lit->diffuse_block_count == MP6RT_DIFFUSE_TILE_BLOCKS + 2);
    const Mp6RtSceneSnapshot *textured_pose = mp6_rt_scene_clone(lit, &gi_geometry);
    assert(textured_pose && textured_pose->diffuse_blocks == lit->diffuse_blocks);
    mp6_rt_scene_release(lit);
    const mp6rt_diffuse_block *blocks = textured_pose->diffuse_blocks;
    assert(blocks[1].word[0] == 255 && blocks[4].word[3] == 0xff0000);
    for (unsigned i = 0; i < 2; ++i) {
        const Mp6RtReceiver *surface = &textured_pose->receivers[i];
        assert(surface->diffuse == 0x08ffffff && surface->diffuseMap == MP6RT_DIFFUSE_TILE_BLOCKS + i + 1);
        const uint32_t *uv = blocks[surface->diffuseMap - 1].word;
        /* MDFaceDraw submits these corners in 0, 2, 1 order. */
        assert(uv[0] == (uint16_t)-256 && uv[1] == ((1024u << 16) | (uint16_t)-256) && uv[2] == 256);
        assert(uv[3] == (MP6RT_DIFFUSE_REPEAT_S | (MP6RT_DIFFUSE_TILE_BLOCKS + i)));
    }
    mp6_rt_scene_release(textured_pose);

    /* Signed coordinates and invalid UVs in one batch. The next draw
     * uses the same indices with the identity transform. */
    {
        HuVec2f uv[19] = {
            [0] = {0, 0}, [1] = {-0.0f, 0.0f}, [2] = {0.5f / 1024, -0.5f / 1024},
            [3] = {-1.5f / 1024, 2.5f / 1024}, [16] = {1, -1}, [17] = {1, 32}, [18] = {-1, -32}
        };
        HSF_BUFFER table = {.count = 19, .data = uv};
        panel.mesh.st = &table;
        HSF_FACE mapped[5] = {mapped_face, mapped_face, mapped_face, mapped_face, mapped_face};
        const int corners[5][3] = {{0, 16, 0}, {16, 0, 16}, {18, 16, 18}, {0, 17, 0}, {16, -1, 16}};
        for (unsigned f = 0; f < 5; ++f)
            for (unsigned i = 0; i < 3; ++i) mapped[f].index[i].st = corners[f][i];
        mp6_rt_scene_camera_begin(0);
        mp6_rt_scene_submit(&draw, mapped, 5, 0, 0, replay_position);
        attr.trans.x = 0;
        attr.scale.x = 1;
        mp6_rt_scene_submit(&draw, mapped, 5, 0, 0, replay_position);
        HSF_FACE ties = mapped_face;
        for (unsigned i = 0; i < 3; ++i) ties.index[i].st = i + 1;
        mp6_rt_scene_submit(&draw, &ties, 1, 0, 0, replay_position);
        attr.trans.x = 0.25f;
        attr.scale.x = 2;
        lit = take_scene();
        assert(lit && lit->triangle_count == 11 && lit->diffuse_block_count == MP6RT_DIFFUSE_TILE_BLOCKS + 11);
        const mp6rt_diffuse_block *mapping = lit->diffuse_blocks + MP6RT_DIFFUSE_TILE_BLOCKS;
        const uint32_t a = (uint16_t)-256, b = 0xfc000100u, c = 0x8000fd00u;
        const uint32_t packed[3][3] = {{a, a, b}, {b, b, a}, {c, c, b}};
        for (unsigned f = 0; f < 3; ++f) {
            assert(memcmp(mapping[f].word, packed[f], sizeof(packed[f])) == 0);
            assert(mapping[f].word[3] == (MP6RT_DIFFUSE_REPEAT_S | (MP6RT_DIFFUSE_TILE_BLOCKS + f)));
        }
        assert(mapping[3].word[0] && !mapping[3].word[1] && !mapping[3].word[2] && !mapping[3].word[3]);
        assert(memcmp(&mapping[3], &mapping[4], sizeof(*mapping)) == 0);
        assert(mapping[5].word[0] == 0 && mapping[5].word[1] == 0 && mapping[5].word[2] == 0xfc000400u);
        assert(mapping[7].word[0] == 0x8000fc00u && mapping[7].word[2] == 0xfc000400u);
        assert(memcmp(&mapping[3], &mapping[8], sizeof(*mapping)) == 0);
        assert(memcmp(&mapping[4], &mapping[9], sizeof(*mapping)) == 0);
        /* Both zeros pack as zero. Half steps round away from zero in 0, 2, 1 order. */
        assert(mapping[10].word[0] == 0 && mapping[10].word[1] == 0x0003fffeu &&
               mapping[10].word[2] == 0xffff0001u && mapping[10].word[3] != 0);
        mp6_rt_scene_release(lit);
        panel.mesh.st = &sample_st;
    }

    /* Ball Dozers shares a texture between the purple padding and
     * polished rail. Only the actual rail is an exposed conductor. */
    {
        const OMOVL previous = omcurovl;
        const HSF_OBJECT original = panel;
        const HSF_MATERIAL before = material;
        omcurovl = DLL_m627dll;
        textures[0].name = "waku";
        panel.name = "stage_si2";
        material.vtxMode = 2;
        assert(mp6_rt_scene_receiver_material(&draw, &mapped_face, 0) != MP6_RT_RECEIVER_RELIGHT);
        pbr_enabled = 1;
        for (int mode = 1; mode <= 2; ++mode) {
            panel.name = mode == 1 ? "stage_si1" : "stage_si2";
            material.vtxMode = mode;
            mp6_rt_scene_camera_begin(0);
            assert(mp6_rt_scene_submit(&draw, &mapped_face, 1, 0, 0, replay_position) == MP6_RT_RECEIVER_RELIGHT);
            lit = take_scene();
            assert(lit && lit->triangle_count == 1);
            const uint32_t pbr = lit->receivers->pbr;
            assert(pbr == (mode == 1 ? MP6RT_MATERIAL_PBR | 173u :
                MP6RT_MATERIAL_PBR | MP6RT_MATERIAL_METAL | 64u));
            mp6_rt_scene_release(lit);
        }
        material.invAlpha = 0.5f;
        assert(mp6_rt_scene_receiver_material(&draw, &mapped_face, 0) != MP6_RT_RECEIVER_RELIGHT);
        material.invAlpha = 0.0f;
        omcurovl = DLL_m607dll;
        textures[0].name = "mado_a_yoru";
        assert(mp6_rt_scene_receiver_material(&draw, &mapped_face, 0) == MP6_RT_RECEIVER_NONE);
        omcurovl = previous;
        panel = original;
        material = before;
        pbr_enabled = 0;
    }
    panel.mesh.st = NULL;
    ++fixture_asset_epoch;
    material.attrNum = 0;
    material.attr = NULL;
    panel.mesh.attribute = original_attributes;
    diffuse_enabled = 0;

    assets[model].cenvNum = 1;
    HuVecF skinned[] = {{0, 1, 0}, {0, 1, 0}, {-1, 0, 0}};
    normals.positions = skinned;
    material.vtxMode = 4;
    mp6_rt_scene_camera_begin(0);
    mp6_rt_scene_submit(&draw, &face, 1, 0, 0, replay_position);
    mp6_rt_scene_submit(&draw, &face, 1, 0, 2, replay_position);
    Mp6RtSceneSnapshot *second = take_scene();
    assert(second && second->triangle_count == 2);
    assert(second->receivers[0].attenuation == MP6_RT_ATTENUATION_SPOT);
    assert(near(second->receivers[0].normal[0][1], 1.0f));
    assert(near(second->receivers[0].normal[1][0], -1.0f));
    assert(!second->receivers[1].lightMask);

    Mp6RtWritableGeometry geometry;
    const Mp6RtSceneSnapshot *clone = mp6_rt_scene_clone(second, &geometry);
    assert(clone && clone->receivers != second->receivers);
    Mp6RtReceiver *cloned = geometry.receivers;
    assert(near(cloned->normal[1][0], -1.0f));
    cloned->normal[1][0] = 0;
    assert(near(second->receivers[0].normal[1][0], -1.0f));
    mp6_rt_scene_release(clone);
    mp6_rt_scene_release(second);
    mp6_rt_scene_release(first);
    models[model] = saved_model;
    material = saved_material;
    face = saved_face;
    panel.mesh.normal = saved_normals;
    assets[model].cenvNum = saved_skin;
    Hu3DGlobalLight[3] = saved3;
    Hu3DGlobalLight[4] = saved4;
}

static void test_deferred_rigid_capture(void)
{
    const HU3D_MODEL original_model = models[2];
    const HU3D_LIGHT original_light = Hu3DGlobalLight[3];
    Hu3DGlobalLight[3] = (HU3D_LIGHT){
        .type = 2, .func = GX_DA_MEDIUM, .pos = {1, 2, 3}, .cutoff = 10.0f,
        .brightness = 0.5f, .color = {64, 128, 255, 255},
    };
    models[2].lightBit = 1u << 3;
    HuVecF points[] = {{0, 0, 0}, {1, 0, 0}, {0, 1, 0}, {1, 1, 0}};
    int8_t packed[][3] = {{64, 0, 0}, {0, 64, 0}};
    HSF_BUFFER vertex = {.count = 4, .positions = points};
    HSF_BUFFER normal = {.count = 2, .data = packed};
    HSF_FACE faces[] = {
        {.type = 2, .index = {{.vertex = 0}, {.vertex = 1}, {.vertex = 2, .normal = 500}}},
        {.type = 3, .index = {{.vertex = 0}, {.vertex = 1, .normal = 1},
                              {.vertex = 2}, {.vertex = 3, .normal = 1}}},
    };
    HSF_BUFFER face_buffer = {.count = 2, .faces = faces};
    HSF_CONSTDATA constant = {.hookMdlId = -1};
    HSF_MATERIAL surface = {.vtxMode = 1, .litColor = {100, 99, 75}};
    HSF_OBJECT meshes[3] = {{0}};
    for (unsigned i = 0; i < 3; ++i) {
        meshes[i].type = HSF_OBJ_MESH;
        meshes[i].constData = &constant;
        meshes[i].mesh.vertex = &vertex;
        meshes[i].mesh.normal = &normal;
        meshes[i].mesh.face = &face_buffer;
        meshes[i].mesh.material = &surface;
    }
    rigid_objects[0] = &meshes[0];
    rigid_objects[1] = &meshes[1];
    HU3D_DRAW_OBJ draw = {
        .model = &models[2],
        .matrix = {{2, 0, 0, 9}, {0, 4, 0, 6}, {0, 0, -8, -10}},
    };

    /* Mixed triangle/quad batches share immutable backing. Ordinary draws
     * interleave with them; reverse the two jobs' execution order in the stub. */
    const Mp6RtSceneSnapshot *snapshots[2];
    for (unsigned mode = 0; mode < 2; ++mode) {
        rigid_epoch = mode;
        const unsigned before = rigid_jobs;
        mp6_rt_scene_camera_begin(0);
        for (unsigned i = 0; i < 17; ++i) {
            draw.matrix[0][3] = 9.0f + i;
            draw.matrix[1][1] = i & 1 ? -2.0f : 4.0f;
            if (i % 4 == 0) {
                draw.object = &meshes[2];
                assert(mp6_rt_scene_submit(&draw, faces + 1, 1, 0, 0, 100 + i) ==
                       MP6_RT_RECEIVER_RELIGHT);
            }
            draw.object = &meshes[i & 1];
            assert(mp6_rt_scene_submit(&draw, faces, 2, 0, 0, 20 + i) == MP6_RT_RECEIVER_RELIGHT);
        }
        /* All evaluated input must already be owned by the capture. */
        points[0].x = NAN;
        packed[0][0] = 0;
        faces[1].index[3].vertex = 0;
        snapshots[mode] = take_scene();
        points[0].x = 0;
        packed[0][0] = 64;
        faces[1].index[3].vertex = 3;
        assert(snapshots[mode] && snapshots[mode]->triangle_count == 61);
        assert(snapshots[mode]->caster_count == 22 && snapshots[mode]->light_count == 1);
        assert(snapshots[mode]->replay_triangles && !snapshots[mode]->receivers[2].lightMask);
        assert(rigid_jobs - before == (mode ? 2u : 0u));
    }
    const Mp6RtSceneSnapshot *original = snapshots[0], *deferred = snapshots[1];
    const size_t n = original->triangle_count;
    assert(!memcmp(original->triangles, deferred->triangles, n * sizeof(*original->triangles)));
    assert(!memcmp(original->receivers, deferred->receivers, n * sizeof(*original->receivers)));
    assert(!memcmp(original->replay_triangles, deferred->replay_triangles,
                   n * sizeof(*original->replay_triangles)));
    assert(!memcmp(original->casters, deferred->casters,
                   original->caster_count * sizeof(*original->casters)));

    /* A new capture can reuse the same addresses. If a certified asset now
     * contains NaN, abandon the partially built template and use the stock path. */
    const unsigned before = rigid_jobs;
    rigid_epoch = 2;
    points[3].x = NAN;
    mp6_rt_scene_camera_begin(0);
    for (unsigned i = 0; i < 2; ++i) {
        draw.object = &meshes[i];
        assert(mp6_rt_scene_submit(&draw, faces, 2, 0, 0, 80 + i) == MP6_RT_RECEIVER_NONE);
    }
    points[3].x = 1;
    const Mp6RtSceneSnapshot *invalid = take_scene();
    assert(invalid && invalid->triangle_count == 2 && !invalid->light_count);
    assert(rigid_jobs == before);
    mp6_rt_scene_release(invalid);

    mp6_rt_scene_drop_storage();
    assert(!memcmp(original->triangles, deferred->triangles, n * sizeof(*original->triangles)));
    mp6_rt_scene_release(original);
    mp6_rt_scene_release(deferred);
    rigid_objects[0] = rigid_objects[1] = NULL;
    rigid_epoch = 0;
    Hu3DGlobalLight[3] = original_light;
    models[2] = original_model;
}


static void test_deferred_rigid_live_colors(void)
{
    const HU3D_MODEL model_before = models[2];
    const HU3D_LIGHT light_before = Hu3DGlobalLight[3];
    HU3D_SHADOW *shadow_before = Hu3DShadow;
    const BOOL shadow_flag_before = Hu3DShadowF;
    const s16 shadow_count_before = shadowNum;
    models[2].lightBit = 1u << 3;
    models[2].attr |= HU3D_ATTR_SHADOW;
    Hu3DGlobalLight[3] = (HU3D_LIGHT){
        .type = 1, .dir = {0, 0, -1}, .color = {255, 255, 255, 255},
    };
    Hu3DShadow = &Hu3DShadowBuf[0];
    Hu3DShadowF = TRUE;
    shadowNum = 1;

    HSF_FACE color_face = {
        .type = 2, .index = {{.vertex = 0, .color = 0},
                             {.vertex = 1, .color = 1},
                             {.vertex = 2, .color = 2}},
    };
    int8_t packed[][3] = {{0, 0, 127}};
    GXColor tint[] = {{1, 2, 3, 255}, {4, 5, 6, 255}, {7, 8, 9, 255}};
    HSF_BUFFER normals = {.count = 1, .data = packed};
    HSF_BUFFER colors = {.count = 3, .colors = tint};
    HSF_BUFFER faces = {.count = 1, .faces = &color_face};
    HSF_CONSTDATA constant = {.attr = 1u << 10, .hookMdlId = -1};
    HSF_MATERIAL surface = {.vtxMode = 5};
    HSF_OBJECT object = {
        .type = HSF_OBJ_MESH, .constData = &constant,
        .mesh = {.vertex = &vertices, .normal = &normals, .color = &colors,
                 .face = &faces, .material = &surface},
    };
    HU3D_DRAW_OBJ draw = {
        .model = &models[2], .object = &object,
        .matrix = {{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, -10}},
    };
    rigid_objects[0] = &object;
    const Mp6RtSceneSnapshot *captured[2];
    for (unsigned certified = 0; certified < 2; ++certified) {
        rigid_epoch = certified;
        const unsigned jobs_before = rigid_jobs;
        mp6_rt_scene_camera_begin(0);
        for (unsigned i = 0; i < 6; ++i) {
            draw.matrix[0][3] = i;
            tint[2].a = i == 2 ? 17 : 255;
            colors.count = i == 3 ? 2 : 3;
            colors.colors = i == 4 ? NULL : tint;
            const int eligible = i < 2 || i == 5;
            assert(mp6_rt_scene_submit(&draw, &color_face, 1, 0, 0, 80 + i) ==
                   (eligible ? MP6_RT_RECEIVER_BAKED : MP6_RT_RECEIVER_NONE));
        }
        captured[certified] = take_scene();
        const Mp6RtSceneSnapshot *snapshot = captured[certified];
        assert(snapshot && snapshot->triangle_count == 6 && snapshot->caster_count == 6);
        assert(snapshot->replay_triangles && snapshot->light_count == 1);
        assert(rigid_jobs - jobs_before == (certified ? 1u : 0u));
        for (unsigned i = 0; i < 6; ++i) {
            const int eligible = i < 2 || i == 5;
            assert(snapshot->casters[i].first_triangle == i);
            assert(snapshot->casters[i].replay_position == 80 + i);
            assert(snapshot->caster_count == 6 && snapshot->casters[i].triangle_count == 1);
            assert(snapshot->casters[i].flags & MP6_RT_CASTER_AUTHORED_SHADOW);
            assert(!!(snapshot->casters[i].flags & MP6_RT_CASTER_AUTHORED_ONLY) == !eligible);
            assert(!!snapshot->receivers[i].lightMask == eligible);
        }
    }
    const Mp6RtSceneSnapshot *ordinary = captured[0], *deferred = captured[1];
    assert(!memcmp(ordinary->triangles, deferred->triangles, 6 * sizeof(*ordinary->triangles)));
    assert(!memcmp(ordinary->receivers, deferred->receivers, 6 * sizeof(*ordinary->receivers)));
    assert(!memcmp(ordinary->replay_triangles,
                   deferred->replay_triangles, 6 * sizeof(*ordinary->replay_triangles)));
    assert(!memcmp(ordinary->casters, deferred->casters, 6 * sizeof(*ordinary->casters)));
    assert(!memcmp(ordinary->lights, deferred->lights, sizeof(ordinary->lights)));

    /* Seed replay storage, then queue a cache hit from the previous capture.
     * A replacement model recycles the same local geometry during this capture. */
    const long old_tick = mp6_tick_count;
    unsigned before = rigid_jobs;
    ++mp6_tick_count;
    mp6_rt_scene_camera_begin(0);
    rigid_objects[0] = NULL;
    assert(mp6_rt_scene_submit(&draw, &color_face, 1, 0, 0, 90) == MP6_RT_RECEIVER_BAKED);
    rigid_objects[0] = &object;
    assert(mp6_rt_scene_submit(&draw, &color_face, 1, 0, 0, 91) == MP6_RT_RECEIVER_BAKED);

    const float old_x = positions[0].x;
    ++rigid_epoch;
    ++fixture_generation;
    positions[0].x = old_x - 5.0f;
    assert(mp6_rt_scene_submit(&draw, &color_face, 1, 0, 0, 92) == MP6_RT_RECEIVER_BAKED);
    assert(mp6_rt_scene_submit(&draw, &color_face, 1, 0, 0, 93) == MP6_RT_RECEIVER_BAKED);
    const Mp6RtSceneSnapshot *retired = take_scene();
    assert(retired && retired->triangle_count == 4 && retired->caster_count == 4);
    assert(rigid_jobs == before + 1);
    assert(retired->replay_triangles[1].position[0][0] == old_x);
    assert(retired->replay_triangles[2].position[0][0] == positions[0].x);
    assert(retired->replay_triangles[3].position[0][0] == positions[0].x);
    assert(retired->casters[1].generation + 1 == retired->casters[2].generation);

    before = rigid_jobs;
    ++mp6_tick_count;
    mp6_rt_scene_camera_begin(0);
    assert(mp6_rt_scene_submit(&draw, &color_face, 1, 0, 0, 94) == MP6_RT_RECEIVER_BAKED);
    assert(mp6_rt_scene_submit(&draw, &color_face, 1, 0, 0, 95) == MP6_RT_RECEIVER_BAKED);
    const Mp6RtSceneSnapshot *replacement = take_scene();
    assert(replacement && replacement->triangle_count == 2 && rigid_jobs == before + 1);
    assert(replacement->replay_triangles[1].position[0][0] == positions[0].x);

    mp6_rt_scene_drop_storage();
    assert(retired->replay_triangles[1].position[0][0] == old_x);
    assert(replacement->replay_triangles[1].position[0][0] == positions[0].x);
    mp6_rt_scene_release(retired);
    mp6_rt_scene_release(replacement);
    fixture_generation = 0;
    positions[0].x = old_x;
    mp6_tick_count = old_tick;
    mp6_rt_scene_release(ordinary);
    mp6_rt_scene_release(deferred);
    /* Both emission paths must accept Clean Team's solid tools, while
     * still rejecting fading triangles and the adjacent window art. */
    HSF_DATA cleaner = {.object = &object, .objectNum = 1, .root = &object};
    models[2].hsf = &cleaner;
    object.name = "hasigo_aka";
    static const uint32_t tools[] = {0x680005, 0x680006, 0x68000a, 0x68000b,
                                     0x680011, 0x680012, 0x680013, 0x680014};
    for (unsigned certified = 0; certified < 2; ++certified) {
        rigid_epoch = certified;
        object.flags = 0;
        tint[0].a = tint[1].a = tint[2].a = 253;
        mp6_rt_scene_camera_begin(0);
        mp6_rt_scene_classify_asset(2, 0x680002);
        assert(mp6_rt_scene_submit(&draw, &color_face, 1, 0, 0, 0) == MP6_RT_RECEIVER_NONE);
        for (unsigned i = 0; i < sizeof(tools) / sizeof(tools[0]); ++i) {
            object.flags = 0;
            mp6_rt_scene_classify_asset(2, tools[i]);
            assert(mp6_rt_scene_submit(&draw, &color_face, 1, 0, 0, 10 + i) == MP6_RT_RECEIVER_BAKED);
        }
        tint[2].a = 252;
        assert(mp6_rt_scene_submit(&draw, &color_face, 1, 0, 0, 20) == MP6_RT_RECEIVER_NONE);
        const Mp6RtSceneSnapshot *scene = take_scene();
        assert(scene && scene->triangle_count == 10);
        mp6_rt_scene_release(scene);
    }
    mp6_rt_scene_drop_storage();
    rigid_objects[0] = NULL;
    rigid_epoch = 0;
    models[2] = model_before;
    Hu3DGlobalLight[3] = light_before;
    Hu3DShadow = shadow_before;
    Hu3DShadowF = shadow_flag_before;
    shadowNum = shadow_count_before;
}


static void test_deferred_rigid_strips(void)
{
    const HU3D_MODEL old_model = models[2];
    const HU3D_LIGHT old_light = Hu3DGlobalLight[3];
    HU3D_SHADOW *old_shadow = Hu3DShadow;
    const BOOL old_shadow_flag = Hu3DShadowF;
    const s16 old_shadow_count = shadowNum;
    Hu3DGlobalLight[3] = (HU3D_LIGHT){
        .type = 1, .dir = {0, 0, -1}, .color = {255, 255, 255, 255},
    };
    models[2].lightBit = 1u << 3;
    models[2].attr |= HU3D_ATTR_SHADOW;
    Hu3DShadow = &Hu3DShadowBuf[0];
    Hu3DShadowF = TRUE;
    shadowNum = 1;

    HuVecF points[] = {{0, 0, 0}, {1, 0, 0}, {0, 1, 0}, {1, 1, 1}, {2, 1, 0}, {2, 0, 1}};
    int8_t packed[][3] = {{0, 0, 64}, {0, 64, 0}};
    GXColor tint[] = {{1, 2, 3, 255}, {4, 5, 6, 255}, {7, 8, 9, 255}};
    HSF_FACE_INDEX tail[] = {
        {.vertex = 3, .normal = 1, .color = 2}, {.vertex = 3}, {.vertex = 4},
        {.vertex = 5, .normal = -1}, {.vertex = 63}, {.vertex = 0}, {.vertex = 1},
        {.vertex = 2, .normal = 1}, {.vertex = 3},
    };
    HSF_FACE_INDEX *large_tail = calloc(32768, sizeof(*large_tail));
    assert(large_tail);
    HSF_FACE faces[3];
    for (unsigned i = 0; i < 3; ++i) {
        faces[i] = (HSF_FACE){
            .type = 4, .strip.index = {{.vertex = 0}, {.vertex = 1, .normal = 1}, {.vertex = 2}},
        };
    }
    faces[0].strip.count = sizeof(tail) / sizeof(tail[0]);
    faces[0].strip.data = tail;
    faces[2].strip.count = 32768;
    faces[2].strip.data = large_tail;
    HSF_BUFFER points_buffer = {.count = 6, .positions = points};
    HSF_BUFFER normal_buffer = {.count = 2, .data = packed};
    HSF_BUFFER color_buffer = {.count = 3, .colors = tint};
    HSF_BUFFER face_buffer = {.count = 3, .faces = faces};
    HSF_CONSTDATA constant = {.attr = 1u << 10, .hookMdlId = -1};
    HSF_MATERIAL surface = {.vtxMode = 5};
    HSF_OBJECT object = {
        .type = HSF_OBJ_MESH, .constData = &constant,
        .mesh = {.vertex = &points_buffer, .normal = &normal_buffer, .color = &color_buffer,
                 .face = &face_buffer, .material = &surface}
    };
    HU3D_DRAW_OBJ draw = {
        .model = &models[2], .object = &object,
        .matrix = {{2, 0, 0, 9}, {0, -4, 0, 6}, {0, 0, 8, -10}},
    };
    rigid_objects[0] = &object;
    const Mp6RtSceneSnapshot *snapshots[2];
    for (unsigned certified = 0; certified < 2; ++certified) {
        rigid_epoch = certified ? 61 : 0;
        const unsigned before = rigid_jobs;
        mp6_rt_scene_camera_begin(0);
        for (unsigned i = 0; i < 8; ++i) {
            draw.matrix[0][3] = 9.0f + i;
            /* The translucent color is only referenced by a tail index.
             * A zero-step and an oversized strip exercise both bounds. */
            tint[2].a = i == 2 ? 17 : 255;
            const unsigned face_index = i < 4 ? 0 : i < 6 ? 1 : 2;
            assert(mp6_rt_scene_submit(&draw, &faces[face_index], 1, 0, 0, 40 + i) ==
                   MP6_RT_RECEIVER_BAKED);
        }
        /* Work queued for seal already owns the strip-derived positions and indices. */
        tail[0].vertex = 2;
        const Mp6RtSceneSnapshot *snapshot = snapshots[certified] = take_scene();
        tail[0].vertex = 3;
        assert(snapshot && snapshot->triangle_count == 26 && snapshot->caster_count == 10);
        assert(snapshot->replay_triangles && snapshot->light_count == 1);
        assert(rigid_jobs - before == (certified ? 1u : 0u));
        assert(snapshot->casters[3].flags & MP6_RT_CASTER_AUTHORED_ONLY);
        assert(snapshot->casters[3].first_triangle == 11 && snapshot->casters[3].triangle_count == 1);
        assert(!snapshot->receivers[2].lightMask && !snapshot->receivers[11].lightMask);
        assert(snapshot->receivers[10].lightMask && snapshot->receivers[14].lightMask);
        const uint16_t winding[5][3] = {{0, 2, 1}, {1, 2, 3}, {3, 4, 5}, {0, 1, 2}, {2, 1, 3}};
        for (unsigned i = 0; i < 5; ++i)
            assert(!memcmp(snapshot->replay_triangles[i + 5].position_index, winding[i], sizeof(winding[i])));
    }

    const Mp6RtSceneSnapshot *ordinary = snapshots[0], *deferred = snapshots[1];
    const size_t count = ordinary->triangle_count;
    assert(!memcmp(ordinary->triangles, deferred->triangles, count * sizeof(*ordinary->triangles)));
    assert(!memcmp(ordinary->receivers, deferred->receivers, count * sizeof(*ordinary->receivers)));
    assert(!memcmp(ordinary->replay_triangles, deferred->replay_triangles,
                   count * sizeof(*ordinary->replay_triangles)));
    assert(!memcmp(ordinary->casters, deferred->casters, ordinary->caster_count * sizeof(*ordinary->casters)));
    assert(!memcmp(ordinary->lights, deferred->lights, sizeof(ordinary->lights)));
    mp6_rt_scene_release(ordinary);
    mp6_rt_scene_release(deferred);
    mp6_rt_scene_drop_storage();
    free(large_tail);
    rigid_objects[0] = NULL;
    rigid_epoch = 0;
    models[2] = old_model;
    Hu3DGlobalLight[3] = old_light;
    Hu3DShadow = old_shadow;
    Hu3DShadowF = old_shadow_flag;
    shadowNum = old_shadow_count;
}

static const Mp6RtLight *receiver_light(const Mp6RtSceneSnapshot *scene, unsigned mask)
{
    for (size_t i = 0; i < scene->light_count; ++i)
        if (mask == (1u << scene->lights[i].slot)) return &scene->lights[i];
    return NULL;
}

static void test_clockwork_lights(int model)
{
    const OMOVL saved = omcurovl;
    omcurovl = DLL_w06dll;
    HSF_CONSTDATA lamp_state = {.attr = MP6_RT_CONST_BAKED_LIGHTING};
    HSF_MATERIAL slots[225] = {0};
    for (int i = 0; i < 225; ++i) slots[i].vtxMode = 5;
    HSF_OBJECT object = panel;
    object.constData = &lamp_state;
    object.mesh.material = slots;
    HU3D_DRAW_OBJ draw = {
        .model = &models[model], .object = &object,
        .matrix = {{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, -10}},
    };
    /* Check each face against a piece of the surrounding frame. */
    const struct { char *mesh; int pane, frame; } pairs[] = {
        {"cyl738", 0, 1}, {"cube560", 21, 20}, {"cyl657", 2, 0}, {"cyl657", 1, 0},
        {"sphere58", 164, 165}, {"sinden", 218, 217}, {"sinden_mado", 223, 224},
    };
    mp6_rt_scene_camera_begin(0);
    for (unsigned i = 0; i < sizeof(pairs) / sizeof(pairs[0]); ++i) {
        object.name = pairs[i].mesh;
        HSF_FACE tri = face;
        tri.mat = pairs[i].pane;
        assert(mp6_rt_scene_submit(&draw, &tri, 1, 0, 0, replay_position) == MP6_RT_RECEIVER_NONE);
        tri.mat = pairs[i].frame;
        assert(mp6_rt_scene_submit(&draw, &tri, 1, 0, 0, replay_position) == MP6_RT_RECEIVER_BAKED);
    }
    Mp6RtSceneSnapshot *s = take_scene();
    assert(s && s->triangle_count == 2 * sizeof(pairs) / sizeof(pairs[0]));
    for (size_t i = 0; i < s->triangle_count; ++i) assert(!!s->receivers[i].lightMask == (i & 1));
    mp6_rt_scene_release(s);

    /* The lamp glass alternates with trim in a single quad batch. */
    object.name = "cube538";
    HuVecF points[34];
    for (int i = 0; i < 34; ++i) points[i] = (HuVecF){i % 2, i / 2, 0};
    HSF_BUFFER buffer = {.count = 34, .positions = points};
    object.mesh.vertex = &buffer;
    HSF_FACE quads[] = {
        {.type = 3, .index = {{15}, {16}, {18}, {17}}},
        {.type = 3, .index = {{31}, {30}, {27}, {28}}},
        {.type = 3, .index = {{16}, {19}, {17}, {20}}},
        {.type = 3, .index = {{16}, {15}, {31}, {30}}},
    };
    mp6_rt_scene_camera_begin(0);
    assert(mp6_rt_scene_submit(&draw, quads, 4, 0, 0, replay_position) == MP6_RT_RECEIVER_BAKED);
    s = take_scene();
    assert(s && s->triangle_count == 8);
    for (int i = 0; i < 8; ++i) assert(!!s->receivers[i].lightMask == ((i / 2) & 1));
    mp6_rt_scene_release(s);
    omcurovl = saved;
}

static void test_draw_lights(void)
{
    const int model = 2;
    const HU3D_MODEL saved_model = models[model];
    const HSF_MATERIAL saved_material = material;
    HSF_BUFFER *const saved_normals = panel.mesh.normal;
    const int saved_skin = assets[model].cenvNum;
    const HU3D_LIGHT saved2 = Hu3DGlobalLight[2], saved3 = Hu3DGlobalLight[3];
    const HU3D_LIGHT saved_local = lbl_80261674[41];
    Mtx saved_camera, saved_normal_view;
    memcpy(saved_camera, Hu3DCameraMtx, sizeof(Mtx));
    memcpy(saved_normal_view, lbl_80261424, sizeof(Mtx));
    int8_t packed[3][3] = {{0, 0, 64}, {0, 0, 64}, {0, 0, 64}};
    HSF_BUFFER normals = {.count = 3, .data = packed};
    panel.mesh.normal = &normals;
    assets[model].cenvNum = 0;
    material = (HSF_MATERIAL){.vtxMode = 1};
    models[model].lightBit = 1u << 3;
    const HU3D_LIGHT sun = {.type = 1, .dir = {0, 1, 0}, .color = {255, 255, 255, 255}};
    Hu3DGlobalLight[3] = sun;

    state.attr |= MP6_RT_CONST_BAKED_LIGHTING;
    lbl_802C0184 = 1;
    mp6_rt_scene_camera_begin(0);
    assert(submit(model) == MP6_RT_RECEIVER_BAKED);
    Mp6RtSceneSnapshot *baked = take_scene();
    lbl_802C0184 = 0;
    assert(baked && baked->caster_count == 1 && !baked->casters[0].flags);
    assert(baked->receivers[0].attenuation & MP6RT_RECEIVER_SHADOW_ONLY);
    assert(!(baked->receivers[0].attenuation & MP6RT_RECEIVER_COLOR_SCALE_2));
    mp6_rt_scene_release(baked);
    /* The painted deck and the walls share the arena mesh. Only the
     * walls need a second lighting pass. Both still block rays. */
    const OMOVL before_arena = omcurovl;
    HSF_BUFFER *const saved_colors = panel.mesh.color;
    GXColor wall_colors[] = {{255, 255, 255, 255}, {255, 255, 255, 255}, {255, 255, 255, 255}};
    HSF_BUFFER wall_buffer = {.count = 3, .colors = wall_colors};
    panel.mesh.color = &wall_buffer;
    omcurovl = DLL_m633dll;
    mp6_rt_scene_camera_begin(0);
    assert(submit(model) == MP6_RT_RECEIVER_NONE);
    material.vtxMode = 5;
    assert(submit(model) == MP6_RT_RECEIVER_BAKED);
    Mp6RtSceneSnapshot *arena = take_scene();
    assert(arena && arena->caster_count == 2);
    assert(!arena->receivers[0].lightMask && arena->receivers[1].lightMask);
    mp6_rt_scene_release(arena);
    /* Catch You Letter uses the same atlas for the first house's
     * bright windows and the fourth house's brick chimney. */
    omcurovl = DLL_m607dll;
    HSF_ATTRIBUTE *const old_attributes = panel.mesh.attribute;
    char *const old_name = panel.name;
    uint16_t window_pixels[16] = {0};
    HSF_BITMAP window = {.name = "mado_entotu_yoru", .dataFmt = 4, .sizeX = 4, .sizeY = 4,
                         .data = window_pixels};
    HSF_ATTRIBUTE house = {.bitmap = &window};
    s32 layer = 0;
    material.attr = &layer;
    material.attrNum = 1;
    panel.mesh.attribute = &house;
    panel.name = "ie01";
    mp6_rt_scene_camera_begin(0);
    assert(submit(model) == MP6_RT_RECEIVER_NONE);
    panel.name = "ie04";
    assert(submit(model) == MP6_RT_RECEIVER_BAKED);
    window.name = "mado_a_yoru";
    assert(submit(model) == MP6_RT_RECEIVER_NONE);
    window.name = "mado_b_yoru";
    assert(submit(model) == MP6_RT_RECEIVER_NONE);
    Mp6RtSceneSnapshot *houses = take_scene();
    assert(houses && houses->caster_count == 4);
    assert(!houses->receivers[0].lightMask && houses->receivers[1].lightMask);
    assert(!houses->receivers[2].lightMask && !houses->receivers[3].lightMask);
    mp6_rt_scene_release(houses);
    omcurovl = DLL_w04dll;
    state.attr |= MP6_RT_CONST_BAKED_LIGHTING;
    mp6_rt_scene_camera_begin(0);
    material.vtxMode = 0;
    assert(submit(model) == MP6_RT_RECEIVER_NONE);
    material.vtxMode = 5;
    assert(submit(model) == MP6_RT_RECEIVER_NONE);
    material.vtxMode = 1;
    assert(submit(model) == MP6_RT_RECEIVER_BAKED);
    houses = take_scene();
    assert(houses && houses->caster_count == 3);
    assert(!houses->receivers[0].lightMask && !houses->receivers[1].lightMask && houses->receivers[2].lightMask);
    mp6_rt_scene_release(houses);
    /* Both pairs of Castaway Bay signal lights cast onto the post
     * without receiving shadows inside the glowing lenses. */
    omcurovl = DLL_w05dll;
    mp6_rt_scene_camera_begin(0);
    material.vtxMode = 0;
    assert(submit(model) == MP6_RT_RECEIVER_NONE);
    material.vtxMode = 1;
    assert(submit(model) == MP6_RT_RECEIVER_BAKED);
    material.vtxMode = 2;
    assert(submit(model) == MP6_RT_RECEIVER_NONE);
    state.attr &= ~MP6_RT_CONST_SURFACE_MASK;
    assert(submit(model) == MP6_RT_RECEIVER_BAKED);
    Mp6RtSceneSnapshot *signal = take_scene();
    assert(signal && signal->caster_count == 4);
    assert(!signal->receivers[0].lightMask && signal->receivers[1].lightMask);
    assert(!signal->receivers[2].lightMask && signal->receivers[3].lightMask);
    mp6_rt_scene_release(signal);
    test_clockwork_lights(model);
    panel.name = old_name;
    panel.mesh.attribute = old_attributes;
    material.attrNum = 0;
    material.attr = NULL;
    omcurovl = DLL_m624dll;
    state.attr = (state.attr & ~MP6_RT_CONST_SURFACE_MASK) | MP6_RT_CONST_PROJECTOR_TINT;
    material.vtxMode = 0;
    mp6_rt_scene_camera_begin(0);
    assert(submit(model) == MP6_RT_RECEIVER_NONE);
    Mp6RtSceneSnapshot *beam = take_scene();
    assert(beam && beam->caster_count == 1 && !beam->receivers[0].lightMask);
    mp6_rt_scene_release(beam);
    material.vtxMode = 1;
    panel.mesh.color = saved_colors;
    state.attr &= ~MP6_RT_CONST_SURFACE_MASK;

    /* Blooper Scooper uses the GX color scale in daylight and a separate
     * fill at night. Both must remain eligible for diffuse bounce. */
    omcurovl = DLL_m619dll;
    for (int night = 0; night < 2; ++night) {
        lbl_802C0278 = night;
        lbl_802C0184 = !night;
        mp6_rt_scene_camera_begin(0);
        assert(submit(model) == MP6_RT_RECEIVER_RELIGHT);
        Mp6RtSceneSnapshot *boat = take_scene();
        assert(boat && boat->caster_count == 1 && boat->receivers[0].lightMask);
        assert(!(boat->receivers[0].attenuation & MP6RT_RECEIVER_SHADOW_ONLY));
        assert(!!(boat->receivers[0].attenuation & MP6RT_RECEIVER_COLOR_SCALE_2) == !night);
        mp6_rt_scene_release(boat);
    }
    lbl_802C0278 = 0;
    lbl_802C0184 = 0;
    /* The Garage keeps its green fill on the model, but the ray
     * direction has to reach the top of the starting platform. */
    const HU3D_MODEL saved_guide = models[3];
    models[3] = (HU3D_MODEL){.hsf = models[model].hsf, .cameraBit = 1u << 2, .layerNo = 3};
    for (int i = 0; i < 3; ++i) {
        omcurovl = i == 2 ? DLL_w03dll : DLL_w02dll;
        /* The first host stands on the board. The others are UI guides. */
        mp6_rt_scene_mark_ui(3, i != 0);
        Hu3DGlobalLight[3] = (HU3D_LIGHT){
            .type = (1u << 15) | 1u, .dir = {0.276f, 0.921f, -0.276f},
            .color = {51, 153, 102, 255},
        };
        if (i == 1) Hu3DGlobalLight[3].dir.y = -0.921f;
        mp6_rt_scene_camera_begin(0);
        assert(submit(model) == (i == 0 ? MP6_RT_RECEIVER_BAKED : MP6_RT_RECEIVER_RELIGHT));
        Mp6RtSceneSnapshot *garage = take_scene();
        assert(garage && garage->caster_count == 1);
        assert(garage->raised_board_spaces == (i != 2));
        assert(garage->white_highlights == (i != 2));
        assert(garage->separate_lighting == (i == 1));
        Mp6RtWritableGeometry pose;
        const Mp6RtSceneSnapshot *copy = mp6_rt_scene_clone(garage, &pose);
        assert(copy && copy->raised_board_spaces == garage->raised_board_spaces);
        assert(copy->white_highlights == garage->white_highlights);
        assert(copy->separate_lighting == garage->separate_lighting);
        mp6_rt_scene_release(copy);
        const Mp6RtLight *light = receiver_light(garage, garage->receivers[0].lightMask);
        assert(light && light->direction[0] > 0.27f && light->direction[2] < -0.27f);
        assert((i == 2 ? light->direction[1] : -light->direction[1]) > 0.9f);
        assert(Hu3DGlobalLight[3].dir.y == (i == 1 ? -0.921f : 0.921f));
        assert(!!(garage->receivers[0].attenuation & MP6RT_RECEIVER_SHADOW_ONLY) == (i == 0));
        mp6_rt_scene_release(garage);
    }
    models[3] = saved_guide;
    for (int i = 0; i < 3; ++i) {
        omcurovl = i == 2 ? DLL_s02dll : DLL_s03dll;
        Hu3DGlobalLight[3] = (HU3D_LIGHT){
            .type = (1u << 15) | 1u, .dir = {-0.00506f, 0.27016f, -0.9628f},
            .color = {255, 229, 183, 255},
        };
        if (i == 1) Hu3DGlobalLight[3].color.g = 200;
        mp6_rt_scene_camera_begin(0);
        assert(submit(model) == (i == 0 ? MP6_RT_RECEIVER_BAKED : MP6_RT_RECEIVER_RELIGHT));
        Mp6RtSceneSnapshot *tower = take_scene();
        assert(tower && tower->raised_board_spaces == (i != 2));
        assert(!tower->white_highlights);
        const Mp6RtLight *light = receiver_light(tower, tower->receivers[0].lightMask);
        assert(light && (i ? light->direction[1] > 0.26f : light->direction[1] < -0.8f));
        assert(i || (light->direction[0] > 0.25f && light->direction[2] < -0.5f));
        assert(Hu3DGlobalLight[3].dir.y == 0.27016f);
        mp6_rt_scene_release(tower);
    }
    Hu3DGlobalLight[3] = sun;
    const uint32_t original_attr = models[model].attr;
    const OMOVL preserve_color[] = {DLL_m638dll, DLL_motchkdll};
    for (unsigned i = 0; i < sizeof(preserve_color) / sizeof(preserve_color[0]); ++i) {
        omcurovl = preserve_color[i];
        for (int casts = 0; casts < 2; ++casts) {
            models[model].attr = casts ? original_attr | HU3D_ATTR_SHADOW : original_attr & ~HU3D_ATTR_SHADOW;
            mp6_rt_scene_camera_begin(0);
            assert(submit(model) == (casts ? MP6_RT_RECEIVER_BAKED : MP6_RT_RECEIVER_RELIGHT));
            Mp6RtSceneSnapshot *frame = take_scene();
            assert(frame && frame->caster_count == 1 && frame->receivers[0].lightMask);
            assert(!!(frame->receivers[0].attenuation & MP6RT_RECEIVER_SHADOW_ONLY) == casts);
            mp6_rt_scene_release(frame);
        }
    }
    models[model].attr = original_attr;
    omcurovl = before_arena;
    state.attr |= MP6_RT_CONST_SMOOTH_CONVEX;
    mp6_rt_scene_camera_begin(0);
    assert(submit(model) == MP6_RT_RECEIVER_RELIGHT);
    Mp6RtSceneSnapshot *rock = take_scene();
    assert(rock && rock->caster_count == 1 && !rock->casters[0].flags);
    assert(rock->receivers[0].attenuation == (MP6_RT_ATTENUATION_SPOT |
           (((unsigned)model + 1u) << MP6RT_RECEIVER_CONVEX_OWNER_SHIFT)));
    mp6_rt_scene_release(rock);
    omcurovl = DLL_staffdll;
    char *globe[] = {"sphere", "ground1", "ground2", "ground3", "ground4", "ground5"};
    mp6_rt_scene_camera_begin(0);
    for (unsigned i = 0; i < 6; ++i) {
        panel.name = globe[i];
        assert(submit(model) == MP6_RT_RECEIVER_RELIGHT);
    }
    panel.name = old_name;
    Mp6RtSceneSnapshot *credits = take_scene();
    assert(credits && credits->triangle_count == 6);
    for (unsigned i = 0; i < 6; ++i)
        assert((credits->receivers[i].attenuation >> MP6RT_RECEIVER_CONVEX_OWNER_SHIFT)
               == (unsigned)model + 1u + i * HU3D_MODEL_MAX);
    mp6_rt_scene_release(credits);
    omcurovl = before_arena;
    state.attr &= ~MP6_RT_CONST_SURFACE_MASK;

    mp6_rt_scene_camera_begin(0);
    assert(submit(model) == MP6_RT_RECEIVER_RELIGHT);
    Hu3DGlobalLight[3].dir.y = -1;
    assert(submit(model) == MP6_RT_RECEIVER_RELIGHT);
    Hu3DGlobalLight[3] = sun;
    assert(submit(model) == MP6_RT_RECEIVER_RELIGHT);
    Mp6RtSceneSnapshot *scene = take_scene();
    assert(scene && scene->triangle_count == 3 && scene->light_count == 2);
    assert(scene->receivers[0].lightMask == (1u << 3));
    assert(scene->receivers[2].lightMask == scene->receivers[0].lightMask);
    assert(receiver_light(scene, scene->receivers[0].lightMask)->direction[1] == 1.0f);
    assert(receiver_light(scene, scene->receivers[1].lightMask)->direction[1] == -1.0f);
    mp6_rt_scene_release(scene);

    mp6_rt_scene_camera_begin(0);
    for (int i = 0; i < MP6_RT_MAX_LIGHTS - 1; ++i) {
        Hu3DGlobalLight[3].dir.x = (float)i;
        assert(submit(model) == MP6_RT_RECEIVER_RELIGHT);
    }
    /* The first new light fits but the second doesn't. Roll back the partial
     * draw's slots and keep the earlier variants valid. */
    models[model].lightBit |= 1u << 2;
    Hu3DGlobalLight[2] = (HU3D_LIGHT){.type = 1, .dir = {0, 0, 1}, .color = {255, 255, 255, 255}};
    Hu3DGlobalLight[3].dir.x = 9.0f;
    assert(submit(model) == MP6_RT_RECEIVER_NONE);
    models[model].lightBit = 1u << 3;
    assert(submit(model) == MP6_RT_RECEIVER_RELIGHT);
    Hu3DGlobalLight[3] = sun;
    assert(submit(model) == MP6_RT_RECEIVER_RELIGHT);
    scene = take_scene();
    assert(scene && scene->light_count == MP6_RT_MAX_LIGHTS && scene->triangle_count == MP6_RT_MAX_LIGHTS + 2);
    assert(scene->receivers[MP6_RT_MAX_LIGHTS - 1].lightMask == 0);
    assert(scene->receivers[MP6_RT_MAX_LIGHTS].lightMask != 0);
    assert(scene->receivers[MP6_RT_MAX_LIGHTS + 1].lightMask == (1u << 3));
    mp6_rt_scene_release(scene);

    mp6_rt_scene_camera_begin(0);
    panel.mesh.normal = NULL;
    for (int i = 0; i < MP6_RT_MAX_LIGHTS; ++i) {
        Hu3DGlobalLight[3].dir.x = (float)i;
        assert(submit(model) == MP6_RT_RECEIVER_NONE);
    }
    int8_t invalid[3][3] = {{0}};
    HSF_BUFFER zero_normals = {.count = 3, .data = invalid};
    panel.mesh.normal = &zero_normals;
    for (int i = 0; i < MP6_RT_MAX_LIGHTS; ++i) {
        Hu3DGlobalLight[3].dir.x = -(float)i;
        assert(submit(model) == MP6_RT_RECEIVER_NONE);
    }
    panel.mesh.normal = &normals;
    Hu3DGlobalLight[3].dir.x = 20.0f;
    assert(submit(model) == MP6_RT_RECEIVER_RELIGHT);
    scene = take_scene();
    assert(scene && scene->light_count == 1 && scene->triangle_count == 2 * MP6_RT_MAX_LIGHTS + 1);
    for (int i = 0; i < 2 * MP6_RT_MAX_LIGHTS; ++i) assert(scene->receivers[i].lightMask == 0);
    assert(scene->receivers[2 * MP6_RT_MAX_LIGHTS].lightMask == (1u << 3));
    mp6_rt_scene_release(scene);

    const Mtx camera = {{0, -1, 0, 10}, {1, 0, 0, 20}, {0, 0, 1, 30}};
    const Mtx normal_view = {{0, -1, 0, 0}, {1, 0, 0, 0}, {0, 0, 1, 0}};
    memcpy(Hu3DCameraMtx, camera, sizeof(Mtx));
    memcpy(lbl_80261424, normal_view, sizeof(Mtx));
    models[model].lightBit = 0;
    models[model].attr |= 1u << 12;
    for (unsigned i = 0; i < MP6_RT_MAX_LIGHTS; ++i) models[model].LLightId[i] = -1;
    models[model].LLightId[0] = 41;
    lbl_80261674[41] = (HU3D_LIGHT){
        .type = 1u << 15, .pos = {1, 2, 3}, .dir = {1, 0, 0},
        .cutoff = 45, .func = GX_SP_COS, .color = {255, 64, 0, 255},
    };
    Hu3DGlobalLight[3] = lbl_80261674[41];
    mp6_rt_scene_camera_begin(0);
    assert(submit(model) == MP6_RT_RECEIVER_RELIGHT);
    models[model].lightBit = 1u << 3;
    assert(submit(model) == MP6_RT_RECEIVER_RELIGHT);
    scene = take_scene();
    assert(scene && scene->triangle_count == 2 && scene->light_count == 2);
    const unsigned local_mask = scene->receivers[0].lightMask;
    const Mp6RtLight *local = receiver_light(scene, local_mask);
    assert(local && local->kind == MP6_RT_LIGHT_POINT && local_mask != (1u << 3));
    assert(local->position[0] == 8.0f && local->position[1] == 21.0f && local->position[2] == 33.0f);
    assert(local->direction[0] == 0.0f && local->direction[1] == 1.0f && local->direction[2] == 0.0f);
    assert(local->cos_atten[1] > 1.0f);
    assert(scene->receivers[1].lightMask == (local_mask | (1u << 3)));
    mp6_rt_scene_release(scene);

    /* The light beneath the pipe mouths is a local fill only in Mole-it!
     * The stage light and the same local in another game remain shadowed. */
    const OMOVL saved_overlay = omcurovl;
    omcurovl = DLL_m641dll;
    Hu3DGlobalLight[3] = sun;
    lbl_80261674[41] = (HU3D_LIGHT){
        .type = 1, .pos = {0, -10000, -2000}, .dir = {0, 1, 0.2f}, .color = {224, 224, 0, 255},
    };
    mp6_rt_scene_camera_begin(0);
    assert(submit(model) == MP6_RT_RECEIVER_RELIGHT);
    scene = take_scene();
    assert(scene && scene->light_count == 2);
    const unsigned fill_mask = scene->receivers[0].lightMask & ~(1u << 3);
    assert(fill_mask && scene->receivers[0].lightMask == (fill_mask | (1u << 3)));
    assert((scene->receivers[0].attenuation >> MP6RT_RECEIVER_FILL_SHIFT) == fill_mask);
    mp6_rt_scene_release(scene);
    omcurovl = DLL_m610dll;
    mp6_rt_scene_camera_begin(0);
    assert(submit(model) == MP6_RT_RECEIVER_RELIGHT);
    scene = take_scene();
    assert(scene && !(scene->receivers[0].attenuation >> MP6RT_RECEIVER_FILL_SHIFT));
    mp6_rt_scene_release(scene);
    lbl_80261674[41] = (HU3D_LIGHT){
        .type = 1, .pos = {0, 0, 1000000}, .dir = {0, 0, -1}, .color = {255, 255, 255, 255},
    };
    mp6_rt_scene_camera_begin(0);
    assert(submit(model) == MP6_RT_RECEIVER_RELIGHT);
    scene = take_scene();
    assert(scene && scene->light_count == 2);
    assert((scene->receivers[0].attenuation >> MP6RT_RECEIVER_FILL_SHIFT) == fill_mask);
    mp6_rt_scene_release(scene);
    omcurovl = DLL_m608dll;
    mp6_rt_scene_camera_begin(0);
    assert(submit(model) == MP6_RT_RECEIVER_RELIGHT);
    scene = take_scene();
    assert(scene && scene->light_count == 2);
    assert(!(scene->receivers[0].attenuation >> MP6RT_RECEIVER_FILL_SHIFT));
    mp6_rt_scene_release(scene);
    /* Smashdance changes each player's bounce color with the tiles.
     * Only the upward light passes through the panel. */
    omcurovl = DLL_m601dll;
    for (int pass = 0; pass < 3; ++pass) {
        lbl_80261674[41] = (HU3D_LIGHT){
            .type = (1u << 15) | 1,
            .dir = {0, pass == 2 ? -0.928477f : 0.928477f, -0.371391f},
            .color = {192, pass ? 154 : 19, 48, 255},
        };
        mp6_rt_scene_camera_begin(0);
        assert(submit(model) == MP6_RT_RECEIVER_RELIGHT);
        scene = take_scene();
        assert(scene && scene->light_count == 2);
        assert((scene->receivers[0].attenuation >> MP6RT_RECEIVER_FILL_SHIFT) ==
               (pass == 2 ? 0 : fill_mask));
        mp6_rt_scene_release(scene);
    }
    /* The host's uplight passes through his balcony, while a downward
     * light of the same color and the global light still cast shadows. */
    omcurovl = DLL_m672dll;
    lbl_80261674[41] = (HU3D_LIGHT){
        .type = (1u << 15) | 1, .dir = {0, 0.707107f, -0.707107f}, .color = {200, 200, 200, 255},
    };
    for (int pass = 0; pass < 2; ++pass) {
        if (pass) lbl_80261674[41].dir.y *= -1;
        mp6_rt_scene_camera_begin(0);
        assert(submit(model) == MP6_RT_RECEIVER_RELIGHT);
        scene = take_scene();
        assert(scene && scene->light_count == 2);
        assert((scene->receivers[0].attenuation >> MP6RT_RECEIVER_FILL_SHIFT) ==
               (pass ? 0 : fill_mask));
        mp6_rt_scene_release(scene);
    }
    /* Memory Lane keeps the original local light when it adds the
     * winner's light. It switches to fill only on the tower. */
    omcurovl = DLL_m612dll;
    HU3D_SHADOW *saved_shadow = Hu3DShadow;
    const BOOL saved_flag = Hu3DShadowF;
    const s16 saved_count = shadowNum;
    Hu3DShadow = &Hu3DShadowBuf[0];
    shadowNum = 1;
    lbl_80261674[41] = (HU3D_LIGHT){
        .type = 1u << 15, .pos = {0, 1000, 5000}, .dir = {0, 0, -1}, .color = {208, 208, 208, 255},
    };
    for (int pass = 0; pass < 3; ++pass) {
        Hu3DShadowF = pass != 0;
        if (pass == 2) lbl_80261674[41].pos = (HuVecF){0, 3000, 3000};
        mp6_rt_scene_camera_begin(0);
        assert(submit(model) == MP6_RT_RECEIVER_RELIGHT);
        scene = take_scene();
        assert(scene && scene->light_count == 2);
        assert((scene->receivers[0].attenuation >> MP6RT_RECEIVER_FILL_SHIFT) ==
               (pass == 1 ? fill_mask : 0));
        mp6_rt_scene_release(scene);
    }
    Hu3DShadow = saved_shadow;
    Hu3DShadowF = saved_flag;
    shadowNum = saved_count;
    omcurovl = saved_overlay;

    /* AO still captures the scene without material receiver or light work. */
    ray_shadows = 0;
    mp6_rt_scene_camera_begin(0);
    assert(submit(model) == MP6_RT_RECEIVER_NONE);
    scene = take_scene();
    assert(scene && scene->triangle_count == 1 && !scene->light_count && !scene->receivers[0].lightMask);
    mp6_rt_scene_release(scene);
    ray_shadows = 1;
    memcpy(Hu3DCameraMtx, saved_camera, sizeof(Mtx));
    memcpy(lbl_80261424, saved_normal_view, sizeof(Mtx));
    models[model] = saved_model;
    material = saved_material;
    panel.mesh.normal = saved_normals;
    assets[model].cenvNum = saved_skin;
    Hu3DGlobalLight[2] = saved2;
    Hu3DGlobalLight[3] = saved3;
    lbl_80261674[41] = saved_local;
}

static void test_off_camera_shadow_sweep(void)
{
    const Mp6AoView view = {
        .projection = {0.5f, 1.0f, 1.0f, 2000.0f}, .viewport = {0, 0, 1, 1}, .camera = 0,
    };
    const HU3D_LIGHT saved0 = Hu3DGlobalLight[0], saved1 = Hu3DGlobalLight[1];
    const unsigned saved_mask = models[2].lightBit;
    const HSF_MATERIAL saved_material = material;
    const HSF_MESH saved_mesh = panel.mesh;
    const int saved_skin = assets[2].cenvNum;
    int8_t packed[3][3] = {{0, 0, 64}, {0, 0, 64}, {0, 0, 64}};
    HSF_BUFFER normals = {.count = 3, .data = packed};
    assets[2].cenvNum = 0;
    material = (HSF_MATERIAL){0};
    panel.mesh = (HSF_MESH){.vertex = &vertices, .material = &material, .normal = &normals};
    const HU3D_LIGHT sun = {
        .type = 1, .dir = {0, -1, 0}, .color = {255, 255, 255, 255},
    };
    const HU3D_LIGHT sideways = {
        .type = 1, .dir = {-1, 0, 0}, .color = {255, 255, 255, 255},
    };
    HU3D_DRAW_OBJ outside = {
        .model = &models[2], .object = &panel,
        .matrix = {{1, 0, 0, 90}, {0, 1, 0, 0}, {0, 0, 1, -10}},
    };
    HU3D_DRAW_OBJ near_edge = outside, soft_edge = outside;
    near_edge.matrix[0][3] = 25;
    soft_edge.matrix[0][3] = 555;
    soft_edge.matrix[1][3] = 1800;
    soft_edge.matrix[2][3] = -1000;
    uint8_t cutout_pixels[32] = {0x00, 0, 0x40, 0, 0x70, 0, 0x80, 0};
    HSF_BITMAP cutout_bitmap = {.dataFmt = 5, .sizeX = 4, .sizeY = 4, .data = cutout_pixels};
    HSF_ATTRIBUTE cutout_attr = {
        .bitmap = &cutout_bitmap, .textureEnable = 1, .colorCombineMode = 1, .scale = {1, 1},
    };
    s32 cutout_attribute = 0;
    HSF_MATERIAL cutout_material = {.attrNum = 1, .attr = &cutout_attribute};
    HuVec2f cutout_uv = {0.25f, 0.5f};
    HSF_BUFFER cutout_st = {.count = 1, .data = &cutout_uv};
    HSF_OBJECT cutout_mesh = panel;
    cutout_mesh.flags = HSF_MATERIAL_NEAR;
    cutout_mesh.mesh.st = &cutout_st;
    cutout_mesh.mesh.attribute = &cutout_attr;
    cutout_mesh.mesh.material = &cutout_material;
    soft_edge.object = &cutout_mesh;

    for (int mode = 0; mode < 4; ++mode) {
        models[2].lightBit = mode == 1 ? 3 : 1;
        Hu3DGlobalLight[0] = sun;
        Hu3DGlobalLight[1] = sideways;
        if (mode == 2) Hu3DGlobalLight[0].type = 2; /* Positional fallback. */
        mp6_rt_scene_camera_begin(0);
        mp6_rt_scene_submit_culled_caster(&outside, &face, 1, 0, 0, 1);
        mp6_rt_scene_submit_culled_caster(&near_edge, &face, 1, 0, 0, 1);
        mp6_rt_scene_submit_culled_caster(&soft_edge, &face, 1, 0, 0, 1);
        replay_position = 8;
        submit(2); /* The final receiver is the first to resolve the lights. */
        replay_position = UINT32_MAX;
        const unsigned width = mode == 3 ? 0 : 1280;
        const Mp6RtSceneSnapshot *scene = mp6_rt_scene_take(&view, width, width ? 720 : 0);
        const size_t first = mode == 0 ? 0 : 1;
        assert(scene && scene->caster_count == 3 + first && scene->triangle_count == 3 + first);
        assert(scene->light_count == (mode == 1 ? 2 : 1));
        for (size_t i = 0; i < scene->caster_count; ++i)
            assert(scene->casters[i].first_triangle == i && scene->casters[i].triangle_count == 1);
        if (first) assert(scene->triangles[0].position[0][0] == 90);
        assert(scene->triangles[first].position[0][0] == 25);
        assert(scene->triangles[first + 1].position[0][0] == 555);
        assert(scene->triangles[first + 2].position[0][0] == 0);
        assert(scene->masked_triangles[first].maskIndex == MP6_RT_OPAQUE_MASK);
        assert(scene->masked_triangles[first + 1].maskIndex == 0);
        assert(scene->masked_triangles[first + 1].uv[0][0] == 0.25f);
        assert(scene->masked_triangles[first + 2].maskIndex == MP6_RT_OPAQUE_MASK);
        assert(scene->casters[first + 2].replay_position == 8);
        const Mp6RtReplayTriangle *replay = &scene->replay_triangles[first + 2];
        unsigned corner_mask = 0;
        for (unsigned v = 0; v < 3; ++v) {
            const unsigned corner = replay->position_index[v];
            assert(corner < 3);
            corner_mask |= 1u << corner;
            assert(replay->position[v][0] == positions[corner].x);
            assert(replay->position[v][1] == positions[corner].y);
        }
        assert(corner_mask == 7);
        mp6_rt_scene_release(scene);
    }
    Hu3DGlobalLight[0] = saved0;
    Hu3DGlobalLight[1] = saved1;
    models[2].lightBit = saved_mask;
    material = saved_material;
    panel.mesh = saved_mesh;
    assets[2].cenvNum = saved_skin;
}

static void test_snapshot_storage_reuse(void)
{
    mp6_rt_scene_drop_storage();
    HSF_MATERIAL opaque = {0}, cutout = {.attrNum = 1};
    s32 attribute_index = 0;
    cutout.attr = &attribute_index;
    uint8_t pixels[32] = {0, 0, 0x70, 0, 0x80, 0};
    HSF_BITMAP bitmap = {.dataFmt = 5, .sizeX = 4, .sizeY = 4, .data = pixels};
    HSF_ATTRIBUTE attribute = {
        .bitmap = &bitmap, .textureEnable = 1, .colorCombineMode = 1, .scale = {1, 1},
    };
    HuVec2f uv = {0.25f, 0.5f};
    HSF_BUFFER st = {.count = 1, .data = &uv};
    HSF_CONSTDATA state = {0};
    HSF_OBJECT mesh = {
        .constData = &state, .flags = HSF_MATERIAL_NEAR,
        .mesh = {.vertex = &vertices, .material = &cutout, .attribute = &attribute, .st = &st},
    };
    HU3D_DRAW_OBJ draw = {
        .model = &models[2], .object = &mesh,
        .matrix = {{1, 0, 0, 20}, {0, 1, 0, 0}, {0, 0, 1, -10}},
    };
    mp6_rt_scene_camera_begin(0);
    mp6_rt_scene_submit(&draw, &face, 1, 0, 0, 7);
    const Mp6RtSceneSnapshot *source = take_scene();
    assert(source && source->triangle_count == 1 && source->masked_triangles && source->replay_triangles);
    const uintptr_t capture_storage = (uintptr_t)source->triangles;
    Mp6RtWritableGeometry geometry;
    const Mp6RtSceneSnapshot *clone = mp6_rt_scene_clone(source, &geometry);
    assert(clone);
    const uintptr_t pose_storage = (uintptr_t)geometry.triangles;
    mp6_rt_scene_release(clone);
    clone = mp6_rt_scene_clone(source, &geometry);
    assert(clone && (uintptr_t)geometry.triangles == pose_storage);
    /* Multiple cameras can simultaneously retain independent writable poses.
     * A following four-player replay should reuse every released allocation. */
    const Mp6RtSceneSnapshot *cameras[4];
    uintptr_t storage[4];
    for (unsigned pass = 0; pass < 2; ++pass) {
        unsigned reused = 0;
        for (unsigned i = 0; i < 4; ++i) {
            cameras[i] = mp6_rt_scene_clone(source, &geometry);
            assert(cameras[i] && geometry.triangles != clone->triangles);
            geometry.triangles[0].position[0][0] = 40.0f + i;
            if (pass == 0) {
                storage[i] = (uintptr_t)geometry.triangles;
            } else {
                for (unsigned j = 0; j < 4; ++j) {
                    if ((uintptr_t)geometry.triangles == storage[j]) reused |= 1u << j;
                }
            }
        }
        for (unsigned i = 0; i < 4; ++i) {
            assert(cameras[i]->triangles[0].position[0][0] == 40.0f + i);
            mp6_rt_scene_release(cameras[i]);
        }
        if (pass == 1) assert(reused == 15);
    }
    assert(clone->triangles[0].position[0][0] == 20);
    /* A pose with edited UVs has no immutable copy of its own. Never alias
     * it or accidentally recover the original capture coordinates. */
    assert(clone->masked_triangles != source->masked_triangles);
    const Mp6RtSceneSnapshot *private_copy = mp6_rt_scene_alloc_pose(clone, &geometry, 1);
    assert(private_copy && geometry.masked_triangles);
    mp6_rt_scene_copy_range(clone, &geometry, 0, 1);
    assert(private_copy->masked_triangles != clone->masked_triangles);
    assert(private_copy->masked_triangles != source->masked_triangles);
    geometry.masked_triangles[0].uv[0][0] += 5;
    assert(private_copy->masked_triangles[0].uv[0][0] != clone->masked_triangles[0].uv[0][0]);
    mp6_rt_scene_release(private_copy);
    const Mp6RtSceneSnapshot *shared = mp6_rt_scene_alloc_pose(source, &geometry, 1);
    assert(shared && !geometry.masked_triangles);
    mp6_rt_scene_copy_range(source, &geometry, 0, 1);
    assert(shared->masked_triangles == source->masked_triangles);
    const Mp6RtMaskedTriangle expected_mask = shared->masked_triangles[0];
    mp6_rt_scene_release(source);

    mp6_rt_scene_camera_begin(0);
    mesh.mesh.material = &opaque;
    mesh.flags = 0;
    draw.matrix[0][3] = 35;
    mp6_rt_scene_submit(&draw, &face, 1, 0, 0, UINT32_MAX);
    mesh.mesh.material = &cutout;
    mesh.flags = HSF_MATERIAL_NEAR;
    mp6_rt_scene_submit(&draw, &face, 1, 0, 0, 8);
    source = take_scene();
    assert(source && source->triangle_count == 2 && (uintptr_t)source->triangles == capture_storage);
    assert(source->masked_triangles[0].maskIndex == MP6_RT_OPAQUE_MASK);
    assert(source->masked_triangles[1].maskIndex == 0 && source->replay_triangles[0].position_index[1] == 0);
    assert(source->replay_triangles[1].uv[0][0] == 0.25f);
    assert(clone->triangle_count == 1 && clone->triangles[0].position[0][0] == 20);
    assert(clone->masked_triangles[0].maskIndex == 0 && clone->opacity_texels[0] == 0);
    mp6_rt_scene_release(source);

    mp6_rt_scene_camera_begin(0);
    mesh.mesh.material = &opaque;
    mesh.flags = 0;
    mp6_rt_scene_submit(&draw, &face, 1, 0, 0, UINT32_MAX);
    source = take_scene();
    assert(source && (uintptr_t)source->triangles == capture_storage);
    assert(!source->masked_triangles && !source->replay_triangles && !source->opacity_masks);
    const Mp6RtSceneSnapshot *opaque_pose = mp6_rt_scene_clone(source, &geometry);
    assert(opaque_pose && !geometry.masked_triangles && !opaque_pose->masked_triangles);
    mp6_rt_scene_release(clone);
    assert(!memcmp(&expected_mask, shared->masked_triangles, sizeof(expected_mask)));
    mp6_rt_scene_release(shared);

    scene_enabled = 0;
    mp6_rt_scene_camera_begin(0);
    assert(!mp6_rt_scene_capturing());
    assert(source->triangles[0].position[0][0] == 35);
    assert(opaque_pose->triangles[0].position[0][0] == 35);
    mp6_rt_scene_release(opaque_pose);
    mp6_rt_scene_release(source);
    scene_enabled = 1;

    mp6_rt_scene_camera_begin(0);
    mp6_rt_scene_submit(&draw, &face, 1, 0, 0, UINT32_MAX);
    source = take_scene();
    assert(source && source->triangle_count == 1 && !source->masked_triangles);
    mp6_rt_scene_drop_storage();
    assert(source->triangles[0].position[0][0] == 35);
    mp6_rt_scene_release(source);
}

static void test_baked_receiver_capture(void)
{
    const int model = 2;
    const HU3D_LIGHT saved_light = Hu3DGlobalLight[3];
    Hu3DGlobalLight[3] = (HU3D_LIGHT){.type = 1, .dir = {0, 0, 1}, .color = {255, 255, 255, 255}};
    int8_t packed[][3] = {{0, 0, 64}, {0, 0, 64}, {0, 0, 64}};
    GXColor colors[] = {{30, 40, 50, 255}, {60, 80, 100, 255}, {100, 80, 60, 255}};
    HSF_BUFFER normals = {.count = 3, .data = packed};
    HSF_BUFFER vertex_colors = {.count = 3, .colors = colors};
    HU3D_SHADOW shadow = {
        .color = {64, 96, 128, 160}, .camPos = {2, 4, 8}, .size = 128, .near = 20, .far = 5000,
        .camTarget = {42, 34, -112},
        .lookAtMtx = {{1, 0, 0, -2}, {0, 1, 0, -4}, {0, 0, 1, -8}},
        .projMtx = {{1, 0, -0.5f, 0}, {0, -2, -0.5f, 0}, {0, 0, -1, 0}},
    };
    assets[model].cenvNum = 0;
    panel.mesh.normal = &normals;
    panel.mesh.color = &vertex_colors;
    models[model].lightBit = 1u << 3;
    state.attr = 0;
    for (int i = 0; i < 3; ++i) face.index[i].color = i;

    material.vtxMode = 0;
    mp6_rt_scene_camera_begin(0);
    assert(submit(model));
    Mp6RtSceneSnapshot *fallback_tint = take_scene();
    assert(fallback_tint && fallback_tint->has_shadow_only_receivers);
    assert(!fallback_tint->shadow_tint[0] && near(fallback_tint->shadow_tint[3], 128.f / 255.f));
    mp6_rt_scene_release(fallback_tint);

    /* Both arena materials see a contact sprite. The vehicle can still
     * receive a shadow from another moving object on the same layer. */
    {
        const OMOVL saved_overlay = omcurovl;
        const int layer = models[model].layerNo;
        omcurovl = DLL_m614dll;
        for (int i = 0; i < 3; ++i) {
            models[model].layerNo = i == 2 ? 3 : 1;
            state.attr = i == 0 ? MP6_RT_CONST_PROJECTOR_TINT : i == 1 ? MP6_RT_CONST_BAKED_LIGHTING : 0;
            mp6_rt_scene_camera_begin(0);
            assert(submit(model) == MP6_RT_RECEIVER_BAKED);
            Mp6RtSceneSnapshot *arena = take_scene();
            assert(arena && arena->caster_count == 1);
            assert(!!(arena->casters[0].flags & MP6_RT_CASTER_NATIVE_CONTACT) == (i == 2));
            assert(!!(arena->receivers[0].attenuation & MP6RT_RECEIVER_NATIVE_CONTACT) == (i != 2));
            mp6_rt_scene_release(arena);
        }
        omcurovl = DLL_m613dll;
        char *mower_name = assets[model].root->name;
        for (int i = 0; i < 4; ++i) {
            models[model].layerNo = i == 3 ? 2 : 1;
            assets[model].root->name = i == 0 ? "engin" : i == 2 ? "zen" : "ha";
            mp6_rt_scene_camera_begin(0);
            assert(submit(model) == MP6_RT_RECEIVER_BAKED);
            Mp6RtSceneSnapshot *mower = take_scene();
            assert(mower && mower->caster_count == 1);
            assert(!!(mower->casters[0].flags & MP6_RT_CASTER_NATIVE_CONTACT) == (i < 2));
            mp6_rt_scene_release(mower);
        }
        assets[model].root->name = mower_name;
        omcurovl = DLL_m674dll;
        for (int bound = 1; bound >= 0; --bound) {
            mp6_rt_scene_set_shadow_proxy(model, bound ? model + 1 : -1);
            mp6_rt_scene_camera_begin(0);
            assert(submit(model) == MP6_RT_RECEIVER_BAKED);
            Mp6RtSceneSnapshot *host = take_scene();
            assert(host && host->caster_count == 1);
            assert(!!(host->casters[0].flags & MP6_RT_CASTER_NATIVE_CONTACT) == bound);
            mp6_rt_scene_release(host);
        }
        omcurovl = DLL_m649dll;
        for (int i = 1; i <= 4; ++i) {
            models[model].layerNo = i;
            mp6_rt_scene_camera_begin(0);
            assert(submit(model) == MP6_RT_RECEIVER_BAKED);
            Mp6RtSceneSnapshot *mail = take_scene();
            assert(mail && mail->caster_count == 1);
            assert(!!(mail->casters[0].flags & MP6_RT_CASTER_NATIVE_CONTACT) == (i <= 2));
            assert(!(mail->receivers[0].attenuation & MP6RT_RECEIVER_NATIVE_CONTACT));
            mp6_rt_scene_release(mail);
        }
        omcurovl = DLL_m653dll;
        for (int i = 1; i <= 3; ++i) {
            models[model].layerNo = i;
            mp6_rt_scene_camera_begin(0);
            assert(submit(model) == MP6_RT_RECEIVER_BAKED);
            Mp6RtSceneSnapshot *car = take_scene();
            assert(car && car->caster_count == 1);
            assert(!!(car->casters[0].flags & MP6_RT_CASTER_NATIVE_CONTACT) == (i == 2));
            assert(!(car->receivers[0].attenuation & MP6RT_RECEIVER_NATIVE_CONTACT));
            mp6_rt_scene_release(car);
        }
        /* Only the captive on layer 4 follows the ghost. Both players
         * cast during play. A winner or tied players move to layer 7. */
        omcurovl = DLL_m660dll;
        const unsigned saved_attr = models[model].attr;
        for (int i = 0; i < 4; ++i) {
            models[model].layerNo = i == 0 ? 1 : i == 1 ? 7 : 4;
            models[model].attr = i == 3 ? saved_attr & ~HU3D_ATTR_SHADOW : saved_attr | HU3D_ATTR_SHADOW;
            mp6_rt_scene_camera_begin(0);
            assert(submit(model) == MP6_RT_RECEIVER_BAKED);
            Mp6RtSceneSnapshot *stage = take_scene();
            assert(stage && stage->caster_count == 1);
            assert(!!(stage->casters[0].flags & MP6_RT_CASTER_AO_ONLY) == (i == 2));
            mp6_rt_scene_release(stage);
        }
        models[model].attr = saved_attr;
        models[model].layerNo = layer;
        omcurovl = DLL_m665dll;
        for (int rider = 1; rider >= 0; --rider) {
            if (rider) models[model].attr |= HU3D_ATTR_HOOK;
            else models[model].attr &= ~HU3D_ATTR_HOOK;
            mp6_rt_scene_camera_begin(0);
            assert(submit(model) == MP6_RT_RECEIVER_BAKED);
            Mp6RtSceneSnapshot *vehicle = take_scene();
            assert(vehicle && vehicle->caster_count == 1);
            assert(!!(vehicle->casters[0].flags & MP6_RT_CASTER_NATIVE_CONTACT) == rider);
            assert(!(vehicle->receivers[0].attenuation & MP6RT_RECEIVER_NATIVE_CONTACT));
            mp6_rt_scene_release(vehicle);
        }
        omcurovl = saved_overlay;
    }

    Hu3DShadow = &shadow;
    Hu3DShadowF = TRUE;
    shadowNum = 1;
    state.attr = HU3D_CONST_SHADOW_MAP;
    mp6_rt_scene_camera_begin(0);
    HU3D_DRAW_OBJ surface = {.model = &models[model], .object = &panel};
    /* The orb samples the shadowed GX floor before the RT composite.
     * The same floor still receives its projected shadow in the final pass. */
    state.attr |= MP6_RT_CONST_CAPTURE_INPUT | MP6_RT_CONST_AO_ONLY;
    assert(!mp6_rt_scene_projected_material(&surface, &material, 0));
    assert(submit(model) == MP6_RT_RECEIVER_AUTHORED);
    Mp6RtSceneSnapshot *input = take_scene();
    assert(input && input->has_authored_shadow_receivers && input->caster_count == 1);
    assert(input->casters[0].flags == MP6_RT_CASTER_AO_ONLY);
    mp6_rt_scene_release(input);
    /* Light Breeze keeps the GX silhouette on the grass. Keep its real
     * geometry in the scene without relighting it or tracing a second map. */
    state.attr = HU3D_CONST_SHADOW_MAP | MP6_RT_CONST_NATIVE_PROJECTOR;
    mp6_rt_scene_camera_begin(0);
    assert(mp6_rt_scene_projected_receiver(&surface));
    assert(!mp6_rt_scene_projected_material(&surface, &material, 0));
    assert(submit(model) == MP6_RT_RECEIVER_NONE);
    input = take_scene();
    assert(input && !input->has_authored_shadow_receivers && input->caster_count == 1);
    assert(!input->casters[0].flags && !input->receivers[0].lightMask);
    mp6_rt_scene_release(input);
    /* The platform traces its own projector. Its solid geometry can
     * still block room lights on other objects. */
    state.attr = HU3D_CONST_SHADOW_MAP | MP6_RT_CONST_PROJECTOR_LIGHT_ONLY;
    mp6_rt_scene_camera_begin(0);
    assert(mp6_rt_scene_projected_material(&surface, &material, 0));
    assert(submit(model) == MP6_RT_RECEIVER_AUTHORED);
    input = take_scene();
    assert(input && input->has_authored_shadow_receivers && input->caster_count == 1);
    assert(!input->casters[0].flags && input->receivers[0].lightMask);
    assert(input->receivers[0].attenuation == (MP6RT_RECEIVER_SHADOW_ONLY | MP6RT_RECEIVER_AUTHORED_SHADOW));
    mp6_rt_scene_release(input);
    state.attr = HU3D_CONST_SHADOW_MAP;
    const OMOVL saved_overlay = omcurovl;
    const s16 saved_camera_no = Hu3DCameraNo;
    Hu3DCameraNo = 0;
    /* Both rink games give the coin a ground marker. Only the night
     * dome rises through the players and needs a deeper projection. */
    omcurovl = DLL_w04dll;
    {
        char *saved_name = panel.name;
        for (int night = 0; night <= 1; ++night) {
            panel.name = night ? "s_dome_a" : "b04_m122";
            state.attr = HU3D_CONST_SHADOW_MAP | (night ? MP6_RT_CONST_PROJECTOR_TINT : 0);
            mp6_rt_scene_camera_begin(0);
            assert(submit(model) == MP6_RT_RECEIVER_AUTHORED);
            input = take_scene();
            assert(input && !input->casters[0].flags);
            assert(input->receivers[0].ambient[1] == (night ? -36.0f : 0.0f));
            assert(!!(input->receivers[0].attenuation & MP6RT_RECEIVER_PROJECTED_OVER_SHADE) == night);
            mp6_rt_scene_release(input);
        }
        panel.name = "coin";
        state.attr = 0;
        for (int active = 0; active <= 1; ++active) {
            shadowNum = active;
            mp6_rt_scene_camera_begin(0);
            assert(submit(model) == MP6_RT_RECEIVER_BAKED);
            input = take_scene();
            assert(input && !!(input->casters[0].flags & MP6_RT_CASTER_NATIVE_CONTACT) == active);
            mp6_rt_scene_release(input);
        }
        uint16_t pixels[16] = {0};
        HSF_BITMAP bones = {.name = "s3b04t18", .dataFmt = 4, .sizeX = 4, .sizeY = 4, .data = pixels};
        HSF_ATTRIBUTE fossil = {.bitmap = &bones};
        HSF_ATTRIBUTE *saved_attribute = panel.mesh.attribute;
        s32 attr_index = 0;
        HSF_MATERIAL saved_material = material;
        panel.name = "bone3";
        panel.mesh.attribute = &fossil;
        material.attrNum = 1;
        material.attr = &attr_index;
        for (int i = 0; i < 3; ++i) {
            shadowNum = i != 0;
            if (i == 2) bones.name = "s3b04t25";
            mp6_rt_scene_camera_begin(0);
            assert(submit(model) == MP6_RT_RECEIVER_BAKED);
            input = take_scene();
            assert(input && !!(input->receivers[0].attenuation & MP6RT_RECEIVER_NATIVE_CONTACT) == (i == 1));
            mp6_rt_scene_release(input);
        }
        material = saved_material;
        panel.mesh.attribute = saved_attribute;
        panel.name = saved_name;
        state.attr = HU3D_CONST_SHADOW_MAP;
    }
    /* Pitifall keeps the winner's contact on the star. The raised rim
     * and the front panel still receive independent world shadows. */
    omcurovl = DLL_m655dll;
    state.attr |= MP6_RT_CONST_PROJECTOR_LIGHT_ONLY;
    HSF_MATERIAL podium[] = {material, material, material};
    panel.mesh.material = podium;
    for (int i = 0; i < 3; ++i) {
        face.mat = i;
        mp6_rt_scene_camera_begin(0);
        assert(submit(model) == MP6_RT_RECEIVER_AUTHORED);
        input = take_scene();
        assert(input && !input->casters[0].flags);
        assert(input->receivers[0].attenuation == (MP6RT_RECEIVER_SHADOW_ONLY |
               MP6RT_RECEIVER_AUTHORED_SHADOW | (i ? MP6RT_RECEIVER_PROJECTED_WORLD_SHADOW : 0)));
        mp6_rt_scene_release(input);
    }
    face.mat = 0;
    panel.mesh.material = &material;
    omcurovl = DLL_m661dll;
    state.attr = MP6_RT_CONST_BAKED_LIGHTING;
    mp6_rt_scene_camera_begin(0);
    assert(submit(model) == MP6_RT_RECEIVER_BAKED);
    input = take_scene();
    assert(input && input->receivers[0].attenuation ==
           (MP6RT_RECEIVER_SHADOW_ONLY | MP6RT_RECEIVER_NATIVE_CONTACT));
    mp6_rt_scene_release(input);
    omcurovl = DLL_m657dll;
    mp6_rt_scene_camera_begin(0);
    assert(submit(model) == MP6_RT_RECEIVER_BAKED);
    input = take_scene();
    assert(input && input->receivers[0].attenuation ==
           (MP6RT_RECEIVER_SHADOW_ONLY | MP6RT_RECEIVER_NATIVE_CONTACT));
    mp6_rt_scene_release(input);
    state.attr = HU3D_CONST_SHADOW_MAP;
    mp6_rt_scene_camera_begin(0);
    assert(submit(model) == MP6_RT_RECEIVER_AUTHORED);
    input = take_scene();
    assert(input && input->authored_shadow_aim_distance > 0.0f);
    assert(input->receivers[0].ambient[2] == input->authored_shadow_aim_distance * 0.2f);
    mp6_rt_scene_release(input);
    omcurovl = DLL_m665dll;
    state.attr |= HU3D_CONST_SHADOW_MAP_TPLVL;
    state.shadowAlpha = 76;
    mp6_rt_scene_camera_begin(0);
    assert(submit(model) == MP6_RT_RECEIVER_AUTHORED);
    input = take_scene();
    assert(input && input->receivers[0].attenuation == (MP6RT_RECEIVER_SHADOW_ONLY |
           MP6RT_RECEIVER_AUTHORED_SHADOW | MP6RT_RECEIVER_PROJECTED_WORLD_SHADOW |
           MP6RT_RECEIVER_PROJECTED_FILL | MP6RT_RECEIVER_PROJECTED_OVER_SHADE));
    assert(input->receivers[0].ambient[0] == 76.0f / 255.0f);
    assert(input->receivers[0].ambient[2] == input->authored_shadow_aim_distance * 0.2f);
    mp6_rt_scene_release(input);
    /* Rocky Road resolves only its projected road, not every surface
     * or every scene that happens to have a tinted receiver. */
    omcurovl = DLL_m644dll;
    for (int road = 0; road <= 1; ++road) {
        state.attr = HU3D_CONST_SHADOW_MAP | (road ? MP6_RT_CONST_PROJECTOR_TINT : 0);
        mp6_rt_scene_camera_begin(0);
        assert(submit(model) == MP6_RT_RECEIVER_AUTHORED);
        input = take_scene();
        assert(input && !!(input->receivers[0].attenuation & MP6RT_RECEIVER_PROJECTED_EDGE_AA) == road);
        mp6_rt_scene_release(input);
    }
    /* Keep both the original rim and the ray-tested shoe on the marked
     * surfaces. Other floors should not get the opacity adjustment. */
    const OMOVL contacts[] = {DLL_m662dll, DLL_mgmrenshodll, DLL_mgmtournamentdll};
    for (unsigned i = 0; i < sizeof(contacts) / sizeof(contacts[0]); ++i) {
        omcurovl = contacts[i];
        for (int pad = 0; pad <= 1; ++pad) {
            state.attr = HU3D_CONST_SHADOW_MAP | (pad ? MP6_RT_CONST_CAPTURE_INPUT : 0);
            mp6_rt_scene_camera_begin(0);
            assert(mp6_rt_scene_projected_material(&surface, &material, 0) == !pad);
            assert(submit(model) == MP6_RT_RECEIVER_AUTHORED);
            input = take_scene();
            assert(input && !!(input->receivers[0].attenuation & MP6RT_RECEIVER_PROJECTED_CONTACT) == pad);
            /* Sparks and dust are additive. The choice pads in m662 keep
             * their original glow contrast, including during replay. */
            assert(input->preserve_additive_light == (contacts[i] != DLL_m662dll));
            Mp6RtWritableGeometry pose;
            const Mp6RtSceneSnapshot *copy = mp6_rt_scene_clone(input, &pose);
            assert(copy && copy->preserve_additive_light == input->preserve_additive_light);
            mp6_rt_scene_release(copy);
            mp6_rt_scene_release(input);
        }
    }
    native_projection = 0;
    mp6_rt_scene_camera_begin(0);
    assert(submit(model) == MP6_RT_RECEIVER_AUTHORED);
    input = take_scene();
    assert(input && !(input->receivers[0].attenuation & MP6RT_RECEIVER_PROJECTED_CONTACT));
    mp6_rt_scene_release(input);
    native_projection = 1;
    state.attr = HU3D_CONST_SHADOW_MAP | HU3D_CONST_SHADOW_MAP_TPLVL;
    /* Dust 'til Dawn uses a 30% projection in both rooms. */
    omcurovl = DLL_m634dll;
    state.attr |= MP6_RT_CONST_PROJECTOR_TINT;
    {
        char *saved_name = panel.name;
        panel.name = "obj110";
        assert(mp6_rt_scene_projection_overlay(&surface, 6));
        assert(!mp6_rt_scene_projection_overlay(&surface, 0));
        assert(!mp6_rt_scene_projection_overlay(&surface, 5));
        panel.name = "obj45";
        assert(!mp6_rt_scene_projection_overlay(&surface, 6));
        panel.name = saved_name;
        omcurovl = DLL_m608dll;
        state.attr |= MP6_RT_CONST_RECEIVER_ONLY;
        assert(mp6_rt_scene_projection_overlay(&surface, 0));
        state.attr &= ~MP6_RT_CONST_RECEIVER_ONLY;
        omcurovl = DLL_m634dll;
    }
    mp6_rt_scene_camera_begin(0);
    assert(submit(model) == MP6_RT_RECEIVER_AUTHORED);
    input = take_scene();
    assert(input && input->receivers[0].attenuation == (MP6RT_RECEIVER_SHADOW_ONLY |
           MP6RT_RECEIVER_AUTHORED_SHADOW | MP6RT_RECEIVER_PROJECTED_WORLD_SHADOW |
           MP6RT_RECEIVER_PROJECTED_FILL | MP6RT_RECEIVER_PROJECTED_OVER_SHADE));
    assert(input->receivers[0].ambient[0] == 76.0f / 255.0f);
    mp6_rt_scene_release(input);
    state.attr &= ~MP6_RT_CONST_SURFACE_MASK;
    omcurovl = DLL_m635dll;
    for (int night = 0; night <= 1; ++night) {
        state.shadowAlpha = night ? 76 : 204;
        mp6_rt_scene_camera_begin(0);
        assert(submit(model) == MP6_RT_RECEIVER_AUTHORED);
        input = take_scene();
        assert(input && input->receivers[0].attenuation == (MP6RT_RECEIVER_SHADOW_ONLY |
               MP6RT_RECEIVER_AUTHORED_SHADOW | MP6RT_RECEIVER_PROJECTED_WORLD_SHADOW |
               MP6RT_RECEIVER_PROJECTED_CUTOUT | MP6RT_RECEIVER_PROJECTED_FILL |
               (night ? MP6RT_RECEIVER_PROJECTED_OVER_SHADE : 0)));
        assert(input->receivers[0].ambient[0] == state.shadowAlpha / 255.0f);
        mp6_rt_scene_release(input);
    }
    /* The pointing gloves can shade the contact below a player.
     * Keep the stand's 40% projection and normal emitter size. */
    omcurovl = DLL_m681dll;
    state.shadowAlpha = 102;
    mp6_rt_scene_camera_begin(0);
    assert(submit(model) == MP6_RT_RECEIVER_AUTHORED);
    input = take_scene();
    assert(input && input->receivers[0].attenuation == (MP6RT_RECEIVER_SHADOW_ONLY |
           MP6RT_RECEIVER_AUTHORED_SHADOW | MP6RT_RECEIVER_PROJECTED_WORLD_SHADOW |
           MP6RT_RECEIVER_PROJECTED_FILL | MP6RT_RECEIVER_PROJECTED_OVER_SHADE));
    assert(input->receivers[0].ambient[0] == 102.0f / 255.0f);
    assert(input->receivers[0].ambient[2] == input->authored_shadow_aim_distance);
    mp6_rt_scene_release(input);
    state.attr = HU3D_CONST_SHADOW_MAP;
    /* These scenes set opacity on the camera. Keep the projection
     * visible where the stands, plaza rim or ruined columns cast. */
    const int shaded_stages[] = { DLL_m602dll, DLL_m607dll, DLL_m621dll, DLL_m646dll };
    for (size_t i = 0; i < sizeof(shaded_stages) / sizeof(shaded_stages[0]); ++i) {
        omcurovl = shaded_stages[i];
        mp6_rt_scene_camera_begin(0);
        assert(submit(model) == MP6_RT_RECEIVER_AUTHORED);
        input = take_scene();
        assert(input && input->receivers[0].attenuation == (MP6RT_RECEIVER_SHADOW_ONLY |
               MP6RT_RECEIVER_AUTHORED_SHADOW | MP6RT_RECEIVER_PROJECTED_WORLD_SHADOW |
               MP6RT_RECEIVER_PROJECTED_FILL | MP6RT_RECEIVER_PROJECTED_OVER_SHADE));
        assert(input->receivers[0].ambient[0] == 1.0f);
        assert(input->receivers[0].ambient[2] == input->authored_shadow_aim_distance);
        mp6_rt_scene_release(input);
    }
    /* Fruit Talktail separates the caller from the moving platforms. */
    omcurovl = DLL_m670dll;
    const int fruit_layer = Hu3DData[model].layerNo;
    for (int layer = 2; layer <= 5; layer += 3) {
        Hu3DData[model].layerNo = layer;
        mp6_rt_scene_camera_begin(0);
        assert(submit(model) == MP6_RT_RECEIVER_AUTHORED);
        input = take_scene();
        assert(input && input->receivers[0].attenuation == (MP6RT_RECEIVER_SHADOW_ONLY |
               MP6RT_RECEIVER_AUTHORED_SHADOW | MP6RT_RECEIVER_PROJECTED_WORLD_SHADOW |
               (layer == 5 ? MP6RT_RECEIVER_PROJECTED_FILL : 0)));
        assert(input->receivers[0].ambient[2] == input->authored_shadow_aim_distance);
        mp6_rt_scene_release(input);
    }
    Hu3DData[model].layerNo = fruit_layer;
    /* Moving cues stay distinct under the lift, bricks, rails and launchers. */
    const OMOVL fill_overlays[] = {
        DLL_m608dll, DLL_m610dll, DLL_m614dll, DLL_m615dll, DLL_m626dll, DLL_m627dll, DLL_m629dll, DLL_m630dll,
        DLL_m653dll, DLL_m666dll, DLL_m672dll, DLL_m680dll,
    };
    for (size_t i = 0; i < sizeof(fill_overlays) / sizeof(fill_overlays[0]); ++i) {
        omcurovl = fill_overlays[i];
        mp6_rt_scene_camera_begin(0);
        assert(submit(model) == MP6_RT_RECEIVER_AUTHORED);
        input = take_scene();
        assert(input && input->receivers[0].attenuation == (MP6RT_RECEIVER_SHADOW_ONLY |
               MP6RT_RECEIVER_AUTHORED_SHADOW | MP6RT_RECEIVER_PROJECTED_WORLD_SHADOW |
               MP6RT_RECEIVER_PROJECTED_FILL));
        mp6_rt_scene_release(input);
    }
    omcurovl = DLL_m626dll;
    state.attr = HU3D_CONST_SHADOW_MAP | MP6_RT_CONST_SMOOTH_CONVEX;
    mp6_rt_scene_camera_begin(0);
    assert(submit(model) == MP6_RT_RECEIVER_AUTHORED);
    input = take_scene();
    assert(input && !input->preserve_sample_colors);
    mp6_rt_scene_release(input);
    ambient_enabled = 1;
    mp6_rt_scene_camera_begin(0);
    assert(submit(model) == MP6_RT_RECEIVER_AUTHORED);
    input = take_scene();
    assert(input && input->preserve_sample_colors);
    ambient_enabled = 0;
    assert(input && input->receivers[0].attenuation == (MP6RT_RECEIVER_SHADOW_ONLY |
           MP6RT_RECEIVER_AUTHORED_SHADOW | MP6RT_RECEIVER_PROJECTED_WORLD_SHADOW |
           MP6RT_RECEIVER_PROJECTED_FILL | (((unsigned)model + 1u) << MP6RT_RECEIVER_CONVEX_OWNER_SHIFT)));
    mp6_rt_scene_release(input);
    state.attr = HU3D_CONST_SHADOW_MAP;
    omcurovl = DLL_mdseldll;
    for (int ao = 0; ao <= 1; ++ao) {
        ambient_enabled = ao;
        mp6_rt_scene_camera_begin(0);
        assert(submit(model) == MP6_RT_RECEIVER_AUTHORED);
        input = take_scene();
        assert(input && input->preserve_sample_colors == ao);
        mp6_rt_scene_release(input);
    }
    ambient_enabled = 0;
    omcurovl = DLL_m632dll;
    mp6_rt_scene_camera_begin(0);
    assert(submit(model) == MP6_RT_RECEIVER_AUTHORED);
    input = take_scene();
    assert(input && (input->receivers[0].attenuation & MP6RT_RECEIVER_PROJECTED_REVERSE));
    mp6_rt_scene_release(input);
    /* Money Belt uses one item for its preview and the actual prize. */
    omcurovl = DLL_m622dll;
    const int saved_layer = Hu3DData[model].layerNo;
    mp6_rt_scene_camera_begin(0);
    Hu3DData[model].layerNo = 0;
    assert(!submit(model));
    Hu3DData[model].layerNo = 1;
    assert(!submit(model));
    Hu3DData[model].layerNo = 2;
    assert(submit(model) == MP6_RT_RECEIVER_AUTHORED);
    input = take_scene();
    assert(input && input->triangle_count == 1);
    mp6_rt_scene_release(input);
    Hu3DData[model].layerNo = saved_layer;
    /* The race is copied onto a monitor before lighting. Switching to
     * the room camera restores traced projection on the same material. */
    omcurovl = DLL_m647dll;
    mp6_rt_scene_camera_begin(0);
    assert(!mp6_rt_scene_projected_material(&surface, &material, 0));
    assert(submit(model) == MP6_RT_RECEIVER_AUTHORED);
    input = take_scene();
    assert(input && input->has_authored_shadow_receivers);
    mp6_rt_scene_release(input);
    Hu3DCameraNo = 1;
    mp6_rt_scene_camera_begin(1);
    assert(mp6_rt_scene_projected_material(&surface, &material, 0));
    mp6_rt_scene_camera_end(1);
    Hu3DCameraNo = saved_camera_no;
    omcurovl = saved_overlay;
    mp6_rt_scene_camera_begin(0);
    assert(mp6_rt_scene_projected_material(&surface, &material, 0));
    assert(!mp6_rt_scene_projected_material(&surface, &material, 0.5f));
    material.pass = 1;
    assert(!mp6_rt_scene_projected_material(&surface, &material, 0));
    material.pass = 0;
    state.attr |= HU3D_CONST_ALTBLEND;
    assert(!mp6_rt_scene_projected_material(&surface, &material, 0));
    state.attr &= ~HU3D_CONST_ALTBLEND;
    assert(submit(model) == MP6_RT_RECEIVER_AUTHORED);
    material.vtxMode = 5;
    assert(submit(model) == MP6_RT_RECEIVER_AUTHORED);
    colors[0].a = 128;
    assert(!submit(model)); /* Blended vertex colors stay out of opaque shadow coverage. */
    colors[0].a = 255;
    material.hiliteScale = 50.0f;
    material.vtxMode = 2;
    assert(submit(model) == MP6_RT_RECEIVER_AUTHORED);
    material.vtxMode = 3;
    assert(submit(model) == MP6_RT_RECEIVER_AUTHORED);
    material.flags = HSF_MATERIAL_HILITE;
    assert(submit(model) == MP6_RT_RECEIVER_AUTHORED); /* Custom highlight maps use the authored path. */
    material.flags = 0;
    material.vtxMode = 1;
    panel.name = "stage_shadow";
    mp6_rt_scene_classify_asset(model, 0x690008);
    assert(!(state.attr & MP6_RT_CONST_SHADOW_DECAL));
    /* A diffuse floor still needs the game's projection. It must not
     * silently substitute a second, offset shadow from the scene light. */
    assert(submit(model) == MP6_RT_RECEIVER_AUTHORED);
    models[model].lightBit = 1u << 2; /* This model has no usable global light. */
    assert(submit(model) == MP6_RT_RECEIVER_AUTHORED);
    models[model].lightBit = 1u << 3;
    normals.count = 0; /* An unsupported world material still has its authored shadow. */
    assert(submit(model) == MP6_RT_RECEIVER_AUTHORED);
    normals.count = 3;
    state.attr = 0;
    ground_decal = 1;
    assert(!submit(model)); /* The existing depth-writing surface owns the receiver. */
    ground_decal = 0;

    Mp6RtSceneSnapshot *scene = take_scene();
    assert(!mp6_rt_scene_projected_material(&surface, &material, 0));
    assert(scene && scene->triangle_count == 8 && !scene->has_shadow_only_receivers);
    for (int i = 0; i < 4; ++i) {
        assert(scene->receivers[i].lightMask == (1u << 3));
        assert(scene->receivers[i].attenuation == (MP6RT_RECEIVER_SHADOW_ONLY |
            MP6RT_RECEIVER_AUTHORED_SHADOW | MP6RT_RECEIVER_PROJECTED_WORLD_SHADOW));
        assert(scene->receivers[i].ambient[0] == 1.0f);
        assert(scene->receivers[i].ambient[1] == 0.0f);
        assert(scene->receivers[i].ambient[2] == 130.0f);
    }
    assert(scene->has_authored_shadow_receivers);
    assert(scene->authored_shadow_aim_distance == 130.0f);
    const int authored[] = {4, 5, 6, 7};
    for (unsigned index = 0; index < sizeof(authored) / sizeof(authored[0]); ++index) {
        const int i = authored[index];
        assert(scene->receivers[i].attenuation == (MP6RT_RECEIVER_SHADOW_ONLY | MP6RT_RECEIVER_AUTHORED_SHADOW));
        assert(scene->receivers[i].ambient[1] == 0.0f);
        assert(scene->receivers[i].ambient[2] == 130.0f);
    }
    assert(near(scene->shadow_tint[0], 64.f / 255.f));
    assert(near(scene->shadow_tint[3], 160.f / 255.f));
    Mp6RtWritableGeometry geometry;
    const Mp6RtSceneSnapshot *clone = mp6_rt_scene_clone(scene, &geometry);
    assert(clone && clone->has_authored_shadow_receivers &&
           !memcmp(clone->shadow_tint, scene->shadow_tint, sizeof(scene->shadow_tint)));
    assert(geometry.receivers[0].attenuation & MP6RT_RECEIVER_PROJECTED_WORLD_SHADOW);
    mp6_rt_scene_release(clone);
    mp6_rt_scene_release(scene);

    models[model].projBit = 1;
    mp6_rt_scene_camera_begin(0);
    assert(submit(model) == MP6_RT_RECEIVER_BAKED);
    state.attr = HU3D_CONST_SHADOW_MAP;
    assert(submit(model) == MP6_RT_RECEIVER_AUTHORED);
    scene = take_scene();
    assert(scene && scene->triangle_count == 2 && scene->has_shadow_only_receivers &&
           scene->has_authored_shadow_receivers);
    assert(scene->receivers[0].attenuation == MP6RT_RECEIVER_SHADOW_ONLY);
    assert(scene->receivers[1].attenuation & MP6RT_RECEIVER_AUTHORED_SHADOW);
    mp6_rt_scene_release(scene);
    /* Conveyor Bolt uses the cloud's shadow as a warning. The composite
     * scales world shadows to 70 percent, so check the displayed opacity. */
    omcurovl = DLL_m631dll;
    shadow.color.a = 128;
    mp6_rt_scene_camera_begin(0);
    assert(submit(model) == MP6_RT_RECEIVER_AUTHORED);
    scene = take_scene();
    assert(scene && near(0.70f * scene->shadow_tint[3], 128.f / 255.f));
    mp6_rt_scene_release(scene);
    omcurovl = DLL_m627dll;
    shadow.color.a = 76;
    mp6_rt_scene_camera_begin(0);
    assert(submit(model) == MP6_RT_RECEIVER_AUTHORED);
    scene = take_scene();
    assert(scene && near(0.70f * scene->shadow_tint[3], 76.f / 255.f));
    mp6_rt_scene_release(scene);
    shadow.color.a = 160;
    omcurovl = saved_overlay;
    /* Stage Fright uses a negative field of view. Both axes flip in
     * the raster pass, leaving the projector's world-space extent intact. */
    shadow.projMtx[0][0] = -1;
    shadow.projMtx[1][1] = 2;
    mp6_rt_scene_camera_begin(0);
    assert(submit(model) == MP6_RT_RECEIVER_AUTHORED);
    scene = take_scene();
    assert(scene && scene->has_authored_shadow_receivers);
    assert(near(scene->authored_shadow_frustum[0], 0.5f - 1.0f / shadow.size));
    assert(near(scene->authored_shadow_frustum[1], (0.5f - 1.0f / shadow.size) / 2));
    mp6_rt_scene_release(scene);
    shadow.projMtx[0][0] = 0;
    mp6_rt_scene_camera_begin(0);
    assert(submit(model) != MP6_RT_RECEIVER_AUTHORED);
    mp6_rt_scene_camera_end(0);
    models[model].projBit = 0;
    state.attr = 0;
    Hu3DGlobalLight[3] = saved_light;
}

static void test_authored_ui_shadows(void)
{
    HSF_CONSTDATA book_state = {.attr = HU3D_CONST_SHADOW_MAP | HU3D_CONST_SHADOW_MAP_TPLVL,
                                .shadowAlpha = 128};
    HSF_CONSTDATA tag_state = {.attr = 1u << 10};
    HSF_OBJECT book = panel, tag = panel;
    int8_t packed[][3] = {{0, 0, 64}, {0, 0, 64}, {0, 0, 64}};
    HSF_BUFFER normals = {.count = 3, .data = packed};
    HSF_MATERIAL book_material = {.vtxMode = 1};
    book.mesh.normal = &normals;
    book.mesh.material = &book_material;
    models[2].lightBit = 1u << 3;
    book.constData = &book_state;
    tag.constData = &tag_state;
    HSF_OBJECT *original_book = assets[2].root, *original_tag = assets[3].root;
    assets[2].root = &book;
    assets[3].root = &tag;
    HU3D_SHADOW shadow = {
        .color = {64, 96, 128, 160}, .camPos = {2, 4, 8}, .size = 128, .near = 20, .far = 5000,
        .camTarget = {2, 4, -1292},
        .lookAtMtx = {{1, 0, 0, -2}, {0, 1, 0, -4}, {0, 0, 1, -8}},
        .projMtx = {{1, 0, -0.5f, 0}, {0, -2, -0.5f, 0}, {0, 0, -1, 0}},
    };
    Hu3DShadow = &shadow;
    Hu3DShadowF = TRUE;
    shadowNum = 1;
    Hu3DCameraMtx[2][3] = -10;
    mp6_rt_scene_classify_asset(2, FILESEL_HSF_BOOK);
    mp6_rt_scene_classify_asset(3, FILESEL_HSF_SIORI);
    mp6_rt_scene_classify_asset(4, FILESEL_HSF_BACKGROUND);

    mp6_rt_scene_camera_begin(0);
    assert(!submit(3)); /* Object flag alone does not enable casting. */
    assert(!take_scene());
    models[3].attr |= HU3D_ATTR_SHADOW;

    mp6_rt_scene_camera_begin(0);
    assert(submit(2) == MP6_RT_RECEIVER_AUTHORED);
    assert(!submit(3)); /* Caster has no receiver material replay. */
    assert(!submit(4));
    Mp6RtSceneSnapshot *scene = take_scene();
    assert(scene && scene->triangle_count == 2 && scene->caster_count == 2);
    assert(scene->has_authored_shadow_receivers && !scene->has_shadow_only_receivers);
    assert(scene->casters[0].flags == MP6_RT_CASTER_UI);
    assert(scene->casters[1].flags == (MP6_RT_CASTER_UI | MP6_RT_CASTER_AUTHORED_SHADOW));
    assert(scene->casters[1].authored_opacity == 255);
    assert(scene->receivers[0].attenuation == (MP6RT_RECEIVER_SHADOW_ONLY | MP6RT_RECEIVER_AUTHORED_SHADOW));
    assert(scene->receivers[0].lightMask && !scene->receivers[1].lightMask);
    assert(scene->light_count == 0);
    assert(near(scene->receivers[0].ambient[0], 128.f / 255.f));
    assert(scene->receivers[0].ambient[1] == 0.25f);
    assert(scene->authored_shadow_aim_distance == 1300.0f);
    assert(scene->receivers[0].ambient[2] == 1300.0f && !scene->receivers[1].ambient[2]);
    assert(near(scene->shadow_tint[3], 160.f / 255.f));
    assert(scene->authored_shadow_position[0] == 2 && scene->authored_shadow_position[1] == 4 &&
           scene->authored_shadow_position[2] == -2);
    assert(near(scene->authored_shadow_frustum[0], 0.5f - 1.0f / 128.0f));
    assert(near(scene->authored_shadow_frustum[1], 0.25f - 0.5f / 128.0f));
    assert(scene->authored_shadow_frustum[2] == 20 && scene->authored_shadow_frustum[3] == 5000);
    assert(scene->authored_shadow_axes[2][2] == 1);
    Mp6RtWritableGeometry geometry;
    const Mp6RtSceneSnapshot *clone = mp6_rt_scene_clone(scene, &geometry);
    assert(clone && clone->has_authored_shadow_receivers &&
           !memcmp(clone->authored_shadow_position, scene->authored_shadow_position,
                   sizeof(scene->authored_shadow_position)));
    assert(clone->authored_shadow_aim_distance == 1300.0f && geometry.receivers[0].ambient[2] == 1300.0f);
    mp6_rt_scene_release(clone);
    mp6_rt_scene_release(scene);

    mp6_rt_scene_mark_ui(3, 0); /* A world caster also participates in the original projector. */
    mp6_rt_scene_camera_begin(0);
    assert(submit(2) == MP6_RT_RECEIVER_AUTHORED);
    assert(!submit(3));
    scene = take_scene();
    assert(scene && (scene->casters[1].flags & MP6_RT_CASTER_AUTHORED_SHADOW));
    assert(!(scene->casters[1].flags & (MP6_RT_CASTER_UI | MP6_RT_CASTER_AUTHORED_ONLY)));
    assert(scene->casters[1].authored_opacity == 255);
    mp6_rt_scene_release(scene);

    /* One display-list batch can contain opaque and vertex-blended faces.
     * Only the opaque faces belong to the ordinary world AS. */
    HSF_MATERIAL vertex_material = material;
    vertex_material.vtxMode = 5;
    GXColor colors[] = {{255, 255, 255, 255}, {255, 255, 255, 128}};
    HSF_BUFFER vertex_colors = {.count = 2, .colors = colors};
    HSF_FACE mixed[] = {face, face, face};
    mixed[1].index[1].color = 1;
    HU3D_DRAW_OBJ mixed_draw = {
        .model = &models[3], .object = &tag,
        .matrix = {{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, -10}},
    };
    tag.mesh.color = &vertex_colors;
    tag.mesh.material = &vertex_material;
    mp6_rt_scene_camera_begin(0);
    assert(!mp6_rt_scene_submit(&mixed_draw, mixed, 3, 0, 0, replay_position));
    scene = take_scene();
    assert(scene && scene->triangle_count == 3 && scene->caster_count == 3);
    for (int i = 0; i < 3; ++i) {
        assert(scene->casters[i].first_triangle == (size_t)i && scene->casters[i].triangle_count == 1);
        assert(scene->casters[i].authored_opacity == 255);
        assert(scene->casters[i].flags == (MP6_RT_CASTER_AUTHORED_SHADOW |
            (i == 1 ? MP6_RT_CASTER_AUTHORED_ONLY : 0)));
    }
    mp6_rt_scene_release(scene);

    ray_shadows = 0;
    mp6_rt_scene_camera_begin(0);
    assert(!mp6_rt_scene_submit(&mixed_draw, mixed, 3, 0, 0, replay_position));
    scene = take_scene();
    assert(scene && scene->triangle_count == 2 && scene->caster_count == 1);
    assert(scene->casters[0].triangle_count == 2 && !scene->casters[0].flags);
    mp6_rt_scene_release(scene);
    ray_shadows = 1;
    tag.mesh.color = panel.mesh.color;
    tag.mesh.material = panel.mesh.material;

    HU3D_DRAW_OBJ culled = {
        .model = &models[3], .object = &tag,
        .matrix = {{1, 0, 0, 1234}, {0, 1, 0, 0}, {0, 0, 1, -10}},
    };
    mp6_rt_scene_camera_begin(0);
    assert(mp6_rt_scene_casts_projected_shadow(&culled));
    mp6_rt_scene_submit_culled_caster(&culled, &face, 1, 0.0f, 0, 0);
    scene = take_scene();
    assert(scene && scene->caster_count == 1 && scene->triangle_count == 1);
    assert(scene->casters[0].flags == (MP6_RT_CASTER_AUTHORED_SHADOW | MP6_RT_CASTER_AUTHORED_ONLY));
    assert(scene->triangles[0].position[0][0] == 1234 && !scene->receivers[0].lightMask);
    assert(scene->casters[0].replay_position == UINT32_MAX);
    mp6_rt_scene_release(scene);

    HSF_MATERIAL translucent_tag = material;
    translucent_tag.invAlpha = 0.4f;
    tag.mesh.material = &translucent_tag;
    mp6_rt_scene_camera_begin(0);
    assert(submit(2) == MP6_RT_RECEIVER_AUTHORED);
    HU3D_DRAW_OBJ fractional = {
        .model = &models[3], .object = &tag,
        .matrix = {{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, -10}},
    };
    assert(!mp6_rt_scene_submit(&fractional, &face, 1, translucent_tag.invAlpha, 0, replay_position));
    scene = take_scene();
    assert(scene && scene->has_authored_shadow_receivers && scene->caster_count == 2);
    assert(scene->casters[1].flags == (MP6_RT_CASTER_AUTHORED_SHADOW | MP6_RT_CASTER_AUTHORED_ONLY));
    assert(scene->casters[1].authored_opacity == 153);
    mp6_rt_scene_release(scene);

    mp6_rt_scene_classify_asset(3, FILESEL_HSF_SIORI);
    ray_shadows = 0;
    mp6_rt_scene_camera_begin(0);
    assert(!submit(2) && !submit(3) && !submit(4));
    assert(!take_scene()); /* AO alone excludes every UI model. */

    ray_shadows = 1;
    Hu3DShadow = NULL;
    Hu3DShadowF = FALSE;
    shadowNum = 0;
    Hu3DCameraMtx[2][3] = 0;
    models[3].attr &= ~HU3D_ATTR_SHADOW;
    for (int i = 2; i <= 4; ++i) {
        ground_file[i] = 0;
        mp6_rt_scene_classify_asset(i, file_ids[i]);
        assert(ground_file[i] == file_ids[i]);
    }
    assets[2].root = original_book;
    assets[3].root = original_tag;
}

static void test_shadow_decoration_roles(void)
{
    HSF_CONSTDATA shadow_state = {0}, lit_state = {.attr = HU3D_CONST_SHADOW_MAP};
    HSF_OBJECT meshes[] = {panel, panel};
    meshes[0].type = meshes[1].type = HSF_OBJ_MESH;
    meshes[0].constData = &shadow_state;
    meshes[1].constData = &lit_state;
    meshes[0].name = "m630_dai_kage";
    meshes[1].name = "stage_shadow";
    HSF_DATA asset = {.object = meshes, .objectNum = 1, .root = meshes};
    HSF_DATA *const original_asset = models[2].hsf;
    models[2].hsf = &asset;
    mp6_rt_scene_classify_asset(2, 0x590007);
    assert(shadow_state.attr & MP6_RT_CONST_SHADOW_DECAL);

    HU3D_DRAW_OBJ draw = {
        .model = &models[2], .object = &meshes[0],
        .matrix = {{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, -10}},
    };
    mp6_rt_scene_camera_begin(0);
    mp6_rt_scene_submit(&draw, &face, 1, 0, 0, UINT32_MAX);
    assert(!take_scene());
    ray_shadows = 0;
    mp6_rt_scene_camera_begin(0);
    mp6_rt_scene_submit(&draw, &face, 1, 0, 0, UINT32_MAX);
    assert(!take_scene()); /* Draw the decal normally, without a second AO silhouette. */
    ray_shadows = 1;

    shadow_state.attr = 0;
    asset.objectNum = 2;
    meshes[0].name = "iwagoro";
    meshes[1].name = "iwagoro2";
    mp6_rt_scene_classify_asset(2, 0x400008);
    assert(!shadow_state.attr);
    mp6_rt_scene_classify_asset(2, 0x400001);
    assert(shadow_state.attr == MP6_RT_CONST_SMOOTH_CONVEX);
    assert(lit_state.attr == HU3D_CONST_SHADOW_MAP);
    shadow_state.attr = 0;
    meshes[0].name = "body";
    meshes[1].name = "mouth";
    mp6_rt_scene_classify_asset(2, 0x410018);
    assert(shadow_state.attr == MP6_RT_CONST_SMOOTH_CONVEX);
    assert(lit_state.attr == HU3D_CONST_SHADOW_MAP);
    shadow_state.attr = 0;
    for (int night = 0; night < 2; ++night) {
        char *const reef[] = {"cyl50", "cyl51", "cyl52", "cyl53", "cyl56", "cyl57"};
        for (unsigned i = 0; i < sizeof(reef) / sizeof(reef[0]); ++i) {
            shadow_state.attr = 0;
            meshes[0].name = reef[i];
            meshes[1].name = i % 2 ? "cyl48" : "cyl49";
            mp6_rt_scene_classify_asset(2, night ? 0x4e001d : 0x4e0002);
            assert(shadow_state.attr == MP6_RT_CONST_RASTER_ONLY && lit_state.attr == HU3D_CONST_SHADOW_MAP);
        }
    }
    shadow_state.attr = 0;
    meshes[0].name = "sphere5";
    meshes[1].name = "sphere2";
    for (int night = 0; night < 2; ++night) {
        meshes[0].flags = meshes[1].flags = panel.flags;
        mp6_rt_scene_classify_asset(2, night ? 0x4e001d : 0x4e0002);
        assert(!shadow_state.attr);
        assert(meshes[0].flags == (panel.flags | MP6_HSF_BANK));
        assert(meshes[1].flags == (panel.flags | MP6_HSF_WATER));
    }
    /* Each following fixture represents a fresh HSF load. */
    meshes[0].flags = meshes[1].flags = panel.flags;
    mp6_rt_scene_classify_asset(2, 0x4e000e);
    assert(shadow_state.attr == MP6_RT_CONST_BAKED_LIGHTING);
    assert(lit_state.attr == HU3D_CONST_SHADOW_MAP);
    for (unsigned night = 0; night < 2; ++night) {
        const unsigned flags = meshes[0].flags;
        meshes[0].name = "obj2";
        meshes[1].name = "obj4";
        shadow_state.attr = 0;
        mp6_rt_scene_classify_asset(2, 0x490023 + night);
        assert(!shadow_state.attr && lit_state.attr == HU3D_CONST_SHADOW_MAP); /* rotors */
        meshes[1].name = night ? "obj57" : "obj6";
        mp6_rt_scene_classify_asset(2, 0x490000 + 4 * night);
        assert(shadow_state.attr == (MP6_RT_CONST_BAKED_LIGHTING | MP6_RT_CONST_RECEIVER_ONLY));
        assert(lit_state.attr == HU3D_CONST_SHADOW_MAP); /* fence */
        shadow_state.attr = 0;
        meshes[0].name = night ? "obj61" : "cyl6";
        meshes[1].name = "ground";
        mp6_rt_scene_classify_asset(2, 0x490000 + 4 * night);
        assert(shadow_state.attr == (MP6_RT_CONST_BAKED_LIGHTING | MP6_RT_CONST_RECEIVER_ONLY));
        assert(lit_state.attr == (HU3D_CONST_SHADOW_MAP | MP6_RT_CONST_PROJECTOR_TINT));
        shadow_state.attr = 0;
        lit_state.attr = HU3D_CONST_SHADOW_MAP;
        meshes[0].name = night ? "obj6" : "tree";
        meshes[1].name = "star";
        const unsigned attr = models[2].attr;
        const int overlay = omcurovl;
        omcurovl = DLL_m614dll;
        models[2].attr |= HU3D_ATTR_ZWRITE_OFF;
        mp6_rt_scene_camera_begin(0);
        mp6_rt_scene_submit(&draw, &face, 1, 0, 0, UINT32_MAX);
        assert(!take_scene());
        mp6_rt_scene_classify_asset(2, 0x49000d + night);
        assert(meshes[1].flags == panel.flags);
        assert(shadow_state.attr == (night ? 0u : MP6_RT_CONST_SMOOTH_CONVEX));
        mp6_rt_scene_camera_begin(0);
        mp6_rt_scene_submit(&draw, &face, 1, 0, 0, UINT32_MAX);
        Mp6RtSceneSnapshot *trunk = take_scene();
        assert(trunk && trunk->caster_count == 1);
        mp6_rt_scene_release(trunk);
        mp6_rt_scene_camera_begin(0);
        mp6_rt_scene_submit(&draw, &face, 1, 0.25f, 0, UINT32_MAX);
        assert(!take_scene());
        meshes[0].flags = flags;
        omcurovl = overlay;
        models[2].attr = attr;
    }
    meshes[0].name = "sphere3";
    mp6_rt_scene_classify_asset(2, 0x49000b);
    assert(shadow_state.attr == MP6_RT_CONST_SMOOTH_CONVEX);
    assert(lit_state.attr == HU3D_CONST_SHADOW_MAP);
    static char *const pump_surfaces[] = {"orange_floor", "cyl7", "neji4"};
    for (unsigned i = 0; i < sizeof(pump_surfaces) / sizeof(pump_surfaces[0]); ++i) {
        meshes[0].name = pump_surfaces[i];
        meshes[1].name = "cyl10";
        for (uint32_t file = 0x580000; file <= 0x580001; ++file) {
            shadow_state.attr = 0;
            mp6_rt_scene_classify_asset(2, file);
            assert(shadow_state.attr == MP6_RT_CONST_BAKED_LIGHTING);
            assert(lit_state.attr == HU3D_CONST_SHADOW_MAP);
        }
    }
    static const uint32_t sea_models[] = {0x4e0013, 0x4e0014, 0x4e001f, 0x4e0020};
    for (unsigned i = 0; i < sizeof(sea_models) / sizeof(sea_models[0]); ++i) {
        meshes[0].name = (i & 1) ? "sea00" : "sea01";
        meshes[1].name = "ship00";
        shadow_state.attr = 0;
        mp6_rt_scene_classify_asset(2, 0x4e0015);
        assert(!shadow_state.attr);
        mp6_rt_scene_classify_asset(2, sea_models[i]);
        assert(shadow_state.attr == MP6_RT_CONST_COLOR_LAYER);
        assert(lit_state.attr == HU3D_CONST_SHADOW_MAP);
    }
    shadow_state.attr = 0;
    /* The temporary flash covers the players. The nearby orb still
     * contributes its own projected shadow and the chains are physical. */
    const unsigned before_flash[2] = {meshes[0].flags, meshes[1].flags};
    for (unsigned side = 0; side < 2; ++side) {
        meshes[0].name = side ? "wall_amiYOKO" : "wall_amiTATE";
        meshes[1].name = "wall_amiShadow";
        mp6_rt_scene_classify_asset(2, 0x8a0012);
        assert(meshes[0].flags == before_flash[0]);
        mp6_rt_scene_classify_asset(2, 0x8a0010 + side);
        assert(meshes[0].flags == (before_flash[0] | (1u << 27)));
        assert(meshes[1].flags == before_flash[1]);
        meshes[0].flags = before_flash[0];
    }
    meshes[0].name = "ef_spark";
    mp6_rt_scene_classify_asset(2, 0x410014);
    assert(mp6_rt_scene_ui_model(&models[2]) && shadow_state.attr == MP6_RT_CONST_COLOR_LAYER);
    shadow_state.attr = 0;
    lit_state.attr = HU3D_CONST_SHADOW_MAP;
    mp6_rt_scene_classify_asset(2, 0x410015);
    assert(!mp6_rt_scene_ui_model(&models[2]) && !shadow_state.attr);
    meshes[0].name = "grid6";
    meshes[1].name = "grid9";
    mp6_rt_scene_classify_asset(2, 0x570007);
    assert(shadow_state.attr == MP6_RT_CONST_COLOR_LAYER);
    assert(lit_state.attr == (HU3D_CONST_SHADOW_MAP | MP6_RT_CONST_COLOR_LAYER));
    assert(meshes[0].flags == before_flash[0] && meshes[1].flags == before_flash[1]);
    shadow_state.attr = 0;
    lit_state.attr = HU3D_CONST_SHADOW_MAP;
    mp6_rt_scene_classify_asset(2, 0x570003);
    assert(!mp6_rt_scene_ui_model(&models[2]) && !shadow_state.attr);
    assert(meshes[0].flags == (before_flash[0] | (1u << 27)));
    assert(meshes[1].flags == (before_flash[1] | (1u << 27)));
    meshes[0].flags = before_flash[0];
    meshes[1].flags = before_flash[1];
    meshes[0].name = "sphere1";
    meshes[1].name = "sphere10";
    mp6_rt_scene_classify_asset(2, 0x570002);
    assert(!shadow_state.attr);
    mp6_rt_scene_classify_asset(2, 0x570008);
    assert(!mp6_rt_scene_ui_model(&models[2]));
    assert(shadow_state.attr == MP6_RT_CONST_COLOR_LAYER);
    assert(lit_state.attr == HU3D_CONST_SHADOW_MAP);
    shadow_state.attr = 0;
    meshes[0].name = "cube30";
    meshes[1].name = "cyl169";
    mp6_rt_scene_classify_asset(2, 0x570002);
    assert(!shadow_state.attr);
    assert(meshes[0].flags == (before_flash[0] | (1u << 27)));
    assert(meshes[1].flags == before_flash[1]);
    meshes[0].flags = before_flash[0];
    mp6_rt_scene_classify_asset(2, 0x570003);
    assert(meshes[0].flags == before_flash[0]);
    assert(shadow_state.attr == (MP6_RT_CONST_CAPTURE_INPUT | MP6_RT_CONST_AO_ONLY));
    assert(lit_state.attr == HU3D_CONST_SHADOW_MAP);
    /* Only the day course sets up the boats' shadow map. Both the sand
     * and the star platform appear in the copy used by the water. */
    shadow_state.attr = 0;
    meshes[0].name = "kaitei";
    meshes[1].name = "yuka_hosi";
    mp6_rt_scene_classify_asset(2, 0x460004);
    assert(!shadow_state.attr && lit_state.attr == HU3D_CONST_SHADOW_MAP);
    mp6_rt_scene_classify_asset(2, 0x460002);
    assert(shadow_state.attr == MP6_RT_CONST_CAPTURE_INPUT);
    assert(lit_state.attr == (HU3D_CONST_SHADOW_MAP | MP6_RT_CONST_CAPTURE_INPUT));
    shadow_state.attr = 0;
    lit_state.attr = HU3D_CONST_SHADOW_MAP;
    meshes[0].name = "pole_solid1";
    meshes[1].name = "misaki";
    mp6_rt_scene_classify_asset(2, 0x620006);
    assert(!shadow_state.attr && lit_state.attr == HU3D_CONST_SHADOW_MAP);
    mp6_rt_scene_classify_asset(2, 0x620005);
    assert(!shadow_state.attr && lit_state.attr == (HU3D_CONST_SHADOW_MAP | MP6_RT_CONST_NATIVE_PROJECTOR));
    lit_state.attr = HU3D_CONST_SHADOW_MAP;
    meshes[0].name = "daiza1";
    meshes[1].name = "daiza2";
    mp6_rt_scene_classify_asset(2, 0x620005);
    assert(shadow_state.attr == MP6_RT_CONST_NATIVE_PROJECTOR);
    assert(lit_state.attr == (HU3D_CONST_SHADOW_MAP | MP6_RT_CONST_NATIVE_PROJECTOR));
    shadow_state.attr = 0;
    lit_state.attr = HU3D_CONST_SHADOW_MAP;
    meshes[0].name = "stage";
    meshes[1].name = "c_stage";
    mp6_rt_scene_classify_asset(2, 0x630001);
    assert(!shadow_state.attr && lit_state.attr == HU3D_CONST_SHADOW_MAP);
    mp6_rt_scene_classify_asset(2, 0x630006);
    assert(shadow_state.attr == MP6_RT_CONST_PROJECTOR_LIGHT_ONLY);
    assert(lit_state.attr == HU3D_CONST_SHADOW_MAP);
    shadow_state.attr = 0;
    meshes[0].name = "goal1";
    meshes[1].name = "light01";
    mp6_rt_scene_classify_asset(2, 0x720000);
    assert(!shadow_state.attr && lit_state.attr == HU3D_CONST_SHADOW_MAP);
    mp6_rt_scene_classify_asset(2, 0x720001);
    assert(shadow_state.attr == MP6_RT_CONST_PROJECTOR_LIGHT_ONLY && lit_state.attr == HU3D_CONST_SHADOW_MAP);
    /* Only the arena floor in each Word Herd set uses 253 as solid
     * coverage for the player, apple and fence projections. */
    meshes[0].name = "jimen";
    meshes[1].name = "kage";
    for (uint32_t file = 0x800010; file <= 0x800012; ++file) {
        shadow_state.attr = HU3D_CONST_SHADOW_MAP;
        meshes[0].flags &= ~MP6_HSF_SOLID_ALPHA_253;
        mp6_rt_scene_classify_asset(2, file);
        assert(!!(meshes[0].flags & MP6_HSF_SOLID_ALPHA_253) == (file != 0x800012));
        assert(shadow_state.attr == (HU3D_CONST_SHADOW_MAP |
               (file == 0x800012 ? 0 : MP6_RT_CONST_PROJECTOR_LIGHT_ONLY)));
        assert(lit_state.attr == HU3D_CONST_SHADOW_MAP);
    }
    /* Sunday Drivers has a different light on the night stage.
     * Keep daylight and the grass outside the platform independent. */
    shadow_state.attr = HU3D_CONST_SHADOW_MAP;
    meshes[0].name = "hosi_dai";
    meshes[1].name = "zimenn";
    mp6_rt_scene_classify_asset(2, 0x6b0000);
    assert(shadow_state.attr == HU3D_CONST_SHADOW_MAP && lit_state.attr == HU3D_CONST_SHADOW_MAP);
    mp6_rt_scene_classify_asset(2, 0x6b0001);
    assert(shadow_state.attr == (HU3D_CONST_SHADOW_MAP | MP6_RT_CONST_PROJECTOR_LIGHT_ONLY));
    assert(lit_state.attr == HU3D_CONST_SHADOW_MAP);
    /* The sixteen tiles share a projection with the two torch pools.
     * Only the painted backdrop should leave the ray scene. */
    for (unsigned file = 0x4c0000; file <= 0x4c0011; ++file) {
        shadow_state.attr = lit_state.attr = HU3D_CONST_SHADOW_MAP;
        meshes[0].name = "field1";
        meshes[1].name = "field16";
        mp6_rt_scene_classify_asset(2, file);
        unsigned role = file > 0x4c0000 && file < 0x4c0011 ? MP6_RT_CONST_NATIVE_PROJECTOR : 0;
        assert(shadow_state.attr == (HU3D_CONST_SHADOW_MAP | role));
        assert(lit_state.attr == shadow_state.attr);
    }
    for (unsigned end = 0; end < 2; ++end) {
        shadow_state.attr = HU3D_CONST_SHADOW_MAP;
        meshes[0].name = end ? "bg_field_end" : "obj3";
        meshes[1].name = "cube2";
        mp6_rt_scene_classify_asset(2, 0x4c0012);
        assert(shadow_state.attr == HU3D_CONST_SHADOW_MAP);
        mp6_rt_scene_classify_asset(2, end ? 0x4c0023 : 0x4c0011);
        assert(shadow_state.attr == (HU3D_CONST_SHADOW_MAP | MP6_RT_CONST_RASTER_ONLY));
        assert(lit_state.attr == HU3D_CONST_SHADOW_MAP);
    }
    shadow_state.attr = HU3D_CONST_SHADOW_MAP;
    meshes[0].name = "light_asi";
    meshes[1].name = "field6";
    mp6_rt_scene_classify_asset(2, 0x4c0031);
    assert(shadow_state.attr == HU3D_CONST_SHADOW_MAP);
    mp6_rt_scene_classify_asset(2, 0x4c0030);
    assert(shadow_state.attr == (HU3D_CONST_SHADOW_MAP | MP6_RT_CONST_NATIVE_PROJECTOR));
    assert(lit_state.attr == HU3D_CONST_SHADOW_MAP);
    /* The spotlight floor uses the moving actors' projection. The room
     * walls and the flames are different assets. */
    shadow_state.attr = HU3D_CONST_SHADOW_MAP;
    meshes[0].name = "base";
    meshes[1].name = "obj81";
    mp6_rt_scene_classify_asset(2, 0x840001);
    assert(shadow_state.attr == HU3D_CONST_SHADOW_MAP);
    mp6_rt_scene_classify_asset(2, 0x840002);
    assert(shadow_state.attr == (HU3D_CONST_SHADOW_MAP | MP6_RT_CONST_PROJECTOR_LIGHT_ONLY));
    assert(lit_state.attr == HU3D_CONST_SHADOW_MAP);
    for (unsigned i = 0; i < 2; ++i) {
        shadow_state.attr = 0;
        meshes[0].name = "sphere8";
        meshes[1].name = i ? "obj99" : "sphere9";
        mp6_rt_scene_classify_asset(2, 0x840008 + i);
        assert(shadow_state.attr == MP6_RT_CONST_COLOR_LAYER);
        assert(lit_state.attr == HU3D_CONST_SHADOW_MAP);
    }
    /* The glowing globes and their translucent halos share the night
     * stage with the solid lamp posts. Keep the daytime globes solid. */
    for (int halo = 0; halo < 2; ++halo) {
        shadow_state.attr = 0;
        const unsigned saved_flags = meshes[0].flags;
        meshes[0].flags = 0;
        meshes[0].name = halo ? "gaitou_hikari" : "gaitou_light";
        meshes[1].name = "gaitou";
        mp6_rt_scene_classify_asset(2, 0x420005);
        assert(!shadow_state.attr && !meshes[0].flags);
        mp6_rt_scene_classify_asset(2, 0x420007);
        assert(shadow_state.attr == (halo ? 0 : MP6_RT_CONST_RASTER_ONLY | MP6_RT_CONST_COLOR_LAYER));
        assert(meshes[0].flags == (halo ? MP6_HSF_STATIC_ADDITIVE : 0));
        meshes[0].flags = saved_flags;
        assert(lit_state.attr == HU3D_CONST_SHADOW_MAP);
    }
    /* The night lanterns light the foliage and thatch above Boo's
     * doorway. The door, roof frame and daytime hut remain ordinary. */
    static char *const canopy[] = {
        "y_ha1", "y_ha2", "y_ha3", "y_ha4", "th_yane", "th_yane_b", "2yane_a", "2yane_b", NULL
    };
    for (int i = 0; canopy[i]; ++i) {
        shadow_state.attr = 0;
        meshes[0].name = canopy[i];
        meshes[1].name = (i & 1) ? "th_door_r" : "th_hasira";
        mp6_rt_scene_classify_asset(2, 0xd70018);
        assert(!shadow_state.attr);
        mp6_rt_scene_classify_asset(2, 0xd80018);
        assert(shadow_state.attr == MP6_RT_CONST_BAKED_LIGHTING);
        assert(lit_state.attr == HU3D_CONST_SHADOW_MAP);
    }
    static char *const lake_windows[] = {"kabe_l", "kabe_r", "obj4", "obj6", "lump1", NULL};
    for (int i = 0; lake_windows[i]; ++i) {
        shadow_state.attr = 0;
        meshes[0].name = lake_windows[i];
        meshes[1].name = "obj7";
        mp6_rt_scene_classify_asset(2, 0xdd0005);
        assert(!shadow_state.attr);
        mp6_rt_scene_classify_asset(2, 0xde0005);
        assert(shadow_state.attr == MP6_RT_CONST_BAKED_LIGHTING && lit_state.attr == HU3D_CONST_SHADOW_MAP);
    }
    shadow_state.attr = HU3D_CONST_SHADOW_MAP;
    meshes[0].name = "s_dome_a";
    mp6_rt_scene_classify_asset(2, 0xde0014);
    assert(shadow_state.attr == (HU3D_CONST_SHADOW_MAP | MP6_RT_CONST_PROJECTOR_TINT));
    lit_state.attr = HU3D_CONST_SHADOW_MAP;
    /* Catch You Letter draws the upper windows over the night facade.
     * Keep the wall in the ray scene and preserve its raster color. */
    shadow_state.attr = 0;
    meshes[0].name = "ie03";
    meshes[1].name = "ie04";
    mp6_rt_scene_classify_asset(2, 0x420005);
    assert(!shadow_state.attr);
    mp6_rt_scene_classify_asset(2, 0x420007);
    assert(shadow_state.attr == MP6_RT_CONST_BAKED_LIGHTING);
    assert(lit_state.attr == HU3D_CONST_SHADOW_MAP);
    static const struct { uint32_t file; char *planet, *prop; } planets[] = {
        {0xc80003, "earth", "ring"}, {0xc80003, "saturn", "grid26"},
        {0xc80004, "sphere14", "body"}, {0xc80005, "sphere10", "grid27"},
        {0xc80005, "sphere11", "sphere32"}, {0xc80005, "sphere13", "sphere33"},
        {0xcd0000, "sphere", "ship"}, {0xcd0000, "ground1", "tower"},
        {0xcd0000, "ground2", "kinoko"}, {0xcd0000, "ground3", "flower01"},
        {0xcd0000, "ground4", "tree"}, {0xcd0000, "ground5", "koya"},
    };
    for (unsigned i = 0; i < sizeof(planets) / sizeof(planets[0]); ++i) {
        shadow_state.attr = 0;
        meshes[0].name = planets[i].planet;
        meshes[1].name = planets[i].prop;
        mp6_rt_scene_classify_asset(2, planets[i].file);
        assert(shadow_state.attr == MP6_RT_CONST_SMOOTH_CONVEX);
        assert(lit_state.attr == HU3D_CONST_SHADOW_MAP);
    }
    shadow_state.attr = 0;
    meshes[0].name = "sphere";
    mp6_rt_scene_classify_asset(2, 0xcd0023); /* Sphere on the staff prop. */
    assert(!shadow_state.attr);
    /* Only the late floor has its own projection. Keep the field lit. */
    shadow_state.attr = HU3D_CONST_SHADOW_MAP;
    meshes[0].name = "end_jimen";
    meshes[1].name = "field";
    mp6_rt_scene_classify_asset(2, 0x7a0001);
    assert(shadow_state.attr == HU3D_CONST_SHADOW_MAP && lit_state.attr == HU3D_CONST_SHADOW_MAP);
    mp6_rt_scene_classify_asset(2, 0x7a000a);
    assert(shadow_state.attr == (HU3D_CONST_SHADOW_MAP | MP6_RT_CONST_NATIVE_PROJECTOR));
    assert(lit_state.attr == HU3D_CONST_SHADOW_MAP);
    shadow_state.attr = HU3D_CONST_SHADOW_MAP;
    meshes[0].name = "dri00";
    mp6_rt_scene_classify_asset(2, 0x440013);
    assert(shadow_state.attr == HU3D_CONST_SHADOW_MAP);
    for (uint32_t file = 0x440014; file <= 0x440020; ++file) {
        shadow_state.attr = HU3D_CONST_SHADOW_MAP;
        mp6_rt_scene_classify_asset(2, file);
        assert(shadow_state.attr == (HU3D_CONST_SHADOW_MAP | MP6_RT_CONST_PROJECTOR_TINT));
    }
    shadow_state.attr = lit_state.attr = HU3D_CONST_SHADOW_MAP;
    meshes[0].name = "goalwood";
    meshes[1].name = "torus7";
    mp6_rt_scene_classify_asset(2, 0x440022);
    assert(shadow_state.attr == HU3D_CONST_SHADOW_MAP);
    mp6_rt_scene_classify_asset(2, 0x440021);
    assert(shadow_state.attr == (HU3D_CONST_SHADOW_MAP | MP6_RT_CONST_NATIVE_PROJECTOR));
    assert(lit_state.attr == HU3D_CONST_SHADOW_MAP);
    for (uint32_t file = 0x52000a; file <= 0x52000b; ++file) {
        shadow_state.attr = HU3D_CONST_SHADOW_MAP;
        meshes[0].name = "course";
        meshes[1].name = "goal";
        mp6_rt_scene_classify_asset(2, file);
        assert(shadow_state.attr == (HU3D_CONST_SHADOW_MAP | MP6_RT_CONST_NATIVE_PROJECTOR));
        assert(lit_state.attr == HU3D_CONST_SHADOW_MAP);
    }
    shadow_state.attr = HU3D_CONST_SHADOW_MAP;
    meshes[0].name = "island";
    meshes[1].name = "sea";
    mp6_rt_scene_classify_asset(2, 0x520016);
    assert(shadow_state.attr == HU3D_CONST_SHADOW_MAP);
    mp6_rt_scene_classify_asset(2, 0x520017);
    assert(shadow_state.attr == (HU3D_CONST_SHADOW_MAP | MP6_RT_CONST_NATIVE_PROJECTOR));
    assert(lit_state.attr == HU3D_CONST_SHADOW_MAP);
    /* The three forced-scale bits belong to hsfmotion. An animated
     * mesh must keep its scale tracks when we assign a surface role,
     * and a game scale lock must never select a rendering policy. */
    _Static_assert((MP6_RT_CONST_ASSET_FLAGS & 0x007fffffu) == 0, "Game-owned HSF flags");
    static const struct {
        uint32_t file;
        char *mesh;
        uint32_t role;
    } surfaces[] = {
        {0x400001, "iwagoro", MP6_RT_CONST_SMOOTH_CONVEX},
        {0x4e000e, "sphere5", MP6_RT_CONST_BAKED_LIGHTING},
        {0x4e0013, "sea00", MP6_RT_CONST_COLOR_LAYER},
        {0x460002, "stage", MP6_RT_CONST_CAPTURE_INPUT},
        {0x620005, "misaki", MP6_RT_CONST_NATIVE_PROJECTOR},
        {0x630006, "stage", MP6_RT_CONST_PROJECTOR_LIGHT_ONLY},
        {0x44001f, "dri07", MP6_RT_CONST_PROJECTOR_TINT},
    };
    for (unsigned locks = 0; locks < 8; ++locks) {
        const uint32_t game_bits = HU3D_CONST_SHADOW_MAP | (locks << 20);
        shadow_state.attr = game_bits;
        assert(!mp6_rt_surface_role(game_bits));
        for (unsigned i = 0; i < sizeof(surfaces) / sizeof(*surfaces); ++i) {
            meshes[0].name = surfaces[i].mesh;
            mp6_rt_scene_classify_asset(2, surfaces[i].file);
            assert(shadow_state.attr == (game_bits | surfaces[i].role));
            assert(mp6_rt_surface_role(shadow_state.attr) == surfaces[i].role);
            for (unsigned j = 0; j < i; ++j) assert(surfaces[j].role != surfaces[i].role);
        }
    }
    lit_state.attr = HU3D_CONST_SHADOW_MAP;
    shadow_state.attr = 0;
    asset.objectNum = 1;
    /* Only the floor of each track segment carries the contact paint. */
    for (unsigned layout = 0; layout < 2; ++layout) {
        for (unsigned i = 0; i < 8; ++i) {
            const uint32_t track = 0x410019 + layout * 16 + i;
            meshes[0].name = "FLR0";
            shadow_state.attr = 0;
            mp6_rt_scene_classify_asset(2, track);
            assert(shadow_state.attr == MP6_RT_CONST_BAKED_LIGHTING);
            meshes[0].name = "obj71";
            shadow_state.attr = 0;
            mp6_rt_scene_classify_asset(2, track);
            assert(!shadow_state.attr);
        }
    }
    /* Snow Whirled draws every score tier and the attachment rigs
     * separately from the board and rider in both layouts. */
    for (unsigned entry = 17; entry <= 57; ++entry) {
        if (entry == 45) continue; /* Rider motion */
        meshes[0].name = entry < 44 ? "tokutenEFitaA" : (entry == 44 ? "pmovboard" : "p1lsBboard");
        shadow_state.attr = 0;
        mp6_rt_scene_classify_asset(2, DATANUM(0x430000, entry));
        assert(shadow_state.attr == MP6_RT_CONST_RASTER_ONLY);
    }
    shadow_state.attr = 0;
    mp6_rt_scene_classify_asset(2, 0x440036);
    assert(!shadow_state.attr);
    meshes[0].name = "snowboard_txt";
    mp6_rt_scene_classify_asset(2, DATANUM(0x430000, 63));
    assert(!shadow_state.attr);
    const unsigned tracks[] = {1, 6, 64, 65, 66, 67, 68, 69};
    for (unsigned i = 0; i < sizeof(tracks) / sizeof(tracks[0]); ++i) {
        meshes[0].name = "snowboardSnowEF";
        shadow_state.attr = HU3D_CONST_SHADOW_MAP;
        mp6_rt_scene_classify_asset(2, DATANUM(0x430000, tracks[i]));
        assert(shadow_state.attr == (HU3D_CONST_SHADOW_MAP | MP6_RT_CONST_RECEIVER_ONLY |
                                     MP6_RT_CONST_PROJECTOR_TINT));
    }
    for (unsigned layout = 0; layout < 2; ++layout) {
        meshes[0].name = "obj1";
        shadow_state.attr = 0;
        mp6_rt_scene_classify_asset(2, 0x5a0002 + layout);
        assert(shadow_state.attr == MP6_RT_CONST_RASTER_ONLY);
        meshes[0].name = "obj7";
        shadow_state.attr = 0;
        mp6_rt_scene_classify_asset(2, 0x5a0000 + layout);
        assert(shadow_state.attr == 0);
    }
    for (unsigned layout = 0; layout < 2; ++layout) {
        meshes[0].name = layout ? "wanwan_shadow_N" : "wanwan_shadow";
        mp6_rt_scene_classify_asset(2, layout ? 0x6d000a : 0x6d0005);
        assert(shadow_state.attr == (MP6_RT_CONST_RASTER_ONLY | MP6_RT_CONST_BAKED_LIGHTING));
        shadow_state.attr = HU3D_CONST_SHADOW_MAP;
        meshes[0].name = layout ? "ground_N1" : "ground_D";
        mp6_rt_scene_classify_asset(2, layout ? 0x6d0006 : 0x6d0000);
        assert(shadow_state.attr == (HU3D_CONST_SHADOW_MAP | MP6_RT_CONST_PROJECTOR_TINT));
        shadow_state.attr = 0;
        meshes[0].name = "line";
        mp6_rt_scene_classify_asset(2, layout ? 0x6d0006 : 0x6d0000);
        assert(!shadow_state.attr);
        shadow_state.attr = 0;
    }
    meshes[0].name = "www";
    mp6_rt_scene_classify_asset(2, 0x6d0011);
    assert(!shadow_state.attr);
    meshes[0].name = "hone";
    mp6_rt_scene_classify_asset(2, 0x6d0010);
    assert(shadow_state.attr == (MP6_RT_CONST_AO_ONLY | MP6_RT_CONST_BAKED_LIGHTING));
    shadow_state.attr = 0;
    meshes[0].name = "643_shadow2";
    mp6_rt_scene_classify_asset(2, 0x66000f);
    assert(shadow_state.attr == (MP6_RT_CONST_RASTER_ONLY | MP6_RT_CONST_BAKED_LIGHTING));
    shadow_state.attr = 0;
    meshes[0].name = "643_shadow3";
    mp6_rt_scene_classify_asset(2, 0x660010);
    assert(shadow_state.attr == MP6_RT_CONST_SHADOW_DECAL);
    for (unsigned layout = 0; layout < 2; ++layout) {
        uint32_t arena = layout ? 0x550018 : 0x550008;
        meshes[0].name = "field_b";
        shadow_state.attr = HU3D_CONST_SHADOW_MAP;
        mp6_rt_scene_classify_asset(2, arena);
        assert(shadow_state.attr == (HU3D_CONST_SHADOW_MAP | MP6_RT_CONST_SMOOTH_CONVEX));
        meshes[0].name = "field";
        shadow_state.attr = HU3D_CONST_SHADOW_MAP;
        mp6_rt_scene_classify_asset(2, arena);
        assert(shadow_state.attr == HU3D_CONST_SHADOW_MAP);
    }
    char *curtains[] = {"stageG", "grid1", "Ahashira", "stageD", "stageE"};
    for (unsigned i = 0; i < sizeof(curtains) / sizeof(*curtains); ++i) {
        meshes[0].name = curtains[i];
        shadow_state.attr = 0;
        mp6_rt_scene_classify_asset(2, 0x5b0005);
        assert(shadow_state.attr == (i < 2 ? MP6_RT_CONST_RECEIVER_ONLY : 0));
    }
    const uint32_t route_clouds[] = {0x3f0016, 0x3f0017, 0x3f002d, 0x3f002e};
    for (unsigned i = 0; i < sizeof(route_clouds) / sizeof(route_clouds[0]); ++i) {
        meshes[0].name = i % 2 ? "cyl3" : "sphere16";
        shadow_state.attr = 0;
        mp6_rt_scene_classify_asset(2, route_clouds[i]);
        assert(shadow_state.attr == MP6_RT_CONST_SMOOTH_CONVEX);
    }
    for (uint32_t file = 0x4d001d; file <= 0x4d0025; ++file) {
        meshes[0].name = file == 0x4d0020 ? "jiku" : "4st_lift00";
        shadow_state.attr = 0;
        mp6_rt_scene_classify_asset(2, file);
        assert(shadow_state.attr == (file == 0x4d0020 ? 0 : MP6_RT_CONST_SMOOTH_CONVEX));
    }
    for (uint32_t file = 0x4d0062; file <= 0x4d0067; ++file) {
        meshes[0].name = "hoshi_deka00";
        shadow_state.attr = 0;
        mp6_rt_scene_classify_asset(2, file);
        assert(shadow_state.attr == (file == 0x4d0064 || file >= 0x4d0066 ? MP6_RT_CONST_RASTER_ONLY : 0));
    }
    const uint32_t launch_clouds[] = {0x650007, 0x650008, 0x650009, 0x650010, 0x650011, 0x650012};
    for (unsigned i = 0; i < sizeof(launch_clouds) / sizeof(launch_clouds[0]); ++i) {
        meshes[0].name = i % 3 == 2 ? "CloudSmall" : "642P2cloud";
        shadow_state.attr = 0;
        mp6_rt_scene_classify_asset(2, launch_clouds[i]);
        assert(shadow_state.attr == (i % 3 == 2 ? MP6_RT_CONST_RASTER_ONLY | MP6_RT_CONST_COLOR_LAYER
                                               : MP6_RT_CONST_SMOOTH_CONVEX));
    }
    for (unsigned layout = 0; layout < 2; ++layout) {
        meshes[0].name = layout ? "643kumoasi1-N" : "643kumoasi";
        shadow_state.attr = 0;
        mp6_rt_scene_classify_asset(2, 0x660009 + layout);
        assert(shadow_state.attr == MP6_RT_CONST_SMOOTH_CONVEX);
    }
    for (uint32_t file = 0x7e000f; file <= 0x7e001e; ++file) {
        const int cloud = file == 0x7e000f || file == 0x7e0011 || file == 0x7e0013 || file == 0x7e0015 ||
                          (file >= 0x7e0017 && file <= 0x7e001a);
        meshes[0].name = cloud ? "667kumo2P" : "667ball2P";
        shadow_state.attr = HU3D_CONST_SHADOW_MAP;
        mp6_rt_scene_classify_asset(2, file);
        assert(shadow_state.attr == (HU3D_CONST_SHADOW_MAP | (cloud ? MP6_RT_CONST_SMOOTH_CONVEX : 0)));
    }
    meshes[0].name = "Stand";
    shadow_state.attr = 0;
    mp6_rt_scene_classify_asset(2, 0x660015);
    assert(shadow_state.attr == MP6_RT_CONST_BAKED_LIGHTING);
    for (unsigned team = 0; team < 2; ++team) {
        meshes[0].name = team ? "643-Cursor2P" : "643-Cursor1P";
        shadow_state.attr = 0;
        mp6_rt_scene_classify_asset(2, 0x66001a + team);
        assert(shadow_state.attr == MP6_RT_CONST_COLOR_LAYER);
    }
    const unsigned saved_headlight_flags = meshes[0].flags;
    const unsigned stage_assets[] = {1, 2, 3, 5, 11, 12, 13, 23, 24, 27, 28};
    for (unsigned i = 0; i < sizeof(stage_assets) / sizeof(*stage_assets); ++i) {
        unsigned asset = stage_assets[i];
        meshes[0].flags = 0;
        shadow_state.attr = 0;
        mp6_rt_scene_classify_asset(2, 0x3d0000 + asset);
        assert(!!(meshes[0].flags & MP6_HSF_SPECTATOR) == (asset == 23 || asset == 27));
        const char *const parts[] = {"mayu-L", "mayu-R", "head", "body", "foot-l"};
        for (unsigned part = 0; part < sizeof(parts) / sizeof(*parts); ++part) {
            meshes[0].name = (char *)parts[part];
            meshes[0].flags = 0;
            shadow_state.attr = HU3D_CONST_SHADOW_MAP;
            mp6_rt_scene_classify_asset(2, 0x3d0000 + asset);
            assert(shadow_state.attr == (HU3D_CONST_SHADOW_MAP |
                   (asset == 23 && part < 2 ? MP6_RT_CONST_RASTER_ONLY : 0)));
        }
    }
    for (unsigned team = 0; team < 2; ++team) {
        meshes[0].flags = HSF_MATERIAL_ADDCOL;
        meshes[0].name = "hl";
        shadow_state.attr = 0;
        mp6_rt_scene_classify_asset(2, 0x670013 + team);
        assert(meshes[0].flags == (HSF_MATERIAL_ADDCOL | MP6_HSF_TIMED_PROP));
        mp6_rt_scene_classify_asset(2, 0x670015 + team);
        assert(meshes[0].flags == (HSF_MATERIAL_ADDCOL | MP6_HSF_TIMED_PROP | MP6_HSF_STATIC_ADDITIVE));
        assert(!shadow_state.attr);
        meshes[0].name = "car";
        meshes[0].flags = 0;
        mp6_rt_scene_classify_asset(2, 0x670015 + team);
        assert(meshes[0].flags == MP6_HSF_TIMED_PROP && !shadow_state.attr);
        meshes[0].flags = 0;
        mp6_rt_scene_classify_asset(2, 0x67004b);
        assert(!meshes[0].flags && !shadow_state.attr);
    }
    meshes[0].flags = saved_headlight_flags;
    for (unsigned night = 0; night < 2; ++night) {
        meshes[0].name = "road";
        shadow_state.attr = HU3D_CONST_SHADOW_MAP;
        mp6_rt_scene_classify_asset(2, night ? 0x670020 : 0x67001a);
        assert(shadow_state.attr == (HU3D_CONST_SHADOW_MAP | MP6_RT_CONST_PROJECTOR_TINT));
    }
    /* The flash is a depth-free overlay. The crystal itself is not. */
    meshes[0].name = "eft_a";
    shadow_state.attr = 0;
    mp6_rt_scene_classify_asset(2, 0x88000d);
    assert(!shadow_state.attr);
    mp6_rt_scene_classify_asset(2, 0x88000e);
    assert(shadow_state.attr == MP6_RT_CONST_COLOR_LAYER);
    /* A falling actor has its projected shadow reset first. Preserve its
     * contact flags and don't modify another model or a procedural hook. */
    const uint32_t saved_actor = models[2].attr;
    shadow_state.attr = HU3D_CONST_SHADOW_MAP;
    models[2].attr = HU3D_ATTR_SHADOW;
    mp6_rt_scene_end_world_shadow(2);
    assert(shadow_state.attr == HU3D_CONST_SHADOW_MAP);
    models[2].attr = HU3D_ATTR_HOOKFUNC;
    mp6_rt_scene_end_world_shadow(2);
    assert(shadow_state.attr == HU3D_CONST_SHADOW_MAP);
    models[2].attr = 0;
    mp6_rt_scene_end_world_shadow(-1);
    mp6_rt_scene_end_world_shadow(HU3D_MODEL_MAX);
    mp6_rt_scene_end_world_shadow(2);
    mp6_rt_scene_end_world_shadow(2);
    assert(shadow_state.attr == (HU3D_CONST_SHADOW_MAP | MP6_RT_CONST_AO_ONLY));
    assert(lit_state.attr == HU3D_CONST_SHADOW_MAP);
    models[2].attr = saved_actor;
    shadow_state.attr = 0;
    /* The impact triangles share the target's paint, but only the
     * intact target and the raised platform are physical geometry. */
    const unsigned effects[] = {37, 39, 41, 42};
    for (unsigned i = 0; i < sizeof(effects) / sizeof(effects[0]); ++i) {
        meshes[0].name = effects[i] == 39 ? "Eff2-5" : "643EFF03-1";
        shadow_state.attr = 0;
        mp6_rt_scene_classify_asset(2, DATANUM(0x660000, effects[i]));
        assert(shadow_state.attr == MP6_RT_CONST_RASTER_ONLY);
    }
    shadow_state.attr = 0;
    meshes[0].name = "643killer2";
    mp6_rt_scene_classify_asset(2, 0x66000c);
    assert(!shadow_state.attr);
    for (unsigned entry = 17; entry <= 20; ++entry) {
        meshes[0].name = entry == 17 ? "1P" : "2p";
        mp6_rt_scene_classify_asset(2, DATANUM(0x660000, entry));
        assert(!shadow_state.attr);
    }
    static const struct {
        uint32_t file;
        char *trim;
        char *solid;
    } quiz_panels[] = {
        {0xa40033, "obj1", "hat"}, {0xa4004a, "grid3", "kabe"},
        {0xa4004b, "obj1", "daiMen"}, {0xa40059, "grid1", "dai"},
        {0xa60015, "obj1", "car"}, {0xa60016, "kabe", "cube1"},
        {0xa60017, "kabe", "mid"}, {0xa60017, "obj1", "kinoko"},
        {0xa60018, "obj1", "sasae"}, {0xa60019, "kabe", "snowman"},
    };
    for (size_t i = 0; i < sizeof(quiz_panels) / sizeof(quiz_panels[0]); ++i) {
        meshes[0].name = quiz_panels[i].trim;
        mp6_rt_scene_classify_asset(2, quiz_panels[i].file);
        assert(shadow_state.attr == MP6_RT_CONST_RECEIVER_ONLY);
        shadow_state.attr = 0;
        meshes[0].name = quiz_panels[i].solid;
        mp6_rt_scene_classify_asset(2, quiz_panels[i].file);
        assert(!shadow_state.attr);
    }
    for (uint32_t file = 0xa60003; file <= 0xa6000e; ++file) {
        meshes[0].name = "dai";
        shadow_state.attr = HU3D_CONST_SHADOW_MAP;
        mp6_rt_scene_classify_asset(2, file);
        const uint32_t floor_role = file >= 0xa60004 && file <= 0xa6000d
            ? MP6_RT_CONST_NATIVE_PROJECTOR : 0;
        assert(shadow_state.attr == (HU3D_CONST_SHADOW_MAP | floor_role));
        meshes[0].name = "kabe";
        shadow_state.attr = 0;
        mp6_rt_scene_classify_asset(2, file);
        assert(!shadow_state.attr);
    }
    meshes[0].name = "obj1";
    mp6_rt_scene_classify_asset(2, 0xa60014);
    assert(!shadow_state.attr);
    meshes[0].name = "kabe";
    mp6_rt_scene_classify_asset(2, 0xa6001a);
    assert(!shadow_state.attr);
    /* Only the pane reflections on the Free Play bus are paint. */
    meshes[0].name = "grid221";
    mp6_rt_scene_classify_asset(2, 0x9f000f);
    assert(shadow_state.attr == MP6_RT_CONST_RECEIVER_ONLY);
    shadow_state.attr = 0;
    mp6_rt_scene_classify_asset(2, 0x9f000d);
    assert(!shadow_state.attr);
    meshes[0].name = "grid217";
    mp6_rt_scene_classify_asset(2, 0x9f000f);
    assert(!shadow_state.attr);
    meshes[0].name = "cube3";
    shadow_state.attr = HU3D_CONST_SHADOW_MAP;
    mp6_rt_scene_classify_asset(2, 0xca0000);
    assert(shadow_state.attr == (HU3D_CONST_SHADOW_MAP | MP6_RT_CONST_CAPTURE_INPUT));
    meshes[0].name = "cube62";
    shadow_state.attr = 0;
    mp6_rt_scene_classify_asset(2, 0xca0000);
    assert(shadow_state.attr == (MP6_RT_CONST_RASTER_ONLY | MP6_RT_CONST_COLOR_LAYER));
    shadow_state.attr = 0;
    meshes[0].name = "cyl22";
    mp6_rt_scene_classify_asset(2, 0xca0000);
    assert(!shadow_state.attr);
    meshes[0].name = "sphere1";
    mp6_rt_scene_classify_asset(2, 0xca0003);
    assert(shadow_state.attr == MP6_RT_CONST_RASTER_ONLY);
    shadow_state.attr = 0;
    meshes[0].name = "body";
    mp6_rt_scene_classify_asset(2, 0xca0001);
    assert(shadow_state.attr == 0);
    meshes[0].name = "658shadow3A";
    mp6_rt_scene_classify_asset(2, 0x750009);
    assert(shadow_state.attr == MP6_RT_CONST_RASTER_ONLY);
    shadow_state.attr = 0;
    meshes[0].name = "kage_sink01";
    mp6_rt_scene_classify_asset(2, 0x8b0019);
    assert(shadow_state.attr == MP6_RT_CONST_RASTER_ONLY);
    shadow_state.attr = 0;
    meshes[0].name = "kage_e";
    mp6_rt_scene_classify_asset(2, 0x860013);
    assert(shadow_state.attr == MP6_RT_CONST_SHADOW_DECAL);
    shadow_state.attr = 0;
    meshes[0].name = "tvkage";
    mp6_rt_scene_classify_asset(2, 0x8c0000);
    assert(!shadow_state.attr);
    mp6_rt_scene_classify_asset(2, 0x8c000b);
    assert(shadow_state.attr == MP6_RT_CONST_SHADOW_DECAL);
    shadow_state.attr = 0;
    meshes[0].name = "tvwaku";
    mp6_rt_scene_classify_asset(2, 0x8c000b);
    assert(!shadow_state.attr);
    static const uint32_t hosts[] = {0x850004, 0x860004, 0x870003};
    for (unsigned host = 0; host < sizeof(hosts) / sizeof(hosts[0]); ++host) {
        const uint32_t asset_id = hosts[host];
        const char *hooks[] = {"itemhook-fl", "itemhook-fr", "itemhook-l", "itemhook-r", "itemhook-waist"};
        for (unsigned i = 0; i < sizeof(hooks) / sizeof(hooks[0]); ++i) {
            meshes[0].name = (char *)hooks[i];
            shadow_state.attr = 0;
            mp6_rt_scene_classify_asset(2, asset_id);
            assert(shadow_state.attr == MP6_RT_CONST_RASTER_ONLY);
        }
        shadow_state.attr = 0;
        meshes[0].name = "kawa";
        mp6_rt_scene_classify_asset(2, asset_id);
        assert(!shadow_state.attr);
        meshes[0].name = "Donki_m0";
        mp6_rt_scene_classify_asset(2, asset_id);
        assert(!shadow_state.attr);
    }
    asset.objectNum = 2;

    meshes[0].name = "633stageA";
    meshes[1].name = "633komonoA";
    shadow_state.attr = 0;
    mp6_rt_scene_classify_asset(2, 0x5c0000);
    assert(shadow_state.attr == MP6_RT_CONST_BAKED_LIGHTING && lit_state.attr == HU3D_CONST_SHADOW_MAP);
    meshes[0].name = "stage_shadow";
    shadow_state.attr = HU3D_CONST_SHADOW_MAP;
    mp6_rt_scene_classify_asset(2, 0x5c0001);
    assert(shadow_state.attr == HU3D_CONST_SHADOW_MAP);

    shadow_state.attr = 0;
    meshes[0].name = "lig_zutar";
    meshes[1].name = "zutar";
    mp6_rt_scene_classify_asset(2, 0xa40063);
    assert(shadow_state.attr == (MP6_RT_CONST_RASTER_ONLY | MP6_RT_CONST_COLOR_LAYER));
    assert(lit_state.attr == HU3D_CONST_SHADOW_MAP);

    static const char *const indicators[] = {"denkyuR1", "denkyuG3", "denkyuB2", "denkyuY4"};
    for (unsigned i = 0; i < sizeof(indicators) / sizeof(indicators[0]); ++i) {
        shadow_state.attr = 0;
        meshes[0].name = (char *)indicators[i];
        meshes[1].name = "konpane1";
        mp6_rt_scene_classify_asset(2, 0x510002);
        assert(shadow_state.attr == (MP6_RT_CONST_RASTER_ONLY | MP6_RT_CONST_COLOR_LAYER));
        assert(lit_state.attr == HU3D_CONST_SHADOW_MAP);
    }
    static const struct {
        uint32_t file;
        char *paint;
        char *solid;
    } artwork[] = {
        {0x050005, "lig_ps", "pstar"}, {0x060005, "lig_ps", "pstar"},
        {0x220009, "star_ita", "bank_tama"},
        {0x220034, "lig_ps", "pstar"}, {0x98003d, "lig_ps", "pstar"},
        {0xa40062, "lig_ps", "pstar"}, {0xa40062, "lig1", "pstar"},
        {0xa40063, "lig1", "zutar"}, {0xa40063, "lig10", "zutar"},
        {0xa70000, "lig_ps", "pstar"},
        {0x400005, "tubuL1", "kabeL1"}, {0x400006, "tubu3", "kabe2"},
        {0x400007, "tubuRR5", "kabeRR6"},
        {0x480002, "kage", "in"}, {0x480003, "SKage", "stand"},
        {0x480006, "bolKage", "gate1"}, {0x480007, "stKage3", "stand3"},
        {0x540000, "gyoei01", "treeA"}, {0x540004, "gyoei01", "mainTree"},
        {0x520010, "parasol_shadow11", "parasol1"},
        {0x520011, "parasol_shadow11", "parasol2"},
        {0x520016, "parasol_shadow11", "parasol1"},
        {0x520017, "parasol_shadow11", "parasol2"},
        {0x5b0005, "stageAshadow", "stageA"},
        {0x5b0007, "hakoshadow2", "hako"},
        {0x5c0000, "stage_shadowB", "stage_shadow"},
        {0x5c0010, "cannonShadow", "cannonA_shadow"},
        {0x5d000d, "shadow_a", "house_wall"},
        {0x5d0035, "shadow_a", "house_wall"},
        {0x620003, "windowlight17", "house17"},
        {0x620003, "windowlight1a23", "toudai2"},
        {0x620004, "windowlight1", "house1"},
        {0x620004, "windowlight16", "densen01"},
        {0x670013, "CarShadow", "car"},
        {0x670014, "CarShadow", "brake_lamp"},
        {0x670015, "CarShadow", "car"},
        {0x670016, "CarShadow", "glass"},
        {0x6d0003, "shadow", "stage_shadow"},
        {0x6d0008, "shadow", "m650"},
        {0x6d000c, "shadow", "rock_piller_N_fx01"},
        {0x6e000e, "null", "sphere4"},
        {0x760006, "stbox", "Ship"},
        {0x760006, "stbox1", "Ship"},
        {0x7c0019, "smork1", "m665_e03"},
        {0x7c0019, "smork6", "m665_e03"},
        {0x7c0019, "missile_fire", "m665_e03"},
        {0x80001a, "kage", "saku"},
        {0x80001b, "kage", "zen"},
        {0x850012, "T_kageL", "taru"},
        {0x860013, "kage_a", "bouhatei"},
        {0x860013, "kage_d", "umbrella"},
        {0x860014, "shadow", "taru01"},
        {0x860015, "ikadakage", "ikada"},
        {0x870014, "hasikageY", "kaitei0"},
        {0x870014, "hasikageRR1", "obj1"},
        {0x8a0000, "1Fshadow", "1Fsha"},
        {0x8a0011, "wall_amiShadow", "wall_ami"},
        {0x8b0001, "kage_otama", "sink"},
        {0x8b0010, "cake_kage", "wagon"},
        {0x8d0011, "kage_bus", "kuribo_a"},
        {0x8d0011, "wankage4", "tooth2"},
    };
    for (unsigned i = 0; i < sizeof(artwork) / sizeof(artwork[0]); ++i) {
        shadow_state.attr = 0;
        meshes[0].name = artwork[i].paint;
        meshes[1].name = artwork[i].solid;
        mp6_rt_scene_classify_asset(2, artwork[i].file);
        assert(shadow_state.attr == MP6_RT_CONST_RASTER_ONLY);
        assert(lit_state.attr == HU3D_CONST_SHADOW_MAP);
        mp6_rt_scene_camera_begin(0);
        assert(!mp6_rt_scene_projected_material(&draw, &material, 0));
        mp6_rt_scene_submit(&draw, &face, 1, 0, 0, UINT32_MAX);
        assert(!take_scene());
    }

    shadow_state.attr = 0;
    asset.objectNum = 1;
    char *opening_art[] = {"obj3", "obj4", "face5", "face4", "lig_ps", "lig1", "lig10", "pstar"};
    for (int i = 0; i < 8; ++i) {
        meshes[0].name = opening_art[i];
        mp6_rt_scene_classify_asset(2, i < 3 ? 0xd50019 : i == 3 ? 0xd5001a : 0xd5001c);
        assert(shadow_state.attr == (i < 4 ? MP6_RT_CONST_RASTER_ONLY | MP6_RT_CONST_COLOR_LAYER :
                                     i < 7 ? MP6_RT_CONST_RASTER_ONLY : MP6_RT_CONST_RECEIVER_ONLY));
        shadow_state.attr = 0;
    }
    meshes[0].name = "para14";
    mp6_rt_scene_classify_asset(2, 0x400007);
    assert(!shadow_state.attr);
    mp6_rt_scene_classify_asset(2, 0x400009);
    assert(shadow_state.attr == MP6_RT_CONST_RASTER_ONLY);
    mp6_rt_scene_camera_begin(0);
    mp6_rt_scene_submit(&draw, &face, 1, 0, 0, UINT32_MAX);
    assert(!take_scene());
    shadow_state.attr = 0;
    meshes[0].name = "m630_ef_hoshi00";
    mp6_rt_scene_classify_asset(2, 0x590013);
    assert(!shadow_state.attr);
    mp6_rt_scene_classify_asset(2, 0x59001a);
    assert(shadow_state.attr == MP6_RT_CONST_RASTER_ONLY);
    shadow_state.attr = 0;
    meshes[0].name = "nami";
    mp6_rt_scene_classify_asset(2, 0x7f0004);
    assert(!shadow_state.attr);
    mp6_rt_scene_classify_asset(2, 0x7f000b);
    assert(shadow_state.attr == (MP6_RT_CONST_RASTER_ONLY | MP6_RT_CONST_COLOR_LAYER));
    shadow_state.attr = 0;
    meshes[0].name = "kanabou";
    mp6_rt_scene_classify_asset(2, 0x7f000b);
    assert(!shadow_state.attr);
    /* Hyper Sniper keeps the cursors separate from the solid target
     * panels. No attachment point should acquire the panel's coverage. */
    for (uint32_t file = 0x690015; file <= 0x69001a; ++file) {
        meshes[0].name = "1p_gs";
        shadow_state.attr = 0;
        mp6_rt_scene_classify_asset(2, file);
        assert(shadow_state.attr == ((file >= 0x690016 && file <= 0x690019)
               ? MP6_RT_CONST_RASTER_ONLY | MP6_RT_CONST_COLOR_LAYER : 0));
    }
    {
        static const char *const panels[] = {
            "bd_kaisi", "bd_nor01", "bd_nor02", "bd_nor03", "bd_nor04", "bd_nor05", "bd_luc"
        };
        unsigned original_flags = meshes[0].flags;
        for (unsigned i = 0; i < sizeof(panels) / sizeof(panels[0]); ++i) {
            meshes[0].name = (char *)panels[i];
            meshes[0].flags = original_flags;
            mp6_rt_scene_classify_asset(2, 0x69003c + i);
            assert(meshes[0].flags & MP6_HSF_SOLID_ALPHA_253);
        }
        meshes[0].name = "n2_nullA";
        meshes[0].flags = original_flags;
        mp6_rt_scene_classify_asset(2, 0x69003e);
        assert(!(meshes[0].flags & MP6_HSF_SOLID_ALPHA_253));
    }
    for (uint32_t file = 0x690049; file <= 0x69005b; ++file) {
        meshes[0].name = "mat50ten";
        shadow_state.attr = 0;
        mp6_rt_scene_classify_asset(2, file);
        assert(shadow_state.attr == (file & 1 ? 0 : MP6_RT_CONST_COLOR_LAYER));
    }
    /* Both gondolas have the same light faces and a separate deck.
     * The finish-line searchlight housings are solid. */
    for (unsigned file = 0x61001d; file <= 0x61001e; ++file) {
        meshes[0].name = "light";
        shadow_state.attr = 0;
        mp6_rt_scene_classify_asset(2, file);
        assert(shadow_state.attr == (MP6_RT_CONST_RASTER_ONLY | MP6_RT_CONST_COLOR_LAYER));
        meshes[0].name = "base";
        shadow_state.attr = 0;
        mp6_rt_scene_classify_asset(2, file);
        assert(!shadow_state.attr);
        meshes[0].name = "tenban";
        shadow_state.attr = HU3D_CONST_SHADOW_MAP;
        mp6_rt_scene_classify_asset(2, file);
        assert(shadow_state.attr == (HU3D_CONST_SHADOW_MAP | MP6_RT_CONST_NATIVE_PROJECTOR));
    }
    meshes[0].name = "slight00";
    shadow_state.attr = 0;
    mp6_rt_scene_classify_asset(2, 0x61004b);
    assert(!shadow_state.attr);
    /* Slot Trot's painted enclosure and lights share assets with
     * the railing, metal cabinets and display mounts. */
    {
        unsigned original_flags = meshes[0].flags;
        const char *const arena[] = {"gaisyu", "hanten", "tesuri", "yuka"};
        for (unsigned i = 0; i < sizeof(arena) / sizeof(arena[0]); ++i) {
            meshes[0].name = (char *)arena[i];
            meshes[0].flags = original_flags;
            mp6_rt_scene_classify_asset(2, 0x600000);
            assert(!!(meshes[0].flags & MP6_HSF_BACKGROUND) == (i < 2));
        }
        meshes[0].flags = original_flags;
        static const struct { unsigned file; const char *name; int lit; } lamps[] = {
            {0x600004, "den_aka01", 1}, {0x600005, "denkou_ao00", 1}, {0x600004, "m528_see01", 1},
            {0x600006, "m637_niji", 1}, {0x600007, "mame00", 1}, {0x600008, "mame07", 1},
            {0x600018, "hoshi", 1}, {0x600018, "gawa", 0}, {0x600008, "dai02", 0},
            {0x600004, "hontai_aka", 0}, {0x600002, "hontai", 0}, {0x600019, "m637pata_b00p", 0},
        };
        for (unsigned i = 0; i < sizeof(lamps) / sizeof(lamps[0]); ++i) {
            meshes[0].name = (char *)lamps[i].name;
            shadow_state.attr = 0;
            mp6_rt_scene_classify_asset(2, lamps[i].file);
            assert(shadow_state.attr == (lamps[i].lit ? MP6_RT_CONST_RASTER_ONLY | MP6_RT_CONST_COLOR_LAYER : 0));
        }
    }
    /* Mowtown's brick wall and painted sky share the same name by
     * day. The lawn extensions receive lighting but never cast. */
    {
        HSF_BUFFER *original_vertices = meshes[0].mesh.vertex;
        HSF_BUFFER strip = {.count = 10};
        unsigned original_flags = meshes[0].flags;
        meshes[0].mesh.vertex = &strip;
        meshes[0].name = "wall";
        mp6_rt_scene_classify_asset(2, 0x480006);
        assert(meshes[0].flags & MP6_HSF_BACKGROUND);
        meshes[0].flags = original_flags;
        strip.count = 31;
        mp6_rt_scene_classify_asset(2, 0x480006);
        assert(!(meshes[0].flags & MP6_HSF_BACKGROUND));
        meshes[0].name = "Dbg";
        mp6_rt_scene_classify_asset(2, 0x480007);
        assert(meshes[0].flags & MP6_HSF_BACKGROUND);
        meshes[0].flags = original_flags;
        meshes[0].mesh.vertex = original_vertices;
        for (unsigned file = 0x480006; file <= 0x480007; ++file) {
            meshes[0].name = file == 0x480006 ? "bgSiba" : "bgSiba1";
            mp6_rt_scene_classify_asset(2, file);
            assert(shadow_state.attr == MP6_RT_CONST_RECEIVER_ONLY);
            shadow_state.attr = 0;
        }
    }
    for (int night = 0; night <= 1; ++night) {
        const unsigned file = night ? 0x500004 : 0x500001;
        meshes[0].name = night ? "sand" : "sand_sha";
        shadow_state.attr = HU3D_CONST_SHADOW_MAP;
        mp6_rt_scene_classify_asset(2, file);
        assert(shadow_state.attr == (HU3D_CONST_SHADOW_MAP | MP6_RT_CONST_PROJECTOR_TINT));
        meshes[0].name = "636shadowC";
        shadow_state.attr = 0;
        mp6_rt_scene_classify_asset(2, file);
        assert(shadow_state.attr == MP6_RT_CONST_RASTER_ONLY);
        meshes[0].name = "699stageD_sha";
        shadow_state.attr = HU3D_CONST_SHADOW_MAP;
        mp6_rt_scene_classify_asset(2, file);
        assert(shadow_state.attr == HU3D_CONST_SHADOW_MAP);
    }
    static const struct { unsigned file; const char *name; unsigned role; } dust[] = {
        {0x5d0013, "obj110", MP6_RT_CONST_PROJECTOR_TINT}, {0x5d003b, "obj45", MP6_RT_CONST_PROJECTOR_TINT},
        {0x5d000c, "shadow_all", MP6_RT_CONST_RASTER_ONLY}, {0x5d000d, "shadow_a", MP6_RT_CONST_RASTER_ONLY},
        {0x5d0035, "shadow_a", MP6_RT_CONST_RASTER_ONLY}, {0x5d000d, "ranp_aaa", 0},
        {0x5d0035, "ranp_aaa", MP6_RT_CONST_RASTER_ONLY | MP6_RT_CONST_COLOR_LAYER},
        {0x5d0035, "ranp_aa", 0}, {0x5d0035, "ranp_a", 0}, {0x5d000e, "obj47", 0},
    };
    for (unsigned i = 0; i < sizeof(dust) / sizeof(dust[0]); ++i) {
        meshes[0].name = (char *)dust[i].name;
        shadow_state.attr = 0;
        mp6_rt_scene_classify_asset(2, dust[i].file);
        assert(shadow_state.attr == dust[i].role);
    }
    /* Garden Grab's door pane is dark. The windows and the interiors
     * glow at night. The bulb and its post have separate meshes. */
    static const struct { unsigned file; const char *name; int lit; } garden[] = {
        {0x5e0000, "light02", 0}, {0x5e0001, "light_n1", 0}, {0x5e0001, "light_n2", 1},
        {0x5e0001, "obj04_n_window", 1}, {0x5e0003, "obj01_n_windowF", 0},
        {0x5e0003, "obj02_n_window2", 0}, {0x5e0003, "obj02_n_window", 1},
        {0x5e0003, "obj01_n_inner", 1}, {0x5e0003, "obj02_n_inner", 1},
        {0x5e0004, "daikon", 0}, {0x5e0009, "L1_leaf", 0}, {0x5e000a, "R1_leaf", 0},
    };
    for (unsigned i = 0; i < sizeof(garden) / sizeof(garden[0]); ++i) {
        meshes[0].name = (char *)garden[i].name;
        shadow_state.attr = 0;
        mp6_rt_scene_classify_asset(2, garden[i].file);
        assert(shadow_state.attr == (garden[i].lit ? MP6_RT_CONST_RASTER_ONLY | MP6_RT_CONST_COLOR_LAYER : 0));
    }
    for (unsigned file = 0x5e0000; file <= 0x5e0001; ++file) {
        meshes[0].name = "shadow01";
        shadow_state.attr = 0;
        mp6_rt_scene_classify_asset(2, file);
        assert(shadow_state.attr == MP6_RT_CONST_RASTER_ONLY);
    }
    shadow_state.attr = 0;
    /* Only the visitors' cards use texture cutouts. The same names
     * on a carrot or a neighboring set should not opt in. */
    static const char *const visitor_cards[] = {
        "fo", "fu", "ha_L", "ha_R", "wing_L1", "wing_L2", "wing_R1", "wing_R2"
    };
    const unsigned garden_flags = meshes[0].flags;
    for (unsigned i = 0; i < sizeof(visitor_cards) / sizeof(visitor_cards[0]); ++i) {
        meshes[0].name = (char *)visitor_cards[i];
        mp6_rt_scene_classify_asset(2, 0x5e0004);
        assert(meshes[0].flags == garden_flags);
        mp6_rt_scene_classify_asset(2, i < 4 ? 0x5e0012 : 0x5e0013);
        assert(meshes[0].flags == (garden_flags | (1u << 27)));
        meshes[0].flags = garden_flags;
    }
    meshes[0].name = "nose";
    mp6_rt_scene_classify_asset(2, 0x5e0013);
    assert(meshes[0].flags == garden_flags);
    /* The two field layers and the moving ghost are distinct from
     * the forest, lamps and the divider's native shadow receiver. */
    for (unsigned file = 0x770001; file <= 0x770023; ++file) {
        shadow_state.attr = HU3D_CONST_SHADOW_MAP;
        mp6_rt_scene_classify_asset(2, file);
        unsigned role = 0;
        if (file == 0x77001e)
            role = MP6_RT_CONST_NATIVE_PROJECTOR;
        else if ((file >= 0x770008 && file <= 0x770013) ||
                 (file >= 0x770016 && file <= 0x77001d) || file == 0x770021)
            role = MP6_RT_CONST_RASTER_ONLY | MP6_RT_CONST_COLOR_LAYER;
        assert(shadow_state.attr == (HU3D_CONST_SHADOW_MAP | role));
    }
    shadow_state.attr = 0;
    for (unsigned file = 0x780001; file <= 0x780022; ++file) {
        mp6_rt_scene_classify_asset(2, file);
        if (file == 0x780002 || file == 0x780018)
            assert(shadow_state.attr == MP6_RT_CONST_BAKED_LIGHTING);
        else if (file == 0x780016)
            assert(shadow_state.attr == MP6_RT_CONST_NATIVE_PROJECTOR);
        else if ((file >= 0x780008 && file <= 0x780013) ||
                 (file >= 0x780019 && file <= 0x780020))
            assert(shadow_state.attr == (MP6_RT_CONST_RASTER_ONLY | MP6_RT_CONST_COLOR_LAYER));
        else
            assert(!shadow_state.attr);
        shadow_state.attr = 0;
    }
    /* The floor, fence, lamp and pads are in front of the forest. */
    meshes[0].name = "bg_field";
    mp6_rt_scene_classify_asset(2, 0x790001);
    assert(!shadow_state.attr);
    meshes[0].name = "bg_field2";
    mp6_rt_scene_classify_asset(2, 0x790001);
    assert(shadow_state.attr == (MP6_RT_CONST_RASTER_ONLY | MP6_RT_CONST_COLOR_LAYER));
    shadow_state.attr = 0;
    const uint32_t forest[] = {0x790002, 0x790003, 0x79000c, 0x79000f,
                               0x790011, 0x79001e, 0x79001f, 0x790022, 0x790024};
    meshes[0].name = "eyeL";
    for (unsigned i = 0; i < sizeof(forest) / sizeof(forest[0]); ++i) {
        mp6_rt_scene_classify_asset(2, forest[i]);
        assert(shadow_state.attr == (MP6_RT_CONST_RASTER_ONLY | MP6_RT_CONST_COLOR_LAYER));
        shadow_state.attr = 0;
    }
    const uint32_t courtyard[] = {0x790000, 0x790004, 0x790007, 0x79000a, 0x790025};
    for (unsigned i = 0; i < sizeof(courtyard) / sizeof(courtyard[0]); ++i) {
        mp6_rt_scene_classify_asset(2, courtyard[i]);
        assert(!shadow_state.attr);
    }
    char *choice_pads[] = {"dai_A", "dai_B", "dai_C", "dai_D"};
    for (unsigned i = 0; i < 4; ++i) {
        meshes[0].name = choice_pads[i];
        shadow_state.attr = HU3D_CONST_SHADOW_MAP;
        mp6_rt_scene_classify_asset(2, 0x79000a);
        assert(shadow_state.attr == (HU3D_CONST_SHADOW_MAP | MP6_RT_CONST_CAPTURE_INPUT));
    }
    char *tunnel[] = {"grid537", "grid609", "grid610", "grid611", "grid612"};
    for (unsigned i = 0; i < 5; ++i) {
        meshes[0].name = tunnel[i];
        shadow_state.attr = HU3D_CONST_SHADOW_MAP;
        mp6_rt_scene_classify_asset(2, 0xa00000);
        assert(shadow_state.attr == (HU3D_CONST_SHADOW_MAP | MP6_RT_CONST_AO_ONLY));
    }
    meshes[0].name = "body";
    shadow_state.attr = 0;
    mp6_rt_scene_classify_asset(2, 0xa00000);
    assert(!shadow_state.attr);
    char *alley_floor[] = {
        "grid267", "grid274", "grid275", "grid276", "grid277", "grid278",
        "grid279", "grid280", "grid281", "grid282", "grid283",
        "sphere52", "sphere54", "sphere55", "sphere56", "sphere57", "sphere58",
        "sphere59", "sphere60", "sphere61", "sphere62", "sphere63"
    };
    for (unsigned i = 0; i < sizeof(alley_floor) / sizeof(alley_floor[0]); ++i) {
        meshes[0].name = alley_floor[i];
        shadow_state.attr = HU3D_CONST_SHADOW_MAP;
        mp6_rt_scene_classify_asset(2, 0xa00002);
        assert(shadow_state.attr == HU3D_CONST_SHADOW_MAP);
        mp6_rt_scene_classify_asset(2, 0xa00001);
        assert(shadow_state.attr == (HU3D_CONST_SHADOW_MAP | MP6_RT_CONST_CAPTURE_INPUT));
    }
    char *alley_props[] = {"grid271", "cube117", "cone6", "cone13", "sphere53"};
    for (unsigned i = 0; i < sizeof(alley_props) / sizeof(alley_props[0]); ++i) {
        meshes[0].name = alley_props[i];
        shadow_state.attr = HU3D_CONST_SHADOW_MAP;
        mp6_rt_scene_classify_asset(2, 0xa00001);
        assert(shadow_state.attr == HU3D_CONST_SHADOW_MAP);
    }
    /* Only use the filtered rim on the path, even if the game has
     * enabled the projector for the entire section. */
    static const struct {
        uint32_t file;
        char *surface, *scenery;
    } alley_paths[] = {
        {0xa00002, "grid314", "grid325"}, {0xa00002, "grid324", "grid326"},
        {0xa00003, "grid352", "grid370"}, {0xa00003, "grid369", "grid368"},
        {0xa00004, "cyl94", "grid326"}, {0xa00005, "cyl175", "grid403"},
        {0xa00006, "cyl29", "cube85"}, {0xa00006, "cyl40", "bmerge17"},
        {0xa00006, "cyl96", "cyl97"}, {0xa00006, "cyl98", "cyl99"},
        {0xa00006, "cyl100", "cyl101"}, {0xa00006, "cyl102", "cyl103"},
        {0xa00007, "cyl155", "cyl175"}, {0xa00009, "cube480", "grid600"},
        {0xa00009, "cube481", "cube279"}, {0xa00009, "bmerge45", "grid579"},
        {0xa00009, "bmerge46", "cube248"}, {0xa0000b, "cube390", "torus131"},
        {0xa0000d, "cube427", "torus181"}, {0xa0000e, "cube440", "mado_blue01"},
        {0xa0000e, "cube368", "cube370"}, {0xa0000e, "cube421", "cube441"},
        {0xa0000f, "cube457", "grid525"},
        {0xa00010, "cube365", "backstar"}, {0xa00011, "cube355", "hahen"},
    };
    for (unsigned i = 0; i < sizeof(alley_paths) / sizeof(alley_paths[0]); ++i) {
        shadow_state.attr = HU3D_CONST_SHADOW_MAP;
        meshes[0].name = alley_paths[i].scenery;
        mp6_rt_scene_classify_asset(2, alley_paths[i].file);
        assert(shadow_state.attr == HU3D_CONST_SHADOW_MAP);
        meshes[0].name = alley_paths[i].surface;
        mp6_rt_scene_classify_asset(2, alley_paths[i].file);
        assert(shadow_state.attr == (HU3D_CONST_SHADOW_MAP | MP6_RT_CONST_CAPTURE_INPUT));
    }
    meshes[0].name = "grid526";
    shadow_state.attr = HU3D_CONST_SHADOW_MAP;
    mp6_rt_scene_classify_asset(2, 0xa0000f);
    assert(shadow_state.attr == HU3D_CONST_SHADOW_MAP);
    mp6_rt_scene_classify_asset(2, 0xa00010);
    assert(shadow_state.attr == (HU3D_CONST_SHADOW_MAP | MP6_RT_CONST_CAPTURE_INPUT));
    meshes[0].name = "grid525";
    shadow_state.attr = HU3D_CONST_SHADOW_MAP;
    mp6_rt_scene_classify_asset(2, 0xa00010);
    assert(shadow_state.attr == HU3D_CONST_SHADOW_MAP);
    /* Only the nine surfaces registered for Mount Duel receive the
     * contact edge. The two movable tiers share the material layout. */
    static const struct {
        uint32_t file;
        char *surface, *scenery;
    } mount[] = {
        {0xa10000, "grid248", "grid440"}, {0xa10000, "grid214", "grid267"},
        {0xa10000, "bmerge14", "bmerge43"}, {0xa10000, "bmerge38", "bmerge44"},
        {0xa10000, "bmerge22", "bmerge36"}, {0xa10000, "bmerge35", "bmerge37"},
        {0xa10000, "bmerge24", "bmerge28"}, {0xa10003, "bmerge36", "bmerge37"},
        {0xa10004, "bmerge37", "bmerge36"},
    };
    for (unsigned i = 0; i < sizeof(mount) / sizeof(mount[0]); ++i) {
        shadow_state.attr = HU3D_CONST_SHADOW_MAP;
        meshes[0].name = mount[i].scenery;
        mp6_rt_scene_classify_asset(2, mount[i].file);
        assert(shadow_state.attr == HU3D_CONST_SHADOW_MAP);
        meshes[0].name = mount[i].surface;
        mp6_rt_scene_classify_asset(2, mount[i].file);
        assert(shadow_state.attr == (HU3D_CONST_SHADOW_MAP | MP6_RT_CONST_CAPTURE_INPUT));
    }
    char *alley_lava[] = {"grid371", "grid373"};
    for (unsigned i = 0; i < 2; ++i) {
        meshes[0].name = alley_lava[i];
        shadow_state.attr = 0;
        mp6_rt_scene_classify_asset(2, 0xa00011);
        assert(!shadow_state.attr);
        mp6_rt_scene_classify_asset(2, 0xa00012);
        assert(shadow_state.attr == (MP6_RT_CONST_RASTER_ONLY | MP6_RT_CONST_COLOR_LAYER));
    }
    meshes[0].name = "grid372";
    shadow_state.attr = 0;
    mp6_rt_scene_classify_asset(2, 0xa00012);
    assert(!shadow_state.attr);
    shadow_state.attr = 0;
    const char *heights[] = {"1P-height", "2P-height", "gole-height"};
    for (unsigned i = 0; i < 3; ++i) {
        meshes[0].name = (char *)heights[i];
        mp6_rt_scene_classify_asset(2, 0x750004);
        assert(shadow_state.attr == MP6_RT_CONST_RASTER_ONLY);
        shadow_state.attr = 0;
    }
    meshes[0].name = "chara_kage";
    mp6_rt_scene_classify_asset(2, 0x68001c);
    assert(shadow_state.attr == MP6_RT_CONST_RASTER_ONLY);
    mp6_rt_scene_camera_begin(0);
    mp6_rt_scene_submit(&draw, &face, 1, 0, 0, UINT32_MAX);
    assert(!take_scene());
    shadow_state.attr = 0;
    /* Only the indoor night models are behind the lit window backing.
     * The balconies, players and the daytime visitor stay in world rays. */
    static const uint32_t indoor[] = {0x680018, 0x680019, 0x68001a, 0x68001b, 0x680020};
    for (unsigned i = 0; i < sizeof(indoor) / sizeof(indoor[0]); ++i) {
        mp6_rt_scene_classify_asset(2, indoor[i]);
        assert(shadow_state.attr == MP6_RT_CONST_AO_ONLY);
        shadow_state.attr = 0;
    }
    mp6_rt_scene_classify_asset(2, 0x680003);
    assert(!shadow_state.attr);
    mp6_rt_scene_classify_asset(2, 0x68001d);
    assert(!shadow_state.attr);
    /* The platform has a dedicated shadow model. The cage base shares
     * the mesh name, but must keep its own world and projected shadows. */
    meshes[0].name = "cyl268";
    mp6_rt_scene_classify_asset(2, 0x820005);
    assert(!shadow_state.attr);
    mp6_rt_scene_classify_asset(2, 0x820008);
    assert(shadow_state.attr == MP6_RT_CONST_AO_ONLY);
    shadow_state.attr = 0;
    meshes[0].name = "bmerge5";
    mp6_rt_scene_classify_asset(2, 0x450007);
    assert(shadow_state.attr == MP6_RT_CONST_AO_ONLY);
    shadow_state.attr = 0;
    mp6_rt_scene_classify_asset(2, 0x7d0029);
    assert(shadow_state.attr == MP6_RT_CONST_AO_ONLY);
    shadow_state.attr = 0;
    /* The fifth flight carries a character, not another rock. */
    meshes[0].name = "astreS";
    for (unsigned file = 0x6e0008; file <= 0x6e000b; ++file) {
        mp6_rt_scene_classify_asset(2, file);
        assert(shadow_state.attr == MP6_RT_CONST_SMOOTH_CONVEX);
        shadow_state.attr = 0;
    }
    meshes[0].name = "zen";
    mp6_rt_scene_classify_asset(2, 0x6e000c);
    assert(!shadow_state.attr);
    char *book_art[] = {"donky", "hokori_L", "tv_gamen", "pict", "BG", "kabe"};
    for (int i = 0; i < 6; ++i) {
        meshes[0].name = book_art[i];
        mp6_rt_scene_classify_asset(2, i < 2 ? 0xbd0031 : 0xbd0034);
        assert(shadow_state.attr == (i < 2 ? MP6_RT_CONST_SMOOTH_CONVEX :
                                     i == 5 ? 0 : MP6_RT_CONST_RASTER_ONLY | MP6_RT_CONST_COLOR_LAYER));
        shadow_state.attr = 0;
    }
    /* Only the four balls in TT Wars. The frame encloses the tiles. */
    for (unsigned file = 0xd60000; file <= 0xd60005; ++file) {
        mp6_rt_scene_classify_asset(2, file);
        assert(shadow_state.attr == (file <= 0xd60003 ? MP6_RT_CONST_SMOOTH_CONVEX : 0));
        shadow_state.attr = 0;
    }
    /* Mass Meteor has three rock sizes in two finishes. The other
     * obstacles have a shell rim or a separate head and feet. */
    meshes[0].name = "astreLL";
    for (unsigned file = 0x730000; file <= 0x730005; ++file) {
        mp6_rt_scene_classify_asset(2, file);
        assert(shadow_state.attr == MP6_RT_CONST_SMOOTH_CONVEX);
        shadow_state.attr = 0;
    }
    meshes[0].name = "KURIBO";
    mp6_rt_scene_classify_asset(2, 0x730016);
    assert(!shadow_state.attr);
    meshes[0].name = "KOURA";
    mp6_rt_scene_classify_asset(2, 0x730017);
    assert(!shadow_state.attr);
    for (unsigned file = 0x76000d; file <= 0x76000f; ++file) {
        meshes[0].name = "astreL";
        mp6_rt_scene_classify_asset(2, file);
        assert(shadow_state.attr == MP6_RT_CONST_SMOOTH_CONVEX);
        shadow_state.attr = 0;
    }
    meshes[0].name = "Ship";
    mp6_rt_scene_classify_asset(2, 0x760006);
    assert(!shadow_state.attr);
    meshes[0].name = "iwa";
    mp6_rt_scene_classify_asset(2, 0x740006);
    assert(!shadow_state.attr);
    meshes[0].name = "657_getumen_moon";
    mp6_rt_scene_classify_asset(2, 0x740006);
    assert(shadow_state.attr == MP6_RT_CONST_BAKED_LIGHTING);
    shadow_state.attr = 0;
    /* The flares and post never inherit the signal lenses' light. */
    static char *const signal_parts[] = {"SEleye1", "SEleye2", "SElbase", "SEsp1"};
    static char *const lantern_parts[] = {"Lantern1", "Lantern2", "THLantern", "THsin"};
    for (unsigned file = 0xdf0024; file <= 0xe00024; file += 0x10000) {
        for (unsigned i = 0; i < 4; ++i) {
            meshes[0].name = signal_parts[i];
            mp6_rt_scene_classify_asset(2, file);
            assert(shadow_state.attr == (i < 2 ? MP6_RT_CONST_BAKED_LIGHTING : 0));
            shadow_state.attr = 0;
            meshes[0].name = lantern_parts[i];
            mp6_rt_scene_classify_asset(2, (file & 0xff0000) | 3);
            assert(shadow_state.attr == (i < 3 ? MP6_RT_CONST_BAKED_LIGHTING : 0));
            shadow_state.attr = 0;
        }
    }
    static const struct { uint32_t file; char *mesh; int lit; } castle_lights[] = {
        {0xe1001b, "cyl738", 1}, {0xe2001b, "cyl738", 1}, {0xe2001b, "hari_center6", 0},
        {0xe1000d, "cube538", 0}, {0xe2000d, "cube538", 1}, {0xe2000d, "cyl780", 0},
        {0xe10001, "sphere58", 0}, {0xe20001, "sphere58", 1}, {0xe20001, "tokei6", 0},
        {0xe2000f, "cyl657", 1}, {0xe1000f, "cyl657", 0}, {0xe10001, "sinden", 1},
    };
    for (unsigned i = 0; i < sizeof(castle_lights) / sizeof(castle_lights[0]); ++i) {
        meshes[0].name = castle_lights[i].mesh;
        mp6_rt_scene_classify_asset(2, castle_lights[i].file);
        assert(shadow_state.attr == (castle_lights[i].lit ? MP6_RT_CONST_BAKED_LIGHTING : 0));
        shadow_state.attr = 0;
    }
    /* The hanging branch shares the nut's mesh name. Only the falling
     * hazard loses its second silhouette, and the raft still casts. */
    meshes[0].name = "obj1";
    mp6_rt_scene_classify_asset(2, 0x7b003b);
    assert(!shadow_state.attr);
    mp6_rt_scene_classify_asset(2, 0x7b003c);
    assert(shadow_state.attr == MP6_RT_CONST_AO_ONLY);
    shadow_state.attr = 0;
    meshes[0].name = "sphere1";
    mp6_rt_scene_classify_asset(2, 0x7b0037);
    assert(shadow_state.attr == MP6_RT_CONST_AO_ONLY);
    shadow_state.attr = 0;
    meshes[0].name = "gridxxx";
    mp6_rt_scene_classify_asset(2, 0x7b0013);
    assert(shadow_state.attr == MP6_RT_CONST_AO_ONLY);
    shadow_state.attr = 0;
    meshes[0].name = "obj48";
    mp6_rt_scene_classify_asset(2, 0x7b0034);
    assert(!shadow_state.attr);
    meshes[0].name = "magnum_killer";
    mp6_rt_scene_classify_asset(2, 0x7d002b);
    assert(!shadow_state.attr);
    meshes[0].name = "wall";
    mp6_rt_scene_classify_asset(2, 0x450008);
    assert(!shadow_state.attr);
    mp6_rt_scene_classify_asset(2, 0x450009);
    assert(!shadow_state.attr);
    asset.objectNum = 2;

    /* The four corners frame the selected reel. Keep the nearby gauges,
     * lamps and machine buttons available to both shadow and AO rays. */
    static char *const controls[] = {"cs_light", "meter", "meter_hari", "meter_hari1", "stop01", "stop02"};
    for (unsigned i = 0; i < sizeof(controls) / sizeof(controls[0]); ++i) {
        meshes[0].name = "terget";
        meshes[1].name = controls[i];
        shadow_state.attr = lit_state.attr = 0;
        mp6_rt_scene_classify_asset(2, 0x630003);
        assert(shadow_state.attr == MP6_RT_CONST_RASTER_ONLY && !lit_state.attr);
    }
    lit_state.attr = HU3D_CONST_SHADOW_MAP;

    /* Same Is Lame keeps the screen on the console and the win
     * effects out of the ray scene. Neither is part of the housing. */
    char *const display_layers[] = {"daiB", "daiBblBoard", "spectle"};
    for (unsigned i = 0; i < 3; ++i) {
        meshes[0].name = display_layers[i];
        meshes[1].name = "daiA";
        shadow_state.attr = 0;
        mp6_rt_scene_classify_asset(2, 0x4b0015);
        assert(shadow_state.attr == MP6_RT_CONST_RASTER_ONLY && lit_state.attr == HU3D_CONST_SHADOW_MAP);
    }
    for (uint32_t file = 0x4b0029; file <= 0x4b002c; ++file) {
        meshes[0].name = "hubukiAKA6";
        meshes[1].name = "paperAKA";
        shadow_state.attr = lit_state.attr = 0;
        mp6_rt_scene_classify_asset(2, file);
        assert(shadow_state.attr == MP6_RT_CONST_RASTER_ONLY && lit_state.attr == MP6_RT_CONST_RASTER_ONLY);
    }
    lit_state.attr = HU3D_CONST_SHADOW_MAP;
    meshes[0].name = "m569_ef2";
    meshes[1].name = "m647";
    shadow_state.attr = 0;
    mp6_rt_scene_classify_asset(2, 0x6a000f);
    assert(shadow_state.attr == MP6_RT_CONST_RASTER_ONLY && lit_state.attr == HU3D_CONST_SHADOW_MAP);

    meshes[0].name = "gearD6";
    meshes[1].name = "gearD01";
    shadow_state.attr = 0;
    mp6_rt_scene_classify_asset(2, 0x530002);
    assert(shadow_state.attr == MP6_RT_CONST_PROJECTOR_TINT && lit_state.attr == HU3D_CONST_SHADOW_MAP);

    static const struct {
        uint32_t file;
        char *enclosure;
        char *solid;
    } shells[] = {
        {0x220003, "tou", "hasira01"},
        {0xd90003, "kabeL", "kanban"}, {0xda0003, "kabeR", "STgate"},
        {0xd90003, "kabeCTR1", "p5ami"}, {0xda0003, "kabeL", "STbase"},
        {0x530000, "bg", "1pdodai"}, {0x530000, "bg", "1ptesuri"},
        {0x630002, "wall2", "gate"}, {0x630002, "wall3", "gate"},
        {0x6a000e, "one_stage2", "m647"},
        {0x400000, "iseki01b", "iseki01a"}, {0x400000, "iseki02b", "iseki02a"},
        {0x400000, "iseki3b", "hasira3"}, {0x400000, "iseki14b", "iseki14a"},
        {0x400000, "ookabe", "iwagoro"},
        {0x4b000d, "stage00C", "stage00"}, {0x4b000d, "stage00C", "stagevertex02"},
    };
    for (unsigned i = 0; i < sizeof(shells) / sizeof(shells[0]); ++i) {
        shadow_state.attr = 0;
        meshes[0].name = shells[i].enclosure;
        meshes[1].name = shells[i].solid;
        mp6_rt_scene_classify_asset(2, shells[i].file);
        assert(shadow_state.attr == MP6_RT_CONST_AO_ONLY);
        assert(lit_state.attr == HU3D_CONST_SHADOW_MAP);
        mp6_rt_scene_camera_begin(0);
        mp6_rt_scene_submit(&draw, &face, 1, 0, 0, UINT32_MAX);
        Mp6RtSceneSnapshot *room = take_scene();
        assert(room && room->caster_count == 1);
        assert(room->casters[0].flags == MP6_RT_CASTER_AO_ONLY);
        mp6_rt_scene_release(room);
    }

    HSF_MATERIAL sections[46];
    for (unsigned i = 0; i < 46; ++i) sections[i] = material;
    meshes[0].mesh.material = sections;
    asset.materialNum = 46;
    static char *const floors[] = {"1F", "2F", "3F", "4F", "5F"};
    static char *const tiles[] = {"1Fsha", "2Fsha", "3Fsha", "4Fsha", "5Fsha"};
    for (unsigned level = 0; level < 5; ++level) {
        shadow_state.attr = 0;
        meshes[0].name = floors[level];
        meshes[1].name = tiles[level];
        mp6_rt_scene_classify_asset(2, 0x8a0000 + (level + 1) % 5);
        assert(!shadow_state.attr);
        mp6_rt_scene_classify_asset(2, 0x8a0000 + level);
        assert(shadow_state.attr == MP6_RT_CONST_MIXED_ENCLOSURE);
        assert(lit_state.attr == HU3D_CONST_SHADOW_MAP);
        for (int slot = 0; slot <= 9; ++slot) {
            HSF_FACE part = face;
            part.mat = slot;
            mp6_rt_scene_camera_begin(0);
            mp6_rt_scene_submit(&draw, &part, 1, 0, 0, UINT32_MAX);
            Mp6RtSceneSnapshot *room = take_scene();
            assert(room && room->caster_count == 1);
            const int backdrop = slot == (level == 3 ? 0 : 2);
            assert(room->casters[0].flags == (backdrop ? MP6_RT_CASTER_AO_ONLY : 0));
            mp6_rt_scene_release(room);
        }
    }
    for (int studio = 0; studio <= 1; ++studio) {
        shadow_state.attr = 0;
        meshes[0].name = studio ? "vertex" : "iseki13";
        meshes[1].name = studio ? "616pipe" : "iseki01a";
        mp6_rt_scene_classify_asset(2, studio ? 0x400000 : 0x4b000d);
        assert(!shadow_state.attr);
        mp6_rt_scene_classify_asset(2, studio ? 0x4b000d : 0x400000);
        assert(shadow_state.attr == MP6_RT_CONST_MIXED_ENCLOSURE);
        assert(lit_state.attr == HU3D_CONST_SHADOW_MAP);
        for (int slot = 28; slot <= 45; ++slot) {
            HSF_FACE part = face;
            part.mat = slot;
            mp6_rt_scene_camera_begin(0);
            mp6_rt_scene_submit(&draw, &part, 1, 0, 0, UINT32_MAX);
            Mp6RtSceneSnapshot *room = take_scene();
            assert(room && room->caster_count == 1);
            const int roof = studio ? slot == 28 : slot == 43 || slot == 44;
            assert(room->casters[0].flags == (roof ? MP6_RT_CASTER_AO_ONLY : 0));
            mp6_rt_scene_release(room);
        }
    }
    meshes[0].mesh.material = &material;
    asset.materialNum = 0;

    static const struct {
        uint32_t file;
        char *paint;
        char *solid;
    } markings[] = {
        {0x410019, "start", "cube1"}, {0x410019, "cyl26", "FLR0"},
        {0x410029, "start", "obj71"}, {0x410029, "circle", "FLR0"},
        {0x6a0000, "goal", "course"}, {0x6a0001, "goal_N", "cours_N"},
        {0x6a0008, "start_lump2", "start_plate"}, {0x6a0009, "start_rump2_N", "start_N"},
        {0x750003, "back8", "rocket"}, {0x750004, "back6-01", "1P"},
        {0x750004, "back6-02", "2P"}, {0x750004, "back7-01", "658lightpanel"},
        {0x750004, "back7-02", "back11"},
        {0x860013, "matl1", "umbrella"}, {0x860013, "matr", "umbrellar"},
        {0xa70015, "startline", "road"}, {0xa70015, "startline1", "hasi"},
        {0xa7002d, "startline", "ground03_C"}, {0xa7002d, "goalline", "tree02_B"},
        {0xa7004c, "startline", "floor"}, {0xa7004c, "goallline", "gate"},
        {0xc70003, "question1", "l_iwa10"}, {0xc70004, "question2", "u_iwa12"},
        {0xd70004, "t_bunki_sita", "kanban"}, {0xd80004, "t_bunki_ue2", "kanban"},
        {0xd70004, "c_ya_sita4", "kanban10"}, {0xd80004, "C_ya_sita6", "kanban10"},
        {0xd70004, "start", "kanban"}, {0xd80004, "start", "kanban"},
        {0xd70006, "grid435", "clover_b"}, {0xd80006, "grid435", "clover_b"},
        {0xd70006, "grid437", "grid434"}, {0xd80006, "grid437", "grid434"},
        {0xd70014, "eye_l_b", "w_l_b"}, {0xd80014, "eye_r_b", "b_body_b"},
        {0xd7002b, "l_eye", "nose"}, {0xd8002b, "r_eye", "nose"},
        {0xd7002c, "r_eye15", "nose"}, {0xd8002c, "r_eye16", "nose"},
        {0xd7002d, "r_eye", "nose"}, {0xd8002d, "r_eye8", "nose"},
        {0xd7002e, "r_eye9", "nose"}, {0xd8002e, "r_eye15", "nose"},
        {0xd7002f, "r_eye15", "nose"}, {0xd8002f, "r_eye", "nose"},
        {0xdb0001, "yaji00", "yajirusi1"}, {0xdc0001, "yaji9", "yajirusi10"},
        {0xdb0001, "bunki_r_sita21", "yajirusi9"}, {0xdc0001, "bumki_r_ue18", "yajirusi4"},
        {0xdd0003, "yaj_a1", "k_ya_r1"}, {0xde0003, "yaj_c2", "k_ya_l1"},
        {0xdd0003, "yaj_b4", "wall_m"}, {0xde0003, "yaj_e1", "col_a"},
        {0xdd0003, "y_kasane_b", "col_a"}, {0xde0003, "y_kasane_c", "wall_m"},
        {0xdd0014, "y_sasane_a", "b04_m122"},
        {0xdd0009, "grid8", "obj1"}, {0xde0009, "grid9", "cyl10"},
        {0xdd0009, "grid10", "cone10"}, {0xde0009, "grid11", "obj1"},
        {0xdd000a, "me_l", "karada"}, {0xde000a, "me_r", "mimi_l"},
        {0xdd000a, "me_la", "karadaa"}, {0xde000a, "me_ra", "mimi_ra"},
        {0xdd000a, "hana", "ashi1"}, {0xde000a, "hanaa", "ashi1a"},
        {0xdf0003, "Jtrack", "STarw1"}, {0xe00003, "Jtrack", "STarw1"},
        {0xdf0003, "takibig", "jgrass1"}, {0xe00003, "takibig", "jgrass1"},
        {0xe10001, "c_ya_sita18", "shinden_center1"}, {0xe20001, "C_ya_sita14", "block"},
        {0xe10001, "Y_bunki_ue1", "block1"}, {0xe20001, "bunki_r_sita11", "block1"},
        {0xe10001, "t_bunki_sita2", "block"}, {0xe20001, "Y_bunki_sita2", "block"},
        {0xe30001, "shop_yaji", "yaji00"}, {0xe40001, "shop_yaji", "yaji1"},
        {0xe30001, "bumki_r_ue8", "yaji2"}, {0xe40001, "bunki", "yaji4"},
        {0xe30001, "bunki_r_sita8", "yaji00"}, {0xe40001, "C_ya_sita17", "yaji1"},
        {0x6f0002, "checkpoint", "startgate"}, {0x8d000e, "mark", "ground"},
    };
    for (unsigned i = 0; i < sizeof(markings) / sizeof(markings[0]); ++i) {
        shadow_state.attr = 0;
        lit_state.attr = HU3D_CONST_SHADOW_MAP;
        meshes[0].name = markings[i].paint;
        meshes[1].name = markings[i].solid;
        mp6_rt_scene_classify_asset(2, markings[i].file);
        assert(shadow_state.attr == MP6_RT_CONST_RECEIVER_ONLY);
        const unsigned floor_role = !strcmp(markings[i].solid, "FLR0") ? MP6_RT_CONST_BAKED_LIGHTING : 0;
        assert(lit_state.attr == (HU3D_CONST_SHADOW_MAP | floor_role));
        mp6_rt_scene_camera_begin(0);
        mp6_rt_scene_submit(&draw, &face, 1, 0, 0, UINT32_MAX);
        Mp6RtSceneSnapshot *paint = take_scene();
        assert(paint && paint->caster_count == 1);
        assert(paint->casters[0].flags == MP6_RT_CASTER_RECEIVER_ONLY);
        mp6_rt_scene_release(paint);
        ray_shadows = 0;
        mp6_rt_scene_camera_begin(0);
        mp6_rt_scene_submit(&draw, &face, 1, 0, 0, UINT32_MAX);
        assert(!take_scene());
        ray_shadows = 1;
    }

    HSF_MATERIAL anchor_material = {0};
    HSF_BUFFER anchor_faces = {.count = 1, .faces = &face};
    asset.materialNum = 1;
    meshes[0].name = "PC01splay";
    meshes[0].mesh.material = &anchor_material;
    meshes[0].mesh.face = &anchor_faces;
    meshes[1].name = "rock";
    shadow_state.attr = 0;
    mp6_rt_scene_classify_asset(2, 0x680007);
    assert(!shadow_state.attr); /* Ordinary colors outside the path file. */
    mp6_rt_scene_classify_asset(2, 0x680008);
    assert(shadow_state.attr == MP6_RT_CONST_RASTER_ONLY);
    shadow_state.attr = 0;
    anchor_material.attrNum = 1;
    mp6_rt_scene_classify_asset(2, 0x680008);
    assert(!shadow_state.attr);
    anchor_material.attrNum = 0;
    anchor_material.vtxMode = 1;
    memset(anchor_material.color, 178, 3);
    meshes[0].name = "za_daru2";
    mp6_rt_scene_classify_asset(2, 0xdd0003);
    assert(shadow_state.attr == MP6_RT_CONST_RASTER_ONLY);
    shadow_state.attr = 0;
    anchor_material.shadowColor[2] = 255;
    mp6_rt_scene_classify_asset(2, 0xdd0003);
    assert(!shadow_state.attr);
    anchor_material = (HSF_MATERIAL){0};
    meshes[0].name = "rockPOS01";
    mp6_rt_scene_classify_asset(2, 0x670029);
    assert(shadow_state.attr == MP6_RT_CONST_RASTER_ONLY);
    assert(lit_state.attr == HU3D_CONST_SHADOW_MAP);
    shadow_state.attr = 0;
    meshes[0].name = "itemhook_C";
    anchor_material.attrNum = 1;
    mp6_rt_scene_classify_asset(2, 0x670029);
    assert(!shadow_state.attr); /* A textured object is not a marker. */
    anchor_material.attrNum = 0;
    const float old_y = positions[2].y;
    positions[2].y = 10.0f;
    mp6_rt_scene_classify_asset(2, 0x670029);
    assert(!shadow_state.attr); /* The name alone cannot remove geometry. */
    positions[2].y = old_y;
    mp6_rt_scene_classify_asset(2, 0x670029);
    assert(shadow_state.attr == MP6_RT_CONST_RASTER_ONLY);

    const char *const lamps[] = {"obj20", "obj23", "teath_a", "teath_a1"};
    for (size_t i = 0; i < sizeof(lamps) / sizeof(lamps[0]); ++i) {
        meshes[0].name = (char *)lamps[i];
        meshes[1].name = "maintable";
        shadow_state.attr = 0;
        mp6_rt_scene_classify_asset(2, 0x880002);
        assert(!shadow_state.attr);
        mp6_rt_scene_classify_asset(2, 0x880000);
        assert(shadow_state.attr == MP6_RT_CONST_RASTER_ONLY);
        assert(lit_state.attr == HU3D_CONST_SHADOW_MAP);
    }

    models[2].hsf = original_asset;
    mp6_rt_scene_classify_asset(2, file_ids[2]);
}

static void test_background_roles(void)
{
    HSF_CONSTDATA sky_state = {0}, tower_state = {0};
    HSF_OBJECT meshes[] = {panel, panel};
    meshes[0].type = meshes[1].type = HSF_OBJ_MESH;
    meshes[0].constData = &sky_state;
    meshes[1].constData = &tower_state;
    meshes[0].name = "643back2-1";
    meshes[1].name = "643back2";
    HSF_DATA asset = {.object = meshes, .objectNum = 2, .root = meshes};
    HSF_DATA *const original_asset = models[2].hsf;
    models[2].hsf = &asset;
    HU3D_DRAW_OBJ draw = {
        .model = &models[2], .object = &meshes[0],
        .matrix = {{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, -10}},
    };
    mp6_rt_scene_classify_asset(2, DATANUM(0x660000, 12));
    assert(!mp6_ao_background_surface(&draw));

    static char *const towers[] = {"643back2", "643back3", "643back4", "643back5"};
    for (int variant = 13; variant <= 14; ++variant) {
        for (int i = 0; i < 4; ++i) {
            meshes[1].name = towers[i];
            tower_state = (HSF_CONSTDATA){0};
            mp6_rt_scene_classify_asset(2, DATANUM(0x660000, variant));
            assert((tower_state.attr & MP6_RT_CONST_SURFACE_MASK) == MP6_RT_CONST_BAKED_LIGHTING);
            assert(!(tower_state.attr & MP6_RT_CONST_RASTER_ONLY));
        }
    }
    meshes[1].name = towers[0];
    mp6_rt_scene_classify_asset(2, DATANUM(0x660000, 13));
    HSF_CONSTDATA rebuilt_sky_state = {0};
    meshes[0].constData = &rebuilt_sky_state;
    assert(mp6_ao_background_surface(&draw));
    mp6_rt_scene_camera_begin(0);
    mp6_rt_scene_submit(&draw, &face, 1, 0, 0, UINT32_MAX);
    assert(!take_scene());

    draw.object = &meshes[1];
    assert(!mp6_ao_background_surface(&draw));
    mp6_rt_scene_camera_begin(0);
    mp6_rt_scene_submit(&draw, &face, 1, 0, 0, UINT32_MAX);
    Mp6RtSceneSnapshot *scene = take_scene();
    assert(scene && scene->triangle_count == 1);
    mp6_rt_scene_release(scene);

    meshes[0].flags = meshes[1].flags = 0;
    meshes[0].name = "bg02";
    meshes[1].name = "obj1";
    mp6_rt_scene_classify_asset(2, DATANUM(0x5a0000, 5));
    assert(mp6_ao_background_surface(&draw));
    draw.object = &meshes[0];
    assert(mp6_ao_background_surface(&draw));

    static const struct {
        uint32_t file;
        char *name;
        char *other_mesh;
    } known_backdrops[] = {
        {DATANUM(0x3e0000, 0), "sky", "kaidan"},
        {DATANUM(0x3e0000, 0), "billyashi_a", "umbrella"},
        {DATANUM(0x3e0000, 0), "billyashi_d", "kusa_a"},
        {DATANUM(0x3e0000, 2), "sky", "star"},
        {DATANUM(0x3e0000, 2), "billyashi_b", "kaidan_s"},
        {DATANUM(0x3e0000, 2), "billyashi_c", "tente"},
        {DATANUM(0x3f0000, 4), "grid19", "obj3"},
        {DATANUM(0x3f0000, 27), "grid12", "cyl4"},
        {DATANUM(0x410000, 1), "cyl25", "build"},
        {DATANUM(0x410000, 8), "cyl25", "build2"},
        {DATANUM(0x430000, 0), "608_kurukuru17", "608_kurukuru11_hsha"},
        {DATANUM(0x470000, 8), "612_stage_bg", "612_route01_cloud"},
        {DATANUM(0x470000, 8), "612_niji", "612_route01_cloud"},
        {DATANUM(0x470000, 17), "612_route_bg_n", "612_route01_cloud"},
        {DATANUM(0x470000, 17), "grid18", "612_route01_cloud"},
        {DATANUM(0x540000, 0), "bg", "bgtree"},
        {DATANUM(0x540000, 0), "bgtreeBoad", "ground"},
        {DATANUM(0x540000, 4), "bg", "bgtreeB"},
        {DATANUM(0x540000, 4), "bgtreeBoard", "ground"},
        {DATANUM(0x550000, 8), "bg", "field"},
        {DATANUM(0x550000, 8), "bgw_a", "wood_a"},
        {DATANUM(0x550000, 8), "bgw_d", "wood_d"},
        {DATANUM(0x550000, 24), "bg", "field_b"},
        {DATANUM(0x550000, 24), "bgw_b", "wood_b"},
        {DATANUM(0x550000, 24), "bgw_c", "wood_c"},
        {DATANUM(0x590000, 16), "m630_back_kumo", "m630_saku"},
        {DATANUM(0x590000, 16), "m630_niji", "m630_saku"},
        {DATANUM(0x610000, 24), "sphere1", "fb00"},
        {DATANUM(0x610000, 74), "sphere1", "fb00"},
        {DATANUM(0x650000, 1), "642sky", "642stage"},
        {DATANUM(0x650000, 1), "642BGcloudAll", "642stageSha"},
        {DATANUM(0x650000, 11), "642nightSKYa1", "castle"},
        {DATANUM(0x650000, 11), "642sky25", "642stageSha"},
        {DATANUM(0x660000, 14), "grid1", "643back2"},
        {DATANUM(0x6b0000, 0), "BG", "hosi_dai"},
        {DATANUM(0x6b0000, 1), "BG", "kinokoR"},
        {DATANUM(0x6e0000, 3), "cyl2", "astreS"},
        {DATANUM(0x730000, 13), "642nightSKYa1", "moon"},
        {DATANUM(0x750000, 3), "642nightSKYa1", "rocket"},
        {DATANUM(0x7c0000, 5), "enkei_day", "house"},
        {DATANUM(0x8c0000, 0), "niji", "pipea"},
        {DATANUM(0x8c0000, 0), "bg", "flowers"},
        {DATANUM(0x8c0000, 0), "lkumo", "ki"},
        {DATANUM(0x8c0000, 0), "rkumo", "kinoko10"},
        {DATANUM(0x8c0000, 0), "nyuul", "pipea"},
        {DATANUM(0x8c0000, 0), "nyuur", "ki"},
        {DATANUM(0x860000, 19), "enkeiA", "bouhatei"},
        {DATANUM(0x860000, 19), "enkeiB", "bridge"},
        {DATANUM(0x860000, 19), "yama", "grid13"},
        {DATANUM(0x8d0000, 13), "BG", "zimen0"},
        {DATANUM(0x9c0000, 5), "grid114", "bmerge14"},
        {DATANUM(0xc90000, 2), "cyl15913", "cyl15390"},
        {DATANUM(0xc90000, 2), "cyl15913", "tower2"},
        {DATANUM(0x9e0000, 0), "kumo999", "grid84"},
        {DATANUM(0x9e0000, 0), "grid59", "grid86"},
        {DATANUM(0xa00000, 7), "grid48", "cube142"},
        {DATANUM(0xa10000, 0), "grid72", "cyl59"},
        {DATANUM(0xca0000, 0), "sphere106", "cube3"},
        {DATANUM(0xd50000, 24), "op_sora", "op_jimen13"},
        {DATANUM(0xd70000, 4), "cloud", "haikei17"},
        {DATANUM(0xdd0000, 3), "follow", "col_a"},
        {DATANUM(0xde0000, 3), "follow", "wall_m"},
        {DATANUM(0xdf0000, 3), "bgdaylight1", "STarw1"},
        {DATANUM(0xdf0000, 3), "bgdaylight8", "suika"},
        {DATANUM(0xe00000, 3), "bgnight1", "Voldokan"},
        {DATANUM(0xe00000, 3), "bgnight8", "STarw2"},
        {DATANUM(0xe00000, 3), "kumo", "tree1"},
        {DATANUM(0xe10000, 1), "cyl546", "shinden_center1"},
        {DATANUM(0xe10000, 1), "grid86", "shinden_center1"},
        {DATANUM(0xe20000, 1), "cyl547", "shinden_center1"},
        {DATANUM(0xe30000, 1), "grid86", "yane"},
        {DATANUM(0xe40000, 1), "cyl546", "yane"},
        {DATANUM(0xe50000, 1), "ground_b", "ground_a"},
        {DATANUM(0xe50000, 1), "hillock3", "floor_a"},
        {DATANUM(0xe50000, 1), "hillock7", "water_a"},
    };
    for (unsigned i = 0; i < sizeof(known_backdrops) / sizeof(known_backdrops[0]); ++i) {
        meshes[0].flags = meshes[1].flags = 0;
        meshes[0].name = known_backdrops[i].name;
        meshes[1].name = known_backdrops[i].other_mesh;
        mp6_rt_scene_classify_asset(2, known_backdrops[i].file);
        draw.object = &meshes[0];
        assert(mp6_ao_background_surface(&draw));
        draw.object = &meshes[1];
        assert(!mp6_ao_background_surface(&draw));
    }

    draw.object = &meshes[0];
    for (unsigned night = 0; night < 2; ++night) {
        meshes[0].name = "Ccloud14m";
        meshes[0].flags = 0;
        mp6_rt_scene_classify_asset(2, DATANUM(0x650000, night ? 14 : 4));
        assert(mp6_ao_background_surface(&draw));
        meshes[0].name = "642P2cloud";
        meshes[0].flags = 0;
        mp6_rt_scene_classify_asset(2, DATANUM(0x650000, night ? 16 : 8));
        assert(!mp6_ao_background_surface(&draw));
    }

    meshes[0].name = "niji";
    meshes[0].flags = 0;
    mp6_rt_scene_classify_asset(2, DATANUM(0x440000, 3));
    assert(mp6_ao_background_surface(&draw));

    static const struct {
        uint32_t backdrop;
        uint32_t prop;
        char *name;
    } scenery[] = {
        {0x220006, 0x220005, "bg_yoru"}, {0x230000, 0x230001, "bg_hiru"},
        {0x760000, 0x76000d, "mars_outerD"}, {0x760000, 0x760006, "mars_outer02C"},
        {0x980001, 0x980000, "cyl1"},
        {0x990002, 0x990003, "cloud5"}, {0x9c0007, 0x9c0006, "grid59"},
        {0x9d0001, 0x9d0002, "kumo999"}, {0x9e0001, 0x9e0002, "grid83"},
        {0x9f0000, 0x9f0001, "grid83"}, {0x9f0002, 0x9f0001, "grid74"},
        {0x9f0003, 0x9f0001, "bmerge11"}, {0xa10001, 0xa10000, "grid83"},
        {0xbd0000, 0xbd0001, "bg_yoru"}, {0xcd0001, 0xcd0000, "cyl1"},
        {0xd50016, 0xd50015, "bg_yoru"},
        {0xa20043, 0xa20047, "wall"}, {0xa20043, 0xa20047, "wall_glade"},
        {0xc90004, 0xc90002, "s03_m002"}, {0xc90004, 0xc90002, "grid13"},
        {0xc80002, 0xc80003, "moon"}, {0xc80002, 0xc80003, "moon1"},
    };
    for (unsigned i = 0; i < sizeof(scenery) / sizeof(scenery[0]); ++i) {
        meshes[0].name = scenery[i].name;
        meshes[0].flags = 0;
        mp6_rt_scene_classify_asset(2, scenery[i].prop);
        assert(!mp6_ao_background_surface(&draw));
        mp6_rt_scene_classify_asset(2, scenery[i].backdrop);
        assert(mp6_ao_background_surface(&draw));
    }

    /* The panel immediately above the launch pad and the moving sky
     * layers must not expand the exclusion into adjacent gameplay files. */
    for (int start = 6; start <= 29; start += 23) {
        for (int offset = -1; offset <= 16; ++offset) {
            meshes[0].flags = 0;
            meshes[0].name = offset >= 13 ? "grid10" : "grid9";
            mp6_rt_scene_classify_asset(2, DATANUM(0x3f0000, start + offset));
            assert(mp6_ao_background_surface(&draw) == (offset >= 0 && offset < 16));
        }
    }

    for (int entry = 9; entry <= 12; ++entry) {
        meshes[0].flags = 0;
        meshes[0].name = entry == 9 ? "bg02" : entry == 10 ? "bg01" :
                         entry == 11 ? "wall05" : "b_backwall";
        mp6_rt_scene_classify_asset(2, DATANUM(0x890000, entry));
        assert(mp6_ao_background_surface(&draw) == (entry <= 10));
    }
    for (int entry = 22; entry <= 24; ++entry) {
        meshes[0].flags = 0;
        meshes[0].name = "cloud1";
        mp6_rt_scene_classify_asset(2, DATANUM(0x890000, entry));
        assert(mp6_ao_background_surface(&draw));
    }

    meshes[0].name = "A18a";
    meshes[0].flags = 0;
    draw.object = &meshes[0];
    mp6_rt_scene_classify_asset(2, DATANUM(0x430000, 5));
    assert(mp6_ao_background_surface(&draw));
    meshes[0].name = "A16";
    meshes[0].flags = 0;
    mp6_rt_scene_classify_asset(2, DATANUM(0x430000, 2));
    assert(!mp6_ao_background_surface(&draw));

    meshes[0].name = "sphere1";
    meshes[0].flags = 0;
    draw.object = &meshes[0];
    mp6_rt_scene_classify_asset(2, DATANUM(0x610000, 38));
    assert(!mp6_ao_background_surface(&draw));

    meshes[0].name = "e";
    meshes[1].name = "fuchi";
    for (unsigned file = 74; file <= 82; ++file) {
        meshes[0].flags = meshes[1].flags = 0;
        mp6_rt_scene_classify_asset(2, DATANUM(0x4d0000, file));
        const int backdrop = file >= 75 && file <= 81;
        draw.object = &meshes[0];
        assert(!!mp6_ao_background_surface(&draw) == backdrop);
        draw.object = &meshes[1];
        assert(!!mp6_ao_background_surface(&draw) == backdrop);
    }

    models[2].hsf = original_asset;
    mp6_rt_scene_classify_asset(2, file_ids[2]);
}

static void test_effective_fog_identity(void)
{
    const AuroraGxFogRegisters disabled = {{0xee000000, 0xef000000, 0xf0000000, 0xf1000000, 0xf2000000}};
    AuroraGxFogRegisters other = disabled;
    other.bp[0] |= 127;
    other.bp[4] |= 0x505050;
    assert(aurora_gx_same_draw_fog(&disabled, &other));
    other.bp[3] |= 2u << 21;
    assert(!aurora_gx_same_draw_fog(&disabled, &other));
    const AuroraGxFogRegisters repeated = other;
    assert(aurora_gx_same_draw_fog(&repeated, &other));
    other.bp[4] ^= 1u;
    assert(!aurora_gx_same_draw_fog(&repeated, &other));
}

static void test_authored_shadow_proxy(void)
{
    HU3D_SHADOW projector = {0};
    Hu3DShadow = &projector;
    Hu3DShadowF = TRUE;
    shadowNum = 1;

    const unsigned caster_bit = 1u << 10;
    HSF_CONSTDATA constant = {.attr = caster_bit};
    HSF_OBJECT object = panel;
    object.constData = &constant;
    HU3D_DRAW_OBJ draw = {.model = &models[2], .object = &object};
    const uint32_t actor_attr = models[2].attr;
    const uint32_t proxy_attr = models[3].attr;

    models[2].attr &= ~HU3D_ATTR_SHADOW;
    models[3].attr |= HU3D_ATTR_SHADOW | (1u << 3);
    mp6_rt_scene_set_shadow_proxy(2, 3);
    assert(mp6_rt_scene_casts_projected_shadow(&draw));

    ray_shadows = 0;
    assert(!mp6_rt_scene_casts_projected_shadow(&draw));
    assert(!(models[2].attr & HU3D_ATTR_SHADOW));
    assert(models[3].attr & HU3D_ATTR_SHADOW);
    ray_shadows = 1;
    assert(mp6_rt_scene_casts_projected_shadow(&draw));

    models[3].attr &= ~HU3D_ATTR_SHADOW;
    assert(!mp6_rt_scene_casts_projected_shadow(&draw));
    models[2].attr |= HU3D_ATTR_SHADOW;
    assert(mp6_rt_scene_casts_projected_shadow(&draw));
    constant.attr |= MP6_RT_CONST_RECEIVER_ONLY | MP6_RT_CONST_PROJECTOR_TINT;
    assert(!mp6_rt_scene_casts_projected_shadow(&draw));
    constant.attr = caster_bit;

    models[2].attr &= ~HU3D_ATTR_SHADOW;
    models[3].attr |= HU3D_ATTR_SHADOW;
    constant.attr = 0;
    assert(!mp6_rt_scene_casts_projected_shadow(&draw));
    constant.attr = caster_bit;

    mp6_rt_scene_set_shadow_proxy(3, -1);
    assert(!mp6_rt_scene_casts_projected_shadow(&draw));
    mp6_rt_scene_set_shadow_proxy(2, 3);
    assert(mp6_rt_scene_casts_projected_shadow(&draw));
    mp6_rt_scene_set_shadow_proxy(2, -1);
    assert(!mp6_rt_scene_casts_projected_shadow(&draw));

    /* Only the marker projects the silhouette. The airborne body must
     * not cast a second copy, even with an explicit shadow bit. */
    mp6_rt_scene_set_shadow_warning(2, 3, 1);
    assert(!mp6_rt_scene_casts_projected_shadow(&draw));
    models[2].attr |= HU3D_ATTR_SHADOW;
    assert(!mp6_rt_scene_casts_projected_shadow(&draw));
    mp6_rt_scene_set_shadow_warning(2, 3, 0);
    assert(mp6_rt_scene_casts_projected_shadow(&draw));
    mp6_rt_scene_set_shadow_proxy(2, -1);

    models[2].attr = actor_attr;
    models[3].attr = proxy_attr;
    Hu3DShadow = NULL;
    Hu3DShadowF = FALSE;
    shadowNum = 0;
}

static void test_shadow_pass_only_casters(void)
{
    HSF_DRAWDATA batches[] = {{.polyCnt = 1}};
    HSF_BUFFER faces = {.count = 1, .faces = &face};
    HSF_CONSTDATA proxy_state = {.attr = 1u << 10, .drawData = batches};
    HSF_CONSTDATA floor_state = {.attr = HU3D_CONST_SHADOW_MAP};
    HSF_MATERIAL proxy_material = {.invAlpha = 0.25f};
    HSF_MATERIAL floor_material = {.vtxMode = 0};
    int8_t normals[][3] = {{0, 0, 64}, {0, 0, 64}, {0, 0, 64}};
    HSF_BUFFER floor_normals = {.count = 3, .data = normals};
    HSF_OBJECT proxy = panel, floor = panel;
    proxy.constData = &proxy_state;
    proxy.mesh.material = &proxy_material;
    proxy.mesh.face = &faces;
    floor.constData = &floor_state;
    floor.mesh.material = &floor_material;
    floor.mesh.normal = &floor_normals;
    HU3D_DRAW_OBJ proxy_draw = {
        .model = &models[3], .object = &proxy,
        .matrix = {{1, 0, 0, -2}, {0, 1, 0, 5}, {0, 0, 1, -8}},
    };
    const uint32_t proxy_attr = models[3].attr;
    models[3].attr = HU3D_ATTR_MOTION_OFF | HU3D_ATTR_SHADOW;
    const uint32_t floor_lights = models[2].lightBit;
    const int floor_envelopes = assets[2].cenvNum;
    assets[2].cenvNum = 0;
    const HU3D_LIGHT original_light = Hu3DGlobalLight[3];
    Hu3DGlobalLight[3] = (HU3D_LIGHT){.type = 1, .dir = {0, 0, 1}, .color = {255, 255, 255, 255}};
    models[2].lightBit = 1u << 3;
    HSF_OBJECT *original_floor = assets[2].root;
    assets[2].root = &floor;
    Hu3DShadowBuf[0] = (HU3D_SHADOW){
        .size = 128, .near = 1, .far = 200, .camPos = {2, 0, 8},
        .lookAtMtx = {{1, 0, 0, -2}, {0, 1, 0, 0}, {0, 0, 1, -8}},
        .projMtx = {{1, 0, -0.5f, 0}, {0, -1, -0.5f, 0}},
    };
    Hu3DShadowBuf[1] = Hu3DShadowBuf[0];
    Hu3DShadowF = TRUE;
    shadowNum = 1;
    Hu3DShadow = &Hu3DShadowBuf[0];
    mp6_rt_scene_set_shadow_warning(2, 3, 1);
    mp6_rt_scene_shadow_frame_begin();
    mp6_rt_scene_shadow_model(3);
    mp6_rt_scene_capture_shadow_model(&proxy_draw);
    mp6_rt_scene_shadow_model(-1);
    proxy_draw.matrix[1][3] = -40;
    mp6_rt_scene_capture_shadow_model(&proxy_draw); /* Closed projector traversal. */
    Hu3DShadow = &Hu3DShadowBuf[1];
    mp6_rt_scene_shadow_model(3);
    mp6_rt_scene_capture_shadow_model(&proxy_draw);
    mp6_rt_scene_shadow_model(-1);
    Hu3DShadow = &Hu3DShadowBuf[0];

    Hu3DCameraMtx[0][3] = -12;
    const float saved_height = models[2].pos.y;
    const float saved_target = models[3].pos.y;
    models[2].pos.y = 10;
    models[3].pos.y = 5;
    mp6_rt_scene_camera_begin(0);
    assert(submit(2) == MP6_RT_RECEIVER_AUTHORED);
    Mp6RtSceneSnapshot *scene = take_scene();
    assert(scene && scene->triangle_count == 2 && scene->caster_count == 2);
    assert(scene->has_authored_shadow_receivers && !scene->receivers[1].lightMask);
    assert(scene->casters[0].flags & MP6_RT_CASTER_AO_ONLY);
    assert(scene->receivers[0].attenuation & MP6RT_RECEIVER_PROJECTED_WORLD_SHADOW);
    assert(scene->receivers[0].lightMask == (1u << 3));
    assert(scene->light_count == 1 && scene->lights[0].slot == 3);
    const Mp6RtCaster *caster = &scene->casters[1];
    assert(caster->model == 3 && caster->authored_opacity == 191);
    assert(caster->flags == (MP6_RT_CASTER_AUTHORED_ONLY | MP6_RT_CASTER_AUTHORED_SHADOW |
                             MP6_RT_CASTER_PROJECTOR_ONLY));
    /* The cue follows the live vertices at the marker's height. The
     * physical geometry remains in place. */
    for (int v = 0; v < 3; ++v) {
        const float *live = scene->triangles[0].position[v];
        const float *cue = scene->triangles[1].position[v];
        assert(live[1] == (v == 1 ? 1 : 0)); /* HSF order 0, 2, 1. */
        assert(cue[0] == live[0] && cue[1] == live[1] - 5 && cue[2] == live[2]);
    }
    assert(scene->receivers[0].ambient[2] == scene->authored_shadow_aim_distance * 0.2f);
    mp6_rt_scene_release(scene);
    /* Two separated pieces stay separated in the single projected caster. */
    HU3D_DRAW_OBJ second = {
        .model = &models[2], .object = &floor,
        .matrix = {{1, 0, 0, 9}, {0, 1, 0, 0}, {0, 0, 1, -10}},
    };
    mp6_rt_scene_camera_begin(0);
    assert(submit(2) == MP6_RT_RECEIVER_AUTHORED);
    assert(mp6_rt_scene_submit(&second, &face, 1, 0, 0, replay_position) == MP6_RT_RECEIVER_AUTHORED);
    scene = take_scene();
    assert(scene && scene->triangle_count == 4 && scene->caster_count == 3);
    assert(scene->casters[2].model == 3 && scene->casters[2].triangle_count == 2);
    assert(scene->triangles[2].position[0][0] == 0 && scene->triangles[3].position[0][0] == 9);
    assert(scene->triangles[2].position[0][1] == -5 && scene->triangles[3].position[0][1] == -5);
    mp6_rt_scene_release(scene);
    models[2].pos.y = saved_height;
    models[3].pos.y = saved_target;

    /* A camera missing the paired mesh must still display its marker. */
    mp6_rt_scene_set_shadow_warning(1, 3, 1);
    mp6_rt_scene_camera_begin(0);
    assert(submit(2) == MP6_RT_RECEIVER_AUTHORED);
    scene = take_scene();
    assert(scene && scene->triangle_count == 2 && scene->casters[1].model == 3);
    assert(scene->triangles[1].position[0][0] == -12);
    assert(scene->triangles[1].position[0][1] == 5);
    assert(scene->triangles[1].position[0][2] == Hu3DCameraMtx[2][3]);
    mp6_rt_scene_release(scene);
    mp6_rt_scene_set_shadow_warning(2, 3, 1);

    /* Combine an edge fade with the proxy material's own 75% opacity.
     * A fully faded follower must leave no geometry in the projector. */
    for (int visible = 1; visible >= 0; --visible) {
        proxy_fade = visible ? 0.5f : 0.0f;
        mp6_rt_scene_shadow_frame_begin();
        mp6_rt_scene_shadow_model(3);
        mp6_rt_scene_capture_shadow_model(&proxy_draw);
        mp6_rt_scene_shadow_model(-1);
        mp6_rt_scene_camera_begin(0);
        assert(submit(2) == MP6_RT_RECEIVER_AUTHORED);
        scene = take_scene();
        assert(scene && scene->triangle_count == 1u + visible);
        assert(scene->caster_count == 1u + visible);
        if (visible) assert(scene->casters[1].authored_opacity == 95);
        mp6_rt_scene_release(scene);
    }
    proxy_fade = 1.0f;

    /* The live mesh only casts once the gameplay warning is retired. */
    mp6_rt_scene_set_shadow_warning(2, 3, 0);
    mp6_rt_scene_shadow_frame_begin();
    mp6_rt_scene_shadow_model(3);
    mp6_rt_scene_capture_shadow_model(&proxy_draw);
    mp6_rt_scene_shadow_model(-1);
    mp6_rt_scene_camera_begin(0);
    assert(submit(2) == MP6_RT_RECEIVER_AUTHORED);
    scene = take_scene();
    assert(scene && scene->triangle_count == 1 && scene->has_authored_shadow_receivers);
    assert(!(scene->casters[0].flags & MP6_RT_CASTER_AO_ONLY));
    assert(scene->receivers[0].attenuation & MP6RT_RECEIVER_PROJECTED_WORLD_SHADOW);
    mp6_rt_scene_release(scene);

    /* Reusing the proxy's model slot restores default projector behavior. */
    mp6_rt_scene_set_shadow_warning(2, 3, 1);
    mp6_rt_scene_set_shadow_proxy(3, -1);
    mp6_rt_scene_shadow_frame_begin();
    mp6_rt_scene_shadow_model(3);
    mp6_rt_scene_capture_shadow_model(&proxy_draw);
    mp6_rt_scene_shadow_model(-1);
    mp6_rt_scene_camera_begin(0);
    assert(submit(2) == MP6_RT_RECEIVER_AUTHORED);
    scene = take_scene();
    assert(scene && scene->triangle_count == 2 && scene->casters[1].model == 3);
    assert(!(scene->casters[0].flags & MP6_RT_CASTER_AO_ONLY));
    mp6_rt_scene_release(scene);

    /* The Snow Whirled camera changes between the snow and the riders.
     * A visible rider must project in that earlier view only. */
    models[3].attr = HU3D_ATTR_SHADOW;
    for (int split = 0; split < 2; ++split) {
        omcurovl = split ? DLL_m608dll : DLL_m620dll;
        mp6_rt_scene_shadow_frame_begin();
        mp6_rt_scene_shadow_model(3);
        mp6_rt_scene_capture_shadow_model(&proxy_draw);
        mp6_rt_scene_shadow_model(-1);
        mp6_rt_scene_camera_begin(0);
        assert(submit(2) == MP6_RT_RECEIVER_AUTHORED);
        scene = take_scene();
        assert(scene && scene->caster_count == 1u + split);
        if (split) {
            assert(scene->casters[1].flags == (MP6_RT_CASTER_AUTHORED_ONLY |
                   MP6_RT_CASTER_PROJECTOR_ONLY | MP6_RT_CASTER_AUTHORED_SHADOW));
            assert(!scene->receivers[1].lightMask && scene->casters[1].authored_opacity == 191);
            assert(scene->triangles[1].position[0][1] == -40);
        }
        mp6_rt_scene_release(scene);
    }
    /* A camera that can already see the rider retains just one silhouette. */
    mp6_rt_scene_camera_begin(0);
    assert(submit(2) == MP6_RT_RECEIVER_AUTHORED);
    mp6_rt_scene_submit(&proxy_draw, &face, 1, 0.25f, 0, UINT32_MAX);
    scene = take_scene();
    assert(scene && scene->caster_count == 2 && scene->casters[1].model == 3);
    assert((scene->casters[1].flags & MP6_RT_CASTER_AUTHORED_SHADOW) &&
           !(scene->casters[1].flags & MP6_RT_CASTER_PROJECTOR_ONLY));
    mp6_rt_scene_release(scene);

    /* Only the opening camera uses a separate view of the conveyor.
     * A dormant camera with the same model and mask must add nothing. */
    omcurovl = DLL_m631dll;
    const HU3D_MODEL camera = models[5];
    models[5].camInfoBit = 1;
    for (int active = 1; active >= 0; --active) {
        models[5].attr = HU3D_ATTR_CAMERA | (active ? HU3D_ATTR_CAMERA_MOTION : 0);
        mp6_rt_scene_shadow_frame_begin();
        mp6_rt_scene_shadow_model(3);
        mp6_rt_scene_capture_shadow_model(&proxy_draw);
        mp6_rt_scene_shadow_model(-1);
        mp6_rt_scene_camera_begin(0);
        assert(submit(2) == MP6_RT_RECEIVER_AUTHORED);
        scene = take_scene();
        assert(scene && scene->caster_count == 1u + active);
        mp6_rt_scene_release(scene);
    }
    /* At the final camera key the current view may still be split. The
     * next complete view stops retention, even if that key stays active.
     * No model or triangle from the earlier view can carry across ticks. */
    const int moving_views[] = {DLL_m603dll, DLL_m632dll, DLL_m633dll, DLL_m636dll};
    models[5].attr = HU3D_ATTR_CAMERA | HU3D_ATTR_CAMERA_MOTION;
    models[5].motWork.end = 40.0f;
    for (unsigned i = 0; i < sizeof(moving_views) / sizeof(*moving_views); ++i) {
        omcurovl = moving_views[i];
        for (int step = 0; step < 4; ++step) {
            models[5].motWork.time = step ? 40.0f : 39.0f;
            mp6_rt_scene_shadow_frame_begin();
            mp6_rt_scene_shadow_model(3);
            mp6_rt_scene_capture_shadow_model(&proxy_draw);
            mp6_rt_scene_shadow_model(-1);
            mp6_rt_scene_camera_begin(0);
            assert(submit(2) == MP6_RT_RECEIVER_AUTHORED);
            if (step == 2) mp6_rt_scene_submit(&proxy_draw, &face, 1, 0.25f, 0, UINT32_MAX);
            scene = take_scene();
            assert(scene && scene->caster_count == (step == 3 ? 1 : 2));
            if (step < 3)
                assert(!!(scene->casters[1].flags & MP6_RT_CASTER_PROJECTOR_ONLY) == (step != 2));
            mp6_rt_scene_release(scene);
        }
    }
    /* In Crate and Peril only the face may be present before camera
     * motion. Keep that live batch and add the body once. */
    omcurovl = DLL_m632dll;
    models[5].motWork.time = 30.0f;
    HuVecF body_points[3];
    memcpy(body_points, positions, sizeof(body_points));
    HSF_BUFFER body_vertices = {.count = 3, .positions = body_points};
    HSF_OBJECT body = proxy;
    body.mesh.vertex = &body_vertices;
    HU3D_DRAW_OBJ body_draw = proxy_draw;
    body_draw.object = &body;
    mp6_rt_scene_shadow_frame_begin();
    mp6_rt_scene_shadow_model(3);
    mp6_rt_scene_capture_shadow_model(&proxy_draw);
    mp6_rt_scene_capture_shadow_model(&body_draw);
    mp6_rt_scene_shadow_model(-1);
    mp6_rt_scene_camera_begin(0);
    assert(submit(2) == MP6_RT_RECEIVER_AUTHORED);
    mp6_rt_scene_submit(&proxy_draw, &face, 1, 0.25f, 0, UINT32_MAX);
    scene = take_scene();
    assert(scene && scene->caster_count == 3);
    assert(scene->casters[2].position_array == (uintptr_t)body_points);
    assert(scene->casters[2].flags & MP6_RT_CASTER_PROJECTOR_ONLY);
    mp6_rt_scene_release(scene);
    models[5] = camera;

    /* Seer Terror draws the falling basin after the floor. Earlier
     * layers already share the view and need no second capture. */
    omcurovl = DLL_m677dll;
    const int saved_layer = models[3].layerNo;
    for (int layer = 4; layer <= 6; ++layer) {
        models[3].layerNo = layer;
        mp6_rt_scene_shadow_frame_begin();
        mp6_rt_scene_shadow_model(3);
        mp6_rt_scene_capture_shadow_model(&proxy_draw);
        mp6_rt_scene_shadow_model(-1);
        mp6_rt_scene_camera_begin(0);
        assert(submit(2) == MP6_RT_RECEIVER_AUTHORED);
        scene = take_scene();
        assert(scene && scene->caster_count == (layer == 5 ? 2 : 1));
        if (layer == 5) {
            assert(scene->casters[1].flags & MP6_RT_CASTER_PROJECTOR_ONLY);
            assert(scene->casters[1].model == 3);
        }
        mp6_rt_scene_release(scene);
    }
    models[3].layerNo = saved_layer;

    /* In Mole-it! only the first of two players was submitted with the
     * floor. The second player's two batches both belong on that floor. */
    omcurovl = DLL_m641dll;
    const uint32_t other_attr = models[4].attr;
    models[4].attr = HU3D_ATTR_SHADOW;
    HU3D_DRAW_OBJ other_draw = proxy_draw;
    other_draw.model = &models[4];
    mp6_rt_scene_shadow_frame_begin();
    mp6_rt_scene_shadow_model(3);
    mp6_rt_scene_capture_shadow_model(&proxy_draw);
    mp6_rt_scene_shadow_model(4);
    other_draw.matrix[1][3] = 45;
    mp6_rt_scene_capture_shadow_model(&other_draw);
    other_draw.matrix[1][3] = 72;
    mp6_rt_scene_capture_shadow_model(&other_draw);
    mp6_rt_scene_shadow_model(-1);
    mp6_rt_scene_camera_begin(0);
    assert(submit(2) == MP6_RT_RECEIVER_AUTHORED);
    mp6_rt_scene_submit(&proxy_draw, &face, 1, 0.25f, 0, UINT32_MAX);
    scene = take_scene();
    assert(scene && scene->triangle_count == 4 && scene->caster_count == 4);
    assert(scene->casters[1].model == 3 && !(scene->casters[1].flags & MP6_RT_CASTER_PROJECTOR_ONLY));
    for (unsigned i = 2; i < 4; ++i) {
        assert(scene->casters[i].model == 4 && scene->casters[i].first_triangle == i);
        assert(scene->casters[i].flags & MP6_RT_CASTER_PROJECTOR_ONLY);
        assert(!scene->receivers[i].lightMask);
        assert(scene->triangles[i].position[0][1] == (i == 2 ? 45 : 72));
    }
    mp6_rt_scene_release(scene);
    models[4].attr = other_attr;
    omcurovl = -1;
    models[3].attr |= HU3D_ATTR_MOTION_OFF;

    /* The tinted rope pass runs after the shadow model bracket. Copy its
     * strip immediately, keep its opacity, and leave the world rays alone. */
    HuVecF grid[6] = {{0, 1, 0}, {2, 1, 0}, {4, 1, 0},
                      {0, 0, 0}, {2, 0, 0}, {4, 0, 0}};
    Hu3DShadow->color.a = 128;
    mp6_rt_scene_shadow_frame_begin();
    mp6_rt_scene_capture_shadow_grid(3, proxy_draw.matrix, grid, 2, 3, 102, "rope");
    models[3].attr |= HU3D_ATTR_HOOKFUNC;
    mp6_rt_scene_capture_shadow_grid(3, proxy_draw.matrix, grid, 2, 3, 0, "rope");
    mp6_rt_scene_capture_shadow_grid(3, proxy_draw.matrix, grid, 2, 1, 102, "rope");
    mp6_rt_scene_capture_shadow_grid(3, proxy_draw.matrix, grid, INT32_MAX, 3, 102, "rope");
    mp6_rt_scene_capture_shadow_grid(3, proxy_draw.matrix, grid, 2, 3, 51, "rope");
    mp6_rt_scene_capture_shadow_grid(3, proxy_draw.matrix, grid, 2, 2, 192, "rope");
    grid[0].x = 999;
    mp6_rt_scene_camera_begin(0);
    assert(submit(2) == MP6_RT_RECEIVER_AUTHORED);
    scene = take_scene();
    assert(scene && scene->triangle_count == 7 && scene->caster_count == 3);
    assert(scene->casters[1].model == 3 && scene->casters[1].triangle_count == 4);
    assert(scene->casters[1].authored_opacity == 102);
    assert(scene->casters[2].authored_opacity == 255);
    assert(scene->casters[1].flags == (MP6_RT_CASTER_PROJECTOR_ONLY |
        MP6_RT_CASTER_AUTHORED_ONLY | MP6_RT_CASTER_AUTHORED_SHADOW));
    assert(scene->triangles[1].position[0][0] == -12.0f);
    assert(scene->triangles[4].position[2][0] == -8.0f);
    assert(!scene->receivers[1].lightMask);
    mp6_rt_scene_release(scene);

    mp6_rt_scene_shadow_frame_begin();
    mp6_rt_scene_camera_begin(0);
    /* No special shadow-only caster is required for this floor to retain
     * the overhead projector alongside its ordinary lights. */
    assert(submit(2) == MP6_RT_RECEIVER_AUTHORED);
    scene = take_scene();
    assert(scene && scene->triangle_count == 1 && scene->has_authored_shadow_receivers);
    assert(scene->receivers[0].attenuation & MP6RT_RECEIVER_PROJECTED_WORLD_SHADOW);
    mp6_rt_scene_release(scene);

    Hu3DCameraMtx[0][3] = 0;
    models[3].attr = proxy_attr;
    models[2].lightBit = floor_lights;
    assets[2].cenvNum = floor_envelopes;
    Hu3DGlobalLight[3] = original_light;
    assets[2].root = original_floor;
    Hu3DShadow = NULL;
    Hu3DShadowF = FALSE;
    shadowNum = 0;
}

int main(int argc, char **argv)
{
    const int diagnostics = argc == 2 && !strcmp(argv[1], "--diagnostics");
    for (int i = 0; i < TEST_MODEL_COUNT; ++i) {
        assets[i].root = i == 4 ? &rod : &panel;
        models[i].hsf = &assets[i];
        models[i].layerNo = 4;
        mp6_rt_scene_classify_asset(i, file_ids[i]);
    }
    /* A linked model has a separate HSF descriptor and shares the role
     * saved in the source attributes. */
    models[1].attr = models[0].attr;
    mp6_rt_scene_tag_twila(-1, 4);
    Hu3DCamera[0] = (HU3D_CAMERA){.near = 1.0f, .far = 100.0f};
    if (argc == 2 && !strcmp(argv[1], "--omit-staff")) {
        mp6_rt_scene_camera_begin(0);
        submit(2);
        submit(4);
        Mp6RtSceneSnapshot *scene = take_scene();
        assert(scene && scene->caster_count == 1 && scene->casters[0].model == 2);
        mp6_rt_scene_release(scene);
        return 0;
    }
    test_selector_cards(diagnostics);
    test_lift_leapers_finish();
    test_widescreen_scenery(DLL_mgmtournamentdll);
    test_widescreen_scenery(DLL_m620dll);
    test_miracle_book_card();
    test_capture_owns_local_replay_geometry();
    test_board_ui_models_and_projection();
    test_screen_guide_and_staff(diagnostics);
    test_ui_role_is_per_instance();
    test_scan_budget_recovers();
    test_linked_cutout_atlas_lifetime();
    test_cutout_capacity_fallback();
    test_cutout_capture();
    test_culled_world_capture();
    test_off_camera_shadow_sweep();
    test_snapshot_storage_reuse();
    test_board_camera_culled_mesh();
    test_gameplay_guides_are_not_world_casters();
    test_hidden_serving_pieces();
    test_receiver_capture();
    test_deferred_rigid_capture();
    test_deferred_rigid_live_colors();
    test_deferred_rigid_strips();
    test_draw_lights();
    test_authored_ui_shadows();
    test_shadow_decoration_roles();
    test_background_roles();
    test_effective_fog_identity();
    test_authored_shadow_proxy();
    test_shadow_pass_only_casters();
    test_baked_receiver_capture();
    mp6_rt_scene_drop_storage();
    return 0;
}
