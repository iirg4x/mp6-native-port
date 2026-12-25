/* The player supplies these graphics at run time. This file and the
 * executable contain the layout and empty storage only. */
#ifndef MP6_DISC_ART_H
#define MP6_DISC_ART_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MP6_DISC_ART_FILE "sys/visuals-v1.bin"
#define MP6_ART(source, name, offset, bytes) extern unsigned char name[bytes];
#include "mp6_disc_art.def"
#undef MP6_ART

enum {
    MP6_DISC_ART_BYTES = 0
#define MP6_ART(source, name, offset, bytes) + bytes
#include "mp6_disc_art.def"
#undef MP6_ART
};

/* A raw image needs a complete DOL header before its metadata can be read. */
int mp6_disc_art_check_header(const unsigned char *header, size_t size, size_t available);

/* Importers read into caller-owned buffers, never into the running game. */
int mp6_disc_art_pack(unsigned char *out, const void *dol, size_t dol_size,
                      const void *rel, size_t rel_size);
int mp6_disc_art_read(const char *root, unsigned char *out); /* NULL checks availability */
int mp6_disc_art_load(const char *root);
int mp6_dvd_load_art(void);

#ifdef __cplusplus
}
#endif
#endif
