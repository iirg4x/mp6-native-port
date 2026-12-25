#include "mp6_rel_state.h"
#define MP6_M615_STARTUP_BSS(X)
#define MP6_M615_STARTUP_DATA(X) \
    X(lbl_1_data_0)
MP6_REL_RESET_DEFINE(mp6_m615_startup_reset, MP6_M615_STARTUP_BSS, MP6_M615_STARTUP_DATA)
