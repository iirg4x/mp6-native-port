#include "mp6_rel_state.h"
#define MP6_STATE_M672DLL_MODULE_SETUP_BSS(X)
#define MP6_STATE_M672DLL_MODULE_SETUP_DATA(X) \
    X(introDelay) \
    X(startDelay) \
    X(finishDelay)
MP6_REL_RESET_DEFINE(mp6_state_m672DLL_module_setup_reset, MP6_STATE_M672DLL_MODULE_SETUP_BSS, MP6_STATE_M672DLL_MODULE_SETUP_DATA)
void mp6_state_m672DLL_module_setup_construct() {
}
void mp6_state_m672DLL_module_setup_destroy() {
}
