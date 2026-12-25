/* src/hsf/mp6_native_mesh.c against hand-built MDFaceDraw display lists. */
#include "mp6_native_mesh.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static uint8_t buf[512];
static uint32_t len;

static void put8(unsigned v) { buf[len++] = (uint8_t)v; }
static void put16(unsigned v) { put8(v >> 8); put8(v & 0xFF); }
static void reset(void) { len = 0; memset(buf, 0, sizeof(buf)); }

static void check_tri(const Mp6NativeMesh *m, size_t i, uint32_t a, uint32_t b, uint32_t c)
{
    assert(m->indices[i] == a && m->indices[i + 1] == b && m->indices[i + 2] == c);
}

int main(void)
{
    Mp6NativeMesh mesh;
    const Mp6NativeBatchFormat plain = {0, 0, 0}, textured = {0, 1, 1}, bump = {1, 0, 1};
    memset(&mesh, 0, sizeof(mesh));

    /* Two triangles, position + normal, padded with NOPs to 32 bytes as GX
     * display lists are. */
    reset();
    put8(0x90); put16(6);
    for (unsigned v = 0; v < 6; ++v) { put16(10 + v); put16(20 + v); }
    while (len % 32) put8(0);
    assert(mp6_native_mesh_add_batch(&mesh, buf, len, plain) == 0);
    assert(mesh.batchCount == 1 && mesh.cornerCount == 6 && mesh.indexCount == 6);
    assert(mesh.corners[0].pos == 10 && mesh.corners[0].nrm == 20 && mesh.corners[0].clr == MP6_NATIVE_NO_INDEX &&
           mesh.corners[0].st == MP6_NATIVE_NO_INDEX && mesh.corners[5].pos == 15);
    check_tri(&mesh, 0, 0, 1, 2);
    check_tri(&mesh, 3, 3, 4, 5);
    /* The raw vertex bytes are kept exactly, without opcodes or padding. */
    assert(mesh.batches[0].firstByte == 0 && mesh.batches[0].stride == 4 && mesh.byteCount == 24);
    assert(memcmp(mesh.bytes, buf + 3, 24) == 0);

    /* Quads with colour and texcoord: (v, v+1, v+2), (v+2, v+3, v), corners
     * continuing after the first batch. */
    reset();
    put8(0x80); put16(8);
    for (unsigned v = 0; v < 8; ++v) { put16(v); put16(100 + v); put16(200 + v); put16(300 + v); }
    assert(mp6_native_mesh_add_batch(&mesh, buf, len, textured) == 0);
    assert(mesh.batchCount == 2 && mesh.batches[1].firstCorner == 6 && mesh.batches[1].cornerCount == 8);
    assert(mesh.batches[1].firstIndex == 6 && mesh.batches[1].indexCount == 12);
    assert(mesh.corners[7].clr == 201 && mesh.corners[7].st == 301);
    assert(mesh.batches[1].firstByte == 24 && mesh.batches[1].stride == 8 && mesh.byteCount == 24 + 64);
    check_tri(&mesh, 6, 6, 7, 8);
    check_tri(&mesh, 9, 8, 9, 6);
    check_tri(&mesh, 12, 10, 11, 12);
    check_tri(&mesh, 15, 12, 13, 10);

    /* A strip alternates winding: (0,1,2) (2,1,3) (2,3,4). Two strips in one
     * list (MDFaceDraw writes each strip face as its own primitive). */
    reset();
    put8(0x98); put16(5);
    for (unsigned v = 0; v < 5; ++v) { put16(v); put16(v); }
    put8(0x98); put16(3);
    for (unsigned v = 0; v < 3; ++v) { put16(50 + v); put16(v); }
    assert(mp6_native_mesh_add_batch(&mesh, buf, len, plain) == 0);
    {
        const Mp6NativeBatch *b = &mesh.batches[2];
        const uint32_t f = b->firstCorner;
        assert(b->cornerCount == 8 && b->indexCount == 12);
        check_tri(&mesh, b->firstIndex + 0, f + 0, f + 1, f + 2);
        check_tri(&mesh, b->firstIndex + 3, f + 2, f + 1, f + 3);
        check_tri(&mesh, b->firstIndex + 6, f + 2, f + 3, f + 4);
        check_tri(&mesh, b->firstIndex + 9, f + 5, f + 6, f + 7);
    }

    /* Bump: a direct 9 x s16 frame instead of the normal index. */
    reset();
    put8(0x90); put16(3);
    for (unsigned v = 0; v < 3; ++v) {
        put16(v);
        for (unsigned k = 0; k < 9; ++k) put16((unsigned)(int16_t)(-(int)(v * 10 + k)) & 0xFFFF);
        put16(400 + v);
    }
    assert(mp6_native_mesh_add_batch(&mesh, buf, len, bump) == 0);
    {
        const Mp6NativeCorner *c = &mesh.corners[mesh.batches[3].firstCorner + 2];
        assert(c->nrm == MP6_NATIVE_NO_INDEX && c->st == 402 && c->nbt == 2);
        assert(mesh.nbt[2][0] == -20 && mesh.nbt[2][8] == -28 && mesh.nbtCount == 3);
    }

    /* A quad run ending in three vertices still draws one triangle; an
     * incomplete triangle list drops its tail. */
    reset();
    put8(0x80); put16(7);
    for (unsigned v = 0; v < 7; ++v) { put16(v); put16(v); }
    put8(0x90); put16(4);
    for (unsigned v = 0; v < 4; ++v) { put16(v); put16(v); }
    assert(mp6_native_mesh_add_batch(&mesh, buf, len, plain) == 0);
    assert(mesh.batches[4].cornerCount == 11 && mesh.batches[4].indexCount == 9 + 3);

    /* Malformed lists leave the mesh untouched. */
    {
        const size_t corners = mesh.cornerCount, indices = mesh.indexCount, batches = mesh.batchCount;
        reset();
        put8(0x90); put16(6);
        put16(1); put16(2); /* only one vertex present */
        assert(mp6_native_mesh_add_batch(&mesh, buf, len, plain) == -1);
        reset();
        put8(0x91); put16(3); /* a second vertex format */
        for (unsigned v = 0; v < 3; ++v) { put16(v); put16(v); }
        assert(mp6_native_mesh_add_batch(&mesh, buf, len, plain) == -1);
        reset();
        put8(0x61); /* not a primitive */
        assert(mp6_native_mesh_add_batch(&mesh, buf, len, plain) == -1);
        assert(mesh.cornerCount == corners && mesh.indexCount == indices && mesh.batchCount == batches);
        assert(mesh.byteCount == mesh.batches[batches - 1].firstByte +
                                 (size_t)mesh.batches[batches - 1].cornerCount * mesh.batches[batches - 1].stride);
    }

    mp6_native_mesh_free(&mesh);
    assert(mesh.corners == NULL && mesh.batchCount == 0);
    puts("native mesh: PASS");
    return 0;
}
