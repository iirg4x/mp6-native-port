/* HuMemDirect*, ported (replaces game/malloc.c, whose MWCC asm captured the
 * caller's return address; __builtin_return_address(0) is the equivalent).
 * HeapTbl/HeapSizeTbl are the original data.
 *
 * HEAP_MODEL and HEAP_HEAP are larger than on the GameCube: the native HSF
 * loader builds a fresh native copy of every model instead of fixing pointers
 * in place. Those baseline sizes live in include/mp6_heap_scale.h, and
 * HuMemInitAll rewrites HeapSizeTbl at the active Expanded-heaps scale, so
 * every consumer here sees the active capacities (identical at scale 1). */
#include "game/memory.h"
#include "game/init.h"
#include "dolphin/os.h"
#include "mp6_retaddr.h" /* MP6_RETURN_ADDRESS: free on the web */
#include "mp6_boot.h" /* mp6_tick_count */
#include "mp6_savestate.h"
#ifdef _WIN32
#include "host.h"
#endif
#include "mp6_alloc_size.h"
#include "mp6_anim_native.h"
#include "mp6_gxarray_registry.h"
#include "mp6_heap_scale.h" /* Enhancements: expanded HuMem capacities */
#include "mp6_diag_probe.h" /* pull-side heap snapshot -- see the block at the end */
#include "mp6_console.h"    /* the MP6_ALLOC_CENSUS_START_TICK runtime lever */
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>

_Static_assert(MP6_HEAP_TABLE_LEN == HEAP_MAX,
               "mp6_heap_scale.h's table length must equal the decomp's HEAP_MAX");
_Static_assert(MP6_HEAP_FIXED_COUNT < HEAP_MAX,
               "HEAP_SPACE must stay outside the configured/scaled range");

/* The live table. Written once by HuMemInitAll from the baseline constants
 * (never multiplied IN PLACE -- a second call would compound the scale), and
 * a second time for HEAP_SPACE, whose size is a measured remainder rather
 * than a configured capacity. Ordinary restorable .data, deliberately: the
 * capacities a savestate was captured under are part of the world it
 * describes, and restoring them alongside the heaps they measure is what
 * keeps a state self-consistent when it is loaded into a process configured
 * at a different scale. */
static u32 HeapSizeTbl[HEAP_MAX] = {
    MP6_HEAP_RETAIL_HEAP, MP6_HEAP_RETAIL_SOUND,
    MP6_HEAP_RETAIL_MODEL, MP6_HEAP_RETAIL_DVD, 0
};
static void *HeapTbl[HEAP_MAX];

void HuMemInitAll(void)
{
    s32 i;
    void *ptr;
    u32 free_size;
    unsigned int scale = mp6_heap_scale_active();
    mp6_gxarray_reset();
    /* Enhancements "Expanded heaps": the four CONFIGURED capacities, re-derived
     * from the baseline at the active scale. Derived rather than multiplied so
     * this is idempotent and so scale 1 provably reproduces the exact baseline
     * table; the arena that has to hold the result was reserved from the same
     * latched scale (src/os/arena.c). HEAP_SPACE is untouched here -- it
     * is whatever the OS heap has left, and the loop below records that. */
    for (i = 0; i < MP6_HEAP_FIXED_COUNT; i++) {
        HeapSizeTbl[i] = mp6_heap_scaled_capacity((int)i, scale);
    }
    for (i = 0; i < 4; i++) {
        ptr = OSAlloc(HeapSizeTbl[i]);
        if (ptr == NULL) {
            OSReport("HuMem> Failed OSAlloc Size:%d(left:%x)\n", HeapSizeTbl[i], OSCheckHeap(currentHeapHandle));
            return;
        }
        HeapTbl[i] = HuMemInit(ptr, HeapSizeTbl[i]);
    }
    free_size = OSCheckHeap(currentHeapHandle);
    OSReport("HuMem> left memory space %dKB(%d)\n", free_size / 1024, free_size);
    ptr = OSAlloc(free_size);
    if (ptr == NULL) {
        OSReport("HuMem> Failed OSAlloc left space\n");
        return;
    }
    HeapTbl[HEAP_SPACE] = HuMemInit(ptr, free_size);
    HeapSizeTbl[HEAP_SPACE] = free_size;
#ifdef _WIN32
    if (HeapTbl[HEAP_SPACE] == ptr) mp6_host_win32_defer_space(ptr, free_size);
#endif
}

void *HuMemInit(void *ptr, s32 size)
{
    return HuMemHeapInit(ptr, size);
}

void HuMemDCFlushAll(void)
{
    HuMemDCFlush(2);
    HuMemDCFlush(0);
}

void HuMemDCFlush(HEAPID heap)
{
    DCFlushRangeNoSync(HeapTbl[heap], HeapSizeTbl[heap]);
}

