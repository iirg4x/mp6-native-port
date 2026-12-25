/* Surface lighting for the existing GX water draws. */
#include "mp6_water.h"
#include "mp6_host_section.h"

#ifdef MP6_HEADLESS_BUILD
int mp6_water_projected(float m[3][4], int layout, int night) { return 0; }
int mp6_water_mesh(const struct Hu3DDrawObj_s *draw, unsigned material) { return 0; }
int mp6_water_bay(float m[3][4], int night, int land, unsigned owner, void **cache, const MP6BayFrame *bay) { return 0; }
void mp6_water_rider(unsigned player, unsigned view, float x, float y, float z, float dx, float dz) {}
void mp6_water_end(void) {}
#else
#include "game/hu3d.h"
#include "game/board/main.h"
#include "mp6_fi_model.h"
#include "mp6_water_barrels.h"
#include <math.h>
#include <stdbool.h>
#include <string.h>

extern long mp6_tick_count;
extern bool aurora_per_pixel_lighting(void);
extern char fn_8003B748(void);

/* Keep the same signed pose as retained matrix replay, including delayed
 * frames. A reused model slot or jump between scenes has no velocity. */
typedef struct {
    long tick;
    uint32_t generation;
    int model;
    float pose[4], delta[4];
} WaterMotion;
static WaterMotion lastHull[4];
static WaterMotion lastCourse;
static WaterMotion lastPad;

/* Record the same visual positions used by the existing spray. No game
 * object survives in the renderer. The two views have separate riders. */
static struct {
    long tick;
    unsigned view;
    float pose[4], height;
} riders[4];

void mp6_water_rider(unsigned player, unsigned view, float x, float y, float z, float dx, float dz)
{
    if (player >= 4 || !aurora_per_pixel_lighting()) return;
    riders[player].tick = mp6_tick_count;
    riders[player].view = view;
    riders[player].pose[0] = x;
    riders[player].pose[1] = z;
    riders[player].pose[2] = dx;
    riders[player].pose[3] = dz;
    riders[player].height = y;
}

static void flume_contacts(float *out)
{
    unsigned n = 0;
    for (unsigned i = 0; i < 4 && n < 3; ++i) {
        if (riders[i].tick != mp6_tick_count || riders[i].view != Hu3DCameraNo) continue;
        memcpy(out + 4 * n, riders[i].pose, sizeof(riders[i].pose));
        out[12 + n++] = riders[i].height;
    }
    out[15] = (float)n;
}

static void velocity(float *out, const float *pose, const HU3D_MODEL *m, WaterMotion *h)
{
    int id = (int)(m - Hu3DData);
    uint32_t gen = mp6_fi_model_generation(id);
    int same = h->generation == gen && h->model == id;
    if (h->tick != mp6_tick_count || !same) {
        int valid = same && h->tick == mp6_tick_count - 1 &&
                    fabsf(pose[0] - h->pose[0]) < 100.f && fabsf(pose[1] - h->pose[1]) < 100.f;
        for (int i = 0; i < 4; ++i) {
            h->delta[i] = valid ? pose[i] - h->pose[i] : 0.f;
            h->pose[i] = pose[i];
        }
        h->tick = mp6_tick_count;
        h->model = id;
        h->generation = gen;
    }
    memcpy(out, h->delta, sizeof(h->delta));
}

/* Read live transforms on the game thread. No model pointers are kept. */
static void contacts(float *out, int layout)
{
    int count = 0;
    for (int i = 0; i < HU3D_MODEL_MAX; ++i) {
        const HU3D_MODEL *m = &Hu3DData[i];
        if (!m->hsf || (m->attr & (MP6_WATER_NON_MESH | HU3D_ATTR_DISPOFF | HU3D_ATTR_MOTION_OFF)) ||
            !(m->cameraBit & (1u << Hu3DCameraNo)) ||
            !m->hsf->root || !(m->hsf->root->flags & MP6_HSF_FLOATING)) continue;
        if (layout == MP6_WATER_BARRELS) {
            /* Centers are 200 units apart. A 138-unit cell has a diagonal
             * smaller than that separation. Store both half-unit coordinates
             * as one exact 24-bit integer. Zero means empty. */
            if (m->pos.y < -146.f || m->pos.y > 4.f) continue;
            const int x = (int)floorf(m->pos.x / 138.f) + 4;
            const int z = (int)floorf(m->pos.z / 138.f) + 4;
            if ((unsigned)x >= 8 || (unsigned)z >= 8) continue;
            /* Pack four cells into one vec4 for a single shader read. */
            const int block = (z / 2) * 4 + x / 2;
            const int channel = (z % 2) * 2 + x % 2;
            out[block * 4 + channel] = roundf(m->pos.x * 2.f + 2048.f)
                                     + roundf(m->pos.z * 2.f + 2048.f) * 4096.f;
        } else {
            if (fabsf(m->pos.y) > 105.f) continue;
            const float yaw = m->rot.y * .0174532925f;
            out[0] = m->pos.x;
            out[1] = m->pos.z;
            out[2] = sinf(yaw);
            out[3] = cosf(yaw);
            velocity(out + 16, out, m, &lastHull[count]);
            out += 4;
            if (++count == (layout == MP6_WATER_HARBOR ? 4 : 1)) break;
        }
    }
}

