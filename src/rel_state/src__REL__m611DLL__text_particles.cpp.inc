#include "mp6_rel_state.h"
#define MP6_STATE_M611DLL_TEXT_PARTICLES_BSS(X) \
    X(lbl_1_bss_184)
#define MP6_STATE_M611DLL_TEXT_PARTICLES_DATA(X) \
    X(introDelay) \
    X(startDelay) \
    X(finishDelay)
MP6_REL_RESET_DEFINE(mp6_state_m611DLL_text_particles_reset, MP6_STATE_M611DLL_TEXT_PARTICLES_BSS, MP6_STATE_M611DLL_TEXT_PARTICLES_DATA)
void mp6_state_m611DLL_text_particles_construct() {
    MP6_REL_OBJECT_CONSTRUCT(lbl_1_bss_194)
}
void mp6_state_m611DLL_text_particles_destroy() {
    MP6_REL_OBJECT_DESTROY(lbl_1_bss_194)
}
