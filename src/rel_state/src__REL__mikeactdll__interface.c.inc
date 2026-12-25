#include "mp6_rel_state.h"
#define MP6_MIKEACT_INTERFACE_BSS(X) \
    X(lbl_1_bss_19C) \
    X(lbl_1_bss_124) \
    X(lbl_1_bss_120) \
    X(lbl_1_bss_11C) \
    X(lbl_1_bss_118) \
    X(lbl_1_bss_116) \
    X(lbl_1_bss_114) \
    X(lbl_1_bss_112) \
    X(lbl_1_bss_110) \
    X(lbl_1_bss_10E) \
    X(lbl_1_bss_10C) \
    X(lbl_1_bss_108) \
    X(lbl_1_bss_104) \
    X(lbl_1_bss_100) \
    X(lbl_1_bss_FC) \
    X(lbl_1_bss_F8)
#define MP6_MIKEACT_INTERFACE_DATA(X) \
    X(lbl_1_data_4E8) \
    X(lbl_1_data_530) \
    X(lbl_1_data_848)
MP6_REL_RESET_DEFINE(mp6_mikeact_interface_reset, MP6_MIKEACT_INTERFACE_BSS, MP6_MIKEACT_INTERFACE_DATA)