/* The two wrecks descend separately, then bob in place. Only the
 * signed vertical offsets enter the command stream. Include hidden
 * hulls in the one-time slice so the map is ready before touchdown. */
static void wreck_heights(int ids[2], float *out)
{
    static WaterMotion previous[2];
    out[0] = out[1] = 2000.f;
    for (int i = 0; i < HU3D_MODEL_MAX; ++i) {
        const HU3D_MODEL *m = Hu3DData + i;
        if (!m->hsf || (m->attr & MP6_WATER_NON_MESH)) continue;
        const HSF_OBJECT *o = m->hsf->root;
        if (!o || !(o->flags & MP6_HSF_FLOATING) || !o->name) continue;
        int side = !strcmp(o->name, "ship10a") ? 0 : !strcmp(o->name, "ship11") ? 1 : -1;
        if (side < 0) continue;
        ids[side] = i;
        if (!(m->attr & HU3D_ATTR_DISPOFF) && (m->cameraBit & (1u << Hu3DCameraNo))) {
            float pose[4] = {m->pos.y, 0.f, 0.f, 0.f}, delta[4];
            velocity(delta, pose, m, previous + side);
            out[side] = pose[0];
            out[2 + side] = delta[0];
        }
        if (ids[0] >= 0 && ids[1] >= 0) break;
    }
}

/* The two moving ships are attached to animated hook nodes. Evaluate
 * just those short chains from the current pose. Calling the normal HSF
 * name lookup here would overwrite the renderer's matrix stack. */
static void apply_model(Mtx world, const HU3D_MODEL *m)
{
    Mtx local;
    PSMTXScale(local, m->scale.x, m->scale.y, m->scale.z);
    mtxRotCat(local, m->rot.x, m->rot.y, m->rot.z);
    mtxTransCat(local, m->pos.x, m->pos.y, m->pos.z);
    PSMTXConcat(local, m->mtx, local);
    PSMTXConcat(world, local, world);
}

static void apply_node(Mtx world, const HU3D_MODEL *m, const HSF_OBJECT *o)
{
    if (o->mesh.parent) apply_node(world, m, o->mesh.parent);
    const HSF_TRANSFORM *t = m->motId == -1 ? &o->mesh.base : &o->mesh.curr;
    Mtx local;
    PSMTXScale(local, t->scale.x, t->scale.y, t->scale.z);
    mtxRotCat(local, t->rot.x, t->rot.y, t->rot.z);
    mtxTransCat(local, t->pos.x, t->pos.y, t->pos.z);
    PSMTXConcat(world, local, world);
}

/* Daft Rafts positions the upper surface in world space and rolls each
 * platform down the falls in its own animation. Unfold the vertical part
 * into the same distance along the river, so contact follows that turn. */
static void platforms(float *out)
{
    static WaterMotion previous[GX2_WATER_RAFTS];
    unsigned count = 0;
    for (int i = 0; i < HU3D_MODEL_MAX; ++i) {
        const HU3D_MODEL *m = Hu3DData + i;
        if (!m->hsf || (m->attr & (MP6_WATER_NON_MESH | HU3D_ATTR_DISPOFF)) ||
            !(m->cameraBit & (1u << Hu3DCameraNo))) continue;
        const HSF_OBJECT *o = m->hsf->root;
        if (!o || !(o->flags & MP6_HSF_FLOATING) || o->type != HSF_OBJ_MESH ||
            !o->name || strncmp(o->name, "dri", 3)) continue;
        Mtx world;
        PSMTXIdentity(world);
        apply_model(world, m);
        apply_node(world, m, o);
        const float x = world[0][3], y = world[1][3], z = world[2][3];
        if (y > 68.f || y < -2190.f || z < -3330.f || (y < -105.f && z < 155.f)) continue;
        const float drop = fmaxf(0.f, -50.f - y);
        const float depth = (o->mesh.mesh.max.z - o->mesh.mesh.min.z) * .5f;
        const float width = (o->mesh.mesh.max.x - o->mesh.mesh.min.x) * .5f;
        if (!(width > 1.f && depth > 1.f)) continue;
        out[0] = x;
        out[1] = drop > 0.f ? 250.f + drop : z;
        /* The cracked log is two independently animated half-discs.
         * Negative width distinguishes them from planks, signed depth
         * selects the curved end. Zero width still terminates the list. */
        const int front = !strcmp(o->name, "dri07");
        const int back = !strcmp(o->name, "dri08");
        out[2] = front || back ? -width : width;
        out[3] = back ? -depth : depth;
        velocity(out + GX2_WATER_RAFTS * 4, out, m, previous + count);
        if (++count == GX2_WATER_RAFTS) break;
        out += 4;
    }
}

