#include <assert.h>
#include <math.h>
#include <string.h>
#include "game/hu3d.h"
#include "game/disp.h"
#include "game/init.h"
#include "mp6_widescreen.h"

HU3D_CAMERA Hu3DCamera[HU3D_CAM_MAX];
u16 Hu3DCameraExistF;
GXRenderModeObj mode;
GXRenderModeObj *RenderMode = &mode;
static float scale = 1.0f;
float mp6_widescreen_scale_factor(void) { return scale; }
static HU3D_MODEL models[HU3D_MODEL_MAX];
HU3D_MODEL *Hu3DData = models;
void fn_80022E38(Mtx m, float x, float y, float z)
{
    (void)x; (void)z; /* the native-fade check below turns models about Y only */
    float s = sinf(y * 0.017453292f), c = cosf(y * 0.017453292f);
    memset(m, 0, sizeof(Mtx));
    m[0][0] = c; m[0][2] = s; m[1][1] = 1; m[2][0] = -s; m[2][2] = c;
}
#include "camera_subject.inc"

static void close_to(float actual, float expected) { assert(fabsf(actual - expected) < 0.001f); }

/* A Boo-like card above its origin fades by its drawn centre's share of the
 * native 4:3 width; nothing fades at 4:3 or once unregistered. */
static void native_fade_checks(void)
{
    static HSF_OBJECT object;
    static HSF_DATA hsf;
    Hu3DCameraAllKill();
    Hu3DCameraCreate(1);
    Hu3DCameraPerspectiveSet(1, 45, 20, 8000, 4.0f / 3.0f);
    Hu3DCamera[0].pos = (Vec){0, 0, 1000};
    Hu3DCamera[0].target = (Vec){0, 0, 0};
    Hu3DCamera[0].up = (Vec){0, 1, 0};
    const float half = 1000.0f * tanf(22.5f * 0.017453292f) * (4.0f / 3.0f);
    object.type = 2;
    object.mesh.mesh.min = (HuVecF){-10, 90, -10};
    object.mesh.mesh.max = (HuVecF){10, 110, 10};
    hsf.object = &object;
    hsf.objectNum = 1;
    HU3D_MODEL *model = &Hu3DData[7];
    model->hsf = &hsf;
    model->scale = (HuVecF){1, 1, 1};
    model->rot = (HuVecF){0, 0, 0};
    mp6_widescreen_native_fade(7, 1, 50.0f);
    assert(mp6_widescreen_native_fade_registered(7) && !mp6_widescreen_native_fade_registered(8));
    for (int step = 0; step < 2; ++step) {
        scale = step ? 1.75f : 1.0f;
        mp6_widescreen_camera_reapply();
        for (float x = -900; x <= 900; x += 25) {
            model->pos = (HuVecF){x, -100, 0}; /* the card's centre sits at y=0 */
            float a = mp6_widescreen_native_fade_model(7);
            float want = step ? fminf(1, fmaxf(0, (half - (fabsf(x) - 50)) / 100)) : 1;
            close_to(a, want);
            close_to(mp6_widescreen_native_fade_model(8), 1);
        }
        model->pos = (HuVecF){half, -100, 0};
        close_to(mp6_widescreen_native_fade_model(7), step ? 0.5f : 1.0f);
        /* Rotation about Y moves an off-axis centre with the model. */
        object.mesh.mesh.min.x = 90; object.mesh.mesh.max.x = 110;
        mp6_widescreen_native_fade(7, 1, 50.0f);
        model->pos = (HuVecF){half - 100, -100, 0};
        model->rot.y = 0;
        close_to(mp6_widescreen_native_fade_model(7), step ? 0.5f : 1.0f);
        model->rot.y = 180;
        close_to(mp6_widescreen_native_fade_model(7), step ? 1.0f : 1.0f);
        model->rot.y = 0;
        object.mesh.mesh.min.x = -10; object.mesh.mesh.max.x = 10;
        mp6_widescreen_native_fade(7, 1, 50.0f);
        /* A follower (face, shadow caster) takes its leader's factor wherever
         * it is drawn itself. */
        mp6_widescreen_native_fade_follow(9, 7);
        Hu3DData[9].pos = (HuVecF){0, 0, 0};
        model->pos = (HuVecF){half, -100, 0};
        close_to(mp6_widescreen_native_fade_model(9), step ? 0.5f : 1.0f);
        assert(mp6_widescreen_native_fade_registered(9));
        /* Particles: model-space points, each with its own size. */
        model->pos = (HuVecF){100, 0, 0};
        const float p[3] = {half - 100, 0, 0};
        close_to(mp6_widescreen_native_fade_particle(7, p, 20.0f), step ? 0.5f : 1.0f);
    }
    mp6_widescreen_native_fade(7, 0, 0.0f);
    model->pos = (HuVecF){2000, 0, 0};
    close_to(mp6_widescreen_native_fade_model(7), 1);
    /* Forgetting the leader releases its followers. */
    assert(!mp6_widescreen_native_fade_registered(9));
    close_to(mp6_widescreen_native_fade_model(9), 1);
    Hu3DCameraAllKill();
    memset(model, 0, sizeof(*model));
}

