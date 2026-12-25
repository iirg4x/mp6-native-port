/* The heap index's per-tag live counts (src/os/heap_index.c) must match a
 * plain reference through random adds and removes, including the
 * backward-shift deletes of colliding tags. */
#include "mp6_heap_index.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void aurora_texture_sources_released(const void *begin, const void *end)
{
    (void)begin;
    (void)end;
}

/* Native model display lists (mp6_native_draw.c) are not part of this test. */
void mp6_native_models_released(const void *start, const void *end)
{
    (void)start;
    (void)end;
}

#define TAGS 600

static char g_heap[4096];

int main(void)
{
    static uint32_t tags[TAGS];
    static int32_t live[TAGS];
    Mp6HeapIndex *index;
    unsigned seed = 12345;
    int i, step;
    mp6_heap_index_register(g_heap, sizeof(g_heap));
    index = mp6_heap_index_find(g_heap);
    if (!index) { printf("no index\n"); return 1; }
    for (i = 0; i < TAGS; i++) {
        /* Clustered values so many tags share probe runs. */
        tags[i] = (i < 300) ? (uint32_t)(0x10000000u + i * 1024u) : (uint32_t)(i * 2654435761u);
    }
    for (step = 0; step < 200000; step++) {
        int t;
        seed = seed * 1103515245u + 12345u;
        t = (int)((seed >> 8) % TAGS);
        if (live[t] > 0 && ((seed >> 4) & 1)) {
            mp6_heap_index_tag_add(index, tags[t], -1);
            live[t]--;
        } else if ((seed >> 5) % 3 == 0) {
            mp6_heap_index_tag_add(index, tags[t], 1);
            live[t]++;
        }
        if ((step & 1023) == 0 || step == 199999) {
            for (i = 0; i < TAGS; i++) {
                int32_t got = mp6_heap_index_tag_count(index, tags[i]);
                if (got != live[i]) {
                    printf("step %d tag %08x: counted %d, live %d\n", step, tags[i], got, live[i]);
                    return 1;
                }
            }
        }
    }
    /* Free everything; the table must come back empty. */
    for (i = 0; i < TAGS; i++) {
        while (live[i] > 0) {
            mp6_heap_index_tag_add(index, tags[i], -1);
            live[i]--;
        }
    }
    if (index->tagSlots != 0 || mp6_heap_index_tag_count(index, tags[7]) != 0) {
        printf("table not empty: %d slots\n", index->tagSlots);
        return 1;
    }
    /* A free of a tag never counted makes the counts unknown, not wrong. */
    mp6_heap_index_tag_add(index, 0xDEADBEEFu, -1);
    if (mp6_heap_index_tag_count(index, tags[0]) != -1) {
        printf("lost track but still trusted\n");
        return 1;
    }
    printf("heap tag counts: PASS\n");
    return 0;
}
