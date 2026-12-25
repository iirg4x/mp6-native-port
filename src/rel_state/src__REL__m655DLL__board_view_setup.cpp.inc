#include "mp6_rel_state.h"
#define MP6_STATE_M655DLL_BOARD_VIEW_SETUP_BSS(X)
#define MP6_STATE_M655DLL_BOARD_VIEW_SETUP_DATA(X) \
    X(twoSeconds) \
    X(threeAndHalfSecondsA) \
    X(threeAndHalfSecondsB)
MP6_REL_RESET_DEFINE(mp6_state_m655DLL_board_view_setup_reset, MP6_STATE_M655DLL_BOARD_VIEW_SETUP_BSS, MP6_STATE_M655DLL_BOARD_VIEW_SETUP_DATA)
void mp6_state_m655DLL_board_view_setup_construct() {
}
void mp6_state_m655DLL_board_view_setup_destroy() {
}
