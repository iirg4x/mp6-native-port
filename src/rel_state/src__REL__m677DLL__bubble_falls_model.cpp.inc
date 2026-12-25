#include "mp6_rel_state.h"
#define MP6_STATE_M677DLL_BUBBLE_FALLS_MODEL_BSS(X)
#define MP6_STATE_M677DLL_BUBBLE_FALLS_MODEL_DATA(X) \
    X(shadowFadeHeight) \
    X(bubbleLightRangePerScale)
MP6_REL_RESET_DEFINE(mp6_state_m677DLL_bubble_falls_model_reset, MP6_STATE_M677DLL_BUBBLE_FALLS_MODEL_BSS, MP6_STATE_M677DLL_BUBBLE_FALLS_MODEL_DATA)
void mp6_state_m677DLL_bubble_falls_model_construct() {
}
void mp6_state_m677DLL_bubble_falls_model_destroy() {
}
