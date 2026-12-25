#include "mp6_rel_state.h"
#define MP6_MIKEACT_STAGE_COLLISION_BSS(X) \
    X(lbl_1_bss_33BE) \
    X(lbl_1_bss_33BC) \
    X(lbl_1_bss_33BA) \
    X(lbl_1_bss_31BA) \
    X(lbl_1_bss_31B8) \
    X(lbl_1_bss_1B8) \
    X(lbl_1_bss_1B4) \
    X(lbl_1_bss_1AE) \
    X(lbl_1_bss_1AC) \
    X(lbl_1_bss_1AA) \
    X(lbl_1_bss_1A8)
#define MP6_MIKEACT_STAGE_COLLISION_DATA(X) \
    X(lbl_1_data_958) \
    X(lbl_1_data_964) \
    X(lbl_1_data_B28)
MP6_REL_RESET_DEFINE(mp6_mikeact_stage_collision_reset, MP6_MIKEACT_STAGE_COLLISION_BSS, MP6_MIKEACT_STAGE_COLLISION_DATA)
