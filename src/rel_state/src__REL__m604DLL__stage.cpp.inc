#include "mp6_rel_state.h"
#define MP6_STATE_M604DLL_STAGE_BSS(X) \
    X(wideCards) \
    X(wideBanks)
#define MP6_STATE_M604DLL_STAGE_DATA(X)
MP6_REL_RESET_DEFINE(mp6_state_m604DLL_stage_reset, MP6_STATE_M604DLL_STAGE_BSS, MP6_STATE_M604DLL_STAGE_DATA)
void mp6_state_m604DLL_stage_construct() {
}
void mp6_state_m604DLL_stage_destroy() {
}