/* M657's results fly-by: the stretch offset keeps a point at the same
 * fraction of the wide frame's width as of the native one (so a loser parked
 * past the 4:3 edge stays past the wide edge), and is zero at 4:3. */
static void native_stretch_checks(void)
{
    Hu3DCameraAllKill();
    Hu3DCameraCreate(1);
    Hu3DCameraPerspectiveSet(1, 45, 20, 100000, 1.2f);
    Hu3DCamera[0].pos = (Vec){0, 202, 583};
    Hu3DCamera[0].target = (Vec){0, 0, -800};
    Hu3DCamera[0].up = (Vec){0, 1, 0};
    for (int step = 0; step < 3; ++step) {
        scale = (float)(int[]){640, 848, 1120}[step] / 640;
        mp6_widescreen_camera_reapply();
        for (float x = -1000; x <= 1000; x += 125) {
            const float p[3] = {x, 300, -1000};
            float off[3];
            int moved = mp6_widescreen_native_stretch_offset(1, p, off);
            assert(moved == (step != 0));
            close_to(off[0], x * (scale - 1));
            close_to(off[1], 0);
            close_to(off[2], 0);
        }
        const float behind[3] = {500, 0, 2000};
        float off[3];
        assert(!mp6_widescreen_native_stretch_offset(1, behind, off));
        assert(!mp6_widescreen_native_stretch_offset(2, behind, off));
    }
    Hu3DCameraAllKill();
}

