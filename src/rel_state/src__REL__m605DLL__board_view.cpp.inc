#include "mp6_rel_state.h"
#define MP6_STATE_M605DLL_BOARD_VIEW_BSS(X) \
    X(lbl_1_bss_2C) \
    X(lbl_1_bss_30) \
    X(lbl_1_bss_34) \
    X(lbl_1_bss_38) \
    X(lbl_1_bss_3C) \
    X(lbl_1_bss_40)
#define MP6_STATE_M605DLL_BOARD_VIEW_DATA(X) \
    X(twoSeconds) \
    X(threeAndHalfSecondsA) \
    X(threeAndHalfSecondsB)
MP6_REL_RESET_DEFINE(mp6_state_m605DLL_board_view_reset, MP6_STATE_M605DLL_BOARD_VIEW_BSS, MP6_STATE_M605DLL_BOARD_VIEW_DATA)
void mp6_state_m605DLL_board_view_construct() {
}
void mp6_state_m605DLL_board_view_destroy() {
}
