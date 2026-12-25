#include "mp6_rt_scene.h"
#include "mp6_ambient_occlusion.h"
#include "mp6_ao_foreground_policy.h"
#include "mp6_water.h"
#include "game/hu3d.h"

typedef struct {
    uint32_t file;
    const char *const *meshes; /* NULL marks every mesh in the resource. */
} MeshAssetRole;

static void mark_mesh_role(HSF_DATA *hsf, const char *const *meshes,
                           uint32_t object_flag, uint32_t draw_flag)
{
    for (int i = 0; i < hsf->objectNum; ++i) {
        HSF_OBJECT *object = &hsf->object[i];
        if (object->type != HSF_OBJ_MESH) continue;
        if (meshes) {
            const char *const *name = meshes;
            while (*name && (!object->name || strcmp(*name, object->name))) ++name;
            if (!*name) continue;
        }
        object->flags |= object_flag;
        HSF_CONSTDATA *constant = object->constData;
        if (draw_flag && constant) {
            if (mp6_rt_surface_role(draw_flag)) constant->attr &= ~MP6_RT_CONST_SURFACE_MASK;
            constant->attr |= draw_flag;
        }
    }
}

static void mark_mesh_asset_role(HSF_DATA *hsf, uint32_t file, const MeshAssetRole *roles,
                                 size_t role_count, uint32_t object_flag, uint32_t draw_flag)
{
    for (size_t i = 0; i < role_count; ++i) {
        if (roles[i].file != file) continue;
        mark_mesh_role(hsf, roles[i].meshes, object_flag, draw_flag);
        return;
    }
}

#if defined(_WIN32) && !defined(MP6_HEADLESS_BUILD)

#include "mp6_events.h"
#include "game/gamework.h"
#include "game/object.h"
#include "mp6_fi_model.h"
#include "mp6_grounding.h"
#include "mp6_shadow_quality.h"
#include "mp6_widescreen.h"
#include "parallel_for.h"
#include "mp6_raytracing.h"

#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mp6_shadow_decals.h"

/* Port-owned HSF_OBJECT flag. Blended props can have solid cutouts. */
#define MP6_HSF_CUTOUT_CASTER (1u << 27)

void mp6_rt_scene_end_world_shadow(int model)
{
    if ((unsigned)model >= HU3D_MODEL_MAX || !Hu3DData[model].hsf ||
        (Hu3DData[model].attr & (HU3D_ATTR_SHADOW | HU3D_ATTR_HOOKFUNC))) return;
    mark_mesh_role(Hu3DData[model].hsf, NULL, 0, MP6_RT_CONST_AO_ONLY);
}

/* Game-owned slot pairs restore alongside Hu3DData. Store slot + 1 so an
 * empty pair lives in zero-initialized data. */
static struct {
    uint16_t proxy;
    uint16_t caster;
} shadow_proxy_slots[HU3D_MODEL_MAX];
enum { PROXY_LIVE_MESH, PROXY_WARNING, PROXY_RETIRED };
static uint8_t shadow_proxy_role[HU3D_MODEL_MAX];

static void clear_shadow_proxy(int model)
{
    const unsigned proxy = shadow_proxy_slots[model].proxy;
    const unsigned caster = shadow_proxy_slots[model].caster;
    if (proxy) {
        shadow_proxy_slots[proxy - 1].caster = 0;
        shadow_proxy_role[proxy - 1] = PROXY_LIVE_MESH;
    }
    if (caster) shadow_proxy_slots[caster - 1].proxy = 0;
    shadow_proxy_slots[model].proxy = 0;
    shadow_proxy_slots[model].caster = 0;
    shadow_proxy_role[model] = PROXY_LIVE_MESH;
}

#endif

void mp6_rt_scene_set_shadow_proxy(int model, int proxy)
{
#if defined(_WIN32) && !defined(MP6_HEADLESS_BUILD)
    if ((unsigned)model >= HU3D_MODEL_MAX) return;
    clear_shadow_proxy(model);
    if ((unsigned)proxy >= HU3D_MODEL_MAX || proxy == model) return;
    clear_shadow_proxy(proxy);
    shadow_proxy_slots[model].proxy = proxy + 1;
    shadow_proxy_slots[proxy].caster = model + 1;
#else
    (void)model;
    (void)proxy;
#endif
}

void mp6_rt_scene_set_shadow_warning(int model, int proxy, int active)
{
#if defined(_WIN32) && !defined(MP6_HEADLESS_BUILD)
    if ((unsigned)model >= HU3D_MODEL_MAX || (unsigned)proxy >= HU3D_MODEL_MAX || model == proxy) return;
    if (shadow_proxy_slots[model].proxy != proxy + 1) mp6_rt_scene_set_shadow_proxy(model, proxy);
    shadow_proxy_role[proxy] = active ? PROXY_WARNING : PROXY_RETIRED;
#else
    (void)model;
    (void)proxy;
    (void)active;
#endif
}

#include "mp6_host_section.h"

/* The model's UI role follows creation, links and savestates. */
#define MP6_MODEL_ATTR_UI (UINT32_C(1) << 29)

void mp6_rt_scene_mark_ui(int model, int enabled)
{
    if ((unsigned)model >= HU3D_MODEL_MAX) return;
    if (enabled) Hu3DData[model].attr |= MP6_MODEL_ATTR_UI;
    else Hu3DData[model].attr &= ~MP6_MODEL_ATTR_UI;
}

int mp6_rt_scene_ui_model(const HU3D_MODEL *model)
{
    return model && (model->attr & MP6_MODEL_ATTR_UI) != 0;
}

static int asset_is_ui(uint32_t file)
{
    /* The file picker builds its entire interface, including the book,
     * hanging slot markers and animated backdrop, from this archive. */
    if (DIRNUM(file) == DATA_filesel) return 1;
    /* In Something's Amist the five pairs of eyes point to the hidden gem.
     * Their separate, unlit models must stay legible through the fog. The
     * next five entries are the trees and still cast and receive shadows. */
    if (DIRNUM(file) == 0x7a0000)
        return FILENUM(file) >= 11 && FILENUM(file) <= 15;
    /* Shoot Yer Mouth Off floats nine command labels above the conveyors.
     * The two adjacent sets of physical conveyors are separate resources. */
    if (DIRNUM(file) == 0x7d0000) {
        const unsigned number = FILENUM(file);
        return (number >= 3 && number <= 11) || (number >= 15 && number <= 23);
    }
    /* Party Results draws the bonus emblems, tie-break dice and digits,
     * summary crown, coin and star, and pointer as score graphics.
     * Entry 61 is the separate star that flies to the winning player. */
    if (DIRNUM(file) == 0x980000) {
        const unsigned entry = FILENUM(file);
        return (entry >= 58 && entry <= 60) || (entry >= 63 && entry <= 73) ||
               (entry >= 79 && entry <= 81) || entry == 96;
    }
    /* Battle Bridge floats a die and then its result over each tied player. */
    if (DIRNUM(file) == 0x9c0000) {
        const unsigned entry = FILENUM(file);
        return entry == 36 || (entry >= 63 && entry <= 73);
    }
    /* Decathlon Park draws its arrow, digits, ranks and portraits on
     * the chalkboard. The freestanding event sign is a separate prop. */
    if (DIRNUM(file) == 0x9e0000) {
        const unsigned entry = FILENUM(file);
        return entry >= 5 && entry <= 30;
    }
    /* Speak Up draws the paper, labels, tiles and answer marks into
     * the question display. The stacked layers otherwise shade the
     * paper in horizontal bands. The results display uses a fade,
     * printed backdrop and rays behind a separate 3D trophy. */
    if (DIRNUM(file) == 0xa20000) {
        const unsigned entry = FILENUM(file);
        return (entry >= 16 && entry <= 19) || (entry >= 23 && entry <= 26) ||
               (entry >= 47 && entry <= 49) || entry == 74 || /* pointing hand */
               (entry >= 95 && entry <= 97);
    }
    switch (file) {
    case DATANUM(0x030000, 3): /* Special dice block. */
    case DATANUM(0x3d0000, 11): /* m602 score marker. */
    /* What Goes Up displays an arrow every 4,000 units along the route.
     * The day and night prompts point in opposite directions. */
    case DATANUM(0x3f0000, 24):
    case DATANUM(0x3f0000, 47):
    case DATANUM(0x410000, 20): /* Circuit Maximus electrical flash. */
    case DATANUM(0x470000, 1): /* m612 day and night cursors. */
    case DATANUM(0x470000, 10):
    case DATANUM(0x570000, 7): /* Surge and Destroy's opening flash. */
    case DATANUM(0x660000, 26): /* Jump the Gun's red and blue aiming rings. */
    case DATANUM(0x660000, 27):
    case DATANUM(0x6d0000, 4): /* m650 aim guide shared by day and night. */
    case DATANUM(0x880000, 14): /* Seer Terror's additive crystal-ball flash. */
    /* Block Star builds its HUD out of HSF models, including the cursor
     * that hovers in front of the blocks and the best-level banner. */
    case DATANUM(0x890000, 14): /* Red timer fill, separate from its housing */
    case DATANUM(0x890000, 16): /* Blue timer fill */
    case DATANUM(0x890000, 20): /* Top markers */
    case DATANUM(0x890000, 21): /* Bottom arrow */
    case DATANUM(0x890000, 25): /* Glove */
    case DATANUM(0x890000, 26): /* Solo score, level and stars */
    case DATANUM(0x890000, 27): /* Best level */
    /* The same floating glove selects a rope, a dessert or a menu item.
     * Each archive contains its own copy. */
    case DATANUM(0x880000, 19): /* Seer Terror */
    case DATANUM(0x8b0000, 43): /* Strawberry Shortfuse */
    case DATANUM(0x940000, 8):  /* Star Bank */
    case DATANUM(0x950000, 19): /* Mic Mode */
    case DATANUM(0x960000, 20): /* Minigame Mode */
    case DATANUM(0x970000, 26): /* Party Mode */
    case DATANUM(0x990000, 9):  /* Mode selection */
    case DATANUM(0x9a0000, 14): /* Solo Mode */
    case DATANUM(0x9d0000, 49): /* Bingo */
    case DATANUM(0xbe0000, 8):  /* Options */
    /* Selector cards showing the character, difficulty or price. */
    case DATANUM(0x940000, 27):
    case DATANUM(0x950000, 26):
    case DATANUM(0x960000, 25):
    case DATANUM(0x970000, 36):
    case DATANUM(0x9a0000, 21):
    case DATANUM(0xbe0000, 2):
    /* The Solo results star sits beside the multiplier and digits.
     * The preceding entry is the shower of separate falling coins. */
    case DATANUM(0x9a0000, 143):
    case DATANUM(0xa40000, 38): /* Counting Quiz direction arrows. */
    case DATANUM(0xa40000, 49): /* Moving-slit clue image. */
    case DATANUM(0xa40000, 50): /* Masks used to reveal the clue. */
    case DATANUM(0xa50000, 49): /* Recall Quiz replay photos. */
    case DATANUM(0xd60000, 6): /* TT Wars move indicators. */
        return 1;
    }
    if (DIRNUM(file) != 0x050000 && DIRNUM(file) != 0x060000) return 0;
    const unsigned entry = FILENUM(file);
    /* Both board archives use the same entries for branch arrows, numeric
     * displays (movement, dice, coin and star results), and dice blocks. */
    return entry == 0 || (entry >= 11 && entry <= 22) ||
           (entry >= 23 && entry <= 34 && entry != 27);
}

static void classify_background_asset(HSF_DATA *hsf, uint32_t file)
{
    /* The Mowtown results set calls both the painted sky and the brick
     * wall "wall" by day. Only the sky is a ten-vertex strip. */
    if (file == 0x480006 || file == 0x480007) {
        for (int i = 0; i < hsf->objectNum; ++i) {
            HSF_OBJECT *obj = &hsf->object[i];
            if (obj->type != HSF_OBJ_MESH || !obj->name) continue;
            if (file == 0x480007 ? !strcmp(obj->name, "Dbg") :
                (!strcmp(obj->name, "wall") && obj->mesh.vertex && obj->mesh.vertex->count == 10))
                obj->flags |= MP6_HSF_BACKGROUND;
        }
        return;
    }
    /* What Goes Up scrolls thirteen height layers and three moving cards
     * with each camera. The adjacent files hold real platforms and the
     * ground receiver. Only the distant panels of the launch set are sky. */
    if (DIRNUM(file) == 0x3f0000) {
        const unsigned entry = FILENUM(file);
        if ((entry >= 6 && entry <= 21) || (entry >= 29 && entry <= 44)) {
            mark_mesh_role(hsf, NULL, MP6_HSF_BACKGROUND, 0);
        } else if (entry == 4 || entry == 27) {
            static const char *const panels[] = {"grid3", "grid4", "grid12", "grid19", NULL};
            mark_mesh_role(hsf, panels, MP6_HSF_BACKGROUND, 0);
        }
        return;
    }
    /* Cashapult's sky panels and distant clouds share a file with the
     * castle and the floor. The launch cloud has a separate player model. */
    if (file == DATANUM(0x650000, 1) || file == DATANUM(0x650000, 11)) {
        for (int i = 0; i < hsf->objectNum; ++i) {
            HSF_OBJECT *obj = &hsf->object[i];
            if (obj->type != HSF_OBJ_MESH || !obj->name) continue;
            if (!strncmp(obj->name, "642sky", 6) || !strncmp(obj->name, "642BGcloud", 10) ||
                !strcmp(obj->name, "642nightSKYa1")) obj->flags |= MP6_HSF_BACKGROUND;
        }
        return;
    }
    /* Freeze Frame paints palms on the horizon behind the stairs. At
     * night a flat trunk otherwise projects onto the rail. The animated
     * foreground palms live in separate models. */
    static const char *const freeze_frame_sky[] = {
        "sky", "billyashi_a", "billyashi_b", "billyashi_c", "billyashi_d", NULL
    };
    static const char *const snow_whirled_sky[] = {"608_kurukuru17", NULL};
    static const char *const memory_lane_sky[] = {"612_stage_bg", "612_niji", NULL};
    /* These colored quads sit among the stars behind the course. The
     * separate route cloud shares the archive and is left alone. */
    static const char *const memory_lane_stars[] = {
        "612_route_bg_n", "grid9", "grid10", "grid11", "grid12", "grid13",
        "grid14", "grid15", "grid16", "grid18", NULL
    };
    /* Sink or Swim wraps a painted sky and a second painted tree layer
     * around the pool. Keep the three-dimensional trees and pool floor
     * in the light scene. The day and night files spell the layer differently. */
    static const char *const pool_day[] = {"bg", "bgtreeBoad", NULL};
    static const char *const pool_night[] = {"bg", "bgtreeBoard", NULL};
    /* The distant trunks and ladder are painted on flat panels. */
    static const char *const snow_brawl_sky[] = {"bg", "bgw_a", "bgw_b", "bgw_c", "bgw_d", NULL};
    static const char *const stage_fright_sky[] = {"m630_sora", "m630_back_kumo", "m630_niji", NULL};
    /* Slot Trot's cloud wall and spotted ceiling wrap around the rides.
     * The railing and the floor are separate meshes in the same file. */
    static const char *const slot_sky[] = {"gaisyu", "hanten", NULL};
    static const char *const gondola_sky[] = {"sphere1", NULL};
    static const char *const cannon_sky[] = {"643back2-1", NULL};
    static const char *const cannon_night_sky[] = {"643back2-1", "grid1", NULL};
    static const char *const painted_sky[] = {"BG", NULL};
    static const char *const star_disc[] = {"cyl2", NULL};
    static const char *const star_field[] = {"642nightSKYa1", NULL};
    static const char *const distant_city[] = {"enkei_day", "cloud01", "cloud02", NULL};
    static const char *const talkie_sky[] = {"667back7", "667back7N", "667back7Nstare", NULL};
    static const char *const control_sky[] = {"bg", "lkumo", "rkumo", "nyuul", "nyuur", "niji", NULL};
    static const char *const island_horizon[] = {"enkeiA", "enkeiB", "yama", NULL};
    static const char *const circuit_sky[] = {"cyl25", NULL};
    static const char *const opening_sky[] = {"op_sora", NULL};
    /* The same painted clouds recur in several minigame menus. Decathlon
     * stores its horizon and clouds with the scoreboard. The other two
     * mixed sets also contain solid platforms, rocks and signposts. */
    static const char *const battle_sky[] = {"grid114", NULL};
    static const char *const park_sky[] = {
        "bmerge11", "bmerge12", "grid31", "grid65", "grid48", "grid59",
        "grid66", "grid73", "grid74", "grid75", "kumo999", NULL
    };
    static const char *const menu_clouds[] = {
        "grid48", "grid59", "grid66", "grid69", "grid71", "grid72",
        "grid73", "grid74", "grid75", "grid76", "kumo999", NULL
    };
    static const char *const tower_lava[] = {"cyl15913", NULL};
    static const char *const saf_sky[] = {"sphere106", NULL};
    static const char *const treetop_clouds[] = {"cloud", NULL};
    static const char *const lake_horizon[] = {"follow", NULL};
    static const char *const bay_day[] = {
        "bgdaylight1", "bgdaylight2", "bgdaylight3", "bgdaylight4",
        "bgdaylight5", "bgdaylight6", "bgdaylight7", "bgdaylight8", NULL
    };
    static const char *const bay_night[] = {
        "bgnight1", "bgnight2", "bgnight3", "bgnight4",
        "bgnight5", "bgnight6", "bgnight7", "bgnight8", "kumo", NULL
    };
    /* Clockwork Castle and the Party tutorial share a painted horizon
     * and a cloud sheet underneath the suspended board. */
    static const char *const castle_clouds[] = {"cyl546", "cyl547", "grid86", NULL};
    /* The Solo tutorial's distant hills meet a vertical gradient.
     * The near lawn (ground_a) still receives the tower's shadow. */
    static const char *const tutorial_hills[] = {
        "ground_b", "hillock1", "hillock2", "hillock3", "hillock4",
        "hillock5", "hillock6", "hillock7", NULL
    };
    static const MeshAssetRole backgrounds[] = {
        {DATANUM(0x3e0000, 0), freeze_frame_sky}, {DATANUM(0x3e0000, 2), freeze_frame_sky},
        /* Circuit Maximus packs its sky cylinders with the physical stands. */
        {DATANUM(0x410000, 1), circuit_sky}, {DATANUM(0x410000, 8), circuit_sky},
        /* Night loads the enclosing sky as a separate asset. */
        {DATANUM(0x430000, 0), snow_whirled_sky}, {DATANUM(0x430000, 5), NULL},
        {DATANUM(0x440000, 3), NULL}, /* Daft Rafts' rainbow sheet */
        {DATANUM(0x470000, 8), memory_lane_sky}, {DATANUM(0x470000, 17), memory_lane_stars},
        /* Cannonball Fun's distant leaf cards and the painted cylinder
         * behind them are separate from the five breakable trees. */
        {DATANUM(0x490000, 2), NULL}, {DATANUM(0x490000, 6), NULL},
        /* Lift Leapers loads these resources into its separate course backdrop slots. */
        {DATANUM(0x4d0000, 75), NULL}, {DATANUM(0x4d0000, 76), NULL},
        {DATANUM(0x4d0000, 77), NULL}, {DATANUM(0x4d0000, 78), NULL},
        {DATANUM(0x4d0000, 79), NULL}, {DATANUM(0x4d0000, 80), NULL},
        {DATANUM(0x4d0000, 81), NULL},
        {DATANUM(0x500000, 2), NULL}, {DATANUM(0x500000, 5), NULL}, /* Pokey Punch-out sky, clouds and stars */
        {DATANUM(0x540000, 0), pool_day}, {DATANUM(0x540000, 4), pool_night},
        {DATANUM(0x550000, 8), snow_brawl_sky}, {DATANUM(0x550000, 24), snow_brawl_sky},
        {DATANUM(0x590000, 16), stage_fright_sky},
        {DATANUM(0x5a0000, 4), NULL}, {DATANUM(0x5a0000, 5), NULL}, /* Conveyor Bolt sky and distant mountains */
        {DATANUM(0x600000, 0), slot_sky},
        {DATANUM(0x610000, 24), gondola_sky}, {DATANUM(0x610000, 74), gondola_sky}, /* Gondola Glide day and night sky */
        {DATANUM(0x650000, 4), NULL}, {DATANUM(0x650000, 14), NULL}, /* Cashapult's high cloud bank */
        /* Jump the Gun's night gradient is separate from the physical towers and cloud platforms. */
        {DATANUM(0x660000, 13), cannon_sky}, {DATANUM(0x660000, 14), cannon_night_sky},
        {DATANUM(0x6b0000, 0), painted_sky}, {DATANUM(0x6b0000, 1), painted_sky}, /* Sunday Drivers */
        /* Black Hole Boogie's flat rotating star field is behind the vortex. */
        {DATANUM(0x6e0000, 3), star_disc},
        {DATANUM(0x730000, 13), star_field}, /* Mass Meteor's results sky */
        {DATANUM(0x740000, 7), star_field}, {DATANUM(0x750000, 3), star_field},
        /* Asteroad Rage's distant planet and its star field sit behind
         * the scrolling course. The asteroids are independent models. */
        {DATANUM(0x760000, 0), NULL}, {DATANUM(0x760000, 4), star_field},
        {DATANUM(0x7c0000, 4), distant_city}, {DATANUM(0x7c0000, 5), distant_city},
        {DATANUM(0x7e0000, 1), talkie_sky}, {DATANUM(0x7e0000, 11), talkie_sky}, /* Talkie Walkie stage and end views */
        {DATANUM(0x7e0000, 33), talkie_sky}, {DATANUM(0x7e0000, 39), talkie_sky},
        {DATANUM(0x7e0000, 44), talkie_sky}, {DATANUM(0x7e0000, 45), talkie_sky},
        {DATANUM(0x860000, 19), island_horizon}, /* Banana Shake's painted skyline */
        /* Block Star's distant hills and sky share one model per layout.
         * The moving gate should shade the board but not the horizon. */
        {DATANUM(0x890000, 9), NULL}, {DATANUM(0x890000, 10), NULL},
        /* Three layers of painted clouds. */
        {DATANUM(0x890000, 22), NULL}, {DATANUM(0x890000, 23), NULL},
        {DATANUM(0x890000, 24), NULL},
        {DATANUM(0x8c0000, 0), control_sky}, /* Control Shtick's backdrop behind the monitor */
        {DATANUM(0x8d0000, 13), painted_sky}, /* Dunk Bros. */
        {DATANUM(0x980000, 1), NULL}, /* Party Results scrolling star field */
        {DATANUM(0x990000, 2), NULL}, /* Mode select day and night sky */
        {DATANUM(0x9c0000, 5), battle_sky}, {DATANUM(0x9c0000, 7), NULL},
        {DATANUM(0x9d0000, 1), NULL}, /* Treetop Bingo */
        {DATANUM(0x9e0000, 0), park_sky}, {DATANUM(0x9e0000, 1), NULL},
        {DATANUM(0x9f0000, 0), NULL}, /* Free Play sky, clouds and hills */
        {DATANUM(0x9f0000, 2), NULL}, {DATANUM(0x9f0000, 3), NULL},
        {DATANUM(0xa00000, 7), menu_clouds},
        {DATANUM(0xa10000, 0), menu_clouds}, {DATANUM(0xa10000, 1), NULL},
        /* The quiz mural and its gradient enclose the whole studio.
         * Lights are outside the mural. The clouds are separate props. */
        {DATANUM(0xa20000, 67), NULL},
        /* The book turns in front of a spinning day and night backdrop.
         * Each of the four sequences has its own copy. */
        {DATANUM(0x220000, 6), NULL}, {DATANUM(0x230000, 0), NULL},
        {DATANUM(0xbd0000, 0), NULL}, {DATANUM(0xd50000, 22), NULL},
        {DATANUM(0xd50000, 24), opening_sky}, /* Sky behind the pop-up terrain */
        {DATANUM(0xcd0000, 1), NULL}, /* Credits star field */
        {DATANUM(0xc80000, 2), NULL}, /* Astro Avenue sky and flat moons */
        /* Infernal Tower's distant sky catches a silhouette of the entire
         * tower. Its luminous lava plane must also let the uplight through. */
        {DATANUM(0xc90000, 2), tower_lava}, {DATANUM(0xc90000, 4), NULL},
        {DATANUM(0xca0000, 0), saf_sky}, /* SAF car and water test */
        {DATANUM(0xd70000, 4), treetop_clouds}, {DATANUM(0xd80000, 4), treetop_clouds},
        {DATANUM(0xdd0000, 3), lake_horizon}, {DATANUM(0xde0000, 3), lake_horizon},
        {DATANUM(0xdf0000, 3), bay_day}, {DATANUM(0xe00000, 3), bay_night},
        {DATANUM(0xe10000, 1), castle_clouds}, {DATANUM(0xe20000, 1), castle_clouds},
        {DATANUM(0xe30000, 1), castle_clouds}, {DATANUM(0xe40000, 1), castle_clouds},
        {DATANUM(0xe50000, 1), tutorial_hills},
    };
    mark_mesh_asset_role(hsf, file, backgrounds, sizeof(backgrounds) / sizeof(backgrounds[0]),
                         MP6_HSF_BACKGROUND, 0);
}

#if defined(_WIN32) && !defined(MP6_HEADLESS_BUILD)
/* Some models use colored locator meshes instead of the exporter's gray
 * point material. Only the single, untextured unit shapes in these files
 * are anchors. An attached model has its own independent draw data. */
static int colored_anchor_asset(uint32_t file)
{
    const unsigned entry = FILENUM(file);
    switch (DIRNUM(file)) {
    case 0x0c0000: return entry <= 3; /* Capsule centers */
    case 0x430000: return entry == 77 || entry == 80; /* Snow Whirled */
    case 0x460000: return entry >= 6 && entry <= 9; /* Box_T and Chara_T */
    case 0x4b0000: return entry == 19 || entry == 20; /* Same Is Lame starting positions */
    case 0x500000: return (entry >= 8 && entry <= 11) || entry == 14; /* Pokey Punch-out */
    case 0x680000: return entry == 8 || entry == 9; /* Clean Team's spray and mop paths */
    case 0x730000: return entry >= 15 && entry <= 17; /* Character and meteor paths */
    case 0x740000: return entry == 0; /* Door and player targets */
    case 0xa70000: return entry == 29; /* Microphone race */
    case 0xdb0000: case 0xdc0000: return entry == 28; /* Faire Square launcher */
    default: return 0;
    }
}

static int attachment_marker(const HSF_DATA *hsf, const HSF_OBJECT *object, uint32_t file)
{
    const HSF_BUFFER *v = object->mesh.vertex;
    const HSF_BUFFER *f = object->mesh.face;
    const char *name = object->name;
    if (!v || !v->positions || v->count < 3 || v->count > 4 ||
        !f || !f->faces || f->count < 1 || f->count > 2 ||
        !object->mesh.material || !name) return 0;
    const int named = strstr(name, "hook") || strstr(name, "HOOK") ||
                      strstr(name, "null") || strstr(name, "Null") ||
                      strstr(name, "NUll") || strstr(name, "NULL") ||
                      !strncmp(name, "rockPOS", 7);
    for (int i = 0; i < f->count; ++i) {
        const HSF_FACE *face = &f->faces[i];
        const int material = face->mat & 0xfff;
        if (((face->type & 7) != 2 && (face->type & 7) != 3) ||
            material >= hsf->materialNum || object->mesh.material[material].attrNum) return 0;
        if (!named) {
            const HSF_MATERIAL *m = &object->mesh.material[material];
            if (f->count != 1 || m->flags || m->invAlpha != 0) return 0;
            if (!colored_anchor_asset(file)) {
                if (m->vtxMode != 1) return 0;
                for (int channel = 0; channel < 3; ++channel)
                    if (m->litColor[channel] || m->color[channel] != 178 || m->shadowColor[channel]) return 0;
            }
        }
    }
    /* One unit per side in model space, before any animated placement. */
    for (int i = 1; i < v->count; ++i) {
        const HuVecF a = v->positions[i];
        for (int j = 0; j < i; ++j) {
            const HuVecF b = v->positions[j];
            if (!(fabsf(a.x - b.x) <= 1.01f && fabsf(a.y - b.y) <= 1.01f &&
                  fabsf(a.z - b.z) <= 1.01f)) return 0;
        }
    }
    return 1;
}
#endif

/* Each part of the credits globe is convex. The islands share a
 * material, but can cast onto each other and the ocean. */
static const char *const credits_globe[] = {
    "sphere", "ground1", "ground2", "ground3", "ground4", "ground5", NULL
};

