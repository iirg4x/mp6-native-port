#include "mp6_rel_state.h"
#define MP6_STATE_M655DLL_GOAL_BSS(X)
#define MP6_STATE_M655DLL_GOAL_DATA(X) \
    X(timeLimit)
MP6_REL_RESET_DEFINE(mp6_state_m655DLL_goal_reset, MP6_STATE_M655DLL_GOAL_BSS, MP6_STATE_M655DLL_GOAL_DATA)
void mp6_state_m655DLL_goal_construct() {
}
void mp6_state_m655DLL_goal_destroy() {
}
