#include "mp6_rel_state.h"
#define MP6_M641_MAIN_BSS(X) \
    X(lbl_1_bss_7E4) \
    X(lbl_1_bss_7E0) \
    X(lbl_1_bss_7DE) \
    X(lbl_1_bss_7DC) \
    X(lbl_1_bss_7D8)
#define MP6_M641_MAIN_DATA(X) \
    X(lbl_1_data_4B0)
MP6_REL_RESET_DEFINE(mp6_m641_main_reset, MP6_M641_MAIN_BSS, MP6_M641_MAIN_DATA)

void mp6_m641_player_reset(void);
void mp6_m641_score_reset(void);
void mp6_m641_stage_reset(void);
void mp6_m641_reset(void)
{
    mp6_m641_main_reset();
    mp6_m641_player_reset();
    mp6_m641_score_reset();
    mp6_m641_stage_reset();
}
