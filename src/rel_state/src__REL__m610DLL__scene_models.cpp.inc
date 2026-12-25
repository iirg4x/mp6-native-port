#include "mp6_rel_state.h"
#define MP6_STATE_M610DLL_SCENE_MODELS_BSS(X) \
    X(nextSegmentSound)
#define MP6_STATE_M610DLL_SCENE_MODELS_DATA(X) \
    X(gravityAcceleration) \
    X(gravityPerFrame) \
    X(lbl_1_data_2E0) \
    X(segmentSoundFrame)
MP6_REL_RESET_DEFINE(mp6_state_m610DLL_scene_models_reset, MP6_STATE_M610DLL_SCENE_MODELS_BSS, MP6_STATE_M610DLL_SCENE_MODELS_DATA)
void mp6_state_m610DLL_scene_models_construct() {
}
void mp6_state_m610DLL_scene_models_destroy() {
}
