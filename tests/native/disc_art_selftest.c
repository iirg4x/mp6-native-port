/* Operates on synthetic input files in a temporary working directory. */
#include "mp6_disc_art.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static unsigned char expected[MP6_DISC_ART_BYTES], actual[MP6_DISC_ART_BYTES];
static unsigned char dol[2416640], rel[94772];

static void read_exact(const char *path, unsigned char *dst, size_t n)
{
    FILE *f = fopen(path, "rb");
    assert(f && fread(dst, 1, n, f) == n && fgetc(f) == EOF);
    assert(fclose(f) == 0);
}

static void write_local(size_t n)
{
    FILE *f = fopen(MP6_DISC_ART_FILE, "wb");
    assert(f && fwrite(expected, 1, n, f) == n);
    assert(fclose(f) == 0);
}

int main(void)
{
    unsigned char header[256] = {0};
    assert(!mp6_disc_art_check_header(header, sizeof(header), sizeof(dol)));
    header[1] = (unsigned char)(sizeof(dol) >> 16);
    header[2] = (unsigned char)((sizeof(dol) - 256) >> 8);
    header[0x92] = 1;
    assert(mp6_disc_art_check_header(header, sizeof(header), sizeof(dol)));
    assert(!mp6_disc_art_check_header(header, sizeof(header) - 1, sizeof(dol)));
    assert(!mp6_disc_art_check_header(header, sizeof(header), sizeof(dol) - 1));
    read_exact("expected", expected, sizeof(expected));
    read_exact("sys/main.dol", dol, sizeof(dol));
    read_exact("files/dll/bootDll.rel", rel, sizeof(rel));
    assert(mp6_disc_art_read(".", NULL));
    assert(mp6_disc_art_read(".", actual));
    assert(!memcmp(expected, actual, sizeof(expected)));
    assert(!mp6_disc_art_pack(actual, dol, 1, rel, sizeof(rel)));
    assert(!mp6_disc_art_pack(actual, dol, sizeof(dol), rel, 1));
    assert(mp6_disc_art_pack(actual, dol, sizeof(dol), rel, sizeof(rel)));
    assert(!memcmp(expected, actual, sizeof(expected)));
    assert(mp6_disc_art_load("."));
    memset(dol, 0, sizeof(dol));
    assert(!mp6_disc_art_pack(actual, dol, sizeof(dol), rel, sizeof(rel)));
    assert(!remove("sys/main.dol"));
    assert(!remove("files/dll/bootDll.rel"));
    assert(!mp6_disc_art_read(".", NULL));
    write_local(sizeof(expected) - 1);
    assert(!mp6_disc_art_load("."));
    /* A partial import must leave the active graphics alone. */
    size_t pos = 0;
#define MP6_ART(source, name, start, size) \
    assert(!memcmp(expected + pos, name, size)); pos += size; memset(name, 0, size);
#include "mp6_disc_art.def"
#undef MP6_ART
    write_local(sizeof(expected));
    assert(mp6_disc_art_load("."));
    pos = 0;
#define MP6_ART(source, name, start, size) \
    assert(!memcmp(expected + pos, name, size)); pos += size;
#include "mp6_disc_art.def"
#undef MP6_ART
    assert(pos == sizeof(expected));
    return 0;
}
