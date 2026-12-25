#include "mp6_rel_state.h"
#define MP6_STATE_M654DLL_MODULE_ROOT_BSS(X)
#define MP6_STATE_M654DLL_MODULE_ROOT_DATA(X) \
    X(introDelay) \
    X(startDelay) \
    X(finishDelay)
MP6_REL_RESET_DEFINE(mp6_state_m654DLL_module_root_reset, MP6_STATE_M654DLL_MODULE_ROOT_BSS, MP6_STATE_M654DLL_MODULE_ROOT_DATA)
void mp6_state_m654DLL_module_root_construct() {
}
void mp6_state_m654DLL_module_root_destroy() {
}
