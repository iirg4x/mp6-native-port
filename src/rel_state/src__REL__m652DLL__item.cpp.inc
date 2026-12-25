#include "mp6_rel_state.h"
#define MP6_STATE_M652DLL_ITEM_BSS(X)
#define MP6_STATE_M652DLL_ITEM_DATA(X) \
    X(gameDuration) \
    X(timeLimit) \
    X(gravity) \
    X(lbl_1_data_118)
MP6_REL_RESET_DEFINE(mp6_state_m652DLL_item_reset, MP6_STATE_M652DLL_ITEM_BSS, MP6_STATE_M652DLL_ITEM_DATA)
void mp6_state_m652DLL_item_construct() {
}
void mp6_state_m652DLL_item_destroy() {
}
