/* Read the small set of disc graphics used outside the normal file system.
 * No input is ever mapped or executed. Keep imports transactional: only
 * populate game-visible arrays once every range has been read successfully. */
#include "mp6_disc_art.h"
#include "mp6_path.h"
#include "../content/content_fst_validate.h"
#include "mp6_utf8_file.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "mp6_host_section.h"

#define MP6_ART(source, name, offset, bytes) _Alignas(32) unsigned char name[bytes];
#include "mp6_disc_art.def"
#undef MP6_ART

enum Source { DOL, REL, SOURCES };
static const char *const paths[SOURCES] = {"sys/main.dol", "files/dll/bootDll.rel"};
static const struct ArtRange {
    enum Source source;
    unsigned offset, bytes;
    unsigned char *dest;
} ranges[] = {
#define MP6_ART(source, name, offset, bytes) { source, offset, bytes, name },
#include "mp6_disc_art.def"
#undef MP6_ART
};
#define RANGE_COUNT (sizeof(ranges) / sizeof(ranges[0]))

int mp6_disc_art_check_header(const unsigned char *header, size_t size, size_t available)
{
    if (!header || size < 0x100) return 0;
    size_t end = 0;
    /* Seven text sections and eleven data sections, in disc byte order. */
    for (int i = 0; i < 18; ++i) {
        size_t offset = mp6_content_fst_be32(header + 4 * i);
        size_t length = mp6_content_fst_be32(header + 0x90 + 4 * i);
        if (offset > available || length > available - offset) return 0;
        if (length && offset + length > end) end = offset + length;
    }
    for (size_t i = 0; i < RANGE_COUNT; ++i) {
        const struct ArtRange *r = &ranges[i];
        if (r->source == DOL && end < r->offset + r->bytes) return 0;
    }
    return 1;
}

static int has_graphics(const unsigned char *data)
{
    for (size_t i = 0; i < RANGE_COUNT; ++i) {
        size_t n = ranges[i].bytes, pos = 0;
        while (pos < n && !data[pos]) ++pos;
        if (pos == n) return 0;
        data += n;
    }
    return 1;
}

int mp6_disc_art_pack(unsigned char *out, const void *dol, size_t dol_size,
                      const void *rel, size_t rel_size)
{
    const unsigned char *source[SOURCES] = {dol, rel};
    const size_t size[SOURCES] = {dol_size, rel_size};
    if (!out || !dol || !rel) return 0;
    unsigned char *begin = out;
    for (size_t i = 0; i < RANGE_COUNT; ++i) {
        const struct ArtRange *r = &ranges[i];
        if (r->offset > size[r->source] || r->bytes > size[r->source] - r->offset) return 0;
        memcpy(out, source[r->source] + r->offset, r->bytes);
        out += r->bytes;
    }
    return has_graphics(begin);
}

static FILE *open_region(const char *root, const char *relative, long *size)
{
    char path[1200];
    if (mp6_path_join_checked(path, sizeof(path), root, relative) != 0) return NULL;
    FILE *f = mp6_fopen_utf8(path, "rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) || (*size = ftell(f)) < 0) {
        fclose(f);
        return NULL;
    }
    return f;
}

static int read_graphics(const char *root, unsigned char *out)
{
    if (!root || !*root) return 0;
    long size = 0;
    FILE *f = open_region(root, MP6_DISC_ART_FILE, &size);
    if (f) {
        int ok = size == MP6_DISC_ART_BYTES &&
                 !fseek(f, 0, SEEK_SET) &&
                 fread(out, 1, MP6_DISC_ART_BYTES, f) == MP6_DISC_ART_BYTES;
        fclose(f);
        if (ok) return 1;
    }

    /* Full extracted trees and browser-backed discs need no local cache. */
    for (int src = 0; src < SOURCES; ++src) {
        f = open_region(root, paths[src], &size);
        if (!f) return 0;
        for (size_t i = 0; i < RANGE_COUNT; ++i) {
            const struct ArtRange *r = &ranges[i];
            if ((int)r->source != src) continue;
            if ((unsigned long)size < r->offset + r->bytes ||
                fseek(f, r->offset, SEEK_SET) || fread(out, 1, r->bytes, f) != r->bytes) {
                fclose(f);
                return 0;
            }
            out += r->bytes;
        }
        fclose(f);
    }
    return 1;
}

int mp6_disc_art_read(const char *root, unsigned char *out)
{
    unsigned char *buf = out ? out : malloc(MP6_DISC_ART_BYTES);
    int ok = buf && read_graphics(root, buf) && has_graphics(buf);
    if (!out) free(buf);
    return ok;
}

int mp6_disc_art_load(const char *root)
{
    unsigned char *buf = malloc(MP6_DISC_ART_BYTES);
    if (!buf) return 0;
    int ok = mp6_disc_art_read(root, buf);
    if (ok) {
        const unsigned char *p = buf;
        for (size_t i = 0; i < RANGE_COUNT; ++i) {
            memcpy(ranges[i].dest, p, ranges[i].bytes);
            p += ranges[i].bytes;
        }
    }
    free(buf);
    return ok;
}
