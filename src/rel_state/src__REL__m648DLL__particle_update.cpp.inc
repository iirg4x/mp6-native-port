#include "mp6_rel_state.h"
#define MP6_STATE_M648DLL_PARTICLE_UPDATE_BSS(X)
#define MP6_STATE_M648DLL_PARTICLE_UPDATE_DATA(X) \
    X(lbl_1_bss_288) \
    X(lbl_1_bss_414)
MP6_REL_RESET_DEFINE(mp6_state_m648DLL_particle_update_reset, MP6_STATE_M648DLL_PARTICLE_UPDATE_BSS, MP6_STATE_M648DLL_PARTICLE_UPDATE_DATA)
void mp6_state_m648DLL_particle_update_construct() {
    MP6_REL_OBJECT_CONSTRUCT(lbl_1_bss_5AC)
    MP6_REL_OBJECT_CONSTRUCT(lbl_1_bss_5C0)
    MP6_REL_OBJECT_CONSTRUCT(lbl_1_bss_5D4)
}
void mp6_state_m648DLL_particle_update_destroy() {
    MP6_REL_OBJECT_DESTROY(lbl_1_bss_5D4)
    MP6_REL_OBJECT_DESTROY(lbl_1_bss_5C0)
    MP6_REL_OBJECT_DESTROY(lbl_1_bss_5AC)
}
