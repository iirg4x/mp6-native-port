#include "mp6_rel_state.h"
#define MP6_M636_SEQUENCE_BSS(X)
#define MP6_M636_SEQUENCE_DATA(X) \
    X(lbl_1_data_0)
MP6_REL_RESET_DEFINE(mp6_m636_sequence_reset, MP6_M636_SEQUENCE_BSS, MP6_M636_SEQUENCE_DATA)
