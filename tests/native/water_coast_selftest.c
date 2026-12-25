/* Host-only tests. Use the real HSF layout, matrix routines and GX tile order.
 * The hook owns the bay map. The common field is renderer storage. */
#include "game/hu3d.h"
#include "mp6_water.h"
#include "../../src/hsf/mp6_water_barrels.h"
#include "mp6_fi_model.h"
#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <string.h>
#include "../../src/os/sdk_math_aliases.inc"

static HU3D_MODEL models[HU3D_MODEL_MAX];
HU3D_MODEL *Hu3DData = models;
static unsigned generation, allocations, freed, uploads, flushes;
static uint64_t epoch = 1;
static u8 pages[4][512 * 512 * 4];
static const u8 *bound;
static int loaded_slot;

uint32_t mp6_fi_model_generation(int id) { return generation + id; }
uint64_t mp6_fi_model_asset_epoch(void) { return epoch; }
void mtxRotCat(Mtx m, float x, float y, float z)
{
    assert(!x && !y && !z);
}
void mtxTransCat(Mtx m, float x, float y, float z)
{
    m[0][3] += x;
    m[1][3] += y;
    m[2][3] += z;
}

static u8 *allocate_map(int pool, unsigned size, unsigned owner)
{
    assert(pool == 2 && size == sizeof(pages[0]) && owner == 73 && allocations < 4);
    return pages[allocations++];
}
static void upload(const u8 *map, int width, int height, int format)
{
    assert(width == 512 && height == 512 && format == GX_TF_RGBA8);
    bound = map;
    uploads++;
}
#undef HuMemDirectMallocNum
#undef HuMemDirectFree
#undef DCFlushRange
#undef GXInitTexObj
#undef GXInitTexObjLOD
#undef GXLoadTexObj
#define HuMemDirectMallocNum allocate_map
#define HuMemDirectFree(ptr) (++freed)
#define DCFlushRange(ptr, size) (++flushes)
#define GXInitTexObj(tex, map, w, h, fmt, ...) upload(map, w, h, fmt)
#define GXInitTexObjLOD(...) ((void)0)
#define GXLoadTexObj(tex, slot) (loaded_slot = (slot))
#include "../../src/hsf/mp6_water_coast.c"

