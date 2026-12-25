#include "mp6_rel_state.h"
#define MP6_STATE_M605DLL_PLAYER_STATES_BSS(X)
#define MP6_STATE_M605DLL_PLAYER_STATES_DATA(X) \
    X(twoSeconds) \
    X(threeAndHalfSecondsA) \
    X(threeAndHalfSecondsB) \
    X(lbl_1_data_328)
MP6_REL_RESET_DEFINE(mp6_state_m605DLL_player_states_reset, MP6_STATE_M605DLL_PLAYER_STATES_BSS, MP6_STATE_M605DLL_PLAYER_STATES_DATA)
void mp6_state_m605DLL_player_states_construct() {
}
void mp6_state_m605DLL_player_states_destroy() {
}
