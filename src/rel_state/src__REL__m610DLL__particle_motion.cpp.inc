#include "mp6_rel_state.h"
#define MP6_STATE_M610DLL_PARTICLE_MOTION_BSS(X)
#define MP6_STATE_M610DLL_PARTICLE_MOTION_DATA(X) \
    X(gravityAcceleration) \
    X(gravityPerFrame)
MP6_REL_RESET_DEFINE(mp6_state_m610DLL_particle_motion_reset, MP6_STATE_M610DLL_PARTICLE_MOTION_BSS, MP6_STATE_M610DLL_PARTICLE_MOTION_DATA)
void mp6_state_m610DLL_particle_motion_construct() {
}
void mp6_state_m610DLL_particle_motion_destroy() {
}
