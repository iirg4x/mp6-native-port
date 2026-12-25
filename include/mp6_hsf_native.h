/* Native HSF model deserializer (src/hsf/hsf_load_native.c). HSF files are
 * big-endian with 32-bit pointers, built to be used in place on the GameCube;
 * here pointer fields are 8 bytes, so struct offsets never match the file.
 * The loader reads the file explicitly (include/be.h) and builds a fresh graph
 * of native HSF_* structs that hsfdraw/hsfman use unmodified, like the patched
 * HuSprAnimRead does for ANIM sprites. The hsfload.c patch calls it;
 * MP6_HSF_STUB=1 selects an empty stub instead, to isolate loader bugs. */
#ifndef MP6_HSF_NATIVE_H
#define MP6_HSF_NATIVE_H

#include "game/hsfformat.h"

#ifdef __cplusplus
extern "C" {
#endif

/* `data` is a decoded, still big-endian HSF image owned by the model forever
 * (string fields point into it), as with the original LoadHSF.
 * stringTableOut, when non-NULL, is cleared first and set only after a
 * complete load. Returns a HEAP_MODEL HSF_DATA graph; never NULL (malformed
 * input gives an inert root, allocation failure is fatal). */
HSF_DATA *MP6_LoadHSFNative(void *data, char **stringTableOut);

#ifdef __cplusplus
}
#endif

#endif /* MP6_HSF_NATIVE_H */
