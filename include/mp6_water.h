#ifndef MP6_WATER_H
#define MP6_WATER_H

#include "../third_party/aurora/include/aurora/gx_water.h"
#include "mp6_bay_surface.h"

/* Port-owned HSF_OBJECT bit. Set at load for the actual water sheet only.
 * The original draw, its shadows, refraction, coverage and depth stay intact. */
#define MP6_HSF_WATER (1u << 24)
#define MP6_HSF_FLOATING (1u << 23)
#define MP6_HSF_BANK (1u << 22)

/* These slots use the hsf union for a callback or the camera's -1
 * sentinel. Camera animation explicitly clears the hook flag. */
#define MP6_WATER_NON_MESH (HU3D_ATTR_HOOKFUNC | HU3D_ATTR_CAMERA | HU3D_ATTR_REFLECT_MODEL)

#ifdef __cplusplus
extern "C" {
#endif
struct Hu3DDrawObj_s;
int mp6_water_projected(float modelView[3][4], int layout, int night);
int mp6_water_mesh(const struct Hu3DDrawObj_s *draw, unsigned material);
int mp6_water_bay(float modelView[3][4], int night, int land, unsigned owner, void **cache, const MP6BayFrame *bay);
int mp6_water_bind_coast(int land, unsigned owner, void **cache);
int mp6_water_bind_bank(int layout, const char *surface, const int wrecks[2], float *field);
void mp6_water_rider(unsigned player, unsigned view, float x, float y, float z, float dx, float dz);
void mp6_water_end(void);
#ifdef __cplusplus
}
#endif
#endif
