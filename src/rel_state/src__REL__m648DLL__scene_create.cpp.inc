#include "mp6_rel_state.h"
#define MP6_STATE_M648DLL_SCENE_CREATE_BSS(X)
#define MP6_STATE_M648DLL_SCENE_CREATE_DATA(X) \
    X(introDelay) \
    X(startDelay) \
    X(finishDelay)
MP6_REL_RESET_DEFINE(mp6_state_m648DLL_scene_create_reset, MP6_STATE_M648DLL_SCENE_CREATE_BSS, MP6_STATE_M648DLL_SCENE_CREATE_DATA)
void mp6_state_m648DLL_scene_create_construct() {
}
void mp6_state_m648DLL_scene_create_destroy() {
}
