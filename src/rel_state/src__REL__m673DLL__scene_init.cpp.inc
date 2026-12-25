#include "mp6_rel_state.h"
#define MP6_STATE_M673DLL_SCENE_INIT_BSS(X)
#define MP6_STATE_M673DLL_SCENE_INIT_DATA(X) \
    X(introDelay) \
    X(startDelay) \
    X(finishDelay)
MP6_REL_RESET_DEFINE(mp6_state_m673DLL_scene_init_reset, MP6_STATE_M673DLL_SCENE_INIT_BSS, MP6_STATE_M673DLL_SCENE_INIT_DATA)
void mp6_state_m673DLL_scene_init_construct() {
}
void mp6_state_m673DLL_scene_init_destroy() {
}
