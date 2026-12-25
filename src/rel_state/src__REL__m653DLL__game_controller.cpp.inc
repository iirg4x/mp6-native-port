#include "mp6_rel_state.h"
#define MP6_STATE_M653DLL_GAME_CONTROLLER_BSS(X) \
    X(lbl_1_bss_5C) \
    X(lbl_1_bss_64) \
    X(lbl_1_bss_65)
#define MP6_STATE_M653DLL_GAME_CONTROLLER_DATA(X) \
    X(introDelay) \
    X(startDelay) \
    X(finishDelay) \
    X(lbl_1_data_238)
MP6_REL_RESET_DEFINE(mp6_state_m653DLL_game_controller_reset, MP6_STATE_M653DLL_GAME_CONTROLLER_BSS, MP6_STATE_M653DLL_GAME_CONTROLLER_DATA)
void mp6_state_m653DLL_game_controller_construct() {
}
void mp6_state_m653DLL_game_controller_destroy() {
}
