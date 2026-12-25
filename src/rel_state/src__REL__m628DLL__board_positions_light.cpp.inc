#include "mp6_rel_state.h"
#define MP6_STATE_M628DLL_BOARD_POSITIONS_LIGHT_BSS(X)
#define MP6_STATE_M628DLL_BOARD_POSITIONS_LIGHT_DATA(X) \
    X(lbl_1_data_7F4)
MP6_REL_RESET_DEFINE(mp6_state_m628DLL_board_positions_light_reset, MP6_STATE_M628DLL_BOARD_POSITIONS_LIGHT_BSS, MP6_STATE_M628DLL_BOARD_POSITIONS_LIGHT_DATA)
void mp6_state_m628DLL_board_positions_light_construct() {
}
void mp6_state_m628DLL_board_positions_light_destroy() {
}