static void test_slots(void)
{
    const int wrecks[] = {-1, -1};
    float field[4] = {0};
    /* Camera animation clears HOOKFUNC but keeps -1 in the pointer union. */
    models[0].attr = HU3D_ATTR_CAMERA | HU3D_ATTR_CAMERA_MOTION;
    models[1].attr = HU3D_ATTR_HOOKFUNC;
    models[2].attr = HU3D_ATTR_REFLECT_MODEL;
    for (int i = 0; i < 3; ++i) models[i].hsf = (HSF_DATA *)(uintptr_t)-1;
    assert(!mp6_water_bind_bank(MP6_WATER_BARRELS, NULL, wrecks, field));
    assert(!allocations && !uploads);

    /* The vertical quad crosses y=-1 at z=-200, halfway between texels. */
    HuVecF p[] = {{-610,-50,0},{610,-50,0},{-610,50,0},{610,50,0}};
    HSF_FACE quad = {.typeSrc = HSF_FACE_QUAD};
    for (int i = 0; i < 4; ++i) quad.index[i].vertex = i;
    HSF_BUFFER vertices = {.count = 4, .data = p}, faces = {.count = 1, .data = &quad};
    HSF_OBJECT mesh = {.type = HSF_OBJ_MESH, .name = "obj27", .flags = MP6_HSF_BANK};
    mesh.mesh.base.scale = (HuVecF){1, 1, 1};
    mesh.mesh.vertex = &vertices;
    mesh.mesh.face = &faces;
    /* One opaque warm texel surrounded by transparent green padding.
     * An RGBA8 tile stores AR pairs in its first half, GB in its second. */
    u8 tile[64] = {0};
    for (int i = 0; i < 16; ++i) tile[32 + 2*i] = 255;
    tile[0] = 255;
    tile[1] = 195;
    tile[32] = 140;
    tile[33] = 72;
    HSF_BITMAP bitmap = {.dataFmt = 6, .pixSize = 32, .sizeX = 4, .sizeY = 4, .data = tile};
    HSF_ATTRIBUTE attribute = {.bitmap = &bitmap};
    s32 slot = 0;
    HSF_MATERIAL material = {.color = {255, 255, 255}, .attrNum = 1, .attr = &slot};
    HSF_DATA hsf = {.object = &mesh, .root = &mesh, .objectNum = 1,
                    .material = &material, .materialNum = 1,
                    .attribute = &attribute, .attributeNum = 1};
    HU3D_MODEL *m = models + 3;
    m->hsf = &hsf;
    m->mallocNo = 73;
    m->scale = (HuVecF){1, 1, 1};
    m->pos.z = -200;
    PSMTXIdentity(m->mtx);
    ++epoch;
    assert(mp6_water_bind_bank(MP6_WATER_BARRELS, NULL, wrecks, field));
    assert(loaded_slot == GX2_WATER_BANK_MAP && bound && ((uintptr_t)bound % 32) == 0);
    const u8 *page = bound;
    assert(field[0] == 0 && field[1] == -200 && field[2] > 0 && field[3] > 0);
    assert(page[index_at(256, 256)] == 4);
    assert(page[index_at(256, 267)] == 92);
    assert(page[index_at(256, 0)] == 255);
    /* Check the packed GBA channels on both sides of the traced edge,
     * including texels filled by the two distance sweeps. */
    for (int z = 235; z < 278; ++z) {
        int at = index_at(256, z);
        assert(page[at + 31] == 195 && page[at + 32] == 140 && page[at - 1] == 72);
    }
    assert(mp6_water_bind_bank(MP6_WATER_BARRELS, NULL, wrecks, field));
    assert(!allocations && flushes == 1 && uploads == 2);

    /* Restore and the unlocked frame-rate toggle renew the model generation
     * without freeing the live model. Neither may grow the game arena. */
    for (int i = 0; i < 4; ++i) {
        tile[1] = 100 + i;
        ++generation;
        ++epoch;
        assert(mp6_water_bind_bank(MP6_WATER_BARRELS, NULL, wrecks, field));
        assert(bound == page && !allocations && flushes == 2 + i);
        assert(get_tint(page + index_at(256, 267)).r == 100 + i);
    }

    /* No stale bank survives deletion, a failed bake, or a new occupant. */
    m->hsf = NULL;
    assert(!mp6_water_bind_bank(MP6_WATER_BARRELS, NULL, wrecks, field));
    m->hsf = &hsf;
    mesh.name = "sky";
    ++generation;
    ++epoch;
    assert(!mp6_water_bind_bank(MP6_WATER_BARRELS, NULL, wrecks, field));
    assert(!allocations && !freed && uploads == 6);
    mesh.name = "obj27";
    ++generation;
    ++epoch;
    m->pos.z += 100;
    assert(mp6_water_bind_bank(MP6_WATER_BARRELS, NULL, wrecks, field));
    assert(bound == page && !allocations && flushes == 6);
    assert(page[index_at(256, 256)] > 100);

    /* The custom Castaway Bay hook has its own lifetime and texture slot. */
    void *cache = NULL;
    assert(!mp6_water_bind_coast(3, 73, &cache));
    assert(allocations == 1 && freed == 1 && !cache);
    mesh.name = "STland1";
    m->pos.y = MP6_BAY_LEVEL;
    assert(mp6_water_bind_coast(3, 73, &cache));
    assert(bound == pages[1] && loaded_slot == GX_TEXMAP2 && cache == bound);
    assert(mp6_water_bind_coast(3, 73, &cache));
    assert(allocations == 2 && freed == 1 && flushes == 7);

    /* A scene change can leave an earlier tagged model alive. Its mesh
     * has no intersection with the new surface. A late-arriving bank in
     * another slot must replace that miss without touching the old model. */
    ++generation;
    ++epoch;
    assert(!mp6_water_bind_bank(MP6_WATER_BARRELS, NULL, wrecks, field));
    HSF_OBJECT wall = mesh;
    wall.name = "obj27";
    HSF_DATA next = {.object = &wall, .root = &wall, .objectNum = 1};
    models[4] = *m;
    models[4].hsf = &next;
    models[4].pos = (HuVecF){0, 0, -200};
    ++epoch;
    assert(mp6_water_bind_bank(MP6_WATER_BARRELS, NULL, wrecks, field));
    assert(bound == page && flushes == 8 && page[index_at(256, 256)] == 4);
    assert(mp6_water_bind_bank(MP6_WATER_BARRELS, NULL, wrecks, field));
    assert(flushes == 8 && allocations == 2);
    models[4].hsf = NULL;
    assert(!mp6_water_bind_bank(MP6_WATER_BARRELS, NULL, wrecks, field));
    m->hsf = NULL;
}

