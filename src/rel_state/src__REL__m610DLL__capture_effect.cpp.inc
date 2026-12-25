#include "mp6_rel_state.h"
#define MP6_STATE_M610DLL_CAPTURE_EFFECT_BSS(X)
#define MP6_STATE_M610DLL_CAPTURE_EFFECT_DATA(X) \
    X(lbl_1_data_0) \
    X(lbl_1_data_18)
MP6_REL_RESET_DEFINE(mp6_state_m610DLL_capture_effect_reset, MP6_STATE_M610DLL_CAPTURE_EFFECT_BSS, MP6_STATE_M610DLL_CAPTURE_EFFECT_DATA)
void mp6_state_m610DLL_capture_effect_construct() {
}
void mp6_state_m610DLL_capture_effect_destroy() {
}
