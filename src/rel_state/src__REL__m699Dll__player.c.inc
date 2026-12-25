#include "mp6_rel_state.h"
#define MP6_M699_PLAYER_BSS(X) \
    X(lbl_1_bss_4B8) \
    X(lbl_1_bss_4A8) \
    X(lbl_1_bss_444) \
    X(lbl_1_bss_42C) \
    X(lbl_1_bss_428)
#define MP6_M699_PLAYER_DATA(X) \
    X(lbl_1_data_F8) \
    X(lbl_1_data_138) \
    X(lbl_1_data_204) \
    X(lbl_1_data_24C) \
    X(lbl_1_data_264) \
    X(lbl_1_data_2AC) \
    X(lbl_1_data_2C4) \
    X(lbl_1_data_30C) \
    X(lbl_1_data_318) \
    X(lbl_1_data_330) \
    X(lbl_1_data_338) \
    X(lbl_1_data_368) \
    X(lbl_1_data_370) \
    X(lbl_1_data_40C) \
    X(lbl_1_data_5CC) \
    X(lbl_1_data_5F4)
MP6_REL_RESET_DEFINE(mp6_m699_player_reset, MP6_M699_PLAYER_BSS, MP6_M699_PLAYER_DATA)
