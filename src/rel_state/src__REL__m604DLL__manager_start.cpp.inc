#include "mp6_rel_state.h"
#define MP6_STATE_M604DLL_MANAGER_START_BSS(X)
#define MP6_STATE_M604DLL_MANAGER_START_DATA(X) \
    X(introDelay) \
    X(startDelay) \
    X(finishDelay)
MP6_REL_RESET_DEFINE(mp6_state_m604DLL_manager_start_reset, MP6_STATE_M604DLL_MANAGER_START_BSS, MP6_STATE_M604DLL_MANAGER_START_DATA)
void mp6_state_m604DLL_manager_start_construct() {
}
void mp6_state_m604DLL_manager_start_destroy() {
}
