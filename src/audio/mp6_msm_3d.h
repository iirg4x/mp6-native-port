/* MP6 native port -- the msm engine's 3D (positional) sound effects.
 *
 * The real msm (decomp src/msm/msmse.c) hands positional effects to MusyX's
 * 3D layer (src/musyx/runtime/snd3d.c, version 2.0.4 on this disc):
 * msmSeSetListener adds one listener, and msmSePlay with MSM_SEPARAM_POS while
 * a listener exists starts the effect as an emitter, kept at se.sndDist range
 * with the SE's emiComp byte as its distance curve.
 *
 *  - An SE whose emitterF byte is TRUE is a CONTINUOUS emitter: snd3d.c's
 *    s3dHandle recomputes its volume (distance curve), left/right pan and
 *    Doppler pitch every 20 ms, follows msmSeSetParam(MSM_SEPARAM_POS) moves,
 *    and fades it in over the first few updates (no HARDSTART flag).
 *  - Any other SE played with a position is a ONE-SHOT emitter: MusyX works
 *    out the pan and Doppler once at the start and refuses to start it when
 *    it is out of range (volume 0, msmSePlay returns MSM_ERR_PLAYFAIL). Its
 *    volume is the plain one again from the next frame on, because
 *    msmSePeriodicProc sets it with sndFXVolume every retrace.
 *
 * On stereo output the surround pan (MIDI controller 131) has no effect
 * (synth.c zeroes lastSPan unless the mode is Surround), so only the
 * left/right pan, the volume and the Doppler ratio reach this mixer.
 *
 * This file is the arithmetic only -- MakeListenerMatrix, CalcEmitter and
 * SetFXParameters' controller values -- with no state of its own, so it is
 * testable on its own (tests/native/msm_3d_selftest.c). msm_bridge.c owns
 * the listener and the voices. */
#ifndef MP6_MSM_3D_H
#define MP6_MSM_3D_H

#include <stdint.h>

typedef struct {
    float x, y, z;
} Mp6Msm3dVec;

/* sndAddListenerEx's listener as msmSeSetListener sets it up: up is (0,1,0),
 * one listener at full volume with SND_LISTENER_DOPPLERFX (msm passes
 * SND_EMITTER_CONTINOUS, value 1, as the listener flags). */
typedef struct {
    int32_t active;
    Mp6Msm3dVec pos;
    Mp6Msm3dVec dir;      /* movement since the previous update, per frame */
    Mp6Msm3dVec heading;
    Mp6Msm3dVec up;
    float sndDist;        /* every emitter's maxDis (se.sndDist) */
    float frontSur, backSur;
    float soundSpeed;
    float volPosOff;      /* -startDis */
    /* World -> listener matrix (salInvertMatrix of right/up/-heading/pos). */
    float m[3][3];
    float t[3];
} Mp6Msm3dListener;

/* msmSeSetListener's MSM_SELISTENER flags (game/msm.h). */
#define MP6_MSM3D_STARTDIS    (1 << 0)
#define MP6_MSM3D_FRONTSURDIS (1 << 1)
#define MP6_MSM3D_BACKSURDIS  (1 << 2)

/* msmSeSetListener: pos/heading/sndDist/sndSpeed, and the listener struct's
 * flag + distances (flag 0 = all defaults). */
void mp6_msm3d_listener_set(Mp6Msm3dListener *li, const Mp6Msm3dVec *pos, const Mp6Msm3dVec *heading,
                            float sndDist, float sndSpeed, int32_t flag, float startDis,
                            float frontSurDis, float backSurDis);
/* msmSeUpdataListener. Returns 0, or -1 when no listener is set. */
int mp6_msm3d_listener_update(Mp6Msm3dListener *li, const Mp6Msm3dVec *pos, const Mp6Msm3dVec *heading);
/* Rebuilds the matrix from pos/heading/up (after a savestate restore). */
void mp6_msm3d_listener_matrix(Mp6Msm3dListener *li);

/* CalcEmitter for an emitter at pos moving by dir with maxVol 1, minVol 0 and
 * curve comp (emiComp / 127). vol is the distance factor 0..1, xPan -1..1
 * (left..right), doppler the pitch ratio. */
typedef struct {
    float vol;
    float xPan;
    float doppler;
} Mp6Msm3dResult;

void mp6_msm3d_calc(const Mp6Msm3dListener *li, const Mp6Msm3dVec *pos, const Mp6Msm3dVec *dir,
                    float comp, Mp6Msm3dResult *out);

/* SetFXParameters' controller values: pan (MIDI 10, 0..127, 64 centre) and
 * the Doppler controller (132, 14 bits, 8192 = unchanged pitch). */
int mp6_msm3d_pan(float xPan);
uint16_t mp6_msm3d_doppler14(float doppler);
/* The volume controller (7) for a 0..1 volume, as SetFXParameters rounds it. */
int mp6_msm3d_vol127(float vol);

/* A continuous emitter's start fade (em->fade): 0 at the start, +0.3 per
 * s3dHandle pass (every 20 ms), done at 1. */
#define MP6_MSM3D_FADE_STEP 0.3f
#define MP6_MSM3D_HANDLE_HZ 50.0f

#endif
