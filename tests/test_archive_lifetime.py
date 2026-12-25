"""Archive misses, a full pool and the completion callback share one ownership contract."""
import unittest

from tests.native_gameplay import function, run_c


class ArchiveLifetime(unittest.TestCase):
    def test_main_memory_and_cached_transfer(self):
        functions = '\n'.join(
            function('game/data.c', name)
            for name in ('HuDataReadStatusGet', 'fn_80007738', 'fn_800077AC', 'fn_80007B00')
        )
        run_c(self, r'''
#include <assert.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
typedef int s32;
typedef uintptr_t u32;  /* Standalone test pointers live outside the game's low arena. */
typedef struct { int dirId, used, status, num; void *dirP; } HUDATASTAT;
enum { DATA_MAX_READSTAT=128, DataDirMax=300, FALSE=0 };
static HUDATASTAT ReadDataStat[DATA_MAX_READSTAT];
static int freeCount, closes;
static void fn_800097F4(int id) { ++closes; }
#define OSReport(...) ((void)0)
''' + functions + r'''
typedef unsigned AMEM_PTR;
typedef struct Block { int dataDirId, inUse; struct Block *next; } ARMEM_BLOCK;
enum { ARMEM_NO_DIRECTORY_ID = 65535 };
typedef struct { int request, dataNum; void *destination; } ARQUEREQ;
static ARQUEREQ ARQueBuf[16];
static int arqIdx, arqCnt;
static ARMEM_BLOCK block;
enum { ARQ_OWNER_HU=0, ARQ_TYPE_ARAM_TO_MRAM=0, ARQ_PRIORITY_LOW=0, ARMEM_DIRECTORY_ID_MASK=0xffff0000u };
static ARMEM_BLOCK *HuARInfoGet(AMEM_PTR addr) { return addr ? &block : NULL; }
static int HuARSizeGet(AMEM_PTR addr) { return 32; }
static void *HuDataGetDirPtr(int num) { return ReadDataStat[fn_80007738(num)].dirP; }
static void *HuMemDirectMallocNum(int heap,int n,int tag) { return malloc(n); }
static void HuMemDirectFree(void *p) { assert(p); ++freeCount; free(p); }
static void fn_8000C164(void *p,int n) {}
static void DCFlushRangeNoSync(void *p,int n) {}
static void PPCSync(void) {}
static void ARQPostRequest(int *request,int owner,int type,int prio,AMEM_PTR addr,u32 dest,int len,
                           void (*callback)(u32)) {
    memset((void *)dest,42,len);
    callback((u32)request);
}
''' + function('game/armem.c', 'ArqCallBackAM') + '\n' + function('game/armem.c', 'fn_80055D6C') + r'''
static int fn_80055FB4(void) { return arqCnt; }
''' + function('game/armem.c', 'fn_80055D40') + '\n' + function('game/armem.c', 'mp6_aram_acquire_motion') + r'''
int main(void) {
    char other;
    int release=0;
    assert(!mp6_aram_acquire_motion(1,&release) && release==-1);
    block.next=&block;
    block.inUse=1;
    for(int i=0;i<DATA_MAX_READSTAT;++i) ReadDataStat[i].dirId=-1;
    assert(!fn_800077AC(NULL));
    assert(!fn_800077AC(&other));
    assert(!fn_80007B00(NULL,1<<16));
    assert(!fn_80007B00(&other,-1));
    assert(!fn_80007B00(&other,DataDirMax<<16));
    for(int i=0;i<DATA_MAX_READSTAT;++i) {
        block.dataDirId=i;
        char *p=mp6_aram_acquire_motion(1,&release);
        assert(release==i<<16);
        assert(p && *p==42 && freeCount==0 && arqCnt==0);
        HUDATASTAT *entry=&ReadDataStat[i];
        assert(fn_800077AC(p)==entry && entry->dirId==i && entry->dirP==p);
        assert(fn_80007B00(p,i<<16)==entry);
        assert(mp6_aram_acquire_motion(1,&release)==p && release==-1);
        assert(!fn_80007B00(&other,i<<16));
        assert(!fn_80007B00(p,(i+1)<<16));
        assert(fn_800077AC(p)==entry && !closes);
    }
    block.dataDirId=DATA_MAX_READSTAT;
    assert(!fn_800077AC(&other));
    assert(!mp6_aram_acquire_motion(1,&release) && arqCnt==0 && freeCount==1 && release==-1);
    for(int i=0;i<DATA_MAX_READSTAT;++i) {
        HUDATASTAT *entry=&ReadDataStat[i];
        assert(entry->dirId==i && fn_800077AC(entry->dirP)==entry);
        free(entry->dirP);
        entry->dirP=NULL; entry->dirId=-1;
    }
    assert(!fn_800077AC(NULL) && !closes);
}
''')

    def test_failed_split_and_free_list_reuse(self):
        functions = '\n'.join(function('game/armem.c', name)
                              for name in ('HuARInit', 'HuARMalloc', 'HuARFree'))
        run_c(self, r'''
#include <stdint.h>
#include <assert.h>
#include <stddef.h>
typedef int s32, s16;
typedef uint32_t u32, AMEM_PTR;
enum { FALSE=0, ARMEM_BLOCK_MAX=64, ARMEM_NO_DIRECTORY_ID=65535 };
typedef struct Block {
    unsigned inUse, dataDirId, aramAddress, size;
    struct Block *next;
} ARMEM_BLOCK;
static ARMEM_BLOCK ARInfo[ARMEM_BLOCK_MAX];
static u32 ARBase;
static int arqCnt;
#define OSReport(...) ((void)0)
#define OSRoundUp32B(n) (((n)+31u)&~31u)
static int ARCheckInit(void) { return 1; }
static void ARInit(void *buf, int n) {}
static void ARQInit(void) {}
static void HuAMemDump(void) {}
static int ARGetSize(void) { return 0x808000 + 4096; }
''' + functions + r'''
int main(void) {
    unsigned slots[62];
    HuARInit();
    assert(!HuARMalloc(0) && !HuARMalloc(UINT32_MAX));
    for (int cycle=0;cycle<4;++cycle) {
        for (int i=0;i<62;++i) {
            slots[i]=HuARMalloc(1);
            assert(slots[i]==ARBase+32*i);
        }
        assert(!HuARMalloc(32));
        /* A failed split must leave the free tail intact for an exact fit. */
        unsigned tail=HuARMalloc(4096-62*32);
        assert(tail==ARBase+62*32);
        HuARFree(0);
        HuARFree(UINT32_MAX);
        HuARFree(tail);
        for(int i=0;i<62;i+=2) HuARFree(slots[i]);
        for(int i=61;i>0;i-=2) HuARFree(slots[i]);
        assert(ARInfo[0].size==4096 && !ARInfo[0].inUse);
        assert(HuARMalloc(4096)==ARBase && ARInfo[0].next==&ARInfo[1]);
        HuARFree(ARBase);
    }
}
''')

    def test_motion_sort_rejects_incomplete_swaps(self):
        run_c(self, r'''
#include <assert.h>
#include <stddef.h>
#include <string.h>
typedef int s16,s32;
typedef struct { unsigned motAMemP; } CHARWORK;
static CHARWORK CharWork[14];
static int available, freed, closes, allocations, owned;
static void *mp6_aram_acquire_motion(unsigned addr,int *closeNum) {
    *closeNum=-1;
    if(!available) return NULL;
    --available;
    if(owned) *closeNum=addr<<16;
    return &CharWork[addr-1];
}
static void HuARFree(unsigned addr) { ++freed; }
static int fn_80055FB4(void) { return 0; }
static void fn_800097F4(int n) { ++closes; }
static unsigned HuAR_MRAMtoARAM2(void *data) { return ++allocations; }
''' + function('game/charman.c', 'fn_80056B7C') + r'''
int main(void) {
    int order[4]={1,0,2,3}, invalid[4]={0,0,1,1};
    for(int i=0;i<5;++i) CharWork[i].motAMemP=i+1;
    available=2;
    fn_80056B7C(NULL);
    fn_80056B7C(order);
    assert(available==2 && !freed);
    CharWork[4].motAMemP=0;
    fn_80056B7C(invalid);
    assert(available==2 && !freed);
    for(owned=0;owned<=1;++owned) {
        available=1;
        fn_80056B7C(order);
        assert(available==0 && !freed && closes==owned);
        for(int i=0;i<4;++i) assert(CharWork[i].motAMemP==i+1);
    }
    closes=0; available=2; owned=1;
    fn_80056B7C(order);
    assert(freed==2 && closes==2 && allocations==2);
    assert(CharWork[0].motAMemP==2 && CharWork[1].motAMemP==1);
}
''')
