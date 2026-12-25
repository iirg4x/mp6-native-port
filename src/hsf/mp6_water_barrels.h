#ifndef MP6_WATER_BARRELS_H
#define MP6_WATER_BARRELS_H

#include "mp6_water.h"
#include <math.h>

/* A barrel's last ripple is at 59 - 2 + 3.25 * 15 = 105.75 units.
 * Bin the rounded centers, not the models, so the GPU sees the same
 * positions at cell boundaries. Six tiles cover the eight 138-unit cells.
 * The outer rows also serve the fringe beyond the centers at +/-552.
 * The caller zeroes the entire contact array for every water draw. */
static inline void mp6_water_barrel_tiles(float *contacts)
{
    enum { side = GX2_WATER_BARREL_SIDE, size = 184, half = side * size / 2, reach = 106 };
    float *tiles = contacts + GX2_WATER_BARREL_BLOCKS * 4;
    for (int i = 0; i < GX2_WATER_BARREL_BLOCKS * 4; ++i) {
        const unsigned packed = (unsigned)contacts[i];
        if (!packed) continue;
        const float x = (packed & 4095u) * .5f - 1024.f + half;
        const float z = (packed >> 12) * .5f - 1024.f + half;
        const int x0 = (int)fmaxf(0.f, x - reach) / size, x1 = (int)(x + reach) / size;
        const int z0 = (int)fmaxf(0.f, z - reach) / size, z1 = (int)(z + reach) / size;
        for (int row = z0; row <= z1 && row < side; ++row) {
            for (int col = x0; col <= x1 && col < side; ++col) {
                const float dx = fmaxf(0.f, fabsf(x - (col * size + size / 2)) - size / 2);
                const float dz = fmaxf(0.f, fabsf(z - (row * size + size / 2)) - size / 2);
                if (dx * dx + dz * dz >= reach * reach) continue;
                float *tile = tiles + 4 * (row * side + col);
                /* A negative first lane requests the full block search.
                 * Never discard a contact when five or more can overlap. */
                int lane = 0;
                while (lane < 4 && tile[lane] != 0.f) ++lane;
                if (lane == 4) tile[0] = -1.f;
                else tile[lane] = contacts[i];
            }
        }
    }
}

#endif
