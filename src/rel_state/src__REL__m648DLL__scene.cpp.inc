#include "mp6_rel_state.h"
#define MP6_STATE_M648DLL_SCENE_BSS(X)
#define MP6_STATE_M648DLL_SCENE_DATA(X) \
    X(introDelay) \
    X(startDelay) \
    X(finishDelay)
MP6_REL_RESET_DEFINE(mp6_state_m648DLL_scene_reset, MP6_STATE_M648DLL_SCENE_BSS, MP6_STATE_M648DLL_SCENE_DATA)
void mp6_state_m648DLL_scene_construct() {
}
void mp6_state_m648DLL_scene_destroy() {
}
