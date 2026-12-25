#include "mp6_rel_state.h"
#define MP6_STATE_M652DLL_MAN_MAP_BSS(X)
#define MP6_STATE_M652DLL_MAN_MAP_DATA(X) \
    X(gameDuration) \
    X(timeLimit) \
    X(gravity) \
    X(lbl_1_data_2B8) \
    X(lbl_1_data_2C0) \
    X(lbl_1_data_2C8) \
    X(lbl_1_data_2D0) \
    X(lbl_1_data_2D8) \
    X(lbl_1_data_2E0) \
    X(lbl_1_data_2E8) \
    X(lbl_1_data_2F0) \
    X(lbl_1_data_2F8) \
    X(lbl_1_data_300) \
    X(lbl_1_data_308) \
    X(lbl_1_data_310) \
    X(lbl_1_data_33C) \
    X(lbl_1_data_344) \
    X(lbl_1_data_34C) \
    X(lbl_1_data_354) \
    X(lbl_1_data_35C) \
    X(lbl_1_data_364) \
    X(lbl_1_data_36C) \
    X(lbl_1_data_374) \
    X(lbl_1_data_37C) \
    X(lbl_1_data_384) \
    X(lbl_1_data_38C) \
    X(lbl_1_data_394) \
    X(lbl_1_data_3C0)
MP6_REL_RESET_DEFINE(mp6_state_m652DLL_man_map_reset, MP6_STATE_M652DLL_MAN_MAP_BSS, MP6_STATE_M652DLL_MAN_MAP_DATA)
void mp6_state_m652DLL_man_map_construct() {
}
void mp6_state_m652DLL_man_map_destroy() {
}
