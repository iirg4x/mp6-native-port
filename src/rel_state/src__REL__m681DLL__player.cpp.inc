#include "mp6_rel_state.h"
#define MP6_STATE_M681DLL_PLAYER_BSS(X) \
    X(lbl_1_bss_AC)
#define MP6_STATE_M681DLL_PLAYER_DATA(X) \
    X(timeLimit) \
    X(gravity) \
    X(twoSeconds) \
    X(threeAndHalfSecondsA) \
    X(threeAndHalfSecondsB)
MP6_REL_RESET_DEFINE(mp6_state_m681DLL_player_reset, MP6_STATE_M681DLL_PLAYER_BSS, MP6_STATE_M681DLL_PLAYER_DATA)
void mp6_state_m681DLL_player_construct() {
}
void mp6_state_m681DLL_player_destroy() {
}
