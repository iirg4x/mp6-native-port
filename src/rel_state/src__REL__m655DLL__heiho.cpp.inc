#include "mp6_rel_state.h"
#define MP6_STATE_M655DLL_HEIHO_BSS(X)
#define MP6_STATE_M655DLL_HEIHO_DATA(X) \
    X(timeLimit)
MP6_REL_RESET_DEFINE(mp6_state_m655DLL_heiho_reset, MP6_STATE_M655DLL_HEIHO_BSS, MP6_STATE_M655DLL_HEIHO_DATA)
void mp6_state_m655DLL_heiho_construct() {
}
void mp6_state_m655DLL_heiho_destroy() {
}
