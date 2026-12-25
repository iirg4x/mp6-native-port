#include "mp6_rel_state.h"
#define MP6_STATE_M623DLL_PLAYER_STATE_BSS(X)
#define MP6_STATE_M623DLL_PLAYER_STATE_DATA(X) \
    X(twoSeconds) \
    X(threeAndHalfSecondsA) \
    X(threeAndHalfSecondsB)
MP6_REL_RESET_DEFINE(mp6_state_m623DLL_player_state_reset, MP6_STATE_M623DLL_PLAYER_STATE_BSS, MP6_STATE_M623DLL_PLAYER_STATE_DATA)
void mp6_state_m623DLL_player_state_construct() {
}
void mp6_state_m623DLL_player_state_destroy() {
}
