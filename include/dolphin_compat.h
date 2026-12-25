/* Force-included before every decomp TU so the decomp's own headers stay
 * untouched. Headers that don't build under clang are pre-empted by defining
 * their include guard and supplying a safe replacement (re-declaring their
 * real prototypes). TARGET_PC is defined globally; with it the GX vertex,
 * bump, geometry and transform headers declare plain externs that link to
 * Aurora, so never pre-empt those. */
#ifndef MP6_DOLPHIN_COMPAT_H
#define MP6_DOLPHIN_COMPAT_H
#include "mp6_build.h"

/* musyx/musyx.h uses `bool` without including <stdbool.h>. */
#include <stdbool.h>

#include <dolphin/types.h>

/* MUSY_TARGET_PC (0): with TARGET_PC dolphin/types.h makes s32/u32
 * int32_t/uint32_t, which only MuSyX's PC branch matches. The other
 * MUSY_TARGET differences are in code this port never compiles. */
#ifndef MUSY_TARGET
#define MUSY_TARGET 0
#endif

/* game/msm.h #defines names (MSM_AUX_NONE, ...) that the low-level msm
 * headers declare as enumerators. Include those first so the enums parse
 * before the macros exist. */
#include <msm_aux.h>
#include <msm_grp.h>
#include <msm_se.h>
#include <msm_stream.h>

/* game/msm.h and the top-level msm.h share the MSM_H guard and conflicting
 * declarations; the first one a TU reaches wins. selmenu.c needs the
 * top-level MSMSE type (include/selmenu_compat.h, for that file only) and
 * game/audio.c needs MSM_STREAMNO_NONE, defined here. */
#ifndef MSM_STREAMNO_NONE
#define MSM_STREAMNO_NONE -1
#endif

/* bootDll/opening.c declares OpeningBgUpdate extern but defines it static.
 * A static forward declaration first makes both internal. */
static void OpeningBgUpdate(void);

/* Same for HuDataDirReadNum (declared in game/data.h, static in data.c; its
 * only other user, kerent.c, isn't built). Forward-declare the HUDATASTAT tag
 * for the prototype. */
typedef struct HuDataStat_s HUDATASTAT;
static HUDATASTAT *HuDataDirReadNum(int dataNum, s32 num);

/* mic.c declares and defines HuMCMicSaveGet plain `inline`, which emits no
 * out-of-line copy; the static forward declaration fixes the link. */
static s32 HuMCMicSaveGet(void);

