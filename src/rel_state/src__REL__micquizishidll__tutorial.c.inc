#include "mp6_rel_state.h"
#define MP6_MICQUIZISHI_TUTORIAL_BSS(X) \
    X(lbl_1_bss_1BFC) \
    X(lbl_1_bss_1BF8) \
    X(lbl_1_bss_1BF6) \
    X(lbl_1_bss_1BF4) \
    X(lbl_1_bss_1BEC) \
    X(lbl_1_bss_1BE8)
#define MP6_MICQUIZISHI_TUTORIAL_DATA(X) \
    X(lbl_1_data_22E0) \
    X(lbl_1_data_22FC) \
    X(lbl_1_data_232C) \
    X(lbl_1_data_2338) \
    X(lbl_1_data_2344) \
    X(lbl_1_data_2350)
MP6_REL_RESET_DEFINE(mp6_micquizishi_tutorial_reset, MP6_MICQUIZISHI_TUTORIAL_BSS, MP6_MICQUIZISHI_TUTORIAL_DATA)
