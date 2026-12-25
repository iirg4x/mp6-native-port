#include "mp6_rel_state.h"
#define MP6_STATE_M628DLL_PLAYER_CONTROLLERS_BSS(X)
#define MP6_STATE_M628DLL_PLAYER_CONTROLLERS_DATA(X) \
    X(lbl_1_data_224) \
    X(lbl_1_data_258)
MP6_REL_RESET_DEFINE(mp6_state_m628DLL_player_controllers_reset, MP6_STATE_M628DLL_PLAYER_CONTROLLERS_BSS, MP6_STATE_M628DLL_PLAYER_CONTROLLERS_DATA)
void mp6_state_m628DLL_player_controllers_construct() {
}
void mp6_state_m628DLL_player_controllers_destroy() {
}
