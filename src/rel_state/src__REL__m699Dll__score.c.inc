#include "mp6_rel_state.h"
#define MP6_M699_SCORE_BSS(X) \
    X(lbl_1_bss_A60)
#define MP6_M699_SCORE_DATA(X) \
    X(lbl_1_data_EC8) \
    X(lbl_1_data_EE0) \
    X(lbl_1_data_EEC)
MP6_REL_RESET_DEFINE(mp6_m699_score_reset, MP6_M699_SCORE_BSS, MP6_M699_SCORE_DATA)