/* The frog rides an animated leaf. The model origin remains at zero.
 * Evaluate the pad's own node once for all the pond layers this tick. */
static void lily_pad(float *out)
{
    if (lastPad.tick == mp6_tick_count) {
        memcpy(out, lastPad.pose, sizeof(lastPad.pose));
        memcpy(out + 4, lastPad.delta, sizeof(lastPad.delta));
        return;
    }
    for (int i = 0; i < HU3D_MODEL_MAX; ++i) {
        const HU3D_MODEL *m = &Hu3DData[i];
        if (!m->hsf || (m->attr & (MP6_WATER_NON_MESH | HU3D_ATTR_DISPOFF)) ||
            !(m->cameraBit & (1u << Hu3DCameraNo)) ||
            !m->hsf->root || !(m->hsf->root->flags & MP6_HSF_FLOATING)) continue;
        for (int j = 0; j < m->hsf->objectNum; ++j) {
            const HSF_OBJECT *o = m->hsf->object + j;
            if (o->type != HSF_OBJ_MESH || !o->name || strcmp(o->name, "kaerukun")) continue;
            Mtx world;
            PSMTXIdentity(world);
            apply_model(world, m);
            apply_node(world, m, o);
            out[0] = world[0][3];
            out[1] = world[2][3];
            out[2] = 1.f;
            velocity(out + 4, out, m, &lastPad);
            return;
        }
    }
}

static void ships(float *out, int dock)
{
    if ((unsigned)dock >= HU3D_MODEL_MAX) return;
    const HU3D_MODEL *parent = &Hu3DData[dock];
    if (!parent->hsf || (parent->attr & (HU3D_ATTR_DISPOFF | MP6_WATER_NON_MESH))) return;
    for (int i = 0; i < parent->hsf->objectNum; ++i) {
        const HSF_OBJECT *hook = parent->hsf->object + i;
        const HSF_CONSTDATA *link = hook->constData;
        if (!link || (unsigned)link->hookMdlId >= HU3D_MODEL_MAX) continue;
        const HU3D_MODEL *ship = &Hu3DData[link->hookMdlId];
        if (!ship->hsf || (ship->attr & (HU3D_ATTR_DISPOFF | MP6_WATER_NON_MESH))) continue;
        for (int j = 0; j < ship->hsf->objectNum; ++j) {
            const HSF_OBJECT *hull = ship->hsf->object + j;
            if (hull->type != HSF_OBJ_MESH || !hull->name) continue;
            const int bowser = !strcmp(hull->name, "KOsbdy");
            if (!bowser && strcmp(hull->name, "dkship1")) continue;
            Mtx world;
            PSMTXIdentity(world);
            apply_model(world, parent);
            apply_node(world, parent, hook);
            apply_model(world, ship);
            apply_node(world, ship, hull);
            float y = world[1][3] - (bowser ? 191.f : 67.f);
            if (y < -420.f || y > -130.f) break;
            /* The wooden hull points along +Z, the iron one along +X. */
            int axis = bowser ? 0 : 2;
            float *pose = out + 4 * bowser;
            pose[0] = world[0][3];
            pose[1] = world[2][3];
            pose[2] = world[0][axis];
            pose[3] = world[2][axis];
            velocity(pose + 16, pose, ship, &lastHull[bowser]);
            break;
        }
    }
}

/* The original game freezes the sea when paused. Multiple views of one
 * tick all use the same phase. A scene jump resets the time origin. */
static float wave_clock(int paused)
{
    static long last = -1;
    static unsigned elapsed;
    const long tick = mp6_tick_count;
    if (tick != last) {
        if (tick != last + 1 || last < 0) elapsed = (unsigned)tick;
        else if (!paused) ++elapsed;
        last = tick;
    }
    return (float)(elapsed % (60 * 1024)) * (1.f / 60.f);
}

