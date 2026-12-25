#include "mp6_rel_state.h"
#define MP6_STATE_M623DLL_SCENE_CAMERA_BSS(X) \
    X(lbl_1_bss_67C) \
    X(lbl_1_bss_680)
#define MP6_STATE_M623DLL_SCENE_CAMERA_DATA(X)
MP6_REL_RESET_DEFINE(mp6_state_m623DLL_scene_camera_reset, MP6_STATE_M623DLL_SCENE_CAMERA_BSS, MP6_STATE_M623DLL_SCENE_CAMERA_DATA)
void mp6_state_m623DLL_scene_camera_construct() {
}
void mp6_state_m623DLL_scene_camera_destroy() {
}
