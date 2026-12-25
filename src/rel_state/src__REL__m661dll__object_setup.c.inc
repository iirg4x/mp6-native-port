#include "mp6_rel_state.h"
#define MP6_M661_OBJECT_SETUP_BSS(X)
#define MP6_M661_OBJECT_SETUP_DATA(X) \
    X(lbl_1_data_100)
MP6_REL_RESET_DEFINE(mp6_m661_object_setup_reset, MP6_M661_OBJECT_SETUP_BSS, MP6_M661_OBJECT_SETUP_DATA)
