#include "mp6_rel_state.h"
#define MP6_M607_MINIGAME_BSS(X) \
    X(lbl_1_bss_4C) \
    X(lbl_1_bss_24) \
    X(lbl_1_bss_20) \
    X(lbl_1_bss_10) \
    X(lbl_1_bss_C) \
    X(lbl_1_bss_8)
#define MP6_M607_MINIGAME_DATA(X) \
    X(lbl_1_data_28) \
    X(lbl_1_data_48) \
    X(lbl_1_data_6C) \
    X(lbl_1_data_7C) \
    X(lbl_1_data_90) \
    X(lbl_1_data_A4) \
    X(lbl_1_data_D4) \
    X(lbl_1_data_104) \
    X(lbl_1_data_110) \
    X(lbl_1_data_140) \
    X(lbl_1_data_150) \
    X(lbl_1_data_160) \
    X(lbl_1_data_170) \
    X(lbl_1_data_183)
MP6_REL_RESET_DEFINE(mp6_m607_minigame_reset, MP6_M607_MINIGAME_BSS, MP6_M607_MINIGAME_DATA)

void mp6_m607_prolog_reset(void);
void mp6_m607_reset(void)
{
    mp6_m607_minigame_reset();
    mp6_m607_prolog_reset();
}
