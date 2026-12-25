#include "mp6_rel_state.h"
#define MP6_STATE_M652DLL_GAME_OWNER_BSS(X)
#define MP6_STATE_M652DLL_GAME_OWNER_DATA(X) \
    X(introDelay) \
    X(startDelay) \
    X(finishDelay) \
    X(gameDuration) \
    X(timeLimit) \
    X(gravity)
MP6_REL_RESET_DEFINE(mp6_state_m652DLL_game_owner_reset, MP6_STATE_M652DLL_GAME_OWNER_BSS, MP6_STATE_M652DLL_GAME_OWNER_DATA)
void mp6_state_m652DLL_game_owner_construct() {
}
void mp6_state_m652DLL_game_owner_destroy() {
}
