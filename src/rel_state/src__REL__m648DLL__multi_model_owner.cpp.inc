#include "mp6_rel_state.h"
#define MP6_STATE_M648DLL_MULTI_MODEL_OWNER_BSS(X)
#define MP6_STATE_M648DLL_MULTI_MODEL_OWNER_DATA(X) \
    X(introDelay) \
    X(startDelay) \
    X(finishDelay) \
    X(lbl_1_data_11E)
MP6_REL_RESET_DEFINE(mp6_state_m648DLL_multi_model_owner_reset, MP6_STATE_M648DLL_MULTI_MODEL_OWNER_BSS, MP6_STATE_M648DLL_MULTI_MODEL_OWNER_DATA)
void mp6_state_m648DLL_multi_model_owner_construct() {
    MP6_REL_OBJECT_CONSTRUCT(lbl_1_bss_C0)
}
void mp6_state_m648DLL_multi_model_owner_destroy() {
    MP6_REL_OBJECT_DESTROY(lbl_1_bss_C0)
}
