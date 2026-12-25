/* Bake distances from selected HSF shorelines. The game keeps its own
 * geometry, wave displacement, refraction, collisions and timing. */
#include "mp6_water.h"

#ifndef MP6_HEADLESS_BUILD
#include "game/hu3d.h"
#include "mp6_hsf_bitmap.h"
#include "mp6_fi_model.h"
#include "mp6_host_section.h"
#include <math.h>
#include <string.h>

enum { SIDE = 512, REACH = 3, FIELD_BYTES = SIDE * SIDE * 4 };
typedef struct { float x, z; } CoastPoint;
typedef struct { u8 r, g, b; } BankColor;

/* A bank is an explicit collection of opaque meshes. Slice just inside
 * the lip, including meshes ending exactly at the surface. The map covers
 * a square in world units, or course coordinates on the scrolling river. */
typedef struct {
    int profile;
    const char *surface;
    const char *const *parts;
    float x, z, span, height, width;
} Bank;

static const char *const forest[] = {"haikei10", "haikei17", NULL};
static const char *const falls[] = {"cli04_d1", "cli04_d4", "cli04_d5", "obj2", NULL};
static const char *const river[] = {"obj130", "obj129", "obj126", "obj86", "obj2", NULL};
static const char *const harbor[] = {"obj27", "obj24", "cyl21", NULL};
static const char *const pier[] = {"obj1", "obj16", "obj4", NULL};
static const char *const islands[] = {
    "ground", "shima1", "shima2", "shima3", "shima4", "shima5", "shima6",
    "bridge1", "bridge2", "bridge3", "bridge4", NULL
};
static const char *const channel[] = {"riku01", "island01", "island02", "sanbashi1", "sanbashi2", "sanbashi3", NULL};
static const char *const pond[] = {"ike", NULL};
static const char *const track[] = {"goal_sita", "map2_sita", "map2", "hasi_L", "hasi_R", NULL};
static const char *const reef[] = {"cyl48", "cyl49", "cyl50", "ship10a", "ship11", NULL};
static const char *const beach[] = {"bouhatei", "obj24", NULL};
static const char *const sand[] = {"sunahama", NULL};
static const char *const gulch[] = {
    "cyl110", "cube2", "cyl41", "cyl99", "obj1", "cyl98", "cyl106",
    "cyl45", "obj34", "cyl35", "cyl29", "cyl31", "cyl89", "river", NULL
};
static const char *const cliff[] = {"gake", NULL};
static const char *const garage[] = {"cenpool", NULL};
static const char *const fountain[] = {"funsuidai", "cyl200", "cyl225", NULL};
static const char *const moat[] = {"ground_a", NULL};
static const char *const spring[] = {"667back9", NULL};

/* Width is the near ripple's reach, before the broken outer wave. */
static const Bank banks[] = {
    {MP6_WATER_BROOK, NULL, forest, 0, 1000, 11520, -469, 72},
    {MP6_WATER_FALLS, NULL, falls, 0, -3100, 7040, -16, 30},
    {MP6_WATER_RAPIDS, NULL, river, -1800, 5900, 32000, -3, 128},
    {MP6_WATER_BARRELS, NULL, harbor, 0, -200, 3480, -1, 22},
    {MP6_WATER_PIER, NULL, pier, 0, 4000, 8640, -1, 36},
    {MP6_WATER_MENU, NULL, islands, 0, 0, 4280, -199, 34},
    {MP6_WATER_MOON, NULL, channel, 0, 8800, 7168, -1602, 82},
    {MP6_WATER_POND, NULL, pond, -758, -301, 480, -3, 12},
    {MP6_WATER_RACE, NULL, track, 0, -3500, 4570, -299, 44},
    {MP6_WATER_BASIN, NULL, reef, 0, 0, 2640, -6, 29},
    {MP6_WATER_STREAM, "river", gulch, 750, -1500, 11520, -1626, 66},
    {MP6_WATER_BEACH, "umi", beach, 600, -2770, 9300, -8, 64},
    {MP6_WATER_SEA, "sea", cliff, -4800, -2500, 192000, -2434, 570},
    {MP6_WATER_SEA, "cenmizu", garage, 0, -2950, 2180, -100, 52},
    {MP6_WATER_SEA, "z_mizu1", fountain, -1768, 645, 780, 245, 18},
    {MP6_WATER_SEA, "water_a", moat, 0, 0, 5300, -999, 52},
    {MP6_WATER_SPRING, "taki03", spring, -1638, -3467, 1700, -1528, 54},
};

