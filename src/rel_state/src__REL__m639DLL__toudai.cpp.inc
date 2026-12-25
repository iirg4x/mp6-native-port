#include "mp6_rel_state.h"
#define MP6_STATE_M639DLL_TOUDAI_BSS(X)
#define MP6_STATE_M639DLL_TOUDAI_DATA(X) \
    X(timeLimit) \
    X(closingTime) \
    X(gravity) \
    X(lbl_1_data_508) \
    X(lbl_1_data_5B8)
MP6_REL_RESET_DEFINE(mp6_state_m639DLL_toudai_reset, MP6_STATE_M639DLL_TOUDAI_BSS, MP6_STATE_M639DLL_TOUDAI_DATA)
void mp6_state_m639DLL_toudai_construct() {
}
void mp6_state_m639DLL_toudai_destroy() {
}
