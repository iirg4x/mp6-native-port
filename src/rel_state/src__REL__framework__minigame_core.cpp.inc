#include "mp6_rel_state.h"
#define MP6_STATE_FRAMEWORK_MINIGAME_CORE_BSS(X)
#define MP6_STATE_FRAMEWORK_MINIGAME_CORE_DATA(X) \
    X(introDelay) \
    X(startDelay) \
    X(finishDelay)
MP6_REL_RESET_DEFINE(mp6_state_framework_minigame_core_reset, MP6_STATE_FRAMEWORK_MINIGAME_CORE_BSS, MP6_STATE_FRAMEWORK_MINIGAME_CORE_DATA)
void mp6_state_framework_minigame_core_construct() {
}
void mp6_state_framework_minigame_core_destroy() {
}
