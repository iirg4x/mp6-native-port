#include "mp6_rel_state.h"
#define MP6_STATE_M623DLL_SCENE_MODELS_BSS(X) \
    X(lbl_1_bss_90) \
    X(lbl_1_bss_94) \
    X(lbl_1_bss_98) \
    X(lbl_1_bss_298)
#define MP6_STATE_M623DLL_SCENE_MODELS_DATA(X) \
    X(lbl_1_data_A4)
MP6_REL_RESET_DEFINE(mp6_state_m623DLL_scene_models_reset, MP6_STATE_M623DLL_SCENE_MODELS_BSS, MP6_STATE_M623DLL_SCENE_MODELS_DATA)
void mp6_state_m623DLL_scene_models_construct() {
}
void mp6_state_m623DLL_scene_models_destroy() {
}
