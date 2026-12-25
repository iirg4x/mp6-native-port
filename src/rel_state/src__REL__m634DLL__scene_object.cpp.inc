#include "mp6_rel_state.h"
#define MP6_STATE_M634DLL_SCENE_OBJECT_BSS(X)
#define MP6_STATE_M634DLL_SCENE_OBJECT_DATA(X) \
    X(lbl_1_bss_50) \
    X(lbl_1_bss_54) \
    X(lbl_1_bss_58)
MP6_REL_RESET_DEFINE(mp6_state_m634DLL_scene_object_reset, MP6_STATE_M634DLL_SCENE_OBJECT_BSS, MP6_STATE_M634DLL_SCENE_OBJECT_DATA)
void mp6_state_m634DLL_scene_object_construct() {
}
void mp6_state_m634DLL_scene_object_destroy() {
}
