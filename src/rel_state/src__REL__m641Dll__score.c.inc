#include "mp6_rel_state.h"
#define MP6_M641_SCORE_BSS(X) \
    X(lbl_1_bss_7C8) \
    X(lbl_1_bss_7C0)
#define MP6_M641_SCORE_DATA(X) \
    X(lbl_1_data_480) \
    X(lbl_1_data_488)
MP6_REL_RESET_DEFINE(mp6_m641_score_reset, MP6_M641_SCORE_BSS, MP6_M641_SCORE_DATA)
