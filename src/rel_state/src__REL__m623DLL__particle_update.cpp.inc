#include "mp6_rel_state.h"
#define MP6_STATE_M623DLL_PARTICLE_UPDATE_BSS(X)
#define MP6_STATE_M623DLL_PARTICLE_UPDATE_DATA(X) \
    X(gravityAcceleration) \
    X(gravityPerFrame)
MP6_REL_RESET_DEFINE(mp6_state_m623DLL_particle_update_reset, MP6_STATE_M623DLL_PARTICLE_UPDATE_BSS, MP6_STATE_M623DLL_PARTICLE_UPDATE_DATA)
void mp6_state_m623DLL_particle_update_construct() {
}
void mp6_state_m623DLL_particle_update_destroy() {
}
