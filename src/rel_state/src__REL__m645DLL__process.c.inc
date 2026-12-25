#include "mp6_rel_state.h"
#define MP6_M645_PROCESS_BSS(X) \
    X(lbl_1_bss_0)
#define MP6_M645_PROCESS_DATA(X) \
    X(lbl_1_data_0)
MP6_REL_RESET_DEFINE(mp6_m645_process_reset, MP6_M645_PROCESS_BSS, MP6_M645_PROCESS_DATA)

void mp6_m645_setup_reset(void);
void mp6_m645_reset(void)
{
    mp6_m645_process_reset();
    mp6_m645_setup_reset();
}