void mp6_rt_scene_classify_asset(int model, uint32_t file)
{
    if ((unsigned)model >= HU3D_MODEL_MAX) return;
    mp6_rt_scene_mark_ui(model, asset_is_ui(file));
    HSF_DATA *hsf = Hu3DData[model].hsf;
    if (!hsf) return;
    mp6_ground_board_asset(model, file);
    classify_background_asset(hsf, file);
    /* Odd Card Out hooks these two animated families to the stands.
     * The stand, answer cards and score markers are separate resources. */
    if (file == DATANUM(0x3d0000, 23) || file == DATANUM(0x3d0000, 27))
        mark_mesh_role(hsf, NULL, MP6_HSF_SPECTATOR, 0);
    if (file == DATANUM(0x3d0000, 23)) {
        /* The brow cards cross the forehead at their inner ends. An
         * opaque projector copy can win the ray query there, including
         * in the clear texels. Only the underlying head owns depth. */
        static const char *const brows[] = {"mayu-L", "mayu-R", NULL};
        mark_mesh_role(hsf, brows, 0, MP6_RT_CONST_RASTER_ONLY);
    }
    /* Match the individual surface in each asset, never a whole stage or
     * a texture shared with foam, beach, props or a submerged shadow. */
    static const char *const rapids[] = {"grid7", "grid8", "gridxxx", NULL};
    static const char *const spray[] = {"grid4", "river2", "river3", NULL};
    static const char *const falls[] = {"taki_ue", "taki_yoko", NULL};
    static const char *const whirlpool[] = {"minasoko2", NULL};
    static const char *const crossing[] = {"sea00", NULL};
    static const char *const ocean[] = {"sphere2", NULL};
    static const char *const slide[] = {"sea", "sea1", NULL};
    static const char *const flume[] = {"course", NULL};
    static const char *const brook[] = {"grid309", NULL};
    static const char *const ripples[] = {"grid98", "suimen2", "test", NULL};
    static const char *const race[] = {"mizu", NULL};
    static const char *const spring[] = {"taki01", "taki02", "taki03", NULL};
    static const char *const pool[] = {"wave2", NULL};
    static const char *const inlet[] = {"sea01", NULL};
    static const char *const bay[] = {"umi", NULL};
    static const char *const openSea[] = {"sea", NULL};
    static const char *const gulch[] = {"river", "taki1-1", "taki1-2", "taki2-1", "taki2-2", NULL};
    static const char *const garage[] = {"cenmizu", NULL};
    static const char *const square[] = {"z_mizu1", NULL};
    static const char *const moat[] = {"water_a", NULL};
    static const MeshAssetRole water[] = {
        {0x7b0012, spray}, {0x7b0013, rapids}, {0x7b0019, rapids}, {0x44002d, falls},
        {0x4e0000, whirlpool}, {0x4e001b, whirlpool},
        {0x4e0013, crossing}, {0x4e0014, crossing},
        {0x4e001f, crossing}, {0x4e0020, crossing},
        {0x4e0002, ocean}, {0x4e001d, ocean},
        {0x520000, slide}, {0x520001, slide}, {0x620001, inlet}, {0x860013, bay},
        {0x52000a, flume}, {0x52000b, flume},
        {0xd70004, brook}, {0xd80004, brook}, {0xd70007, ripples}, {0xd80007, ripples},
        {0x540008, pool}, {0x450000, race}, {0x7e0004, spring},
        {0x67001b, openSea}, {0x670021, openSea},
        {0x990001, openSea}, {0xc70002, gulch}, {0xe50001, moat},
        {0xd90003, garage}, {0xda0003, garage}, {0xdb0001, square}, {0xdc0001, square},
    };
    mark_mesh_asset_role(hsf, file, water, sizeof(water) / sizeof(water[0]), MP6_HSF_WATER, 0);
    /* Only the named shore models supply bank triangles. Linked models,
     * props, sky layers and splash decals are never swept indiscriminately. */
    if (hsf->root) {
        switch (file) {
        case 0x440000: case 0x440001: /* Daft Rafts, river walls */
        case 0xd70004: case 0xd80004: /* Treetop */
        case 0x7b0000: case 0x7b0001: /* Wrasslin' Rapids */
        case 0x850013: case 0x870014: /* Submerged piers */
        case 0x990000: case 0x620001: /* Mode select and Light Breeze */
        case 0x4f0019: case 0x450000: /* Pond and track */
        case 0x4e0002: case 0x4e001d: /* Day and night reefs */
        case 0x860013: /* Banana Shake beach */
        case 0x7e0001: case 0x7e000b: /* Talkie Walkie, day and night */
        case 0x7e0023: case 0x7e0029: /* Solo result */
        case 0x7e002c: case 0x7e002d: /* Team result */
        case 0x670019: case 0x67001f: /* Rocky Road cliffs */
        case 0xc70002: /* Thirsty Gulch */
        case 0xd90003: case 0xda0003: case 0xdb0001: case 0xdc0001: case 0xe50001:
            hsf->root->flags |= MP6_HSF_BANK;
            break;
        }
    }
    /* Cranes, wrecks, rafts, Treetop lily pad and floating barrels. Linked
     * barrels inherit the root flag. */
    if (hsf->root && (file == 0xd70012 || (file >= 0x460006 && file <= 0x460009) ||
                      (file >= 0x440014 && file <= 0x440021) ||
                      file == 0x4e0016 || file == 0x4e0017 ||
                      file == 0x7b0034 || file == 0x850017))
        hsf->root->flags |= MP6_HSF_FLOATING;
#if defined(_WIN32) && !defined(MP6_HEADLESS_BUILD)
    mark_shadow_decals(hsf, file);
    /* The two pictures on the Miracle Book's rotating reveal card share
     * one sheet. The TV, picture and window art sit flat on the room. */
    if (file == 0xbd0031) {
        static const char *const card[] = {"donky", "hokori_L", NULL};
        mark_mesh_role(hsf, card, 0, MP6_RT_CONST_SMOOTH_CONVEX);
    }
    if (file == 0xbd0034) {
        static const char *const pictures[] = {"tv_gamen", "pict", "BG", NULL};
        mark_mesh_role(hsf, pictures, 0, MP6_RT_CONST_RASTER_ONLY | MP6_RT_CONST_COLOR_LAYER);
    }
    /* These two distant strips extend the lawn beyond Mowtown's arch.
     * Their raised edges otherwise cast a line through the flowers. */
    if (file == 0x480006 || file == 0x480007) {
        static const char *const rear_grass[] = {"bgSiba", "bgSiba1", NULL};
        mark_mesh_role(hsf, rear_grass, 0, MP6_RT_CONST_RECEIVER_ONLY);
    }
    /* Snow Whirled's 27 spin scores include opaque starbursts. The
     * moving rider rig and the twelve start and finish rigs use small
     * solids as position markers. Their attached riders and the actual
     * snowboards (entry 63) have their own meshes. */
    if (DIRNUM(file) == 0x430000) {
        const unsigned entry = FILENUM(file);
        if ((entry >= 17 && entry <= 44) || (entry >= 46 && entry <= 57))
            mark_mesh_role(hsf, NULL, 0, MP6_RT_CONST_RASTER_ONLY);
        /* The eight snow tracks tint the slope without owning its depth. */
        if (entry == 1 || entry == 6 || (entry >= 64 && entry <= 69))
            mark_mesh_role(hsf, NULL, 0, MP6_RT_CONST_RECEIVER_ONLY | MP6_RT_CONST_PROJECTOR_TINT);
    }
    /* Granite Getaway's rolling rock has smooth normals over large
     * facets. Keep the tunnel shadows and the rock's projected outline. */
    if (file == 0x400001) {
        static const char *const boulder[] = {"iwagoro", NULL};
        mark_mesh_role(hsf, boulder, 0, MP6_RT_CONST_SMOOTH_CONVEX);
    }
    /* The close camera in Circuit Maximus shows dark triangles where
     * the smooth orb intersects itself. Keep the raised mouth separate. */
    if (file == 0x410018) {
        static const char *const orb[] = {"body", NULL};
        mark_mesh_role(hsf, orb, 0, MP6_RT_CONST_SMOOTH_CONVEX);
    }
    /* Snow Brawl's upper snowbank has a rounded normal across a faceted
     * ridge. Keep its shadow on the characters, but skip the dotted line
     * it casts onto itself along the back of the arena. */
    if (file == 0x550008 || file == 0x550018) {
        static const char *const bank[] = {"field_b", NULL};
        mark_mesh_role(hsf, bank, 0, MP6_RT_CONST_SMOOTH_CONVEX);
    }
    /* The cloud platforms have overlapping lobes. Rays through the
     * folds draw dark slashes on the same cloud. Keep the clouds
     * solid for other receivers and for players standing on them.
     * Talkie Walkie interleaves motions with the four daytime clouds. */
    if (file == 0x3f0016 || file == 0x3f0017 || file == 0x3f002d || file == 0x3f002e ||
        (file >= 0x4d001d && file <= 0x4d001f) || (file >= 0x4d0021 && file <= 0x4d0025) ||
        file == 0x650007 || file == 0x650008 || file == 0x650010 || file == 0x650011 ||
        file == 0x660009 || file == 0x66000a ||
        (file >= 0x7e000f && file <= 0x7e0015 && (file & 1)) ||
        (file >= 0x7e0017 && file <= 0x7e001a))
        mark_mesh_role(hsf, NULL, 0, MP6_RT_CONST_SMOOTH_CONVEX);
    /* Cashapult's burst uses overlapping vertex-faded puffs. They
     * aren't platforms and should not cast solid silhouettes on each other. */
    if (file == 0x650009 || file == 0x650012)
        mark_mesh_role(hsf, NULL, 0, MP6_RT_CONST_RASTER_ONLY | MP6_RT_CONST_COLOR_LAYER);
    /* Keep the painted window frame and its panes on the distant
     * towers. Replacing an entire edge with the color of one pane
     * brightens it. The towers still cast and receive shadows. */
    if (file == 0x66000d || file == 0x66000e) {
        static const char *const towers[] = {"643back2", "643back3", "643back4", "643back5", NULL};
        mark_mesh_role(hsf, towers, 0, MP6_RT_CONST_BAKED_LIGHTING);
    }
    /* Jump the Gun paints the runner's landing marker on top of the
     * sunlit towers with depth comparison disabled. Shade the combined
     * color so a full material replacement cannot erase the marker. */
    if (file == 0x660015 || file == 0x66000f)
        mark_mesh_role(hsf, NULL, 0, MP6_RT_CONST_BAKED_LIGHTING);
    /* Circuit Maximus paints contacts and electrical flashes over the
     * track in layers 1 and 2. Shade the combined floor color so those
     * cues survive the deferred lighting pass in each player's view. */
    if ((file >= 0x410019 && file <= 0x410020) || (file >= 0x410029 && file <= 0x410030)) {
        static const char *const circuit_floor[] = {"FLR0", NULL};
        mark_mesh_role(hsf, circuit_floor, 0, MP6_RT_CONST_BAKED_LIGHTING);
    }
    /* Cannonball Fun draws the hovercraft contacts and live shot markers
     * together in layer 2. Shade that color on grass and wood alike.
     * The thin rings sit just above the grass and must not cast onto it.
     * The rotors also contain obj2 and obj4, in different resources. */
    if (file == 0x490000 || file == 0x490004) {
        static const char *const grass[] = {"ground", NULL};
        static const char *const rim[] = {"gururi", NULL};
        static const char *const rings[] = {"cyl3", "cyl6", "obj2", "obj4", "obj59", "obj61", NULL};
        /* In the results view the grass also has a painted shade layer.
         * Replacing it with the earlier material can brighten the narrow
         * strip under a character even when the projector ray hits. */
        mark_mesh_role(hsf, grass, 0, MP6_RT_CONST_PROJECTOR_TINT);
        mark_mesh_role(hsf, rim, 0, MP6_RT_CONST_BAKED_LIGHTING);
        mark_mesh_role(hsf, rings, 0, MP6_RT_CONST_BAKED_LIGHTING | MP6_RT_CONST_RECEIVER_ONLY);
    }
    /* The shot and the round trunk have smooth normals. Keep the
     * protruding branches separate so they can still shade the trunk. */
    if (file == 0x49000b) {
        static const char *const shot[] = {"sphere3", NULL};
        mark_mesh_role(hsf, shot, 0, MP6_RT_CONST_SMOOTH_CONVEX);
    }
    if (file == 0x49000d || file == 0x49000e) {
        static const char *const trunk[] = {"tree", NULL};
        static const char *const branches[] = {"obj6", NULL};
        mark_mesh_role(hsf, trunk, MP6_HSF_CUTOUT_CASTER, MP6_RT_CONST_SMOOTH_CONVEX);
        mark_mesh_role(hsf, branches, MP6_HSF_CUTOUT_CASTER, 0);
    }
    /* Cog Jog paints four moving shadows over the beam in layer 2.
     * Apply the player projector to the finished color so the earlier
     * beam material cannot erase those patches when AO is enabled. */
    if (file == 0x530002) {
        static const char *const beam[] = {"gearD6", NULL};
        mark_mesh_role(hsf, beam, 0, MP6_RT_CONST_PROJECTOR_TINT);
    }
    /* Pop Star paints the footprint of both pump stands over the
     * dotted floor, lower rim and bolts. The night layout adds a
     * second light layer over the same meshes. */
    if (file == 0x580000 || file == 0x580001) {
        static const char *const pump_floor[] = {"orange_floor", "cyl7", "neji4", NULL};
        mark_mesh_role(hsf, pump_floor, 0, MP6_RT_CONST_BAKED_LIGHTING);
    }
    /* Ray of Fright paints the contacts under the hoses and consoles
     * over the outer ring. Replacing the ring material loses that paint.
     * The inner floor with the runners' shadows is a separate model. */
    if (file == 0x5c0000) {
        static const char *const outer_ring[] = {"633stageA", NULL};
        mark_mesh_role(hsf, outer_ring, 0, MP6_RT_CONST_BAKED_LIGHTING);
    }
    /* Rocky Road uses a motion callback to time the players boarding.
     * The players and drivers are separate attached models. */
    if (file >= 0x670013 && file <= 0x670016)
        mark_mesh_role(hsf, NULL, MP6_HSF_TIMED_PROP, 0);
    /* Rocky Road's night headlight cones use a fixed vertex alpha of
     * 253. Reapply the additive light over the shaded road without
     * masking the runners' shadows or relighting the car body. */
    if (file == 0x670015 || file == 0x670016) {
        static const char *const beams[] = {"hl", NULL};
        mark_mesh_role(hsf, beams, MP6_HSF_STATIC_ADDITIVE, 0);
    }
    /* The cars have a painted contact below each bumper, separate from
     * the two teams' rock and runner maps. Preserve it when filtering
     * shadows by applying the projection to the finished road color. */
    if (file == 0x67001a || file == 0x670020) {
        static const char *const road[] = {"road", NULL};
        mark_mesh_role(hsf, road, 0, MP6_RT_CONST_PROJECTOR_TINT);
    }
    /* Pokey Punch-out paints the ruins' contacts over the sand. If the
     * projection replaces this color with the unlit sand, the shadow
     * under a player or a Pokey can be brighter than its surroundings. */
    if (file == 0x500001 || file == 0x500004) {
        static const char *const sand[] = {"sand_sha", "sand", NULL};
        static const char *const paint[] = {"636shadowA", "636shadowB", "636shadowC", NULL};
        mark_mesh_role(hsf, sand, 0, MP6_RT_CONST_PROJECTOR_TINT);
        mark_mesh_role(hsf, paint, 0, MP6_RT_CONST_RASTER_ONLY);
    }
    /* Both Word Herd arenas use vertex alpha 253 across the solid
     * ground. Keep the herd's contact sprites and the baked orchard
     * lighting under the player, apple and daytime fence projections. */
    if (file == 0x800010 || file == 0x800011) {
        static const char *const arena[] = {"jimen", NULL};
        mark_mesh_role(hsf, arena, MP6_HSF_SOLID_ALPHA_253, MP6_RT_CONST_PROJECTOR_LIGHT_ONLY);
    }
    /* Clean Team exports both sets of ladders, buckets, mops and spray
     * bottles with every vertex at 253. The window art and effects are
     * separate resources, some with the same alpha. */
    if (file == 0x680005 || file == 0x680006 || file == 0x68000a || file == 0x68000b ||
        (file >= 0x680011 && file <= 0x680014))
        mark_mesh_role(hsf, NULL, MP6_HSF_SOLID_ALPHA_253 | MP6_HSF_CUTOUT_CASTER, 0);
    /* The breakable pegs in Ball Dozers use a blended wood atlas. GX
     * projects the moving balls onto their tops, but their own cutouts
     * can still cast onto the playfield. Do not include the collision
     * hulls or the separate smoke and debris model. */
    if (file == 0x56000d) {
        static const char *const peg[] = {"obs_n_kui", NULL};
        mark_mesh_role(hsf, peg, MP6_HSF_CUTOUT_CASTER, MP6_RT_CONST_NATIVE_PROJECTOR);
    }
    /* Blooper Scooper pairs each flat reef star with its painted
     * sdw_star contact. Keep the coral and the rock behind it solid. */
    if (file == 0x4e0002 || file == 0x4e001d) {
        static const char *const reef_stars[] = {
            "cyl50", "cyl51", "cyl52", "cyl53", "cyl56", "cyl57", NULL
        };
        mark_mesh_role(hsf, reef_stars, 0, MP6_RT_CONST_RASTER_ONLY);
    }
    /* Blooper Scooper lights the emerging tentacle in its own material.
     * Relighting it turns its bright tip grey. The two moving sheets of
     * water in each time of day cover the submerged parts of the ship. */
    if (file == 0x4e000e) {
        static const char *const tentacle[] = {"sphere5", NULL};
        mark_mesh_role(hsf, tentacle, 0, MP6_RT_CONST_BAKED_LIGHTING);
    }
    static const char *const sea[] = {"sea00", "sea01", NULL};
    static const char *const electric_orb[] = {"sphere1", NULL};
    static const char *const lamp_glow[] = {"sphere8", NULL};
    static const MeshAssetRole layers[] = {
        {0x410014, NULL}, /* Circuit Maximus flashes across the track and walls. */
        {0x4e0013, sea}, {0x4e0014, sea}, {0x4e001f, sea}, {0x4e0020, sea},
        /* Layer seven flashes over the runners with depth testing off.
         * Keep its animated alpha separate from the refracting orb. */
        {0x570007, NULL}, {0x570008, electric_orb},
        {0x66001a, NULL}, {0x66001b, NULL},
        /* Dark 'n Crispy animates the glow independently of the glass,
         * star-shaped cage and socket. Keep the glow lit during fades. */
        {0x840008, lamp_glow}, {0x840009, lamp_glow},
        {0x88000e, NULL},
    };
    mark_mesh_asset_role(hsf, file, layers, sizeof(layers) / sizeof(layers[0]),
                         0, MP6_RT_CONST_COLOR_LAYER);
    /* Daft Rafts draws water over the lower half of each floating log
     * after copying the riverbed. Shade the final color so a shadow at
     * the waterline cannot paint the submerged wood back over the river. */
    if (file >= 0x440014 && file <= 0x440020)
        mark_mesh_role(hsf, NULL, 0, MP6_RT_CONST_PROJECTOR_TINT);
    /* On the Daft Rafts victory platform the contact under the winner
     * can vanish as the camera closes in. Keep the projection on its
     * deck. The moving rafts and the boat still use their own lighting. */
    if (file == 0x440021) {
        static const char *const deck[] = {"goalwood", NULL};
        mark_mesh_role(hsf, deck, 0, MP6_RT_CONST_NATIVE_PROJECTOR);
    }
    /* Treasure Trawlers copies the daytime seabed into the rippling water
     * before camera lighting. Include the boats' shadows in that texture. */
    if (file == 0x460002) mark_mesh_role(hsf, NULL, 0, MP6_RT_CONST_CAPTURE_INPUT);
    /* The character quiz filters the stage before the lighting composite.
     * Keep the floor contact in that picture as the answer fades in. The
     * separate cutout sets still use the traced projection. */
    if (file >= 0xa60004 && file <= 0xa6000d) {
        static const char *const quiz_floor[] = {"dai", NULL};
        mark_mesh_role(hsf, quiz_floor, 0, MP6_RT_CONST_NATIVE_PROJECTOR);
    }
    /* The tower in the ending receives Bowser's projected shadow.
     * Let the fill light below it reach his face. Keep the floor in
     * ambient occlusion and the pillars and rails in the light path. */
    if (file == 0x220003) {
        static const char *const tower[] = {"tou", NULL};
        mark_mesh_role(hsf, tower, 0, MP6_RT_CONST_AO_ONLY);
    }
    /* The Garage's painted room encloses the directional light. Keep
     * ambient contact at the walls without shading the entire west
     * walkway. The machinery, rails and raised signs remain solid. */
    if (file == 0xd90003 || file == 0xda0003) {
        static const char *const walls[] = {"kabeL", "kabeR", "kabeCTR1", NULL};
        mark_mesh_role(hsf, walls, 0, MP6_RT_CONST_AO_ONLY);
    }
    /* The SAF water test copies the hillside before the lighting pass.
     * Include the rear car's contact in the rippling image. The visible
     * ground still receives the traced shadows of all three cars. */
    if (file == 0xca0000) {
        static const char *const terrain[] = {"cube3", NULL};
        static const char *const leaves[] = {"cube62", "cube63", "cube64", NULL};
        mark_mesh_role(hsf, terrain, 0, MP6_RT_CONST_CAPTURE_INPUT);
        /* The blended leaf cards cover part of the trunk. Replaying
         * them as lit terrain exposes bright fragments over the grass. */
        mark_mesh_role(hsf, leaves, 0, MP6_RT_CONST_RASTER_ONLY | MP6_RT_CONST_COLOR_LAYER);
    }
    /* Light Up My Night paints the horizon on the raised edges of a
     * curved backdrop. Keep its color without shading the trees or fence. */
    if (file == 0x4c0011 || file == 0x4c0023) {
        static const char *const background[] = {"obj3", "bg_field_end", NULL};
        mark_mesh_role(hsf, background, 0, MP6_RT_CONST_RASTER_ONLY);
    }
    /* Each of the sixteen tile files contains one floor mesh. Use the
     * same projection there and on the moving pools of torchlight. The
     * depth switches surfaces at the rim of each pool, so retracing just
     * the uncovered tile can break the shadow under a moving foot. */
    if (file >= 0x4c0001 && file <= 0x4c0010)
        mark_mesh_role(hsf, NULL, 0, MP6_RT_CONST_NATIVE_PROJECTOR);
    if (file == 0x4c0030) {
        static const char *const torch_light[] = {"light_asi", NULL};
        mark_mesh_role(hsf, torch_light, 0, MP6_RT_CONST_NATIVE_PROJECTOR);
    }
    /* The shadow of the shell in Cash Flow follows the curved slide.
     * Tracing from the reconstructed surface loses the lower rim as
     * the slide bends. Keep the game's projection on the course alone. */
    if (file == 0x52000a || file == 0x52000b) {
        static const char *const slide[] = {"course", NULL};
        mark_mesh_role(hsf, slide, 0, MP6_RT_CONST_NATIVE_PROJECTOR);
    }
    /* The much larger night beach drops out of the traced scene. The
     * original projection still anchors the players and palms on it. */
    if (file == 0x520017) {
        static const char *const beach[] = {"island", NULL};
        mark_mesh_role(hsf, beach, 0, MP6_RT_CONST_NATIVE_PROJECTOR);
    }
    /* Light Breeze fits the projector below the grass. The paddles and
     * players lie past the receiver along its rays. GX projects their
     * silhouettes there regardless of depth. Keep that projection once. */
    if (file == 0x620005) {
        static const char *const grass[] = {"misaki", "daiza1", "daiza2", NULL};
        mark_mesh_role(hsf, grass, 0, MP6_RT_CONST_NATIVE_PROJECTOR);
    }
    /* Body Builder illuminates the star platform under the machine.
     * The housing blocks the room light there, hiding the dropping
     * parts' projections. Keep both teams' platforms on their projector. */
    if (file == 0x630006) {
        static const char *const platform[] = {"stage", NULL};
        mark_mesh_role(hsf, platform, 0, MP6_RT_CONST_PROJECTOR_LIGHT_ONLY);
    }
    /* The two floodlights in Sunday Drivers are painted into the night
     * green. Its low frontal light casts the foreground mushrooms and
     * the outer brick wall across the tees. Use the stage projector
     * for the players, clubs, balls, attendants and paddles there. */
    if (file == 0x6b0001) {
        static const char *const green[] = {"hosi_dai", NULL};
        mark_mesh_role(hsf, green, 0, MP6_RT_CONST_PROJECTOR_LIGHT_ONLY);
    }
    /* Pitifall's room light runs parallel to the winner's star. Its
     * raised rim can shade the sides but cannot light or shade the top. */
    if (file == 0x720001) {
        static const char *const podium[] = {"goal1", NULL};
        mark_mesh_role(hsf, podium, 0, MP6_RT_CONST_PROJECTOR_LIGHT_ONLY);
    }
    /* Something's Amist adds a second floor one unit above the field
     * during the results camera move. Its layer can request a shadow
     * without contributing a receiver to the lighting pass. Use the GX
     * projection for this disc so both players keep their shadows. */
    if (file == 0x7a000a) {
        static const char *const results_floor[] = {"end_jimen", NULL};
        mark_mesh_role(hsf, results_floor, 0, MP6_RT_CONST_NATIVE_PROJECTOR);
    }
    /* Dark 'n Crispy lights the tiles through moving pools of light. An
     * independent directional light outside the room throws the enclosing
     * walls across those pools and hides the runners' shadows. Keep the
     * actors' projection on the tiles and world lighting on the fixtures. */
    if (file == 0x840002) {
        static const char *const tiles[] = {"base", NULL};
        mark_mesh_role(hsf, tiles, 0, MP6_RT_CONST_PROJECTOR_LIGHT_ONLY);
    }
    /* Lab Brats draws the mesh between the two rails in a blended pass.
     * Use the alpha of the woven wire and leave the posts solid. */
    if (file == 0x8a0010 || file == 0x8a0011) {
        static const char *const fence[] = {"wall_amiTATE", "wall_amiYOKO", NULL};
        mark_mesh_role(hsf, fence, MP6_HSF_CUTOUT_CASTER, 0);
    }
    /* The metal platforms and chains have holes in their alpha maps.
     * Only the ironwork blocks light. The grate shares its object name
     * with the solid floor in a different file. */
    if (file == 0x570002) {
        static const char *const grate[] = {"cube30", NULL};
        mark_mesh_role(hsf, grate, MP6_HSF_CUTOUT_CASTER, 0);
    }
    /* Surge and Destroy's orb refracts a copy of the floor. The copy
     * needs the shadow before the late composite. The platform must not
     * cast stripes onto its own top. The posts are separate meshes. */
    if (file == 0x570003) {
        static const char *const floor[] = {"cube30", NULL};
        static const char *const chains[] = {"grid6", "grid7", "grid8", "grid9", NULL};
        mark_mesh_role(hsf, chains, MP6_HSF_CUTOUT_CASTER, 0);
        mark_mesh_role(hsf, floor, 0, MP6_RT_CONST_CAPTURE_INPUT | MP6_RT_CONST_AO_ONLY);
    }
    /* Pit Boss moves a separate shadow copy below the hovering platform.
     * Let that copy supply the silhouette. The visible platform still
     * receives light and contributes ambient contact, without casting
     * a second shadow across the stands and the arena rim. */
    if (file == 0x820008)
        mark_mesh_role(hsf, NULL, 0, MP6_RT_CONST_AO_ONLY);
    /* Tricky Tires drives a sprite with the block's height and opacity.
     * Shoot Yer Mouth Off projects the block onto its landing tile.
     * Keep each warning and ambient contact without an angled duplicate
     * across a different tile or the conveyors outside the arena. */
    if (file == 0x450007 || file == 0x7d0029)
        mark_mesh_role(hsf, NULL, 0, MP6_RT_CONST_AO_ONLY);
    /* Wrasslin' Rapids projects the train shots and falling nuts onto
     * the raft. The angled light would put another warning on the
     * opposite bank. The flat river strips also meet the cave walls
     * and shoreline without casting a solid line across them. */
    if (file == 0x7b0037 || file == 0x7b003c || file == 0x7b0013)
        mark_mesh_role(hsf, NULL, 0, MP6_RT_CONST_AO_ONLY);
    /* Black Hole Boogie, Mass Meteor and Asteroad Rage tumble coarse
     * rocks past the camera. Skip each rock's own smooth facets
     * while it still shades other rocks and the racers. Mass Meteor's
     * sculpted obstacles have real recesses and keep self shadows. */
    if ((file >= 0x6e0008 && file <= 0x6e000b) ||
        (file >= 0x730000 && file <= 0x730005) ||
        (file >= 0x76000d && file <= 0x76000f))
        mark_mesh_role(hsf, NULL, 0, MP6_RT_CONST_SMOOTH_CONVEX);
    /* Each TT Wars ball is a separate convex piece, including two
     * pieces of the same color stacked in one column. */
    if (file >= 0xd60000 && file <= 0xd60003)
        mark_mesh_role(hsf, NULL, 0, MP6_RT_CONST_SMOOTH_CONVEX);
    /* Lunar-tics paints a soft contact beneath the landing platform.
     * Keep the moon's color and the independent light on its rocks. */
    if (file == 0x740006) {
        static const char *const moon[] = {"657_getumen_moon", NULL};
        mark_mesh_role(hsf, moon, 0, MP6_RT_CONST_BAKED_LIGHTING);
    }
    /* Throw Me a Bone draws a marker directly under the flying bone.
     * Its shaded underside separates it from the bright sand. Preserve
     * the GX shading and contact occlusion without adding an offset
     * silhouette from the course light. */
    if (file == 0x6d0010)
        mark_mesh_role(hsf, NULL, 0, MP6_RT_CONST_AO_ONLY | MP6_RT_CONST_BAKED_LIGHTING);
    /* The projected Chomp can cross the landing marker. Apply the
     * projection to the finished track including the painted disc,
     * even where a soft tap reaches beyond the sharp silhouette. */
    if (file == 0x6d0000 || file == 0x6d0006) {
        static const char *const track[] = {"ground_D", "ground_N1", NULL};
        mark_mesh_role(hsf, track, 0, MP6_RT_CONST_PROJECTOR_TINT);
    }
    if (file == 0x6d0005 || file == 0x6d000a)
        mark_mesh_role(hsf, NULL, 0, MP6_RT_CONST_BAKED_LIGHTING);
    /* The lights sit outside these baked rooms. Keep ambient contact on
     * the shell without putting the whole playfield in permanent shade.
     * Granite Getaway explicitly clears the shadow map on these sections
     * of the tunnel. The finish combines its roof, walls and star floor.
     * In Same Is Lame the shell overlaps the trim around the stage. The
     * pipes and the recessed gear housing still cast into the room. */
    static const char *const room_shell[] = {"wall2", "wall3", NULL};
    static const char *const tunnel_shell[] = {
        "iseki01b", "iseki02b", "iseki3b", "iseki14b", "ookabe", NULL
    };
    static const char *const studio_shell[] = {"stage00C", NULL};
    /* Cog Jog encloses the gear train in a single wall mesh. Its
     * light can hit that wall from outside and darken the star doors. */
    static const char *const cog_room[] = {"bg", NULL};
    /* Insectiride wraps a backdrop around the vehicle preview.
     * Keep the turntable solid under the preview light. */
    static const char *const preview_shell[] = {"one_stage2", NULL};
    static const MeshAssetRole enclosures[] = {
        {0x400000, tunnel_shell}, {0x4b000d, studio_shell}, {0x530000, cog_room},
        {0x630002, room_shell},
        /* Clean Team's night light shines from behind the facade. Keep
         * the curtains and the spectators inside the lit rooms from
         * casting through the front wall onto the ledges and lawn. */
        {0x680018, NULL}, {0x680019, NULL}, {0x68001a, NULL}, {0x68001b, NULL},
        {0x680020, NULL},
        {0x6a000e, preview_shell},
    };
    mark_mesh_asset_role(hsf, file, enclosures, sizeof(enclosures) / sizeof(enclosures[0]),
                         0, MP6_RT_CONST_AO_ONLY);
    static const char *const tunnel_finish[] = {"iseki13", NULL};
    static const char *const studio_trim[] = {"vertex", NULL};
    static const char *const lab_walls[][2] = {
        {"1F", NULL}, {"2F", NULL}, {"3F", NULL}, {"4F", NULL}, {"5F", NULL},
    };
    if (file >= 0x8a0000 && file <= 0x8a0004)
        mark_mesh_role(hsf, lab_walls[file - 0x8a0000], 0, MP6_RT_CONST_MIXED_ENCLOSURE);
    static const MeshAssetRole mixed[] = {
        {0x400000, tunnel_finish}, {0x4b000d, studio_trim},
    };
    mark_mesh_asset_role(hsf, file, mixed, sizeof(mixed) / sizeof(mixed[0]),
                         0, MP6_RT_CONST_MIXED_ENCLOSURE);
    /* Keep visual effects in the color pass. The star's additive outline
     * surrounds a solid pstar mesh. The six trail cards in Verbal Assault
     * share a model with the moving prop. Tracing the cards as opaque
     * rectangles would extend its footprint beyond the prop. */
    static const char *const star_glow[] = {"lig_ps", NULL};
    /* Comparison Quiz and the storybook wrap a star in a luminous
     * shell and ten separate flare cards. */
    static const char *const star_flares[] = {
        "lig_ps", "lig1", "lig2", "lig3", "lig4", "lig5",
        "lig6", "lig7", "lig8", "lig9", "lig10", NULL
    };
    /* In the ending the Star Bank illuminates the group. Its flat
     * star picture crosses the point light's rays to Mario's cap. */
    static const char *const ending_stars[] = {"star_ita", NULL};
    /* Money Belt's lane indicators are flat light faces. The monitor
     * housings and the black panels behind them remain solid. */
    static const char *const belt_indicators[] = {
        "denkyuR1", "denkyuR2", "denkyuR3", "denkyuR4",
        "denkyuB1", "denkyuB2", "denkyuB3", "denkyuB4",
        "denkyuG1", "denkyuG2", "denkyuG3", "denkyuG4",
        "denkyuY1", "denkyuY2", "denkyuY3", "denkyuY4", NULL
    };
    if (file == 0x510002)
        mark_mesh_role(hsf, belt_indicators, 0, MP6_RT_CONST_RASTER_ONLY | MP6_RT_CONST_COLOR_LAYER);
    /* Slot Trot lights the team gauges, stars and chase bulbs separately
     * from the housings. The overhead ride crosses their light faces
     * during play. Keep the physical reels, mounts and flip cards solid. */
    if ((file >= 0x600004 && file <= 0x600008) || file == 0x600018) {
        static const char *const slot_lights[] = {
            "den_aka00", "den_aka01", "denkou_ao00", "denkou_ao01", "m528_see01",
            "m637_niji", "mame00", "mame01", "mame02", "mame03", "mame04", "mame05",
            "mame06", "mame07", "hoshi", NULL
        };
        mark_mesh_role(hsf, slot_lights, 0, MP6_RT_CONST_RASTER_ONLY | MP6_RT_CONST_COLOR_LAYER);
    }
    /* Gondola Glide draws the indicator strips just in front of their
     * mounting plates. The strips must not shade those plates or go
     * dark as a team passes through a star gate. */
    if (file == 0x61001d || file == 0x61001e) {
        static const char *const indicators[] = {"light", NULL};
        static const char *const deck[] = {"tenban", NULL};
        mark_mesh_role(hsf, indicators, 0, MP6_RT_CONST_RASTER_ONLY | MP6_RT_CONST_COLOR_LAYER);
        /* As the deck banks, the projection at a rider's feet runs
         * past the traced frustum. Keep the camera's map on that deck. */
        mark_mesh_role(hsf, deck, 0, MP6_RT_CONST_NATIVE_PROJECTOR);
    }
    /* Hyper Sniper draws four flat, colored cursors in front of the
     * stage. The opening, regular and bonus boards have real holes,
     * but their solid faces use a uniform vertex alpha of 253. */
    if (file >= 0x690016 && file <= 0x690019)
        mark_mesh_role(hsf, NULL, 0, MP6_RT_CONST_RASTER_ONLY | MP6_RT_CONST_COLOR_LAYER);
    if (file >= 0x69003c && file <= 0x690042) {
        static const char *const boards[] = {
            "bd_kaisi", "bd_nor01", "bd_nor02", "bd_nor03", "bd_nor04", "bd_nor05", "bd_luc", NULL
        };
        mark_mesh_role(hsf, boards, MP6_HSF_SOLID_ALPHA_253, 0);
    }
    /* A disc can be behind one panel and visible through the next.
     * Keep the artwork legible in each opening. The discs themselves
     * have thickness and still cast on the stage behind them. */
    if (file >= 0x69004a && file <= 0x69005a && !(file & 1))
        mark_mesh_role(hsf, NULL, 0, MP6_RT_CONST_COLOR_LAYER);
    /* Sink or Swim draws the distant school of fish on flat cards.
     * Their cutouts otherwise project onto the trunks and petals. */
    static const char *const fish_cards[] = {"gyoei01", NULL};
    /* Body Builder draws four flat corners over the selected reel.
     * The two gauges, platform lights and push buttons share this file. */
    static const char *const reel_target[] = {"terget", NULL};
    /* The results hook reuses this tile for its celebration particles. */
    static const char *const confetti[] = {"m569_ef2", NULL};
    /* Same Is Lame switches between the controller button, black
     * backing and animated star display on each console. Keep the
     * housing, platform and lifting screw in the ray scene. */
    static const char *const console_display[] = {"daiB", "daiBblBoard", "spectle", NULL};
    static const char *const meteor_anchor[] = {"null", NULL};
    static const char *const ship_anchors[] = {"stbox", "stbox1", NULL};
    static const char *const exhaust[] = {
        "smork1", "smork2", "smork3", "smork4", "smork5", "smork6", "missile_fire", NULL
    };
    /* Seer Terror's glowing lamp heads enclose the point lights.
     * The stems, leaves and stands are separate solid meshes. */
    static const char *const lamp_heads[] = {"obj20", "obj23", "teath_a", "teath_a1", NULL};
    /* Crate and Peril puts two flat curtains behind the stage. Let the
     * pillars and presents shade them without projecting the proscenium
     * cutout a second time onto the sheet at the back. */
    if (file == 0x5b0005) {
        static const char *const curtains[] = {"stageG", "grid1", NULL};
        mark_mesh_role(hsf, curtains, 0, MP6_RT_CONST_RECEIVER_ONLY);
    }
    /* Granite Getaway repeats its six-unit dust quads alongside the
     * solid chunks in all three breaking walls. */
    static const char *const wall_dust[] = {
        "tubuL1", "tubuL2", "tubuL3", "tubuL4", "tubuL5", "tubuL6",
        "tubu1", "tubu2", "tubu3", "tubu4", "tubu5", "tubu6",
        "tubuRR1", "tubuRR2", "tubuRR3", "tubuRR4", "tubuRR5", "tubuRR6", NULL
    };
    static const MeshAssetRole emitters[] = {
        {0x050005, star_glow}, {0x060005, star_glow}, {0x220009, ending_stars},
        {0x220034, star_glow},
        {0x98003d, star_glow}, {0xa40062, star_flares}, {0xa40063, star_flares},
        {0xa70000, star_glow}, {0xd5001c, star_flares},
        {0x400005, wall_dust}, {0x400006, wall_dust}, {0x400007, wall_dust},
        {0x400009, NULL}, /* Opening dust and smoke */
        {0x4b0015, console_display},
        /* The four winner slots contain only confetti, a streamer
         * and the spotlight above each platform. */
        {0x4b0029, NULL}, {0x4b002a, NULL}, {0x4b002b, NULL}, {0x4b002c, NULL},
        /* Lift Leapers' shooting stars and victory fireworks. */
        {0x4d0064, NULL}, {0x4d0066, NULL}, {0x4d0067, NULL},
        {0x540000, fish_cards}, {0x540004, fish_cards},
        {0x59001a, NULL}, /* Stage Fright's impact clouds, dots and stars */
        /* Conveyor Bolt's flashes include an opaque zigzag. The moving
         * clouds that project the warning are separate assets 0 and 1. */
        {0x5a0002, NULL}, {0x5a0003, NULL},
        {0x630003, reel_target},
        {0x6a000f, confetti},
        {0x6e000e, meteor_anchor}, {0x760006, ship_anchors},
        /* Jump the Gun's smoke and impact animation use flat sprites.
         * Some of the impact triangles become opaque as they fade in.
         * The solid targets and the platforms behind them are separate. */
        {0x660025, NULL}, {0x660027, NULL}, {0x660029, NULL}, {0x66002a, NULL},
        {0x7c0019, exhaust}, {0x880000, lamp_heads},
    };
    mark_mesh_asset_role(hsf, file, emitters, sizeof(emitters) / sizeof(emitters[0]),
                         0, MP6_RT_CONST_RASTER_ONLY);
    /* Preserve the dark star's luminous rim through the glass. Only
     * the fitted shell follows the star outline. The flare cards would
     * cut square holes in the lighting on the wall behind them. */
    if (file == 0xa40063) {
        static const char *const quiz_rim[] = {"lig_zutar", NULL};
        mark_mesh_role(hsf, quiz_rim, 0, MP6_RT_CONST_RASTER_ONLY | MP6_RT_CONST_COLOR_LAYER);
    }
    /* The garden visitor's flower and wings are texture cutouts on
     * blended cards. Keep the opaque parts in the shadow silhouette. */
    if (file == 0x5e0012 || file == 0x5e0013) {
        static const char *const visitor_cards[] = {
            "fo", "fu", "ha_L", "ha_R", "wing_L1", "wing_L2", "wing_R1", "wing_R2", NULL
        };
        mark_mesh_role(hsf, visitor_cards, MP6_HSF_CUTOUT_CASTER, 0);
    }
    /* Dust 'til Dawn draws the furniture contacts over the floor and
     * rugs. Project onto that color, so a player walking through the
     * contact cannot repaint the bare rug. Only the night shades glow.
     * The fixture and wall bracket are separate meshes. */
    if (file == 0x5d0013 || file == 0x5d003b)
        mark_mesh_role(hsf, NULL, 0, MP6_RT_CONST_PROJECTOR_TINT);
    if (file == 0x5d0035) {
        static const char *const lit_shades[] = {"ranp_aaa", NULL};
        mark_mesh_role(hsf, lit_shades, 0, MP6_RT_CONST_RASTER_ONLY | MP6_RT_CONST_COLOR_LAYER);
    }
    /* Grazing rays hit the next facet of Astro Avenue's round planets.
     * The rings, satellites and launch pads are separate meshes. */
    if (file >= 0xc80003 && file <= 0xc80005) {
        static const char *const planets[] = {
            "earth", "saturn", "sphere14", "sphere10", "sphere11", "sphere13", NULL
        };
        mark_mesh_role(hsf, planets, 0, MP6_RT_CONST_SMOOTH_CONVEX);
    }
    if (file == 0xcd0000)
        mark_mesh_role(hsf, credits_globe, 0, MP6_RT_CONST_SMOOTH_CONVEX);
    /* The lanterns over Boo's door and the upstairs window add light
     * across the leaves and both roofs. Shade the original composite
     * so the thatch cannot cut a hard edge through the glow. */
    if (file == 0xd80018) {
        static const char *const canopy[] = {
            "y_ha1", "y_ha2", "y_ha3", "y_ha4", "th_yane", "th_yane_b", "2yane_a", "2yane_b", NULL
        };
        mark_mesh_role(hsf, canopy, 0, MP6_RT_CONST_BAKED_LIGHTING);
    }
    /* The Snowflake Lake shop shares its lit door material with each
     * wall mesh. Only the night set has lit panes and a lit lantern. */
    if (file == 0xde0005) {
        static const char *const windows[] = {"kabe_l", "kabe_r", "obj4", "obj6", "lump1", NULL};
        mark_mesh_role(hsf, windows, 0, MP6_RT_CONST_BAKED_LIGHTING);
    }
    /* Castaway Bay's four signal lenses are recessed in two pairs of
     * solid reflectors. The other lanterns share their glass mesh with
     * the metal frame, using a separate material for the lit panes. */
    if (file == 0xdf0003 || file == 0xe00003) {
        static const char *const lanterns[] = {"Lantern1", "Lantern2", "THLantern", NULL};
        mark_mesh_role(hsf, lanterns, 0, MP6_RT_CONST_BAKED_LIGHTING);
    }
    if (file == 0xdf0024 || file == 0xe00024) {
        static const char *const lenses[] = {"SEleye1", "SEleye2", NULL};
        mark_mesh_role(hsf, lenses, 0, MP6_RT_CONST_BAKED_LIGHTING);
    }
    /* Clockwork Castle packs the dial, lit windows and lamp panes
     * together with the opaque frames that surround them. */
    if (file == 0xe1001b || file == 0xe2001b) {
        static const char *const dial[] = {"cyl738", NULL};
        mark_mesh_role(hsf, dial, 0, MP6_RT_CONST_BAKED_LIGHTING);
    } else if (file == 0xe10001) {
        static const char *const sun_windows[] = {"sinden", "sinden_mado", NULL};
        mark_mesh_role(hsf, sun_windows, 0, MP6_RT_CONST_BAKED_LIGHTING);
    } else if (file == 0xe20001) {
        static const char *const night_windows[] = {
            "cube560", "cube578", "cube579", "cyl23", "cyl680", "cyl681",
            "cyl660", "cyl671", "cyl673", "cyl674", "sphere58", NULL
        };
        mark_mesh_role(hsf, night_windows, 0, MP6_RT_CONST_BAKED_LIGHTING);
    } else if (file == 0xe2000f) {
        static const char *const turret[] = {"cyl657", NULL};
        mark_mesh_role(hsf, turret, 0, MP6_RT_CONST_BAKED_LIGHTING);
    } else if (file == 0xe2000d) {
        static const char *const lamps[] = {"cube538", NULL};
        mark_mesh_role(hsf, lamps, 0, MP6_RT_CONST_BAKED_LIGHTING);
    }
    /* Catch You Letter uses fixed vertex colors for each lamp halo.
     * Add the light over the shaded plaza so letters keep their shadows
     * as they pass through it. Only the night globes are luminous. */
    if (file == 0x420007) {
        static const char *const halos[] = {"gaitou_hikari", NULL};
        static const char *const globes[] = {"gaitou_light", NULL};
        /* The two upper windows are translucent quads over the green wall.
         * Replacing the wall's color during lighting erases those quads.
         * Apply shadow visibility to the original composite instead. */
        static const char *const upper_house[] = {"ie03", NULL};
        mark_mesh_role(hsf, halos, MP6_HSF_STATIC_ADDITIVE, 0);
        mark_mesh_role(hsf, globes, 0, MP6_RT_CONST_RASTER_ONLY | MP6_RT_CONST_COLOR_LAYER);
        mark_mesh_role(hsf, upper_house, 0, MP6_RT_CONST_BAKED_LIGHTING);
    }
    /* Garden Grab's night set has glowing bulbs, lit panes and pools
     * of light inside the open doors. Keep the metal posts, frames,
     * doors and dark glass in the ray scene, as well as the unlit
     * daytime fittings. */
    if (file == 0x5e0001 || file == 0x5e0003) {
        static const char *const garden_lights[] = {
            "light_n2", "obj03_n_window", "obj04_n_window", "obj05_n_window", NULL
        };
        static const char *const house_lights[] = {
            "obj01_n_window1", "obj02_n_window", "obj01_n_inner", "obj02_n_inner", NULL
        };
        mark_mesh_role(hsf, file == 0x5e0001 ? garden_lights : house_lights, 0,
                       MP6_RT_CONST_RASTER_ONLY | MP6_RT_CONST_COLOR_LAYER);
    }
    /* Boo'd Off the Stage draws the ghost and its offset shadow separately.
     * Across the low stone dividers the traced projection can drop out
     * under a fading ghost. Use the same map as the adjoining field.
     * The stones still cast onto other surfaces. */
    if (file == 0x77001e)
        mark_mesh_role(hsf, NULL, 0, MP6_RT_CONST_NATIVE_PROJECTOR);
    /* Boo'd Off the Stage and Boonanza use glowing bulbs, tree silhouettes
     * with blinking eyes, leaf cards and light sprites in both the arena
     * and the results shot. The fence, posts and moving ghosts are separate. */
    if ((file >= 0x770008 && file <= 0x770013) ||
        (file >= 0x770016 && file <= 0x77001d) || file == 0x770021 ||
        (file >= 0x780008 && file <= 0x780013) ||
        (file >= 0x780019 && file <= 0x780020))
        mark_mesh_role(hsf, NULL, 0, MP6_RT_CONST_RASTER_ONLY | MP6_RT_CONST_COLOR_LAYER);
    /* The translucent playfield already projects the runners and ghosts.
     * Keep shadows from the fences on the solid ground underneath. */
    if (file == 0x780002 || file == 0x780018)
        mark_mesh_role(hsf, NULL, 0, MP6_RT_CONST_BAKED_LIGHTING);
    /* The two grass discs sit one unit above the pens. None of their
     * vertices exceeds 63/255 alpha, so the depth pass has no triangles
     * on which to reconstruct a ghost shadow. Project onto the discs
     * themselves and keep the solid decorations in the traced scene. */
    if (file == 0x780016)
        mark_mesh_role(hsf, NULL, 0, MP6_RT_CONST_NATIVE_PROJECTOR);
    /* Trick or Tree builds the forest from layered silhouettes. Even
     * the four moving trees and their blinking eyes are flat cutouts.
     * Keep the fog and sky in those layers without shading one card
     * with another. The bottom of the sky (bg_field) also supplies
     * depth below the courtyard. Keep that ground for the fence and
     * pad contacts beneath the translucent playfield. */
    if (file == 0x790001) {
        static const char *const upper_sky[] = {"bg_field2", NULL};
        mark_mesh_role(hsf, upper_sky, 0, MP6_RT_CONST_RASTER_ONLY | MP6_RT_CONST_COLOR_LAYER);
    }
    if (file == 0x790002 || file == 0x790003 ||
        (file >= 0x79000c && file <= 0x790024))
        mark_mesh_role(hsf, NULL, 0, MP6_RT_CONST_RASTER_ONLY | MP6_RT_CONST_COLOR_LAYER);
    /* Retain the original filtered rim under a departing foot. The ray
     * composite replaces the covered part using an unshadowed material. */
    if (file == 0x79000a) {
        static const char *const pads[] = {"dai_A", "dai_B", "dai_C", "dai_D", NULL};
        mark_mesh_role(hsf, pads, 0, MP6_RT_CONST_CAPTURE_INPUT);
    }
    /* The fly-through's five painted tunnel pieces form one enclosure.
     * Tracing the external key light against them projects their seams
     * down the empty tunnel. Keep AO and the guide's projected shadow. */
    if (file == 0xa00000) {
        static const char *const tunnel[] = {
            "grid537", "grid609", "grid610", "grid611", "grid612", NULL
        };
        mark_mesh_role(hsf, tunnel, 0, MP6_RT_CONST_AO_ONLY);
    }
    /* Resolve each side of a joint with the same filtered shadow. The
     * course enables the projector on whole models including their roofs.
     * Only the walkable meshes and rocks under the jump need its edge.
     * These are archive IDs. Two bridge sections reuse the same model. */
    if (file >= 0xa00001 && file <= 0xa00011) {
        static const char *const landing[] = {
            "grid267", "grid274", "grid275", "grid276", "grid277", "grid278",
            "grid279", "grid280", "grid281", "grid282", "grid283",
            "sphere52", "sphere54", "sphere55", "sphere56", "sphere57", "sphere58",
            "sphere59", "sphere60", "sphere61", "sphere62", "sphere63", NULL
        };
        static const char *const cliff[] = {
            "grid312", "grid314", "grid315", "grid317", "grid318",
            "grid319", "grid320", "grid321", "grid322", "grid324", NULL
        };
        static const char *const passage[] = {
            "grid352", "grid354", "grid355", "grid356", "grid357",
            "grid358", "grid359", "grid360", "grid361", "grid369", NULL
        };
        static const char *const lava_stones[] = {
            "grid312", "grid314", "grid324", "cyl90", "cyl91", "cyl92",
            "cyl93", "cyl94", NULL
        };
        static const char *const bridge[] = {"grid312", "grid314", "cyl175", NULL};
        /* Both moving spans use these log sides. The circular end
         * caps, bindings and uprights are outside the walking surface. */
        static const char *const logs[] = {
            "cyl29", "cyl40", "cyl96", "cyl98", "cyl100", "cyl102", NULL
        };
        static const char *const islands[] = {
            "grid314", "cyl155", "cyl156", "cyl157", "cyl158", "cyl159",
            "cyl160", "cyl161", "cyl162", "cyl163", "cyl164", NULL
        };
        /* The three steps at the castle gate are separate from the
         * landing. A jumping player's shadow crosses all three. */
        static const char *const lower_walk[] = {
            "grid314", "grid441", "cube475", "cube476", "cube479", "cube480",
            "cube481", "bmerge45", "bmerge46", NULL
        };
        static const char *const drawbridge[] = {"cube390", NULL};
        static const char *const upper_bridge[] = {"cube427", NULL};
        static const char *const upper_walk[] = {
            "grid441", "cube368", "cube378", "cube421", "cube428",
            "cube440", "cube448", "cube476", NULL
        };
        static const char *const rainbow_entry[] = {"cube457", "cube470", NULL};
        static const char *const moon[] = {
            "cube357", "cube358", "cube359", "cube360", "cube361", "cube362",
            "cube363", "cube364", "cube365", "cube482", "grid526", NULL
        };
        static const char *const star_base[] = {"cube355", NULL};
        static const MeshAssetRole path[] = {
            {0xa00001, landing}, {0xa00002, cliff}, {0xa00003, passage},
            {0xa00004, lava_stones}, {0xa00005, bridge}, {0xa00006, logs},
            {0xa00007, islands}, {0xa00009, lower_walk},
            {0xa0000b, drawbridge}, {0xa0000d, upper_bridge},
            {0xa0000e, upper_walk},
            {0xa0000f, rainbow_entry}, {0xa00010, moon}, {0xa00011, star_base},
        };
        mark_mesh_asset_role(hsf, file, path, sizeof(path) / sizeof(path[0]),
                             0, MP6_RT_CONST_CAPTURE_INPUT);
    }
    /* Mount Duel binds the sand and seven podium tops by name.
     * Keep the filtered edge as a player moves to another tier or
     * drops to the ground. The stars and cave walls are separate. */
    if (file == 0xa10000) {
        static const char *const stage[] = {
            "grid248", "grid214", "bmerge14", "bmerge38",
            "bmerge22", "bmerge35", "bmerge24", NULL
        };
        mark_mesh_role(hsf, stage, 0, MP6_RT_CONST_CAPTURE_INPUT);
    } else if (file == 0xa10003 || file == 0xa10004) {
        static const char *const left[] = {"bmerge36", NULL};
        static const char *const right[] = {"bmerge37", NULL};
        mark_mesh_role(hsf, file == 0xa10003 ? left : right, 0, MP6_RT_CONST_CAPTURE_INPUT);
    }
    /* Endurance Alley's animated lava and the fade above it are
     * luminous. A cast shadow would stop at the last authored tile.
     * The separate stepping stones still receive the moving shadows. */
    if (file == 0xa00012) {
        static const char *const lava[] = {"grid371", "grid373", NULL};
        mark_mesh_role(hsf, lava, 0, MP6_RT_CONST_RASTER_ONLY | MP6_RT_CONST_COLOR_LAYER);
    }
    /* Burnstile draws animated strips of glowing lava around the
     * platforms and cave. They light the seam without shading the rock.
     * The actual lava surface still receives the sweeping bar shadow. */
    if (file == 0x7f000b) {
        static const char *const lava_edge[] = {"nami", NULL};
        mark_mesh_role(hsf, lava_edge, 0, MP6_RT_CONST_RASTER_ONLY | MP6_RT_CONST_COLOR_LAYER);
    }
    /* Some routes use thin painted overlays. Match by archive and mesh so
     * the raised direction signs and the underlying course stay solid. */
    static const char *const checkpoint[] = {"checkpoint", "checkpoint_flash", NULL};
    static const char *const start_line[] = {"start", "cyl26", NULL};
    static const char *const start_line_night[] = {"start", "circle", NULL};
    /* Insectiride places these markings two units above the track.
     * The elevated arrow board and starting lights are separate. */
    static const char *const lane_arrows[] = {"start_lump2", NULL};
    static const char *const lane_arrows_night[] = {"start_rump2_N", NULL};
    static const char *const finish_line[] = {"goal", NULL};
    static const char *const finish_line_night[] = {"goal_N", NULL};
    static const char *const court[] = {"mark", NULL};
    /* T Minus Five positions the players from tiny height markers.
     * The two deck markings and the stars on the pads and rocket skin
     * receive shadows without casting them onto the surfaces below. */
    if (file == 0x750004) {
        static const char *const heights[] = {"1P-height", "2P-height", "gole-height", NULL};
        mark_mesh_role(hsf, heights, 0, MP6_RT_CONST_RASTER_ONLY);
    }
    static const char *const launch_markings[] = {"back6-01", "back6-02", "back7-01", "back7-02", NULL};
    static const char *const rocket_star[] = {"back8", NULL};
    /* Banana Shake lays flat mats on the beach beneath the parasols. */
    static const char *const beach_mats[] = {"matl1", "matr", NULL};
    /* Tally Me Banana, Banana Shake and Pier Factor attach items to
     * the host with helper meshes. The items have their own geometry. */
    if (file == 0x850004 || file == 0x860004 || file == 0x870003) {
        static const char *const hooks[] = {
            "itemhook-fl", "itemhook-fr", "itemhook-l", "itemhook-r", "itemhook-waist", NULL
        };
        mark_mesh_role(hsf, hooks, 0, MP6_RT_CONST_RASTER_ONLY);
    }
    /* The fork arrows use two flat meshes, a bright face just above a
     * darker outline. Some archives spell the upper mesh "bumki". The
     * raised signs on the same boards use separate models and materials.
     * The dirt path is painted just above the grass. Its edge should
     * receive player shadows without casting a line on the ground. */
    static const char *const treetop_markings[] = {
        "start",
        "c_ya_sita4", "c_ya_sita5", "c_ya_sita6", "C_ya_sita4", "C_ya_sita5", "C_ya_sita6",
        "t_bunki_sita", "t_bunki_sita1", "t_bunki_sita2", "t_bunki_ue", "t_bunki_ue1", "t_bunki_ue2", NULL
    };
    /* The tree swaps between five face models during the tickle event.
     * Its eye textures otherwise project another pair onto its cheeks.
     * The small flying birds also have flat eye patches. */
    static const char *const treetop_eyes[] = {
        "l_eye", "r_eye", "r_eye15", "l_eye2", "r_eye2", "r_eye16", "r_eye8", "r_eye9", NULL
    };
    static const char *const bird_eyes[] = {"eye_l_b", "eye_r_b", NULL};
    /* Flower patches painted over the meadow below the treetop.
     * Their rectangular edges are visible from the slide and springs. */
    static const char *const treetop_flowers[] = {"grid435", "grid437", NULL};
    static const char *const board_arrows[] = {
        "yaji00", "yaji01", "yaji02", "yaji03", "yaji06", "yaji07", "yaji8", "yaji9",
        "bunki_r_sita15", "bunki_r_sita18", "bunki_r_sita21", "bunki_r_sita22",
        "bumki_r_ue15", "bumki_r_ue18", "bumki_r_ue21", "bumki_r_ue22", NULL
    };
    /* Apply the snowball projection over the final snow color. Replacing
     * that color with the dome material erases the coins' landing marks. */
    if (file == 0xde0014)
        mark_mesh_role(hsf, NULL, 0, MP6_RT_CONST_PROJECTOR_TINT);
    /* Snow is painted just above the ice. The separate daytime rink uses
     * the same alpha texture for its rim. Its nighttime replacement is a
     * solid dome and keeps its casting role. */
    static const char *const rink_snow[] = {"y_sasane_a", NULL};
    /* Snowflake Lake paints the snowmen's eyes and both squirrels'
     * faces on flat cards. The raised carrot and ears remain solid. */
    static const char *const snowman_eyes[] = {"grid8", "grid9", "grid10", "grid11", NULL};
    static const char *const squirrel_faces[] = {"me_l", "me_r", "hana", "me_la", "me_ra", "hanaa", NULL};
    static const char *const lake_markings[] = {
        "y_kasane_b", "y_kasane_c",
        "yaj_a1", "yaj_a2", "yaj_b1", "yaj_b2", "yaj_b3", "yaj_b4", "yaj_c1", "yaj_c2",
        "yaj_c3", "yaj_c4", "yaj_d1", "yaj_e1", NULL
    };
    /* Castaway Bay paints the path and campfire clearing just above the
     * grass. Let the logs and actors shade them without tracing the rims. */
    static const char *const bay_ground[] = {"Jtrack", "takibig", NULL};
    static const char *const castle_arrows[] = {
        "C_ya_sita5", "C_ya_sita6", "C_ya_sita12", "C_ya_sita14", "C_ya_sita15", "C_ya_sita16", "C_ya_sita17",
        "c_ya_sita5", "c_ya_sita6", "c_ya_sita12", "c_ya_sita15", "c_ya_sita16", "c_ya_sita17", "c_ya_sita18",
        "bumki_r_ue7", "bumki_r_ue9", "bumki_r_ue10", "bumki_r_ue11",
        "bunki_r_sita7", "bunki_r_sita9", "bunki_r_sita10", "bunki_r_sita11",
        "t_bunki_sita1", "t_bunki_sita2", "t_bunki_sita3", "t_bunki_ue1", "t_bunki_ue2", "t_bunki_ue3",
        "Y_bunki_sita1", "Y_bunki_sita2", "Y_bunki_ue1", "Y_bunki_ue2", NULL
    };
    static const char *const tutorial_arrows[] = {
        "shop_yaji", "bumki_r_ue8", "bunki_r_sita8", "bunki", "C_ya_sita17", NULL
    };
    /* Free Play slides reflected streaks across the bus windows.
     * Keep the driver lit through the glass without striping his face. */
    static const char *const bus_glints[] = {"grid221", NULL};
    /* The hint screen and the flat mem_fuchi borders in the memory
     * and comparison sets lie on top of the stage artwork. */
    static const char *const quiz_screen[] = {"obj1", NULL};
    static const char *const memory_edge[] = {"grid3", NULL};
    static const char *const comparison_edge[] = {"grid1", NULL};
    /* The five painted backdrops in the character quiz meet a separate
     * shadow receiver (cube1). Let the cutouts and guests project onto
     * the set without projecting the stage artwork onto itself. */
    static const char *const quiz_scenery[] = {"kabe", "obj1", NULL};
    /* The idea bulb, rays and speech balloon float above the storybook
     * illustration. Keep the luminous Star's own shading without
     * projecting a dark wedge across the balloon or the book spine. */
    if (file == 0xd50019 || file == 0xd5001a)
        mark_mesh_role(hsf, NULL, 0, MP6_RT_CONST_RASTER_ONLY | MP6_RT_CONST_COLOR_LAYER);
    static const char *const opening_star[] = {"pstar", NULL};
    /* Star Sprint's checkered stripes sit just above the road. Keep the
     * runners' shadows on the paint without outlining it on the road.
     * The three courses use different names for their finish stripe. */
    static const char *const sprint_meadow[] = {"startline", "startline1", NULL};
    static const char *const sprint_woods[] = {"startline", "goalline", NULL};
    static const char *const sprint_lava[] = {"startline", "goallline", NULL};
    /* Each moving ledge in Thirsty Gulch carries a painted event space.
     * Keep its surface lit with the rock, including during the jump. */
    static const char *const gulch_left[] = {"question1", NULL};
    static const char *const gulch_upper[] = {"question2", NULL};
    static const MeshAssetRole paint[] = {
        {0x410019, start_line}, {0x410029, start_line_night},
        {0x6a0000, finish_line}, {0x6a0001, finish_line_night},
        {0x6a0008, lane_arrows}, {0x6a0009, lane_arrows_night},
        {0x6f0002, checkpoint}, {0x750003, rocket_star}, {0x750004, launch_markings},
        {0x860013, beach_mats}, {0x8d000e, court},
        {0x9f000f, bus_glints},
        {0xa40033, quiz_screen}, {0xa4004a, memory_edge},
        {0xa4004b, quiz_screen}, {0xa40059, comparison_edge},
        {0xa60015, quiz_scenery}, {0xa60016, quiz_scenery}, {0xa60017, quiz_scenery},
        {0xa60018, quiz_scenery}, {0xa60019, quiz_scenery},
        {0xa70015, sprint_meadow}, {0xa7002d, sprint_woods}, {0xa7004c, sprint_lava},
        {0xc70003, gulch_left}, {0xc70004, gulch_upper},
        {0xd5001c, opening_star},
        {0xd70004, treetop_markings}, {0xd80004, treetop_markings},
        {0xd70006, treetop_flowers}, {0xd80006, treetop_flowers},
        {0xd70014, bird_eyes}, {0xd80014, bird_eyes},
        {0xd7002b, treetop_eyes}, {0xd8002b, treetop_eyes},
        {0xd7002c, treetop_eyes}, {0xd8002c, treetop_eyes},
        {0xd7002d, treetop_eyes}, {0xd8002d, treetop_eyes},
        {0xd7002e, treetop_eyes}, {0xd8002e, treetop_eyes},
        {0xd7002f, treetop_eyes}, {0xd8002f, treetop_eyes},
        {0xdb0001, board_arrows}, {0xdc0001, board_arrows},
        {0xdd0003, lake_markings}, {0xde0003, lake_markings}, {0xdd0014, rink_snow},
        {0xdd0009, snowman_eyes}, {0xde0009, snowman_eyes},
        {0xdd000a, squirrel_faces}, {0xde000a, squirrel_faces},
        {0xdf0003, bay_ground}, {0xe00003, bay_ground},
        {0xe10001, castle_arrows}, {0xe20001, castle_arrows},
        {0xe30001, tutorial_arrows}, {0xe40001, tutorial_arrows},
    };
    mark_mesh_asset_role(hsf, file, paint, sizeof(paint) / sizeof(paint[0]),
                         0, MP6_RT_CONST_RECEIVER_ONLY);
    /* Light Breeze lights each village as its team charges the lighthouse.
     * The window colors and their glow sit over the house texture. An
     * opaque window can otherwise cast a strip across the wall. */
    const int village = file == 0x620003 || file == 0x620004;
    for (int i = 0; i < hsf->objectNum; ++i) {
        HSF_OBJECT *object = &hsf->object[i];
        HSF_CONSTDATA *cd = object->constData;
        if (object->type != HSF_OBJ_MESH || !cd) continue;
        if ((village && object->name && !strncmp(object->name, "windowlight", 11)) ||
            attachment_marker(hsf, object, file))
            cd->attr |= MP6_RT_CONST_RASTER_ONLY;
    }
#endif
}