/* Clamp zero-size requests to 1 byte. Natively MEMORY_BLOCK is 40 bytes but
 * game/memory.c assumes a 32-byte header, so `file` sits where the next
 * block's header starts. A zero-byte request splits a leftover block at
 * block + 32, and the allocator's trailing `block->file = 0` then zeroes that
 * block's size, losing the rest of the heap. Zero-size requests are common
 * (bssSize 0 modules, objects with no models). */
static int mp6_checked_direct_alloc_size(const char *api, s32 requested, s32 *roundedOut)
{
    if (mp6_humem_checked_request(requested, roundedOut)) return 1;
    fprintf(stderr, "[ALLOC] %s rejected invalid/overflowing size %d\n", api, (int)requested);
    return 0;
}


static int mp6_heap_id_for_ptr(const void *ptr)
{
    int i;
    uintptr_t p;
    if (ptr == NULL) return -1;
    p = (uintptr_t)ptr;
    for (i = 0; i < HEAP_MAX; i++) {
        uintptr_t start = (uintptr_t)HeapTbl[i];
        uintptr_t end;
        if (start == 0 || HeapSizeTbl[i] == 0 ||
            (uintptr_t)HeapSizeTbl[i] > UINTPTR_MAX - start) {
            continue;
        }
        end = start + (uintptr_t)HeapSizeTbl[i];
        if (p >= start && p < end) {
#ifdef _WIN32
            /* Arbitrary pointer probes must not read an unbacked header. */
            if (i == HEAP_SPACE && mp6_host_win32_deferred_space()) return -1;
#endif
            return i;
        }
    }
    return -1;
}


/* Read-only shadow of game/memory.c's own private MEMORY_BLOCK struct (see
 * that file, and compat/decomp/src__game__memory.c.patch's MP6_MEMBLOCK_HDR
 * comment for why prev/next are real 8-byte pointers on this native
 * build): identical field order/types, so this native compiler lays it out
 * byte-identically without memory.c needing to export the real, private
 * type at all. Never written, only read, and only ever through a pointer
 * HuMemDirectFree itself already received (never independently walked or
 * guessed at). */
typedef struct {
    int32_t size;
    uint8_t magic;
    uint8_t flag;
    void *prev;
    void *next;
    uint32_t num;
    uint32_t retAddr;
    uint32_t file;
} MP6ShadowMemBlock;


/* See include/mp6_boot.h. Reads game/memory.c's header through the shadow
 * layout; size includes the header, so subtracting the native header may
 * under-report by 8 bytes but never over-report. */
int mp6_heap_block_info(const void *ptr, int32_t *heapOut,
                        uint32_t *sizeOut, uint32_t *tagOut)
{
    const MP6ShadowMemBlock *blk;
    uintptr_t start, end, p, blockAddr;
    int heap;
    if (heapOut != NULL) *heapOut = -1;
    if (sizeOut != NULL) *sizeOut = 0;
    if (tagOut != NULL) *tagOut = 0;
    if (ptr == NULL) return 0;
    heap = mp6_heap_id_for_ptr(ptr);
    if (heap < 0) return 0;
    start = (uintptr_t)HeapTbl[heap];
    end = start + (uintptr_t)HeapSizeTbl[heap];
    p = (uintptr_t)ptr;
    if (p < start + sizeof(MP6ShadowMemBlock)) return 0;
    blockAddr = p - sizeof(MP6ShadowMemBlock);
    /* Callers probe arbitrary pointers (e.g. a particle's colour array inside
     * a larger allocation). Real block headers are always aligned, so a
     * misaligned candidate is not a block start -- and reading it would be
     * UB (the debug build's UBSan traps on it entering Party Mode). */
    if (blockAddr % _Alignof(MP6ShadowMemBlock) != 0) return 0;
    blk =(const MP6ShadowMemBlock *)((const char *)ptr - sizeof(MP6ShadowMemBlock));
    if (blk->magic != 165 || blk->flag != 1) return 0;
    if (blk->size <= (int32_t)sizeof(MP6ShadowMemBlock)) return 0;
    if ((uint32_t)blk->size > end - blockAddr) return 0;
    if (heapOut != NULL) *heapOut = heap;
    if (sizeOut != NULL) {
        *sizeOut = (uint32_t)blk->size - (uint32_t)sizeof(MP6ShadowMemBlock);
    }
    if (tagOut != NULL) *tagOut = blk->num;
    return 1;
}

uint32_t mp6_heap_block_data_size(const void *ptr)
{
    uint32_t size = 0;
    (void)mp6_heap_block_info(ptr, NULL, &size, NULL);
    return size;
}

