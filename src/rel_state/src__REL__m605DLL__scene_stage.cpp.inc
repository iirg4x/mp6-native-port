#include "mp6_rel_state.h"
#define MP6_STATE_M605DLL_SCENE_STAGE_BSS(X) \
    X(attachmentStep) \
    X(bridgeCollapsing) \
    X(bridgeSound)
#define MP6_STATE_M605DLL_SCENE_STAGE_DATA(X) \
    X(lbl_1_data_198) \
    X(bridgeSoundPending) \
    X(plankSoundPending)
MP6_REL_RESET_DEFINE(mp6_state_m605DLL_scene_stage_reset, MP6_STATE_M605DLL_SCENE_STAGE_BSS, MP6_STATE_M605DLL_SCENE_STAGE_DATA)
void mp6_state_m605DLL_scene_stage_construct() {
}
void mp6_state_m605DLL_scene_stage_destroy() {
}
