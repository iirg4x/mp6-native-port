#include "mp6_rel_state.h"
#define MP6_M660_ROUTES_BSS(X) \
    X(lbl_1_bss_36B8) \
    X(lbl_1_bss_3688) \
    X(lbl_1_bss_2688)
#define MP6_M660_ROUTES_DATA(X)
MP6_REL_RESET_DEFINE(mp6_m660_routes_reset, MP6_M660_ROUTES_BSS, MP6_M660_ROUTES_DATA)
