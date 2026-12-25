#include "mp6_rel_state.h"
#define MP6_STATE_M677DLL_BOARD_VIEW_BSS(X)
#define MP6_STATE_M677DLL_BOARD_VIEW_DATA(X) \
    X(twoSeconds) \
    X(threeAndHalfSecondsA) \
    X(threeAndHalfSecondsB)
MP6_REL_RESET_DEFINE(mp6_state_m677DLL_board_view_reset, MP6_STATE_M677DLL_BOARD_VIEW_BSS, MP6_STATE_M677DLL_BOARD_VIEW_DATA)
void mp6_state_m677DLL_board_view_construct() {
}
void mp6_state_m677DLL_board_view_destroy() {
}
