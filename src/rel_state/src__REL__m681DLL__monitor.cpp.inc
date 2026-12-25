#include "mp6_rel_state.h"
#define MP6_STATE_M681DLL_MONITOR_BSS(X)
#define MP6_STATE_M681DLL_MONITOR_DATA(X) \
    X(timeLimit) \
    X(gravity)
MP6_REL_RESET_DEFINE(mp6_state_m681DLL_monitor_reset, MP6_STATE_M681DLL_MONITOR_BSS, MP6_STATE_M681DLL_MONITOR_DATA)
void mp6_state_m681DLL_monitor_construct() {
}
void mp6_state_m681DLL_monitor_destroy() {
}