#if defined(_WIN32) && !defined(MP6_HEADLESS_BUILD)

enum {
    MAX_TRIANGLES = 350000,
    MAX_CASTERS = 16384,
    MAX_BITMAPS = 2048,
    MAX_BITMAP_SCAN = 16 * 1024 * 1024,
    MAX_BITMAP_AGE = 120,
    MAX_DECODED_MASK_BYTES = 2 * 1024 * 1024,
    SCENE_SPARES = 4,
    POSE_SPARE_BYTES = 12 * 1024 * 1024,
    CAPTURE_SPARE_BYTES = 16 * 1024 * 1024,
    LARGE_SPARE_BYTES = 40 * 1024 * 1024,
    BITMAP_OPACITY_UNCHECKED = -2,
    BITMAP_OPACITY_UNKNOWN = -1,
    REPLAY_UNTRACKED = 0,
    REPLAY_TRACKED,
    REPLAY_ALLOC_FAILED,
    REPLAY_DISABLED,
    DRAW_DIRECT_NBT = 1 << 1,
    MODEL_NEAREST_TEXTURE = 1 << 6,
    MODEL_LOCAL_LIGHTS = 1 << 12,
    LIGHT_STATIC = 1 << 15,
};

typedef struct SurfaceAtlas {
    atomic_uint refs;
    Mp6RtOpacityMask *masks;
    Mp6RtMaskedTriangle *sealed_masks;
    uint8_t *texels;
    size_t mask_capacity;
    size_t texel_capacity;
    mp6rt_diffuse_block *diffuse;
    size_t diffuse_capacity;
} SurfaceAtlas;

#include "mp6_hsf_bitmap.h"

typedef struct BitmapAlpha {
    unsigned maximum;
    int binary;
} BitmapAlpha;

typedef struct MaskSource {
    MaskBitmap bitmap;
    uint64_t asset_epoch;
    uint32_t generation;
    BitmapAlpha alpha;
} MaskSource;

/* Positions and packed normals have already been copied from the certified
 * asset. Worker jobs never refer to live HSF or draw objects. */
typedef struct {
    HuVecF position[3];
    uint16_t position_index[3], normal_index[3], st_index[3];
    int8_t normal[3][3];
    uint8_t valid_normal;
} RigidTriangle;

typedef struct {
    Mtx view, normal;
    Mp6RtReceiver receiver;
    size_t source, destination, count;
    int capture_replay;
} RigidBatch;

enum { RIGID_TEMPLATE_SLOTS = 1024, MAX_RIGID_TEMPLATE_TRIANGLES = 32768, RIGID_BATCHES_PER_JOB = 12 };
typedef struct {
    const HSF_FACE *faces;
    const HuVecF *positions;
    const void *normals;
    unsigned face_count, position_count, normal_count, max_color_index;
    size_t first, count;
    int built;
} RigidTemplate;
/* The certifying producer advances this epoch before asset memory can be
 * reused. Sealed scenes contain only the expanded rows. The game thread
 * owns the local templates and joins all readers before another capture. */
static RigidTemplate rigid_templates[RIGID_TEMPLATE_SLOTS];
static uint64_t rigid_owner;
static RigidTriangle *rigid_triangles;
static size_t rigid_triangle_count, rigid_triangle_capacity;

typedef struct Scene {
    Mp6RtSceneSnapshot snapshot;
    Mp6RtWritableGeometry geometry;
    Mp6RtReplayTriangle *replay_triangles;
    Mp6RtCaster *casters;
    atomic_uint refs;
    size_t triangle_capacity;
    size_t replay_capacity;
    size_t caster_capacity;
    size_t masked_capacity;
    size_t mask_source_capacity;
    SurfaceAtlas *surface_atlas;
    MaskSource *mask_sources;
    int replay_capture;
    int pose;
    int partial_reservation;
    RigidBatch *rigid_batches;
    size_t rigid_batch_count, rigid_batch_capacity;
} Scene;

typedef struct ShadowOnlyGeometry {
    Scene scene;
    int failed;
    int replaced_caster;
    int landing_targets;
    int later_layer;
} ShadowOnlyGeometry;

typedef struct BitmapOpacity {
    MaskBitmap bitmap;
    uint64_t asset_epoch;
    uint64_t content; /* hash of the texels and palette the class was read from, or 0 */
    unsigned epoch;
    int opaque;
    int has_alpha;
    uint32_t diffuse; /* Linear average, populated bit and texture variation bit. */
    unsigned diffuse_epoch;
    uint32_t diffuse_first;
    BitmapAlpha alpha;
    uint8_t *mask; /* Base tiles, optional palette, then row-major alpha bytes. */
    unsigned mask_bytes, mask_used;
} BitmapOpacity;


static Scene *capture;
/* The projector traversal precedes every viewer camera. Retain casters
 * unavailable in the receiving view until the end of this Hu3DExec. */
static ShadowOnlyGeometry shadow_only_geometry[HU3D_CAM_MAX];
static ShadowOnlyGeometry *shadow_only_capture;
static int retain_layer_casters;
static int split_projector_overlay = -1;
static int shadow_only_replace_geometry;
static const ShadowOnlyGeometry *shadow_only_for_camera;
/* The CPU and render worker release all four split-screen camera snapshots in
 * a burst. Captured streams and replay poses own different storage; each
 * pool can retain a camera set within the same independent byte limit. */
typedef struct ScenePool {
    _Atomic(Scene *) slots[SCENE_SPARES];
    atomic_size_t bytes;
} ScenePool;
static ScenePool capture_pool, pose_pool;
static Scene scene_storage_closed;
static int scene_storage_active;
static int capturing;
static int capture_camera;
static int capture_failed;
static size_t previous_triangle_count[HU3D_CAM_MAX];
static unsigned light_mask;
static HU3D_LIGHT light_inputs[MP6_RT_MAX_LIGHTS];
static HU3D_LIGHT diffuse_lights[MP6_RT_MAX_LIGHTS];
static unsigned diffuse_light_count;
static Mtx reference_view;
static BitmapOpacity bitmap_cache[MAX_BITMAPS];
/* Kept separate so opacity-only runs never touch the color tile pages. */
static mp6rt_diffuse_block diffuse_tiles[MAX_BITMAPS][MP6RT_DIFFUSE_TILE_BLOCKS];
static unsigned bitmap_epoch;
static size_t bitmap_scan_budget, decoded_mask_bytes;

