#include "mp6_rel_state.h"
#define MP6_STATE_M634DLL_ACT_PLAYER_BSS(X)
#define MP6_STATE_M634DLL_ACT_PLAYER_DATA(X) \
    X(lbl_1_bss_0) \
    X(lbl_1_bss_4) \
    X(lbl_1_bss_8) \
    X(lbl_1_bss_C) \
    X(lbl_1_data_0) \
    X(lbl_1_data_34) \
    X(lbl_1_data_48) \
    X(lbl_1_data_8C) \
    X(lbl_1_data_178) \
    X(lbl_1_data_190) \
    X(lbl_1_data_1E8) \
    X(lbl_1_data_1F4) \
    X(lbl_1_data_200)
MP6_REL_RESET_DEFINE(mp6_state_m634DLL_act_player_reset, MP6_STATE_M634DLL_ACT_PLAYER_BSS, MP6_STATE_M634DLL_ACT_PLAYER_DATA)
void mp6_state_m634DLL_act_player_construct() {
}
void mp6_state_m634DLL_act_player_destroy() {
}
