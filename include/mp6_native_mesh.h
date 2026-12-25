/* MP6 native port -- native model geometry (native renderer, stage 0).
 *
 * At model load the game builds one display list per draw batch (hsfdraw.c
 * MDFaceDraw). Each list is a fixed format: primitives of 16-bit indices into
 * the object's position, normal, colour and texcoord arrays (or, for bump
 * materials, a direct 9 x s16 normal/binormal/tangent frame instead of the
 * normal index). This module reads those lists ONCE and turns them into
 * native geometry: one "corner" per emitted vertex holding its attribute
 * indices, and a triangle index list over the corners in exactly the order
 * the GX path draws (Aurora's command_processor.cpp write_idx_buffer rules for
 * quads, triangles and strips). The arrays themselves stay separate, so a
 * deformed model only refreshes its positions and normals.
 *
 * Pure data, no GPU and no game state: tests/native/native_mesh_selftest.c. */
#ifndef MP6_NATIVE_MESH_H
#define MP6_NATIVE_MESH_H

#include <stddef.h>
#include <stdint.h>

#define MP6_NATIVE_NO_INDEX 0xFFFFu

/* One emitted vertex: indices into the object's arrays (MP6_NATIVE_NO_INDEX
 * when the batch has no such attribute). nbt is the corner's slot in the
 * mesh's NBT frames, or MP6_NATIVE_NO_INDEX. */
typedef struct {
    uint16_t pos, nrm, clr, st;
    uint32_t nbt;
} Mp6NativeCorner;

/* A batch's vertex format, from the material (MDFaceDraw / FaceDraw). */
typedef struct {
    int nbt;   /* direct 9 x s16 NBT frame replaces the normal index */
    int color; /* vtxMode 5: a colour index */
    int st;    /* attrNum > 0: a texcoord index */
} Mp6NativeBatchFormat;

typedef struct {
    uint32_t firstCorner, cornerCount;
    uint32_t firstIndex, indexCount; /* triangles: indexCount / 3 */
    /* The batch's vertices as the display list holds them (cornerCount x
     * stride bytes from firstByte in `bytes`), for drawing them resident. */
    uint32_t firstByte, stride;
} Mp6NativeBatch;

typedef struct {
    Mp6NativeCorner *corners;
    size_t cornerCount, cornerCap;
    uint32_t *indices; /* into corners */
    size_t indexCount, indexCap;
    int16_t (*nbt)[9];
    size_t nbtCount, nbtCap;
    Mp6NativeBatch *batches;
    size_t batchCount, batchCap;
    uint8_t *bytes;
    size_t byteCount, byteCap;
} Mp6NativeMesh;

/* Appends one batch parsed from a display list of `bytes` bytes. Returns 0,
 * or -1 for a list that does not match the format (the mesh is left as it was
 * before the call), or -2 when out of memory. */
int mp6_native_mesh_add_batch(Mp6NativeMesh *mesh, const uint8_t *list, uint32_t bytes,
                              Mp6NativeBatchFormat format);
void mp6_native_mesh_free(Mp6NativeMesh *mesh);

#endif
