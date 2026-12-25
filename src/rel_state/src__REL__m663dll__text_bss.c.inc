#include "mp6_rel_state.h"
#define MP6_M663_TEXT_BSS_BSS(X) \
    X(lbl_1_bss_15A8) \
    X(lbl_1_bss_15A0) \
    X(lbl_1_bss_1428) \
    X(lbl_1_bss_13EC) \
    X(lbl_1_bss_139C) \
    X(lbl_1_bss_1378) \
    X(lbl_1_bss_1368) \
    X(lbl_1_bss_750) \
    X(lbl_1_bss_688) \
    X(lbl_1_bss_4F0) \
    X(lbl_1_bss_424) \
    X(lbl_1_bss_418) \
    X(lbl_1_bss_378) \
    X(lbl_1_bss_350) \
    X(lbl_1_bss_120) \
    X(lbl_1_bss_0)
#define MP6_M663_TEXT_BSS_DATA(X)
MP6_REL_RESET_DEFINE(mp6_m663_text_bss_reset, MP6_M663_TEXT_BSS_BSS, MP6_M663_TEXT_BSS_DATA)