static void drop_decoded_mask(BitmapOpacity *entry)
{
    decoded_mask_bytes -= entry->mask_bytes;
    free(entry->mask);
    entry->mask = NULL;
    entry->mask_bytes = 0;
}
extern long mp6_tick_count;


static size_t scene_buffer_bytes(const Scene *scene)
{
    return scene->triangle_capacity * (sizeof(Mp6RtTriangle) + sizeof(Mp6RtReceiver)) +
        scene->masked_capacity * sizeof(Mp6RtMaskedTriangle) +
        scene->replay_capacity * sizeof(Mp6RtReplayTriangle) + scene->caster_capacity * sizeof(Mp6RtCaster) +
        scene->rigid_batch_capacity * sizeof(RigidBatch);
}

static Scene *exchange_scene_spare(ScenePool *pool, unsigned slot, Scene *replacement)
{
    Scene *scene = atomic_exchange_explicit(&pool->slots[slot], replacement, memory_order_acq_rel);
    if (!scene || scene == &scene_storage_closed) return NULL;
    atomic_fetch_sub_explicit(&pool->bytes, scene_buffer_bytes(scene), memory_order_relaxed);
    return scene;
}

static Scene *take_scene_spare(ScenePool *pool)
{
    for (unsigned slot = SCENE_SPARES; slot-- > 0;) {
        if (!atomic_load_explicit(&pool->slots[slot], memory_order_relaxed)) continue;
        Scene *scene = exchange_scene_spare(pool, slot, NULL);
        if (scene) return scene;
    }
    return NULL;
}

/* A screen guide is drawn on camera 2 after the board has been
 * composited. Its UI marker excludes the host standing on the board. */
static int board_guide_visible(void)
{
    for (int i = 0; i < HU3D_MODEL_MAX; ++i) {
        const HU3D_MODEL *model = &Hu3DData[i];
        if (model->hsf && model->layerNo == 3 && model->cameraBit == (1u << 2) &&
            !(model->attr & HU3D_ATTR_DISPOFF) && mp6_rt_scene_ui_model(model)) return 1;
    }
    return 0;
}

static Scene *new_scene(int camera, int pose)
{
    Scene *scene = take_scene_spare(pose ? &pose_pool : &capture_pool);
    if (scene) {
        atomic_store_explicit(&scene->refs, 1, memory_order_relaxed);
    } else {
        scene = calloc(1, sizeof(*scene));
        if (!scene) return NULL;
        atomic_init(&scene->refs, 1);
    }
    scene->snapshot = (Mp6RtSceneSnapshot){
        .triangles = scene->geometry.triangles,
        .receivers = scene->geometry.receivers,
        .casters = scene->casters,
        .camera = camera,
        .raised_board_spaces = omcurovl == DLL_w02dll || omcurovl == DLL_s03dll,
        .preserve_additive_light = omcurovl == DLL_mgmtournamentdll || omcurovl == DLL_mgmrenshodll,
        .white_highlights = omcurovl == DLL_w02dll || omcurovl == DLL_m645dll,
        .pad_glow = omcurovl == DLL_m658dll,
        .impact_flash = omcurovl == DLL_m606dll,
        .separate_lighting = omcurovl == DLL_w02dll && !pose && board_guide_visible(),
        /* Preserve the separate sample colors beneath the mode selection
         * text window and the late effects in Snow Brawl and O-Zone. */
        .preserve_sample_colors = (omcurovl == DLL_mdseldll || omcurovl == DLL_m626dll ||
                                   omcurovl == DLL_m654dll) &&
                                  mp6_ao_scene_active(),
    };
    scene->replay_capture = REPLAY_UNTRACKED;
    scene->rigid_batch_count = 0;
    scene->pose = pose;
    scene_storage_active = 1;
    return scene;
}

void mp6_rt_scene_retain(const Mp6RtSceneSnapshot *snapshot)
{
    if (snapshot) atomic_fetch_add_explicit(&((Scene *)snapshot)->refs, 1, memory_order_relaxed);
}

static void release_surface_atlas(Scene *scene)
{
    SurfaceAtlas *atlas = scene->surface_atlas;
    scene->surface_atlas = NULL;
    if (atlas && atomic_fetch_sub_explicit(&atlas->refs, 1, memory_order_acq_rel) == 1) {
        /* Recover the capture's allocation for the pool if every pose has
         * finished. A pose can outlive the capture and release it instead. */
        if (atlas->sealed_masks && !scene->pose)
            scene->geometry.masked_triangles = atlas->sealed_masks;
        else
            free(atlas->sealed_masks);
        free(atlas->masks);
        free(atlas->texels);
        free(atlas->diffuse);
        free(atlas);
    }
}

static void free_scene_storage(Scene *scene)
{
    free(scene->geometry.triangles);
    free(scene->geometry.receivers);
    free(scene->geometry.masked_triangles);
    free(scene->replay_triangles);
    free(scene->casters);
    free(scene->rigid_batches);
    free(scene);
}

static int keep_scene_spare(Scene *scene)
{
    const size_t bytes = scene_buffer_bytes(scene);
    /* A dense view can outgrow the split-screen spare budget. Reuse one
     * such buffer while the scene still needs its backing storage. Drop it
     * when a smaller scene takes its place. */
    /* Captures also own local triangle inputs for replay. Keep room for all
     * four cameras when the worker returns their snapshots together. */
    const size_t budget = scene->pose ? POSE_SPARE_BYTES : CAPTURE_SPARE_BYTES;
    const int large = bytes > budget;
    if (scene->partial_reservation || bytes > LARGE_SPARE_BYTES ||
        (large && scene->snapshot.triangle_count < scene->triangle_capacity / 2)) return 0;
    ScenePool *pool = scene->pose ? &pose_pool : &capture_pool;
    /* Reserve before publishing. The consumer releases the reservation when
     * it removes the buffer, including when teardown closes a slot. */
    const size_t used = atomic_fetch_add_explicit(&pool->bytes, bytes, memory_order_relaxed);
    if (large ? used == 0 : used <= budget - bytes) {
        for (unsigned slot = 0; slot < SCENE_SPARES; ++slot) {
            Scene *empty = NULL;
            if (atomic_compare_exchange_strong_explicit(&pool->slots[slot], &empty, scene,
                                                        memory_order_release, memory_order_relaxed)) return 1;
        }
    }
    atomic_fetch_sub_explicit(&pool->bytes, bytes, memory_order_relaxed);
    return 0;
}

void mp6_rt_scene_release(const Mp6RtSceneSnapshot *snapshot)
{
    if (!snapshot) return;
    Scene *scene = (Scene *)snapshot;
    if (atomic_fetch_sub_explicit(&scene->refs, 1, memory_order_acq_rel) != 1) return;
    free(scene->mask_sources);
    scene->mask_sources = NULL;
    scene->mask_source_capacity = 0;
    release_surface_atlas(scene);
    if (!scene->geometry.masked_triangles) scene->masked_capacity = 0;
    if (!keep_scene_spare(scene)) free_scene_storage(scene);
}

static int normalize(float xyz[3])
{
    const float length = sqrtf(xyz[0]*xyz[0] + xyz[1]*xyz[1] + xyz[2]*xyz[2]);
    if (!(length > 0) || !isfinite(length)) return 0;
    for (unsigned axis = 0; axis < 3; ++axis) xyz[axis] /= length;
    return 1;
}

static size_t next_capacity(size_t capacity, size_t limit)
{
    const size_t grown = capacity + capacity / 2 + 256;
    return grown < limit ? grown : limit;
}

static int reserve_triangles(Scene *scene, size_t count)
{
    if (count > MAX_TRIANGLES) return 0;
    size_t capacity = scene->triangle_capacity;
    if (count <= capacity) return 1;
    capacity = next_capacity(capacity, MAX_TRIANGLES);
    /* Capture can forecast from the preceding tick and a replay knows its
     * size exactly. Leave room for small changes without rounding an entire
     * camera up through several geometric growth steps. */
    if (capacity < count) {
        capacity = (count + 1023) & ~(size_t)1023;
        if (capacity > MAX_TRIANGLES) capacity = MAX_TRIANGLES;
    }
    Mp6RtTriangle *triangles = realloc(scene->geometry.triangles, capacity * sizeof(*triangles));
    if (!triangles) return 0;
    scene->geometry.triangles = triangles;
    scene->snapshot.triangles = triangles;
    Mp6RtReceiver *receivers = realloc(scene->geometry.receivers, capacity * sizeof(*receivers));
    scene->partial_reservation = receivers == NULL;
    if (!receivers) return 0;
    scene->geometry.receivers = receivers;
    scene->snapshot.receivers = receivers;
    scene->triangle_capacity = capacity;
    return 1;
}

static int reserve_masked_triangles(Scene *scene)
{
    const size_t capacity = scene->triangle_capacity;
    if (capacity > scene->masked_capacity) {
        Mp6RtMaskedTriangle *storage = realloc(scene->geometry.masked_triangles, capacity * sizeof(*storage));
        if (!storage) return 0;
        scene->geometry.masked_triangles = storage;
        scene->masked_capacity = capacity;
    }
    /* Only faces preceding the first cutout need backfilling. Every later
     * triangle writes its own mask entry as it is emitted. */
    if (!scene->snapshot.masked_triangles) {
        for (size_t i = 0; i < scene->snapshot.triangle_count; ++i)
            scene->geometry.masked_triangles[i] = (Mp6RtMaskedTriangle){.maskIndex = MP6_RT_OPAQUE_MASK};
    }
    scene->snapshot.masked_triangles = scene->geometry.masked_triangles;
    return 1;
}

static void reserve_replay_triangles(Scene *scene, size_t count)
{
    if (scene->replay_capture != REPLAY_TRACKED) return;
    if (count > scene->replay_capacity) {
        const size_t capacity = scene->triangle_capacity;
        Mp6RtReplayTriangle *storage = realloc(scene->replay_triangles, capacity * sizeof(*storage));
        if (!storage) {
            scene->snapshot.replay_triangles = NULL;
            scene->replay_capture = REPLAY_ALLOC_FAILED;
            return;
        }
        scene->replay_triangles = storage;
        scene->replay_capacity = capacity;
    }
    if (!scene->snapshot.replay_triangles)
        memset(scene->replay_triangles, 0, (count - 1) * sizeof(*scene->replay_triangles));
    scene->snapshot.replay_triangles = scene->replay_triangles;
}

static int reserve_casters(Scene *scene, size_t count)
{
    if (count > MAX_CASTERS) return 0;
    size_t capacity = scene->caster_capacity;
    if (count <= capacity) return 1;
    while (capacity < count) capacity = next_capacity(capacity, MAX_CASTERS);
    Mp6RtCaster *storage = realloc(scene->casters, capacity * sizeof(*storage));
    if (!storage) return 0;
    scene->casters = storage;
    scene->snapshot.casters = storage;
    scene->caster_capacity = capacity;
    return 1;
}

Mp6RtSceneSnapshot *mp6_rt_scene_alloc_pose(const Mp6RtSceneSnapshot *source,
                                           Mp6RtWritableGeometry *geometry, int share_masks)
{
    *geometry = (Mp6RtWritableGeometry){0};
    if (!source) return NULL;
    Scene *copy = new_scene(source->camera, 1);
    if (!copy) return NULL;
    if (!reserve_triangles(copy, source->triangle_count) || !reserve_casters(copy, source->caster_count)) {
        mp6_rt_scene_release(&copy->snapshot);
        return NULL;
    }
    Mp6RtSceneSnapshot *destination = &copy->snapshot;
    if (source->caster_count) {
        memcpy(copy->casters, source->casters, source->caster_count * sizeof(Mp6RtCaster));
    }
    if (source->masked_triangles || source->diffuse_block_count) {
        copy->surface_atlas = ((const Scene *)source)->surface_atlas;
        atomic_fetch_add_explicit(&copy->surface_atlas->refs, 1, memory_order_relaxed);
        destination->opacity_masks = source->opacity_masks;
        destination->opacity_texels = source->opacity_texels;
        destination->opacity_mask_count = source->opacity_mask_count;
        destination->opacity_texel_count = source->opacity_texel_count;
        destination->diffuse_blocks = source->diffuse_blocks;
        destination->diffuse_block_count = source->diffuse_block_count;
    }
    if (source->masked_triangles) {
        /* A second-generation pose may have its own rewritten UVs. Only
         * the original sealed array is backed by this atlas reference. */
        if (share_masks && source->masked_triangles == copy->surface_atlas->sealed_masks) {
            destination->masked_triangles = source->masked_triangles;
        } else if (!reserve_masked_triangles(copy)) {
            mp6_rt_scene_release(destination);
            return NULL;
        }
    }
    destination->triangle_count = source->triangle_count;
    destination->caster_count = source->caster_count;
    destination->light_count = source->light_count;
    memcpy(destination->lights, source->lights, sizeof(destination->lights));
    memcpy(destination->shadow_tint, source->shadow_tint, sizeof(destination->shadow_tint));
    memcpy(destination->authored_shadow_position, source->authored_shadow_position,
           sizeof(destination->authored_shadow_position));
    memcpy(destination->authored_shadow_frustum, source->authored_shadow_frustum,
           sizeof(destination->authored_shadow_frustum));
    memcpy(destination->authored_shadow_axes, source->authored_shadow_axes,
           sizeof(destination->authored_shadow_axes));
    destination->authored_shadow_aim_distance = source->authored_shadow_aim_distance;
    destination->global_illumination = source->global_illumination;
    destination->has_shadow_only_receivers = source->has_shadow_only_receivers;
    destination->has_authored_shadow_receivers = source->has_authored_shadow_receivers;
    destination->raised_board_spaces = source->raised_board_spaces;
    destination->preserve_additive_light = source->preserve_additive_light;
    destination->preserve_sample_colors = source->preserve_sample_colors;
    destination->white_highlights = source->white_highlights;
    destination->pad_glow = source->pad_glow;
    destination->impact_flash = source->impact_flash;
    destination->separate_lighting = source->separate_lighting;
    destination->character_layer = source->character_layer;
    *geometry = copy->geometry;
    if (destination->masked_triangles != geometry->masked_triangles) geometry->masked_triangles = NULL;
    return destination;
}

void mp6_rt_scene_copy_range(const Mp6RtSceneSnapshot *source,
                             const Mp6RtWritableGeometry *geometry, size_t begin, size_t end)
{
    const size_t count = end - begin;
    if (!count) return;
    if (geometry->triangles) {
        memcpy(geometry->triangles + begin, source->triangles + begin,
               count * sizeof(*geometry->triangles));
    }
    if (source->receivers) {
        memcpy(geometry->receivers + begin, source->receivers + begin,
               count * sizeof(*geometry->receivers));
    } else {
        memset(geometry->receivers + begin, 0, count * sizeof(*geometry->receivers));
    }
    if (geometry->masked_triangles) {
        memcpy(geometry->masked_triangles + begin, source->masked_triangles + begin,
               count * sizeof(*geometry->masked_triangles));
    }
}

Mp6RtSceneSnapshot *mp6_rt_scene_clone(const Mp6RtSceneSnapshot *source,
                                      Mp6RtWritableGeometry *geometry)
{
    Mp6RtSceneSnapshot *pose = mp6_rt_scene_alloc_pose(source, geometry, 0);
    if (pose) mp6_rt_scene_copy_range(source, geometry, 0, source->triangle_count);
    return pose;
}

static void discard_capture(void)
{
    if (capture) mp6_rt_scene_release(&capture->snapshot);
    capture = NULL;
    capturing = 0;
    shadow_only_for_camera = NULL;
}

void mp6_rt_scene_drop_storage(void)
{
    /* Publish a closed slot so a delayed last release cannot refill it. */
    ScenePool *pools[] = {&capture_pool, &pose_pool};
    for (unsigned i = 0; i < 2; ++i) {
        for (unsigned slot = 0; slot < SCENE_SPARES; ++slot) {
            Scene *scene = exchange_scene_spare(pools[i], slot, &scene_storage_closed);
            if (scene) free_scene_storage(scene);
        }
    }
    scene_storage_active = 0;
    discard_capture();
    if (decoded_mask_bytes) {
        for (unsigned i = 0; i < MAX_BITMAPS; ++i)
            if (bitmap_cache[i].mask) drop_decoded_mask(&bitmap_cache[i]);
    }
    memset(bitmap_cache, 0, sizeof(bitmap_cache));
    free(rigid_triangles);
    rigid_triangles = NULL;
    rigid_triangle_capacity = rigid_triangle_count = 0;
    rigid_owner = 0;
    shadow_only_capture = NULL;
    for (unsigned i = 0; i < HU3D_CAM_MAX; ++i) {
        ShadowOnlyGeometry *geometry = &shadow_only_geometry[i];
        free(geometry->scene.geometry.triangles);
        free(geometry->scene.geometry.receivers);
        free(geometry->scene.casters);
        *geometry = (ShadowOnlyGeometry){0};
    }
}

static ShadowOnlyGeometry *active_shadow_only_geometry(void)
{
    const uintptr_t offset = (uintptr_t)Hu3DShadow - (uintptr_t)Hu3DShadowBuf;
    if (offset >= sizeof(Hu3DShadowBuf) || offset % sizeof(HU3D_SHADOW)) return NULL;
    return &shadow_only_geometry[offset / sizeof(HU3D_SHADOW)];
}

void mp6_rt_scene_camera_begin(int camera)
{
    discard_capture();
    capture_camera = camera;
    capture_failed = 0;
    light_mask = 0;
    diffuse_light_count = 0;
    bitmap_scan_budget = MAX_BITMAP_SCAN;
    capturing = (unsigned)camera < HU3D_CAM_MAX && mp6_rt_active();
    if (!capturing && scene_storage_active) mp6_rt_scene_drop_storage();
    if (capturing) {
        const ShadowOnlyGeometry *geometry = active_shadow_only_geometry();
        if (geometry && !geometry->failed && (geometry->scene.snapshot.triangle_count || geometry->replaced_caster))
            shadow_only_for_camera = geometry;
        ++bitmap_epoch;
        if (decoded_mask_bytes && bitmap_epoch % MAX_BITMAP_AGE == 0) {
            for (unsigned i = 0; i < MAX_BITMAPS; ++i) {
                BitmapOpacity *entry = &bitmap_cache[i];
                if (entry->mask && bitmap_epoch - entry->mask_used >= MAX_BITMAP_AGE) drop_decoded_mask(entry);
            }
        }
    }
}

void mp6_rt_scene_preserve_sample_colors(int camera)
{
    if (camera == capture_camera && capture) capture->snapshot.preserve_sample_colors = 1;
}

void mp6_rt_scene_character_layer(int camera, Mp6RtCharacterLayer layer)
{
    if (camera == capture_camera && capture) capture->snapshot.character_layer = layer;
}

void mp6_rt_scene_camera_end(int camera)
{
    if (camera == capture_camera) discard_capture();
}

int mp6_rt_scene_capturing(void)
{
    return capturing && !capture_failed && Hu3DCameraNo == capture_camera;
}

void mp6_rt_scene_tag_twila(int body, int staff) { (void)body; (void)staff; }

int mp6_rt_scene_ui_draw(const HU3D_DRAW_OBJ *draw)
{
    if (mp6_rt_scene_ui_model(draw->model)) return 1;
    /* Hu3D draws an attached prop inside its parent's model bracket even
     * when the mesh is deferred. A screen guide's staff inherits the UI role
     * only while the guide occupies the screen. */
    const int root = mp6_fi_capture_root_model();
    return (unsigned)root < HU3D_MODEL_MAX && mp6_rt_scene_ui_model(&Hu3DData[root]);
}

static int authored_shadows_active(void)
{
    return Hu3DShadowF && shadowNum && Hu3DShadow && mp6_rt_lighting_active();
}

static int casters_in_another_layer(void)
{
    /* Snow Whirled moves the camera between snow and riders. Mole-it!
     * closes each floor's view after the first player in that pane. */
    if (omcurovl == DLL_m608dll || omcurovl == DLL_m641dll) return 1;
    /* A moving camera can separate a floor from the actors casting on
     * it. Conveyor Bolt retires its camera at the end of the intro.
     * The others can hold the last key for the whole game. Keep copying
     * through that key until a view has all its own casters again. */
    if ((omcurovl == DLL_m603dll || omcurovl == DLL_m631dll || omcurovl == DLL_m632dll ||
         omcurovl == DLL_m633dll || omcurovl == DLL_m636dll) && mp6_rt_lighting_active()) {
        for (int i = 0; i < HU3D_MODEL_MAX; ++i) {
            const HU3D_MODEL *model = &Hu3DData[i];
            if (!model->hsf || !(model->attr & HU3D_ATTR_CAMERA_MOTION) || !model->camInfoBit) continue;
            if (omcurovl == DLL_m631dll || split_projector_overlay == omcurovl ||
                model->motWork.time < model->motWork.end) return 1;
        }
    }
    return 0;
}

void mp6_rt_scene_shadow_frame_begin(void)
{
    shadow_only_capture = NULL;
    retain_layer_casters = casters_in_another_layer();
    split_projector_overlay = -1;
    for (unsigned i = 0; i < HU3D_CAM_MAX; ++i) {
        ShadowOnlyGeometry *geometry = &shadow_only_geometry[i];
        geometry->scene.snapshot.triangle_count = 0;
        geometry->scene.snapshot.caster_count = 0;
        geometry->failed = 0;
        geometry->replaced_caster = 0;
        geometry->landing_targets = 0;
        geometry->later_layer = 0;
    }
}

void mp6_rt_scene_shadow_model(int model)
{
    shadow_only_capture = NULL;
    if ((unsigned)model >= HU3D_MODEL_MAX) return;
    /* Only the projector should see these copies, never world or AO rays. */
    const int later_layer = !(Hu3DData[model].attr & HU3D_ATTR_MOTION_OFF);
    /* Seer Terror starts a second view for the layer-five washbasin.
     * Keep its projector draw for the floor in the first view. */
    const int basin = omcurovl == DLL_m677dll && Hu3DData[model].layerNo == 5;
    if ((later_layer && !retain_layer_casters && !basin) || !authored_shadows_active() ||
        (shadow_proxy_slots[model].caster && shadow_proxy_role[model] == PROXY_LIVE_MESH)) return;
    shadow_only_capture = active_shadow_only_geometry();
    if (shadow_only_capture && later_layer) shadow_only_capture->later_layer = 1;
    if (shadow_only_capture && shadow_proxy_role[model] != PROXY_LIVE_MESH)
        shadow_only_capture->landing_targets = 1;
    shadow_only_replace_geometry = shadow_proxy_role[model] == PROXY_RETIRED;
}

int mp6_rt_scene_projected_receiver(const HU3D_DRAW_OBJ *draw)
{
    const HSF_CONSTDATA *constant = draw->object->constData;
    return authored_shadows_active() && constant && (constant->attr & HU3D_CONST_SHADOW_MAP);
}

static int raster_only_mesh(const HSF_CONSTDATA *constant)
{
    return (constant->attr & (MP6_RT_CONST_SHADOW_DECAL | MP6_RT_CONST_RASTER_ONLY)) != 0;
}

static int authored_shadow_caster(const HU3D_DRAW_OBJ *draw)
{
    /* Hu3DShadowExec selects models with this flag, and ShadowDraw selects
     * their meshes using the corresponding object constant-data flag. */
    const unsigned shadow_object_bit = 1u << 10;
    const HSF_CONSTDATA *constant = draw->object->constData;
    const int root = mp6_fi_capture_root_model();
    const int model_id = (unsigned)root < HU3D_MODEL_MAX ? root : (int)(draw->model - Hu3DData);
    const HU3D_MODEL *model = &Hu3DData[model_id];
    const unsigned skip = HU3D_ATTR_DISPOFF | HU3D_ATTR_REFLECT_MODEL | HU3D_ATTR_HOOK;
    if (!constant || !(constant->attr & shadow_object_bit) || (model->attr & skip) ||
        raster_only_mesh(constant) || (constant->attr & MP6_RT_CONST_RECEIVER_ONLY)) return 0;
    const unsigned proxy_slot = shadow_proxy_slots[model_id].proxy;
    if (proxy_slot && shadow_proxy_role[proxy_slot - 1] == PROXY_WARNING) return 0;
    if (model->attr & HU3D_ATTR_SHADOW) return 1;
    if (!proxy_slot || shadow_proxy_role[proxy_slot - 1] != PROXY_LIVE_MESH) return 0;
    const HU3D_MODEL *proxy = &Hu3DData[proxy_slot - 1];
    return proxy->hsf && (proxy->attr & (HU3D_ATTR_SHADOW | skip)) == HU3D_ATTR_SHADOW;
}

int mp6_rt_scene_casts_projected_shadow(const HU3D_DRAW_OBJ *draw)
{
    return authored_shadow_caster(draw) && authored_shadows_active();
}

int mp6_rt_scene_perspective_draw(void)
{
    float projection[7];
    GXGetProjectionv(projection);
    return projection[0] == 0.0f;
}

static void transform(const float matrix[3][4], const HuVecF *input, float w, float output[3])
{
    for (unsigned row = 0; row < 3; ++row) {
        output[row] = matrix[row][0] * input->x + matrix[row][1] * input->y +
                      matrix[row][2] * input->z + matrix[row][3] * w;
    }
}

int mp6_rt_scene_culled_world(const HU3D_DRAW_OBJ *draw)
{
    if (mp6_rt_scene_ui_draw(draw)) return 0;
    const HSF_BUFFER *vertex = draw->object->mesh.vertex;
    if (!vertex || vertex->count <= 0 || !vertex->data) return 0;
    const HuVecF *positions = mp6_ground_vertices(draw->model, draw->object);
    if (!positions) return 0;

    const HU3D_CAMERA *camera = &Hu3DCamera[capture_camera];
    float projection[7];
    GXGetProjectionv(projection);
    /* Use the applied projection, which can be wider than the authored
     * camera field of view. Either side can widen an offset projection. */
    const float tan_x = (1.0f + fabsf(projection[2])) / fabsf(projection[1]);
    const float tan_y = (1.0f + fabsf(projection[4])) / fabsf(projection[3]);
    if (!(tan_x > 0 && tan_y > 0 && camera->far > camera->near && camera->near > 0) ||
        !isfinite(tan_x) || !isfinite(tan_y) || !isfinite(camera->far)) return 1;

    /* Expand each camera-frustum plane by the longest ray that can start in
     * the image. Test current vertices because bind bounds can miss skinning,
     * negative scale, and the port's terrain edits. Only a separating plane
     * can reject a whole mesh. Authored projector casters bypass this test. */
    float reach = MP6_RT_AO_RADIUS + MP6_RT_AO_ORIGIN_BIAS;
    if (mp6_rt_lighting_active()) reach = fmaxf(reach, camera->far * MP6_RT_DIRECT_RANGE_SCALE);
    reach += 2.0f; /* Matches the largest raster-depth receiver tolerance. */
    const float pad_x = reach * sqrtf(1.0f + tan_x * tan_x);
    const float pad_y = reach * sqrtf(1.0f + tan_y * tan_y);
    unsigned common = 0x3fu;
    for (int i = 0; i < vertex->count; ++i) {
        float view[3];
        transform(draw->matrix, &positions[i], 1, view);
        if (!isfinite(view[0]) || !isfinite(view[1]) || !isfinite(view[2])) continue;
        const float depth = -view[2];
        const float x = depth * tan_x + pad_x;
        const float y = depth * tan_y + pad_y;
        common &= (depth < camera->near - reach ? 1u : 0u) |
                  (depth > camera->far + reach ? 2u : 0u) |
                  (view[0] < -x ? 4u : 0u) | (view[0] > x ? 8u : 0u) |
                  (view[1] < -y ? 16u : 0u) | (view[1] > y ? 32u : 0u);
        if (!common) return 1;
    }
    return 0;
}

static int capture_authored_shadow_camera(Mp6RtSceneSnapshot *snapshot)
{
    if (snapshot->has_authored_shadow_receivers) return 1;
    const HU3D_SHADOW *shadow = Hu3DShadow;
    /* A negative FOV (Stage Fright) flips the map and its lookup together.
     * Rays need the half-widths of the symmetric frustum in either case. */
    const float x = fabsf(shadow->projMtx[0][0]), y = fabsf(shadow->projMtx[1][1]);
    Mtx inverse_camera, projector;
    if (shadow->size <= 2 || !isfinite(x) || !isfinite(y) || !x || !y || !(shadow->far > shadow->near) ||
        !PSMTXInverse(Hu3DCameraMtx, inverse_camera)) return 0;

    /* The native map clears a one-pixel border before drawing its casters. */
    const float inset = 0.5f - 1.0f / shadow->size;
    snapshot->authored_shadow_frustum[0] = inset / x;
    snapshot->authored_shadow_frustum[1] = inset / y;
    snapshot->authored_shadow_frustum[2] = shadow->near;
    snapshot->authored_shadow_frustum[3] = shadow->far;
    const float dx = shadow->camTarget.x - shadow->camPos.x;
    const float dy = shadow->camTarget.y - shadow->camPos.y;
    const float dz = shadow->camTarget.z - shadow->camPos.z;
    const float aim_distance = sqrtf(dx * dx + dy * dy + dz * dz);
    snapshot->authored_shadow_aim_distance = isfinite(aim_distance) ? aim_distance : 0.0f;
    transform(Hu3DCameraMtx, &shadow->camPos, 1, snapshot->authored_shadow_position);
    PSMTXConcat(shadow->lookAtMtx, inverse_camera, projector);
    for (int row = 0; row < 3; ++row)
        memcpy(snapshot->authored_shadow_axes[row], projector[row], 3 * sizeof(float));
    return 1;
}

/* The same polynomials as GXInitLightSpot and GXInitLightDistAttn. Store
 * coefficients in the snapshot so the render thread has no HSF dependency. */
static void capture_attenuation(const HU3D_LIGHT *source, unsigned kind, Mp6RtLight *light)
{
    light->cos_atten[0] = light->dist_atten[0] = 1.0f;
    if (kind == 0 && source->cutoff > 0 && source->cutoff <= 90) {
        const float cosine = cosf(source->cutoff * (3.14159265358979323846f / 180.0f));
        const float span = 1.0f - cosine;
        if (span <= 0) return;
        const float span_squared = span * span;
        float *a = light->cos_atten;
        switch (source->func) {
        case GX_SP_FLAT:
            a[0] = -1000.0f * cosine;
            a[1] = 1000.0f;
            break;
        case GX_SP_COS:
            a[0] = -cosine / span;
            a[1] = 1.0f / span;
            break;
        case GX_SP_COS2:
            a[0] = 0.0f;
            a[1] = -cosine / span;
            a[2] = 1.0f / span;
            break;
        case GX_SP_SHARP:
            a[0] = cosine * (cosine - 2.0f);
            a[1] = 2.0f / span_squared;
            a[2] = -1.0f / span_squared;
            break;
        case GX_SP_RING1:
            a[0] = 4.0f * cosine / span_squared;
            a[1] = 4.0f * (1.0f + cosine) / span_squared;
            a[2] = -4.0f / span_squared;
            break;
        case GX_SP_RING2:
            a[0] = 1.0f - 2.0f * cosine * cosine / span_squared;
            a[1] = 4.0f * cosine / span_squared;
            a[2] = -2.0f / span_squared;
            break;
        default:
            break;
        }
    } else if (kind == 2 && source->cutoff > 0 && isfinite(source->cutoff) &&
               source->brightness > 0 && source->brightness < 1) {
        const float falloff = (1.0f - source->brightness) / source->brightness;
        float *k = light->dist_atten;
        switch (source->func) {
        case GX_DA_GENTLE:
            k[1] = falloff / source->cutoff;
            break;
        case GX_DA_MEDIUM:
            k[1] = 0.5f * falloff / source->cutoff;
            k[2] = k[1] / source->cutoff;
            break;
        case GX_DA_STEEP:
            k[2] = falloff / source->cutoff / source->cutoff;
            break;
        default:
            break;
        }
    }
}

enum { RT_LIGHT_OMIT = -1, RT_LIGHT_FULL = -2 };

/* E. Gadd's Garage uses a single green directional fill from below
 * the floor at night. Identify that light in world space before it
 * follows the board camera. */
static int garage_uplight(const HU3D_LIGHT *light)
{
    return omcurovl == DLL_w02dll && (light->type & LIGHT_STATIC) &&
           (light->type & 0xff) == 1 && light->dir.y > 0.9f &&
           light->color.r == 51 && light->color.g == 153 && light->color.b == 102;
}

/* Infernal Tower's only directional light represents the warm lava
 * below the course. Its shallow angle puts the player's silhouette
 * on the navigation arrow a level above the starting platform. */
static int tower_uplight(const HU3D_LIGHT *light)
{
    return omcurovl == DLL_s03dll && (light->type & LIGHT_STATIC) &&
           (light->type & 0xff) == 1 && light->dir.y > 0.26f && light->dir.y < 0.28f &&
           light->dir.z < -0.96f && light->color.r == 255 &&
           light->color.g == 229 && light->color.b == 183;
}

