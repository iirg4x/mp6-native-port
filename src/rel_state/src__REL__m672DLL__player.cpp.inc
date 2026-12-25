#include "mp6_rel_state.h"
#define MP6_STATE_M672DLL_PLAYER_BSS(X)
#define MP6_STATE_M672DLL_PLAYER_DATA(X) \
    X(introDelay) \
    X(startDelay) \
    X(finishDelay) \
    X(gravityAcceleration) \
    X(gravityPerFrame) \
    X(lbl_1_data_4B4)
MP6_REL_RESET_DEFINE(mp6_state_m672DLL_player_reset, MP6_STATE_M672DLL_PLAYER_BSS, MP6_STATE_M672DLL_PLAYER_DATA)
void mp6_state_m672DLL_player_construct() {
}
void mp6_state_m672DLL_player_destroy() {
}
