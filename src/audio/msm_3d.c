/* MP6 native port -- 3D sound effect arithmetic, see mp6_msm_3d.h.
 *
 * Ported from the decomp's MusyX 2.0.4 (src/musyx/runtime/snd3d.c,
 * snd_math.c) and msm (src/msm/msmse.c). The structure follows the original
 * line for line, so a difference from hardware is a difference from these
 * functions. */
#include "mp6_msm_3d.h"

#include <math.h>
#include <string.h>

/* snd_math.c */
static void mp6_msm3d_cross(Mp6Msm3dVec *out, const Mp6Msm3dVec *a, const Mp6Msm3dVec *b)
{
    out->x = (a->y * b->z) - (a->z * b->y);
    out->y = (a->z * b->x) - (a->x * b->z);
    out->z = (a->x * b->y) - (a->y * b->x);
}

/* snd3d.c's MakeListenerMatrix: columns right/up/-heading, translation pos,
 * then snd_math.c's salInvertMatrix (a general 3x3 inverse plus translation). */
void mp6_msm3d_listener_matrix(Mp6Msm3dListener *li)
{
    Mp6Msm3dVec right;
    float in[3][3], it[3];
    float a, b, c, f;

    mp6_msm3d_cross(&right, &li->heading, &li->up);
    in[0][0] = right.x;
    in[1][0] = right.y;
    in[2][0] = right.z;
    in[0][1] = li->up.x;
    in[1][1] = li->up.y;
    in[2][1] = li->up.z;
    in[0][2] = -li->heading.x;
    in[1][2] = -li->heading.y;
    in[2][2] = -li->heading.z;
    it[0] = li->pos.x;
    it[1] = li->pos.y;
    it[2] = li->pos.z;

    a = in[1][1] * in[2][2] - in[2][1] * in[1][2];
    b = -(in[1][0] * in[2][2] - in[2][0] * in[1][2]);
    c = in[1][0] * in[2][1] - in[2][0] * in[1][1];
    f = 1.f / (in[0][0] * a + in[0][1] * b + in[0][2] * c);
    li->m[0][0] = f * a;
    li->m[1][0] = f * b;
    li->m[2][0] = f * c;
    li->m[0][1] = -f * (in[0][1] * in[2][2] - in[2][1] * in[0][2]);
    li->m[1][1] = f * (in[0][0] * in[2][2] - in[2][0] * in[0][2]);
    li->m[2][1] = -f * (in[0][0] * in[2][1] - in[2][0] * in[0][1]);
    li->m[0][2] = f * (in[0][1] * in[1][2] - in[1][1] * in[0][2]);
    li->m[1][2] = -f * (in[0][0] * in[1][2] - in[1][0] * in[0][2]);
    li->m[2][2] = f * (in[0][0] * in[1][1] - in[1][0] * in[0][1]);
    li->t[0] = (-it[0] * li->m[0][0] - it[1] * li->m[0][1]) - it[2] * li->m[0][2];
    li->t[1] = (-it[0] * li->m[1][0] - it[1] * li->m[1][1]) - it[2] * li->m[1][2];
    li->t[2] = (-it[0] * li->m[2][0] - it[1] * li->m[2][1]) - it[2] * li->m[2][2];
}

/* msmse.c's msmSeSetListener, then sndAddListenerEx. */
void mp6_msm3d_listener_set(Mp6Msm3dListener *li, const Mp6Msm3dVec *pos, const Mp6Msm3dVec *heading,
                            float sndDist, float sndSpeed, int32_t flag, float startDis,
                            float frontSurDis, float backSurDis)
{
    float start = (flag & MP6_MSM3D_STARTDIS) ? startDis : 0.0f;

    memset(li, 0, sizeof(*li));
    li->pos = *pos;
    li->up.y = 1.0f;
    li->heading = *heading;
    li->sndDist = sndDist;
    li->frontSur = (flag & MP6_MSM3D_FRONTSURDIS) ? frontSurDis : (start + sndDist * 0.25f);
    li->backSur = (flag & MP6_MSM3D_BACKSURDIS) ? backSurDis : (start + sndDist * 0.25f);
    li->soundSpeed = sndSpeed;
    li->volPosOff = -start;
    mp6_msm3d_listener_matrix(li);
    li->active = 1;
}

/* msmse.c's msmSeUpdataListener: dir is the move since the last call. */
int mp6_msm3d_listener_update(Mp6Msm3dListener *li, const Mp6Msm3dVec *pos, const Mp6Msm3dVec *heading)
{
    if (!li->active) return -1;
    li->dir.x = pos->x - li->pos.x;
    li->dir.y = pos->y - li->pos.y;
    li->dir.z = pos->z - li->pos.z;
    li->pos = *pos;
    li->heading = *heading;
    mp6_msm3d_listener_matrix(li);
    return 0;
}

