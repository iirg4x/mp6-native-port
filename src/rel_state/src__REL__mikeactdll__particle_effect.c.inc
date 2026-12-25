#include "mp6_rel_state.h"
#define MP6_MIKEACT_PARTICLE_EFFECT_BSS(X) \
    X(lbl_1_bss_DE) \
    X(lbl_1_bss_D8)
#define MP6_MIKEACT_PARTICLE_EFFECT_DATA(X)
MP6_REL_RESET_DEFINE(mp6_mikeact_particle_effect_reset, MP6_MIKEACT_PARTICLE_EFFECT_BSS, MP6_MIKEACT_PARTICLE_EFFECT_DATA)
