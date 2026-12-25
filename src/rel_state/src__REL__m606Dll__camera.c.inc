#include "mp6_rel_state.h"
#define MP6_M606_CAMERA_BSS(X) \
    X(lbl_1_bss_A168) \
    X(lbl_1_bss_A118) \
    X(lbl_1_bss_A114) \
    X(lbl_1_bss_A110) \
    X(lbl_1_bss_A100) \
    X(lbl_1_bss_A0FC) \
    X(lbl_1_bss_A0EC) \
    X(lbl_1_bss_A0E8) \
    X(lbl_1_bss_A0E4) \
    X(lbl_1_bss_A0E0) \
    X(lbl_1_bss_A0DC) \
    X(lbl_1_bss_A0C8) \
    X(lbl_1_bss_A060) \
    X(lbl_1_bss_44) \
    X(lbl_1_bss_40) \
    X(lbl_1_bss_3C) \
    X(lbl_1_bss_34) \
    X(lbl_1_bss_30) \
    X(lbl_1_bss_2C) \
    X(lbl_1_bss_28) \
    X(lbl_1_bss_24) \
    X(lbl_1_bss_20) \
    X(lbl_1_bss_1C) \
    X(lbl_1_bss_18) \
    X(lbl_1_bss_14) \
    X(lbl_1_bss_8) \
    X(lbl_1_bss_4) \
    X(lbl_1_bss_0)
#define MP6_M606_CAMERA_DATA(X) \
    X(lbl_1_data_0) \
    X(lbl_1_data_10) \
    X(lbl_1_data_20) \
    X(lbl_1_data_30) \
    X(lbl_1_data_34) \
    X(lbl_1_data_38) \
    X(lbl_1_data_3C) \
    X(lbl_1_data_40) \
    X(lbl_1_data_44) \
    X(lbl_1_data_54) \
    X(lbl_1_data_58) \
    X(lbl_1_data_5C) \
    X(lbl_1_data_60) \
    X(lbl_1_data_88) \
    X(lbl_1_data_A4) \
    X(lbl_1_data_B0) \
    X(lbl_1_data_BC) \
    X(colorWhite) \
    X(lbl_1_data_CC) \
    X(colorNightTint) \
    X(lbl_1_data_D4) \
    X(lbl_1_data_E4) \
    X(lbl_1_data_F4) \
    X(lbl_1_data_104) \
    X(lbl_1_data_114) \
    X(lbl_1_data_134) \
    X(lbl_1_data_184)
MP6_REL_RESET_DEFINE(mp6_m606_camera_reset, MP6_M606_CAMERA_BSS, MP6_M606_CAMERA_DATA)

void mp6_m606_reset(void)
{
    mp6_m606_camera_reset();
}
