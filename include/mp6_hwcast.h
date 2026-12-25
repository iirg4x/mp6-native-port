/* Hardware-faithful float -> int conversion.
 *
 * Recovered code converts unbounded floats and clamps afterwards, e.g. the
 * board's audio pan (board/audio.c mbAudFXPosPanGet): a subject on the camera
 * plane makes Hu3D3Dto2D return +-inf or NaN, and the cast traps (zig keeps
 * clang's float-cast-overflow check on) before the clamp runs.
 *
 * On Gekko a cast is fctiwz, which saturates: > 2^31-1 -> 0x7FFFFFFF, < -2^31
 * or NaN -> 0x80000000, otherwise truncate. mp6_fctiwz_s32 reproduces that and
 * can't change an in-range conversion. Disabling the sanitizer (as for
 * board/math.c, whose result is masked) doesn't work here: x86's cvttss2si
 * gives 0x80000000 for +inf too (full left instead of right), and aarch64's
 * fcvtzs gives 0 for NaN, so the platforms would disagree.
 *
 * Casts to narrower types are fctiwz plus ordinary integer narrowing on
 * hardware (0x7FFFFFFF -> s16 is -1), so those sites wrap only the float
 * expression. dolphin_compat.h's OSf32tos16/OSf32tou8 clamp instead, because
 * they model psq_st. stdint-only so tools/fctiwz_selftest.c tests this code. */
#ifndef MP6_HWCAST_H
#define MP6_HWCAST_H

#include <stdint.h>
#include "mp6_build.h"

#ifdef __cplusplus
extern "C" {
#endif


/* fctiwz for float -> s32. The high guard is >= 2^31 (2^31-1 isn't a float).
 * The low guard is an ordered >= -2^31, false for NaN and below -2^31 (both
 * map to 0x80000000) while -2^31 itself stays an ordinary conversion. */
static inline int32_t mp6_fctiwz_s32(float value, const char *site)
{
    if (value >= 2147483648.0f) {
        (void)site;
        return INT32_MAX;
    }
    if (value >= -2147483648.0f) {
        return (int32_t)value;
    }
    return INT32_MIN;
}

#define MP6_FCTIWZ_S32(expr) mp6_fctiwz_s32((expr), (const char *)0)

#ifdef __cplusplus
}
#endif

#endif /* MP6_HWCAST_H */
