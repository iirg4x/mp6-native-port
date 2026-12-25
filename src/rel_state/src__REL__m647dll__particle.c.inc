#include "mp6_rel_state.h"
#define MP6_M647_PARTICLE_BSS(X) \
    X(lbl_1_bss_364) \
    X(lbl_1_bss_358)
#define MP6_M647_PARTICLE_DATA(X) \
    X(lbl_1_data_5A8)
MP6_REL_RESET_DEFINE(mp6_m647_particle_reset, MP6_M647_PARTICLE_BSS, MP6_M647_PARTICLE_DATA)
