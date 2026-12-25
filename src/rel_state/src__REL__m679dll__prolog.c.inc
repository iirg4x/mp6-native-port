#include "mp6_rel_state.h"
#define MP6_M679_PROLOG_BSS(X) \
    X(lbl_1_bss_0)
#define MP6_M679_PROLOG_DATA(X) \
    X(data_0) \
    X(lbl_1_data_4)
MP6_REL_RESET_DEFINE(mp6_m679_prolog_reset, MP6_M679_PROLOG_BSS, MP6_M679_PROLOG_DATA)

void mp6_m679_maze_reset(void);
void mp6_m679_reset(void)
{
    mp6_m679_prolog_reset();
    mp6_m679_maze_reset();
}