static int begin_surface(const Mtx modelView, float strength, float scale,
                         int layout, int night, const HU3D_DRAW_OBJ *draw, const MP6BayFrame *bay)
{
    if (!aurora_per_pixel_lighting()) return 0;
    const HU3D_MODEL *course = draw && (layout == MP6_WATER_CAVE || layout == MP6_WATER_RAPIDS)
        ? draw->model : NULL;
    Mtx inverse, world;
    if (!PSMTXInverse(Hu3DCameraMtx, inverse)) return 0;
    /* The slide batches many GX matrices in a single water scope.
     * Recover each strip's world position from its eye-space position. */
    if (layout == MP6_WATER_SLIDE) PSMTXCopy(inverse, world);
    else PSMTXConcat(inverse, modelView, world);
    if (draw && layout == MP6_WATER_RIVER_FOAM) {
        /* The foam travels with the scrolling course. It only needs
         * course space, unlike the base layer that also sees the raft. */
        world[0][3] -= draw->model->pos.x;
        world[2][3] -= draw->model->pos.z;
    }
    /* Derive world coordinates once, on the same tick as the geometry.
     * Projected discs translate with the camera, so local UVs would swim.
     * The decoder adds the frame's signed sub-tick phase on replay. */
    float values[GX2_WATER_FLOATS] = {0};
    memcpy(values, world, sizeof(world));
    values[12] = inverse[0][3];
    values[13] = inverse[1][3];
    values[14] = inverse[2][3];
    const int paused = fn_8003B748();
    values[15] = wave_clock(paused);
    values[16] = strength;
    values[17] = scale;
    values[18] = paused ? -1.f : values[15]; /* Replay origin, or frozen. */
    values[19] = night ? 1.f : 0.f;
    if (layout == MP6_WATER_FLUME) flume_contacts(values + 20);
    if (layout == MP6_WATER_FALLS) platforms(values + 20);
    if (layout == MP6_WATER_BROOK && !night) lily_pad(values + 20);
    if (layout == MP6_WATER_CASCADE && draw) {
        /* Width axis in XZ, crest height and pool level. Both layers of
         * a fall use the same phase, including the clear outer sheet. */
        static const float falls[][4] = {
            {.96f, -.28f, 460.f, -1630.f},  /* Thirsty Gulch, tall cliff */
            {.60f, -.80f, -638.f, -1630.f}, /* Thirsty Gulch, short cliff */
        };
        const int shortFall = !strncmp(draw->object->name, "taki2-", 6);
        memcpy(values + 20, falls[shortFall], sizeof(falls[0]));
    }
    if (layout == MP6_WATER_HARBOR || layout == MP6_WATER_BARRELS || course)
        contacts(values + 20, layout);
    if (layout == MP6_WATER_BARRELS) mp6_water_barrel_tiles(values + 20);
    if (course) {
        values[24] = course->pos.x;
        values[25] = course->pos.z;
        velocity(values + 40, values + 24, course, &lastCourse);
    }
    if (bay) {
        ships(values + 20, bay->docks[0]);
        ships(values + 20, bay->docks[1]);
        /* Bay contacts 0/1 and 4/5 hold the hull poses and velocities. */
        memcpy(values + 28, bay->flow, sizeof(bay->flow));
    }
    int wrecks[2] = {-1, -1};
    if (layout == MP6_WATER_BASIN) wreck_heights(wrecks, values + 20);
    const int bank = mp6_water_bind_bank(layout, draw ? draw->object->name : NULL, wrecks,
                                         values + GX2WaterSurfaceFloats(layout));
    GX2BeginWater(layout | (bank ? GX2_WATER_BANK : 0), values);
    return 1;
}

int mp6_water_projected(Mtx modelView, int layout, int night)
{
    if (layout == MP6_WATER_POND)
        return begin_surface(modelView, .61f, 2.5f, layout, GWMgNightFGet(), NULL, NULL);
    return begin_surface(modelView, 1.f, 1.f, layout, night, NULL, NULL);
}

int mp6_water_bay(Mtx modelView, int night, int land, unsigned owner, void **cache, const MP6BayFrame *bay)
{
    if (!aurora_per_pixel_lighting() || !mp6_water_bind_coast(land, owner, cache))
        return 0; /* The original animated GX texture is also the low-memory fallback. */
    return begin_surface(modelView, 1.f, .68f, MP6_WATER_BAY, night, NULL, bay);
}

