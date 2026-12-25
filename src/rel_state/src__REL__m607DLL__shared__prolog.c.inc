#include "mp6_rel_state.h"
#define MP6_M607_PROLOG_BSS(X) \
    X(lbl_1_bss_4) \
    X(lbl_1_bss_0)
#define MP6_M607_PROLOG_DATA(X) \
    X(lbl_1_data_0)
MP6_REL_RESET_DEFINE(mp6_m607_prolog_reset, MP6_M607_PROLOG_BSS, MP6_M607_PROLOG_DATA)
