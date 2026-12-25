#include "mp6_rel_state.h"
#define MP6_STATE_M671DLL_ANIMATION_OWNER_BSS(X)
#define MP6_STATE_M671DLL_ANIMATION_OWNER_DATA(X) \
    X(gravityAcceleration) \
    X(gravity) \
    X(lbl_1_data_19C) \
    X(lbl_1_data_1A0) \
    X(lbl_1_data_1A4) \
    X(lbl_1_data_1A8) \
    X(lbl_1_data_1AC) \
    X(lbl_1_bss_34) \
    X(lbl_1_data_1B0)
MP6_REL_RESET_DEFINE(mp6_state_m671DLL_animation_owner_reset, MP6_STATE_M671DLL_ANIMATION_OWNER_BSS, MP6_STATE_M671DLL_ANIMATION_OWNER_DATA)
void mp6_state_m671DLL_animation_owner_construct() {
}
void mp6_state_m671DLL_animation_owner_destroy() {
}
