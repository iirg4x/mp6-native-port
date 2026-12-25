#include "mp6_rel_state.h"
#define MP6_STATE_M639DLL_GAME_MASTER_BSS(X)
#define MP6_STATE_M639DLL_GAME_MASTER_DATA(X) \
    X(twoSeconds) \
    X(threeAndHalfSecondsA) \
    X(threeAndHalfSecondsB) \
    X(timeLimit) \
    X(closingTime) \
    X(gravity)
MP6_REL_RESET_DEFINE(mp6_state_m639DLL_game_master_reset, MP6_STATE_M639DLL_GAME_MASTER_BSS, MP6_STATE_M639DLL_GAME_MASTER_DATA)
void mp6_state_m639DLL_game_master_construct() {
}
void mp6_state_m639DLL_game_master_destroy() {
}
