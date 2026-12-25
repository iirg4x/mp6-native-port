#ifndef AURORA_GX_WATER_H
#define AURORA_GX_WATER_H

/* Shared FIFO layout for the native game, frame walker and decoder.
 * These declarations deliberately do not pull in either GX SDK. */
/* Stable IDs shared with the water shader and cached pipeline keys. */
enum {
    MP6_WATER_NONE = 0,
    MP6_WATER_HARBOR = 1,
    MP6_WATER_BARRELS = 2,
    MP6_WATER_PIER = 3,
    MP6_WATER_FALLS = 4,
    MP6_WATER_CAVE = 5,
    MP6_WATER_RAPIDS = 6,
    MP6_WATER_BASIN = 7,
    MP6_WATER_UNDERWATER = 8,
    MP6_WATER_BAY = 9,
    MP6_WATER_MENU = 10,
    MP6_WATER_STREAM = 11,
    MP6_WATER_POND = 12,
    MP6_WATER_RACE = 13,
    MP6_WATER_SEA = 14,
    MP6_WATER_SLIDE = 15,
    MP6_WATER_MOON = 16,
    MP6_WATER_FLUME = 17,
    MP6_WATER_BROOK = 18,
    MP6_WATER_BEACH = 19,
    MP6_WATER_CASCADE = 20,
    MP6_WATER_RIVER_FOAM = 21,
    MP6_WATER_SPRING = 22,
    MP6_WATER_SPOUT = 23,
    MP6_WATER_COUNT
};

/* 3x4 world matrix, camera position + clock, surface parameters, then
 * only the contact data the material reads. */
#define GX2_WATER_BASE_FLOATS 20
/* A bank field adds its origin, UV scale and foam width after the moving
 * contacts. It uses a spare material binding only on tagged surfaces. */
#define GX2_WATER_BANK 0x80u
#define GX2_WATER_BANK_MAP 6
#define GX2_WATER_RAFTS 12
/* The largest payload is the barrel field, its 6x6 lookup and a bank.
 * The shader metadata stores the length in one byte. */
#define GX2_WATER_BARREL_BLOCKS 16
#define GX2_WATER_BARREL_SIDE 6
#define GX2_WATER_BARREL_VECS (GX2_WATER_BARREL_BLOCKS + GX2_WATER_BARREL_SIDE * GX2_WATER_BARREL_SIDE)
#define GX2_WATER_FLOATS (GX2_WATER_BASE_FLOATS + (GX2_WATER_BARREL_VECS + 1) * 4)
#if GX2_WATER_FLOATS > 255 || 2 * GX2_WATER_RAFTS > GX2_WATER_BARREL_VECS
#error Water payload exceeds storage
#endif
static inline unsigned GX2WaterSurfaceFloats(unsigned profile)
{
    switch (profile) {
    case MP6_WATER_FALLS: return GX2_WATER_BASE_FLOATS + 2 * GX2_WATER_RAFTS * 4;
    case MP6_WATER_BARRELS: return GX2_WATER_BASE_FLOATS + GX2_WATER_BARREL_VECS * 4;
    case MP6_WATER_HARBOR: return GX2_WATER_BASE_FLOATS + 8 * 4;
    case MP6_WATER_BASIN:
    case MP6_WATER_CASCADE: return GX2_WATER_BASE_FLOATS + 4;
    case MP6_WATER_BROOK: return GX2_WATER_BASE_FLOATS + 2 * 4;
    case MP6_WATER_FLUME: return GX2_WATER_BASE_FLOATS + 4 * 4;
    case MP6_WATER_BAY:
    case MP6_WATER_CAVE:
    case MP6_WATER_RAPIDS: return GX2_WATER_BASE_FLOATS + 6 * 4;
    default: return profile && profile < MP6_WATER_COUNT ? GX2_WATER_BASE_FLOATS : 0;
    }
}

static inline unsigned GX2WaterFloatCount(unsigned profile)
{
    const unsigned count = GX2WaterSurfaceFloats(profile & ~GX2_WATER_BANK);
    return count && (profile & GX2_WATER_BANK) ? count + 4 : count;
}

#ifdef __cplusplus
extern "C" {
#endif
void GX2BeginWater(unsigned profile, const float values[GX2_WATER_FLOATS]);
void GX2EndWater(void);
/* Signed interpolation ticks, applied during decode or retained replay. */
void GX2SetWaterReplayPhase(float ticks);
#ifdef __cplusplus
}
#endif
#endif