static const Bank bay = {MP6_WATER_BAY, NULL, NULL, 0, 600, 11264, MP6_BAY_LEVEL, 0};

typedef struct {
    u8 *map;
    const Bank *bank;
    float pixelScale;
    int drawn;
    int x0, x1, z0, z1;
    const HSF_DATA *hsf;
    BankColor tint;
    struct {
        const HSF_MATERIAL *material;
        BankColor color;
    } palette[32];
} Bake;

/* Average a small stratified grid once per bank material. Ignore transparent
 * borders and atlas padding. Linear-light averaging keeps a mixture of
 * bright rock and dark crevices from turning into a black reflection. */
static BankColor material_tint(Bake *bake, unsigned index)
{
    const HSF_DATA *h = bake->hsf;
    if (!h || !h->material || h->materialNum <= 0 || index >= (unsigned)h->materialNum)
        return (BankColor){142, 147, 137};
    const HSF_MATERIAL *m = &h->material[index];
    const unsigned slot = index % 32;
    if (bake->palette[slot].material == m) return bake->palette[slot].color;
    BankColor color = {m->color[0], m->color[1], m->color[2]};
    if (m->attrNum && m->attr && h->attribute && m->attr[0] >= 0 && m->attr[0] < h->attributeNum) {
        const MaskBitmap image = hsf_bitmap(h->attribute[m->attr[0]].bitmap);
        unsigned w, hgt, bytes;
        if (bitmap_tile_layout(&image, &w, &hgt, &bytes)) {
            unsigned total = 0, sum[3] = {0};
            for (unsigned y = 0; y < 8; ++y) {
                for (unsigned x = 0; x < 8; ++x) {
                    const unsigned s = ((2*x + 1) * image.width) / 16;
                    const unsigned t = ((2*y + 1) * image.height) / 16;
                    const unsigned tile = (t / hgt) * ((image.width + w - 1) / w) + s / w;
                    const u8 *src = image.data + tile * bytes;
                    const unsigned texel = (t % hgt) * w + s % w;
                    const unsigned alpha = texel_alpha(&image, src, texel);
                    total += alpha;
                    for (unsigned k = 0; k < 3; ++k) {
                        const unsigned channel = diffuse_channel(&image, src, texel, k);
                        sum[k] += alpha * channel * channel;
                    }
                }
            }
            if (total) {
                u8 rgb[3];
                for (unsigned k = 0; k < 3; ++k)
                    rgb[k] = (u8)(sqrtf((float)sum[k] / total) * (.5f + m->color[k] / 510.f) + .5f);
                color = (BankColor){rgb[0], rgb[1], rgb[2]};
            }
        }
    }
    bake->palette[slot].material = m;
    bake->palette[slot].color = color;
    return color;
}

/* Trace short distances exactly. A forward/backward chamfer sweep extends
 * the gradient to 32 texels without visiting a wide square per triangle.
 * Each GX RGBA8 tile stores 4x4 AR pairs followed by 4x4 GB pairs.
 * R holds the distance/bed height. GBA carries the nearest dry material. */
static int index_at(int x, int z)
{
    return (z / 4) * (16 * SIDE) + (x / 4) * 64 + (z % 4) * 8 + (x % 4) * 2 + 1;
}

static void put_tint(u8 *red, BankColor color)
{
    red[31] = color.r;
    red[32] = color.g;
    red[-1] = color.b;
}

static BankColor get_tint(const u8 *red)
{
    return (BankColor){red[31], red[32], red[-1]};
}

