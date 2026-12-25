#include "mp6_rel_state.h"
#define MP6_M661_SOUND_BSS(X) \
    X(lbl_1_bss_31C8)
#define MP6_M661_SOUND_DATA(X)
MP6_REL_RESET_DEFINE(mp6_m661_sound_reset, MP6_M661_SOUND_BSS, MP6_M661_SOUND_DATA)