#ifdef __cplusplus
extern "C" {
#endif

/* ---------------------------------------------------------------------
 * 1. dolphin/os/OSFastCast.h: MWCC inline asm clang can't parse.
 * psq_st rounds toward zero like a cast but clamps to the destination range,
 * and recovered code relies on that: board/effect.c's FadeOMExec steps a u8
 * alpha below 0 on its last frames. So these clamp (NaN -> 0); in-range
 * conversions are unchanged.
 * --------------------------------------------------------------------- */
#define _DOLPHIN_OSFASTCAST

static inline void OSInitFastCast(void) { /* PPC GQR setup -- no-op on x86 */ }

/* One clamp per destination type; `!(f > lo)` catches NaN along with the
 * low side, so every path out of these returns a defined value. */
static inline s16 OSf32tos16_impl(f32 f)
{
    if (!(f > -32768.0f)) return (s16)-32768;
    if (f > 32767.0f) return (s16)32767;
    return (s16)f;
}
static inline u8 OSf32tou8_impl(f32 f)
{
    if (!(f > 0.0f)) return (u8)0;
    if (f > 255.0f) return (u8)255;
    return (u8)f;
}
static inline s8 OSf32tos8_impl(f32 f)
{
    if (!(f > -128.0f)) return (s8)-128;
    if (f > 127.0f) return (s8)127;
    return (s8)f;
}
static inline u16 OSf32tou16_impl(f32 f)
{
    if (!(f > 0.0f)) return (u16)0;
    if (f > 65535.0f) return (u16)65535;
    return (u16)f;
}

static inline void OSf32tos16(f32 *f, s16 *out) { *out = OSf32tos16_impl(*f); }
static inline void OSf32tou8(f32 *f, u8 *out)   { *out = OSf32tou8_impl(*f); }
static inline void OSf32tos8(f32 *f, s8 *out)   { *out = OSf32tos8_impl(*f); }
static inline void OSf32tou16(f32 *f, u16 *out) { *out = OSf32tou16_impl(*f); }

static inline void OSs8tof32(const s8 *in, float *out)   { *out = (float)(*in); }
static inline void OSs16tof32(const s16 *in, float *out) { *out = (float)(*in); }
static inline void OSu8tof32(const u8 *in, float *out)   { *out = (float)(*in); }
static inline void OSu16tof32(const u16 *in, float *out) { *out = (float)(*in); }

/* ---------------------------------------------------------------------
 * 2. dolphin/gx/GXDispList.h: GXFastCallDisplayList pokes the write-gather
 * pipe at 0xCC008000. It runs the same display list as GXCallDisplayList
 * (game/hsfdraw.c uses it for faces sharing the previous material), so it
 * must forward, not no-op, or most mesh faces vanish.
 * --------------------------------------------------------------------- */
#define _DOLPHIN_GXDISPLIST

/* Display-list recording hooks: aurora_bridge.c must not emit learned-size
 * GXSetArray rebinds while the game records a list, or they land in the
 * game's buffer. */
void mp6_GXBeginDisplayList(void* list, u32 size);
u32 mp6_GXEndDisplayList(void);
#define GXBeginDisplayList mp6_GXBeginDisplayList
#define GXEndDisplayList mp6_GXEndDisplayList

/* Draw-count hook (MP6_SKIP_DRAWS bisect); the bridge calls the real
 * function. Placed before GXFastCallDisplayList so its forward is counted
 * too. */
void mp6_GXCallDisplayList(const void* list, u32 nbytes);
#define GXCallDisplayList mp6_GXCallDisplayList

/* Android: rumble is deferred to VIWaitForRetrace. Game code calls it from
 * coroutine stacks, and SDL's vibrator JNI upcall from there trips ART's
 * stack check (no JNI from coroutine stacks). */
#ifdef __ANDROID__
void mp6_PADControlMotor(s32 chan, u32 cmd);
#define PADControlMotor mp6_PADControlMotor
#endif

/* The SDK's CARDInit is (void); Aurora's takes the game and maker codes.
 * src/os/card_native.c supplies them. Unconditional so game objects stay
 * identical across builds. */
void mp6_CARDInit(void);
#define CARDInit mp6_CARDInit

/* Retain only the copy, overlay and material hooks needed for rendering.
 * Direct SDK calls bypass all frame-logging wrappers in the player. */
#define GXSetZMode             mp6_fs_GXSetZMode
#define GXCopyTex              mp6_fs_GXCopyTex
#define GXLoadTexMtxImm        mp6_fs_GXLoadTexMtxImm
#define GXSetTexCoordGen2      mp6_fs_GXSetTexCoordGen2

void mp6_shim_log(const char *family, const char *name); /* see mp6_shim_log.h */

static inline void GXFastCallDisplayList(void *list, u32 size)
{
    GXCallDisplayList(list, size);
}

/* ---------------------------------------------------------------------
 * 3. GXSetArray: the decomp calls it with 3 arguments; Aurora's has 5 (it
 * needs a byte size). Two same-named definitions can't link and the linker
 * has no --wrap, so decomp calls become mp6_GXSetArray3, defined by
 * aurora_bridge.c (which calls Aurora's by name) and by the headless shims.
 * --------------------------------------------------------------------- */
#define GXSetArray mp6_GXSetArray3

/* ---------------------------------------------------------------------
 * 4. GXBegin/GXEnd: renamed so aurora_bridge.c can check open/close balance
 * and log the caller of an unbalanced pair before forwarding.
 * --------------------------------------------------------------------- */
#define GXBegin mp6_GXBegin
#define GXEnd mp6_GXEnd

/* Unlocked FPS identity tap: aurora_bridge.c records the matrix's (camera,
 * model, ordinal) for frame_interp.c, then calls Aurora. */
#define GXLoadPosMtxImm mp6_GXLoadPosMtxImm

#ifdef __cplusplus
}
#endif

/* Names the port uses that the decomp no longer carries. */
#include "mp6_decomp_names.h"
#include "mp6_decomp_compat.h"

#endif /* MP6_DOLPHIN_COMPAT_H */
