/* Exercise the actual patched selection loops without loading game assets. */
#include <stddef.h>
#include <stdio.h>

typedef struct { float x, y, z; } Vec;
typedef struct { Vec *data; int count; } VertexList;
typedef struct { struct { VertexList *vertex; } mesh; } Object;

enum { HEAP_HEAP = 1, CAPACITY = 257 };
static Vec *table[CAPACITY];
static size_t requested;

static void *HuMemDirectMallocNum(int heap, size_t bytes, unsigned tag) {
    requested = bytes;
    /* Always supply full storage so a bad byte count fails safely. */
    return table;
}

static int check(int count, int step) {
    Vec data[CAPACITY] = {0};
    VertexList list = {data, count};
    Object model = {{&list}};
    Object *object = &model;
    Vec *vertices, **topEdgeVertices;
    int vertexIndex, peakVertexIndex, topEdgeVertexCount;
    float topEdgeY;
    const int expected = (count + step - 1) / step;

    requested = 0;
    for (int i = 0; i < count; ++i) {
        data[i].y = i % step == 0 ? -1.0f : -3.0f;
        table[i] = NULL;
    }

#include "ripple_setup.inc"

    if (requested != expected * sizeof(table[0])) {
        fprintf(stderr, "%d vertices need %zu bytes, allocated %zu\n",
                expected, expected * sizeof(table[0]), requested);
        return 1;
    }
    if (topEdgeVertexCount != expected || peakVertexIndex != expected) return 2;
    for (int i = 0; i < expected; ++i)
        if (table[i] != &data[i * step]) return 3;
    return 0;
}

int main(void) {
    return check(1, 1) || check(11, 3) || check(CAPACITY, 2) || check(CAPACITY, 1);
}
