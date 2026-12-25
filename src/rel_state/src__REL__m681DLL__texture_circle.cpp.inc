#include "mp6_rel_state.h"
#define MP6_STATE_M681DLL_TEXTURE_CIRCLE_BSS(X)
#define MP6_STATE_M681DLL_TEXTURE_CIRCLE_DATA(X) \
    X(timeLimit) \
    X(gravity)
MP6_REL_RESET_DEFINE(mp6_state_m681DLL_texture_circle_reset, MP6_STATE_M681DLL_TEXTURE_CIRCLE_BSS, MP6_STATE_M681DLL_TEXTURE_CIRCLE_DATA)
void mp6_state_m681DLL_texture_circle_construct() {
}
void mp6_state_m681DLL_texture_circle_destroy() {
}
