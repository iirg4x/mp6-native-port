#include "mp6_rel_state.h"
#define MP6_STATE_M624DLL_MODULE_LIFETIME_BSS(X)
#define MP6_STATE_M624DLL_MODULE_LIFETIME_DATA(X) \
    X(introDelay) \
    X(startDelay) \
    X(finishDelay) \
    X(timeLimit) \
    X(gravity)
MP6_REL_RESET_DEFINE(mp6_state_m624DLL_module_lifetime_reset, MP6_STATE_M624DLL_MODULE_LIFETIME_BSS, MP6_STATE_M624DLL_MODULE_LIFETIME_DATA)
void mp6_state_m624DLL_module_lifetime_construct() {
}
void mp6_state_m624DLL_module_lifetime_destroy() {
}
