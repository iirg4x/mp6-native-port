#include "mp6_rel_state.h"
#define MP6_STATE_M628DLL_SCENE_INCLUDES_BSS(X)
#define MP6_STATE_M628DLL_SCENE_INCLUDES_DATA(X) \
    X(twoSeconds) \
    X(threeAndHalfSecondsA) \
    X(threeAndHalfSecondsB)
MP6_REL_RESET_DEFINE(mp6_state_m628DLL_scene_includes_reset, MP6_STATE_M628DLL_SCENE_INCLUDES_BSS, MP6_STATE_M628DLL_SCENE_INCLUDES_DATA)
void mp6_state_m628DLL_scene_includes_construct() {
}
void mp6_state_m628DLL_scene_includes_destroy() {
}
