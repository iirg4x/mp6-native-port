#include "mp6_rel_state.h"
#define MP6_STATE_M681DLL_BOARD_SETUP_BSS(X)
#define MP6_STATE_M681DLL_BOARD_SETUP_DATA(X) \
    X(timeLimit) \
    X(gravity)
MP6_REL_RESET_DEFINE(mp6_state_m681DLL_board_setup_reset, MP6_STATE_M681DLL_BOARD_SETUP_BSS, MP6_STATE_M681DLL_BOARD_SETUP_DATA)
void mp6_state_m681DLL_board_setup_construct() {
}
void mp6_state_m681DLL_board_setup_destroy() {
}
