#include "mp6_rel_state.h"
#define MP6_M699_MAIN_BSS(X) \
    X(lbl_1_bss_188) \
    X(lbl_1_bss_184) \
    X(lbl_1_bss_180) \
    X(lbl_1_bss_17C) \
    X(lbl_1_bss_178) \
    X(lbl_1_bss_174) \
    X(lbl_1_bss_170) \
    X(lbl_1_bss_16C) \
    X(lbl_1_bss_168) \
    X(lbl_1_bss_164) \
    X(lbl_1_bss_15C) \
    X(lbl_1_bss_154) \
    X(lbl_1_bss_14C) \
    X(lbl_1_bss_144) \
    X(lbl_1_bss_140) \
    X(lbl_1_bss_0)
#define MP6_M699_MAIN_DATA(X) \
    X(lbl_1_data_0) \
    X(lbl_1_data_1C) \
    X(lbl_1_data_28) \
    X(lbl_1_data_34) \
    X(lbl_1_data_68) \
    X(lbl_1_data_B0) \
    X(lbl_1_data_D8)
MP6_REL_RESET_DEFINE(mp6_m699_main_reset, MP6_M699_MAIN_BSS, MP6_M699_MAIN_DATA)
