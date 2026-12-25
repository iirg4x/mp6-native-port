#include "mp6_rel_state.h"
#define MP6_STATE_M634DLL_SCENE_SETUP_BSS(X)
#define MP6_STATE_M634DLL_SCENE_SETUP_DATA(X) \
    X(lbl_1_bss_68) \
    X(lbl_1_bss_6C) \
    X(lbl_1_bss_70)
MP6_REL_RESET_DEFINE(mp6_state_m634DLL_scene_setup_reset, MP6_STATE_M634DLL_SCENE_SETUP_BSS, MP6_STATE_M634DLL_SCENE_SETUP_DATA)
void mp6_state_m634DLL_scene_setup_construct() {
}
void mp6_state_m634DLL_scene_setup_destroy() {
}
