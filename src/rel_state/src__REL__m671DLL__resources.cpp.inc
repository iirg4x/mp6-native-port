#include "mp6_rel_state.h"
#define MP6_STATE_M671DLL_RESOURCES_BSS(X)
#define MP6_STATE_M671DLL_RESOURCES_DATA(X) \
    X(lbl_1_data_298) \
    X(lbl_1_data_2C8)
MP6_REL_RESET_DEFINE(mp6_state_m671DLL_resources_reset, MP6_STATE_M671DLL_RESOURCES_BSS, MP6_STATE_M671DLL_RESOURCES_DATA)
void mp6_state_m671DLL_resources_construct() {
}
void mp6_state_m671DLL_resources_destroy() {
}
