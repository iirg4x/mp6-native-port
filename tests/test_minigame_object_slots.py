"""Object callbacks must preserve native addresses on 64-bit builds."""
import unittest

from tests.native_gameplay import function, function_body, run_c, source


HEADER = r"""
#include <math.h>
#include <stdint.h>
#include <string.h>
#include <assert.h>
typedef short s16;
typedef int s32;
typedef uint32_t u32;
typedef float f32;
typedef struct { float x,y,z; } Point3d;
typedef struct Obj {
    u32 work[4];
    short *mdlId, mtnId[16];
    void (*objFunc)(struct Obj *);
} OMOBJ;
typedef struct { short mdlId; Point3d pos; } Actor;
typedef struct { int charNo; Actor *actor; OMOBJ *omObj; } MGPLAYER;
"""


class MinigameObjectSlots(unittest.TestCase):
    def test_segments_survive_retirement_out_of_order_and_table_exhaustion(self):
        unit = source('REL/m633dll/angle.c')
        code = '\n'.join(function_body(unit, name) for name in
                         ('M633SegmentAt', 'fn_1_5ED0', 'fn_1_60F4'))
        run_c(self, HEADER + r"""
typedef struct { Point3d startPosition, endPosition, direction; int reflected, endpointModelIndex; } M633Segment;
typedef struct { struct { struct { struct { Point3d normal; } faces[1]; } *face; } mesh; } Mesh;
typedef struct { int triNo, code; Mesh *obj; Point3d pos; } MGACTOR_COLMAP_POLY;
static struct {
    int segmentCount, segmentUpdateCountdown, preventArenaRestart, segmentReflectionSoundPending;
    int activePlayerCount, outsideGroupZero[4], playerRemoved[4], segmentEndpointModelIds[50];
    M633Segment segments[50];
    OMOBJ *playerObjects[4]; MGPLAYER *players[4];
} lbl_1_bss_0;
static OMOBJ objects[50];
static short models[50];
static int created, deleted, killed, restarted, failModel, failObject, collisionChecks;
static OMOBJ *create(int group) {
    assert(group==-1);
    if (failObject) return NULL;
    assert(created<50);
    objects[created].mdlId=&models[created];
    return &objects[created++];
}
static void discard(OMOBJ *obj) { assert(*obj->mdlId<0); deleted++; }
static int intersect(MGACTOR_COLMAP_POLY *w) { collisionChecks++; return 0; }
#define fn_8003AB38(m,p,n,t,g,f) create(g)
#define fn_80025D4C(x) (failModel?-1:created)
#define fn_80026B8C(...) ((void)0)
#define fn_800268B0(...) ((void)0)
#define fn_800269E8(...) ((void)0)
#define fn_80026A44(...) ((void)0)
#define fn_80026760(...) ((void)0)
#define fn_800262D0(id) (++killed)
#define fn_80086910(a,b,c,w) intersect(w)
#define fn_1_70A8(...) (++restarted)
#define omSetRot(...) ((void)0)
#define omSetTra(...) ((void)0)
#define omSetSca(...) ((void)0)
#define omDelObjEx(m,o) discard(o)
#define PSVECDotProduct(...) 0
#define PSVECMag(...) 0
#define PSVECSubtract(...) ((void)0)
#define PSVECNormalize(...) assert(0)
#define C_VECReflect(...) assert(0)
#define fn_1_34B0 NULL
#define OSReport(...) ((void)0)
#define fn_80087158(...) assert(0)
#define fn_80086E3C(...) assert(0)
#define fn_1_24EC(...) assert(0)
#define fn_8005C2C8(...) assert(0)
""" + code + r"""
int main(void) {
    Point3d p={2,1,3},d={1,5,0};
    Actor a={0}; MGPLAYER player={0,&a};
    for(int i=0;i<4;i++) {
        lbl_1_bss_0.players[i]=&player;
        lbl_1_bss_0.outsideGroupZero[i]=1;
    }
    failObject=1; assert(fn_1_5ED0(&p,&d)<0 && !created);
    failObject=0; failModel=1; assert(fn_1_5ED0(&p,&d)<0 && deleted==1);
    assert(!lbl_1_bss_0.segmentCount);
    failModel=0; created=0;
    for(int i=0;i<50;i++) {
        assert(fn_1_5ED0(&p,&d)==0 && !d.y);
        assert(objects[i].work[0]==(u32)i);
        lbl_1_bss_0.segments[i].endpointModelIndex=i;
    }
    assert(fn_1_5ED0(&p,&d)<0 && created==50 && lbl_1_bss_0.segmentCount==50);
    assert(M633SegmentAt(50)==NULL && M633SegmentAt(-1)==NULL);
    lbl_1_bss_0.segmentUpdateCountdown=20;
    fn_1_60F4(&objects[49]);
    assert(lbl_1_bss_0.segments[49].endPosition.x==24.5f);
    assert(lbl_1_bss_0.segments[48].endPosition.x==2);
    lbl_1_bss_0.segmentUpdateCountdown=-7;
    for(int i=0;i<50;i++) fn_1_60F4(&objects[(i*13)%50]);
    assert(!lbl_1_bss_0.segmentCount && restarted==1 && deleted==51 && killed==50);
    assert(collisionChecks==1);
}
""")

    def test_solo_and_trio_intro_tracks_are_independent_of_player_order(self):
        unit = source('REL/m632dll/sequence.c')
        setup = function_body(unit, 'fn_1_5A8')
        setup = setup[:setup.index('    switch (lbl_1_bss_0.phase)')] + '}\n'
        callbacks = '\n'.join(function_body(unit, name) for name in ('fn_1_240', 'fn_1_3E0'))
        run_c(self, HEADER + r"""
static struct {
    int phase, frame, activeMask, group[4];
    MGPLAYER *players[4];
} lbl_1_bss_0;
static OMOBJ controls[4], callbacks[4];
static Actor actors[4];
static MGPLAYER players[4];
static int created, missing, moved, muted;
static OMOBJ *create(void (*f)(OMOBJ *)) {
    int n=created++;
    if(n==missing) return NULL;
    callbacks[n].objFunc=f;
    return callbacks+n;
}
#define fn_8003AB38(a,b,c,d,e,f) create(f)
#define fn_80071B08(...) ((void)0)
#define fn_800284C8(...) ((void)0)
#define fn_80086E3C(...) ((void)0)
#define fn_8002D414(...) ((void)0)
#define fn_8005BE80(...) ((void)0)
#define fn_8002CAA8(...) ((void)0)
#define fn_800269E8(...) ((void)0)
#define fn_8005C0F0(...) NULL
#define fn_8002741C(...) ((void)0)
#define fn_80026B64(...) ((void)0)
#define fn_80023398(...) ((void)0)
#define Hu3DMtxTransGet(m,p) (*(p)=(Point3d){0,4,0})
#define Hu3DMtxRotGet(...) ((void)0)
#define Hu3DMtxScaleGet(...) ((void)0)
#define fn_80026790(id,p) (moved=id)
#define fn_80026838(...) ((void)0)
#define fn_800268E0(...) ((void)0)
#define fn_8005DFC0(id,f) (muted=id)
#define fn_8002D75C(...) 1
#define Hu3DModelObjPosGet(m,h,p) (*(p)=(Point3d){0,1,0})
#define fn_8002A674(...) ((void)0)
#define fn_8002CAF0(...) ((void)0)
#define fn_8002C95C(...) ((void)0)
#define fn_800308F0(...) ((void)0)
""" + callbacks + '\n' + setup + r"""
int main(void) {
    for(int solo=0;solo<4;solo++) for(missing=-1;missing<4;missing++) {
        memset(callbacks,0,sizeof callbacks);
        created=0;
        for(int i=0;i<4;i++) {
            actors[i].mdlId=110+i;
            players[i]=(MGPLAYER){i+5,actors+i,controls+i};
            lbl_1_bss_0.players[i]=players+i;
            lbl_1_bss_0.group[i]=i!=solo;
        }
        fn_1_5A8(0,0);
        assert(created==4);
        int mask=0;
        for(int i=0;i<4;i++) {
            if(i==missing) continue;
            int track=(i==solo)?0:i+(i<solo);
            assert(callbacks[i].work[0]==(u32)i && callbacks[i].work[1]==(u32)track);
            mask|=1<<track;
        }
        assert(mask==lbl_1_bss_0.activeMask);
        for(int i=3;i>=0;i--) {
            if(i==missing) continue;
            moved=muted=-1;
            callbacks[i].objFunc(callbacks+i);
            assert(moved==110+i && !callbacks[i].objFunc);
            assert(muted==(i==solo?-1:i+5));
        }
        assert(!lbl_1_bss_0.activeMask);
    }
}
""")

    def test_mic_actors_need_only_the_player_index(self):
        unit = source('REL/m670dll/init.c')
        actors = source('REL/m670dll/actor.c')
        for callback in ('fn_1_2690', 'fn_1_28E8'):
            body = function_body(actors, callback)
            self.assertIn('playerNo = obj->work[0]', body)
            self.assertNotIn('obj->work[1]', body)
        self.assertIn('obj->work[0] = i;', unit)
        self.assertNotIn('(u32)player', unit)
