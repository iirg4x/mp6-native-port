#include "mp6_rel_state.h"
#define MP6_M647_MAIN_BSS(X) \
    X(lbl_1_bss_4) \
    X(lbl_1_bss_0)
#define MP6_M647_MAIN_DATA(X) \
    X(lbl_1_data_0)
MP6_REL_RESET_DEFINE(mp6_m647_main_reset, MP6_M647_MAIN_BSS, MP6_M647_MAIN_DATA)

void mp6_m647_game_reset(void);
void mp6_m647_activity_reset(void);
void mp6_m647_particle_reset(void);
void mp6_m647_reset(void)
{
    mp6_m647_main_reset();
    mp6_m647_game_reset();
    mp6_m647_activity_reset();
    mp6_m647_particle_reset();
}
