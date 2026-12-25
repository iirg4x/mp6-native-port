/* MP6 native port -- native renderer stage 0: HSF objects to native geometry.
 *
 * hsfdraw.c's MDObjMesh calls mp6NativeMeshObject once per object, right
 * after it has built that object's display lists. Each batch is converted with
 * mp6_native_mesh_add_batch (include/mp6_native_mesh.h) using the batch's own
 * material for its vertex format, exactly as FaceDraw sets it up.
 *
 * Stage 0 only proves the conversion on real data: MP6_NATIVE_MESH_CHECK=1
 * converts every object the game builds, checks each batch's vertex count
 * against its faces, and prints a summary at exit. Nothing is drawn from it
 * yet and nothing is kept. */
#include "mp6_build.h"
#include "game/hsfformat.h"
#include "game/hu3d.h"
#include "mp6_native_mesh.h"


void mp6_native_models_prepare(const HSF_OBJECT *objPtr, const HSF_DATA *hsf);

void mp6NativeMeshObject(HSF_DATA *hsf, HSF_OBJECT *object, const HSF_FACE *face, int faceCount,
                         const HSF_DRAWDATA *data, int batchCount, const u8 *dlStart, s32 dlSize)
{
    /* The native renderer's resident geometry is made here, at load. */
    mp6_native_models_prepare(object, hsf);
    (void)face;
    (void)faceCount;
    (void)data;
    (void)batchCount;
    (void)dlStart;
    (void)dlSize;
}
