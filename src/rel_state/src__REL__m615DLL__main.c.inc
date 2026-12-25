#include "mp6_rel_state.h"
#define MP6_M615_MAIN_BSS(X) \
    X(lbl_1_bss_4) \
    X(lbl_1_bss_0)
#define MP6_M615_MAIN_DATA(X)
MP6_REL_RESET_DEFINE(mp6_m615_main_reset, MP6_M615_MAIN_BSS, MP6_M615_MAIN_DATA)

void mp6_m615_startup_reset(void);
void mp6_m615_game_reset(void);
void mp6_m615_reset(void)
{
    mp6_m615_main_reset();
    mp6_m615_startup_reset();
    mp6_m615_game_reset();
}