/* snd3d.c's CalcEmitter (2.0.4 path: no occlusion callback, no low-pass
 * flags) for the single listener, maxVol 1 and minVol 0. */
void mp6_msm3d_calc(const Mp6Msm3dListener *li, const Mp6Msm3dVec *pos, const Mp6Msm3dVec *dir,
                    float comp, Mp6Msm3dResult *out)
{
    const float ft = 1.f / 60.f;
    const float maxDis = li->sndDist;
    Mp6Msm3dVec d, v, p;
    float distance, vd, relspeed, new_distance;

    out->vol = 0.f;
    out->doppler = 1.f;
    out->xPan = 0.f;
    if (!li->active) return;

    d.x = pos->x - (li->pos.x + li->heading.x * li->volPosOff);
    d.y = pos->y - (li->pos.y + li->heading.y * li->volPosOff);
    d.z = pos->z - (li->pos.z + li->heading.z * li->volPosOff);
    distance = sqrtf(d.x * d.x + d.y * d.y + d.z * d.z);
    if (!(maxDis >= distance)) return;

    vd = distance / maxDis;
    if (comp >= 0.f) {
        out->vol = 1.f * (1.f - (((1.f - comp) * vd) + (vd * (comp * vd))));
    } else {
        out->vol = 1.f * (1.f - (((1.f + comp) * vd) - (comp * (1.f - ((1.f - vd) * (1.f - vd))))));
    }

    /* Doppler: every msm emitter has SND_EMITTER_DOPPLERFX, and the listener
     * has SND_LISTENER_DOPPLERFX too. */
    v.x = li->dir.x - dir->x;
    v.y = li->dir.y - dir->y;
    v.z = li->dir.z - dir->z;
    relspeed = sqrtf(v.x * v.x + v.y * v.y + v.z * v.z);
    if (relspeed > 0.f) {
        d.x = (pos->x + dir->x * ft) - (li->pos.x + li->dir.x * ft);
        d.y = (pos->y + dir->y * ft) - (li->pos.y + li->dir.y * ft);
        d.z = (pos->z + dir->z * ft) - (li->pos.z + li->dir.z * ft);
        new_distance = sqrtf(d.x * d.x + d.y * d.y + d.z * d.z);
        if (new_distance < distance) {
            if ((li->soundSpeed - relspeed) >= 1e-5f) {
                out->doppler = li->soundSpeed / (li->soundSpeed - relspeed);
            } else {
                out->doppler = 100000.f * li->soundSpeed;
            }
        } else {
            out->doppler = li->soundSpeed / (li->soundSpeed + relspeed);
        }
    }

    if (distance != 0.f) {
        /* salApplyMatrix, then salNormalizeVector: the pan is the x of the
         * unit direction in listener space. */
        p.x = li->m[0][0] * pos->x + li->m[0][1] * pos->y + li->m[0][2] * pos->z + li->t[0];
        p.y = li->m[1][0] * pos->x + li->m[1][1] * pos->y + li->m[1][2] * pos->z + li->t[1];
        p.z = li->m[2][0] * pos->x + li->m[2][1] * pos->y + li->m[2][2] * pos->z + li->t[2];
        if (p.x != 0.f || p.y != 0.f || p.z != 0.f) {
            float l = sqrtf(p.x * p.x + p.y * p.y + p.z * p.z);
            p.x /= l;
        }
        out->xPan = p.x;
    }
}

/* SetFXParameters: clip127((u8)((1 + xPan) * 64)). */
int mp6_msm3d_pan(float xPan)
{
    float f = (1.f + xPan) * 64.f;
    int v;
    if (!(f > 0.f)) return 0;
    if (f >= 255.f) return 127;
    v = (int)(uint8_t)f;
    return v > 127 ? 127 : v;
}

/* SetFXParameters: clip3FFF(doppler * 8192) (2.0.4 takes the float). */
uint16_t mp6_msm3d_doppler14(float doppler)
{
    float f = doppler * 8192.0f;
    if (!(f > 0.f)) return 0;
    if (f > 16383.f) return 0x3fff;
    return (uint16_t)f;
}

/* SetFXParameters: clip127((u8)(vol * 127)). */
int mp6_msm3d_vol127(float vol)
{
    float f = vol * 127.f;
    int v;
    if (!(f > 0.f)) return 0;
    if (f >= 255.f) return 127;
    v = (int)(uint8_t)f;
    return v > 127 ? 127 : v;
}
