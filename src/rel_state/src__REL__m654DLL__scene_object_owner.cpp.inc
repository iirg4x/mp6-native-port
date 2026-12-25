#include "mp6_rel_state.h"
#define MP6_STATE_M654DLL_SCENE_OBJECT_OWNER_BSS(X)
#define MP6_STATE_M654DLL_SCENE_OBJECT_OWNER_DATA(X) \
    X(introDelay) \
    X(startDelay) \
    X(finishDelay) \
    X(lbl_1_bss_1C) \
    X(lbl_1_bss_20)
MP6_REL_RESET_DEFINE(mp6_state_m654DLL_scene_object_owner_reset, MP6_STATE_M654DLL_SCENE_OBJECT_OWNER_BSS, MP6_STATE_M654DLL_SCENE_OBJECT_OWNER_DATA)
void mp6_state_m654DLL_scene_object_owner_construct() {
}
void mp6_state_m654DLL_scene_object_owner_destroy() {
}
