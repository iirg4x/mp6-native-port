#include "mp6_rel_state.h"
#define MP6_MICQUIZISHI_QUIZ_MIX_BSS(X) \
    X(lbl_1_bss_1CC4) \
    X(lbl_1_bss_1CB0) \
    X(lbl_1_bss_1C60) \
    X(lbl_1_bss_1C54) \
    X(lbl_1_bss_1C24) \
    X(lbl_1_bss_1C18) \
    X(lbl_1_bss_1C16) \
    X(lbl_1_bss_1C12) \
    X(lbl_1_bss_1C0C) \
    X(lbl_1_bss_1C08) \
    X(lbl_1_bss_1C04) \
    X(lbl_1_bss_1C00)
#define MP6_MICQUIZISHI_QUIZ_MIX_DATA(X) \
    X(lbl_1_data_2370) \
    X(lbl_1_data_238C) \
    X(lbl_1_data_23CC) \
    X(lbl_1_data_23F4) \
    X(lbl_1_data_241C) \
    X(lbl_1_data_2444) \
    X(lbl_1_data_24E4) \
    X(lbl_1_data_2544) \
    X(lbl_1_data_255C) \
    X(lbl_1_data_257C) \
    X(lbl_1_data_2588) \
    X(lbl_1_data_2594) \
    X(lbl_1_data_25A0) \
    X(lbl_1_data_25BC) \
    X(lbl_1_data_2694)
MP6_REL_RESET_DEFINE(mp6_micquizishi_quiz_mix_reset, MP6_MICQUIZISHI_QUIZ_MIX_BSS, MP6_MICQUIZISHI_QUIZ_MIX_DATA)
