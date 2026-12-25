#include "mp6_rel_state.h"
#define MP6_M669_GAME_BSS(X) \
    X(lbl_1_bss_CC) \
    X(lbl_1_bss_3C) \
    X(lbl_1_bss_38) \
    X(lbl_1_bss_2C) \
    X(lbl_1_bss_28) \
    X(lbl_1_bss_1C) \
    X(lbl_1_bss_C) \
    X(lbl_1_bss_A) \
    X(lbl_1_bss_8)
#define MP6_M669_GAME_DATA(X) \
    X(lbl_1_data_58) \
    X(lbl_1_data_68) \
    X(lbl_1_data_80) \
    X(lbl_1_data_CC) \
    X(lbl_1_data_F0) \
    X(lbl_1_data_114) \
    X(lbl_1_data_138) \
    X(lbl_1_data_144) \
    X(lbl_1_data_150) \
    X(lbl_1_data_15C) \
    X(lbl_1_data_168) \
    X(lbl_1_data_16A) \
    X(lbl_1_data_17E)
MP6_REL_RESET_DEFINE(mp6_m669_game_reset, MP6_M669_GAME_BSS, MP6_M669_GAME_DATA)
