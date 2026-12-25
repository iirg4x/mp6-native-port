"""Check the real character and unvoiced effect code on one motion tick."""
import unittest

from tests.native_gameplay import function_body, run_c, source


class MotionEffects(unittest.TestCase):
    def test_dust_preserves_emission_and_limits_sounds_to_authored_cues(self):
        unit = source('game/charman.c')
        flags = '\n'.join(function_body(unit, name) for name in ('NpcDustIndex', 'fn_8005DFC0'))
        tick = unit[unit.index('static s8 npcSeTimeTbl['):unit.index('void fn_8005F77C(')]
        run_c(self, r"""
#include <assert.h>
#include <math.h>
#include <string.h>
typedef signed char s8;
typedef short s16, HU3D_MODELID;
typedef unsigned short u16;
typedef int BOOL;
typedef struct { float x,y,z; } Vec;
typedef struct { int attr; Vec pos,rot,scale; } HU3D_MODEL;
typedef struct { short modelId,motId,type,npcNo; } NPCDUSTWORK;
typedef struct { Vec vel; } Effect;
enum { CHAR_NPC_NO_BASE=15, CHAR_NPC_MAX=14, CHAR_ATTR_FX_OFF=128,
       MSM_SE_CHAR_FOOTSTEP_WALK=1, MSM_SE_CHAR_FOOTSTEP_RUN, MSM_SE_CHAR_HIP_DROP,
       MSM_SE_CHAR_NPC_FOOTSTEP_A, MSM_SE_CHAR_NPC_FOOTSTEP_B, MSM_SE_CHAR_NPC_FOOTSTEP_C };
static struct { int attr; } CharWork[14];
static u16 dustFlags[15];
static HU3D_MODEL lbl_802C01C8[1];
static Effect dustEffParam, npcHitEffParam;
static NPCDUSTWORK effect;
static struct { NPCDUSTWORK *property; } process={&effect};
static int frame, ticks, sounds, last, dust, stars, draws;
static int frandmod(int n) { draws++; return 0; }
static void HuAudFXPlay(int n) { sounds++; last=n; }
static void EffectDustCreate(int m,float x,float y,float z,int radius,Effect *e) { dust++; }
#define EffectStarCreate(...) (++stars)
#define fn_8000DD9C() (&process)
#define fn_8002D3C4(id) 0
#define fn_8002D4E0(id) frame
#define HuPrcVSleep() do { if (ticks++) return; } while(0)
""" + flags + '\n' + tick + r"""
static void run(int npc,int type,int t) {
    ticks=sounds=last=dust=stars=draws=0;
    effect.npcNo=npc; effect.type=type; frame=t;
    UpdateNpcDust();
}
int main(void) {
    const int period[5]={16,4,32,4,8};
    /* The playback clock tests twice the integer frame against each pair. */
    const int frames[5][12]={
        {7,32,1,30,1,30,1,20,19,32,2,19},
        {7,32,1,30,1,30,1,20,19,32,2,19},
        {3,55,-25,-25,-25,-25,-25,-25},
        {4,17,-25,-25,-25,-25,-25,-25},
        {1,23,-25,-25,-25,-25,-25,-25},
    };
    for(int i=0;i<14;i++) {
        fn_8005DFC0(i,0); assert(CharWork[i].attr==CHAR_ATTR_FX_OFF);
        fn_8005DFC0(i,1); assert(!CharWork[i].attr);
        fn_8005DFC0(15+i,0); assert(dustFlags[i]==CHAR_ATTR_FX_OFF);
        run(15+i,1,0); assert(!dust && !draws);
        fn_8005DFC0(15+i,1); assert(!dustFlags[i]);
    }
    for(int n=-2;n<=31;n++) for(int type=0;type<5;type++) {
        for(int t=0;t<64;t++) {
            run(n,type,t);
            assert(dust==(t%period[type]==0) && draws==dust*4);
            if(dust) {
                assert(dustEffParam.vel.y==(type==1?2:1));
                assert(dustEffParam.vel.z==(type==1?-4:-2));
            }
            int slot=n-15;
            int due=slot>=0 && slot<(type<=1?6:4) &&
                (frames[type][slot*2]==t*2 || frames[type][slot*2+1]==t*2);
            assert(sounds==due);
            if(due) assert(last==((type==1 || type==3)?MSM_SE_CHAR_FOOTSTEP_RUN:MSM_SE_CHAR_FOOTSTEP_WALK));
        }
    }
    run(15,4,9); assert(!sounds);
    run(20,0,1); assert(last==MSM_SE_CHAR_FOOTSTEP_WALK);
    run(-1,5,0); assert(dust==8 && stars==8 && !sounds);
    run(15,5,0); assert(dust==8 && stars==8 && last==MSM_SE_CHAR_HIP_DROP);
    run(15,5,1); assert(!dust && !stars && !sounds);
    run(9,6,0); assert(!dust && !stars && !sounds);
    fn_8005DFC0(-1,0); fn_8005DFC0(14,0); fn_8005DFC0(29,0);
    for(int i=0;i<15;i++) assert(!dustFlags[i]);
}
""")
