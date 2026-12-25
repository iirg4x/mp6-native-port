#include "mp6_rel_state.h"
#define MP6_STATE_M628DLL_ACT_PLAYER_BSS(X) \
    X(lbl_1_bss_10)
#define MP6_STATE_M628DLL_ACT_PLAYER_DATA(X) \
    X(twoSeconds) \
    X(threeAndHalfSecondsA) \
    X(threeAndHalfSecondsB) \
    X(gravityAcceleration) \
    X(gravityPerFrame)
MP6_REL_RESET_DEFINE(mp6_state_m628DLL_act_player_reset, MP6_STATE_M628DLL_ACT_PLAYER_BSS, MP6_STATE_M628DLL_ACT_PLAYER_DATA)
void mp6_state_m628DLL_act_player_construct() {
}
void mp6_state_m628DLL_act_player_destroy() {
}
