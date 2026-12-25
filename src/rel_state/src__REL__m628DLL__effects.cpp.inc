#include "mp6_rel_state.h"
#define MP6_STATE_M628DLL_EFFECTS_BSS(X)
#define MP6_STATE_M628DLL_EFFECTS_DATA(X) \
    X(gravityAcceleration) \
    X(gravityPerFrame) \
    X(lbl_1_data_46C)
MP6_REL_RESET_DEFINE(mp6_state_m628DLL_effects_reset, MP6_STATE_M628DLL_EFFECTS_BSS, MP6_STATE_M628DLL_EFFECTS_DATA)
void mp6_state_m628DLL_effects_construct() {
}
void mp6_state_m628DLL_effects_destroy() {
}
