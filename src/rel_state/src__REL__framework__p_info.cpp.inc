#include "mp6_rel_state.h"
#define MP6_STATE_FRAMEWORK_P_INFO_BSS(X)
#define MP6_STATE_FRAMEWORK_P_INFO_DATA(X) \
    X(rumbleEnabled)
MP6_REL_RESET_DEFINE(mp6_state_framework_p_info_reset, MP6_STATE_FRAMEWORK_P_INFO_BSS, MP6_STATE_FRAMEWORK_P_INFO_DATA)
void mp6_state_framework_p_info_construct() {
}
void mp6_state_framework_p_info_destroy() {
}
