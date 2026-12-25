#include "mp6_rel_state.h"
#define MP6_STATE_M628DLL_SCENE_THREAD_BSS(X)
#define MP6_STATE_M628DLL_SCENE_THREAD_DATA(X) \
    X(twoSeconds) \
    X(threeAndHalfSecondsA) \
    X(threeAndHalfSecondsB)
MP6_REL_RESET_DEFINE(mp6_state_m628DLL_scene_thread_reset, MP6_STATE_M628DLL_SCENE_THREAD_BSS, MP6_STATE_M628DLL_SCENE_THREAD_DATA)
void mp6_state_m628DLL_scene_thread_construct() {
}
void mp6_state_m628DLL_scene_thread_destroy() {
}
