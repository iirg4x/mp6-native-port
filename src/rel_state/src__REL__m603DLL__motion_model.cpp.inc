#include "mp6_rel_state.h"
#define MP6_STATE_M603DLL_MOTION_MODEL_BSS(X)
#define MP6_STATE_M603DLL_MOTION_MODEL_DATA(X) \
    X(introDelay) \
    X(startDelay) \
    X(finishDelay)
MP6_REL_RESET_DEFINE(mp6_state_m603DLL_motion_model_reset, MP6_STATE_M603DLL_MOTION_MODEL_BSS, MP6_STATE_M603DLL_MOTION_MODEL_DATA)
void mp6_state_m603DLL_motion_model_construct() {
    MP6_REL_OBJECT_CONSTRUCT(lbl_1_bss_A70)
}
void mp6_state_m603DLL_motion_model_destroy() {
    MP6_REL_OBJECT_DESTROY(lbl_1_bss_A70)
}
