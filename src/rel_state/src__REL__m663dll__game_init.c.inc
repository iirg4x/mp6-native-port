#include "mp6_rel_state.h"
#define MP6_M663_GAME_INIT_BSS(X)
#define MP6_M663_GAME_INIT_DATA(X) \
    X(lbl_1_data_160) \
    X(lbl_1_data_1E4)
MP6_REL_RESET_DEFINE(mp6_m663_game_init_reset, MP6_M663_GAME_INIT_BSS, MP6_M663_GAME_INIT_DATA)

void mp6_m663_main_reset(void);
void mp6_m663_text_bss_reset(void);
void mp6_m663_reset(void)
{
    mp6_m663_game_init_reset();
    mp6_m663_main_reset();
    mp6_m663_text_bss_reset();
}
