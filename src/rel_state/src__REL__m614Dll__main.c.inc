#include "mp6_rel_state.h"
#define MP6_M614_MAIN_BSS(X) \
    X(lbl_1_bss_A1B8) \
    X(lbl_1_bss_A1A4) \
    X(lbl_1_bss_A104) \
    X(lbl_1_bss_A100) \
    X(lbl_1_bss_A0FC) \
    X(lbl_1_bss_A0EC) \
    X(lbl_1_bss_A0E8) \
    X(lbl_1_bss_A0E4) \
    X(lbl_1_bss_A0E0) \
    X(lbl_1_bss_A0DC) \
    X(lbl_1_bss_A0D8) \
    X(lbl_1_bss_A0D4) \
    X(lbl_1_bss_A0CC) \
    X(lbl_1_bss_A0A4) \
    X(lbl_1_bss_A07C) \
    X(lbl_1_bss_A060) \
    X(lbl_1_bss_38) \
    X(lbl_1_bss_34) \
    X(lbl_1_bss_28) \
    X(lbl_1_bss_24) \
    X(lbl_1_bss_20) \
    X(lbl_1_bss_1C) \
    X(lbl_1_bss_18) \
    X(lbl_1_bss_14) \
    X(lbl_1_bss_10) \
    X(lbl_1_bss_0)
#define MP6_M614_MAIN_DATA(X) \
    X(lbl_1_data_0) \
    X(lbl_1_data_4) \
    X(lbl_1_data_8) \
    X(lbl_1_data_C) \
    X(lbl_1_data_10) \
    X(lbl_1_data_14) \
    X(lbl_1_data_18) \
    X(lbl_1_data_40) \
    X(lbl_1_data_5C) \
    X(lbl_1_data_68) \
    X(lbl_1_data_74) \
    X(lbl_1_data_80) \
    X(lbl_1_data_88) \
    X(lbl_1_data_D0) \
    X(lbl_1_data_114) \
    X(lbl_1_data_120)
MP6_REL_RESET_DEFINE(mp6_m614_main_reset, MP6_M614_MAIN_BSS, MP6_M614_MAIN_DATA)

void mp6_m614_reset(void)
{
    mp6_m614_main_reset();
}
