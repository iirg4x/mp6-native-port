/* MP6 native port -- the msm engine's aux buses and output mode.
 *
 * The real msm (decomp src/msm/msmsys.c) reads up to N effect presets from
 * MP6_SND.msm and installs one MusyX effect per aux bus: msmSysSetAux picks the
 * preset for bus A and B (game/audio.c does it per overlay from sndGrpTable),
 * every sound effect sends to bus A with its MSM_SE reverb byte (or the
 * scene's HuAudAUXVolSet value), streams with their pack's auxA. MusyX runs
 * the effect on each 5 ms (160-sample, 32 kHz) block of the bus and the DSP
 * adds the result to the next block's output.
 *
 * This file is that: the presets, msmSysSetAux's selection rules, MusyX's
 * ReverbHI and Delay effects (the only two types MP6_SND.msm uses), and the
 * block bus. msm_bridge.c owns the voices and calls in under the mixer lock.
 *
 * Output mode (msmSysSetOutputMode): Stereo as authored; Mono centres every
 * voice, which under this mixer's linear pan law is exactly (L + R) / 2 of the
 * finished mix; Surround is the authored stereo mix (MusyX encoded the
 * surround channel for a Pro Logic decoder, which a PC or phone output does not
 * have). */
#ifndef MP6_MSM_AUX_H
#define MP6_MSM_AUX_H

#include <stdint.h>

#define MP6_MSM_AUX_BUSES 2
#define MP6_MSM_AUX_BLOCK 160 /* MusyX's aux block: 5 ms at 32 kHz */

/* msmsys.h's values: a slot the file marks NULL never turns on, UNSET is
 * on but not chosen yet. */
#define MP6_MSM_AUXNO_NULL (-2)
#define MP6_MSM_AUXNO_UNSET (-1)

/* Output modes (SND_OUTPUTMODE / the Options menu order). */
enum { MP6_MSM_OUTPUT_MONO = 0, MP6_MSM_OUTPUT_STEREO = 1, MP6_MSM_OUTPUT_SURROUND = 2 };

/* msmSysInit: the file's MSM_INFO.auxParamA/B and its raw aux-parameter table
 * (big-endian, 40 bytes an entry). Returns 0, or negative for a malformed
 * table (the buses then stay off). */
int mp6_msm_aux_load(const uint8_t *raw, uint32_t size, int infoAuxA, int infoAuxB);

/* msmSysSetAux's rules: a negative request keeps the bus's current preset, a
 * NULL bus stays off; the old effects are freed and the chosen ones prepared
 * with empty buffers. Returns 0, or nonzero for an invalid preset (as the real
 * call's MSM_ERR_INVALID_AUXPARAM). Caller holds the mixer lock. */
int mp6_msm_aux_select(int auxA, int auxB);

/* The presets in force (savestates carry them; the game's own record of the
 * last choice is restored with its memory and would not ask again). */
void mp6_msm_aux_current(int32_t out[MP6_MSM_AUX_BUSES]);
void mp6_msm_aux_restore(const int32_t in[MP6_MSM_AUX_BUSES]);

/* Mixer side, under the mixer lock. send[bus] holds `frames` interleaved L/R
 * int32 samples (16-bit scale) of what the voices sent this call; the
 * effects' return from the previous block is added to `out` (interleaved
 * stereo, clamped). The buses keep their own block position across calls. */
void mp6_msm_aux_mix(int32_t *const send[MP6_MSM_AUX_BUSES], int16_t *out, uint32_t frames);
/* 1 when bus `bus` has an effect (voices skip sending otherwise). */
int mp6_msm_aux_active(int bus);

/* Output mode: what msmSysSetOutputMode stored (Mono downmixes in the mixer). */
void mp6_msm_set_output_mode(int mode);
int mp6_msm_output_mode(void);

#endif /* MP6_MSM_AUX_H */
