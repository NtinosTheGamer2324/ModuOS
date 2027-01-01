#pragma once
#include <stdint.h>
#include <stddef.h>

#define FNT_MAGIC_0 'F'
#define FNT_MAGIC_1 'N'
#define FNT_MAGIC_2 'T'
#define FNT_MAGIC_3 '1'
#define FNT_VERSION 2          /* highest version supported; FNT1 files still load */

#define FNT_TYPE_BITMAP 0
#define FNT_TYPE_VECTOR 1

#define FNT_VPOINT_ON_CURVE  0x01  /* else: quadratic Bezier control point */
#define FNT_VCONTOUR_CLOSED  0x01

typedef struct {
    char magic[4];
    uint16_t version;
    uint8_t  font_type;        /* FNT_TYPE_*; always BITMAP for v1 */
    char *name;
    uint16_t glyph_width;
    uint16_t glyph_height;
    uint16_t baseline;
    uint32_t glyph_count;
} fnt_header_t;

typedef struct {
    int16_t x, y;              /* font units: 0..glyph_width/height grid, y down */
    uint8_t flags;
} fnt_vpoint_t;

typedef struct {
    uint16_t      point_count;
    uint8_t       flags;       /* FNT_VCONTOUR_CLOSED */
    fnt_vpoint_t *points;
} fnt_vcontour_t;

typedef struct {
    uint32_t codepoint;
    uint16_t width;
    uint16_t bitmap_width;     /* bitmap fonts only */
    uint16_t bitmap_height;
    uint8_t *bitmap;           /* NULL for vector glyphs */
    uint16_t        contour_count;  /* vector fonts only */
    fnt_vcontour_t *contours;       /* NULL for bitmap glyphs */
} fnt_glyph_t;

typedef struct {
    fnt_header_t  header;
    fnt_glyph_t  *glyphs;
    fnt_glyph_t  *ascii_cache[128];  /* direct O(1) lookup for U+0000..U+007F */
    fnt_glyph_t **hash_buckets;      /* open-addressing hash table for U+0080+ */
    uint32_t      hash_size;         /* number of buckets (always a power of 2) */
} fnt_font_t;

fnt_font_t  *fnt_load_font(const void *data, size_t size);
void         fnt_free_font(fnt_font_t *font);
fnt_glyph_t *fnt_get_glyph(fnt_font_t *font, uint32_t codepoint);

static inline int fnt_is_vector(const fnt_font_t *font) {
    return font && font->header.font_type == FNT_TYPE_VECTOR;
}

static inline int fnt_get_pixel(const fnt_glyph_t *glyph, int x, int y) {
    if (!glyph || !glyph->bitmap) return 0;
    if (x < 0 || x >= glyph->bitmap_width)  return 0;
    if (y < 0 || y >= glyph->bitmap_height) return 0;
    int bit_index  = y * glyph->bitmap_width + x;
    int byte_index = bit_index / 8;
    int bit_offset = 7 - (bit_index % 8);
    return (glyph->bitmap[byte_index] >> bit_offset) & 1;
}

int fnt_string_width(fnt_font_t *font, const char *text);
int fnt_string_width_scaled(fnt_font_t *font, const char *text, int scale);