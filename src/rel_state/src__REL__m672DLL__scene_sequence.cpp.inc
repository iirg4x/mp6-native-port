#include "mp6_rel_state.h"
#define MP6_STATE_M672DLL_SCENE_SEQUENCE_BSS(X)
#define MP6_STATE_M672DLL_SCENE_SEQUENCE_DATA(X) \
    X(introDelay) \
    X(startDelay) \
    X(finishDelay)
MP6_REL_RESET_DEFINE(mp6_state_m672DLL_scene_sequence_reset, MP6_STATE_M672DLL_SCENE_SEQUENCE_BSS, MP6_STATE_M672DLL_SCENE_SEQUENCE_DATA)
void mp6_state_m672DLL_scene_sequence_construct() {
}
void mp6_state_m672DLL_scene_sequence_destroy() {
}