static int capture_light(const HU3D_LIGHT *source, unsigned preferred, unsigned used)
{
    const unsigned existing = light_mask & ~used;
    /* Unchanged ordinary globals need only one comparison, with the same
     * view transform for every draw in this camera capture. */
    if (preferred < MP6_RT_MAX_LIGHTS && (existing & (1u << preferred)) &&
        !memcmp(&light_inputs[preferred], source, sizeof(*source))) return preferred;
    if (preferred >= MP6_RT_MAX_LIGHTS || (light_mask & (1u << preferred))) {
        for (unsigned i = 0; i < MP6_RT_MAX_LIGHTS; ++i)
            if ((existing & (1u << i)) && !memcmp(&light_inputs[i], source, sizeof(*source))) return i;
    }

    const unsigned kind = (unsigned)source->type & 0xff;
    if (kind > 2) return RT_LIGHT_OMIT;
    Mp6RtLight light = {
        .color = {source->color.r / 255.0f, source->color.g / 255.0f, source->color.b / 255.0f},
    };
    light.weight = 0.2126f * light.color[0] + 0.7152f * light.color[1] + 0.0722f * light.color[2];
    if (light.weight <= 0) return RT_LIGHT_OMIT;
    light.kind = kind == 1 ? MP6_RT_LIGHT_DIRECTIONAL : MP6_RT_LIGHT_POINT;
    if (source->type & LIGHT_STATIC) {
        transform(Hu3DCameraMtx, &source->pos, 1, light.position);
        /* Trace from above so the floor receives the player shadows.
         * Keep the Garage's azimuth. For the stacked tower, use a short
         * offset beside the player so the shadow stays on the same level. */
        HuVecF direction = source->dir;
        if (garage_uplight(source)) direction.y = -direction.y;
        if (tower_uplight(source)) {
            direction.x = 0.5f;
            direction.y = -1.5f;
        }
        transform(lbl_80261424, &direction, 0, light.direction);
    } else {
        memcpy(light.position, &source->pos, sizeof(light.position));
        memcpy(light.direction, &source->dir, sizeof(light.direction));
    }
    if (light.kind == MP6_RT_LIGHT_DIRECTIONAL) {
        if (!normalize(light.direction)) return RT_LIGHT_OMIT;
        for (unsigned axis = 0; axis < 3; ++axis)
            light.position[axis] = -1000000.0f * light.direction[axis];
    } else if (!isfinite(light.position[0]) || !isfinite(light.position[1]) || !isfinite(light.position[2])) {
        return RT_LIGHT_OMIT;
    }
    capture_attenuation(source, kind, &light);

    /* Keep original source slots for ordinary globals. A changed global or
     * local light can reuse an equivalent version, except one that already
     * contributes to this draw. Earlier receivers keep their own versions. */
    unsigned slot = preferred;
    if (slot >= MP6_RT_MAX_LIGHTS || (light_mask & (1u << slot))) {
        slot = MP6_RT_MAX_LIGHTS;
        for (unsigned i = 0; i < MP6_RT_MAX_LIGHTS; ++i) {
            const unsigned bit = 1u << i;
            if (existing & bit) {
                light.slot = (int)i;
                if (!memcmp(&capture->snapshot.lights[i], &light, sizeof(light))) return i;
            } else if (!(light_mask & bit) && slot == MP6_RT_MAX_LIGHTS) {
                slot = i;
            }
        }
    }
    if (slot == MP6_RT_MAX_LIGHTS) return RT_LIGHT_FULL;
    light.slot = (int)slot;
    capture->snapshot.lights[slot] = light;
    memcpy(&light_inputs[slot], source, sizeof(*source));
    light_mask |= 1u << slot;
    return slot;
}

/* Night Mole-it! uses a yellow local light below the set to paint the
 * glow at each pipe mouth. The pipe itself lies between the model and
 * that fictitious source. Keep its contribution without tracing a ray
 * through the pipe. The scene light still casts shadows on the model. */
static int local_fill_light(const HU3D_LIGHT *light)
{
    /* Smashdance blends the colors of nearby panels into an upward
     * light on each player. The panels themselves would block that
     * light. Keep the separate overhead light and player projections. */
    if (omcurovl == DLL_m601dll)
        return (light->type & LIGHT_STATIC) && (light->type & 0xff) == 1 &&
               light->dir.x == 0.0f && light->dir.y > 0.9f &&
               light->dir.z > -0.45f && light->dir.z < -0.35f;
    /* Tricky Tires gives the daytime blocks a white frontal fill.
     * Identify it by direction, since GX overwrites the position when
     * loading a directional light. The walking walls must not block it. */
    if (omcurovl == DLL_m610dll)
        return (light->type & 0xff) == 1 && light->dir.x == 0.0f && light->dir.y == 0.0f &&
               light->dir.z < -0.999f && light->color.r == 255 && light->color.g == 255 && light->color.b == 255;
    /* Memory Lane adds a second key light and starts the shadow map on
     * the tower. The old course light is now below the winner's feet.
     * Keep it as fill so the podium doesn't black out the entire player. */
    if (omcurovl == DLL_m612dll)
        return (light->type & LIGHT_STATIC) && light->pos.x == 0.0f &&
               light->pos.y == 1000.0f && light->pos.z == 5000.0f && authored_shadows_active();
    /* Dizzy Rotisserie lights the host from below. The balcony and
     * the floor would otherwise block his dedicated fill light. */
    if (omcurovl == DLL_m672dll)
        return (light->type & LIGHT_STATIC) && (light->type & 0xff) == 1 &&
               light->dir.x == 0.0f && light->dir.y > 0.7f && light->dir.z < -0.7f &&
               light->color.r == 200 && light->color.g == 200 && light->color.b == 200;
    return omcurovl == DLL_m641dll && light->color.r == 224 &&
           light->color.g == 224 && light->color.b == 0 && light->pos.y == -10000.0f;
}

/* Match Hu3D's GX order: enabled globals, then model-local pool entries.
 * The shadow helper has eight bits for every receiver. If this camera runs
 * out of immutable versions, keep the affected draw's raster lighting. */
static unsigned capture_lights(const HU3D_MODEL *model, unsigned *fill)
{
    const unsigned previous = light_mask;
    const unsigned count = (model->attr & MODEL_LOCAL_LIGHTS) ? 2 * MP6_RT_MAX_LIGHTS : MP6_RT_MAX_LIGHTS;
    unsigned used = 0, loaded = 0;
    for (unsigned i = 0; i < count; ++i) {
        const HU3D_LIGHT *source;
        if (i < MP6_RT_MAX_LIGHTS) {
            if (!(model->lightBit & (1u << i)) || Hu3DGlobalLight[i].type == -1) continue;
            source = &Hu3DGlobalLight[i];
        } else {
            const int id = model->LLightId[i - MP6_RT_MAX_LIGHTS];
            if (id == -1) continue;
            if ((unsigned)id >= sizeof(lbl_80261674) / sizeof(lbl_80261674[0])) goto unavailable;
            source = &lbl_80261674[id];
        }
        if (++loaded > MP6_RT_MAX_LIGHTS) goto unavailable;
        const int slot = capture_light(source, i, used);
        if (slot == RT_LIGHT_FULL) goto unavailable;
        if (slot != RT_LIGHT_OMIT) {
            used |= 1u << slot;
            if (i >= MP6_RT_MAX_LIGHTS && local_fill_light(source)) *fill |= 1u << slot;
        }
    }
    return used;

unavailable:
    *fill = 0;
    light_mask = previous;
    return 0;
}

/* An off-camera wall or a projected floor can return light without
 * consuming a primary GX light slot. Remember the draw's exact globals.
 * At seal time match them to the actual lighting pass, which may have
 * been recorded later, with different slot numbers. Never allocate a
 * light here, displace a visible model's lights or reflect a fake fill. */
static unsigned remember_diffuse_lights(const HU3D_MODEL *model)
{
    unsigned mask = 0;
    for (unsigned i = 0; i < MP6_RT_MAX_LIGHTS; ++i) {
        if (!(model->lightBit & (1u << i)) || Hu3DGlobalLight[i].type == -1) continue;
        unsigned j = 0;
        while (j < diffuse_light_count && memcmp(&diffuse_lights[j], &Hu3DGlobalLight[i], sizeof(HU3D_LIGHT))) ++j;
        if (j == MP6_RT_MAX_LIGHTS) continue;
        if (j == diffuse_light_count) {
            memcpy(&diffuse_lights[j], &Hu3DGlobalLight[i], sizeof(HU3D_LIGHT));
            ++diffuse_light_count;
        }
        mask |= 1u << j;
    }
    return mask;
}

static void resolve_diffuse_lights(Scene *scene)
{
    if (!diffuse_light_count) return;
    unsigned slots[MP6_RT_MAX_LIGHTS] = {0};
    for (unsigned i = 0; i < diffuse_light_count; ++i) {
        for (unsigned j = 0; j < MP6_RT_MAX_LIGHTS; ++j) {
            if ((light_mask & (1u << j)) && !memcmp(&diffuse_lights[i], &light_inputs[j], sizeof(HU3D_LIGHT))) {
                slots[i] = 1u << j;
                break;
            }
        }
    }
    unsigned remap[256] = {0};
    for (unsigned bits = 1; bits < (1u << diffuse_light_count); ++bits)
        for (unsigned i = 0; i < diffuse_light_count; ++i)
            if (bits & (1u << i)) remap[bits] |= slots[i];
    for (size_t i = 0; i < scene->snapshot.triangle_count; ++i) {
        Mp6RtReceiver *r = &scene->geometry.receivers[i];
        if (!r->diffuse || (r->lightMask && !(r->attenuation & MP6RT_RECEIVER_AUTHORED_SHADOW))) continue;
        const unsigned lights = remap[r->diffuse >> 24];
        r->diffuse = lights ? (r->diffuse & 0xffffffu) | (lights << 24) : 0;
        if (!lights) r->diffuseMap = 0;
    }
}

static int same_mask_bitmap(const MaskBitmap *a, const MaskBitmap *b)
{
    return a->data == b->data && a->palette == b->palette && a->width == b->width &&
        a->height == b->height && a->format == b->format && a->pixel_bits == b->pixel_bits &&
        a->palette_size == b->palette_size && a->sprite == b->sprite;
}

static uint64_t hash_bytes(const uint8_t *data, size_t size, uint64_t seed)
{
    /* Four lanes of multiply-rotate over 64-bit words: several GB a second,
     * against tens of MB a second for reading the alpha of every texel. */
    const uint64_t k0 = UINT64_C(0x9E3779B97F4A7C15), k1 = UINT64_C(0xC2B2AE3D27D4EB4F);
    uint64_t lane[4] = {seed ^ k0, seed + k1, ~seed * k0, seed ^ (k1 << 1) ^ size};
    while (size >= 32) {
        uint64_t word[4];
        memcpy(word, data, 32);
        for (unsigned i = 0; i < 4; ++i) {
            lane[i] = (lane[i] ^ word[i]) * k1;
            lane[i] = (lane[i] << 29) | (lane[i] >> 35);
        }
        data += 32;
        size -= 32;
    }
    uint64_t tail[4] = {0};
    memcpy(tail, data, size);
    uint64_t hash = size;
    for (unsigned i = 0; i < 4; ++i) {
        hash = (hash ^ lane[i] ^ tail[i]) * k0;
        hash ^= hash >> 31;
    }
    return hash ? hash : 1;
}

/* The bytes an opacity class is read from: every level, and the palette. */
static uint64_t bitmap_content(const MaskBitmap *bitmap)
{
    unsigned tile_width, tile_height, tile_bytes;
    if (!bitmap_tile_layout(bitmap, &tile_width, &tile_height, &tile_bytes)) return 0;
    size_t bytes = 0;
    unsigned width = bitmap->width, height = bitmap->height;
    for (unsigned level = 0; level < bitmap->levels; ++level) {
        bytes += (size_t)((width + tile_width - 1) / tile_width) * ((height + tile_height - 1) / tile_height) * tile_bytes;
        if (width > 1) width /= 2;
        if (height > 1) height /= 2;
    }
    uint64_t hash = hash_bytes(bitmap->data, bytes, bitmap->format);
    if (bitmap->palette && bitmap->palette_size)
        hash = hash_bytes(bitmap->palette, (size_t)bitmap->palette_size * 2, hash);
    return hash;
}

static BitmapOpacity *bitmap_classification(const MaskBitmap *bitmap, uint64_t asset_epoch)
{
    const uintptr_t key = ((uintptr_t)bitmap->data >> 4) ^ ((uintptr_t)bitmap->palette >> 3);
    BitmapOpacity *entry = &bitmap_cache[(key ^ (key >> 11)) % MAX_BITMAPS];
    const int same = same_mask_bitmap(&entry->bitmap, bitmap) && entry->bitmap.levels == bitmap->levels;
    if (same && entry->asset_epoch == asset_epoch) return entry;
    /* The epoch moves whenever any model is created or freed: the memory at
     * this address may now belong to another bitmap of the same shape. The
     * bytes decide. Scanning every bitmap of the scene texel by texel again
     * on such a tick cost tens of milliseconds. */
    if (same && entry->content && entry->content == bitmap_content(bitmap)) {
        entry->asset_epoch = asset_epoch;
        return entry;
    }
    if (entry->mask) drop_decoded_mask(entry);
    *entry = (BitmapOpacity){.bitmap = *bitmap, .asset_epoch = asset_epoch, .opaque = BITMAP_OPACITY_UNCHECKED};
    return entry;
}

/* HSF preflight already checked the bitmap backing ranges. Padding texels do
 * not contribute alpha. Check all levels Aurora can sample from this bitmap. */
static int inspect_bitmap(const MaskBitmap *source)
{
    unsigned tile_width, tile_height, tile_bytes;
    if (!bitmap_tile_layout(source, &tile_width, &tile_height, &tile_bytes)) return 0;
    if (source->format == 4 || source->format == 9) return 1;
    unsigned width = source->width, height = source->height;
    const unsigned char *tile = source->data;
    for (unsigned level = 0; level < source->levels; ++level) {
        const size_t tiles_x = (width + tile_width - 1) / tile_width;
        const size_t tiles_y = (height + tile_height - 1) / tile_height;
        const size_t bytes = tiles_x * tiles_y * tile_bytes;
        if (bytes > bitmap_scan_budget) return BITMAP_OPACITY_UNKNOWN;
        bitmap_scan_budget -= bytes;
        for (unsigned y = 0; y < height; y += tile_height) {
            for (unsigned x = 0; x < width; x += tile_width, tile += tile_bytes) {
                for (unsigned ty = 0; ty < tile_height && y + ty < height; ++ty) {
                    for (unsigned tx = 0; tx < tile_width && x + tx < width; ++tx) {
                        if (texel_alpha(source, tile, ty * tile_width + tx) != 255) return 0;
                    }
                }
            }
        }
        if (width > 1) width /= 2;
        if (height > 1) height /= 2;
    }
    return 1;
}

static int opaque_bitmap(const HSF_BITMAP *bitmap, uint64_t asset_epoch)
{
    if (!bitmap) return 0;
    /* Loaded HSF texel and palette pools are immutable. Attribute animation
     * picks another bitmap rather than editing its pool. Linked copies share
     * bytes, while model lifetime changes and restores retire cached keys. */
    const MaskBitmap source = hsf_bitmap(bitmap);
    BitmapOpacity *entry = bitmap_classification(&source, asset_epoch);
    if (entry->opaque != BITMAP_OPACITY_UNCHECKED) {
        const unsigned age = bitmap_epoch - entry->epoch;
        /* Exhausting one camera's scan budget says nothing about this bitmap. */
        if (entry->opaque == BITMAP_OPACITY_UNKNOWN ? age == 0 : age < MAX_BITMAP_AGE)
            return entry->opaque > 0;
        /* An old answer is looked at again: unchanged bytes keep it. */
        if (entry->opaque != BITMAP_OPACITY_UNKNOWN && entry->content &&
            entry->content == bitmap_content(&source)) {
            entry->epoch = bitmap_epoch;
            return entry->opaque > 0;
        }
    }
    if (entry->mask) drop_decoded_mask(entry);
    entry->diffuse = 0;
    entry->opaque = inspect_bitmap(&source);
    entry->epoch = bitmap_epoch;
    entry->content = entry->opaque == BITMAP_OPACITY_UNKNOWN ? 0 : bitmap_content(&source);
    if (entry->opaque > 0) {
        entry->alpha = (BitmapAlpha){255, 1};
        entry->has_alpha = 1;
    }
    return entry->opaque > 0;
}

/* A secondary ray has no raster material target, including behind the camera.
 * Integrate a low-frequency base color once per immutable HSF bitmap. Do
 * the averaging and material modulation in linear light (GX display gamma
 * approximated by 2). Fully transparent padding contributes no energy. */
static uint32_t diffuse_average(const uint64_t sum[3], unsigned weight)
{
    uint32_t rgb = 0;
    if (weight) {
        for (unsigned c = 0; c < 3; ++c)
            rgb |= (uint32_t)((sum[c] + weight * 127) / (weight * 255)) << (c * 8);
    }
    return rgb;
}

/* Prefilter to a small, linear-light mip once per immutable source. A
 * secondary ray has a much wider footprint than a primary raster sample.
 * Average four stratified taps per cell, weighted by source coverage. */
static BitmapOpacity *diffuse_bitmap(const HSF_BITMAP *image, uint64_t asset_epoch)
{
    const MaskBitmap bitmap = hsf_bitmap(image);
    unsigned w, h, bytes;
    if (!bitmap_tile_layout(&bitmap, &w, &h, &bytes)) return NULL;
    BitmapOpacity *entry = bitmap_classification(&bitmap, asset_epoch);
    if (entry->diffuse) return entry;
    mp6rt_diffuse_block *blocks = diffuse_tiles[entry - bitmap_cache];
    uint64_t total[3] = {0};
    unsigned weight = 0;
    const unsigned pitch = (bitmap.width + w - 1) / w;
    for (unsigned cell = 0; cell < 256; ++cell) {
        uint64_t sum[3] = {0};
        unsigned coverage = 0;
        for (unsigned t = 0; t < 4; ++t) {
            const unsigned x = ((cell % 16) * 4 + (t % 2) * 2 + 1) * bitmap.width / 64;
            const unsigned y = ((cell / 16) * 4 + (t / 2) * 2 + 1) * bitmap.height / 64;
            const uint8_t *tile = bitmap.data + ((size_t)(y / h) * pitch + x / w) * bytes;
            const unsigned i = (y % h) * w + x % w;
            const unsigned alpha = texel_alpha(&bitmap, tile, i);
            for (unsigned c = 0; c < 3; ++c) {
                const unsigned component = diffuse_channel(&bitmap, tile, i, c);
                sum[c] += component * component * alpha;
            }
            coverage += alpha;
        }
        blocks[1 + cell / 4].word[cell % 4] = coverage ? diffuse_average(sum, coverage) : UINT32_MAX;
        for (unsigned c = 0; c < 3; ++c) total[c] += sum[c];
        weight += coverage;
    }
    const uint32_t average = diffuse_average(total, weight);
    entry->diffuse = (1u << 24) | average;
    for (unsigned cell = 0; cell < 256; ++cell) {
        uint32_t *rgb = &blocks[1 + cell / 4].word[cell % 4];
        if (*rgb == UINT32_MAX) *rgb = average; /* No dark halo from fully transparent padding. */
        if (*rgb != average) entry->diffuse |= 1u << 25;
    }
    /* Two cameras can see the same material under different UV transforms
     * or texture swaps. Compare this fingerprint when sharing triangles. */
    const uint64_t key = hash_bytes((const uint8_t *)(blocks + 1), 256 * sizeof(uint32_t), 0);
    blocks[0] = (mp6rt_diffuse_block){{(uint32_t)key, (uint32_t)(key >> 32), average, 0}};
    return entry;
}

static uint32_t diffuse_modulate(uint32_t linear, unsigned r, unsigned g, unsigned b)
{
    const unsigned srgb[3] = {r, g, b};
    uint32_t result = linear & 0xff000000u;
    for (unsigned c = 0; c < 3; ++c) {
        const unsigned value = (linear >> (8 * c)) & 255;
        result |= ((value * srgb[c] * srgb[c] + 32512) / 65025) << (8 * c);
    }
    return result;
}

static int world_material(const HU3D_DRAW_OBJ *draw, const HSF_MATERIAL *material,
                          float inverse_alpha, int culled)
{
    const HSF_OBJECT *object = draw->object;
    const HSF_CONSTDATA *constant = object->constData;
    unsigned object_flags = object->flags;
    if (culled && (constant->attr & MP6_RT_CONST_CAMERA_CULLED)) object_flags &= ~HSF_MATERIAL_DISPOFF;
    const unsigned flags = object_flags | material->flags;
    if (draw->model->attr & (HU3D_ATTR_HOOKFUNC | HU3D_ATTR_REFLECT_MODEL | HU3D_ATTR_ZCMP_OFF |
                             HU3D_ATTR_COLOR_NOUPDATE)) return 0;
    /* Cannonball Fun keeps the depth-writing alpha test on the trees
     * even at full opacity. A per-camera fade still fails the alpha
     * check below, as does a broken trunk fading out of the arena. */
    if ((draw->model->attr & HU3D_ATTR_ZWRITE_OFF) &&
        !(omcurovl == DLL_m614dll && (object_flags & MP6_HSF_CUTOUT_CASTER))) return 0;
    if (flags & (HSF_MATERIAL_REFLECTMODEL | HSF_MATERIAL_MATHOOK | HSF_MATERIAL_SRCCOL | HSF_MATERIAL_ADDCOL |
                 HSF_MATERIAL_INVCOL | HSF_MATERIAL_DISPOFF)) return 0;
    if (inverse_alpha != 0.0f || (constant->attr & HU3D_CONST_ALTBLEND)) return 0;
    if (mp6_ground_is_decal(draw->model, draw->object) || mp6_ao_water_surface(draw)) return 0;
    return 1;
}

static int opaque_material(const HSF_OBJECT *object, const HSF_MATERIAL *material, uint64_t asset_epoch)
{
    const HSF_CONSTDATA *constant = object->constData;
    const unsigned flags = object->flags | material->flags;
    if ((material->pass & 0xF) || (flags & (HSF_MATERIAL_NEAR | HSF_MATERIAL_DISABLE_ZWRITE))) return 0;
    for (unsigned i = 0; i < material->attrNum; ++i) {
        const HSF_ATTRIBUTE *attr = &object->mesh.attribute[material->attr[i]];
        const HU3D_ATTR_ANIM *animation = attr->animWorkP;
        /* Sprite animations may select a sheet and are inspected through the
         * masked path. A bitmap motion selects a different HSF texture. */
        if (animation && (animation->attr & 1)) return 0;
        const HSF_BITMAP *bitmap = animation && (animation->attr & (1 << 3))
            ? animation->bitMapPtr : attr->bitmap;
        /* On the starting globe the second TEV stage uses texture alpha
         * to blend colors and carries forward the first stage's alpha.
         * The opaque base has already passed the check below. */
        if (i == 1 && omcurovl == DLL_s02dll && material->attrNum == 2 &&
            constant && mp6_rt_surface_role(constant->attr) == MP6_RT_CONST_SMOOTH_CONVEX &&
            !animation && attr->colorCombineMode == 0 && bitmap && bitmap->name &&
            !strcmp(bitmap->name, "s0203")) continue;
        if (!opaque_bitmap(bitmap, asset_epoch)) return 0;
    }
    return 1;
}

/* Hu3DAnimSet uses the first layer's current bitmap, then FaceDraw's TEX0
 * matrix selects its sheet rectangle. A blank pattern loads the HSF image. */
static int sprite_bitmap(const HU3D_TEXANIM *animation, MaskBitmap *bitmap, float sheet[2][4])
{
    const ANIMDATA *data = animation->anim;
    if (!data || animation->bank < 0 || animation->bank >= data->bankNum) return -1;
    const ANIMBANK *bank = &data->bank[animation->bank];
    if (animation->anmNo < 0 || animation->anmNo >= bank->timeNum) return -1;
    const int pattern = bank->frame[animation->anmNo].pat;
    if (pattern == -1) return 0;
    if (pattern < 0 || pattern >= data->patNum || data->pat[pattern].layerNum <= 0) return -1;
    const ANIMLAYER *layer = &data->pat[pattern].layer[0];
    const int image = layer->bmpNo;
    if (image < 0 || image >= data->bmpNum) return -1;
    const ANIMBMP *source = &data->bmp[image];
    if (source->sizeX <= 0 || source->sizeY <= 0) return -1;
    /* GX formats bound by HuSprTexLoad, expressed in the HSF decoder's
     * format numbering. Alpha-only EFB copy textures are not HSF input. */
    const int formats[] = {6, 5, 5, 10, 10, 3, 2, 1, 0, -1, 7};
    const unsigned kind = source->dataFmt & 15;
    if (kind >= sizeof(formats) / sizeof(formats[0]) || formats[kind] < 0) return -1;
    *bitmap = (MaskBitmap){source->data, source->palData, source->sizeX, source->sizeY,
                           formats[kind], kind == 3 ? 8 : 4, source->palNum > 0 ? source->palNum : 0, 1, 1};
    if (sheet) {
        sheet[0][0] = (float)layer->sizeX / source->sizeX;
        sheet[1][1] = (float)layer->sizeY / source->sizeY;
        sheet[0][3] = (float)layer->startX / source->sizeX;
        sheet[1][3] = (float)layer->startY / source->sizeY;
    }
    return 1;
}

/* FaceDraw does not set GX state for a culled mesh. Reconstruct the same
 * single-layer TEX0 transform from its current material and animation. */
static int culled_texture_matrix(const HSF_ATTRIBUTE *attribute, const HU3D_ATTR_ANIM *work,
                                int sprite, float matrix[2][4])
{
    const unsigned animation = work ? work->attr : 0;
    if (animation & 2u) {
        if ((unsigned)work->texScrId >= sizeof(Hu3DTexScrData) / sizeof(Hu3DTexScrData[0])) return 0;
        memcpy(matrix, Hu3DTexScrData[work->texScrId].texMtx, sizeof(float[2][4]));
    } else if (animation & 4u) {
        Mtx transform = {{1, 0, 0, work->trans3D.x}, {0, 1, 0, work->trans3D.y},
                         {0, 0, 1, work->trans3D.z}};
        mtxRotCat(transform, work->rot.x, work->rot.y, work->rot.z);
        mtxScaleCat(transform, work->scale3D.x, work->scale3D.y, work->scale3D.z);
        if (!PSMTXInverse(transform, transform)) return 0;
        memcpy(matrix, transform, sizeof(float[2][4]));
    } else if (animation & 1u) {
        if (!sprite) {
            matrix[0][0] = work->scale.x;
            matrix[1][1] = work->scale.y;
            matrix[0][3] = work->trans.x;
            matrix[1][3] = work->trans.y;
        }
    } else {
        if (attribute->scale.x == 0.0f || attribute->scale.y == 0.0f) return 0;
        matrix[0][0] = 1.0f / attribute->scale.x;
        matrix[1][1] = 1.0f / attribute->scale.y;
        matrix[0][3] = -attribute->trans.x;
        matrix[1][3] = -attribute->trans.y;
    }
    return 1;
}

static int masked_material(const HU3D_DRAW_OBJ *draw, const HSF_MATERIAL *material,
                           MaskBitmap *bitmap, Mp6RtOpacityMask *mask, float culled_uv[2][4])
{
    const HSF_OBJECT *object = draw->object;
    const unsigned flags = object->flags | material->flags;
    /* Both material flags select GX_GEQUAL 128 and force depth writes.
     * Mop fringes and wooden pegs blend without writing depth.
     * Trace their cutouts with the same threshold, as casters only. */
    const int hard_test = (flags & (HSF_MATERIAL_DISABLE_ZWRITE | HSF_MATERIAL_NEAR)) != 0 ||
        ((object->flags & MP6_HSF_CUTOUT_CASTER) && (material->pass & 0xF));
    if ((!hard_test && (material->pass & 0xF)) ||
        material->attrNum != 1 || !object->mesh.st || !object->mesh.st->data ||
        object->mesh.st->count <= 0 || material->refAlpha != 0.0f) return 0;
    const HSF_ATTRIBUTE *attribute = &object->mesh.attribute[material->attr[0]];
    /* The regular single-layer TEV combiner passes the texture's alpha.
     * The decal and disabled-texture paths instead supply a constant. */
    if (attribute->textureEnable != 1.0f || !attribute->colorCombineMode) return 0;
    const HSF_BITMAP *source = attribute->bitmap;
    const HU3D_ATTR_ANIM *work = attribute->animWorkP;
    int sprite = 0;
    if (work) {
        if ((work->attr & 1u) && (unsigned)work->animId >=
            sizeof(Hu3DTexAnimData) / sizeof(Hu3DTexAnimData[0])) return 0;
        const HU3D_TEXANIM *animation = work->attr & 1u ? &Hu3DTexAnimData[work->animId] : NULL;
        if (animation && !(animation->attr & (1u << 2))) {
            sprite = sprite_bitmap(animation, bitmap, culled_uv);
            if (sprite < 0) return 0;
        } else if (work->attr & (1u << 3)) {
            source = work->bitMapPtr;
        }
    }
    if (!sprite) *bitmap = hsf_bitmap(source);
    if (!bitmap->data) return 0;
    if (culled_uv && !culled_texture_matrix(attribute, work, sprite, culled_uv)) return 0;
    *mask = (Mp6RtOpacityMask){
        .width = bitmap->width, .height = bitmap->height,
        .wrapS = attribute->wrapS == TRUE ? GX_REPEAT : GX_CLAMP,
        .wrapT = attribute->wrapT == TRUE ? GX_REPEAT : GX_CLAMP,
        .filter = (draw->model->attr & MODEL_NEAREST_TEXTURE) || (!sprite && (attribute->flag & 0x40))
            ? GX_NEAR : GX_LINEAR,
        .compare0 = GX_GEQUAL, .reference0 = hard_test ? 128 : 1,
        .operation = hard_test ? GX_AOP_OR : GX_AOP_AND,
        .compare1 = GX_GEQUAL, .reference1 = hard_test ? 128 : 1,
    };
    return 1;
}

int mp6_rt_scene_projection_overlay(const HU3D_DRAW_OBJ *draw, unsigned material_id)
{
    const HSF_CONSTDATA *constant = draw->object->constData;
    if (!constant || mp6_rt_surface_role(constant->attr) != MP6_RT_CONST_PROJECTOR_TINT) return 0;
    /* Snow Whirled's translucent tracks cover a continuous snow surface. */
    if (constant->attr & MP6_RT_CONST_RECEIVER_ONLY) return 1;
    /* Only the small red rug in Dust 'til Dawn's daytime room has a
     * border that writes depth without full material coverage. The
     * parquet underneath extends across the entire rug. */
    return omcurovl == DLL_m634dll && material_id == 6 && draw->object->name &&
           !strcmp(draw->object->name, "obj110");
}

int mp6_rt_scene_projected_material(const HU3D_DRAW_OBJ *draw, const HSF_MATERIAL *material,
                                    float inverse_alpha)
{
    /* Keep the shadow for intermediate EFB copies and for surfaces that
     * use GX projection in the final frame. */
    const HSF_CONSTDATA *constant = draw->object->constData;
    if (!constant) return 0;
    const uint32_t role = mp6_rt_surface_role(constant->attr);
    if (role == MP6_RT_CONST_CAPTURE_INPUT || role == MP6_RT_CONST_NATIVE_PROJECTOR) return 0;
    /* Insectiride copies camera 0 into the monitor at layer 8, then
     * clears depth. Camera 1 reuses these same models for the room. */
    if (omcurovl == DLL_m647dll && capture_camera == 0) return 0;
    /* A blended surface can receive the stock map but cannot be identified
     * from the depth of the opaque surface behind it. Match submit's tests. */
    if (!mp6_rt_scene_capturing() || !mp6_rt_scene_perspective_draw() ||
        raster_only_mesh(constant) || !world_material(draw, material, inverse_alpha, 0)) return 0;
    MaskBitmap bitmap;
    Mp6RtOpacityMask mask;
    return opaque_material(draw->object, material, mp6_fi_model_asset_epoch()) ||
           masked_material(draw, material, &bitmap, &mask, NULL);
}

static int reserve_surface_atlas(Scene *scene, size_t masks_needed, size_t texels_needed)
{
    Mp6RtSceneSnapshot *snapshot = &scene->snapshot;
    if (!scene->surface_atlas) {
        scene->surface_atlas = calloc(1, sizeof(SurfaceAtlas));
        if (!scene->surface_atlas) return 0;
        atomic_init(&scene->surface_atlas->refs, 1);
    }
    SurfaceAtlas *atlas = scene->surface_atlas;
    if (masks_needed > atlas->mask_capacity) {
        const size_t capacity = next_capacity(atlas->mask_capacity, MP6RT_MAX_OPACITY_MASKS);
        Mp6RtOpacityMask *masks = realloc(atlas->masks, capacity * sizeof(*masks));
        if (!masks) return 0;
        atlas->masks = masks;
        snapshot->opacity_masks = masks;
        atlas->mask_capacity = capacity;
    }
    if (masks_needed > scene->mask_source_capacity) {
        const size_t capacity = atlas->mask_capacity;
        MaskSource *sources = realloc(scene->mask_sources, capacity * sizeof(*sources));
        if (!sources) return 0;
        scene->mask_sources = sources;
        scene->mask_source_capacity = capacity;
    }
    if (texels_needed > atlas->texel_capacity) {
        size_t capacity = atlas->texel_capacity;
        while (capacity < texels_needed) capacity = next_capacity(capacity, MP6RT_MAX_OPACITY_TEXELS);
        uint8_t *texels = realloc(atlas->texels, capacity);
        if (!texels) return 0;
        atlas->texels = texels;
        snapshot->opacity_texels = texels;
        atlas->texel_capacity = capacity;
    }
    return 1;
}

