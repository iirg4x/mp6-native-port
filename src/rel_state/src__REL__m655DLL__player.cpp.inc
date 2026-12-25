#include "mp6_rel_state.h"
#define MP6_STATE_M655DLL_PLAYER_BSS(X) \
    X(lbl_1_bss_CC) \
    X(lbl_1_bss_D0) \
    X(lbl_1_bss_D4)
#define MP6_STATE_M655DLL_PLAYER_DATA(X) \
    X(timeLimit) \
    X(twoSeconds) \
    X(threeAndHalfSecondsA) \
    X(threeAndHalfSecondsB) \
    X(lbl_1_data_458) \
    X(lbl_1_data_470)
MP6_REL_RESET_DEFINE(mp6_state_m655DLL_player_reset, MP6_STATE_M655DLL_PLAYER_BSS, MP6_STATE_M655DLL_PLAYER_DATA)
void mp6_state_m655DLL_player_construct() {
    MP6_REL_OBJECT_CONSTRUCT(sm_players)
}
void mp6_state_m655DLL_player_destroy() {
    MP6_REL_OBJECT_DESTROY(sm_players)
}
