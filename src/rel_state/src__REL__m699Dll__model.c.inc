#include "mp6_rel_state.h"
#define MP6_M699_MODEL_BSS(X) \
    X(lbl_1_bss_A1C) \
    X(lbl_1_bss_9BC) \
    X(lbl_1_bss_9B8) \
    X(lbl_1_bss_7B8) \
    X(lbl_1_bss_4C4) \
    X(lbl_1_bss_4C0)
#define MP6_M699_MODEL_DATA(X) \
    X(lbl_1_data_688) \
    X(lbl_1_data_7C0) \
    X(lbl_1_data_8B0) \
    X(lbl_1_data_9A0) \
    X(lbl_1_data_A90) \
    X(lbl_1_data_B80) \
    X(lbl_1_data_BA4) \
    X(lbl_1_data_BB0) \
    X(lbl_1_data_BBC) \
    X(lbl_1_data_D74) \
    X(lbl_1_data_D88) \
    X(lbl_1_data_D98) \
    X(lbl_1_data_DA4) \
    X(lbl_1_data_DB0) \
    X(lbl_1_data_DDC) \
    X(lbl_1_data_DEE) \
    X(lbl_1_data_E00) \
    X(lbl_1_data_E50)
MP6_REL_RESET_DEFINE(mp6_m699_model_reset, MP6_M699_MODEL_BSS, MP6_M699_MODEL_DATA)