int mp6_water_mesh(const HU3D_DRAW_OBJ *draw, unsigned material)
{
    const char *name = draw->object->name;
    const int night = GWMgNightFGet();
    if (!strcmp(name, "course")) {
        /* Only the wet track and its colour transitions. Slots 0 and 4
         * include the start platform, walls and railings. */
        if (material < 1 || material > 3) return 0;
        /* The shell has a larger waterline than each sliding character. */
        float radius = Hu3DCameraNo == 0 ? 159.f : 63.f;
        return begin_surface(draw->matrix, 1.f, radius, MP6_WATER_FLUME, night, draw, NULL);
    }
    /* Treetop's continuous river plane sits under three animated, cutout
     * meshes. Use the same world space lighting on both banks and the pond. */
    if (!strcmp(name, "grid309") || !strcmp(name, "grid98") ||
        !strcmp(name, "suimen2") || !strcmp(name, "test"))
        return begin_surface(draw->matrix, 1.f, 1.f, MP6_WATER_BROOK, !MBTimeDayGet(), draw, NULL);
    if (!strcmp(name, "grid7"))
        return begin_surface(draw->matrix, 1.f, .62f, MP6_WATER_CAVE, 1, draw, NULL);
    if (!strcmp(name, "grid8") || !strcmp(name, "gridxxx"))
        return begin_surface(draw->matrix, .95f, .62f, MP6_WATER_RAPIDS, night, draw, NULL);
    if (!strcmp(name, "grid4") || !strcmp(name, "river2") || !strcmp(name, "river3"))
        return begin_surface(draw->matrix, 1.f, .62f, MP6_WATER_RIVER_FOAM, night, draw, NULL);
    if (!strcmp(name, "taki_ue") || !strcmp(name, "taki_yoko"))
        return begin_surface(draw->matrix, .94f, 1.15f, MP6_WATER_FALLS, night, draw, NULL);
    if (!strcmp(name, "minasoko2") || !strcmp(name, "sea00"))
        return begin_surface(draw->matrix, .9f, 1.f, MP6_WATER_SEA, night, draw, NULL);
    if (!strcmp(name, "sphere2"))
        return begin_surface(draw->matrix, 1.f, 1.f, MP6_WATER_BASIN, night, draw, NULL);
    if (!strcmp(name, "wave2"))
        return begin_surface(draw->matrix, .93f, 1.f, MP6_WATER_UNDERWATER, night, draw, NULL);
    if (!strcmp(name, "sea") && draw->model->hsf->root &&
        draw->model->hsf->root->name && !strcmp(draw->model->hsf->root->name, "umi"))
        return begin_surface(draw->matrix, .85f, .65f, MP6_WATER_MENU, 0, draw, NULL);
    if (!strcmp(name, "river"))
        return begin_surface(draw->matrix, .89f, .68f, MP6_WATER_STREAM, 0, draw, NULL);
    if (!strncmp(name, "taki1-", 6) || !strncmp(name, "taki2-", 6))
        return begin_surface(draw->matrix, .94f, .68f, MP6_WATER_CASCADE, 0, draw, NULL);
    /* Tricky Tires uses the same mesh slot for lava on the night track. */
    if (!strcmp(name, "mizu"))
        return night ? 0 : begin_surface(draw->matrix, .93f, 1.2f, MP6_WATER_RACE, 0, draw, NULL);
    if (!strcmp(name, "taki03"))
        return begin_surface(draw->matrix, .93f, .80f, MP6_WATER_SPRING, night, draw, NULL);
    if (!strcmp(name, "taki01") || !strcmp(name, "taki02"))
        return begin_surface(draw->matrix, 1.f, 1.f, MP6_WATER_SPOUT, night, draw, NULL);
    if (!strcmp(name, "cenmizu") || !strcmp(name, "z_mizu1"))
        return begin_surface(draw->matrix, .67f, 1.f, MP6_WATER_SEA, !MBTimeDayGet(), draw, NULL);
    if (!strcmp(name, "water_a"))
        return begin_surface(draw->matrix, .67f, 1.f, MP6_WATER_SEA, 0, draw, NULL);
    if (!strcmp(name, "sea01"))
        return begin_surface(draw->matrix, .92f, .32f, MP6_WATER_MOON, 1, draw, NULL);
    if (!strcmp(name, "umi"))
        return begin_surface(draw->matrix, .88f, .59f, MP6_WATER_BEACH, 0, draw, NULL);
    return begin_surface(draw->matrix, .8f, .18f, MP6_WATER_SEA, night, draw, NULL);
}

void mp6_water_end(void) { GX2EndWater(); }
#endif
