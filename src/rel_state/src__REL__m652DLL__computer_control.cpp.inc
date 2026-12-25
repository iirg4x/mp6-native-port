#include "mp6_rel_state.h"
#define MP6_STATE_M652DLL_COMPUTER_CONTROL_BSS(X) \
    X(lbl_1_bss_14)
#define MP6_STATE_M652DLL_COMPUTER_CONTROL_DATA(X) \
    X(lbl_1_data_0)
MP6_REL_RESET_DEFINE(mp6_state_m652DLL_computer_control_reset, MP6_STATE_M652DLL_COMPUTER_CONTROL_BSS, MP6_STATE_M652DLL_COMPUTER_CONTROL_DATA)
void mp6_state_m652DLL_computer_control_construct() {
}
void mp6_state_m652DLL_computer_control_destroy() {
}
