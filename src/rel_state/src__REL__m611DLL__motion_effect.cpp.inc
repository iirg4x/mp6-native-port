#include "mp6_rel_state.h"
#define MP6_STATE_M611DLL_MOTION_EFFECT_BSS(X)
#define MP6_STATE_M611DLL_MOTION_EFFECT_DATA(X) \
    X(introDelay) \
    X(startDelay) \
    X(finishDelay)
MP6_REL_RESET_DEFINE(mp6_state_m611DLL_motion_effect_reset, MP6_STATE_M611DLL_MOTION_EFFECT_BSS, MP6_STATE_M611DLL_MOTION_EFFECT_DATA)
void mp6_state_m611DLL_motion_effect_construct() {
    MP6_REL_OBJECT_CONSTRUCT(lbl_1_bss_78)
}
void mp6_state_m611DLL_motion_effect_destroy() {
    MP6_REL_OBJECT_DESTROY(lbl_1_bss_78)
}
