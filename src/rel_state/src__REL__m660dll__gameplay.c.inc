#include "mp6_rel_state.h"
#define MP6_M660_GAMEPLAY_BSS(X)
#define MP6_M660_GAMEPLAY_DATA(X) \
    X(lbl_1_data_100)
MP6_REL_RESET_DEFINE(mp6_m660_gameplay_reset, MP6_M660_GAMEPLAY_BSS, MP6_M660_GAMEPLAY_DATA)
