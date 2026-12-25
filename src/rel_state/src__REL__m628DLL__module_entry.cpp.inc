#include "mp6_rel_state.h"
#define MP6_STATE_M628DLL_MODULE_ENTRY_BSS(X)
#define MP6_STATE_M628DLL_MODULE_ENTRY_DATA(X) \
    X(twoSeconds) \
    X(threeAndHalfSecondsA) \
    X(threeAndHalfSecondsB)
MP6_REL_RESET_DEFINE(mp6_state_m628DLL_module_entry_reset, MP6_STATE_M628DLL_MODULE_ENTRY_BSS, MP6_STATE_M628DLL_MODULE_ENTRY_DATA)
void mp6_state_m628DLL_module_entry_construct() {
}
void mp6_state_m628DLL_module_entry_destroy() {
}
