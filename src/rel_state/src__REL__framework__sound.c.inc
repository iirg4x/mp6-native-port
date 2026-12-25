#include "mp6_rel_state.h"
#define MP6_STATE_FRAMEWORK_SOUND_BSS(X)
#define MP6_STATE_FRAMEWORK_SOUND_DATA(X) \
    X(soundCameraParams) \
    X(soundVolumeCurve)
MP6_REL_RESET_DEFINE(mp6_state_framework_sound_reset, MP6_STATE_FRAMEWORK_SOUND_BSS, MP6_STATE_FRAMEWORK_SOUND_DATA)
void mp6_state_framework_sound_construct() {
}
void mp6_state_framework_sound_destroy() {
}
