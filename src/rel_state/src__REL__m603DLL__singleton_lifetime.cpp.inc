#include "mp6_rel_state.h"
#define MP6_STATE_M603DLL_SINGLETON_LIFETIME_BSS(X) \
    X(lbl_1_bss_40) \
    X(lbl_1_bss_50)
#define MP6_STATE_M603DLL_SINGLETON_LIFETIME_DATA(X)
MP6_REL_RESET_DEFINE(mp6_state_m603DLL_singleton_lifetime_reset, MP6_STATE_M603DLL_SINGLETON_LIFETIME_BSS, MP6_STATE_M603DLL_SINGLETON_LIFETIME_DATA)
void mp6_state_m603DLL_singleton_lifetime_construct() {
}
void mp6_state_m603DLL_singleton_lifetime_destroy() {
}
