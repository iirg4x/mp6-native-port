"""Exercise delayed callbacks using the patched, player-facing C."""
import re
import unittest

from tests.native_gameplay import function_body, run_c, source


HEADER = r"""
#include <assert.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
typedef int s32, BOOL;
typedef unsigned u32;
typedef short s16, MBMODELID;
enum { TRUE=1, FALSE=0, HEAP_HEAP=0, MB_MODEL_NONE=-1 };
"""


class BoardGateLifetime(unittest.TestCase):
    def test_missing_gates_reused_slots_and_last_update(self):
        unit = source('board/gate.c')
        run_c(self, HEADER + r"""
typedef struct { float x,y,z; } HuVecF;
typedef struct Obj { u32 work[4]; HuVecF trans,rot,scale; void (*tick)(struct Obj*); } OMOBJ;
typedef struct { int flag; } MASU;
enum { MASU_LINK_MAX=4, MASU_FLAG_BATTAN=1 };
static OMOBJ objects[16];
static struct { int masuId,comF; } lbl_80265750[4];
static int live, models, nodes, deleted, links, charge, remaining, choice, hidden;
static int skipObj,skipModel,skipData,exiting,waits,removeWhenAsked;
static void *allocate(size_t size) { if(skipData)return NULL; ++live; return calloc(1,size); }
static void HuMemDirectFree(void *p) { assert(p && live>0); --live; free(p); }
static void mbObjKill(int id) { assert(id>0 && models>0); models--; }
static OMOBJ *add(void (*tick)(OMOBJ*)) {
    if(skipObj) return NULL;
    assert(nodes<16); objects[nodes].tick=tick; return objects+nodes++;
}
static int mbMasuLinkTblGet(int id,s16 *p) {
    if(links>0) p[0]=11;
    if(links>1) p[1]=22;
    return links;
}
void mbGateBattanKill(int);
void mbGateBattanCreate(int);
int mbev_GateBattan(int,int);
static void wait_dialog(void) {
    waits++;
    if(removeWhenAsked) mbGateBattanKill(0);
}
static void HuPrcVSleep(void) {
    assert(remaining-->0);
    OMOBJ *obj=objects+nodes-1;
    obj->tick(obj);
}
#define DATANUM(a,b) ((a)|(b))
#define mbMasuGet(i) ((MASU *)0)
#define mbMasuRawNumGet() 0
#define mbMasuAttrGet(i) 1
#define HuMemDirectMallocNum(h,size,tag) allocate(size)
#define mbBoardDataNumGet(n) (n)
#define mbObjCreate(...) (skipModel?-1:++models)
#define mbObjMotionSet(...) ((void)0)
#define mbMasuPosGet(i,p) (*(p)=(HuVecF){i,i,i})
#define mbPlayerPosGet mbMasuPosGet
#define mbObjPosGet mbMasuPosGet
#define VECSubtract(a,b,d) (*(d)=*(a))
#define VECScale(a,b,c) ((void)0)
#define VECAdd(a,b,p) (*(p)=*(a))
#define mbObjPosSetV(...) ((void)0)
#define mbObjRotSet(...) ((void)0)
#define fn_8003AB38(a,b,c,d,e,f) add(f)
#define mbMoveNumDispSet(p,on) (hidden=!(on))
#define mbPlayerRotateStart(...) ((void)0)
#define mbPlayerRotateCheck(p) TRUE
#define mbPlayerMotIdleSet(...) ((void)0)
#define mbCameraPlayerViewSet(...) ((void)0)
#define mbCameraMoveWait(...) ((void)0)
#define mbCameraFocusObjSet(...) ((void)0)
#define mbPlayerCoinGet(...) 40
#define mbAudFXPlay(...) ((void)0)
#define mbWinCreate(...) ((void)0)
#define mbWinTopWait() wait_dialog()
#define mbWinCreateChoice(...) ((void)0)
#define mbWinTopAttrReset(...) ((void)0)
#define mbComChoiceLeftSet(...) ((void)0)
#define mbWinTopChoiceGet() choice
#define mbCoinAddDispExec(p,n,...) (charge+=(n))
#define mbExitCheck() exiting
#define omDelObjEx(p,o) (++deleted)
#define mbObjMotionShiftSet(...) ((void)0)
#define mbAngleMoveTo(...) TRUE
#define mbObjMotionTimeGet(...) 0
""" + unit[unit.index('#define GATE_MAX'):] + r"""
int main(void) {
    mbGateInit();
    mbGateBattanCreate(16);
    assert(!live && !models && !nodes);
    links=2;
    skipData=1; mbGateBattanCreate(16); skipData=0;
    skipModel=1; mbGateBattanCreate(16); skipModel=0;
    skipObj=1; mbGateBattanCreate(16); skipObj=0;
    assert(!live && !models && !nodes && mbev_GateBattanMasuFind(16)==-1);
    for(int i=0;i<9;i++) mbGateBattanCreate(16+i);
    assert(live==8 && models==8 && nodes==8);
    mbGateBattanKill(-1); mbGateBattanKill(8); mbGateBattanKill(0); mbGateBattanKill(0);
    mbGateBattanCreate(30);
    assert(nodes==9 && live==8 && objects[8].work[0]==0);
    objects[0].tick(objects);
    assert(deleted==1 && mbev_GateBattanMasuFind(30)==0);
    lbl_80265750[0].masuId=30;
    links=1;
    assert(mbev_GateMasu(0,30,11)==11 && !waits && !charge);
    links=2; choice=1;
    assert(mbev_GateMasu(0,30,11)==22 && !hidden && !charge);
    choice=0; remaining=123;
    assert(mbev_GateMasu(0,30,11)==11 && !hidden && charge==-10 && remaining==1);
    removeWhenAsked=1;
    assert(mbev_GateMasu(0,30,11)==11 && !hidden && charge==-10);
    exiting=1; objects[1].tick(objects+1);
    assert(deleted==2 && mbev_GateBattanMasuFind(17)==-1);
    mbGateClose(); mbGateClose();
    objects[8].tick(objects+8);
    assert(!live && !models && deleted==3);
}
""")

    def test_opening_calls_typed_callbacks_and_releases_failed_jobs(self):
        unit = source('REL/bootDll/opening.c')
        calls = re.findall(r'(?m)^ +Event(Once|Timed|Pair|Focus)\((\w+)', unit)
        self.assertEqual(len(calls), 36)
        for kind, name in calls:
            signature = re.search(r'(?m)^static void ' + name + r'\((.*?)\);', unit)[1]
            self.assertEqual([part.split()[0] for part in signature.split(',')],
                             {'Once': ['void'], 'Timed': ['u32'], 'Pair': ['s32', 's32'],
                              'Focus': ['u32', 's32']}[kind])
        start = unit.index('typedef struct {', unit.index('/* Keep native pointers'))
        declarations = unit[start:unit.index('static void PreDrawHook', start)]
        dispatch = unit[unit.index('static void EventExec(void)'):]
        queue = '\n'.join(function_body(dispatch, name) for name in ('EventExec', 'EventDestroy', 'EventCreate'))
        run_c(self, HEADER + r"""
typedef struct { void *property; void (*run)(void); void (*destroy)(void); } HUPROCESS;
static HUPROCESS process;
static int reject, noMemory, ended, live, calls;
static HUPROCESS *fn_8000DD9C(void) { return &process; }
static HUPROCESS *fn_8000DAC0(void (*run)(void),int a,int b,int c,HUPROCESS *parent) {
    if(reject) return NULL;
    process.run=run; return &process;
}
static void HuPrcDestructorSet2(HUPROCESS *p,void (*f)(void)) { p->destroy=f; }
static void *HuMemDirectMalloc(int heap,size_t n) {
    if(noMemory) return NULL;
    ++live; return malloc(n);
}
static void HuMemDirectFree(void *p) { assert(p && live==1); free(p); --live; }
static void HuPrcEnd(void) { ended++; process.destroy(); process=(HUPROCESS){0}; }
static void once(void) { calls++; }
static void timed(u32 t) { assert(t==1050); calls++; }
static void pair(s32 i,s32 angle) { assert(i==10 && angle==-210); calls++; }
static void focus(u32 selector,s32 t) { assert(selector==0x8000000bu && t==60); calls++; }
""" + declarations + queue + r"""
int main(void) {
    noMemory=1; EventOnce(once); noMemory=0; assert(!live && !process.run);
    reject=1; EventTimed(timed,1050); reject=0; assert(!live && !process.run);
    for(int i=0;i<64;i++) {
        EventOnce(once); process.run();
        EventTimed(timed,1050); process.run();
        EventPair(pair,10,-210); process.run();
        EventFocus(focus,0x8000000bu,60); process.run();
        assert(!live && !process.run);
    }
    assert(calls==256 && ended==256);
}
""")
