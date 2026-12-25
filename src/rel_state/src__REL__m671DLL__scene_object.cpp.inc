#include "mp6_rel_state.h"
#define MP6_STATE_M671DLL_SCENE_OBJECT_BSS(X)
#define MP6_STATE_M671DLL_SCENE_OBJECT_DATA(X) \
    X(introDelay) \
    X(startDelay) \
    X(finishDelay) \
    X(elapsed)
MP6_REL_RESET_DEFINE(mp6_state_m671DLL_scene_object_reset, MP6_STATE_M671DLL_SCENE_OBJECT_BSS, MP6_STATE_M671DLL_SCENE_OBJECT_DATA)
void mp6_state_m671DLL_scene_object_construct() {
}
void mp6_state_m671DLL_scene_object_destroy() {
}
