/* MP6 native port -- tight particle shapes (src/hsf/mp6_particle_hull.c).
 *
 * game/hsfanim.c draws a particle pool as one display list of GX_QUADS: every
 * particle is a full square of its bitmap, alpha tested (texture alpha times
 * the particle's alpha must reach 1). Most particle bitmaps are a shape (a
 * star, a blob) on transparent texels, so most of each square's pixels fail
 * the test: the GPU shades them for nothing. The party departure's star
 * tunnel draws about 700 large stars a frame.
 *
 * Here each pool gets, once per bitmap, the convex polygon (at most
 * MP6_PARTICLE_HULL_MAX corners) around every square position whose bilinear
 * sample can touch a non-zero alpha texel, and draws each particle as that
 * polygon (a triangle fan) cut from its own square: positions are the
 * square's own affine map of the polygon's texture coordinates, so every
 * pixel the polygon covers gets the attributes the square gave it, and every
 * pixel it leaves out failed the alpha test before. Same picture, fewer
 * fragments.
 *
 * Kept as squares: animated pools (their texture matrix picks a sub-image per
 * frame), bitmaps whose polygon would not save at least 15% of the square,
 * and bitmaps Aurora gives a generated mip chain (anisotropic filtering on:
 * a coarser level spreads alpha past the level-0 outline).
 *
 * MP6_PARTICLE_HULL=0 draws every pool as squares again. */
#ifndef MP6_PARTICLE_HULL_H
#define MP6_PARTICLE_HULL_H

#include "mp6_build.h"
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MP6_PARTICLE_HULL_MAX 8

struct Hu3DParticle_s;

/* The anisotropy Aurora was last given (aurora_set_texture_filtering): above
 * 1, colour textures of 16 px and more get a generated mip chain. */
void mp6_particle_hull_note_anisotropy(unsigned anisotropy);

/* Pure: the polygon for one bitmap. fmt is the sprite bitmap format
 * (ANIMBMP dataFmt & 0xF), data/pal the raw big-endian GC texture and its
 * RGB5A3 palette. Writes st[2*k], st[2*k+1] for k < return value, in the
 * square's own corner order (positive area in s,t); 0 when the square stays. */
int mp6_particle_hull_compute(int fmt, int width, int height, const void *data, const void *pal, int palNum,
                              float *st);

/* Called by Hu3DParticleCreate (game/hsfanim.c) once the pool's square
 * display list exists: (re)builds its polygon draw, or leaves it squares. */
void mp6_particle_hull_create(struct Hu3DParticle_s *particle);

/* Called by particleFunc once the squares are in particle->vtxBuf. When the
 * pool draws as polygons: fills their positions, binds them as GX_VA_POS and
 * returns the display list to call (its size in *dlSize); NULL draws the
 * squares as before. */
const void *mp6_particle_hull_begin(struct Hu3DParticle_s *particle, uint32_t *dlSize);

/* After a non-NULL mp6_particle_hull_begin: binds the polygon's texture
 * coordinates as GX_VA_TEX0. */
void mp6_particle_hull_bind_st(struct Hu3DParticle_s *particle);

#define mp6_particle_hull_check(particle) ((void)0)

#ifdef __cplusplus
}
#endif

#endif /* MP6_PARTICLE_HULL_H */
