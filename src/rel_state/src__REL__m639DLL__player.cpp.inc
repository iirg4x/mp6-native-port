#include "mp6_rel_state.h"
#define MP6_STATE_M639DLL_PLAYER_BSS(X)
#define MP6_STATE_M639DLL_PLAYER_DATA(X) \
    X(timeLimit) \
    X(closingTime) \
    X(gravity) \
    X(twoSeconds) \
    X(threeAndHalfSecondsA) \
    X(threeAndHalfSecondsB)
MP6_REL_RESET_DEFINE(mp6_state_m639DLL_player_reset, MP6_STATE_M639DLL_PLAYER_BSS, MP6_STATE_M639DLL_PLAYER_DATA)
void mp6_state_m639DLL_player_construct() {
}
void mp6_state_m639DLL_player_destroy() {
}
