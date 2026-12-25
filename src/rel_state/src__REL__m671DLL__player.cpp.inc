#include "mp6_rel_state.h"
#define MP6_STATE_M671DLL_PLAYER_BSS(X)
#define MP6_STATE_M671DLL_PLAYER_DATA(X) \
    X(introDelay) \
    X(startDelay) \
    X(finishDelay) \
    X(motions)
MP6_REL_RESET_DEFINE(mp6_state_m671DLL_player_reset, MP6_STATE_M671DLL_PLAYER_BSS, MP6_STATE_M671DLL_PLAYER_DATA)
void mp6_state_m671DLL_player_construct() {
}
void mp6_state_m671DLL_player_destroy() {
}