uint32_t mp6_heap_pointer_tag(const void *ptr)
{
    uintptr_t value = (uintptr_t)ptr;
    if (!mp6_heap_block_info(ptr, NULL, NULL, NULL) || value > UINT32_MAX) {
        fprintf(stderr, "[FATAL] allocation pointer cannot be represented as model tag: %p\n",
                ptr);
        fflush(stderr);
        _Exit(EXIT_FAILURE);
    }
    return (uint32_t)value;
}

/* The first allocation or raw access may touch either end of HEAP_SPACE.
 * After that, use the ordinary allocator over the full original capacity. */
static inline int mp6_heap_ready(HEAPID heap)
{
#ifdef _WIN32
    return heap != HEAP_SPACE || mp6_host_win32_commit_space();
#else
    (void)heap;
    return 1;
#endif
}

void *HuMemDirectMalloc(HEAPID heap, s32 size)
{
    u32 retaddr = (u32)(uintptr_t)MP6_RETURN_ADDRESS();
    if (!mp6_checked_direct_alloc_size("HuMemDirectMalloc", size, &size) || !mp6_heap_ready(heap)) return NULL;
    {
        void *result = HuMemMemoryAlloc(HeapTbl[heap], size, retaddr);
        return result;
    }
}

void *HuMemDirectMallocNum(HEAPID heap, s32 size, u32 num)
{
    u32 retaddr = (u32)(uintptr_t)MP6_RETURN_ADDRESS();
    if (!mp6_checked_direct_alloc_size("HuMemDirectMallocNum", size, &size) || !mp6_heap_ready(heap)) return NULL;
    {
        void *result = HuMemMemoryAllocNum(HeapTbl[heap], size, num, retaddr);
        return result;
    }
}

void *HuMemDirectTailMalloc(HEAPID heap, s32 size)
{
    u32 retaddr = (u32)(uintptr_t)MP6_RETURN_ADDRESS();
    if (!mp6_checked_direct_alloc_size("HuMemDirectTailMalloc", size, &size) || !mp6_heap_ready(heap)) return NULL;
    return HuMemTailMemoryAlloc(HeapTbl[heap], size, retaddr);
}

void *HuMemDirectTailMallocNum(HEAPID heap, s32 size, u32 num)
{
    u32 retaddr = (u32)(uintptr_t)MP6_RETURN_ADDRESS();
    if (!mp6_checked_direct_alloc_size("HuMemDirectTailMallocNum", size, &size) || !mp6_heap_ready(heap)) return NULL;
    return HuMemTailMemoryAllocNum(HeapTbl[heap], size, num, retaddr);
}

void *HuMemDirectRealloc(HEAPID heap, void *ptr, s32 size)
{
    u32 retaddr = (u32)(uintptr_t)MP6_RETURN_ADDRESS();
    if (!mp6_checked_direct_alloc_size("HuMemDirectRealloc", size, &size) || !mp6_heap_ready(heap)) return NULL;
    void *result = HuMemMemoryRealloc(HeapTbl[heap], ptr, size, retaddr);
    /* Even an in-place resize invalidates the old array extent. A failed
     * realloc leaves the original allocation and registration untouched. */
    if (result != NULL) mp6_gxarray_before_direct_free(ptr);
    return result;
}

void HuMemDirectFree(void *ptr)
{
    u32 retaddr = (u32)(uintptr_t)MP6_RETURN_ADDRESS();
    mp6_anim_before_direct_free(ptr);
    mp6_gxarray_before_direct_free(ptr);
    HuMemMemoryFree(ptr, retaddr);
}


void HuMemDirectFreeNum(HEAPID heap, u32 num)
{
    u32 retaddr = (u32)(uintptr_t)MP6_RETURN_ADDRESS();
    /* Packed ANM parsing builds a native pointer graph whose lifetime tag
     * mirrors its raw backing allocation. Invalidate those side-table
     * identities while the block metadata is still live, at the one seam
     * shared by overlay and model-specific bulk reclamation. */
    mp6_anim_before_bulk_free(heap, num);
    mp6_gxarray_before_bulk_free(heap, num);
    HuMemMemoryFreeNum(HeapTbl[heap], num, retaddr);
}

s32 HuMemUsedMallocSizeGet(HEAPID heap)
{
    return HuMemUsedMemorySizeGet(HeapTbl[heap]);
}

s32 HuMemUsedMallocBlockGet(HEAPID heap)
{
    return HuMemUsedMemoryBlockGet(HeapTbl[heap]);
}

u32 HuMemHeapSizeGet(HEAPID heap)
{
    return HeapSizeTbl[heap];
}

void *HuMemHeapPtrGet(HEAPID heap)
{
    return mp6_heap_ready(heap) ? HeapTbl[heap] : NULL;
}
