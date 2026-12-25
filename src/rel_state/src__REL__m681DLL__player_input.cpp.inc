#include "mp6_rel_state.h"
#define MP6_STATE_M681DLL_PLAYER_INPUT_BSS(X) \
    X(lbl_1_bss_70)
#define MP6_STATE_M681DLL_PLAYER_INPUT_DATA(X) \
    X(timeLimit) \
    X(gravity)
MP6_REL_RESET_DEFINE(mp6_state_m681DLL_player_input_reset, MP6_STATE_M681DLL_PLAYER_INPUT_BSS, MP6_STATE_M681DLL_PLAYER_INPUT_DATA)
void mp6_state_m681DLL_player_input_construct() {
}
void mp6_state_m681DLL_player_input_destroy() {
}