static void extend_shelf(const Bake *bake, int step)
{
    u8 *map = bake->map;
    const int x0 = step == 1 ? bake->x0 : bake->x1;
    const int z0 = step == 1 ? bake->z0 : bake->z1;
    for (int z = z0; z >= bake->z0 && z <= bake->z1; z += step) {
        for (int x = x0; x >= bake->x0 && x <= bake->x1; x += step) {
            int at = index_at(x, z);
            int a = index_at(x - step, z), b = index_at(x, z - step);
            int c = index_at(x - 1, z - step), d = index_at(x + 1, z - step);
            int side = map[a] < map[b] ? a : b;
            int diagonal = map[c] < map[d] ? c : d;
            int useSide = map[side] + 8 <= map[diagonal] + 11;
            int source = useSide ? side : diagonal;
            int distance = map[source] + (useSide ? 8 : 11);
            if (distance < map[at]) {
                map[at] = (u8)distance;
                put_tint(map + at, get_tint(map + source));
            }
        }
    }
}

/* Work in texel centers. Leave a clear clamped border for open water. */
static void segment(Bake *bake, CoastPoint a, CoastPoint b)
{
    u8 *map = bake->map;
    float dx = b.x - a.x, dz = b.z - a.z;
    float len2 = dx * dx + dz * dz;
    if (!(len2 > .00001f)) return;
    float inv = 1.f / len2;
    int x0 = (int)fmaxf(bake->x0, fminf(a.x, b.x) - REACH);
    int x1 = (int)fminf(bake->x1, fmaxf(a.x, b.x) + REACH);
    int z0 = (int)fmaxf(bake->z0, fminf(a.z, b.z) - REACH);
    int z1 = (int)fminf(bake->z1, fmaxf(a.z, b.z) + REACH);
    for (int z = z0; z <= z1; ++z) {
        for (int x = x0; x <= x1; ++x) {
            float u = x - a.x, v = z - a.z;
            float t = fminf(1.f, fmaxf(0.f, (u * dx + v * dz) * inv));
            u -= t * dx;
            v -= t * dz;
            float d2 = u * u + v * v;
            if (d2 >= REACH * REACH) continue;
            int at = index_at(x, z);
            int d = (int)(sqrtf(d2) * 8.f + .5f);
            if (map[at] > d) {
                map[at] = (u8)d;
                put_tint(map + at, bake->tint);
                bake->drawn = 1;
            }
        }
    }
}

/* The tide crosses hundreds of world units on this shallow slope.
 * Store the sand height under each texel once.
 * The surface shader compares this with the animated wave, including
 * fractional frames. Range +16 .. -47.75, with open water at 255. */
static void sand_height(Bake *bake, const HuVecF p[3])
{
    CoastPoint v[3];
    for (int i = 0; i < 3; ++i) {
        v[i].x = (p[i].x - bake->bank->x) * bake->pixelScale + (SIDE - 1) * .5f;
        v[i].z = (p[i].z - bake->bank->z) * bake->pixelScale + (SIDE - 1) * .5f;
    }
    const float ax = v[1].x - v[0].x, az = v[1].z - v[0].z;
    const float bx = v[2].x - v[0].x, bz = v[2].z - v[0].z;
    const float det = ax * bz - az * bx;
    if (fabsf(det) < .00001f) return;
    const float inv = 1.f / det;
    int x0 = (int)fmaxf(bake->x0, fminf(v[0].x, fminf(v[1].x, v[2].x)));
    int x1 = (int)fminf(bake->x1, fmaxf(v[0].x, fmaxf(v[1].x, v[2].x)));
    int z0 = (int)fmaxf(bake->z0, fminf(v[0].z, fminf(v[1].z, v[2].z)));
    int z1 = (int)fminf(bake->z1, fmaxf(v[0].z, fmaxf(v[1].z, v[2].z)));
    for (int z = z0; z <= z1; ++z) {
        for (int x = x0; x <= x1; ++x) {
            const float u = x - v[0].x, w = z - v[0].z;
            const float a = (u * bz - w * bx) * inv;
            const float b = (w * ax - u * az) * inv;
            if (a < -.00001f || b < -.00001f || a + b > 1.00001f) continue;
            const float height = p[0].y + a * (p[1].y - p[0].y) + b * (p[2].y - p[0].y);
            const int value = (int)fmaxf(0.f, 64.5f - height * 4.f);
            u8 *dst = &bake->map[index_at(x, z)];
            if (value < *dst) {
                *dst = (u8)value;
                put_tint(dst, bake->tint);
                bake->drawn = 1;
            }
        }
    }
}

