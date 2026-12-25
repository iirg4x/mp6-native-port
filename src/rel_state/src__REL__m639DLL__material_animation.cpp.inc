#include "mp6_rel_state.h"
#define MP6_STATE_M639DLL_MATERIAL_ANIMATION_BSS(X)
#define MP6_STATE_M639DLL_MATERIAL_ANIMATION_DATA(X) \
    X(timeLimit) \
    X(closingTime) \
    X(gravity)
MP6_REL_RESET_DEFINE(mp6_state_m639DLL_material_animation_reset, MP6_STATE_M639DLL_MATERIAL_ANIMATION_BSS, MP6_STATE_M639DLL_MATERIAL_ANIMATION_DATA)
void mp6_state_m639DLL_material_animation_construct() {
}
void mp6_state_m639DLL_material_animation_destroy() {
}
