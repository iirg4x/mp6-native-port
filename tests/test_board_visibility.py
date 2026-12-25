"""Run the patched visibility tests with the native vector and matrix functions."""
import unittest

from tests.native_gameplay import ROOT, function, function_body, run_c


def math_code():
    directory = ROOT / 'third_party/aurora/lib/dolphin/mtx'
    functions = []
    for file, names in [('vec.c', ['C_VECNormalize', 'C_VECCrossProduct', 'C_VECAdd']),
                        ('mtx.c', ['C_MTXLookAt']), ('mtxvec.c', ['C_MTXMultVec'])]:
        unit = (directory / file).read_text(encoding='utf-8')
        functions.extend(function_body(unit, name) for name in names)
    return r"""
#include <math.h>
#include <assert.h>
#include <string.h>
typedef int BOOL;
enum { FALSE, TRUE };
typedef float f32, Mtx[3][4];
typedef struct { float x, y, z; } HuVecF, Vec, Point3d;
#define VECNormalize C_VECNormalize
#define VECCrossProduct C_VECCrossProduct
#define PSVECAdd C_VECAdd
#define PSMTXMultVec C_MTXMultVec
""" + '\n'.join(functions) + '\n'


class BoardVisibility(unittest.TestCase):
    def test_view_reuse_tracks_the_camera_and_live_aspect(self):
        run_c(self, math_code() + r"""
typedef struct { Vec eye, up, center; float fov; int dispOn; } MBCAMERA;
static MBCAMERA cameraCur = {{1,10,30}, {0,1,0}, {1,2,3}, 45, 1};
static float width = 1.0f;
static int builds;
#define mp6_widescreen_scale_factor() width
static void MTXLookAt(Mtx m, Vec *e, Vec *u, Vec *c) {
    ++builds;
    C_MTXLookAt(m,e,u,c);
}
static BOOL reference(Vec pos, float radius) {
    MBCAMERA *cam=&cameraCur;
    if (!cam->dispOn) return FALSE;
    Mtx m;
    Vec view;
    C_MTXLookAt(m,&cam->eye,&cam->up,&cam->center);
    C_MTXMultVec(m,&pos,&view);
    double a=M_PI*(cam->fov*0.5f)/180.0;
    float tanHalfFov=sin(a)/cos(a), r=radius/cos(a);
    float boundX=(1.2f*width)*(tanHalfFov*-view.z);
    float boundY=tanHalfFov*-view.z;
    return fabs(view.x)-r<boundX && fabs(view.y)-r<boundY && view.z-radius<=0.0f;
}
""" + function('board/camera.c', 'mbCameraCullCheck') + r"""
static void compare(int expected) {
    for(int z=-13;z<18;z++) for(int x=-39;x<=39;x++) for(int i=0;i<5;i++) {
        Vec p={x*2.125f, (x%9)*i, z*4.75f};
        float r=i*1.125f;
        assert(mbCameraCullCheck(&p,r)==reference(p,r));
    }
    assert(builds==expected);
}
int main(void) {
    compare(1);
    width=1.625f; compare(1);
    cameraCur.fov=78.0f; compare(1);
    cameraCur.eye.x=-21.25f; compare(2);
    cameraCur.center.z-=21.0f; compare(3);
    cameraCur.up.x=0.125f; compare(4);
    cameraCur.dispOn=FALSE; cameraCur.eye.z=4.0f; compare(4);
    cameraCur.dispOn=TRUE; compare(5);
    cameraCur=(MBCAMERA){{0,0,0},{0,1,0},{0,0,-1},90,1}; width=1.0f; compare(6);
    for(int i=-1;i<=1;i++) {
        Vec edge={12.0f+i*0.00001f,0,-10};
        assert(mbCameraCullCheck(&edge,0)==reference(edge,0));
    }
}
""")

    def test_fade_uses_the_current_position_even_when_culling_is_disabled(self):
        run_c(self, math_code() + r"""
typedef int OMOBJ;
typedef struct {
    int id,modelId,fadeF,dispF,alpha;
    float cullRadius;
    Vec pos,offset,rot,scale;
} MBOBJMODEL;
enum { MB_OBJ_MAX=512 };
static MBOBJMODEL models[512], *objManData=models;
static OMOBJ *objManOMObj;
static int objManDispNum, checks, moves;
static float alpha[4];
static Vec placed[4];
#define mbExitCheck() FALSE
#define omDelObjEx(...) assert(0)
#define fn_800269E8(...) ((void)0)
#define fn_80026A44(...) ((void)0)
#define fn_80026838(...) ((void)0)
#define fn_800268E0(...) ((void)0)
static void mbPos3Dto2D(Vec *a,Vec *b) { *b=*a; }
static int mbCameraCullCheck(Vec *p,float radius) { checks++; return p->x>=0; }
static void fn_80026CBC(int id,float a) { alpha[id]=a; }
static void fn_80026760(int id,float x,float y,float z) { placed[id]=(Vec){x,y,z}; moves++; }
""" + function('board/object.c', 'ObjManOMExec') + r"""
int main(void) {
    models[1]=(MBOBJMODEL){1,1,1,1,255,4,{1,0,1000}};
    models[2]=(MBOBJMODEL){2,2,1,1,128,-1,{-10,21,400},{3,-2,100}};
    models[3]=(MBOBJMODEL){3,3,1,1,255,4,{-1,0,1000}};
    ObjManOMExec(NULL);
    assert(checks==2 && moves==2 && objManDispNum==2);
    assert(placed[2].x==-7 && placed[2].y==19 && placed[2].z==500);
    assert(alpha[1]==1.0f && fabsf(alpha[2]-(1-cos(M_PI/4))*128/255)<0.000001);
    models[2].offset.z=-500;
    ObjManOMExec(NULL);
    assert(alpha[2]==0 && placed[2].z==-100);
    objManData=NULL;
    ObjManOMExec(NULL);
    assert(objManDispNum==0);
}
""")
