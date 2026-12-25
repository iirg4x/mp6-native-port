/* Exercise the actual battle-results list body without running a board. */
#include <assert.h>
#include <stdint.h>
#include <stdlib.h>

typedef uint32_t u32;
enum { GX_QUADS, GX_VTXFMT0 };
static struct { int mallocNo; } model_data, *model = &model_data;
static struct { void *displayList; u32 displayListSize; } data, *renderer = &data;
static void *storage;
static u32 allocated, count, vertex, field, recording, drawing;

static void *ResultDisplayListAlloc(u32 size, int owner) {
    assert(owner == model->mallocNo && !storage);
    allocated = size;
    storage = malloc(size);
    assert(storage);
    return storage;
}
static void GXBeginDisplayList(void *ptr, u32 capacity) {
    assert(!recording && !drawing && ptr == storage && capacity == allocated);
    recording = 1;
}
static void GXBegin(int primitive, int format, u32 amount) {
    assert(recording && !drawing && primitive == GX_QUADS && format == GX_VTXFMT0);
    drawing = 1;
    count = amount;
    field = vertex = 0;
}
static void GXPosition1x16(u32 index) {
    assert(drawing && field == 0 && index == vertex && vertex < count);
    field = 1;
}
static void GXColor1x16(u32 index) {
    assert(drawing && field == 1 && index == vertex / 4);
    field = 2;
}
static void GXTexCoord1x16(u32 index) {
    assert(drawing && field == 2 && index == vertex);
    ++vertex;
    field = 0;
}
static void GXEnd(void) {
    assert(drawing && recording && vertex == count && field == 0);
    drawing = 0;
}
static u32 GXEndDisplayList(void) {
    assert(recording && !drawing);
    recording = 0;
    u32 padded = (3 + vertex * 6 + 31) & ~31u;
    assert(padded <= allocated);
    return padded;
}
static void record(int particleCount) {
    void *displayList;
    int particleIndex, vertexIndex;
#include "record.inc"
    assert(vertex == particleCount * 4 && !recording && !drawing);
    assert(renderer->displayList == storage && renderer->displayListSize <= allocated);
    free(storage);
    storage = NULL;
}
int main(void) {
    model->mallocNo = 7;
    record(1);
    for (int i = 0; i < 4; ++i)
        record(60);
    record(256);
    return 0;
}
