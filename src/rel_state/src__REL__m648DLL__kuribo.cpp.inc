#include "mp6_rel_state.h"
#define MP6_STATE_M648DLL_KURIBO_BSS(X)
#define MP6_STATE_M648DLL_KURIBO_DATA(X) \
    X(introDelay) \
    X(startDelay) \
    X(finishDelay) \
    X(lbl_1_bss_D4)
MP6_REL_RESET_DEFINE(mp6_state_m648DLL_kuribo_reset, MP6_STATE_M648DLL_KURIBO_BSS, MP6_STATE_M648DLL_KURIBO_DATA)
void mp6_state_m648DLL_kuribo_construct() {
    MP6_REL_OBJECT_CONSTRUCT(lbl_1_bss_26C)
}
void mp6_state_m648DLL_kuribo_destroy() {
    MP6_REL_OBJECT_DESTROY(lbl_1_bss_26C)
}
