#include "mp6_rel_state.h"
#define MP6_STATE_M623DLL_PARTICLE_EFFECTS_BSS(X)
#define MP6_STATE_M623DLL_PARTICLE_EFFECTS_DATA(X)
MP6_REL_RESET_DEFINE(mp6_state_m623DLL_particle_effects_reset, MP6_STATE_M623DLL_PARTICLE_EFFECTS_BSS, MP6_STATE_M623DLL_PARTICLE_EFFECTS_DATA)
void mp6_state_m623DLL_particle_effects_construct() {
    MP6_REL_OBJECT_CONSTRUCT(lbl_1_bss_48C)
    MP6_REL_OBJECT_CONSTRUCT(lbl_1_bss_4A0)
    MP6_REL_OBJECT_CONSTRUCT(lbl_1_bss_4B4)
}
void mp6_state_m623DLL_particle_effects_destroy() {
    MP6_REL_OBJECT_DESTROY(lbl_1_bss_4B4)
    MP6_REL_OBJECT_DESTROY(lbl_1_bss_4A0)
    MP6_REL_OBJECT_DESTROY(lbl_1_bss_48C)
}
