"""Regression tests for the board's fixed model tables and the shared motion pool."""
import re
import unittest

from tests.native_gameplay import function, function_body, run_c, source


HEADER = r"""
#include <assert.h>
#include <string.h>
#include <math.h>
typedef short MBMODELID, HU3D_MODELID, HU3D_MOTIONID, s16;
typedef int BOOL;
typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned u32;
typedef struct { float x, y, z; } HuVecF;
enum { FALSE, TRUE, MB_MODEL_NONE = -1, MB_OBJ_MAX = 512, MB_OBJ_MOT_MAX = 32 };
"""


def definitions(path, names):
    unit = source(path)
    parts = []
    for name in names.split():
        # Some local helpers are called from an if condition before their definitions.
        start = re.search(r'(?m)^[A-Za-z_][\w *]*\b' + re.escape(name) + r'\([^;{}]*\)\s*\{', unit)
        parts.append(function_body(unit[start.start():], name))
    return '\n'.join(parts) + '\n'


class BoardMotions(unittest.TestCase):
    def test_fixed_and_dynamic_slots_share_one_owner(self):
        code = definitions('board/object.c', """
            mbObjDataNumGet ObjManFind ObjManMotionSlot ObjManMotionLoad ObjManMotionCreate
            mbObjMotionNoCreate mbObjMotionCreate mbObjMotionGet mbObjMotionIDGet
            mbObjMotionVoiceOnSet mbObjMotionSet mbObjMotionShiftSet mbObjMotionKill
        """)
        run_c(self, HEADER + r"""
typedef struct {
    short id, charNo, modelId, motNum, motId[32], motNo;
    void *motData[32]; int motDataNum[32]; float motStart, motEnd;
} MBOBJMODEL;
static MBOBJMODEL table[512], *objManData = table;
static struct { short motId; } lbl_802C01C8[512];
static struct { int curTime; } lbl_80265B70;
#define DIRNUM(n) ((n) & ~65535)
#define FILENUM(n) ((n) & 65535)
static int dataDirNight=0x50000, dataDirDay=0x40000;
static int readCount, readFile, releaseCount, nextId, noData, closed, voice, selected, killed;
static void *fn_80008DD0(int n,int tag,int heap) {
    assert(tag == 0x10000000 && heap == 2); readCount++; readFile=n;
    return noData ? NULL : &readFile;
}
static int fn_80030458(int id,void *p) { assert(id==3 && p==&readFile); return nextId; }
static void HuMemDirectFree(void *p) { assert(p==&readFile); releaseCount++; }
static int fn_8005B0B8(int who,int n) { assert(who==2); return nextId; }
static void fn_8005B4BC(int who) { assert(who==2); closed++; }
static void fn_8005DEB0(int who,int file,int on) { assert(who==2 && on); voice=file; }
static void fn_8002C95C(int id,int slot) { assert(id==3); selected=slot; }
static void fn_8005BE80(int who,int slot) { assert(who==2); selected=slot; }
static int fn_8002C624(int slot) { assert(slot>=0); killed++; return TRUE; }
static void fn_8005B420(int who,int slot) { assert(who==2 && slot>=0); killed++; }
#define fn_8002D86C(...) ((void)0)
#define fn_8002D530(...) 120
#define fn_8005C1FC(...) 90
#define fn_8002D414(...) ((void)0)
#define fn_8005C16C(...) ((void)0)
#define fn_80026A44(...) ((void)0)
#define fn_800269E8(...) ((void)0)
#define fn_8002CCC0(id,slot,...) fn_8002C95C(id,slot)
#define fn_8005C2C8(id,slot,...) fn_8005BE80(id,slot)
""" + code + r"""
int main(void) {
    int file[31], invalid[]={-1,0,2,512};
    MBOBJMODEL *m=table+1;
    m->id=1; m->charNo=-1; m->modelId=3; memset(m->motId, -1, sizeof m->motId);
    lbl_802C01C8[3].motId=-1;
    for(int i=0;i<31;i++) file[i]=0x50000+i;
    nextId=7;
    ObjManMotionCreate(m,file);
    assert(readCount==31 && m->motNum==32 && m->motId[0]==-1 && readFile==0x4001e);
    MBOBJMODEL before=*m;
    assert(mbObjMotionCreate(1,87)==-1);
    for(int i=-1;i<=33;i++) mbObjMotionNoCreate(1,88,i);
    for(int k=0;k<4;k++) {
        int id=invalid[k];
        assert(mbObjMotionCreate(id,923)==-1 && mbObjMotionGet(id)==-1);
        assert(mbObjMotionIDGet(id,1)==-1);
        mbObjMotionSet(id,1,0); mbObjMotionKill(id,1);
    }
    mbObjMotionSet(1,-1,0); mbObjMotionShiftSet(1,32,0,0,0);
    mbObjMotionKill(1,0); mbObjMotionKill(1,-1); mbObjMotionKill(1,32);
    assert(memcmp(m,&before,sizeof before)==0 && !killed && readCount==31);
    mbObjMotionSet(1,31,0); assert(selected==7 && mbObjMotionGet(1)==31);
    mbObjMotionKill(1,31); mbObjMotionKill(1,31);
    assert(selected==-1 && m->motNo==0 && killed==1 && m->motNum==31);
    noData=1; assert(mbObjMotionCreate(1,92)==-1 && !releaseCount);
    noData=0; nextId=-1; mbObjMotionNoCreate(1,94,31);
    assert(releaseCount==1 && m->motNum==31 && m->motId[31]==-1 && !m->motData[31]);
    lbl_80265B70.curTime=1; nextId=0;
    assert(mbObjMotionCreate(1,0x40009)==31 && readFile==0x50009 && m->motNum==32);
    assert(mbObjMotionIDGet(1,31)==0);
    mbObjMotionKill(1,31); m->charNo=2;
    nextId=-1; assert(mbObjMotionCreate(1,37)==-1 && closed==1 && m->motNum==31);
    nextId=10; assert(mbObjMotionCreate(1,54)==31 && closed==2);
    mbObjMotionVoiceOnSet(1,31,TRUE); assert(voice==54);
    mbObjMotionKill(1,31); mbObjMotionVoiceOnSet(1,31,TRUE); assert(voice==54 && killed==3);
    objManData=NULL;
    assert(mbObjMotionIDGet(1,1)==-1 && mbObjMotionCreate(1,20)==-1);
}
""")

    def test_motion_pool_initialization_exhaustion_and_reuse(self):
        code = definitions('game/hsfmotion.c', """
            MotionSlotValid fn_8002C47C fn_8002C4C0 fn_80030458 fn_8002C624
            fn_8002DC74 fn_8002DCA8 Hu3DMotionMotionMaxTimeGet
            fn_8002D248 fn_8002D050 fn_8002D160 fn_8002D30C fn_8002D340 fn_8002D374
        """)
        run_c(self, HEADER + r"""
typedef struct { float maxTime; } HSF_MOTION;
typedef struct { HSF_MOTION *motion; } HSF_DATA;
typedef struct { HSF_DATA *hsf; int modelId; u16 attr; } HU3D_MOTION;
typedef struct {
    HSF_DATA *hsf;
    short motId,motIdSrc,motIdOvl,motIdShape,motIdShift,motIdCluster[4];
    int attr,clusterAttr[4]; float clusterTime[4],clusterSpeed[4];
} HU3D_MODEL;
static HU3D_MODEL lbl_802C01C8[512];
static HU3D_MOTION lbl_802624B8[384];
static HSF_MOTION timeline={39.99995f};
static HSF_DATA file={&timeline};
static int attached,loaded,freed;
static HSF_DATA *LoadHSF(void *p) { assert(p==&file); loaded++; return p; }
static void fn_80030524(int who,int id) { assert(who==0 && id>=0 && id<384); attached++; }
static void HuMemDirectFree(HSF_DATA *p) { assert(p==&file); freed++; }
#define OSReport(...) ((void)0)
#define mp6_heap_pointer_tag(...) 1
#define HuMemDirectFreeNum(...) ((void)0)
#define ClusterAdjustObject(a,b) assert((a)==&file && (b)==&file)
""" + code + r"""
int main(void) {
    HU3D_MODEL *m=lbl_802C01C8;
    memset(lbl_802C01C8,0,sizeof lbl_802C01C8);
    m->hsf=&file; m->motId=m->motIdOvl=m->motIdShape=m->motIdShift=-1;
    for(int i=0;i<4;i++) m->motIdCluster[i]=-1;
    for(int i=0;i<384;i++) lbl_802624B8[i].hsf=&file;
    fn_8002C47C();
    assert(m->hsf==&file);
    for(int i=0;i<384;i++) assert(!lbl_802624B8[i].hsf);
    assert(fn_80030458(0,NULL)==-1 && fn_80030458(-1,&file)==-1);
    for(int i=0;i<384;i++) assert(fn_80030458(0,&file)==i);
    assert(fn_80030458(0,&file)==-1 && loaded==384 && attached==loaded);
    for(int i=-1;i<=384;i+=385) {
        fn_8002DC74(i,1); fn_8002DCA8(i,1);
        assert(!fn_8002C624(i) && Hu3DMotionMotionMaxTimeGet(i)==0);
        assert(fn_8002D050(0,i)==-1);
    }
    assert(fn_8002D050(0,383)==0 && !fn_8002C624(383));
    assert(fn_8002D374(0,0)==40 && fn_8002D374(0,4)==0);
    assert(fn_8002D160(0,12,-1)==-1 && fn_8002D160(0,12,4)==-1);
    fn_8002D340(0,4,1.0f); fn_8002D30C(0,-1,2.0f); fn_8002D248(0,4);
    assert(m->motIdCluster[0]==383 && m->clusterSpeed[0]==1);
    assert(fn_8002D160(0,12,0)==0 && fn_8002C624(383));
    assert(fn_80030458(0,&file)==383 && attached==385);
    fn_8002D248(0,-1);
    for(int i=0;i<384;i++) assert(fn_8002C624(i) && !fn_8002C624(i));
    assert(freed==385);
}
""")

    def test_character_cleanup_detaches_playing_motion_before_releasing_it(self):
        code = definitions('game/charman.c', 'fn_8005B0B8 fn_8005B420 fn_8005BB8C')
        run_c(self, HEADER + r"""
typedef struct { void *property; } PROC;
typedef struct {
    short modelId, motId[32], motNoTbl[32]; int voiceFlag[32], vol, pan;
    PROC *process;
} CHARWORK;
static CHARWORK CharWork[14];
static int lbl_8022E718[14][6], playing=-1, freed, retired, loaded, unavailable, fail, modelKills;
enum { EFFECT_MAX=9, MSM_VOL_MAX=127, MSM_PAN_CENTER=64 };
static int dustFlags[15], effectLayer, effModelId[EFFECT_MAX][16];
static void *effParamAll[EFFECT_MAX], *hookDustProc[32];
#define DIRNUM(n) ((n) & ~65535)
#define FILENUM(n) ((n) & 65535)
#define DATANUM(d,n) ((d)|(n))
#define fn_8005607C(...) NULL
#define fn_80009B04(...) NULL
#define fn_8005B4BC(...) ((void)0)
#define MotionParticleInit(...) ((void)0)
#define HuPrcKill(...) assert(0)
static void *fn_80008DD0(int n,int tag,int heap) { loaded++; return unavailable ? NULL : &loaded; }
static int fn_80030458(int id,void *data) { assert(id==19 && data==&loaded); return fail ? -1 : 42; }
static void HuMemDirectFree(void *p) { assert(p==&loaded); freed++; }
static int fn_8002C624(int motion) {
    assert(motion==42);
    if(motion==playing) return FALSE;
    retired++;
    return TRUE;
}
static void fn_800262D0(int model) { assert(model==19); playing=-1; modelKills++; }
""" + code + r"""
int main(void) {
    memset(effModelId,-1,sizeof effModelId);
    for(int i=0;i<14;i++) {
        CharWork[i].modelId=-1;
        memset(CharWork[i].motId,-1,sizeof CharWork[i].motId);
    }
    CHARWORK *c=CharWork+3;
    c->modelId=19;
    unavailable=1;
    assert(fn_8005B0B8(3,57)==-1 && c->motNoTbl[0]==-1 && !freed);
    unavailable=0; fail=1;
    assert(fn_8005B0B8(3,57)==-1 && c->motNoTbl[0]==-1 && freed==1);
    fail=0;
    for(int i=0;i<1024;i++) {
        c->modelId=19;
        playing=fn_8005B0B8(3,57);
        assert(playing==42 && c->motNoTbl[0]==57);
        fn_8005B420(3,678); fn_8005B420(3,-1); fn_8005B420(3,7);
        fn_8005B420(3,42);
        assert(c->motNoTbl[0]==57 && c->motId[0]==42 && retired==i);
        fn_8005BB8C(3); fn_8005BB8C(3);
        assert(c->motId[0]==-1 && c->motNoTbl[0]==-1 && c->modelId==-1);
        assert(retired==i+1 && modelKills==i+1);
    }
}
""")

    def test_linked_model_creation_rolls_back_a_partial_load(self):
        code = definitions('board/object.c', """
            ObjManFind ObjManLinkSearch ObjManModelCreate ObjManObjCreate
            mbObjKill mbObjDispSet mbObjCreate mbObjCharCreate
        """)
        run_c(self, HEADER + r"""
typedef struct MBOBJMODEL {
    short id, modelId, charNo, linkNum, motId[32];
    int dataNum, dispF, dispOldF, layer, cameraBit, alpha;
    float cullRadius;
    void *motData[32];
    struct MBOBJMODEL *linkP;
} MBOBJMODEL;
typedef struct { short linkMdlId; } HU3D_MODEL;
static HU3D_MODEL lbl_802C01C8[512];
static MBOBJMODEL table[512], *objManData=table;
static int objManNum, noData, failModel, failLink, layers, linked, readCount, freed, killed;
static void *fn_80008DD0(int f,int tag,int heap) { readCount++; return noData?NULL:&readCount; }
static int fn_80025A04(void *p) { assert(p==&readCount); return failModel?-1:4; }
static int fn_80025D4C(int id) { assert(id==4); return failLink?-1:5+(linked++); }
static void HuMemDirectFree(void *p) { assert(p==&readCount); freed++; }
static void fn_800262D0(int id) { assert(id>=4); killed++; }
static int fn_80057068(int c,int attrs) { return -1; }
static void mbObjLayerSet(int id,int layer) { assert(id>0); layers++; }
#define mbObjDataNumGet(n) (n)
#define ObjManMotionCreate(...) ((void)0)
#define fn_80026B64(...) ((void)0)
#define fn_80026B8C(...) ((void)0)
#define fn_8005BB8C(...) assert(0)
#define fn_8002C624(...) assert(0)
#define mbObjPosSet(...) ((void)0)
#define mbObjRotSet(...) ((void)0)
#define mbObjScaleSet(...) ((void)0)
#define mbObjOffsetSet(...) ((void)0)
#define mbObjAmbSet(...) ((void)0)
#define mbObjCullInit(...) ((void)0)
""" + code + r"""
int main(void) {
    assert(mbObjCharCreate(3,99,NULL,0)==-1 && layers==0);
    noData=1; assert(mbObjCreate(77,NULL,1)==-1 && objManNum==0 && readCount==1);
    noData=0; failModel=1;
    assert(mbObjCreate(77,NULL,1)==-1 && !objManNum && freed==1 && !table[1].id);
    failModel=0; failLink=1;
    assert(mbObjCreate(77,NULL,1)==-1 && !objManNum && killed==1 && !table[1].id);
    failLink=0;
    assert(mbObjCreate(77,NULL,1)==2 && !table[1].dispF && table[1].linkNum==1);
    assert(mbObjCreate(77,NULL,1)==3 && table[1].linkNum==2 && objManNum==3);
    mbObjKill(-1); mbObjKill(0); mbObjKill(512); mbObjKill(2); mbObjKill(2);
    assert(table[1].linkNum==1 && objManNum==2);
    mbObjKill(3);
    assert(objManNum==0 && killed==4);
    for(int i=1;i<511;i++) table[i].id=i;
    objManNum=510;
    assert(mbObjCreate(77,NULL,1)==-1 && objManNum==510 && !table[511].id && killed==5);
}
""")

    def test_guide_limits_and_failed_attachment(self):
        code = definitions('board/guide.c', """
            mbGuideCreate mbGuideKill mbGuideIdleCheck mbGuideMotionCheck mbGuideMotionShiftSet
        """)
        run_c(self, HEADER + r"""
typedef signed char s8;
typedef struct {
    int name,dispF,killF,altMtxF,motionF,screenF,mode,nextMotion,phase;
} GUIDE_WORK;
typedef struct { short mdlId[4]; GUIDE_WORK work[1]; } OMOBJ;
enum { GUIDE_DATA_ATTACHED_MODEL=99, GUIDE_OBJECT_NAME=1,
       MB_GUIDE_ATTR_SCREEN=1, MB_GUIDE_ATTR_LAYER=2, MB_GUIDE_ATTR_ALTMTX=4 };
static int guideSunMotTbl[24],guideMoonMotTbl[24],guideMdlFileTbl[2]={11,12};
static int *guideMotTbl[2]={guideSunMotTbl,guideMoonMotTbl};
static s8 guideDefaultMotTbl[5]={1,7,4,17,-1};
static OMOBJ object;
static int noObject, noModel, deleted, loaded, marked;
static int mbObjCreate(int file,void *tbl,int link) {
    return (noModel || file==99) ? -1 : 20;
}
static void mbObjMotionNoCreate(int id,int data,int slot) {
    assert(id==20 && slot>=1 && slot<24);
    assert(!(loaded&(1<<slot)));
    loaded|=1<<slot;
}
static int mbObjMotionIDGet(int id,int slot) { return slot==11 ? -1 : slot; }
static void fn_8002DC74(int mot,int flag) { assert(mot==16); marked++; }
#define fn_8003AB38(...) (noObject ? NULL : &object)
#define omSetStatBit(...) ((void)0)
#define omDelObjEx(...) (++deleted)
#define mbObjHookSet(...) assert(0)
#define mbPauseProcCheck() FALSE
#define mbObjAttrSet(...) ((void)0)
#define mp6_rt_scene_mark_ui(...) ((void)0)
#define mbObjCameraSet(...) ((void)0)
#define mbObjLayerSet(...) ((void)0)
#define mbObjPosSetV(...) ((void)0)
#define mbObjRotSetV(...) ((void)0)
#define mbObjScaleSet(...) ((void)0)
#define mbObjMotionSet(...) ((void)0)
#define mbObjMotionShiftSet(...) ((void)0)
#define mbObjDispSet(...) ((void)0)
#define fn_800097F4(...) ((void)0)
#define HuPrcVSleep() assert(0)
BOOL mbGuideIdleCheck(OMOBJ *obj);
""" + code + r"""
int main(void) {
    s8 extra[]={1,11,16,23,23,24,25,127,-1};
    assert(!mbGuideCreate(-1,NULL,NULL,extra,1,0));
    assert(!mbGuideCreate(2,NULL,NULL,extra,1,0));
    noObject=1; assert(!mbGuideCreate(1,NULL,NULL,extra,1,0));
    noObject=0; noModel=1;
    assert(!mbGuideCreate(0,NULL,NULL,extra,1,0) && deleted==1);
    noModel=0;
    assert(mbGuideCreate(1,NULL,NULL,extra,1,0)==&object);
    assert(loaded==((1<<1)|(1<<4)|(1<<7)|(1<<11)|(1<<16)|(1<<17)|(1<<23)));
    assert(marked==1);
    mbGuideMotionShiftSet(&object,16,TRUE);
    assert(!mbGuideMotionCheck(&object));
    mbGuideMotionShiftSet(&object,11,TRUE);
    assert(mbGuideMotionCheck(&object));
    mbGuideKill(NULL);
    assert(mbGuideIdleCheck(NULL) && mbGuideMotionCheck(NULL));
}
""")

    def test_zero_coin_changes_do_not_wait_on_a_nonexistent_display(self):
        run_c(self, HEADER + r"""
static int checks, visible, sleeps;
static void CoinAddAllProc(int *add,int fast,int *result) {
    for(int i=0;i<4;i++) result[i]=add[i]>0 ? add[i] : 0;
}
static void mbPlayerPosGet(int i,HuVecF *pos) { pos->y=i; }
static int mbCoinDispCapsuleCreate(HuVecF *p,int n) { visible++; return n==2 ? 0 : 3; }
static int mbCoinDispKillCheck(int slot) { assert(slot==3); return ++checks==3; }
static void HuPrcVSleep(void) { assert(++sleeps<3); }
""" + function('board/coin.c', 'mbCoinAddAllProcExec') + r"""
int main(void) {
    mbCoinAddAllProcExec(0,0,0,0,TRUE,FALSE);
    mbCoinAddAllProcExec(-2,-2,-2,-2,TRUE,FALSE);
    mbCoinAddAllProcExec(2,2,2,2,FALSE,TRUE);
    assert(!checks && !visible && !sleeps);
    mbCoinAddAllProcExec(1,0,0,2,TRUE,FALSE);
    assert(checks==3 && visible==2 && sleeps==2);
}
""")
