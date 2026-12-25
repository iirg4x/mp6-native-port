#include "mp6_rel_state.h"
#define MP6_STATE_FRAMEWORK_CHARA_MOTION_BSS(X)
#define MP6_STATE_FRAMEWORK_CHARA_MOTION_DATA(X) \
    X(characterMotionNames)
MP6_REL_RESET_DEFINE(mp6_state_framework_chara_motion_reset, MP6_STATE_FRAMEWORK_CHARA_MOTION_BSS, MP6_STATE_FRAMEWORK_CHARA_MOTION_DATA)
void mp6_state_framework_chara_motion_construct() {
}
void mp6_state_framework_chara_motion_destroy() {
}
