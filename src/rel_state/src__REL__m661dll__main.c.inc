#include "mp6_rel_state.h"
#define MP6_M661_MAIN_BSS(X) \
    X(lbl_1_bss_31C0) \
    X(lbl_1_bss_3078) \
    X(lbl_1_bss_303C) \
    X(lbl_1_bss_2FEC) \
    X(lbl_1_bss_2FE4) \
    X(lbl_1_bss_1E3C) \
    X(lbl_1_bss_1D7C) \
    X(lbl_1_bss_1C04) \
    X(lbl_1_bss_196C) \
    X(lbl_1_bss_1960) \
    X(lbl_1_bss_1870) \
    X(lbl_1_bss_10) \
    X(lbl_1_bss_0)
#define MP6_M661_MAIN_DATA(X) \
    X(lbl_1_data_0) \
    X(lbl_1_data_F6)
MP6_REL_RESET_DEFINE(mp6_m661_main_reset, MP6_M661_MAIN_BSS, MP6_M661_MAIN_DATA)

void mp6_m661_object_setup_reset(void);
void mp6_m661_player_paths_reset(void);
void mp6_m661_sound_reset(void);
void mp6_m661_reset(void)
{
    mp6_m661_main_reset();
    mp6_m661_object_setup_reset();
    mp6_m661_player_paths_reset();
    mp6_m661_sound_reset();
}
