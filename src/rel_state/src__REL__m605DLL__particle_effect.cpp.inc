#include "mp6_rel_state.h"
#define MP6_STATE_M605DLL_PARTICLE_EFFECT_BSS(X)
#define MP6_STATE_M605DLL_PARTICLE_EFFECT_DATA(X) \
    X(gravityAcceleration) \
    X(gravityPerFrame)
MP6_REL_RESET_DEFINE(mp6_state_m605DLL_particle_effect_reset, MP6_STATE_M605DLL_PARTICLE_EFFECT_BSS, MP6_STATE_M605DLL_PARTICLE_EFFECT_DATA)
void mp6_state_m605DLL_particle_effect_construct() {
}
void mp6_state_m605DLL_particle_effect_destroy() {
}
