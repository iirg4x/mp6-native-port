#include "mp6_rel_state.h"
#define MP6_STATE_M655DLL_ROPE_BSS(X)
#define MP6_STATE_M655DLL_ROPE_DATA(X) \
    X(timeLimit)
MP6_REL_RESET_DEFINE(mp6_state_m655DLL_rope_reset, MP6_STATE_M655DLL_ROPE_BSS, MP6_STATE_M655DLL_ROPE_DATA)
void mp6_state_m655DLL_rope_construct() {
}
void mp6_state_m655DLL_rope_destroy() {
}