int main(void)
{
    memset(&mode, 0, sizeof(mode));
    mode.fbWidth = 640; mode.efbHeight = mode.xfbHeight = 480;
    /* A shared camera alternates fixed texture and screen passes every frame.
     * The target owns aspect, viewport AND scissor; no global opt-out leaks. */
    Hu3DCameraCreate(3);
    Hu3DCameraPerspectiveSet(3,45,20,8000,1.2f);
    Hu3DCameraViewportSet(3,0,0,640,480,0,1);
    Hu3DCameraScissorSet(3,0,0,640,480);
    for (int tick=0;tick<100;++tick) {
        scale=(float)(int[]){640,848,1120}[tick%3]/640;
        mp6_widescreen_camera_native_target(1,1);
        Hu3DCameraPerspectiveSet(1,45,20,8000,1.2f);
        Hu3DCameraViewportSet(1,0,0,640,480,0,1);
        Hu3DCameraScissorSet(1,0,0,640,480);
        mp6_widescreen_camera_reapply();
        close_to(Hu3DCamera[0].aspect,1.2f);
        close_to(Hu3DCamera[0].viewportW,640);
        assert(Hu3DCamera[0].scissorW==640);
        close_to(Hu3DCamera[1].aspect,1.2f*scale);
        mp6_widescreen_camera_native_target(1,0);
        Hu3DCameraPerspectiveSet(1,30,20,15000,1.2f);
        close_to(Hu3DCamera[0].aspect,1.2f*scale);
        close_to(Hu3DCamera[0].viewportW,640*scale);
        assert(Hu3DCamera[0].scissorW==(unsigned)(640*scale+.5f));
    }
    mp6_widescreen_camera_native_target(1,1);
    Hu3DCameraKill(1); Hu3DCameraCreate(1);
    scale=1.75f; mp6_widescreen_camera_reapply();
    close_to(Hu3DCamera[0].viewportW,1120);
    /* Bus cutouts follow world-projected positions on a centered native
     * composition. They are not split-screen panels and must not widen. */
    Hu3DCameraCreate(0x7f);
    mp6_widescreen_camera_centered_scissor(0x3e, 1);
    for (int tick=0; tick<100; ++tick) {
        scale=(float)(int[]){640,848,1120}[tick%3]/640;
        for (int i=1; i<=5; ++i) {
            unsigned x=40+90*(i-1), w=i==5 ? 90 : 64;
            Hu3DCameraScissorSet(1<<i,x,96,w,64);
            mp6_widescreen_camera_reapply();
            assert(Hu3DCamera[i].scissorX==x+(unsigned)(320*(scale-1)+.5f));
            assert(Hu3DCamera[i].scissorW==w);
            assert(Hu3DCamera[i].scissorY==96 && Hu3DCamera[i].scissorH==64);
            close_to(Hu3DCamera[i].viewportW,640*scale);
            close_to(Hu3DCamera[i].aspect,HU_DISP_ASPECT*scale);
        }
        Hu3DCameraScissorSet(1,40,96,64,64);
        assert(Hu3DCamera[0].scissorX==(unsigned)(40*scale+.5f));
        assert(Hu3DCamera[0].scissorW==(unsigned)(104*scale+.5f)-Hu3DCamera[0].scissorX);
        mp6_widescreen_camera_native_target(2,1);
        assert(Hu3DCamera[1].scissorX==40 && Hu3DCamera[1].scissorW==64);
        mp6_widescreen_camera_native_target(2,0);
        assert(Hu3DCamera[1].scissorX==40+(unsigned)(320*(scale-1)+.5f));
    }
    mp6_widescreen_camera_centered_scissor(2,0);
    assert(Hu3DCamera[1].scissorX==(unsigned)(40*scale+.5f));
    Hu3DCameraKill(4); Hu3DCameraCreate(4);
    Hu3DCameraScissorSet(4,40,96,64,64);
    assert(Hu3DCamera[2].scissorX==(unsigned)(40*scale+.5f));
    Hu3DCameraAllKill();
    /* Travelling cutouts are clipped AFTER centering, not at native X=0/640. */
    Hu3DCameraCreate(32);
    scale=1.75f;
    mp6_widescreen_camera_cutout(32,-100,96,90,128);
    assert(Hu3DCamera[5].scissorX==140 && Hu3DCamera[5].scissorW==90);
    scale=1; mp6_widescreen_camera_reapply();
    assert(Hu3DCamera[5].scissorX==0 && Hu3DCamera[5].scissorW==0);
    scale=1.75f; mp6_widescreen_camera_reapply();
    assert(Hu3DCamera[5].scissorX==140 && Hu3DCamera[5].scissorW==90);
    mp6_widescreen_camera_cutout(32,-260,-30,90,128);
    assert(Hu3DCamera[5].scissorX==0 && Hu3DCamera[5].scissorW==70);
    assert(Hu3DCamera[5].scissorY==0 && Hu3DCamera[5].scissorH==98);
    mp6_widescreen_camera_cutout(32,850,470,90,128);
    assert(Hu3DCamera[5].scissorX==1090 && Hu3DCamera[5].scissorW==30);
    assert(Hu3DCamera[5].scissorY==470 && Hu3DCamera[5].scissorH==10);
    mp6_widescreen_camera_cutout(32,NAN,INFINITY,90,128);
    assert(Hu3DCamera[5].scissorW==0 && Hu3DCamera[5].scissorH==0);
    Hu3DCameraAllKill();
    /* M603's four gameplay panes keep their 4:3 framing and layout, centred
     * as one block; turning it off widens the pane again. */
    Hu3DCameraCreate(15);
    for (int tick=0;tick<30;++tick) {
        scale=(float)(int[]){640,848,1120}[tick%3]/640;
        float shift=320*(scale-1);
        for (int i=0;i<4;++i) {
            float x=17+0.84f*362*(i%2), w=0.84f*359;
            Hu3DCameraPerspectiveSet(1<<i,45,100,5000,1.35375f);
            Hu3DCameraViewportSet(1<<i,x,39,w,200,0,1);
            Hu3DCameraScissorSet(1<<i,(unsigned)x,39,(unsigned)w,200);
            mp6_widescreen_camera_native_centered(1<<i,1);
        }
        mp6_widescreen_camera_reapply();
        for (int i=0;i<4;++i) {
            float x=17+0.84f*362*(i%2);
            close_to(Hu3DCamera[i].aspect,1.35375f);
            close_to(Hu3DCamera[i].viewportX,x+shift);
            close_to(Hu3DCamera[i].viewportW,0.84f*359);
            assert(Hu3DCamera[i].scissorX==(unsigned)((unsigned)x+shift+.5f));
            assert(Hu3DCamera[i].scissorW==(unsigned)(0.84f*359));
            close_to(mp6_widescreen_camera_view_scale(i),1);
        }
        Hu3DCameraViewportSet(1,17,39,301,200,0,1);
        close_to(Hu3DCamera[0].viewportX,17+shift);
    }
    mp6_widescreen_camera_native_centered(1,0);
    close_to(Hu3DCamera[0].aspect,1.35375f*scale);
    close_to(Hu3DCamera[0].viewportX,17*scale);
    close_to(mp6_widescreen_camera_view_scale(0),scale);
    Hu3DCameraKill(2); Hu3DCameraCreate(2);
    Hu3DCameraPerspectiveSet(2,45,100,5000,1.35375f);
    close_to(Hu3DCamera[1].aspect,1.35375f*scale);
    Hu3DCameraAllKill();
    /* M602's three 192x288 views populate a fixed 576x288 atlas. The fourth
     * camera displays that texture on the wide stage and must remain wide. */
    Hu3DCameraCreate(15);
    mp6_widescreen_camera_native_target(7,1);
    for (int i=0;i<3;++i) {
        Hu3DCameraPerspectiveSet(1<<i,20,10,5000,2.0f/3);
        Hu3DCameraViewportSet(1<<i,192*i,0,192,288,0,1);
        Hu3DCameraScissorSet(1<<i,192*i,0,192,288);
    }
    for (int tick=0;tick<100;++tick) {
        scale=(float)(int[]){640,848,1120}[tick%3]/640;
        mp6_widescreen_camera_reapply();
        for (int i=0;i<3;++i) {
            close_to(Hu3DCamera[i].aspect,2.0f/3);
            close_to(Hu3DCamera[i].viewportX,192*i);
            close_to(Hu3DCamera[i].viewportW,192);
            assert(Hu3DCamera[i].scissorX==192*i && Hu3DCamera[i].scissorW==192);
        }
        close_to(Hu3DCamera[3].viewportW,640*scale);
    }
    /* Every bit, including masks used by four-player minigames. */
    for (int ratio = 0; ratio < 3; ++ratio) {
        scale = (float)(int[]){640, 848, 1120}[ratio] / 640;
        mode.fbWidth = (u16)(640 * scale);
        Hu3DCameraCreate(0xffff);
        for (int i=0; i<HU3D_CAM_MAX; ++i) {
            close_to(Hu3DCamera[i].viewportW, 640 * scale);
            close_to(Hu3DCamera[i].aspect, HU_DISP_ASPECT * scale);
        }
        Hu3DCameraPerspectiveSet(15, 40, 10, 15000, 1.1428572f);
        for (int i=0; i<4; ++i) {
            Hu3DCameraViewportSet(1<<i, (i%2)*320, (i/2)*240, 320, 240, 0.1f, 0.9f);
            Hu3DCameraScissorSet(1<<i, (i%2)*320, (i/2)*240, 320, 240);
        }
        assert(Hu3DCamera[0].scissorX+Hu3DCamera[0].scissorW==Hu3DCamera[1].scissorX);
        assert(Hu3DCamera[1].scissorX+Hu3DCamera[1].scissorW==mode.fbWidth);
        close_to(Hu3DCamera[1].viewportX, 320*scale);
        close_to(Hu3DCamera[3].viewportY, 240);
        close_to(Hu3DCamera[3].viewportNear, 0.1f);
        Hu3DCameraScissorSet(2, 640, 0, 0, 0);
        mp6_widescreen_camera_reapply();
        assert(Hu3DCamera[1].scissorW == 0 && Hu3DCamera[1].scissorH == 0);
        /* M618 winner transition: losing rectangles reach -4 after the
         * inset subtraction. Test all four winner quadrants at every aspect. */
        for (int winner=0; winner<4; ++winner) {
            for (int step=0; step<=60; ++step) {
                unsigned int sx=(winner%2 == 0) ? 320+(320*step)/60 : 320-(320*step)/60;
                unsigned int sy=(winner/2 == 0) ? 240+(240*step)/60 : 240-(240*step)/60;
                for (int i=0; i<4; ++i) {
                    unsigned int x=(i%2) ? sx+2 : 2, y=(i/2) ? sy+2 : 2;
                    unsigned int w=((i%2) ? 640-sx : sx)-4;
                    unsigned int h=((i/2) ? 480-sy : sy)-4;
                    Hu3DCameraScissorSet(1<<i,x,y,w,h);
                    assert(Hu3DCamera[i].scissorX+Hu3DCamera[i].scissorW<=mode.fbWidth);
                    assert(Hu3DCamera[i].scissorY+Hu3DCamera[i].scissorH<=480);
                    if(step==60 && i!=winner) assert(!Hu3DCamera[i].scissorW || !Hu3DCamera[i].scissorH);
                    if(step==60 && i==winner) assert(Hu3DCamera[i].scissorW>0 && Hu3DCamera[i].scissorH==476);
                }
                mp6_widescreen_camera_reapply();
            }
        }
        Hu3DCameraScissorSet(1,630,470,100,100);
        assert(Hu3DCamera[0].scissorX+Hu3DCamera[0].scissorW==mode.fbWidth);
        assert(Hu3DCamera[0].scissorH==10);
        Hu3DCameraKill(-2);
        mp6_widescreen_camera_reapply();
        for (int i=1;i<HU3D_CAM_MAX;++i) assert(Hu3DCamera[i].fov == -1);
        /* Reuse, live camera animation, and native identity on disabling. */
        Hu3DCameraCreate(2);
        mp6_widescreen_camera_widen(2, 30, 20, 10000, 1.2f, 480);
        Hu3DCameraPerspectiveSet(2, 55, 7, 12000, 1.1f);
        Hu3DCamera[1].fov = 63;
        Hu3DCamera[1].pos.x = 123;
        scale = 1;
        for (int j=0;j<100;++j) mp6_widescreen_camera_reapply();
        close_to(Hu3DCamera[1].fov, 63);
        close_to(Hu3DCamera[1].near, 7);
        close_to(Hu3DCamera[1].far, 12000);
        close_to(Hu3DCamera[1].pos.x, 123);
        close_to(Hu3DCamera[1].aspect, 1.1f);
        close_to(Hu3DCamera[1].viewportW, 640);
        assert(Hu3DCamera[1].scissorW == 640);
        Hu3DCameraAllKill();
        assert(Hu3DCameraExistF == 0);
    }
    /* The native field-rendering height conversion happens exactly once. */
    mode.xfbHeight = 240;
    Hu3DCameraCreate(1);
    Hu3DCameraViewportSet(1, -160, 20, 640, 480, 0, 1);
    scale = 1.75f;
    for (int i=0;i<100;++i) mp6_widescreen_camera_reapply();
    close_to(Hu3DCamera[0].viewportX, -280);
    close_to(Hu3DCamera[0].viewportH, 240);
    native_fade_checks();
    native_stretch_checks();
    return 0;
}