static BitmapAlpha decode_bitmap_alpha(const MaskBitmap *bitmap, unsigned tile_width, unsigned tile_height,
                                       unsigned tile_bytes, uint8_t *texels)
{
    BitmapAlpha alpha = {0, 1};
    const uint8_t *tile = bitmap->data;
    for (unsigned y = 0; y < bitmap->height; y += tile_height) {
        for (unsigned x = 0; x < bitmap->width; x += tile_width, tile += tile_bytes) {
            /* Full CMPR tiles contain four binary-alpha 4x4 blocks.
             * Decode each selector row once; the generic loop clips tail tiles. */
            if (bitmap->format == 7 && x + 8 <= bitmap->width && y + 8 <= bitmap->height) {
                for (unsigned part = 0; part < 4; ++part) {
                    const uint8_t *block = tile + 8 * part;
                    const size_t top = (size_t)(y + (part / 2) * 4) * bitmap->width + x + (part % 2) * 4;
                    for (unsigned line = 0; line < 4; ++line) {
                        const unsigned selectors = cmpr_alpha_selectors(block, line);
                        if (selectors != 255) alpha.maximum = 255;
                        if (!texels) continue;
                        uint8_t *row = texels + top + (size_t)line * bitmap->width;
                        for (unsigned col = 0; col < 4; ++col)
                            row[col] = ((selectors >> (6 - 2 * col)) & 3) == 3 ? 0 : 255;
                    }
                }
                continue;
            }
            for (unsigned ty = 0; ty < tile_height && y + ty < bitmap->height; ++ty) {
                uint8_t *row = texels ? texels + (size_t)(y + ty) * bitmap->width + x : NULL;
                for (unsigned tx = 0; tx < tile_width && x + tx < bitmap->width; ++tx) {
                    const unsigned value = texel_alpha(bitmap, tile, ty * tile_width + tx);
                    if (row) row[tx] = value;
                    if (value > alpha.maximum) alpha.maximum = value;
                    alpha.binary &= value == 0 || value == 255;
                }
            }
        }
    }
    return alpha;
}

/* Only repeated, non-sprite HSF cutouts merit retention. A snapshot always
 * owns its output. Validate every source byte that affects alpha before
 * reuse, even when a model was restored at exactly the same address. */
static BitmapAlpha atlas_alpha(BitmapOpacity *entry, const MaskBitmap *bitmap, unsigned tile_width,
                              unsigned tile_height, unsigned tile_bytes, size_t scan_bytes, uint8_t *out)
{
    const size_t count = (size_t)bitmap->width * bitmap->height;
    const size_t palette_bytes = bitmap->format == 10 ? (size_t)bitmap->palette_size * 2 : 0;
    const size_t raw = scan_bytes + palette_bytes;
    const size_t bytes = raw + count;
    if (!entry || !entry->has_alpha || !out || count < 1024 || bytes > MAX_DECODED_MASK_BYTES)
        return decode_bitmap_alpha(bitmap, tile_width, tile_height, tile_bytes, out);
    if (entry->mask) {
        if (entry->mask_bytes == bytes && !memcmp(entry->mask, bitmap->data, scan_bytes) &&
            (!palette_bytes || !memcmp(entry->mask + scan_bytes, bitmap->palette, palette_bytes))) {
            memcpy(out, entry->mask + raw, count);
            entry->mask_used = bitmap_epoch;
            return entry->alpha;
        }
        drop_decoded_mask(entry);
    }
    const BitmapAlpha alpha = decode_bitmap_alpha(bitmap, tile_width, tile_height, tile_bytes, out);
    if (bytes <= MAX_DECODED_MASK_BYTES - decoded_mask_bytes && (entry->mask = malloc(bytes)) != NULL) {
        decoded_mask_bytes += bytes;
        entry->mask_bytes = (unsigned)bytes;
        entry->mask_used = bitmap_epoch;
        memcpy(entry->mask, bitmap->data, scan_bytes);
        if (palette_bytes) memcpy(entry->mask + scan_bytes, bitmap->palette, palette_bytes);
        memcpy(entry->mask + raw, out, count);
    }
    return alpha;
}

typedef enum { MASK_REJECTED, MASK_ADMITTED, MASK_AT_CAPACITY } MaskAdmission;

static int admissible_alpha(BitmapAlpha alpha, Mp6RtOpacityMask mask)
{
    return alpha.maximum >= mask.reference0 && (mask.reference0 != 1 || alpha.binary);
}

static MaskAdmission atlas_mask(Scene *scene, const MaskBitmap *bitmap, Mp6RtOpacityMask mask,
                                uint64_t asset_epoch, uint32_t generation, int world, uint32_t *index)
{
    Mp6RtSceneSnapshot *snapshot = &scene->snapshot;
    const size_t count = snapshot->opacity_mask_count;
    const size_t start = snapshot->opacity_texel_count;
    uint32_t offset = UINT32_MAX;
    BitmapAlpha alpha = {0};
    for (size_t i = 0; i < count; ++i) {
        const MaskSource *source = &scene->mask_sources[i];
        if (source->asset_epoch != asset_epoch || !same_mask_bitmap(&source->bitmap, bitmap) ||
            (bitmap->sprite && source->generation != generation)) continue;
        const Mp6RtOpacityMask *previous = &snapshot->opacity_masks[i];
        offset = previous->texelOffset;
        alpha = source->alpha;
        if (!admissible_alpha(alpha, mask)) return MASK_REJECTED;
        if (previous->wrapS == mask.wrapS && previous->wrapT == mask.wrapT && previous->filter == mask.filter &&
            previous->reference0 == mask.reference0) {
            *index = i;
            return MASK_ADMITTED;
        }
    }
    /* A sprite's alpha must be tested in its animated sheet rectangle. Keep
     * its ordinary omission on a resource failure, even if another cell is visible. */
    const MaskAdmission capacity = !world || bitmap->sprite ? MASK_REJECTED : MASK_AT_CAPACITY;
    if (offset != UINT32_MAX) {
        if (count == MP6RT_MAX_OPACITY_MASKS || !reserve_surface_atlas(scene, count + 1, start)) return capacity;
    } else {
        unsigned tile_width, tile_height, tile_bytes;
        if (!bitmap_tile_layout(bitmap, &tile_width, &tile_height, &tile_bytes)) return MASK_REJECTED;
        BitmapOpacity *cached = bitmap->sprite ? NULL : bitmap_classification(bitmap, asset_epoch);
        const int known = cached && cached->has_alpha;
        if (known && !admissible_alpha(cached->alpha, mask)) return MASK_REJECTED;
        const size_t tiles_x = (bitmap->width + tile_width - 1) / tile_width;
        const size_t tiles_y = (bitmap->height + tile_height - 1) / tile_height;
        const size_t scan_bytes = tiles_x * tiles_y * tile_bytes;
        if (scan_bytes > bitmap_scan_budget) {
            /* A hard GX cutoff admits any source alpha. At a soft cutoff,
             * only a known binary source or a binary encoding can fall back.
             * An unclassified hard/binary source can temporarily cast opaque
             * even if it decodes as invisible on a later camera with room. */
            const int binary_encoding = bitmap->format == 7 || bitmap->format == 4 || bitmap->format == 9;
            return known || mask.reference0 != 1 || binary_encoding ? capacity : MASK_REJECTED;
        }
        const size_t needed = start + (size_t)bitmap->width * bitmap->height;
        const int room = count < MP6RT_MAX_OPACITY_MASKS && needed <= MP6RT_MAX_OPACITY_TEXELS &&
            reserve_surface_atlas(scene, count + 1, needed);
        if (!room && known) return capacity;
        /* Reuse must not change admission or the original scan-budget fallback. */
        bitmap_scan_budget -= scan_bytes;
        alpha = atlas_alpha(cached, bitmap, tile_width, tile_height, tile_bytes, scan_bytes,
                            room ? scene->surface_atlas->texels + start : NULL);
        if (cached) {
            cached->has_alpha = 1;
            cached->alpha = alpha;
        }
        if (!admissible_alpha(alpha, mask)) return MASK_REJECTED;
        if (!room) return capacity;
        offset = start;
        snapshot->opacity_texel_count = needed;
    }
    mask.texelOffset = offset;
    scene->surface_atlas->masks[count] = mask;
    scene->mask_sources[count] = (MaskSource){*bitmap, asset_epoch, generation, alpha};
    snapshot->opacity_mask_count++;
    *index = count;
    return MASK_ADMITTED;
}

/* These are material assignments on original HSF surfaces. Vary the
 * finish independently of base color, so a dark painted object is still
 * a dielectric and a bright cloth never turns into bare metal. */
static const char *material_bitmap_name(const HSF_OBJECT *object, const HSF_MATERIAL *material)
{
    if (!material->attrNum || !material->attr || !object->mesh.attribute) return "";
    const HSF_BITMAP *map = object->mesh.attribute[material->attr[0]].bitmap;
    return map && map->name ? map->name : "";
}

static uint32_t physical_material(const HSF_OBJECT *object, const HSF_MATERIAL *material)
{
    /* Speak Up paints the model black to hide the answer. A dielectric
     * still has a highlight at zero base color, which would expose the
     * hidden shape. Both the selection and hint scenes use this marker. */
    if (omcurovl == DLL_micquizishidll &&
        !(material->color[0] | material->color[1] | material->color[2])) return 0;
    const char *name = object->name ? object->name : "";
    const char *texture = material_bitmap_name(object, material);
    uint32_t flags = MP6RT_MATERIAL_PBR;
    float roughness = 0.68f;
    /* Fit the width of the GX highlight to a microfacet distribution.
     * The normal lit mode also stores a default exponent. Ignore it. */
    if ((material->vtxMode == 2 || material->vtxMode == 3) && material->hiliteScale > 0)
        roughness = sqrtf(sqrtf(2.0f / (material->hiliteScale + 2.0f)));
    if (omcurovl == DLL_m627dll) {
        /* The padded track edges share the rail texture. */
        if (material->vtxMode == 2 && !strcmp(texture, "waku")) {
            flags |= MP6RT_MATERIAL_METAL;
            roughness = 0.25f;
        } else if (!strcmp(name, "ball200cm") || !strcmp(name, "ball350cm")) {
            roughness = 0.22f;
        } else if (!strcmp(texture, "BLK_a")) {
            roughness = 0.50f;
        }
    } else if (omcurovl == DLL_m650dll) {
        if (!strcmp(texture, "S3_g026tex00")) {
            if (!strncmp(name, "sippo_", 6) || !strcmp(name, "tsukene"))
                flags |= MP6RT_MATERIAL_METAL;
            roughness = !strcmp(name, "www") ? 0.23f : 0.32f;
        } else if (!strcmp(texture, "rock_piller") || !strcmp(texture, "piller")) {
            roughness = 0.90f;
        }
    } else if (omcurovl == DLL_m619dll) {
        if (!strcmp(texture, "ship01")) roughness = 0.36f;
        if (!strcmp(texture, "wbox00") || !strcmp(texture, "taru")) roughness = 0.49f;
    } else if (omcurovl == DLL_m657dll && !strcmp(texture, "rocket00")) {
        roughness = 0.29f;
    } else if (omcurovl == DLL_m607dll && !strcmp(texture, "door_nobu")) {
        flags |= MP6RT_MATERIAL_METAL;
        roughness = 0.30f;
    } else if (omcurovl == DLL_m620dll && !strncmp(name, "cage_g", 6)) {
        flags |= MP6RT_MATERIAL_METAL;
        roughness = 0.38f;
    } else if (omcurovl == DLL_m699dll && !strcmp(name, "Ball")) {
        roughness = 0.55f;
    }
    return flags | (uint32_t)(255.0f * fminf(1.0f, fmaxf(0.08f, roughness)) + 0.5f);
}

/* The private albedo pass strips the original specular stage. Opt in
 * only where that highlight models a surface, never an emissive effect. */
static int replace_gx_highlight(const HSF_OBJECT *object, const HSF_MATERIAL *material)
{
    if (!mp6_rt_pbr_enabled() || material->invAlpha != 0.0f || material->attrNum > 1)
        return 0;
    const char *name = object->name ? object->name : "";
    const char *texture = material_bitmap_name(object, material);
    if (omcurovl == DLL_m627dll)
        return !strcmp(name, "ball200cm") || !strcmp(name, "ball350cm") || !strcmp(texture, "waku");
    if (omcurovl == DLL_m650dll) return !strcmp(texture, "S3_g026tex00");
    if (omcurovl == DLL_m657dll) return !strcmp(name, "rocket") && !strcmp(texture, "rocket00");
    return 0;
}

int mp6_rt_scene_receiver_material(const HU3D_DRAW_OBJ *draw, const HSF_FACE *face,
                                   unsigned draw_flags)
{
    const HU3D_MODEL *model = draw->model;
    const HSF_OBJECT *object = draw->object;
    const HSF_MATERIAL *material = &object->mesh.material[face->mat & 0xFFF];
    const HSF_BUFFER *normal = object->mesh.normal;
    /* A blended caster does not own the depth of the surface behind it. */
    if ((object->flags & MP6_HSF_CUTOUT_CASTER) && (material->pass & 0xF))
        return MP6_RT_RECEIVER_NONE;
    if ((unsigned)material->vtxMode > 5 || (!model->lightBit && !(model->attr & MODEL_LOCAL_LIGHTS)) ||
        !normal || normal->count <= 0 || !normal->data || (draw_flags & DRAW_DIRECT_NBT))
        return MP6_RT_RECEIVER_NONE;
    if ((model->attr & HU3D_ATTR_TOON_MAP) || material->refAlpha != 0.0f)
        return MP6_RT_RECEIVER_NONE;
    const int specular = (material->vtxMode == 2 || material->vtxMode == 3) &&
                         !replace_gx_highlight(object, material);
    if (specular &&
        ((model->attr & HU3D_ATTR_HILITE) || ((object->flags | material->flags) & HSF_MATERIAL_HILITE)))
        return MP6_RT_RECEIVER_NONE;
    const HSF_CONSTDATA *constant = object->constData;
    const uint32_t role = constant ? mp6_rt_surface_role(constant->attr) : 0;
    /* The night windows in Catch You Letter emit light. A letter
     * passing the plaza light can shade a wall but not the lit pane.
     * Only house 01 uses the window half of the chimney texture. */
    if (omcurovl == DLL_m607dll && material->attrNum == 1 && material->attr && object->mesh.attribute) {
        const HSF_BITMAP *map = object->mesh.attribute[material->attr[0]].bitmap;
        if (map && map->name && (!strcmp(map->name, "mado_a_yoru") || !strcmp(map->name, "mado_b_yoru") ||
            (!strcmp(map->name, "mado_entotu_yoru") && object->name && !strcmp(object->name, "ie01"))))
            return MP6_RT_RECEIVER_NONE;
    }
    /* The light in the shop panes comes from inside. Keep the opaque
     * doors as casters and shade their regular wall batches (mode 1). */
    if (omcurovl == DLL_w04dll && role == MP6_RT_CONST_BAKED_LIGHTING &&
        (material->vtxMode == 0 || material->vtxMode == 5))
        return MP6_RT_RECEIVER_NONE;
    /* The signal lenses (mode 2) and lantern panes (mode 0) emit light.
     * Metal strips (mode 1) can still receive shadows. */
    if (omcurovl == DLL_w05dll && role == MP6_RT_CONST_BAKED_LIGHTING &&
        (material->vtxMode == 0 || material->vtxMode == 2))
        return MP6_RT_RECEIVER_NONE;
    if (omcurovl == DLL_w06dll && role == MP6_RT_CONST_BAKED_LIGHTING) {
        /* The face of the time wheel needs one readable hand. Keep
         * shadows on the rim and off the sun and moon illustration.
         * The night lamp also has material zero and is split below. */
        switch (face->mat & 0xFFF) {
        case 0:
            if (object->name && !strcmp(object->name, "cyl738")) return MP6_RT_RECEIVER_NONE;
            break;
        case 1: case 2:
            if (object->name && !strcmp(object->name, "cyl657")) return MP6_RT_RECEIVER_NONE;
            break;
        case 21: case 32: case 35: case 43: case 81: case 84: /* tall windows */
        case 64: case 71: case 74: case 77: /* star windows */
        case 164: /* moon tower */
        case 218: case 223: /* stained glass behind the flames */
            return MP6_RT_RECEIVER_NONE;
        }
    }
    /* Cog Jog's arm shadows are already in the beam's raster color.
     * The beam itself can still cast onto the rest of the machine. */
    if (role == MP6_RT_CONST_PROJECTOR_TINT && omcurovl == DLL_m624dll)
        return MP6_RT_RECEIVER_NONE;
    /* Keep the two-layer ocean and continents in the starting globe's
     * raster color. The other planets have a single texture. */
    if (omcurovl == DLL_s02dll && role == MP6_RT_CONST_SMOOTH_CONVEX && material->attrNum == 2)
        return MP6_RT_RECEIVER_BAKED;
    const int baked = role == MP6_RT_CONST_BAKED_LIGHTING;
    /* Only the two outer floor materials have the contact paint. The
     * light at the center would shade those same contacts a second time.
     * Keep the sloped walls (mode 5) available for the runners' shadows. */
    if (baked && material->vtxMode == 1 && omcurovl == DLL_m633dll)
        return MP6_RT_RECEIVER_NONE;
    if (baked || model->projBit || specular || material->vtxMode == 0 || material->vtxMode == 5) {
        /* Keep the GX raster color for baked art, separate art projections,
         * and native specular highlights even without a highlight texture. */
        return MP6_RT_RECEIVER_BAKED;
    }
    /* Keep the original upward fill in GX. Only visibility uses
     * the overhead direction, so unshadowed colors stay unchanged. */
    if (omcurovl == DLL_w02dll || omcurovl == DLL_s03dll) {
        for (unsigned i = 0; i < MP6_RT_MAX_LIGHTS; ++i) {
            if (!(model->lightBit & (1u << i))) continue;
            if (garage_uplight(&Hu3DGlobalLight[i]) || tower_uplight(&Hu3DGlobalLight[i]))
                return MP6_RT_RECEIVER_BAKED;
        }
    }
    /* Reconstructing the moving riders' lighting leaves seams on folds.
     * Motion Check also dims the entire preview model, even with all
     * shadow hits removed. Trace visibility over the original GX color
     * so the preview's ambient and key light controls still work. */
    if ((omcurovl == DLL_m638dll || omcurovl == DLL_motchkdll) && (model->attr & HU3D_ATTR_SHADOW))
        return MP6_RT_RECEIVER_BAKED;
    return MP6_RT_RECEIVER_RELIGHT;
}

static float capture_ambient(unsigned color, float model, float scene)
{
    const float value = color * (model * scene);
    return (uint8_t)fminf(255.0f, fmaxf(0.0f, value)) / 255.0f;
}

typedef struct MeshBatch {
    Scene *scene;
    int *failed;
    const HU3D_DRAW_OBJ *draw;
    const HuVecF *positions;
    const GXColor *colors;
    const HSF_BUFFER *normals;
    const HuVec2f *texcoords;
    Mtx normal_matrix;
    float texture_matrix[2][4];
    struct {
        const HuVec2f *uv;
        unsigned count;
        float matrix[2][4];
        uint32_t tile, wrap, average;
        int identity;
    } diffuse;
    Mp6RtReceiver receiver;
    Mp6RtCaster caster;
    Mp6RtCaster *caster_run;
    unsigned position_count;
    unsigned color_count;
    unsigned texcoord_count;
    uint32_t mask_index;
    unsigned min_vertex_alpha;
    int receiver_emitted;
} MeshBatch;

/* Mappings use one-based indices so zero always means a constant color.
 * Allocation failure only drops texture detail on the indirect ray. */
static uint32_t reserve_diffuse(Scene *scene, size_t count)
{
    Mp6RtSceneSnapshot *s = &scene->snapshot;
    const size_t needed = s->diffuse_block_count + count;
    if (needed > MP6RT_MAX_DIFFUSE_BLOCKS ||
        (!scene->surface_atlas && !reserve_surface_atlas(scene, 0, 0))) return 0;
    SurfaceAtlas *atlas = scene->surface_atlas;
    if (needed > atlas->diffuse_capacity) {
        size_t capacity = atlas->diffuse_capacity;
        while (capacity < needed) capacity = next_capacity(capacity, MP6RT_MAX_DIFFUSE_BLOCKS);
        mp6rt_diffuse_block *data = realloc(atlas->diffuse, capacity * sizeof(*data));
        if (!data) return 0;
        s->diffuse_blocks = atlas->diffuse = data;
        atlas->diffuse_capacity = capacity;
    }
    const uint32_t first = s->diffuse_block_count + 1;
    s->diffuse_block_count = (uint32_t)needed;
    return first;
}

static uint32_t diffuse_material(MeshBatch *mesh, const HSF_MATERIAL *material, uint64_t asset_epoch,
                                 unsigned lights)
{
    const HSF_OBJECT *object = mesh->draw->object;
    uint32_t linear = 0xffffffu;
    if (material->attrNum) {
        if (!material->attr || !object->mesh.attribute) return 0;
        const HSF_ATTRIBUTE *attr = &object->mesh.attribute[material->attr[0]];
        const HU3D_ATTR_ANIM *anim = attr->animWorkP;
        if (anim && (anim->attr & 1)) return 0; /* A sprite sheet is not a diffuse texture. */
        const HSF_BITMAP *image = anim && (anim->attr & (1 << 3)) ? anim->bitMapPtr : attr->bitmap;
        BitmapOpacity *entry = diffuse_bitmap(image, asset_epoch);
        if (!entry) return 0;
        linear = entry->diffuse & 0xffffffu;
        const HSF_BUFFER *st = object->mesh.st;
        /* Keep the linear mean where TEX0 is not a static UV transform.
         * This also keeps scrolling UVs steady between game ticks. */
        if ((entry->diffuse & (1u << 25)) && material->attrNum == 1 && st && st->data && st->count > 0 &&
            !(anim && (anim->attr & 6u)) && culled_texture_matrix(attr, anim, 0, mesh->diffuse.matrix)) {
            if (entry->diffuse_epoch != bitmap_epoch || !entry->diffuse_first) {
                entry->diffuse_first = reserve_diffuse(mesh->scene, MP6RT_DIFFUSE_TILE_BLOCKS);
                entry->diffuse_epoch = bitmap_epoch;
                if (entry->diffuse_first) {
                    memcpy(mesh->scene->surface_atlas->diffuse + entry->diffuse_first - 1,
                           diffuse_tiles[entry - bitmap_cache], sizeof(diffuse_tiles[0]));
                }
            }
            if (entry->diffuse_first) {
                /* Most diffuse maps use the mesh UVs directly. Test the
                 * transform once per material, including signed zero. */
                const float (*m)[4] = mesh->diffuse.matrix;
                mesh->diffuse.identity = m[0][0] == 1 && m[0][1] == 0 && m[0][2] == 0 && m[0][3] == 0 &&
                                         m[1][0] == 0 && m[1][1] == 1 && m[1][2] == 0 && m[1][3] == 0;
                mesh->diffuse.uv = st->data;
                mesh->diffuse.count = st->count;
                mesh->diffuse.tile = entry->diffuse_first;
                mesh->diffuse.wrap = (attr->wrapS == TRUE ? MP6RT_DIFFUSE_REPEAT_S : 0) |
                                     (attr->wrapT == TRUE ? MP6RT_DIFFUSE_REPEAT_T : 0);
                mesh->diffuse.average = linear;
                linear = 0xffffffu;
            }
        }
    }
    if (material->vtxMode != 5)
        linear = diffuse_modulate(linear, material->color[0], material->color[1], material->color[2]);
    /* A black dielectric can still return a specular reflection. Keep
     * the light slots for valid black materials, never for a failed
     * texture lookup or a sprite sheet rejected above. */
    return linear || mesh->receiver.pbr ? linear | (lights << 24) : 0;
}

static uint32_t reserve_mapping(MeshBatch *mesh, Mp6RtReceiver *receiver, size_t count)
{
    if (!receiver->diffuse || !mesh->diffuse.tile) return 0;
    receiver->diffuseMap = reserve_diffuse(mesh->scene, count);
    if (!receiver->diffuseMap) {
        const uint32_t tint = receiver->diffuse, avg = mesh->diffuse.average;
        receiver->diffuse &= 0xff000000u;
        for (unsigned c = 0; c < 24; c += 8)
            receiver->diffuse |= ((((tint >> c) & 255) * ((avg >> c) & 255) + 127) / 255) << c;
    }
    return receiver->diffuseMap;
}

static void diffuse_mapping(const MeshBatch *mesh, uint32_t id, const uint16_t indices[3])
{
    mp6rt_diffuse_block record = {{0, 0, 0, mesh->diffuse.wrap | (id - mesh->diffuse.tile)}};
    for (unsigned i = 0; i < 3; ++i) {
        if (indices[i] >= mesh->diffuse.count) goto fallback;
        const HuVec2f st = mesh->diffuse.uv[indices[i]];
        float u = st.x, v = st.y;
        if (!mesh->diffuse.identity) {
            const float (*m)[4] = mesh->diffuse.matrix;
            u = m[0][0] * st.x + m[0][1] * st.y + m[0][2] + m[0][3];
            v = m[1][0] * st.x + m[1][1] * st.y + m[1][2] + m[1][3];
        }
        u *= 1024.0f;
        v *= 1024.0f;
        if (!(u >= -32768 && u <= 32767 && v >= -32768 && v <= 32767)) goto fallback;
        const int s = (int)(u + copysignf(0.5f, u));
        const int t = (int)(v + copysignf(0.5f, v));
        record.word[i] = (uint16_t)s | ((uint32_t)(uint16_t)t << 16);
    }
    mesh->scene->surface_atlas->diffuse[id - 1] = record;
    return;
fallback:
    mesh->scene->surface_atlas->diffuse[id - 1] = (mp6rt_diffuse_block){{mesh->diffuse.average, 0, 0, 0}};
}

static int capture_normal(const MeshBatch *mesh, unsigned index, float output[3], float local[3])
{
    if (index >= (unsigned)mesh->normals->count) return 0;
    HuVecF normal;
    if (mesh->draw->model->hsf->cenvNum) {
        normal = mesh->normals->positions[index];
    } else {
        const int8_t *xyz = (const int8_t *)mesh->normals->data + index * 3;
        normal = (HuVecF){xyz[0], xyz[1], xyz[2]};
    }
    /* Both packed GX normals and skinned float normals use the inverse
     * transpose of the same final model-view matrix that transforms positions. */
    if (local) {
        local[0] = normal.x;
        local[1] = normal.y;
        local[2] = normal.z;
    }
    transform(mesh->normal_matrix, &normal, 0, output);
    return normalize(output);
}

static void emit_triangle(MeshBatch *mesh, HSF_FACE_INDEX a, HSF_FACE_INDEX b, HSF_FACE_INDEX c)
{
    if (a.vertex == b.vertex || b.vertex == c.vertex || c.vertex == a.vertex) return;
    const HSF_FACE_INDEX index[3] = {a, b, c};
    Mp6RtTriangle triangle;
    Mp6RtMaskedTriangle masked = {.maskIndex = mesh->mask_index};
    Mp6RtReceiver receiver = mesh->receiver;
    unsigned flags = mesh->caster.flags;
    if (mesh->min_vertex_alpha) {
        for (unsigned vertex = 0; vertex < 3; ++vertex) {
            const unsigned color = (uint16_t)index[vertex].color;
            if (color < mesh->color_count && mesh->colors[color].a >= mesh->min_vertex_alpha) continue;
            if (!mesh->caster.authored_opacity) return;
            /* Stock projected casters use constant material opacity, but a
             * blended vertex cannot cast into world lighting or receive it. */
            flags |= MP6_RT_CASTER_AUTHORED_ONLY;
            masked.maskIndex = MP6_RT_OPAQUE_MASK;
            receiver = (Mp6RtReceiver){0};
            break;
        }
    }
    if (receiver.diffuse && mesh->min_vertex_alpha) {
        const GXColor *ca = &mesh->colors[(uint16_t)a.color];
        const GXColor *cb = &mesh->colors[(uint16_t)b.color];
        const GXColor *cc = &mesh->colors[(uint16_t)c.color];
        receiver.diffuse = diffuse_modulate(receiver.diffuse, (ca->r + cb->r + cc->r + 1) / 3,
                                          (ca->g + cb->g + cc->g + 1) / 3, (ca->b + cb->b + cc->b + 1) / 3);
    }
    Mp6RtReplayTriangle replay;
    Scene *scene = mesh->scene;
    const int replay_capture = scene->replay_capture == REPLAY_TRACKED;
    if (replay_capture) memset(&replay, 0, sizeof(replay));
    for (unsigned vertex = 0; vertex < 3; ++vertex) {
        const unsigned position = (uint16_t)index[vertex].vertex;
        const unsigned normal = (uint16_t)index[vertex].normal;
        if (position >= mesh->position_count) return;
        const HuVecF *local = &mesh->positions[position];
        float *xyz = triangle.position[vertex];
        transform(mesh->draw->matrix, local, 1, xyz);
        if (!isfinite(xyz[0]) || !isfinite(xyz[1]) || !isfinite(xyz[2])) return;
        if (masked.maskIndex != MP6_RT_OPAQUE_MASK) {
            const unsigned st = (uint16_t)index[vertex].st;
            if (st >= mesh->texcoord_count) return;
            const HuVec2f uv = mesh->texcoords[st];
            for (unsigned axis = 0; axis < 2; ++axis) {
                const float *row = mesh->texture_matrix[axis];
                masked.uv[vertex][axis] = row[0] * uv.x + row[1] * uv.y + row[2] + row[3];
                if (!isfinite(masked.uv[vertex][axis])) return;
            }
            if (replay_capture) {
                replay.uv[vertex][0] = uv.x;
                replay.uv[vertex][1] = uv.y;
            }
        }
        if (replay_capture) {
            replay.position_index[vertex] = position;
            replay.normal_index[vertex] = normal;
            replay.position[vertex][0] = local->x;
            replay.position[vertex][1] = local->y;
            replay.position[vertex][2] = local->z;
        }
        if (mp6_rt_needs_normal(&receiver) &&
            !capture_normal(mesh, normal, receiver.normal[vertex], replay_capture ? replay.normal[vertex] : NULL))
            mp6_rt_reject_normal(&receiver);
    }
    Mp6RtSceneSnapshot *snapshot = &scene->snapshot;
    if (!reserve_triangles(scene, snapshot->triangle_count + 1)) {
        *mesh->failed = 1;
        return;
    }
    if ((snapshot->masked_triangles || masked.maskIndex != MP6_RT_OPAQUE_MASK) &&
        !reserve_masked_triangles(scene)) {
        *mesh->failed = 1;
        return;
    }
    reserve_replay_triangles(scene, snapshot->triangle_count + 1);
    if (!mesh->caster_run || mesh->caster_run->flags != flags) {
        if (!reserve_casters(scene, snapshot->caster_count + 1)) {
            *mesh->failed = 1;
            return;
        }
        mesh->caster_run = &scene->casters[snapshot->caster_count++];
        *mesh->caster_run = mesh->caster;
        mesh->caster_run->first_triangle = snapshot->triangle_count;
        mesh->caster_run->flags = flags;
    }
    ++mesh->caster_run->triangle_count;
    const size_t triangle_index = snapshot->triangle_count++;
    if (scene->replay_capture == REPLAY_TRACKED) scene->replay_triangles[triangle_index] = replay;
    scene->geometry.triangles[triangle_index] = triangle;
    if (snapshot->masked_triangles)
        scene->geometry.masked_triangles[triangle_index] = masked;
    if (reserve_mapping(mesh, &receiver, 1)) {
        const uint16_t st[3] = {(uint16_t)a.st, (uint16_t)b.st, (uint16_t)c.st};
        diffuse_mapping(mesh, receiver.diffuseMap, st);
    }
    scene->geometry.receivers[triangle_index] = receiver;
    if (receiver.attenuation & MP6RT_RECEIVER_AUTHORED_SHADOW)
        snapshot->has_authored_shadow_receivers = 1;
    else if (receiver.attenuation & MP6RT_RECEIVER_SHADOW_ONLY)
        snapshot->has_shadow_only_receivers = 1;
    mesh->receiver_emitted |= receiver.lightMask != 0;
}

static void emit_face(MeshBatch *mesh, const HSF_FACE *face)
{
    /* Match MDFaceDraw's position order and Aurora's GX quad diagonal. */
    const unsigned type = face->type & 7;
    const HSF_FACE_INDEX *indices = face->index;
    if (type == 3) {
        emit_triangle(mesh, indices[0], indices[2], indices[3]);
        emit_triangle(mesh, indices[3], indices[1], indices[0]);
        return;
    }
    emit_triangle(mesh, indices[0], indices[2], indices[1]);
    if (type == 4) {
        HSF_FACE_INDEX a = indices[2], b = indices[1];
        for (unsigned i = 0; i < face->strip.count && !*mesh->failed; ++i) {
            const HSF_FACE_INDEX c = face->strip.data[i];
            if (i & 1) emit_triangle(mesh, a, b, c);
            else emit_triangle(mesh, b, a, c);
            a = b;
            b = c;
        }
    }
}

