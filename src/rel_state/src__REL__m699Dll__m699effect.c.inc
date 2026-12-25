#include "mp6_rel_state.h"
#define MP6_M699_M699EFFECT_BSS(X) \
    X(lbl_1_bss_A5C) \
    X(lbl_1_bss_A58) \
    X(lbl_1_bss_A40) \
    X(lbl_1_bss_A38)
#define MP6_M699_M699EFFECT_DATA(X)
MP6_REL_RESET_DEFINE(mp6_m699_m699effect_reset, MP6_M699_M699EFFECT_BSS, MP6_M699_M699EFFECT_DATA)