static void test_atlas(void)
{
    u8 *map = pages[3];
    memset(map, 255, sizeof(pages[3]));
    Bank sheet = {.span = SIDE};
    Bake b = {.map = map, .bank = &sheet, .pixelScale = 1, .x0 = 1, .x1 = 254,
              .z0 = 1, .z1 = 254, .tint = {189, 128, 64}};
    segment(&b, (CoastPoint){200, 245}, (CoastPoint){310, 270});
    extend_shelf(&b, 1);
    extend_shelf(&b, -1);
    assert(b.drawn && map[index_at(200, 245)] == 0);
    BankColor color = get_tint(map + index_at(200, 245));
    assert(color.r == 189 && color.g == 128 && color.b == 64);
    for (int z = 0; z < SIDE; ++z)
        for (int x = 0; x < SIDE; ++x)
            if (x >= 255 || z >= 255 || !x || !z) assert(map[index_at(x, z)] == 255);

    /* The sloping bed is independent of triangle winding. */
    const HuVecF p[3] = {{0, 0, 0}, {80, -40, 0}, {0, 0, 80}};
    const HuVecF flipped[3] = {p[0], p[2], p[1]};
    b.x0 = b.z0 = 257;
    b.x1 = b.z1 = SIDE - 2;
    for (int i = 0; i < 2; ++i) {
        memset(map, 255, sizeof(pages[3]));
        sand_height(&b, i ? flipped : p);
        assert(map[index_at(265, 265)] == 83);
        assert(map[index_at(295, 265)] == 143);
        assert(map[index_at(319, 319)] == 255);
        assert(map[index_at(256, 265)] == 255);
    }
}
static void test_barrel_tiles(void)
{
    float contacts[GX2_WATER_BARREL_VECS * 4 + 1];
    const int end = GX2_WATER_BARREL_VECS * 4;
    const int base = GX2_WATER_BARREL_BLOCKS * 4;
    assert(GX2WaterSurfaceFloats(MP6_WATER_BARRELS) == GX2_WATER_BASE_FLOATS + end);
    assert(GX2WaterFloatCount(MP6_WATER_BARRELS | GX2_WATER_BANK) <= GX2_WATER_FLOATS);
    /* Probe corners and both sides of the outer foam cutoff on each axis.
     * The first bank float must survive even at the last possible slot. */
    const float probe[] = {-552.f, -368.f, -290.f, -289.5f, -184.f, -106.5f, -106.f,
                           -.5f, 0.f, 105.5f, 106.f, 184.f, 368.f, 551.5f, 552.f};
    for (unsigned i = 0; i < sizeof(probe) / sizeof(*probe); ++i) {
        for (unsigned j = 0; j < sizeof(probe) / sizeof(*probe); ++j) {
            memset(contacts, 0, sizeof(contacts));
            const float x = probe[i], z = probe[j];
            contacts[end] = 123.f;
            contacts[base - 1] = (x + 1024.f) * 2.f + (z + 1024.f) * 8192.f;
            mp6_water_barrel_tiles(contacts);
            assert(contacts[end] == 123.f);
            for (int t = 0; t < 36; ++t) {
                const float left = t % 6 * 184 - 552, top = t / 6 * 184 - 552;
                const float dx = x - fminf(left + 184, fmaxf(left, x));
                const float dz = z - fminf(top + 184, fmaxf(top, z));
                const int hit = dx * dx + dz * dz < 106 * 106;
                assert(contacts[base + 4 * t] == (hit ? contacts[base - 1] : 0.f));
            }
        }
    }
    for (int n = 4; n <= 6; ++n) {
        memset(contacts, 0, sizeof(contacts));
        for (int i = 0; i < n; ++i)
            contacts[i] = (1024 + (i % 3) * 138) * 2 + (1024 + (i / 3) * 138) * 8192;
        mp6_water_barrel_tiles(contacts);
        const float *tile = contacts + base + 4 * (3 * 6 + 3);
        if (n == 4) assert(!memcmp(tile, contacts, 4 * sizeof(float)));
        else assert(tile[0] < 0.f);
    }
}

static void test_bay_surface(void)
{
    MP6BayFrame frame = {{-1, -1}, {0}};
    mp6_bay_flow(&frame, -.001f, -.002f, 12000.f, 11000.f);
    assert(fabsf(frame.flow[0] + .6f) < .0001f);
    assert(fabsf(frame.flow[1] + 1.1f) < .0001f);
    mp6_bay_flow(&frame, -.003f, -.0025f, 12000.f, 11000.f);
    assert(fabsf(frame.flow[2] + 1.2f) < .0001f);
    assert(fabsf(frame.flow[3] + .275f) < .0001f);
    /* Replay halfway back along the previous tick. */
    assert(fabsf(frame.flow[0] - .5f * frame.flow[2] + 1.2f) < .0001f);
    mp6_bay_flow(&frame, -.003f, -.0025f, 12000.f, 11000.f);
    assert(frame.flow[2] == 0.f && frame.flow[3] == 0.f);
    assert(bay.height == MP6_BAY_LEVEL);
    for (int d = 0; d <= 120; ++d) {
        float y = mp6_bay_height(-200.f, -200.f - d, 3500.f);
        assert(y >= MP6_BAY_LEVEL - .5f && y <= MP6_BAY_LEVEL + .5f);
        assert(y > -187.7f && y < -184.5f); /* hull below, wake visible */
        assert(mp6_bay_height(-200.f, -200.f - d, -500.f) == y);
    }
    assert(mp6_bay_height(-200.f, -200.f, -2000.f) == -200.f);
    assert(mp6_bay_height(-200.f, -260.f, 4000.f) == MP6_BAY_LEVEL);
}

int main(void)
{
    test_bay_surface();
    test_barrel_tiles();
    test_slots();
    test_atlas();
    return 0;
}
