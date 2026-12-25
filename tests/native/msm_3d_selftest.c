/* src/audio/msm_3d.c against hand-worked MusyX 2.0.4 CalcEmitter values. */
#include "../../src/audio/mp6_msm_3d.h"

#include <assert.h>
#include <math.h>
#include <stdio.h>

static int near(float a, float b)
{
    return fabsf(a - b) < 1e-4f;
}

static Mp6Msm3dResult at(const Mp6Msm3dListener *li, float x, float y, float z, float dz, float comp)
{
    Mp6Msm3dVec p = {x, y, z}, d = {0.0f, 0.0f, dz};
    Mp6Msm3dResult r;
    mp6_msm3d_calc(li, &p, &d, comp, &r);
    return r;
}

int main(void)
{
    Mp6Msm3dListener li;
    Mp6Msm3dVec origin = {0.0f, 0.0f, 0.0f}, ahead = {0.0f, 0.0f, -1.0f};
    Mp6Msm3dResult r;

    /* Defaults: surround distances start + dist / 4, no start offset. */
    mp6_msm3d_listener_set(&li, &origin, &ahead, 100.0f, 20.0f, 0, 5.0f, 1.0f, 1.0f);
    assert(li.active && near(li.frontSur, 25.0f) && near(li.backSur, 25.0f) && li.volPosOff == 0.0f);
    assert(li.up.y == 1.0f && li.up.x == 0.0f && li.up.z == 0.0f);

    /* Facing -z with up +y, right is +x: hard right, hard left, centre. */
    r = at(&li, 10.0f, 0.0f, 0.0f, 0.0f, 0.0f);
    assert(near(r.xPan, 1.0f) && mp6_msm3d_pan(r.xPan) == 127);
    r = at(&li, -10.0f, 0.0f, 0.0f, 0.0f, 0.0f);
    assert(near(r.xPan, -1.0f) && mp6_msm3d_pan(r.xPan) == 0);
    r = at(&li, 0.0f, 0.0f, -10.0f, 0.0f, 0.0f);
    assert(near(r.xPan, 0.0f) && mp6_msm3d_pan(r.xPan) == 64);
    r = at(&li, 10.0f, 0.0f, -10.0f, 0.0f, 0.0f);
    assert(near(r.xPan, 0.70710678f));

    /* Distance curve at half range: linear, comp 1 (1 - vd^2), comp -1. */
    r = at(&li, 0.0f, 0.0f, -50.0f, 0.0f, 0.0f);
    assert(near(r.vol, 0.5f) && near(r.doppler, 1.0f));
    r = at(&li, 0.0f, 0.0f, -50.0f, 0.0f, 1.0f);
    assert(near(r.vol, 0.75f));
    r = at(&li, 0.0f, 0.0f, -50.0f, 0.0f, -1.0f);
    assert(near(r.vol, 0.25f));
    r = at(&li, 0.0f, 0.0f, -100.0f, 0.0f, 0.0f);
    assert(r.vol == 0.0f);
    r = at(&li, 0.0f, 0.0f, -150.0f, 0.0f, 0.0f);
    assert(r.vol == 0.0f && r.xPan == 0.0f && r.doppler == 1.0f);
    r = at(&li, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f);
    assert(near(r.vol, 1.0f) && r.xPan == 0.0f);

    /* Doppler: approaching at 5 per frame with sound speed 20 -> 20/15,
     * receding -> 20/25. */
    r = at(&li, 0.0f, 0.0f, -50.0f, 5.0f, 0.0f);
    assert(near(r.doppler, 20.0f / 15.0f) && mp6_msm3d_doppler14(r.doppler) == 10922);
    r = at(&li, 0.0f, 0.0f, -50.0f, -5.0f, 0.0f);
    assert(near(r.doppler, 0.8f) && mp6_msm3d_doppler14(r.doppler) == 6553);
    assert(mp6_msm3d_doppler14(3.0f) == 0x3fff && mp6_msm3d_doppler14(1.0f) == 8192);

    /* The listener's own move counts the same way. */
    {
        Mp6Msm3dVec moved = {0.0f, 0.0f, -5.0f};
        assert(mp6_msm3d_listener_update(&li, &moved, &ahead) == 0);
        assert(near(li.dir.z, -5.0f));
        r = at(&li, 0.0f, 0.0f, -55.0f, 0.0f, 0.0f);
        assert(near(r.vol, 0.5f) && near(r.doppler, 20.0f / 15.0f));
    }

    /* startDis moves the volume centre forward along heading (volPosOff =
     * -startDis), and the explicit surround distances are taken as given. */
    mp6_msm3d_listener_set(&li, &origin, &ahead, 100.0f, 20.0f,
                           MP6_MSM3D_STARTDIS | MP6_MSM3D_FRONTSURDIS, 20.0f, 7.0f, 9.0f);
    assert(near(li.volPosOff, -20.0f) && near(li.frontSur, 7.0f) && near(li.backSur, 45.0f));
    r = at(&li, 0.0f, 0.0f, -30.0f, 0.0f, 0.0f);
    assert(near(r.vol, 0.5f));

    /* A camera heading that looks down (not orthogonal to up, not unit): the
     * general inverse still puts +x on the right. */
    {
        Mp6Msm3dVec down = {0.0f, -0.6f, -1.2f}, eye = {3.0f, 40.0f, 80.0f};
        mp6_msm3d_listener_set(&li, &eye, &down, 1000.0f, 20.0f, 0, 0.0f, 0.0f, 0.0f);
        r = at(&li, 50.0f, 0.0f, 0.0f, 0.0f, 0.0f);
        assert(r.xPan > 0.3f && r.xPan <= 1.0f && r.vol > 0.0f);
        r = at(&li, -50.0f, 0.0f, 0.0f, 0.0f, 0.0f);
        assert(r.xPan < -0.3f);
    }

    /* No listener: silent, centred, unchanged pitch; updates are refused. */
    li.active = 0;
    r = at(&li, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f);
    assert(r.vol == 0.0f && r.xPan == 0.0f && r.doppler == 1.0f);
    assert(mp6_msm3d_listener_update(&li, &origin, &ahead) == -1);

    /* Controller rounding as SetFXParameters does it. */
    assert(mp6_msm3d_vol127(1.0f) == 127 && mp6_msm3d_vol127(0.5f) == 63 && mp6_msm3d_vol127(0.0f) == 0);
    assert(mp6_msm3d_pan(0.999f) == 127 && mp6_msm3d_pan(-0.999f) == 0);

    puts("msm 3d: PASS");
    return 0;
}
