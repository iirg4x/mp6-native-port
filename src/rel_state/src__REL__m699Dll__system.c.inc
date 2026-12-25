#include "mp6_rel_state.h"
#define MP6_M699_SYSTEM_BSS(X) \
    X(lbl_1_bss_420) \
    X(lbl_1_bss_41C) \
    X(lbl_1_bss_418) \
    X(lbl_1_bss_414) \
    X(lbl_1_bss_410) \
    X(lbl_1_bss_2D0) \
    X(lbl_1_bss_190)
#define MP6_M699_SYSTEM_DATA(X) \
    X(lbl_1_data_E8) \
    X(lbl_1_data_F4)
MP6_REL_RESET_DEFINE(mp6_m699_system_reset, MP6_M699_SYSTEM_BSS, MP6_M699_SYSTEM_DATA)
