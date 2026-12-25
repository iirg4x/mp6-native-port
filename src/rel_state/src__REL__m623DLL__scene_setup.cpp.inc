#include "mp6_rel_state.h"
#define MP6_STATE_M623DLL_SCENE_SETUP_BSS(X) \
    X(lbl_1_bss_24) \
    X(lbl_1_bss_28) \
    X(lbl_1_bss_2C) \
    X(lbl_1_bss_38) \
    X(lbl_1_bss_3C) \
    X(lbl_1_bss_40) \
    X(lbl_1_bss_44) \
    X(lbl_1_bss_48) \
    X(lbl_1_bss_4C) \
    X(lbl_1_bss_50) \
    X(lbl_1_bss_60)
#define MP6_STATE_M623DLL_SCENE_SETUP_DATA(X) \
    X(twoSeconds) \
    X(threeAndHalfSecondsA) \
    X(threeAndHalfSecondsB)
MP6_REL_RESET_DEFINE(mp6_state_m623DLL_scene_setup_reset, MP6_STATE_M623DLL_SCENE_SETUP_BSS, MP6_STATE_M623DLL_SCENE_SETUP_DATA)
void mp6_state_m623DLL_scene_setup_construct() {
}
void mp6_state_m623DLL_scene_setup_destroy() {
}
