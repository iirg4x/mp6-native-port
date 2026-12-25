/* Tile decoding shared by the native coast bake and the desktop light cache.
 * The HSF loader has validated the backing pools. Only visible, unpadded
 * samples contribute to a material, including paletted and CMPR sources. */
#ifndef MP6_HSF_BITMAP_H
#define MP6_HSF_BITMAP_H

#include "game/hu3d.h"
#include <stdint.h>
#include <string.h>

typedef struct MaskBitmap {
    const uint8_t *data;
    const uint8_t *palette;
    unsigned width, height;
    unsigned format, pixel_bits, palette_size;
    unsigned levels;
    int sprite;
} MaskBitmap;

static inline MaskBitmap hsf_bitmap(const HSF_BITMAP *bitmap)
{
    if (!bitmap || bitmap->sizeX <= 0 || bitmap->sizeY <= 0) return (MaskBitmap){0};
    return (MaskBitmap){bitmap->data, (const uint8_t *)bitmap->palData, bitmap->sizeX, bitmap->sizeY,
                        bitmap->dataFmt, bitmap->pixSize, bitmap->palSize > 0 ? bitmap->palSize : 0,
                        bitmap->maxLod > 0 ? bitmap->maxLod : 1, 0};
}

static inline uint8_t rgb5a3_alpha(uint8_t leading)
{
    if (leading & 0x80) return 255;
    const unsigned alpha = (leading >> 4) & 7;
    return (alpha << 5) | (alpha << 2) | (alpha >> 1);
}

/* CMPR's fourth selector is transparent only in three-color mode. */
static inline unsigned cmpr_alpha_selectors(const uint8_t *block, unsigned row)
{
    const unsigned c0 = (block[0] << 8) | block[1];
    const unsigned c1 = (block[2] << 8) | block[3];
    return c0 > c1 ? 0 : block[4 + row];
}

static inline uint8_t texel_alpha(const MaskBitmap *bitmap, const uint8_t *tile, unsigned index)
{
    switch (bitmap->format) {
    case 0: /* I4 */
        return ((tile[index / 2] >> ((index & 1) ? 0 : 4)) & 15) * 17;
    case 1: /* I8 */
        return tile[index];
    case 2: /* IA4 */
        return (tile[index] >> 4) * 17;
    case 3: /* IA8 */
    case 6: /* RGBA8, A/R plane followed by G/B */
        return tile[index * 2];
    case 4: /* RGB565 */
    case 9: /* RGB565 TLUT */
        return 255;
    case 5: /* RGB5A3, one leading RGB bit or three leading alpha bits */
        return rgb5a3_alpha(tile[index * 2]);
    case 10: { /* C4/C8 with RGB5A3 TLUT */
        const unsigned palette_index = bitmap->pixel_bits < 8 ?
            (tile[index / 2] >> ((index & 1) ? 0 : 4)) & 15 : tile[index];
        return palette_index < bitmap->palette_size
            ? rgb5a3_alpha(bitmap->palette[palette_index * 2]) : 0;
    }
    case 7: { /* CMPR, four 4x4 sub-blocks in each 8x8 tile */
        const unsigned x = index & 7, y = index >> 3;
        const unsigned char *block = tile + ((y / 4) * 2 + x / 4) * 8;
        return ((cmpr_alpha_selectors(block, y % 4) >> (6 - 2 * (x % 4))) & 3) == 3 ? 0 : 255;
    }
    default:
        return 0;
    }
}

static inline int bitmap_tile_layout(const MaskBitmap *bitmap, unsigned *w, unsigned *h, unsigned *bytes)
{
    if (!bitmap->data || !bitmap->width || !bitmap->height) return 0;
    *w = *h = 4;
    *bytes = 32;
    switch (bitmap->format) {
    case 4: /* RGB565 */
    case 3: /* IA8 */
    case 5: /* RGB5A3 */
        break;
    case 0: /* I4 */
    case 7: /* CMPR */
        *w = *h = 8;
        break;
    case 1: /* I8 */
    case 2: /* IA4 */
        *w = 8;
        break;
    case 6: /* RGBA8 */
        *bytes = 64;
        break;
    case 9:  /* RGB565 TLUT */
    case 10: /* RGB5A3 TLUT */
        /* Palette format does not change the C4/C8 index tile size.
         * Use that size both for color sampling and for the content hash. */
        if (bitmap->format == 10 && (!bitmap->palette || !bitmap->palette_size)) return 0;
        *w = 8;
        if (bitmap->pixel_bits < 8) *h = 8;
        break;
    default: /* Includes the two-bank C4/C8 IA8 variant. */
        return 0;
    }
    return 1;
}

static inline unsigned diffuse_rgb16(const uint8_t *src, int rgb5a3, unsigned channel)
{
    const unsigned raw = (src[0] << 8) | src[1];
    if (rgb5a3 && !(raw & 0x8000)) return ((raw >> (8 - 4 * channel)) & 15) * 17;
    if (!rgb5a3 && channel == 1) {
        const unsigned value = (raw >> 5) & 63;
        return (value << 2) | (value >> 4);
    }
    const unsigned value = (raw >> (channel == 0 && !rgb5a3 ? 11 : 10 - 5 * channel)) & 31;
    return (value << 3) | (value >> 2);
}

static inline unsigned diffuse_channel(const MaskBitmap *bitmap, const uint8_t *tile, unsigned i, unsigned channel)
{
    switch (bitmap->format) {
    case 0: case 1: return texel_alpha(bitmap, tile, i); /* I4/I8 */
    case 2: return (tile[i] & 15) * 17;
    case 3: return tile[2 * i + 1];
    case 4: case 5: return diffuse_rgb16(tile + 2 * i, bitmap->format == 5, channel);
    case 6: return tile[2 * i + (channel == 0 ? 1 : 31 + channel)];
    case 7: {
        const unsigned x = i & 7, y = i >> 3;
        const uint8_t *block = tile + 8 * ((y / 4) * 2 + x / 4);
        const unsigned selector = (block[4 + y % 4] >> (6 - 2 * (x % 4))) & 3;
        const unsigned a = diffuse_rgb16(block, 0, channel), b = diffuse_rgb16(block + 2, 0, channel);
        if (selector < 2) return selector ? b : a;
        if (memcmp(block, block + 2, 2) <= 0) return (a + b) / 2;
        return selector == 2 ? (2 * a + b) / 3 : (a + 2 * b) / 3;
    }
    case 9: case 10: {
        const unsigned entry = bitmap->pixel_bits < 8 ?
            (tile[i / 2] >> ((i & 1) ? 0 : 4)) & 15 : tile[i];
        if (!bitmap->palette || entry >= bitmap->palette_size) return 0;
        return diffuse_rgb16(bitmap->palette + 2 * entry, bitmap->format == 10, channel);
    }
    default: return 0;
    }
}

#endif