void mp6_rt_scene_capture_shadow_model(const HU3D_DRAW_OBJ *draw)
{
    ShadowOnlyGeometry *geometry = shadow_only_capture;
    if (!geometry || geometry->failed) return;
    const HSF_OBJECT *object = draw->object;
    const HSF_CONSTDATA *constant = object->constData;
    const HSF_BUFFER *vertices = object->mesh.vertex;
    if (!constant || !(constant->attr & (1u << 10)) || raster_only_mesh(constant) ||
        (constant->attr & MP6_RT_CONST_RECEIVER_ONLY) || !vertices || vertices->count <= 0 ||
        !vertices->data) return;
    if (shadow_only_replace_geometry) {
        geometry->replaced_caster = 1;
        return;
    }
    const HuVecF *positions = mp6_ground_vertices(draw->model, draw->object);
    if (!positions) return;
    const int model = (int)(draw->model - Hu3DData);
    /* A shadow-only follower (m660) fades with its visible leader. */
    const float fade = mp6_widescreen_native_fade_model(model);
    if (fade <= 0.0f) return;
    const HSF_BUFFER *faces = object->mesh.face;
    const HSF_FACE *face = faces->faces;
    int remaining = faces->count;
    unsigned flags = MP6_RT_CASTER_AUTHORED_SHADOW | MP6_RT_CASTER_AUTHORED_ONLY |
                     MP6_RT_CASTER_PROJECTOR_ONLY;
    for (int batch = 0; remaining > 0 && !geometry->failed; ++batch) {
        const unsigned type = face->type & 7;
        const int count = type == 4 ? 1 : constant->drawData[batch].polyCnt;
        if (count <= 0 || count > remaining) return;
        const int material = face->mat & 0xfff;
        const float inverse_alpha = mp6_widescreen_faded_inv_alpha(
            object->mesh.material[material].invAlpha, fade);
        const uint8_t opacity = isfinite(inverse_alpha)
            ? (uint8_t)(255.0f * fminf(1.0f, fmaxf(0.0f, 1.0f - inverse_alpha))) : 0;
        if (type >= 2 && type <= 4 && opacity) {
            MeshBatch mesh = {
                .scene = &geometry->scene,
                .failed = &geometry->failed,
                .draw = draw,
                .positions = positions,
                .position_count = (unsigned)vertices->count,
                .mask_index = MP6_RT_OPAQUE_MASK,
                .caster = {
                    .model = model,
                    .generation = mp6_fi_model_generation(model),
                    .material = material,
                    .flags = flags,
                    .replay_position = UINT32_MAX,
                    .replay_texture = UINT32_MAX,
                    .position_array = (uintptr_t)positions,
                    .authored_opacity = opacity,
                },
            };
            for (int i = 0; i < count && !geometry->failed; ++i) emit_face(&mesh, &face[i]);
        }
        face += count;
        remaining -= count;
    }
}

void mp6_rt_scene_capture_shadow_grid(int model, const float matrix[3][4], const void *points,
                                     int rows, int columns, uint8_t intensity, const char *name)
{
    /* Hu3D defers hook functions until after the individual shadow model
     * brackets close. The projector and the hook's model ID are still live. */
    const unsigned required = HU3D_ATTR_HOOKFUNC | HU3D_ATTR_MOTION_OFF | HU3D_ATTR_SHADOW;
    if ((unsigned)model >= HU3D_MODEL_MAX || (Hu3DData[model].attr & required) != required ||
        !authored_shadows_active() || !matrix || !points || !intensity || rows < 2 || columns < 2 ||
        rows > INT16_MAX / columns) return;
    ShadowOnlyGeometry *geometry = active_shadow_only_geometry();
    if (!geometry || geometry->failed) return;
    /* The hook writes a final R8 intensity, unlike a mesh's material alpha.
     * DXR applies the projector level at composite time. Avoid applying it
     * twice and cap at full coverage for this projector. */
    const unsigned level = Hu3DShadow->color.a;
    if (!level) return;
    const uint8_t opacity = intensity >= level ? 255 : (intensity * 255u + level / 2) / level;
    HU3D_DRAW_OBJ draw = {.model = &Hu3DData[model]};
    memcpy(draw.matrix, matrix, sizeof(draw.matrix));
    MeshBatch mesh = {
        .scene = &geometry->scene,
        .failed = &geometry->failed,
        .draw = &draw,
        .positions = points,
        .position_count = (unsigned)(rows * columns),
        .mask_index = MP6_RT_OPAQUE_MASK,
        .caster = {
            .model = model,
            .generation = mp6_fi_model_generation(model),
            .flags = MP6_RT_CASTER_AUTHORED_SHADOW | MP6_RT_CASTER_AUTHORED_ONLY |
                     MP6_RT_CASTER_PROJECTOR_ONLY,
            .replay_position = UINT32_MAX,
            .replay_texture = UINT32_MAX,
            /* The temporary vertex vector is reallocated every frame. */
            .position_array = (uintptr_t)Hu3DData[model].hookData,
            .authored_opacity = opacity,
        },
    };
    (void)name;
    for (int row = 0; row < rows - 1 && !geometry->failed; ++row) {
        for (int col = 0; col < columns - 1 && !geometry->failed; ++col) {
            const int i = row * columns + col;
            const HSF_FACE_INDEX a = {.vertex = i}, b = {.vertex = i + columns};
            const HSF_FACE_INDEX c = {.vertex = i + 1}, d = {.vertex = i + columns + 1};
            emit_triangle(&mesh, a, b, c);
            if (!geometry->failed) emit_triangle(&mesh, c, b, d);
        }
    }
}

static int rigid_append_triangle(const MeshBatch *mesh,
                                  HSF_FACE_INDEX a, HSF_FACE_INDEX b, HSF_FACE_INDEX c)
{
    if (a.vertex == b.vertex || b.vertex == c.vertex || c.vertex == a.vertex) return 1;
    const HSF_FACE_INDEX corners[3] = {a, b, c};
    RigidTriangle triangle = {0};
    for (unsigned i = 0; i < 3; ++i) {
        const unsigned p = (uint16_t)corners[i].vertex;
        const unsigned n = (uint16_t)corners[i].normal;
        if (p >= mesh->position_count) return 1;
        const HuVecF position = mesh->positions[p];
        if (!(fabsf(position.x) < 1.0e8f && fabsf(position.y) < 1.0e8f &&
              fabsf(position.z) < 1.0e8f)) return 0;
        triangle.position[i] = position;
        triangle.position_index[i] = (uint16_t)p;
        triangle.normal_index[i] = (uint16_t)n;
        triangle.st_index[i] = (uint16_t)corners[i].st;
        if (mesh->normals && mesh->normals->data && n < (unsigned)mesh->normals->count) {
            memcpy(triangle.normal[i], (const int8_t *)mesh->normals->data + n * 3, 3);
            triangle.valid_normal |= 1u << i;
        }
    }
    rigid_triangles[rigid_triangle_count++] = triangle;
    return 1;
}

static const RigidTemplate *rigid_find_template(MeshBatch *mesh, const HSF_FACE *faces, size_t count)
{
    const HU3D_DRAW_OBJ *draw = mesh->draw;
    const HSF_BUFFER *face_buffer = draw->object->mesh.face;
    const uintptr_t base = face_buffer ? (uintptr_t)face_buffer->faces : 0;
    const uintptr_t start = (uintptr_t)faces;
    if (!base || start < base || (start - base) % sizeof(*faces)) return NULL;
    const size_t skip = (start - base) / sizeof(*faces);
    if (face_buffer->count <= 0 || skip > (size_t)face_buffer->count ||
        count > (size_t)face_buffer->count - skip)
        return NULL;

    const uint64_t owner = mp6_widescreen_rigid_rt_epoch(draw->model, draw->object);
    if (!owner) return NULL;
    if (owner != rigid_owner) {
        /* An asset may retire between draws. Finish any already queued rows
         * before recycling their local templates under the new certificate. */
        if (mesh->scene->rigid_batch_count) return NULL;
        memset(rigid_templates, 0, sizeof(rigid_templates));
        rigid_triangle_count = 0;
        rigid_owner = owner;
    }
    for (unsigned row = 0; row < 3; ++row)
        for (unsigned col = 0; col < 4; ++col)
            if (!(fabsf(draw->matrix[row][col]) < 1.0e8f)) return NULL;

    const void *normals = mesh->normals ? mesh->normals->data : NULL;
    if (mesh->normals && mesh->normals->count < 0) return NULL;
    const unsigned normal_count = mesh->normals ? mesh->normals->count : 0;
    const uintptr_t hash = (start >> 3) ^ ((uintptr_t)mesh->positions >> 6);
    RigidTemplate *entry = NULL;
    /* Nearby slots handle colliding ranges without retiring a live template. */
    for (unsigned probe = 0; probe < 4; ++probe) {
        RigidTemplate *slot = &rigid_templates[((hash ^ (hash >> 11)) + probe) & (RIGID_TEMPLATE_SLOTS - 1)];
        if (!slot->faces) {
            /* Build only if the same certified range is drawn more than once. */
            *slot = (RigidTemplate){
                .faces = faces, .positions = mesh->positions, .normals = normals,
                .face_count = (unsigned)count, .position_count = mesh->position_count,
                .normal_count = normal_count,
            };
            return NULL;
        }
        if (slot->faces == faces && slot->positions == mesh->positions && slot->normals == normals &&
            slot->face_count == count && slot->position_count == mesh->position_count &&
            slot->normal_count == normal_count) {
            entry = slot;
            break;
        }
    }
    if (!entry) return NULL;
    if (entry->built) return entry->count ? entry : NULL;
    entry->built = 1;

    const size_t first = rigid_triangle_count;
    size_t end = first;
    unsigned max_color_index = 0;
    for (size_t i = 0; i < count; ++i) {
        const HSF_FACE *face = &faces[i];
        const unsigned type = face->type & 7;
        if (type < 2 || type > 4) return NULL;
        size_t triangles = type == 3 ? 2 : 1;
        if (type == 4) {
            const unsigned extra = face->strip.count;
            if (extra >= MAX_RIGID_TEMPLATE_TRIANGLES || (extra && !face->strip.data)) return NULL;
            triangles += extra;
        }
        if (triangles > MAX_RIGID_TEMPLATE_TRIANGLES - end) return NULL;
        end += triangles;
        for (unsigned v = 0; v < (type == 3 ? 4u : 3u); ++v) {
            const unsigned color = (uint16_t)face->index[v].color;
            if (color > max_color_index) max_color_index = color;
        }
    }
    size_t capacity = rigid_triangle_capacity;
    if (end > capacity) {
        while (capacity < end) capacity = next_capacity(capacity, MAX_RIGID_TEMPLATE_TRIANGLES);
        RigidTriangle *triangles = realloc(rigid_triangles, capacity * sizeof(*triangles));
        if (!triangles) return NULL;
        rigid_triangles = triangles;
        rigid_triangle_capacity = capacity;
    }
    for (size_t i = 0; i < count; ++i) {
        const HSF_FACE *face = &faces[i];
        const unsigned type = face->type & 7;
        const HSF_FACE_INDEX *indices = face->index;
        if (type == 3) {
            if (!rigid_append_triangle(mesh, indices[0], indices[2], indices[3]) ||
                !rigid_append_triangle(mesh, indices[3], indices[1], indices[0]))
                goto invalid_template;
            continue;
        }
        if (!rigid_append_triangle(mesh, indices[0], indices[2], indices[1]))
            goto invalid_template;
        if (type == 4) {
            /* Same continuation winding as emit_face. Rejected triangles
             * still advance the strip window and parity. */
            HSF_FACE_INDEX a = indices[2], b = indices[1];
            for (unsigned j = 0; j < face->strip.count; ++j) {
                const HSF_FACE_INDEX c = face->strip.data[j];
                const unsigned color = (uint16_t)c.color;
                if (color > max_color_index) max_color_index = color;
                if (!(j & 1 ? rigid_append_triangle(mesh, a, b, c) :
                               rigid_append_triangle(mesh, b, a, c)))
                    goto invalid_template;
                a = b;
                b = c;
            }
        }
    }
    entry->max_color_index = max_color_index;
    entry->first = first;
    entry->count = rigid_triangle_count - first;
    return entry->count ? entry : NULL;

invalid_template:
    /* No deferred ranges can refer to rows appended by this failed build. */
    rigid_triangle_count = first;
    return NULL;
}

/* The opaque template has no dynamic UV data. Stop writing local normals at
 * the same corner as the ordinary emitter when a receiver becomes invalid. */
static int rigid_receiver_normals(const RigidTriangle *local, const float matrix[3][4],
                                  Mp6RtReceiver *receiver, Mp6RtReplayTriangle *replay)
{
    for (unsigned i = 0; i < 3; ++i) {
        if (!(local->valid_normal & (1u << i))) return 0;
        const int8_t *xyz = local->normal[i];
        const HuVecF normal = {xyz[0], xyz[1], xyz[2]};
        if (replay) {
            replay->normal[i][0] = normal.x;
            replay->normal[i][1] = normal.y;
            replay->normal[i][2] = normal.z;
        }
        transform(matrix, &normal, 0, receiver->normal[i]);
        if (!normalize(receiver->normal[i])) return 0;
    }
    return 1;
}

static int rigid_queue_batch(MeshBatch *mesh, const HSF_FACE *face, size_t count)
{
    /* Animated vertex colors are live on this draw, not in the immutable template. */
    if ((mesh->receiver.diffuse && mesh->min_vertex_alpha) || mesh->mask_index != MP6_RT_OPAQUE_MASK ||
        mesh->caster.flags & (MP6_RT_CASTER_CAMERA_CULLED | MP6_RT_CASTER_UI |
                              MP6_RT_CASTER_AUTHORED_ONLY | MP6_RT_CASTER_PROJECTOR_ONLY) ||
        mesh->positions != mesh->draw->object->mesh.vertex->data)
        return 0;
    const RigidTemplate *record = rigid_find_template(mesh, face, count);
    if (!record) return 0;
    if (mesh->min_vertex_alpha) {
        if (record->max_color_index >= mesh->color_count) return 0;
        /* Color arrays may change between draws. Any translucent entry uses the
         * ordinary emitter, which preserves its per-triangle caster role. */
        for (unsigned c = 0; c <= record->max_color_index; ++c)
            if (mesh->colors[c].a < mesh->min_vertex_alpha) return 0;
    }
    Scene *scene = mesh->scene;
    if (scene->rigid_batch_count == scene->rigid_batch_capacity) {
        const size_t capacity = next_capacity(scene->rigid_batch_capacity, MAX_CASTERS);
        if (capacity <= scene->rigid_batch_capacity) return 0;
        RigidBatch *jobs = realloc(scene->rigid_batches, capacity * sizeof(*jobs));
        if (!jobs) return 0;
        scene->rigid_batches = jobs;
        scene->rigid_batch_capacity = capacity;
    }

    Mp6RtSceneSnapshot *snapshot = &scene->snapshot;
    const size_t first = snapshot->triangle_count, end = first + record->count;
    if (!reserve_triangles(scene, end) || !reserve_casters(scene, snapshot->caster_count + 1) ||
        (snapshot->masked_triangles && !reserve_masked_triangles(scene)))
        return 0;
    if (scene->replay_capture == REPLAY_TRACKED &&
        (!snapshot->replay_triangles || end > scene->replay_capacity)) return 0;
    /* Reserve the range now to keep the original caster and triangle order.
     * Subsequent raster/scene draws and seal workers use disjoint rows. */
    RigidBatch *job = &scene->rigid_batches[scene->rigid_batch_count++];
    *job = (RigidBatch){
        .receiver = mesh->receiver, .source = record->first, .destination = first, .count = record->count,
        .capture_replay = scene->replay_capture == REPLAY_TRACKED,
    };
    memcpy(job->view, mesh->draw->matrix, sizeof(job->view));
    memcpy(job->normal, mesh->normal_matrix, sizeof(job->normal));
    /* Resolve the live HSF texcoords here. Workers only see the immutable
     * packed mappings and their original triangle order. */
    if (reserve_mapping(mesh, &job->receiver, job->count)) {
        for (size_t i = 0; i < job->count; ++i)
            diffuse_mapping(mesh, job->receiver.diffuseMap + (uint32_t)i,
                            rigid_triangles[job->source + i].st_index);
    }

    /* Return the legacy receiver type before GX builds its material passes,
     * including the all-invalid-normal case and its light-slot rollback. */
    if (job->receiver.lightMask) {
        if (job->receiver.attenuation & MP6RT_RECEIVER_AUTHORED_SHADOW) {
            mesh->receiver_emitted = 1;
            snapshot->has_authored_shadow_receivers = 1;
        } else {
            for (size_t i = 0; i < job->count; ++i) {
                Mp6RtReceiver receiver = job->receiver;
                if (rigid_receiver_normals(&rigid_triangles[job->source + i],
                                           job->normal, &receiver, NULL)) {
                    mesh->receiver_emitted = 1;
                    if (receiver.attenuation & MP6RT_RECEIVER_SHADOW_ONLY)
                        snapshot->has_shadow_only_receivers = 1;
                    break;
                }
            }
        }
    }

    Mp6RtCaster *caster = &scene->casters[snapshot->caster_count++];
    *caster = mesh->caster;
    caster->first_triangle = first;
    caster->triangle_count = record->count;
    snapshot->triangle_count = end;
    return 1;
}

static void rigid_emit_jobs(int index, void *context)
{
    Scene *scene = context;
    const size_t first = (size_t)index * RIGID_BATCHES_PER_JOB;
    const size_t end = first + RIGID_BATCHES_PER_JOB < scene->rigid_batch_count
        ? first + RIGID_BATCHES_PER_JOB : scene->rigid_batch_count;
    for (size_t n = first; n < end; ++n) {
        const RigidBatch *job = &scene->rigid_batches[n];
        Mp6RtReplayTriangle *const replay_data = job->capture_replay && scene->snapshot.replay_triangles
            ? scene->replay_triangles : NULL;
        for (size_t i = 0; i < job->count; ++i) {
            const RigidTriangle *local = &rigid_triangles[job->source + i];
            const size_t row = job->destination + i;
            Mp6RtReplayTriangle *replay = replay_data ? &replay_data[row] : NULL;
            if (replay) {
                *replay = (Mp6RtReplayTriangle){0};
                memcpy(replay->position, local->position, sizeof(replay->position));
                memcpy(replay->position_index, local->position_index, sizeof(replay->position_index));
                memcpy(replay->normal_index, local->normal_index, sizeof(replay->normal_index));
            }
            Mp6RtReceiver receiver = job->receiver;
            if (receiver.diffuseMap) receiver.diffuseMap += (uint32_t)i;
            if (mp6_rt_needs_normal(&receiver) && !rigid_receiver_normals(local, job->normal, &receiver, replay))
                mp6_rt_reject_normal(&receiver);
            scene->geometry.receivers[row] = receiver;
            for (unsigned v = 0; v < 3; ++v)
                transform(job->view, &local->position[v], 1, scene->geometry.triangles[row].position[v]);
            if (scene->snapshot.masked_triangles)
                scene->geometry.masked_triangles[row] = (Mp6RtMaskedTriangle){.maskIndex = MP6_RT_OPAQUE_MASK};
        }
    }
}

#define receiver_diag(draw, reason) ((void)0)

static int enclosure_panel(const HSF_OBJECT *object, unsigned attr, int material)
{
    if (attr & MP6_RT_CONST_AO_ONLY) return 1;
    if (!(attr & MP6_RT_CONST_MIXED_ENCLOSURE) || !object->name) return 0;
    /* Lab Brats shares a mesh between the maze posts and the blue
     * backdrop above them. TESTwall uses slot 0 on the fourth floor
     * and slot 2 elsewhere. Keep light on the actors below the rim. */
    if (material == 0) return !strcmp(object->name, "4F");
    if (material == 2)
        return !strcmp(object->name, "1F") || !strcmp(object->name, "2F") ||
               !strcmp(object->name, "3F") || !strcmp(object->name, "5F");
    /* The course uses iseZI02 and iseki_kabe1T for the roof. Keep the
     * walls, floor (38-42) and finish star (45) in the light path. */
    if (material == 43 || material == 44) return !strcmp(object->name, "iseki13");
    /* Only 616stage007 is the shell on the studio's mixed mesh. */
    return material == 28 && !strcmp(object->name, "vertex");
}

static int hidden_serving_piece(const HU3D_DRAW_OBJ *draw)
{
    const HU3D_MODEL *model = draw->model;
    const char *name = draw->object->name;
    if (!name) return 0;
    /* Each group of lids starts 800 units above its trays and first
     * enters the kitchen at step 9 of 30, at 800 * (1 - (9/30)^2). */
    if (model->pos.y > 728.0f && !strcmp(name, "m680_cover")) return 1;
    /* The tray animation holds at exactly 5 while the food is hidden.
     * The tiny remaining geometry can still catch soft or ambient rays.
     * Keep the same tray and lid shadows for both possible contents. */
    return model->motWork.time == 5.0f && (!strcmp(name, "m680_cake") || !strcmp(name, "m680_bom"));
}

/* The two coincident faces of the pop-up have opposite winding and
 * different alpha masks. Match the side visible to the perspective
 * camera so the back cannot shadow the front or extend its outline.
 * Each half folds separately with the page. Test each planar face
 * using the same first triangle order as emit_face. */
static int book_card_visible(const MeshBatch *mesh, const HSF_FACE *face)
{
    const unsigned last = (face->type & 7) == 3 ? 3 : 1;
    const unsigned order[] = {0, 2, last};
    float p[3][3];
    for (unsigned i = 0; i < 3; ++i) {
        const unsigned v = (uint16_t)face->index[order[i]].vertex;
        if (v >= mesh->position_count) return 0;
        transform(mesh->draw->matrix, &mesh->positions[v], 1, p[i]);
    }
    const float *a = p[0], *b = p[1], *c = p[2];
    return a[0] * (b[1] * c[2] - b[2] * c[1]) +
           a[1] * (b[2] * c[0] - b[0] * c[2]) +
           a[2] * (b[0] * c[1] - b[1] * c[0]) > 0.0f;
}

