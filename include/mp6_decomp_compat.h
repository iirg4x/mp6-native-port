#ifndef MP6_DECOMP_COMPAT_H
#define MP6_DECOMP_COMPAT_H

/* The new datadir_enum.h retains the directory indices, but no longer
 * generates the shifted DATA_* values from datadir_table.h. */
#define DATA_filesel (_filesel << 16)
#define DATA_title (_title << 16)
#define DATA_mdparty (_mdparty << 16)
#define DATA_m618 (_m618 << 16)
#define DATA_m627 (_m627 << 16)
#define DATA_m632 (_m632 << 16)
#define DATA_mdmic (_mdmic << 16)
#define DATA_mdsing (_mdsing << 16)

/* These old names were replaced by literals upstream. */
#define MBNO_WORLD_1 0
#define FLAG_BOARD_SAVEINIT 0x10000
#define FLAG_BOARD_DEBUG 0x20001

#define MSMSE MSM_SE

#endif /* MP6_DECOMP_COMPAT_H */
