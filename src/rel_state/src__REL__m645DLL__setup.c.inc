#include "mp6_rel_state.h"
#define MP6_M645_SETUP_BSS(X) \
    X(lbl_1_bss_160) \
    X(lbl_1_bss_15C) \
    X(lbl_1_bss_158) \
    X(lbl_1_bss_154) \
    X(lbl_1_bss_150) \
    X(lbl_1_bss_14C) \
    X(lbl_1_bss_138) \
    X(lbl_1_bss_C) \
    X(lbl_1_bss_8)
#define MP6_M645_SETUP_DATA(X) \
    X(lbl_1_data_58) \
    X(lbl_1_data_60) \
    X(lbl_1_data_68) \
    X(lbl_1_data_78) \
    X(lbl_1_data_B0) \
    X(lbl_1_data_C0) \
    X(lbl_1_data_C8) \
    X(lbl_1_data_E0) \
    X(lbl_1_data_F0) \
    X(lbl_1_data_24C) \
    X(lbl_1_data_378) \
    X(lbl_1_data_3F0) \
    X(lbl_1_data_480) \
    X(lbl_1_data_488) \
    X(lbl_1_data_498) \
    X(lbl_1_data_4C8) \
    X(lbl_1_data_4E0) \
    X(lbl_1_data_4F8) \
    X(lbl_1_data_4FE) \
    X(lbl_1_data_504) \
    X(lbl_1_data_50A) \
    X(lbl_1_data_510) \
    X(lbl_1_data_518) \
    X(lbl_1_data_568) \
    X(lbl_1_data_56B) \
    X(lbl_1_data_56E) \
    X(lbl_1_data_571) \
    X(lbl_1_data_574)
MP6_REL_RESET_DEFINE(mp6_m645_setup_reset, MP6_M645_SETUP_BSS, MP6_M645_SETUP_DATA)
