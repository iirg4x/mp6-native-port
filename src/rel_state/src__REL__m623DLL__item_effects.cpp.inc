#include "mp6_rel_state.h"
#define MP6_STATE_M623DLL_ITEM_EFFECTS_BSS(X)
#define MP6_STATE_M623DLL_ITEM_EFFECTS_DATA(X) \
    X(twoSeconds) \
    X(threeAndHalfSecondsA) \
    X(threeAndHalfSecondsB) \
    X(lbl_1_data_2A8) \
    X(lbl_1_data_3B8) \
    X(lbl_1_data_490) \
    X(lbl_1_bss_4DC)
MP6_REL_RESET_DEFINE(mp6_state_m623DLL_item_effects_reset, MP6_STATE_M623DLL_ITEM_EFFECTS_BSS, MP6_STATE_M623DLL_ITEM_EFFECTS_DATA)
void mp6_state_m623DLL_item_effects_construct() {
}
void mp6_state_m623DLL_item_effects_destroy() {
}