static void intersect(Bake *bake, Mtx world, const HSF_BUFFER *vertices, int a, int b, int c)
{
    if (a < 0 || b < 0 || c < 0 || a >= vertices->count ||
        b >= vertices->count || c >= vertices->count) return;
    const HuVecF *v = vertices->data;
    HuVecF p[3];
    PSMTXMultVec(world, &v[a], p);
    PSMTXMultVec(world, &v[b], p + 1);
    PSMTXMultVec(world, &v[c], p + 2);
    const Bank *bank = bake->bank;
    if (bank->parts == sand) {
        sand_height(bake, p);
        return;
    }
    CoastPoint cross[2];
    int count = 0;
    for (int i = 0; i < 3; ++i) {
        const HuVecF *s = p + i, *e = p + (i + 1) % 3;
        if ((s->y < bank->height) == (e->y < bank->height)) continue;
        float t = (bank->height - s->y) / (e->y - s->y);
        float x = s->x + (e->x - s->x) * t;
        float z = s->z + (e->z - s->z) * t;
        cross[count++] = (CoastPoint){
            (x - bank->x) * bake->pixelScale + (SIDE - 1) * .5f,
            (z - bank->z) * bake->pixelScale + (SIDE - 1) * .5f};
    }
    if (count == 2) segment(bake, cross[0], cross[1]);
}

static int is_shore(const Bank *bank, const char *name)
{
    if (!name) return 0;
    if (bank->parts) {
        for (int i = 0; bank->parts[i]; ++i) if (!strcmp(name, bank->parts[i])) return 1;
        return 0;
    }
    /* Exclude the moving ship, wildlife, sky, lamps and effects. */
    static const char *const parts[] = {
        "sima1base", "RUsima", "LHbase1", "isekibase", "ISl1", "suna",
        "tunagi", "shiprbase", "fuikisi", "goalita", "startita", "vui", "sib3", NULL
    };
    if (!strncmp(name, "STland", 6) || !strncmp(name, "STpapi", 6) ||
        !strncmp(name, "sima2base", 9) || !strncmp(name, "tobrock", 7)) return 1;
    for (int i = 0; parts[i]; ++i) if (!strcmp(name, parts[i])) return 1;
    return 0;
}

static void trace_coast(Bake *bake, const HSF_OBJECT *object, Mtx parent)
{
    if (!object || object->type == HSF_OBJ_CAMERA || object->type == HSF_OBJ_LIGHT) return;
    const HSF_TRANSFORM *t = &object->mesh.base;
    Mtx world;
    PSMTXScale(world, t->scale.x, t->scale.y, t->scale.z);
    mtxRotCat(world, t->rot.x, t->rot.y, t->rot.z);
    mtxTransCat(world, t->pos.x, t->pos.y, t->pos.z);
    PSMTXConcat(parent, world, world);
    /* HSF replaces the referenced root transform with the replica's. */
    if (object->type == HSF_OBJ_REPLICA) {
        object = object->mesh.replica;
        if (!object || object->type == HSF_OBJ_REPLICA ||
            object->type == HSF_OBJ_CAMERA || object->type == HSF_OBJ_LIGHT) return;
    }
    if (object->type == HSF_OBJ_MESH && is_shore(bake->bank, object->name) &&
        object->mesh.vertex && object->mesh.face) {
        const HSF_BUFFER *v = object->mesh.vertex;
        const HSF_FACE *f = object->mesh.face->data;
        for (int i = 0; i < object->mesh.face->count; ++i, ++f) {
            bake->tint = material_tint(bake, f->mat & 4095);
            int a = f->index[0].vertex, b = f->index[2].vertex, c = f->index[1].vertex;
            int kind = f->typeSrc & HSF_FACE_MASK;
            if (kind == HSF_FACE_QUAD) {
                int d = f->index[3].vertex;
                intersect(bake, world, v, a, b, d);
                intersect(bake, world, v, a, d, c);
            } else if (kind == HSF_FACE_TRI || kind == HSF_FACE_TRISTRIP) {
                intersect(bake, world, v, a, b, c);
                if (kind != HSF_FACE_TRISTRIP) continue;
                for (unsigned j = 0; f->strip.data && j < f->strip.count; ++j) {
                    a = b;
                    b = c;
                    c = f->strip.data[j].vertex;
                    intersect(bake, world, v, a, b, c);
                }
            }
        }
    }
    for (unsigned i = 0; i < object->mesh.childNum; ++i)
        trace_coast(bake, object->mesh.child[i], world);
}

