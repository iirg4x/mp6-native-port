#include "mp6_rel_state.h"
#define MP6_MICQUIZISHI_HINT_SCENE_BSS(X) \
    X(lbl_1_bss_1B8C) \
    X(lbl_1_bss_1B8A) \
    X(lbl_1_bss_1B88) \
    X(lbl_1_bss_1B86) \
    X(lbl_1_bss_1B84) \
    X(lbl_1_bss_1B80) \
    X(lbl_1_bss_1B7E) \
    X(lbl_1_bss_1B7C) \
    X(lbl_1_bss_1B7A) \
    X(lbl_1_bss_1B76) \
    X(lbl_1_bss_1B74) \
    X(lbl_1_bss_1B70) \
    X(lbl_1_bss_1B6C) \
    X(lbl_1_bss_1B68) \
    X(lbl_1_bss_1B64) \
    X(lbl_1_bss_1B60) \
    X(lbl_1_bss_1B5C) \
    X(lbl_1_bss_1B58) \
    X(lbl_1_bss_1B54) \
    X(lbl_1_bss_1B50) \
    X(lbl_1_bss_1B4C) \
    X(lbl_1_bss_1B48) \
    X(lbl_1_bss_1B30) \
    X(lbl_1_bss_1B2C) \
    X(lbl_1_bss_1B28)
#define MP6_MICQUIZISHI_HINT_SCENE_DATA(X) \
    X(lbl_1_data_1D18) \
    X(lbl_1_data_1D34) \
    X(lbl_1_data_1D50) \
    X(lbl_1_data_1D6C) \
    X(lbl_1_data_1D98)
MP6_REL_RESET_DEFINE(mp6_micquizishi_hint_scene_reset, MP6_MICQUIZISHI_HINT_SCENE_BSS, MP6_MICQUIZISHI_HINT_SCENE_DATA)
