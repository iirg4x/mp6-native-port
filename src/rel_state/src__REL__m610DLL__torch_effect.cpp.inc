#include "mp6_rel_state.h"
#define MP6_STATE_M610DLL_TORCH_EFFECT_BSS(X)
#define MP6_STATE_M610DLL_TORCH_EFFECT_DATA(X) \
    X(gravityAcceleration) \
    X(gravityPerFrame)
MP6_REL_RESET_DEFINE(mp6_state_m610DLL_torch_effect_reset, MP6_STATE_M610DLL_TORCH_EFFECT_BSS, MP6_STATE_M610DLL_TORCH_EFFECT_DATA)
void mp6_state_m610DLL_torch_effect_construct() {
}
void mp6_state_m610DLL_torch_effect_destroy() {
}