static void bind_field(void *map, GXTexMapID slot)
{
    GXTexObj tex;
    GXInitTexObj(&tex, map, SIDE, SIDE, GX_TF_RGBA8, GX_CLAMP, GX_CLAMP, GX_FALSE);
    GXInitTexObjLOD(&tex, GX_LINEAR, GX_LINEAR, 0.f, 0.f, 0.f, GX_FALSE, GX_FALSE, GX_ANISO_1);
    GXLoadTexObj(&tex, slot);
}

static int bake_field(u8 *map, const Bank *bank, const HU3D_MODEL *land, const int wrecks[2])
{
    Bake bake = {.map = map, .bank = bank, .pixelScale = SIDE / bank->span,
                 .x0 = 1, .x1 = SIDE - 2, .z0 = 1, .z1 = SIDE - 2, .hsf = land->hsf};
    memset(map, 255, FIELD_BYTES);
    Mtx root;
    PSMTXScale(root, land->scale.x, land->scale.y, land->scale.z);
    mtxRotCat(root, land->rot.x, land->rot.y, land->rot.z);
    /* The river's meshes travel together. Sample in their shared local
     * coordinate system and remove the course origin in the shader. */
    if (bank->profile != MP6_WATER_RAPIDS)
        mtxTransCat(root, land->pos.x, land->pos.y, land->pos.z);
    PSMTXConcat(root, land->mtx, root);
    if (bank->profile == MP6_WATER_BASIN) {
        /* Blooper Scooper. Lay out the same reef and both hulls at
         * four immersion heights. The two ships occupy opposite corners,
         * so the shader can pick the right offset from the water point. */
        static const float heights[] = {-50, 0, 50, 150};
        Bank level = *bank;
        bake.bank = &level;
        bake.pixelScale *= .5f;
        for (int i = 0; i < 4; ++i) {
            bake.x0 = (i & 1) * (SIDE / 2) + 1;
            bake.z0 = (i >> 1) * (SIDE / 2) + 1;
            bake.x1 = bake.x0 + SIDE / 2 - 3;
            bake.z1 = bake.z0 + SIDE / 2 - 3;
            level.x = (i & 1 ? -.5f : .5f) * bank->span;
            level.z = (i & 2 ? -.5f : .5f) * bank->span;
            level.height = bank->height;
            bake.hsf = land->hsf;
            trace_coast(&bake, land->hsf->root, root);
            level.height = -heights[i];
            Mtx hull;
            PSMTXIdentity(hull);
            for (int j = 0; j < 2; ++j) {
                if (wrecks[j] < 0) continue;
                bake.hsf = Hu3DData[wrecks[j]].hsf;
                trace_coast(&bake, bake.hsf->root, hull);
            }
            extend_shelf(&bake, 1);
            extend_shelf(&bake, -1);
        }
    } else if (bank->profile == MP6_WATER_STREAM || bank->profile == MP6_WATER_BEACH) {
        /* Independent halves. Thirsty Gulch has two channels 432 units
         * apart. The beach needs a fixed sea wall and a tidal sand bed. */
        Bank level = *bank;
        bake.bank = &level;
        level.x += bank->span * .25f;
        bake.x1 = SIDE / 2 - 2;
        trace_coast(&bake, land->hsf->root, root);
        extend_shelf(&bake, 1);
        extend_shelf(&bake, -1);
        level.x = bank->x - bank->span * .25f;
        if (bank->profile == MP6_WATER_STREAM) level.height = -1202;
        else level.parts = sand;
        bake.x0 = SIDE / 2 + 1;
        bake.x1 = SIDE - 2;
        trace_coast(&bake, land->hsf->root, root);
    } else {
        trace_coast(&bake, land->hsf->root, root);
    }
    if (!bake.drawn) return 0;
    if (bank->profile != MP6_WATER_BASIN && bank->profile != MP6_WATER_BEACH) {
        extend_shelf(&bake, 1);
        extend_shelf(&bake, -1);
    }
    DCFlushRange(map, FIELD_BYTES);
    return 1;
}

