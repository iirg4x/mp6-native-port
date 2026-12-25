#include "mp6_rel_state.h"
#define MP6_STATE_M610DLL_SCENE_OWNER_BSS(X) \
    X(lbl_1_bss_54) \
    X(lbl_1_bss_64) \
    X(lbl_1_bss_68)
#define MP6_STATE_M610DLL_SCENE_OWNER_DATA(X) \
    X(introDelay) \
    X(startDelay) \
    X(finishDelay) \
    X(lbl_1_data_418)
MP6_REL_RESET_DEFINE(mp6_state_m610DLL_scene_owner_reset, MP6_STATE_M610DLL_SCENE_OWNER_BSS, MP6_STATE_M610DLL_SCENE_OWNER_DATA)
void mp6_state_m610DLL_scene_owner_construct() {
}
void mp6_state_m610DLL_scene_owner_destroy() {
}
