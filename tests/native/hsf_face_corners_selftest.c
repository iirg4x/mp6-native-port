/* Exercise the same preflight and corner repair used in the player. */
#include <stdint.h>
#include "hsf_validate_internal.h"

typedef int16_t s16;
typedef int32_t s32;
typedef struct { s16 vertex, normal, color, st; } HSF_FACE_INDEX;
typedef struct {
    unsigned tag;
} LoadCtx;

/* __MP6_CORNER_HELPERS__ */

int main(void)
{
    MP6HsfPreflightCtx preflight = {0};
    LoadCtx load = {0};
    const uint8_t raw[] = {0, 2, 0, 1, 255, 255, 255, 255};
    /* The original two-vertex marker names index 2. An absent vertex or
     * normal buffer is still fatal, even with telemetry disabled. */
    if (mp6_hsf_v_face_index(&preflight, raw, 0, 2, 0, 0, 7, 0) ||
        mp6_hsf_v_face_index(&preflight, raw, 2, 0, 0, 0, 7, 0) ||
        !mp6_hsf_v_face_index(&preflight, raw, 2, 2, 0, 0, 7, 0)) return 1;
    HSF_FACE_INDEX marker = {2, 1, -1, -1};
    SanitizeFaceIndexSet(&marker, 2, 2, 0, 0, &load);
    if (marker.vertex != 1 || marker.normal != 1 || marker.color != -1 || marker.st != -1) return 2;
    HSF_FACE_INDEX limits = {INT16_MIN, INT16_MAX, -2, INT16_MAX};
    SanitizeFaceIndexSet(&limits, 2, 3, 0, 4, &load);
    if (limits.vertex != 0 || limits.normal != 2 || limits.color != -1 || limits.st != 3) return 3;
    SanitizeFaceIndexSet(&limits, 2, 3, 0, 4, &load);
    if (limits.vertex != 0 || limits.normal != 2 || limits.color != -1 || limits.st != 3) return 4;
    /* Include the -1 optional-channel sentinel, every signed input and
     * buffers spanning the entire representable index range. */
    const int lengths[] = {0, 1, 2, 3, 64, 255, 256, 32767, 32768};
    for (unsigned i = 0; i < sizeof(lengths) / sizeof(lengths[0]); ++i) {
        for (int lo = -1; lo <= 0; ++lo) {
            const int hi = lengths[i] > 0 ? lengths[i] - 1 : lo;
            for (int v = INT16_MIN; v <= INT16_MAX; ++v) {
                const int expected = v < lo ? lo : (v > hi ? hi : v);
                if (ClampFaceCornerIdx((s16)v, lengths[i], (s16)lo, &load) != expected)
                    return 6;
            }
        }
    }
    return 0;
}
