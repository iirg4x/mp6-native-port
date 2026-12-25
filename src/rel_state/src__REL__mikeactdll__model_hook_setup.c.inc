#include "mp6_rel_state.h"
#define MP6_MIKEACT_MODEL_HOOK_SETUP_BSS(X) \
    X(lbl_1_bss_F0) \
    X(lbl_1_bss_EC) \
    X(lbl_1_bss_E8)
#define MP6_MIKEACT_MODEL_HOOK_SETUP_DATA(X) \
    X(lbl_1_data_478) \
    X(lbl_1_data_498)
MP6_REL_RESET_DEFINE(mp6_mikeact_model_hook_setup_reset, MP6_MIKEACT_MODEL_HOOK_SETUP_BSS, MP6_MIKEACT_MODEL_HOOK_SETUP_DATA)
