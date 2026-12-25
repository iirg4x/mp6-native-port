#include "mp6_rel_state.h"
#define MP6_M679_MAZE_BSS(X) \
    X(lbl_1_bss_7E6C) \
    X(lbl_1_bss_7D2C) \
    X(lbl_1_bss_68B4) \
    X(lbl_1_bss_686C) \
    X(lbl_1_bss_66B0) \
    X(lbl_1_bss_64F4) \
    X(lbl_1_bss_6338) \
    X(lbl_1_bss_617C) \
    X(lbl_1_bss_6160) \
    X(lbl_1_bss_6148) \
    X(lbl_1_bss_6114) \
    X(lbl_1_bss_6100) \
    X(lbl_1_bss_60EC) \
    X(lbl_1_bss_60E8) \
    X(lbl_1_bss_60E4) \
    X(lbl_1_bss_E4) \
    X(lbl_1_bss_E2) \
    X(lbl_1_bss_E0) \
    X(lbl_1_bss_DE) \
    X(lbl_1_bss_9E) \
    X(lbl_1_bss_5E) \
    X(lbl_1_bss_1C) \
    X(lbl_1_bss_18) \
    X(lbl_1_bss_14) \
    X(lbl_1_bss_10) \
    X(lbl_1_bss_C) \
    X(lbl_1_bss_8)
#define MP6_M679_MAZE_DATA(X) \
    X(lbl_1_data_30) \
    X(lbl_1_data_74) \
    X(lbl_1_data_C4) \
    X(lbl_1_data_C8) \
    X(lbl_1_data_CC) \
    X(lbl_1_data_D0) \
    X(lbl_1_data_D4) \
    X(lbl_1_data_10C)
MP6_REL_RESET_DEFINE(mp6_m679_maze_reset, MP6_M679_MAZE_BSS, MP6_M679_MAZE_DATA)
