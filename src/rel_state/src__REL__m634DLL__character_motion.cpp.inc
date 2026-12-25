#include "mp6_rel_state.h"
#define MP6_STATE_M634DLL_CHARACTER_MOTION_BSS(X) \
    X(sequenceCount)
#define MP6_STATE_M634DLL_CHARACTER_MOTION_DATA(X)
MP6_REL_RESET_DEFINE(mp6_state_m634DLL_character_motion_reset, MP6_STATE_M634DLL_CHARACTER_MOTION_BSS, MP6_STATE_M634DLL_CHARACTER_MOTION_DATA)
void mp6_state_m634DLL_character_motion_construct() {
}
void mp6_state_m634DLL_character_motion_destroy() {
}
