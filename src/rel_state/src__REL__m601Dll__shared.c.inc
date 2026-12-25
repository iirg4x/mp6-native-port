#include "mp6_rel_state.h"
#define MP6_M601_SHARED_BSS(X) \
    X(lbl_1_bss_244) \
    X(lbl_1_bss_184) \
    X(lbl_1_bss_180) \
    X(lbl_1_bss_16C) \
    X(lbl_1_bss_168) \
    X(lbl_1_bss_158) \
    X(lbl_1_bss_154) \
    X(lbl_1_bss_150) \
    X(lbl_1_bss_14C) \
    X(lbl_1_bss_124) \
    X(lbl_1_bss_120) \
    X(lbl_1_bss_114) \
    X(lbl_1_bss_110) \
    X(lbl_1_bss_60) \
    X(lbl_1_bss_30) \
    X(lbl_1_bss_2C) \
    X(lbl_1_bss_28) \
    X(lbl_1_bss_24) \
    X(lbl_1_bss_20) \
    X(lbl_1_bss_1C) \
    X(lbl_1_bss_18) \
    X(lbl_1_bss_14) \
    X(lbl_1_bss_10) \
    X(lbl_1_bss_C) \
    X(lbl_1_bss_4) \
    X(lbl_1_bss_0)
#define MP6_M601_SHARED_DATA(X) \
    X(m601UnknownData00) \
    X(lbl_1_data_4) \
    X(lbl_1_data_8) \
    X(lbl_1_data_C) \
    X(lbl_1_data_10) \
    X(lbl_1_data_14) \
    X(lbl_1_data_18) \
    X(lbl_1_data_20) \
    X(lbl_1_data_30) \
    X(lbl_1_data_58) \
    X(lbl_1_data_E8) \
    X(lbl_1_data_F1) \
    X(lbl_1_data_F4) \
    X(lbl_1_data_F8) \
    X(lbl_1_data_128) \
    X(lbl_1_data_158) \
    X(lbl_1_data_18C)
MP6_REL_RESET_DEFINE(mp6_m601_shared_reset, MP6_M601_SHARED_BSS, MP6_M601_SHARED_DATA)

void mp6_m601_reset(void)
{
    mp6_m601_shared_reset();
}
