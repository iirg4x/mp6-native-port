#include "mp6_rel_state.h"
#define MP6_M663_MAIN_BSS(X)
#define MP6_M663_MAIN_DATA(X) \
    X(lbl_1_data_0) \
    X(lbl_1_data_F6)
MP6_REL_RESET_DEFINE(mp6_m663_main_reset, MP6_M663_MAIN_BSS, MP6_M663_MAIN_DATA)
