#include "mp6_rel_state.h"
#define MP6_M641_STAGE_BSS(X) \
    X(lbl_1_bss_558) \
    X(lbl_1_bss_84) \
    X(lbl_1_bss_30) \
    X(lbl_1_bss_24) \
    X(lbl_1_bss_20) \
    X(lbl_1_bss_1E) \
    X(lbl_1_bss_1C) \
    X(lbl_1_bss_1A) \
    X(lbl_1_bss_18) \
    X(lbl_1_bss_C) \
    X(lbl_1_bss_0)
#define MP6_M641_STAGE_DATA(X) \
    X(lbl_1_data_0) \
    X(lbl_1_data_180) \
    X(lbl_1_data_228) \
    X(lbl_1_data_240) \
    X(lbl_1_data_244) \
    X(lbl_1_data_248) \
    X(lbl_1_data_24C) \
    X(lbl_1_data_28C)
MP6_REL_RESET_DEFINE(mp6_m641_stage_reset, MP6_M641_STAGE_BSS, MP6_M641_STAGE_DATA)
