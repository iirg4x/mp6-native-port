#include "mp6_rel_state.h"
#define MP6_MICQUIZISHI_SELECTION_PROCESS_BSS(X) \
    X(lbl_1_bss_1BE0) \
    X(lbl_1_bss_1BDC) \
    X(lbl_1_bss_1BD8) \
    X(lbl_1_bss_1BD4) \
    X(lbl_1_bss_1BC4) \
    X(lbl_1_bss_1BB4) \
    X(lbl_1_bss_1BB2) \
    X(lbl_1_bss_1BB0) \
    X(lbl_1_bss_1BAC) \
    X(lbl_1_bss_1BA8) \
    X(lbl_1_bss_1BA4) \
    X(lbl_1_bss_1BA0) \
    X(lbl_1_bss_1B9C) \
    X(lbl_1_bss_1B98) \
    X(lbl_1_bss_1B94) \
    X(lbl_1_bss_1B90)
#define MP6_MICQUIZISHI_SELECTION_PROCESS_DATA(X) \
    X(lbl_1_data_1E88) \
    X(lbl_1_data_1EA4) \
    X(lbl_1_data_1EC0) \
    X(lbl_1_data_1ECC) \
    X(lbl_1_data_1ED8) \
    X(lbl_1_data_1EE4) \
    X(lbl_1_data_1F04) \
    X(lbl_1_data_1F18) \
    X(lbl_1_data_1F2C)
MP6_REL_RESET_DEFINE(mp6_micquizishi_selection_process_reset, MP6_MICQUIZISHI_SELECTION_PROCESS_BSS, MP6_MICQUIZISHI_SELECTION_PROCESS_DATA)
