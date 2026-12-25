#include "mp6_rel_state.h"
#define MP6_STATE_M611DLL_RANDOM_MOTION_BSS(X)
#define MP6_STATE_M611DLL_RANDOM_MOTION_DATA(X) \
    X(introDelay) \
    X(startDelay) \
    X(finishDelay)
MP6_REL_RESET_DEFINE(mp6_state_m611DLL_random_motion_reset, MP6_STATE_M611DLL_RANDOM_MOTION_BSS, MP6_STATE_M611DLL_RANDOM_MOTION_DATA)
void mp6_state_m611DLL_random_motion_construct() {
    MP6_REL_OBJECT_CONSTRUCT(lbl_1_bss_18)
}
void mp6_state_m611DLL_random_motion_destroy() {
    MP6_REL_OBJECT_DESTROY(lbl_1_bss_18)
}
