/* MP6 native port -- native model geometry, see include/mp6_native_mesh.h. */
#include "mp6_native_mesh.h"

#include <stdlib.h>
#include <string.h>

/* GX FIFO opcodes as MDFaceDraw's lists use them (the low three bits are the
 * vertex format, always GX_VTXFMT0 there). */
#define DL_NOP 0x00u
#define DL_QUADS 0x80u
#define DL_TRIANGLES 0x90u
#define DL_TRIANGLESTRIP 0x98u
#define DL_TRIANGLEFAN 0xA0u
#define DL_PRIM_MASK 0xF8u

static uint16_t be16(const uint8_t *p)
{
    return (uint16_t)((p[0] << 8) | p[1]);
}

static int grow(void **items, size_t *cap, size_t need, size_t size)
{
    size_t next;
    void *grown;
    if (need <= *cap) return 0;
    next = *cap ? *cap : 64;
    while (next < need) next *= 2;
    grown = realloc(*items, next * size);
    if (!grown) return -2;
    *items = grown;
    *cap = next;
    return 0;
}

/* Aurora's drawable_vertex_count: whole hardware primitives only (a quad run
 * ending in three vertices still makes one triangle). */
static uint32_t drawable(uint8_t prim, uint32_t count)
{
    switch (prim) {
    case DL_QUADS: return count - (count % 4 == 3 ? 0 : count % 4);
    case DL_TRIANGLES: return count - count % 3;
    default: return count >= 3 ? count : 0;
    }
}

/* Aurora's write_idx_buffer for the triangle primitives, over corners
 * first..first+count-1. */
static int emit_indices(Mp6NativeMesh *mesh, uint8_t prim, uint32_t first, uint32_t count)
{
    const uint32_t n = drawable(prim, count);
    uint32_t v, need;
    uint32_t *out;
    if (n == 0) return 0;
    need = prim == DL_QUADS ? (n / 4) * 6 + (n % 4 == 3 ? 3 : 0) : prim == DL_TRIANGLES ? n : (n - 2) * 3;
    if (grow((void **)&mesh->indices, &mesh->indexCap, mesh->indexCount + need, sizeof(uint32_t))) return -2;
    out = mesh->indices + mesh->indexCount;
#define TRI(a, b, c) (*out++ = first + (a), *out++ = first + (b), *out++ = first + (c))
    if (prim == DL_QUADS) {
        for (v = 0; v + 3 < n; v += 4) {
            TRI(v, v + 1, v + 2);
            TRI(v + 2, v + 3, v);
        }
        if (v + 2 < n) TRI(v, v + 1, v + 2);
    } else if (prim == DL_TRIANGLES) {
        for (v = 0; v < n; ++v) *out++ = first + v;
    } else if (prim == DL_TRIANGLEFAN) {
        for (v = 2; v < n; ++v) TRI(0, v - 1, v);
    } else {
        for (v = 2; v < n; ++v) {
            if (v & 1) TRI(v - 1, v - 2, v);
            else TRI(v - 2, v - 1, v);
        }
    }
#undef TRI
    mesh->indexCount += need;
    return 0;
}

int mp6_native_mesh_add_batch(Mp6NativeMesh *mesh, const uint8_t *list, uint32_t bytes,
                              Mp6NativeBatchFormat format)
{
    const size_t corners0 = mesh->cornerCount, indices0 = mesh->indexCount, nbt0 = mesh->nbtCount;
    const size_t bytes0 = mesh->byteCount;
    const uint32_t stride = 2u + (format.nbt ? 18u : 2u) + (format.color ? 2u : 0u) + (format.st ? 2u : 0u);
    uint32_t at = 0;
    int r = -1;

    if (grow((void **)&mesh->batches, &mesh->batchCap, mesh->batchCount + 1, sizeof(Mp6NativeBatch))) return -2;
    while (at < bytes) {
        const uint8_t op = list[at];
        const uint8_t prim = (uint8_t)(op & DL_PRIM_MASK);
        uint32_t count, i, first;
        if (op == DL_NOP) {
            ++at;
            continue;
        }
        if ((prim != DL_QUADS && prim != DL_TRIANGLES && prim != DL_TRIANGLESTRIP && prim != DL_TRIANGLEFAN) ||
            (op & 7u) != 0 || bytes - at < 3) {
            goto fail;
        }
        count = be16(list + at + 1);
        at += 3;
        if ((uint64_t)count * stride > bytes - at) goto fail;
        first = (uint32_t)mesh->cornerCount;
        if (grow((void **)&mesh->corners, &mesh->cornerCap, mesh->cornerCount + count, sizeof(Mp6NativeCorner))) {
            r = -2;
            goto fail;
        }
        if (format.nbt && grow((void **)&mesh->nbt, &mesh->nbtCap, mesh->nbtCount + count, sizeof(mesh->nbt[0]))) {
            r = -2;
            goto fail;
        }
        if (grow((void **)&mesh->bytes, &mesh->byteCap, mesh->byteCount + (size_t)count * stride, 1)) {
            r = -2;
            goto fail;
        }
        memcpy(mesh->bytes + mesh->byteCount, list + at, (size_t)count * stride);
        mesh->byteCount += (size_t)count * stride;
        for (i = 0; i < count; ++i) {
            Mp6NativeCorner *c = &mesh->corners[mesh->cornerCount++];
            const uint8_t *v = list + at;
            c->pos = be16(v);
            v += 2;
            c->nrm = MP6_NATIVE_NO_INDEX;
            c->nbt = MP6_NATIVE_NO_INDEX;
            if (format.nbt) {
                int k;
                for (k = 0; k < 9; ++k) mesh->nbt[mesh->nbtCount][k] = (int16_t)be16(v + 2 * k);
                c->nbt = (uint32_t)mesh->nbtCount++;
                v += 18;
            } else {
                c->nrm = be16(v);
                v += 2;
            }
            c->clr = format.color ? be16(v) : MP6_NATIVE_NO_INDEX;
            v += format.color ? 2 : 0;
            c->st = format.st ? be16(v) : MP6_NATIVE_NO_INDEX;
            at += stride;
        }
        if ((r = emit_indices(mesh, prim, first, count)) != 0) goto fail;
        r = -1;
    }
    {
        Mp6NativeBatch *b = &mesh->batches[mesh->batchCount++];
        b->firstCorner = (uint32_t)corners0;
        b->cornerCount = (uint32_t)(mesh->cornerCount - corners0);
        b->firstIndex = (uint32_t)indices0;
        b->indexCount = (uint32_t)(mesh->indexCount - indices0);
        b->firstByte = (uint32_t)bytes0;
        b->stride = stride;
    }
    return 0;

fail:
    mesh->cornerCount = corners0;
    mesh->indexCount = indices0;
    mesh->nbtCount = nbt0;
    mesh->byteCount = bytes0;
    return r;
}

void mp6_native_mesh_free(Mp6NativeMesh *mesh)
{
    free(mesh->corners);
    free(mesh->indices);
    free(mesh->nbt);
    free(mesh->batches);
    free(mesh->bytes);
    memset(mesh, 0, sizeof(*mesh));
}
