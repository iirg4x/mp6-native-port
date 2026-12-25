#include "mp6_rel_state.h"
#define MP6_M641_PLAYER_BSS(X) \
    X(lbl_1_bss_590) \
    X(lbl_1_bss_560)
#define MP6_M641_PLAYER_DATA(X) \
    X(lbl_1_data_2A8) \
    X(lbl_1_data_2DC) \
    X(lbl_1_data_33C) \
    X(lbl_1_data_344) \
    X(lbl_1_data_424) \
    X(lbl_1_data_464) \
    X(lbl_1_data_46C) \
    X(lbl_1_data_474)
MP6_REL_RESET_DEFINE(mp6_m641_player_reset, MP6_M641_PLAYER_BSS, MP6_M641_PLAYER_DATA)
