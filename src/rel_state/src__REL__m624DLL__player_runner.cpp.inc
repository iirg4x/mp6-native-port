#include "mp6_rel_state.h"
#define MP6_STATE_M624DLL_PLAYER_RUNNER_BSS(X)
#define MP6_STATE_M624DLL_PLAYER_RUNNER_DATA(X) \
    X(timeLimit) \
    X(gravity) \
    X(introDelay) \
    X(startDelay) \
    X(finishDelay)
MP6_REL_RESET_DEFINE(mp6_state_m624DLL_player_runner_reset, MP6_STATE_M624DLL_PLAYER_RUNNER_BSS, MP6_STATE_M624DLL_PLAYER_RUNNER_DATA)
void mp6_state_m624DLL_player_runner_construct() {
}
void mp6_state_m624DLL_player_runner_destroy() {
}
