#include "mp6_rel_state.h"
#define MP6_STATE_M653DLL_PARTICLE_EFFECTS_BSS(X)
#define MP6_STATE_M653DLL_PARTICLE_EFFECTS_DATA(X) \
    X(lbl_1_data_2D0) \
    X(lbl_1_bss_C0)
MP6_REL_RESET_DEFINE(mp6_state_m653DLL_particle_effects_reset, MP6_STATE_M653DLL_PARTICLE_EFFECTS_BSS, MP6_STATE_M653DLL_PARTICLE_EFFECTS_DATA)
void mp6_state_m653DLL_particle_effects_construct() {
}
void mp6_state_m653DLL_particle_effects_destroy() {
}
