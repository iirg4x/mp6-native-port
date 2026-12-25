#include "mp6_rel_state.h"
#define MP6_M636_PATTERN_BSS(X)
#define MP6_M636_PATTERN_DATA(X) \
    X(lbl_1_data_140)
MP6_REL_RESET_DEFINE(mp6_m636_pattern_reset, MP6_M636_PATTERN_BSS, MP6_M636_PATTERN_DATA)
