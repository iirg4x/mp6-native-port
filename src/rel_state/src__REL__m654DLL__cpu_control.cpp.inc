#include "mp6_rel_state.h"
#define MP6_STATE_M654DLL_CPU_CONTROL_BSS(X)
#define MP6_STATE_M654DLL_CPU_CONTROL_DATA(X) \
    X(lbl_1_bss_0) \
    X(lbl_1_bss_4)
MP6_REL_RESET_DEFINE(mp6_state_m654DLL_cpu_control_reset, MP6_STATE_M654DLL_CPU_CONTROL_BSS, MP6_STATE_M654DLL_CPU_CONTROL_DATA)
void mp6_state_m654DLL_cpu_control_construct() {
}
void mp6_state_m654DLL_cpu_control_destroy() {
}
