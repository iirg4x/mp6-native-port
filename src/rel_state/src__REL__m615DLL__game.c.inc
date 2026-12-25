#include "mp6_rel_state.h"
#define MP6_M615_GAME_BSS(X) \
    X(lbl_1_bss_48) \
    X(lbl_1_bss_38) \
    X(lbl_1_bss_2C) \
    X(lbl_1_bss_1C) \
    X(lbl_1_bss_C) \
    X(lbl_1_bss_8)
#define MP6_M615_GAME_DATA(X) \
    X(lbl_1_data_28) \
    X(lbl_1_data_40) \
    X(lbl_1_data_84) \
    X(lbl_1_data_B4) \
    X(lbl_1_data_E4) \
    X(lbl_1_data_354) \
    X(lbl_1_data_364)
MP6_REL_RESET_DEFINE(mp6_m615_game_reset, MP6_M615_GAME_BSS, MP6_M615_GAME_DATA)
