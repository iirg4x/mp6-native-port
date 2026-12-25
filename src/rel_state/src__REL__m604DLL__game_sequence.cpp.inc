#include "mp6_rel_state.h"
#define MP6_STATE_M604DLL_GAME_SEQUENCE_BSS(X)
#define MP6_STATE_M604DLL_GAME_SEQUENCE_DATA(X) \
    X(introDelay) \
    X(startDelay) \
    X(finishDelay) \
    X(playerSetHead) \
    X(nokoSetHead)
MP6_REL_RESET_DEFINE(mp6_state_m604DLL_game_sequence_reset, MP6_STATE_M604DLL_GAME_SEQUENCE_BSS, MP6_STATE_M604DLL_GAME_SEQUENCE_DATA)
void mp6_state_m604DLL_game_sequence_construct() {
}
void mp6_state_m604DLL_game_sequence_destroy() {
}
