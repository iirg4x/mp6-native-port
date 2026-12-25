#include "mp6_rel_state.h"
#define MP6_STATE_M603DLL_ZAKO_BSS(X)
#define MP6_STATE_M603DLL_ZAKO_DATA(X) \
    X(introDelay) \
    X(startDelay) \
    X(finishDelay)
MP6_REL_RESET_DEFINE(mp6_state_m603DLL_zako_reset, MP6_STATE_M603DLL_ZAKO_BSS, MP6_STATE_M603DLL_ZAKO_DATA)
void mp6_state_m603DLL_zako_construct() {
}
void mp6_state_m603DLL_zako_destroy() {
}
