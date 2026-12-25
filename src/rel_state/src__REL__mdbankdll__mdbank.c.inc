#include "mp6_rel_state.h"
#define MP6_MDBANK_MDBANK_BSS(X) \
    X(lbl_1_bss_19F0) \
    X(lbl_1_bss_19EC) \
    X(lbl_1_bss_19EA) \
    X(lbl_1_bss_19E8) \
    X(lbl_1_bss_1998) \
    X(lbl_1_bss_1994) \
    X(lbl_1_bss_198C) \
    X(lbl_1_bss_1988) \
    X(lbl_1_bss_1958) \
    X(lbl_1_bss_194E) \
    X(lbl_1_bss_1938) \
    X(lbl_1_bss_1930) \
    X(lbl_1_bss_18A0) \
    X(lbl_1_bss_179C) \
    X(lbl_1_bss_175C) \
    X(lbl_1_bss_171C) \
    X(lbl_1_bss_1710) \
    X(lbl_1_bss_1700) \
    X(lbl_1_bss_300) \
    X(lbl_1_bss_210) \
    X(lbl_1_bss_204) \
    X(lbl_1_bss_200) \
    X(lbl_1_bss_1C0) \
    X(lbl_1_bss_40) \
    X(lbl_1_bss_34) \
    X(lbl_1_bss_30) \
    X(lbl_1_bss_2C) \
    X(lbl_1_bss_24) \
    X(lbl_1_bss_20) \
    X(lbl_1_bss_1C) \
    X(lbl_1_bss_18) \
    X(lbl_1_bss_14) \
    X(lbl_1_bss_10) \
    X(lbl_1_bss_C) \
    X(lbl_1_bss_8) \
    X(lbl_1_bss_4) \
    X(lbl_1_bss_0)
#define MP6_MDBANK_MDBANK_DATA(X) \
    X(lbl_1_data_0) \
    X(lbl_1_data_4) \
    X(lbl_1_data_34) \
    X(lbl_1_data_3C) \
    X(lbl_1_data_19C) \
    X(lbl_1_data_22C) \
    X(lbl_1_data_90C) \
    X(lbl_1_data_932) \
    X(lbl_1_data_938) \
    X(lbl_1_data_944) \
    X(lbl_1_data_956) \
    X(lbl_1_data_95D) \
    X(lbl_1_data_964) \
    X(lbl_1_data_970) \
    X(lbl_1_data_972) \
    X(lbl_1_data_974) \
    X(lbl_1_data_976) \
    X(lbl_1_data_97E) \
    X(lbl_1_data_985) \
    X(lbl_1_data_98B) \
    X(lbl_1_data_994) \
    X(lbl_1_data_99C) \
    X(lbl_1_data_9A4) \
    X(lbl_1_data_9AC) \
    X(lbl_1_data_9B5) \
    X(lbl_1_data_9BD) \
    X(lbl_1_data_9C5) \
    X(lbl_1_data_9D0) \
    X(lbl_1_data_9DC) \
    X(lbl_1_data_A20)
MP6_REL_RESET_DEFINE(mp6_mdbank_mdbank_reset, MP6_MDBANK_MDBANK_BSS, MP6_MDBANK_MDBANK_DATA)

void mp6_mdbank_reset(void)
{
    mp6_mdbank_mdbank_reset();
}