static int submit(const HU3D_DRAW_OBJ *draw, const HSF_FACE *face, int face_count, float inverse_alpha,
                  unsigned draw_flags, uint32_t replay_position, int culled, int culled_world)
{
    const unsigned type = face->type & 7;
    if (face_count <= 0 || type < 2 || type > 4 || !mp6_rt_scene_perspective_draw()) {
        receiver_diag(draw, 1);
        return 0;
    }
    const HSF_OBJECT *object = draw->object;
    const HSF_CONSTDATA *constant = object->constData;
    if (omcurovl == DLL_m620dll || omcurovl == DLL_m639dll ||
        omcurovl == DLL_m664dll || omcurovl == DLL_m672dll ||
        omcurovl == DLL_mgmrenshodll || omcurovl == DLL_mgmtournamentdll) {
        face_count = mp6_widescreen_native_batch(object, face, face_count);
        if (!face_count) return 0;
    }
    /* Money Belt renders the item and its mask into the two scanner
     * textures before drawing the room. The same item on layer 2 is
     * real and must still cast when the player opens the box. */
    if (omcurovl == DLL_m622dll && draw->model->layerNo < 2) return 0;
    if (omcurovl == DLL_m680dll && hidden_serving_piece(draw)) return 0;
    /* Shadow sprites and attachment markers cannot occlude even in AO-only mode. */
    if (!constant || raster_only_mesh(constant) || mp6_ao_background_surface(draw)) {
        receiver_diag(draw, 2);
        return 0;
    }
    const int receiver_only = (constant->attr & MP6_RT_CONST_RECEIVER_ONLY) != 0;
    if (receiver_only && (culled || !mp6_rt_lighting_active())) return 0;
    const int model = (int)(draw->model - Hu3DData);
    const int material_id = face->mat & 0xFFF;
    const HSF_DATA *hsf = draw->model->hsf;
    const HSF_MATERIAL *material = &object->mesh.material[material_id];
    const int ui = mp6_rt_scene_ui_draw(draw);
    const uint8_t authored_opacity = mp6_rt_scene_casts_projected_shadow(draw) && isfinite(inverse_alpha)
        ? (uint8_t)(255.0f * fminf(1.0f, fmaxf(0.0f, 1.0f - inverse_alpha))) : 0;
    int projected_receiver = !culled && mp6_rt_scene_projected_receiver(draw);
    if (!projected_receiver) receiver_diag(draw, culled ? 3 : 4);
    const int material_eligible = (!culled || culled_world) && (!ui || projected_receiver) &&
        world_material(draw, material, inverse_alpha, culled);
    int world = !ui && material_eligible;
    if (projected_receiver && !material_eligible) receiver_diag(draw, 5);
    projected_receiver &= material_eligible;
    if (!world && !projected_receiver && !authored_opacity) return 0;
    const uint32_t generation = mp6_fi_model_generation(model);
    const uint64_t asset_epoch = mp6_fi_model_asset_epoch();
    /* Projector-only batches use constant opacity. A projector that
     * respects cutouts shares the world geometry's texture masks. */
    int opaque = (!world && !projected_receiver) || opaque_material(object, material, asset_epoch);
    MaskBitmap bitmap;
    Mp6RtOpacityMask mask;
    float culled_uv[2][4] = {{0}};
    if (!opaque && !masked_material(draw, material, &bitmap, &mask, culled ? culled_uv : NULL)) {
        if (projected_receiver) receiver_diag(draw, 6);
        if (!authored_opacity) return 0;
        opaque = 1;
        world = projected_receiver = 0;
    }
    unsigned flags = ui ? MP6_RT_CASTER_UI : 0;
    if (receiver_only) flags |= MP6_RT_CASTER_RECEIVER_ONLY;
    if (authored_opacity) flags |= MP6_RT_CASTER_AUTHORED_SHADOW;
    /* Snow Brawl draws a fan directly below each live throw at Y=3.
     * Cannonball Fun's layer 3 holds the vehicles, riders and shots.
     * Its results projector takes over when the ground sprites end.
     * Sumo of Doom-o places both cars on layer 2. The chassis and
     * wheels project together. A separate world shadow of the seated
     * driver would leave a detached spot beside that contact.
     * Verbal Assault also seats its players and attaches the side
     * panels to projected vehicles. On foot they project separately.
     * Mowtown mounts its engine and blades inside the projected mower.
     * They can shade the frame without casting again onto the turf.
     * Stamp By Me bakes the stage and conveyor shadows into floor01.
     * The belts and letters can still shade each other. The courier
     * and its parcel on layer 4 cast their own moving floor shadow. */
    if ((omcurovl == DLL_m626dll && object->name && !strcmp(object->name, "ball")) ||
        (omcurovl == DLL_m613dll && draw->model->layerNo == 1 && !authored_opacity && object->name &&
         (!strcmp(object->name, "engin") || !strcmp(object->name, "ha"))) ||
        (omcurovl == DLL_m614dll && draw->model->layerNo == 3 && !authored_opacity) ||
        (omcurovl == DLL_m649dll && (draw->model->layerNo == 1 || draw->model->layerNo == 2) &&
         !authored_opacity) ||
        (omcurovl == DLL_m653dll && draw->model->layerNo == 2 && !authored_opacity) ||
        (omcurovl == DLL_m665dll && (draw->model->attr & HU3D_ATTR_HOOK) && !authored_opacity))
        flags |= MP6_RT_CASTER_NATIVE_CONTACT;
    /* Both rink events draw a rotating, height-scaled marker below
     * each coin. Keep its world shadow off the projected ice. Other
     * board turns use the same coin mesh without the rink projector. */
    if (omcurovl == DLL_w04dll && object->name && !strcmp(object->name, "coin") &&
        authored_shadows_active())
        flags |= MP6_RT_CASTER_NATIVE_CONTACT;
    const HSF_BUFFER *vertex = object->mesh.vertex;
    const HSF_BUFFER *color = object->mesh.color;
    if (!vertex || vertex->count <= 0 || !vertex->data) return 0;
    MeshBatch mesh = {
        .failed = &capture_failed,
        .draw = draw,
        .positions = mp6_ground_vertices(draw->model, draw->object),
        .colors = color ? color->colors : NULL,
        .normals = object->mesh.normal,
        .position_count = (unsigned)vertex->count,
        .color_count = color && color->colors && color->count > 0 ? (unsigned)color->count : 0,
        .mask_index = MP6_RT_OPAQUE_MASK,
        .min_vertex_alpha = material->vtxMode == 5 && (world || projected_receiver)
            ? (object->flags & MP6_HSF_SOLID_ALPHA_253 ? 253u : 255u) : 0,
    };
    uint32_t replay_texture = UINT32_MAX;
    if (!opaque) {
        if (culled) memcpy(mesh.texture_matrix, culled_uv, sizeof(culled_uv));
        if (culled || mp6_fi_rt_texture_transform(mesh.texture_matrix, &replay_texture)) {
            mesh.texcoords = object->mesh.st->data;
            mesh.texcoord_count = object->mesh.st->count;
        } else {
            if (!authored_opacity) return 0;
            world = projected_receiver = 0;
            opaque = 1;
        }
    }
    if (!mesh.positions) return 0;
    if (!capture) {
        capture = new_scene(capture_camera, 0);
        if (!capture) {
            capture_failed = 1;
            return 0;
        }
        /* A deferred tick can record position and texture ordinals even when
         * it will only be decoded once. Keep those keys for the material pass. */
        if (!mp6_fi_rt_pose_needed()) capture->replay_capture = REPLAY_DISABLED;
        capture->snapshot.global_illumination = mp6_rt_lighting_active() && mp6_rt_gi_enabled();
        /* Size this camera's new buffers before writing geometry. If the
         * estimate cannot be allocated, emit_triangle still grows on demand. */
        reserve_triangles(capture, previous_triangle_count[capture_camera]);
        memcpy(reference_view, Hu3DCameraMtx, sizeof(reference_view));
    } else if (memcmp(reference_view, Hu3DCameraMtx, sizeof(reference_view)) != 0) {
        /* Separate view spaces in one depth epoch cannot share a single AS. */
        capture_failed = 1;
        return 0;
    }
    mesh.scene = capture;
    if (capture->replay_capture == REPLAY_UNTRACKED &&
        (replay_position != UINT32_MAX || replay_texture != UINT32_MAX))
        capture->replay_capture = REPLAY_TRACKED;
    if (!opaque) {
        const MaskAdmission admission = atlas_mask(capture, &bitmap, mask, asset_epoch, generation, world,
                                                  &mesh.mask_index);
        /* A supported world cutout at capacity retains the default opaque
         * mask. Only rejected materials leave the world ray geometry. */
        if (admission == MASK_REJECTED) {
            if (!authored_opacity) return 0;
            world = projected_receiver = 0;
        }
    }
    const unsigned proxy = shadow_proxy_slots[model].proxy;
    /* Tally Me Banana switches off both the host and his shadow disc
     * above the stage. A direct shadow on a barrel would reveal his
     * arrival before he reaches the game's projection height. */
    if (omcurovl == DLL_m674dll && proxy && !authored_opacity)
        flags |= MP6_RT_CASTER_NATIVE_CONTACT;
    /* In Boo'd Off the Stage only the player carried off in the
     * results shot moves from layer 1 to layer 4. The floor already
     * projects the pair together. A second shadow from the stage
     * light leaves detached shoes crossing the back gate. */
    const int carried = omcurovl == DLL_m660dll && draw->model->layerNo == 4 &&
                        (draw->model->attr & HU3D_ATTR_SHADOW);
    /* Only the gameplay projector should draw the airborne silhouette.
     * A second shadow from an angled light would mark a different spot. */
    if (world && (carried || enclosure_panel(object, constant->attr, material_id) ||
                  (proxy && shadow_proxy_role[proxy - 1] == PROXY_WARNING)))
        flags |= MP6_RT_CASTER_AO_ONLY;
    if (!world && !ui) flags |= MP6_RT_CASTER_AUTHORED_ONLY;
    if (culled && world) flags |= MP6_RT_CASTER_CAMERA_CULLED;
    if (culled && world && (draw_flags & MP6_RT_DRAW_HINT_RASTER_EXCLUDED))
        flags |= MP6_RT_CASTER_RASTER_EXCLUDED;

    /* The already projected surface still occludes other geometry. A
     * second lighting composite would replace or double its GX shadow. */
    const uint32_t role = mp6_rt_surface_role(constant->attr);
    const int native_projector = projected_receiver && role == MP6_RT_CONST_NATIVE_PROJECTOR;
    if (native_projector) projected_receiver = 0;
    /* A receiver marked for the stock map needs the game's projector even
     * when its material supports relighting. A scene light can put the
     * silhouette somewhere else, or miss the playfield altogether. */
    const int projector = projected_receiver && capture_authored_shadow_camera(&capture->snapshot);
    if (projected_receiver && !projector) receiver_diag(draw, 8);
    /* A caster supplied by another layer doesn't change the receiver's
     * lighting. Only shadow proxies require the separate world light pass. */
    const int proxy_lighting = shadow_only_for_camera && !shadow_only_for_camera->later_layer;
    int receiver_kind = !native_projector && !culled && world && mp6_rt_lighting_active() &&
        !(projector && (draw->model->projBit || proxy_lighting))
        ? mp6_rt_scene_receiver_material(draw, face, draw_flags) : MP6_RT_RECEIVER_NONE;
    if (projector && receiver_kind == MP6_RT_RECEIVER_RELIGHT) receiver_kind = MP6_RT_RECEIVER_NONE;
    const unsigned previous_lights = light_mask;
    unsigned fill = 0;
    const int gx_scale2 = lbl_802C0184 || (draw->model->attr & (1u << 28));
    if (receiver_kind != MP6_RT_RECEIVER_NONE && PSMTXInvXpose(draw->matrix, mesh.normal_matrix))
        mesh.receiver.lightMask = capture_lights(draw->model, &fill);
    if (!mesh.receiver.lightMask) receiver_kind = MP6_RT_RECEIVER_NONE;

    /* Preserve the raster lighting and shadows from independent blockers.
     * On this receiver the helper uses only the projector for casters
     * shared between the scene lights and the authored shadow. */
    if (projector) {
        receiver_kind = MP6_RT_RECEIVER_AUTHORED;
        mesh.receiver.attenuation = MP6RT_RECEIVER_SHADOW_ONLY | MP6RT_RECEIVER_AUTHORED_SHADOW;
        /* Crate and Peril aims both shadow cameras upward through the
         * floor. Players and spiked shells are on its far side. */
        if (omcurovl == DLL_m632dll)
            mesh.receiver.attenuation |= MP6RT_RECEIVER_PROJECTED_REVERSE;
        if (omcurovl == DLL_m635dll)
            mesh.receiver.attenuation |= MP6RT_RECEIVER_PROJECTED_CUTOUT;
        /* A runner's projected silhouette crosses the headlights. Resolve
         * the road shadow before compositing the additive cones. */
        if (omcurovl == DLL_m644dll && role == MP6_RT_CONST_PROJECTOR_TINT)
            mesh.receiver.attenuation |= MP6RT_RECEIVER_PROJECTED_EDGE_AA;
        /* Keep the contact edge on the choice pads, Endurance Alley's
         * path and Mount Duel's tiers before compositing the foreground.
         * Check the setup so a foot can leave an empty map cleanly. */
        if ((omcurovl == DLL_m662dll || omcurovl == DLL_mgmrenshodll ||
             omcurovl == DLL_mgmtournamentdll) &&
            role == MP6_RT_CONST_CAPTURE_INPUT && !ui && mp6_rt_stock_map())
            mesh.receiver.attenuation |= MP6RT_RECEIVER_PROJECTED_CONTACT;
        unsigned world_lights = mesh.receiver.lightMask;
        if (!world_lights && world && proxy_lighting)
            world_lights = capture_lights(draw->model, &fill);
        world_lights &= ~fill;
        /* In Pitifall only material zero is the horizontal star. Taking
         * a derivative of its raster depth can tilt the normal slightly
         * toward the tangent light and project wedges across the star. */
        if (role == MP6_RT_CONST_PROJECTOR_LIGHT_ONLY &&
            (omcurovl != DLL_m655dll || material_id == 0)) world_lights = 0;
        mesh.receiver.lightMask = world_lights ? world_lights : 1;
        if (world_lights) mesh.receiver.attenuation |= MP6RT_RECEIVER_PROJECTED_WORLD_SHADOW;
        /* Retain contrast when the projector's shadow falls under a
         * wall, rail or conveyor. In Fruit Talktail, rising pillars
         * shade the other fruit tiles on layer 5. The caller's stand
         * on layer 2 has its own lighting. */
        if (world_lights && (omcurovl == DLL_m608dll || omcurovl == DLL_m610dll ||
                             omcurovl == DLL_m614dll || omcurovl == DLL_m615dll || omcurovl == DLL_m626dll ||
                             omcurovl == DLL_m627dll || omcurovl == DLL_m629dll ||
                             omcurovl == DLL_m630dll || omcurovl == DLL_m653dll ||
                             omcurovl == DLL_m666dll || omcurovl == DLL_m672dll || omcurovl == DLL_m680dll ||
                             (omcurovl == DLL_m670dll && draw->model->layerNo == 5)))
            mesh.receiver.attenuation |= MP6RT_RECEIVER_PROJECTED_FILL;
        /* With a 50% or lighter projection, taking the darker shadow
         * still loses the contact in shade. This happens below the
         * balcony and answer paddles in Odd Card Out, on the night
         * road in Verbal Assault, under Control Shtick's gloves, under
         * the dusters in Dust 'til Dawn and at the raised edge of the
         * plaza in Catch You Letter. Pokey Punch-out uses a 30% shadow
         * for both the players and the stacks beside the fallen column.
         * Hyper Sniper's side props shade the outer two podiums and
         * can hide even their stronger player contacts. */
        if (world_lights && (omcurovl == DLL_m602dll || omcurovl == DLL_m607dll || omcurovl == DLL_m613dll ||
                             omcurovl == DLL_m621dll || omcurovl == DLL_m634dll || omcurovl == DLL_m646dll ||
                             omcurovl == DLL_m665dll ||
                             omcurovl == DLL_m681dll))
            mesh.receiver.attenuation |= MP6RT_RECEIVER_PROJECTED_FILL | MP6RT_RECEIVER_PROJECTED_OVER_SHADE;
        /* In Garden Grab a passing creature crosses the doorway's shade,
         * and the players stand behind the rising carrots. Keep the 80%
         * day shadow and apply the lighter 30% night shadow over shade. */
        if (world_lights && omcurovl == DLL_m635dll) {
            mesh.receiver.attenuation |= MP6RT_RECEIVER_PROJECTED_FILL;
            if ((constant->attr & HU3D_CONST_SHADOW_MAP_TPLVL) && constant->shadowAlpha < 128)
                mesh.receiver.attenuation |= MP6RT_RECEIVER_PROJECTED_OVER_SHADE;
        }
        mesh.receiver.ambient[0] = constant->attr & HU3D_CONST_SHADOW_MAP_TPLVL
            ? constant->shadowAlpha / 255.0f : 1.0f;
        mesh.receiver.ambient[1] = ui ? 0.25f : 0.0f;
        /* Snowflake Lake's night rink rises 30 units above the player
         * plane. Start just below the dome along the projector ray to
         * include boots and hems inside the ice, even at its outer edge.
         * The daytime rink is flat. */
        if (omcurovl == DLL_w04dll && !ui && role == MP6_RT_CONST_PROJECTOR_TINT) {
            mesh.receiver.ambient[1] = -36.0f;
            if (world_lights)
                mesh.receiver.attenuation |= MP6RT_RECEIVER_PROJECTED_FILL | MP6RT_RECEIVER_PROJECTED_OVER_SHADE;
        }
        /* Authored receivers store opacity, UI class or ray offset, and emitter aim distance. */
        mesh.receiver.ambient[2] = capture->snapshot.authored_shadow_aim_distance;
        /* A 2.5 degree projector blurs across the gap between cage spokes,
         * the rocket in Lunar-tics or an airborne bomb in Verbal Assault.
         * Keep a half-degree source through landing. */
        if ((shadow_only_for_camera && shadow_only_for_camera->landing_targets) ||
            omcurovl == DLL_m657dll || omcurovl == DLL_m665dll)
            mesh.receiver.ambient[2] *= 0.2f;
    } else if (receiver_kind != MP6_RT_RECEIVER_NONE) {
        if (receiver_kind == MP6_RT_RECEIVER_BAKED) {
            mesh.receiver.attenuation = MP6RT_RECEIVER_SHADOW_ONLY;
            /* A second silhouette on the solid surface would move away
             * from the projected contact drawn just above it. */
            if ((omcurovl == DLL_m614dll &&
                 (role == MP6_RT_CONST_BAKED_LIGHTING || role == MP6_RT_CONST_PROJECTOR_TINT)) ||
                ((omcurovl == DLL_m657dll || omcurovl == DLL_m661dll) &&
                 role == MP6_RT_CONST_BAKED_LIGHTING))
                mesh.receiver.attenuation |= MP6RT_RECEIVER_NATIVE_CONTACT;
        } else {
            mesh.receiver.ambient[0] = capture_ambient(material->litColor[0], draw->model->ambR, lbl_802C0190);
            mesh.receiver.ambient[1] = capture_ambient(material->litColor[1], draw->model->ambG, lbl_802C018C);
            mesh.receiver.ambient[2] = capture_ambient(material->litColor[2], draw->model->ambB, lbl_802C0188);
            mesh.receiver.attenuation = MP6_RT_ATTENUATION_SPOT;
            /* The albedo pass omits the lit GX shine stage so that bright
             * texture channels are not clipped before lighting. Restore it
             * only on the replacement color, never on baked or projected art. */
            if (gx_scale2) mesh.receiver.attenuation |= MP6RT_RECEIVER_COLOR_SCALE_2;
        }
        /* The clear daytime rink shows the fossil below it. Don't
         * project the players and marked coins a second time onto
         * the bones. The rim, snowmen and lamps remain independent. */
        if (omcurovl == DLL_w04dll && authored_shadows_active() &&
            material->attrNum == 1 && material->attr && object->mesh.attribute) {
            const HSF_BITMAP *map = object->mesh.attribute[material->attr[0]].bitmap;
            if (map && map->name && !strcmp(map->name, "s3b04t18"))
                mesh.receiver.attenuation |= MP6RT_RECEIVER_NATIVE_CONTACT;
        }
        /* The numbered minigame overlays are contiguous in ovl_table.h.
         * Don't rotate the stage key or spend a GX slot on a camera light.
         * Keep this off projected receivers, which use the same bit for
         * their authored shadow blend. */
        if (omcurovl >= DLL_m601dll && omcurovl <= DLL_m681dll && mp6_hsf_actor(draw) &&
            !(draw->model->attr & (HU3D_ATTR_REFLECT_MODEL | HU3D_ATTR_ZWRITE_OFF | HU3D_ATTR_ZCMP_OFF)) &&
            !(object->flags & (MP6_HSF_BACKGROUND | MP6_HSF_WATER)))
            mesh.receiver.attenuation |= MP6RT_RECEIVER_CHARACTER_FILL;
        mesh.receiver.attenuation |= fill << MP6RT_RECEIVER_FILL_SHIFT;
    }
    const int physical = capture->snapshot.global_illumination && world && mp6_rt_pbr_enabled();
    /* The shiny balls use smooth normals on a faceted mesh. At grazing
     * angles a reflection can hit the next polygon of the same sphere.
     * Keep the rider, chain, teeth and every other ball as real blockers. */
    const int glossy_ball = physical && object->name && material->vtxMode == 2 &&
        ((omcurovl == DLL_m627dll &&
          (!strcmp(object->name, "ball200cm") || !strcmp(object->name, "ball350cm"))) ||
         (omcurovl == DLL_m650dll && !strcmp(object->name, "www") &&
          !strcmp(material_bitmap_name(object, material), "S3_g026tex00")));
    if ((role == MP6_RT_CONST_SMOOTH_CONVEX && receiver_kind != MP6_RT_RECEIVER_NONE) || glossy_ball) {
        unsigned owner = (unsigned)model + 1u;
        /* Several planets share a model but each uses a distinct material.
         * Only reject the receiving planet's own triangles. */
        if (omcurovl == DLL_s02dll) owner += (unsigned)material_id * HU3D_MODEL_MAX;
        if (omcurovl == DLL_staffdll && object->name) {
            for (unsigned i = 1; credits_globe[i]; ++i) {
                if (strcmp(object->name, credits_globe[i])) continue;
                owner += i * HU3D_MODEL_MAX;
                break;
            }
        }
        mesh.receiver.attenuation |= owner << MP6RT_RECEIVER_CONVEX_OWNER_SHIFT;
    }
    if (!world && !authored_opacity && receiver_kind == MP6_RT_RECEIVER_NONE) return 0;
    if (physical && (receiver_kind == MP6_RT_RECEIVER_RELIGHT || !receiver_only))
        mesh.receiver.pbr = physical_material(object, material);
    if (capture->snapshot.global_illumination && world && !receiver_only &&
        !(flags & MP6_RT_CASTER_AO_ONLY)) {
        const int indirect_only = !mesh.receiver.lightMask ||
                                  (mesh.receiver.attenuation & MP6RT_RECEIVER_AUTHORED_SHADOW);
        const int kind = indirect_only ? mp6_rt_scene_receiver_material(draw, face, draw_flags) : receiver_kind;
        if (!indirect_only || (kind != MP6_RT_RECEIVER_NONE && PSMTXInvXpose(draw->matrix, mesh.normal_matrix))) {
            const unsigned lights = indirect_only ? remember_diffuse_lights(draw->model)
                                                  : mesh.receiver.lightMask & ~fill;
            /* Keep the same direct-light energy when the reflector leaves
             * the view. A projector uses this bit for its world shadow. */
            if (physical && indirect_only && gx_scale2 && kind == MP6_RT_RECEIVER_RELIGHT &&
                !(mesh.receiver.attenuation & MP6RT_RECEIVER_AUTHORED_SHADOW))
                mesh.receiver.attenuation |= MP6RT_RECEIVER_COLOR_SCALE_2;
            if (lights) mesh.receiver.diffuse = diffuse_material(&mesh, material, asset_epoch, lights);
        }
    }
    mesh.caster = (Mp6RtCaster){
        .model = model,
        .generation = generation,
        .material = material_id,
        .flags = flags,
        .replay_position = replay_position,
        .replay_texture = replay_texture,
        .position_array = (uintptr_t)mesh.positions,
        .normal_array = hsf->cenvNum && mesh.normals ? (uintptr_t)mesh.normals->data : 0,
        .authored_opacity = authored_opacity,
    };
    /* Lift Leapers combines the two glowing goal stars (146 vertices
     * each) with the solid rails and signs in the same opaque material.
     * Faces from the two sets are interleaved, but no face spans both. */
    if (omcurovl == DLL_m618dll && mesh.position_count == 622 && object->name &&
        !strcmp(object->name, "4st_obj00")) {
        for (int i = 0; i < face_count && !capture_failed; ++i)
            if ((uint16_t)face[i].index[0].vertex >= 292) emit_face(&mesh, &face[i]);
    } else if (omcurovl == DLL_w06dll && role == MP6_RT_CONST_BAKED_LIGHTING &&
               mesh.position_count == 34 && object->name && !strcmp(object->name, "cube538")) {
        /* Both glowing quads share a single atlas and draw with the
         * pillar and roof. Keep every triangle in the caster silhouette. */
        const Mp6RtReceiver housing = mesh.receiver;
        for (int i = 0; i < face_count && !capture_failed; ++i) {
            int pane = (face[i].type & 7) == 3;
            for (int j = 0; pane && j < 4; ++j)
                pane = (unsigned)(face[i].index[j].vertex - 15) < 6;
            mesh.receiver = pane ? (Mp6RtReceiver){0} : housing;
            emit_face(&mesh, &face[i]);
        }
    } else if (omcurovl == DLL_miraclebookdll && role == MP6_RT_CONST_SMOOTH_CONVEX) {
        for (int i = 0; i < face_count && !capture_failed; ++i)
            if (book_card_visible(&mesh, &face[i])) emit_face(&mesh, &face[i]);
    } else if (!rigid_queue_batch(&mesh, face, (unsigned)face_count))
        for (int i = 0; i < face_count && !capture_failed; ++i) emit_face(&mesh, &face[i]);
    /* Invalid per-vertex normals or rejected faces can leave this batch
     * without a receiver. No emitted triangle can reference its new slots. */
    if (!mesh.receiver_emitted) light_mask = previous_lights;
    return !capture_failed && mesh.receiver_emitted ? receiver_kind : MP6_RT_RECEIVER_NONE;
}

int mp6_rt_scene_submit(const HU3D_DRAW_OBJ *draw, const HSF_FACE *face, int face_count,
                        float inverse_alpha, unsigned draw_flags, uint32_t replay_position)
{
    return submit(draw, face, face_count, inverse_alpha, draw_flags, replay_position, 0, 0);
}

void mp6_rt_scene_submit_culled_caster(const HU3D_DRAW_OBJ *draw, const HSF_FACE *face, int face_count,
                                      float inverse_alpha, unsigned draw_flags, int world)
{
    submit(draw, face, face_count, inverse_alpha, draw_flags, UINT32_MAX, 1, world);
}


enum { FRUSTUM_PLANES = 6 };

/* An upper bound on motion into each plane, for rays running backward from
 * a caster to the camera. Enclose all of the shader's 2.5-degree soft samples.
 * A point or spot light does not provide a single direction for this test. */
static int directional_plane_rates(const Mp6RtLight *light, const double normals[FRUSTUM_PLANES][3],
                                   const double lengths[FRUSTUM_PLANES], double rates[FRUSTUM_PLANES])
{
    if (light->kind != MP6_RT_LIGHT_DIRECTIONAL) return 0;
    const float *direction = light->direction;
    const double norm = sqrt((double)direction[0] * direction[0] + (double)direction[1] * direction[1] +
                             (double)direction[2] * direction[2]);
    if (!(norm > 0.0) || !isfinite(norm)) return 0;
    /* Slightly round outward from kDirectionalEmitterCos in the DXR shader. */
    const double cosine = 0.9990482, sine = 0.0436200;
    for (unsigned i = 0; i < FRUSTUM_PLANES; ++i) {
        const double *n = normals[i];
        const double dot = (n[0] * direction[0] + n[1] * direction[1] + n[2] * direction[2]) /
            (norm * lengths[i]);
        const double axial = fmin(1.0, fmax(-1.0, dot));
        const double limit = axial >= cosine ? 1.0 : axial * cosine + sqrt(1.0 - axial * axial) * sine;
        rates[i] = lengths[i] * (limit + 0.00001);
    }
    return 1;
}

static int caster_reaches_frustum(const Mp6RtTriangle *triangles, size_t count, double tan_x, double tan_y,
                                 double near, double far, const double lengths[FRUSTUM_PLANES],
                                 const double rates[MP6_RT_MAX_LIGHTS][FRUSTUM_PLANES], size_t light_count)
{
    float lower[3], upper[3];
    memcpy(lower, triangles->position[0], sizeof(lower));
    memcpy(upper, lower, sizeof(upper));
    for (size_t triangle = 0; triangle < count; ++triangle) {
        for (unsigned v = 0; v < 3; ++v) {
            const float *p = triangles[triangle].position[v];
            for (unsigned axis = 0; axis < 3; ++axis) {
                if (p[axis] < lower[axis]) lower[axis] = p[axis];
                if (p[axis] > upper[axis]) upper[axis] = p[axis];
            }
        }
    }
    /* Per-plane support of the view-space bounds. Each plane independently
     * gets the most favorable point in the box, so rejection is conservative. */
    double sides[FRUSTUM_PLANES] = {
        -lower[2] - near, upper[2] + far,
        upper[0] - lower[2] * tan_x, -lower[0] - lower[2] * tan_x,
        upper[1] - lower[2] * tan_y, -lower[1] - lower[2] * tan_y,
    };
    int ao_possible = 1;
    for (unsigned i = 0; i < FRUSTUM_PLANES; ++i) {
        sides[i] += 2.0 * lengths[i]; /* Raster surface matching tolerance. */
        if (sides[i] + (MP6_RT_AO_RADIUS + MP6_RT_AO_ORIGIN_BIAS) * lengths[i] < 0.0)
            ao_possible = 0;
    }
    if (ao_possible) return 1;
    for (size_t light = 0; light < light_count; ++light) {
        double start = 0.0, end = far * MP6_RT_DIRECT_RANGE_SCALE;
        /* A ray must admit one shared travel distance for all six planes. */
        for (unsigned i = 0; i < FRUSTUM_PLANES && start <= end; ++i) {
            const double rate = rates[light][i];
            if (rate > 0.0) start = fmax(start, -sides[i] / rate);
            else if (rate < 0.0) end = fmin(end, -sides[i] / rate);
            else if (sides[i] < 0.0) end = -1.0;
        }
        if (start <= end) return 1;
    }
    return 0;
}

static void prune_culled_casters(Scene *scene, const Mp6AoView *view, unsigned width, unsigned height)
{
    Mp6RtSceneSnapshot *snapshot = &scene->snapshot;
    const double vp_width = (double)width * view->viewport[2], vp_height = (double)height * view->viewport[3];
    if (!snapshot->light_count || !(vp_width >= 1.0) || !(vp_height >= 1.0)) return;
    /* Outward viewport rounding can add half a pixel, temporal jitter another
     * half, and the 4x MSAA depth sample up to 3/8 pixel. Allow 1.5 pixels. */
    const double tan_x = (double)view->projection[0] * view->projection[1] * (1.0 + 3.0 / vp_width);
    const double tan_y = (double)view->projection[0] * (1.0 + 3.0 / vp_height);
    const double near = view->projection[2], far = view->projection[3];
    if (!(tan_x > 0.0 && tan_y > 0.0 && far > near && near > 0.0) ||
        !isfinite(tan_x) || !isfinite(tan_y) || !isfinite(far)) return;
    const double normals[FRUSTUM_PLANES][3] = {
        {0, 0, -1}, {0, 0, 1}, {1, 0, -tan_x}, {-1, 0, -tan_x}, {0, 1, -tan_y}, {0, -1, -tan_y},
    };
    const double nx = hypot(1.0, tan_x), ny = hypot(1.0, tan_y);
    const double lengths[FRUSTUM_PLANES] = {1, 1, nx, nx, ny, ny};
    double rates[MP6_RT_MAX_LIGHTS][FRUSTUM_PLANES];
    for (size_t light = 0; light < snapshot->light_count; ++light)
        if (!directional_plane_rates(&snapshot->lights[light], normals, lengths, rates[light])) return;

    size_t write_caster = 0, write_triangle = 0;
    for (size_t i = 0; i < snapshot->caster_count; ++i) {
        Mp6RtCaster caster = scene->casters[i];
        const size_t first = caster.first_triangle, count = caster.triangle_count;
        const unsigned keep_roles = MP6_RT_CASTER_AUTHORED_SHADOW | MP6_RT_CASTER_AUTHORED_ONLY |
            MP6_RT_CASTER_QA_OBJECT | MP6_RT_CASTER_TWILA_STAFF | MP6_RT_CASTER_TWILA_BODY;
        if ((caster.flags & MP6_RT_CASTER_CAMERA_CULLED) && !(caster.flags & keep_roles) &&
            !caster_reaches_frustum(snapshot->triangles + first, count, tan_x, tan_y, near, far,
                                    lengths, rates, snapshot->light_count)) continue;
        if (first != write_triangle) {
            Mp6RtWritableGeometry *g = &scene->geometry;
            memmove(g->triangles + write_triangle, g->triangles + first, count * sizeof(*g->triangles));
            memmove(g->receivers + write_triangle, g->receivers + first, count * sizeof(*g->receivers));
            if (snapshot->masked_triangles)
                memmove(g->masked_triangles + write_triangle, g->masked_triangles + first,
                        count * sizeof(*g->masked_triangles));
            if (snapshot->replay_triangles)
                memmove(scene->replay_triangles + write_triangle, scene->replay_triangles + first,
                        count * sizeof(*scene->replay_triangles));
        }
        caster.first_triangle = write_triangle;
        scene->casters[write_caster++] = caster;
        write_triangle += count;
    }
    snapshot->triangle_count = write_triangle;
    snapshot->caster_count = write_caster;
}

/* Trap Ease Artist parks the cages above the projector's near plane and
 * moves a flat disc at half their height. Keep the game's landing target
 * and impact timing, but trace the bars, rim and cap at that target. The
 * visible copy still supplies AO at its actual height. */
static int warning_model(int proxy)
{
    if ((unsigned)proxy >= HU3D_MODEL_MAX || shadow_proxy_role[proxy] != PROXY_WARNING) return -1;
    return (int)shadow_proxy_slots[proxy].caster - 1;
}

static int append_warning_shape(Scene *scene, Mp6RtCaster *warning, size_t live_count)
{
    const int model = warning_model(warning->model);
    if (model < 0) return 0;
    Mp6RtSceneSnapshot *snapshot = &scene->snapshot;
    const float dy = Hu3DData[warning->model].pos.y - Hu3DData[model].pos.y;
    const float offset[3] = {reference_view[0][1] * dy, reference_view[1][1] * dy, reference_view[2][1] * dy};
    for (size_t i = 0; i < live_count; ++i) {
        const Mp6RtCaster *live = &scene->casters[i];
        if (live->model != model) continue;
        for (size_t t = 0; t < live->triangle_count; ++t) {
            const size_t dst = snapshot->triangle_count++;
            const size_t src = live->first_triangle + t;
            Mp6RtTriangle *out = &scene->geometry.triangles[dst];
            const Mp6RtTriangle *in = &scene->geometry.triangles[src];
            for (unsigned v = 0; v < 3; ++v)
                for (unsigned a = 0; a < 3; ++a)
                    out->position[v][a] = in->position[v][a] + offset[a];
            scene->geometry.receivers[dst] = (Mp6RtReceiver){0};
            if (snapshot->masked_triangles)
                scene->geometry.masked_triangles[dst] = scene->geometry.masked_triangles[src];
        }
    }
    /* If the active camera did not submit the cage, retain the stock cue. */
    if (snapshot->triangle_count == warning->first_triangle) return 0;
    warning->triangle_count = snapshot->triangle_count - warning->first_triangle;
    return 1;
}

static int has_live_caster(const Scene *scene, size_t live_count, const uint8_t *present,
                           const Mp6RtCaster *caster)
{
    if ((unsigned)caster->model >= HU3D_MODEL_MAX || !present[caster->model]) return 0;
    if (omcurovl != DLL_m632dll) return 1;
    /* Crate and Peril moves its camera between a player's face and
     * body draws. A face in the floor view cannot stand in for the rest
     * of that model. Keep live geometry for each mesh already drawn. */
    for (size_t i = 0; i < live_count; ++i) {
        const Mp6RtCaster *live = &scene->casters[i];
        if (live->model == caster->model && (live->flags & MP6_RT_CASTER_AUTHORED_SHADOW) &&
            live->position_array == caster->position_array && live->material == caster->material)
            return 1;
    }
    return 0;
}

static int append_shadow_only_casters(Scene *scene)
{
    Mp6RtSceneSnapshot *snapshot = &scene->snapshot;
    if (!snapshot->has_authored_shadow_receivers) return 1;
    if (!shadow_only_for_camera) return 1;
    const Scene *source = &shadow_only_for_camera->scene;
    if (!source->snapshot.triangle_count) return 1;
    /* A pane can already contain some of the players. Prefer those live
     * batches for interpolation and append only the missing silhouettes. */
    uint8_t present[HU3D_MODEL_MAX] = {0};
    size_t triangle_count = source->snapshot.triangle_count;
    size_t caster_count = source->snapshot.caster_count;
    if (shadow_only_for_camera->later_layer) {
        for (size_t i = 0; i < snapshot->caster_count; ++i) {
            const Mp6RtCaster *caster = &scene->casters[i];
            if ((caster->flags & MP6_RT_CASTER_AUTHORED_SHADOW) && (unsigned)caster->model < HU3D_MODEL_MAX)
                present[caster->model] = 1;
        }
        for (size_t i = 0; i < source->snapshot.caster_count; ++i) {
            const Mp6RtCaster *caster = &source->casters[i];
            if (has_live_caster(scene, snapshot->caster_count, present, caster)) {
                triangle_count -= caster->triangle_count;
                --caster_count;
            }
        }
        if (!caster_count) return 1;
        split_projector_overlay = omcurovl;
    }
    Mtx projector_to_world, projector_to_view;
    if (!PSMTXInverse(Hu3DShadow->lookAtMtx, projector_to_world)) return 0;
    PSMTXConcat(reference_view, projector_to_world, projector_to_view);

    const size_t first_triangle = snapshot->triangle_count;
    const size_t first_caster = snapshot->caster_count;
    if (shadow_only_for_camera->landing_targets) {
        for (size_t i = 0; i < source->snapshot.caster_count; ++i) {
            const int proxy = source->casters[i].model;
            const int model = warning_model(proxy);
            if (model < 0 || present[proxy]) continue;
            size_t count = 0;
            for (size_t j = 0; j < first_caster; ++j)
                if (scene->casters[j].model == model) count += scene->casters[j].triangle_count;
            if (count) triangle_count = triangle_count - source->casters[i].triangle_count + count;
        }
    }
    if (!reserve_triangles(scene, first_triangle + triangle_count) ||
        !reserve_casters(scene, first_caster + caster_count) ||
        (snapshot->masked_triangles && !reserve_masked_triangles(scene))) return 0;
    reserve_replay_triangles(scene, first_triangle + triangle_count);
    if (snapshot->replay_triangles)
        memset(scene->replay_triangles + first_triangle, 0, triangle_count * sizeof(*scene->replay_triangles));
    for (size_t i = 0; i < source->snapshot.caster_count; ++i) {
        Mp6RtCaster caster = source->casters[i];
        if (has_live_caster(scene, first_caster, present, &caster)) continue;
        const size_t begin = caster.first_triangle;
        caster.first_triangle = snapshot->triangle_count;
        if (shadow_only_for_camera->landing_targets && append_warning_shape(scene, &caster, first_caster)) {
            scene->casters[snapshot->caster_count++] = caster;
            continue;
        }
        scene->casters[snapshot->caster_count++] = caster;
        for (size_t j = 0; j < caster.triangle_count; ++j) {
            const size_t index = snapshot->triangle_count++;
            const Mp6RtTriangle *input = &source->geometry.triangles[begin + j];
            Mp6RtTriangle *output = &scene->geometry.triangles[index];
            for (unsigned vertex = 0; vertex < 3; ++vertex) {
                const float *position = input->position[vertex];
                const HuVecF point = {position[0], position[1], position[2]};
                transform(projector_to_view, &point, 1, output->position[vertex]);
            }
            scene->geometry.receivers[index] = (Mp6RtReceiver){0};
            if (snapshot->masked_triangles)
                scene->geometry.masked_triangles[index] = (Mp6RtMaskedTriangle){.maskIndex = MP6_RT_OPAQUE_MASK};
        }
    }
    return 1;
}

Mp6RtSceneSnapshot *mp6_rt_scene_take(const Mp6AoView *view, unsigned target_width, unsigned target_height)
{
    if (!view) return NULL;
    const int camera = view->camera;
    if (camera != capture_camera) return NULL;
    if (capture_failed || !capture || !capture->snapshot.triangle_count) {
        discard_capture();
        return NULL;
    }
    if (capture->rigid_batch_count) {
        /* Workers use owned templates, evaluated matrices and receiver state.
         * The join completes before pruning or publishing the scene. */
        const int jobs = (int)((capture->rigid_batch_count + RIGID_BATCHES_PER_JOB - 1) / RIGID_BATCHES_PER_JOB);
        mp6_parallel_for(jobs, rigid_emit_jobs, capture);
    }
    /* A landing cue can read the evaluated triangles of a rigid batch. */
    if (!append_shadow_only_casters(capture)) {
        discard_capture();
        return NULL;
    }
    Mp6RtSceneSnapshot *snapshot = &capture->snapshot;
    previous_triangle_count[camera] = snapshot->triangle_count;
    /* Raised board decals can use the shadow tint on a relit receiver. */
    const GXColor tint = Hu3DShadowF && shadowNum && Hu3DShadow ? Hu3DShadow->color :
                                                               (GXColor){0, 0, 0, 128};
    snapshot->shadow_tint[0] = tint.r / 255.0f;
    snapshot->shadow_tint[1] = tint.g / 255.0f;
    snapshot->shadow_tint[2] = tint.b / 255.0f;
    snapshot->shadow_tint[3] = tint.a / 255.0f;
    /* Preserve the original projector strength against Conveyor Bolt's
     * white flash and the bright star in the middle of each Ball Dozers
     * lane. Otherwise world_shadow_opacity washes out the cue. */
    if ((omcurovl == DLL_m631dll || omcurovl == DLL_m627dll) && snapshot->has_authored_shadow_receivers)
        snapshot->shadow_tint[3] = fminf(1.0f, snapshot->shadow_tint[3] / 0.70f);
    for (unsigned i = 0; i < MP6_RT_MAX_LIGHTS; ++i) {
        if (light_mask & (1u << i)) snapshot->lights[snapshot->light_count++] = snapshot->lights[i];
    }
    /* A surface that cannot cast a direct shadow into this camera may
     * reflect light into it, or shadow a secondary hit outside the view. */
    if (snapshot->global_illumination) resolve_diffuse_lights(capture);
    else if (target_width && target_height) prune_culled_casters(capture, view, target_width, target_height);
    if (!snapshot->triangle_count) {
        discard_capture();
        return NULL;
    }
    /* Only the decoded texels and metadata survive the capture boundary. */
    free(capture->mask_sources);
    capture->mask_sources = NULL;
    if (snapshot->masked_triangles) {
        /* Publish cutouts with the immutable texture data. A replay can
         * share them without retaining the capture's entire mesh. */
        capture->surface_atlas->sealed_masks = capture->geometry.masked_triangles;
        capture->geometry.masked_triangles = NULL;
    } else {
        if (!snapshot->diffuse_block_count) release_surface_atlas(capture);
        snapshot->opacity_masks = NULL;
        snapshot->opacity_texels = NULL;
        snapshot->opacity_mask_count = 0;
        snapshot->opacity_texel_count = 0;
    }
    capture = NULL;
    capturing = 0;
    return snapshot;
}

#else

Mp6RtSceneSnapshot *mp6_rt_scene_take(const Mp6AoView *view, unsigned width, unsigned height)
{
    (void)view;
    (void)width;
    (void)height;
    return NULL;
}
void mp6_rt_scene_retain(const Mp6RtSceneSnapshot *snapshot) { (void)snapshot; }
void mp6_rt_scene_release(const Mp6RtSceneSnapshot *snapshot) { (void)snapshot; }
void mp6_rt_scene_drop_storage(void) {}
Mp6RtSceneSnapshot *mp6_rt_scene_alloc_pose(const Mp6RtSceneSnapshot *source,
                                           Mp6RtWritableGeometry *geometry, int share_masks)
{
    (void)source;
    (void)share_masks;
    *geometry = (Mp6RtWritableGeometry){0};
    return NULL;
}
void mp6_rt_scene_copy_range(const Mp6RtSceneSnapshot *source,
                             const Mp6RtWritableGeometry *geometry, size_t begin, size_t end)
{
    (void)source;
    (void)geometry;
    (void)begin;
    (void)end;
}
Mp6RtSceneSnapshot *mp6_rt_scene_clone(const Mp6RtSceneSnapshot *source,
                                      Mp6RtWritableGeometry *geometry)
{
    return mp6_rt_scene_alloc_pose(source, geometry, 0);
}
void mp6_rt_scene_camera_begin(int camera) { (void)camera; }
void mp6_rt_scene_camera_end(int camera) { (void)camera; }
int mp6_rt_scene_capturing(void) { return 0; }
void mp6_rt_scene_tag_twila(int body, int staff) { (void)body; (void)staff; }
int mp6_rt_scene_ui_draw(const struct Hu3DDrawObj_s *draw) { (void)draw; return 0; }
int mp6_rt_scene_projected_receiver(const struct Hu3DDrawObj_s *draw) { (void)draw; return 0; }
int mp6_rt_scene_perspective_draw(void) { return 0; }
int mp6_rt_scene_submit(const struct Hu3DDrawObj_s *draw, const struct HsfFace_s *face,
                        int face_count, float inverse_alpha, unsigned draw_flags,
                        uint32_t replay_position)
{
    (void)draw;
    (void)face;
    (void)face_count;
    (void)inverse_alpha;
    (void)draw_flags;
    (void)replay_position;
    return 0;
}

int mp6_rt_scene_receiver_material(const struct Hu3DDrawObj_s *draw, const struct HsfFace_s *face,
                                   unsigned draw_flags)
{
    (void)draw;
    (void)face;
    (void)draw_flags;
    return 0;
}

#endif
