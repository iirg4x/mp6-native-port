#include "mp6_rel_state.h"
#define MP6_MICQUIZISHI_COUNT_BSS(X) \
    X(lbl_1_bss_880) \
    X(lbl_1_bss_860) \
    X(lbl_1_bss_6E0) \
    X(lbl_1_bss_3E0) \
    X(lbl_1_bss_3DC) \
    X(lbl_1_bss_3D8)
#define MP6_MICQUIZISHI_COUNT_DATA(X) \
    X(lbl_1_data_5F0) \
    X(lbl_1_data_60C) \
    X(lbl_1_data_648) \
    X(lbl_1_data_654) \
    X(lbl_1_data_660) \
    X(lbl_1_data_66C)
MP6_REL_RESET_DEFINE(mp6_micquizishi_count_reset, MP6_MICQUIZISHI_COUNT_BSS, MP6_MICQUIZISHI_COUNT_DATA)
