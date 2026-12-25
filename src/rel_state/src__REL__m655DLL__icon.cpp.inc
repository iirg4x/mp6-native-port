#include "mp6_rel_state.h"
#define MP6_STATE_M655DLL_ICON_BSS(X)
#define MP6_STATE_M655DLL_ICON_DATA(X) \
    X(timeLimit) \
    X(icon_pos)
MP6_REL_RESET_DEFINE(mp6_state_m655DLL_icon_reset, MP6_STATE_M655DLL_ICON_BSS, MP6_STATE_M655DLL_ICON_DATA)
void mp6_state_m655DLL_icon_construct() {
}
void mp6_state_m655DLL_icon_destroy() {
}
