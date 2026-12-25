#include "mp6_rel_state.h"
#define MP6_MIKEACT_CAMERA_BSS(X) \
    X(lbl_1_bss_B4) \
    X(lbl_1_bss_A8) \
    X(lbl_1_bss_9C) \
    X(lbl_1_bss_90) \
    X(lbl_1_bss_8C) \
    X(lbl_1_bss_88) \
    X(lbl_1_bss_84) \
    X(lbl_1_bss_80) \
    X(lbl_1_bss_74) \
    X(lbl_1_bss_70)
#define MP6_MIKEACT_CAMERA_DATA(X) \
    X(lbl_1_data_108)
MP6_REL_RESET_DEFINE(mp6_mikeact_camera_reset, MP6_MIKEACT_CAMERA_BSS, MP6_MIKEACT_CAMERA_DATA)