int mp6_water_bind_coast(int land, unsigned owner, void **cache)
{
    if (!*cache) {
        if ((unsigned)land >= HU3D_MODEL_MAX || !Hu3DData[land].hsf ||
            (Hu3DData[land].attr & MP6_WATER_NON_MESH)) return 0;
        u8 *map = HuMemDirectMallocNum(2, FIELD_BYTES, owner);
        if (!map) return 0;
        if (!bake_field(map, &bay, Hu3DData + land, NULL)) {
            HuMemDirectFree(map);
            return 0;
        }
        *cache = map;
    }
    bind_field(*cache, GX_TEXMAP2);
    return 1;
}

static int bank_model(int id)
{
    const HU3D_MODEL *m = &Hu3DData[id];
    return m->hsf && !(m->attr & MP6_WATER_NON_MESH) &&
           m->hsf->root && (m->hsf->root->flags & MP6_HSF_BANK);
}

int mp6_water_bind_bank(int layout, const char *surface, const int wrecks[2], float *field)
{
    if (layout == MP6_WATER_CAVE || layout == MP6_WATER_RIVER_FOAM) layout = MP6_WATER_RAPIDS;
    const Bank *bank = NULL;
    for (unsigned i = 0; i < sizeof(banks) / sizeof(*banks); ++i) {
        if (layout != banks[i].profile) continue;
        if (banks[i].surface && (!surface || strcmp(surface, banks[i].surface))) continue;
        bank = banks + i;
        break;
    }
    if (!bank) return 0;

    /* The stage has one bank field, shared by its views and water layers.
     * Rebuild after slot reuse, restore or a replay reset. The last two
     * also renew model generations without freeing the game's allocations.
     * Keep a single renderer-owned page so those resets cannot grow the
     * model heap. DCFlushRange invalidates the previous texture contents. */
    static int id = -1;
    static uint32_t generation;
    static const Bank *last;
    _Alignas(32) static u8 map[FIELD_BYTES];
    static uint64_t missingEpoch;
    static unsigned hullMask;
    const unsigned mask = (wrecks[0] >= 0) | ((wrecks[1] >= 0) << 1);
    if (id < 0 && last == bank && mask == hullMask &&
        missingEpoch == mp6_fi_model_asset_epoch()) return 0;
    if (id < 0 || last != bank || mask != hullMask ||
        generation != mp6_fi_model_generation(id) || !bank_model(id)) {
        id = -1;
        /* During a scene change several models can carry the bank flag.
         * Cache only a model that actually intersects this surface. A
         * miss is good only until the next asset arrives. */
        for (int i = 0; i < HU3D_MODEL_MAX; ++i) {
            if (!bank_model(i) || !bake_field(map, bank, Hu3DData + i, wrecks)) continue;
            id = i;
            break;
        }
        last = bank;
        hullMask = mask;
        if (id < 0) {
            missingEpoch = mp6_fi_model_asset_epoch();
            return 0;
        }
        generation = mp6_fi_model_generation(id);
    }
    bind_field(map, GX2_WATER_BANK_MAP);
    field[0] = bank->x;
    field[1] = bank->z;
    field[2] = 1.f / bank->span;
    field[3] = (255.f / 8.f) * (bank->span / SIDE) / bank->width;
    return 1;
}
#endif
