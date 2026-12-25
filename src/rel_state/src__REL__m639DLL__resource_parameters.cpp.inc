#include "mp6_rel_state.h"
#define MP6_STATE_M639DLL_RESOURCE_PARAMETERS_BSS(X) \
    X(lbl_1_bss_C8) \
    X(lbl_1_bss_CC)
#define MP6_STATE_M639DLL_RESOURCE_PARAMETERS_DATA(X)
MP6_REL_RESET_DEFINE(mp6_state_m639DLL_resource_parameters_reset, MP6_STATE_M639DLL_RESOURCE_PARAMETERS_BSS, MP6_STATE_M639DLL_RESOURCE_PARAMETERS_DATA)
void mp6_state_m639DLL_resource_parameters_construct() {
}
void mp6_state_m639DLL_resource_parameters_destroy() {
}
