#include "mp6_rel_state.h"
#define MP6_MIKEACT_SEQUENCE_BSS(X) \
    X(lbl_1_bss_380A) \
    X(lbl_1_bss_3808) \
    X(lbl_1_bss_3804) \
    X(lbl_1_bss_3802) \
    X(lbl_1_bss_3800) \
    X(lbl_1_bss_37FE) \
    X(lbl_1_bss_37FC) \
    X(lbl_1_bss_37FA) \
    X(lbl_1_bss_37F8) \
    X(lbl_1_bss_37F6) \
    X(lbl_1_bss_37F4) \
    X(lbl_1_bss_37F2) \
    X(lbl_1_bss_37EE) \
    X(lbl_1_bss_37EC) \
    X(lbl_1_bss_37E0) \
    X(lbl_1_bss_37DE) \
    X(lbl_1_bss_37D8) \
    X(lbl_1_bss_37D6) \
    X(lbl_1_bss_37D4) \
    X(lbl_1_bss_37D2) \
    X(lbl_1_bss_37D0) \
    X(lbl_1_bss_37CE) \
    X(lbl_1_bss_37CC) \
    X(lbl_1_bss_37CA) \
    X(lbl_1_bss_37C8) \
    X(lbl_1_bss_37C4) \
    X(lbl_1_bss_37C0)
#define MP6_MIKEACT_SEQUENCE_DATA(X) \
    X(lbl_1_data_1A68) \
    X(lbl_1_data_1A74) \
    X(lbl_1_data_1A80) \
    X(lbl_1_data_1A84) \
    X(lbl_1_data_1AA8) \
    X(lbl_1_data_1AB4) \
    X(lbl_1_data_1B68) \
    X(lbl_1_data_1B88) \
    X(lbl_1_data_1BA0) \
    X(lbl_1_data_1BB8) \
    X(lbl_1_data_1C00) \
    X(lbl_1_data_1C0C) \
    X(lbl_1_data_1C54) \
    X(lbl_1_data_1C64) \
    X(lbl_1_data_1C94) \
    X(lbl_1_data_1CC4) \
    X(lbl_1_data_1CD0) \
    X(lbl_1_data_1CDC) \
    X(lbl_1_data_1D18) \
    X(lbl_1_data_1D58) \
    X(lbl_1_data_1D88) \
    X(lbl_1_data_1D94) \
    X(lbl_1_data_1DC4) \
    X(lbl_1_data_1DF4) \
    X(lbl_1_data_1E10) \
    X(lbl_1_data_1E1C)
MP6_REL_RESET_DEFINE(mp6_mikeact_sequence_reset, MP6_MIKEACT_SEQUENCE_BSS, MP6_MIKEACT_SEQUENCE_DATA)
