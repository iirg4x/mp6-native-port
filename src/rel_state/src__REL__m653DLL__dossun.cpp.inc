#include "mp6_rel_state.h"
#define MP6_STATE_M653DLL_DOSSUN_BSS(X)
#define MP6_STATE_M653DLL_DOSSUN_DATA(X) \
    X(lbl_1_data_120) \
    X(lbl_1_bss_38)
MP6_REL_RESET_DEFINE(mp6_state_m653DLL_dossun_reset, MP6_STATE_M653DLL_DOSSUN_BSS, MP6_STATE_M653DLL_DOSSUN_DATA)
void mp6_state_m653DLL_dossun_construct() {
}
void mp6_state_m653DLL_dossun_destroy() {
}
