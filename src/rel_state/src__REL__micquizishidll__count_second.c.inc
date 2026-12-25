#include "mp6_rel_state.h"
#define MP6_MICQUIZISHI_COUNT_SECOND_BSS(X) \
    X(lbl_1_bss_D4A) \
    X(lbl_1_bss_D46) \
    X(lbl_1_bss_D44) \
    X(lbl_1_bss_D40) \
    X(lbl_1_bss_D30) \
    X(lbl_1_bss_BB0) \
    X(lbl_1_bss_8B0) \
    X(lbl_1_bss_8AC) \
    X(lbl_1_bss_8A8) \
    X(lbl_1_bss_8A4) \
    X(lbl_1_bss_8A0)
#define MP6_MICQUIZISHI_COUNT_SECOND_DATA(X) \
    X(lbl_1_data_778) \
    X(lbl_1_data_794) \
    X(lbl_1_data_7D0) \
    X(lbl_1_data_80C) \
    X(lbl_1_data_818) \
    X(lbl_1_data_824) \
    X(lbl_1_data_830) \
    X(lbl_1_data_84C) \
    X(lbl_1_data_850) \
    X(lbl_1_data_85C) \
    X(lbl_1_data_868) \
    X(lbl_1_data_874) \
    X(lbl_1_data_880) \
    X(lbl_1_data_884) \
    X(lbl_1_data_898) \
    X(lbl_1_data_8B0)
MP6_REL_RESET_DEFINE(mp6_micquizishi_count_second_reset, MP6_MICQUIZISHI_COUNT_SECOND_BSS, MP6_MICQUIZISHI_COUNT_SECOND_DATA)
