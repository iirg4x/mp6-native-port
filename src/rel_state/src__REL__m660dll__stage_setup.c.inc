#include "mp6_rel_state.h"
#define MP6_M660_STAGE_SETUP_BSS(X)
#define MP6_M660_STAGE_SETUP_DATA(X) \
    X(lbl_1_data_480)
MP6_REL_RESET_DEFINE(mp6_m660_stage_setup_reset, MP6_M660_STAGE_SETUP_BSS, MP6_M660_STAGE_SETUP_DATA)
