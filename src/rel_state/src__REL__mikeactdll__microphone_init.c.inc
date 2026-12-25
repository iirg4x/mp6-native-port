#include "mp6_rel_state.h"
#define MP6_MIKEACT_MICROPHONE_INIT_BSS(X) \
    X(lbl_1_bss_6C) \
    X(lbl_1_bss_6A) \
    X(lbl_1_bss_68) \
    X(lbl_1_bss_66) \
    X(lbl_1_bss_64) \
    X(lbl_1_bss_5A) \
    X(lbl_1_bss_58) \
    X(lbl_1_bss_54) \
    X(lbl_1_bss_50) \
    X(lbl_1_bss_4E) \
    X(lbl_1_bss_4C) \
    X(lbl_1_bss_48) \
    X(lbl_1_bss_44) \
    X(lbl_1_bss_40) \
    X(lbl_1_bss_3C) \
    X(lbl_1_bss_3A) \
    X(lbl_1_bss_38) \
    X(lbl_1_bss_36) \
    X(lbl_1_bss_34) \
    X(lbl_1_bss_30) \
    X(lbl_1_bss_2C) \
    X(lbl_1_bss_28) \
    X(lbl_1_bss_24) \
    X(lbl_1_bss_20) \
    X(lbl_1_bss_1C) \
    X(lbl_1_bss_18) \
    X(lbl_1_bss_14) \
    X(lbl_1_bss_10) \
    X(lbl_1_bss_E) \
    X(lbl_1_bss_C) \
    X(lbl_1_bss_8) \
    X(lbl_1_bss_4) \
    X(lbl_1_bss_0)
#define MP6_MIKEACT_MICROPHONE_INIT_DATA(X) \
    X(lbl_1_data_0) \
    X(lbl_1_data_58) \
    X(lbl_1_data_64) \
    X(lbl_1_data_94) \
    X(lbl_1_data_B0)
MP6_REL_RESET_DEFINE(mp6_mikeact_microphone_init_reset, MP6_MIKEACT_MICROPHONE_INIT_BSS, MP6_MIKEACT_MICROPHONE_INIT_DATA)
