#include "mp6_rel_state.h"
#define MP6_STATE_M681DLL_GAME_CONTROLLER_BSS(X)
#define MP6_STATE_M681DLL_GAME_CONTROLLER_DATA(X) \
    X(timeLimit) \
    X(gravity)
MP6_REL_RESET_DEFINE(mp6_state_m681DLL_game_controller_reset, MP6_STATE_M681DLL_GAME_CONTROLLER_BSS, MP6_STATE_M681DLL_GAME_CONTROLLER_DATA)
void mp6_state_m681DLL_game_controller_construct() {
}
void mp6_state_m681DLL_game_controller_destroy() {
}
