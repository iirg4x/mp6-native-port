#include "mp6_rel_state.h"
#define MP6_MICQUIZISHI_SELECTION_SCENE_BSS(X) \
    X(lbl_1_bss_1B20) \
    X(lbl_1_bss_1B1C) \
    X(lbl_1_bss_1B18) \
    X(lbl_1_bss_1B16) \
    X(lbl_1_bss_1B14) \
    X(lbl_1_bss_1A74) \
    X(lbl_1_bss_1A4C) \
    X(lbl_1_bss_1A48) \
    X(lbl_1_bss_1954) \
    X(lbl_1_bss_1928) \
    X(lbl_1_bss_1900) \
    X(lbl_1_bss_18FC) \
    X(lbl_1_bss_18F8) \
    X(lbl_1_bss_18E0) \
    X(lbl_1_bss_18DC) \
    X(lbl_1_bss_18D8) \
    X(lbl_1_bss_18D4) \
    X(lbl_1_bss_18D0)
#define MP6_MICQUIZISHI_SELECTION_SCENE_DATA(X) \
    X(lbl_1_data_19A0) \
    X(lbl_1_data_19BC) \
    X(lbl_1_data_1A5C) \
    X(lbl_1_data_1B04) \
    X(lbl_1_data_1BAC) \
    X(lbl_1_data_1BE4) \
    X(lbl_1_data_1BF8) \
    X(lbl_1_data_1C08) \
    X(lbl_1_data_1C24) \
    X(lbl_1_data_1C40) \
    X(lbl_1_data_1C4C) \
    X(lbl_1_data_1C58)
MP6_REL_RESET_DEFINE(mp6_micquizishi_selection_scene_reset, MP6_MICQUIZISHI_SELECTION_SCENE_BSS, MP6_MICQUIZISHI_SELECTION_SCENE_DATA)
