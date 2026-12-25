#include "mp6_rel_state.h"
#define MP6_STATE_M648DLL_FIRST_LIST_OBJECT_BSS(X)
#define MP6_STATE_M648DLL_FIRST_LIST_OBJECT_DATA(X) \
    X(introDelay) \
    X(startDelay) \
    X(finishDelay)
MP6_REL_RESET_DEFINE(mp6_state_m648DLL_first_list_object_reset, MP6_STATE_M648DLL_FIRST_LIST_OBJECT_BSS, MP6_STATE_M648DLL_FIRST_LIST_OBJECT_DATA)
void mp6_state_m648DLL_first_list_object_construct() {
    MP6_REL_OBJECT_CONSTRUCT(lbl_1_bss_18)
}
void mp6_state_m648DLL_first_list_object_destroy() {
    MP6_REL_OBJECT_DESTROY(lbl_1_bss_18)
}
