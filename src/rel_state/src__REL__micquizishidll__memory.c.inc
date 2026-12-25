#include "mp6_rel_state.h"
#define MP6_MICQUIZISHI_MEMORY_BSS(X) \
    X(lbl_1_bss_DFC) \
    X(lbl_1_bss_DFA) \
    X(lbl_1_bss_DE8) \
    X(lbl_1_bss_DD8) \
    X(lbl_1_bss_DA8) \
    X(lbl_1_bss_D88) \
    X(lbl_1_bss_D68) \
    X(lbl_1_bss_D64) \
    X(lbl_1_bss_D60) \
    X(lbl_1_bss_D5C) \
    X(lbl_1_bss_D54) \
    X(lbl_1_bss_D50)
#define MP6_MICQUIZISHI_MEMORY_DATA(X) \
    X(lbl_1_data_9E0) \
    X(lbl_1_data_9FC) \
    X(lbl_1_data_A18) \
    X(lbl_1_data_A24) \
    X(lbl_1_data_A30) \
    X(lbl_1_data_A3C) \
    X(lbl_1_data_A5C) \
    X(lbl_1_data_A70) \
    X(lbl_1_data_C50) \
    X(lbl_1_data_E30) \
    X(lbl_1_data_F10) \
    X(lbl_1_data_F98)
MP6_REL_RESET_DEFINE(mp6_micquizishi_memory_reset, MP6_MICQUIZISHI_MEMORY_BSS, MP6_MICQUIZISHI_MEMORY_DATA)
