#include "mp6_rel_state.h"
#define MP6_STATE_M622DLL_SCENE_BSS(X) \
    X(lbl_1_bss_AC) \
    X(lbl_1_bss_B0) \
    X(lbl_1_bss_B2) \
    X(lbl_1_bss_B4)
#define MP6_STATE_M622DLL_SCENE_DATA(X) \
    X(introDelay) \
    X(startDelay) \
    X(finishDelay) \
    X(lbl_1_data_BC)
MP6_REL_RESET_DEFINE(mp6_state_m622DLL_scene_reset, MP6_STATE_M622DLL_SCENE_BSS, MP6_STATE_M622DLL_SCENE_DATA)
void mp6_state_m622DLL_scene_construct() {
    MP6_REL_OBJECT_CONSTRUCT(lbl_1_bss_40)
    MP6_REL_OBJECT_CONSTRUCT(lbl_1_bss_54)
    MP6_REL_OBJECT_CONSTRUCT(lbl_1_bss_68)
    MP6_REL_OBJECT_CONSTRUCT(lbl_1_bss_7C)
    MP6_REL_OBJECT_CONSTRUCT(lbl_1_bss_90)
    MP6_REL_OBJECT_CONSTRUCT(lbl_1_bss_A4)
}
void mp6_state_m622DLL_scene_destroy() {
    MP6_REL_OBJECT_DESTROY(lbl_1_bss_A4)
    MP6_REL_OBJECT_DESTROY(lbl_1_bss_90)
    MP6_REL_OBJECT_DESTROY(lbl_1_bss_7C)
    MP6_REL_OBJECT_DESTROY(lbl_1_bss_68)
    MP6_REL_OBJECT_DESTROY(lbl_1_bss_54)
    MP6_REL_OBJECT_DESTROY(lbl_1_bss_40)
}
