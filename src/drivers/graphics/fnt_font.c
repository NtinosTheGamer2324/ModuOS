#include "moduos/drivers/graphics/fnt_font.h"
#include "moduos/kernel/memory/kheap.h"
#include "moduos/kernel/memory/string.h"
#include "moduos/kernel/COM/com.h"

/* Helper to read little-endian uint16_t */
static uint16_t read_le16(const uint8_t *data) {
    return (uint16_t)data[0] | ((uint16_t)data[1] << 8);
}

/* Helper to read little-endian uint32_t */
static uint32_t read_le32(const uint8_t *data) {
    return (uint32_t)data[0] | ((uint32_t)data[1] << 8) |
           ((uint32_t)data[2] << 16) | ((uint32_t)data[3] << 24);
}

/* -----------------------------------------------------------------------
 * Vector rasterizer (integer only, 24.8 fixed point).
 *
 * Vector glyphs are turned into ordinary 1bpp bitmaps at load time, so
 * fnt_get_pixel() and every renderer work the same for both font types.
 * Matches tools/FNT/font_editor.py: closed contours are filled even-odd,
 * open contours are drawn as 1px lines.
 * ----------------------------------------------------------------------- */
#define FX_ONE        256
#define FX_HALF       128
#define CURVE_STEPS   10
#define MAX_CELL      128
#define MAX_GLYPHS    0x20000u
#define COORD_LIMIT   1024

typedef struct { int32_t x, y; } vpt_t;

typedef struct {
    uint8_t *bits;
    int w, h;
    int fill;   /* 1 = even-odd fill, 0 = stroke */
} raster_t;

static void bit_set(uint8_t *bits, int i)        { bits[i >> 3] |= (uint8_t)(0x80u >> (i & 7)); }
static void bit_flip(uint8_t *bits, int i)       { bits[i >> 3] ^= (uint8_t)(0x80u >> (i & 7)); }
static int  bit_get(const uint8_t *bits, size_t i) { return (bits[i >> 3] >> (7 - (i & 7))) & 1; }

static int clampi(int v, int lo, int hi) { return v < lo ? lo : (v > hi ? hi : v); }

/* XOR every pixel whose centre lies right of this edge. Doing that for all
 * edges of closed contours leaves exactly the even-odd interior set, with no
 * edge list or scratch memory. */
static void fill_edge(raster_t *r, vpt_t a, vpt_t b) {
    for (int row = 0; row < r->h; row++) {
        int32_t yc = row * FX_ONE + FX_HALF;
        if ((a.y <= yc) == (b.y <= yc)) continue;
        int32_t xi = a.x + (int32_t)((int64_t)(b.x - a.x) * (yc - a.y) / (b.y - a.y));
        int col = clampi(((xi - FX_HALF) >> 8) + 1, 0, r->w);
        for (; col < r->w; col++) bit_flip(r->bits, row * r->w + col);
    }
}

static void stroke_line(raster_t *r, vpt_t a, vpt_t b) {
    int x0 = clampi(a.x >> 8, 0, r->w - 1), y0 = clampi(a.y >> 8, 0, r->h - 1);
    int x1 = clampi(b.x >> 8, 0, r->w - 1), y1 = clampi(b.y >> 8, 0, r->h - 1);
    int dx = x1 > x0 ? x1 - x0 : x0 - x1, sx = x0 < x1 ? 1 : -1;
    int dy = y1 > y0 ? y0 - y1 : y1 - y0, sy = y0 < y1 ? 1 : -1;
    int err = dx + dy;

    for (;;) {
        bit_set(r->bits, y0 * r->w + x0);
        if (x0 == x1 && y0 == y1) break;
        int e2 = 2 * err;
        if (e2 >= dy) { err += dy; x0 += sx; }
        if (e2 <= dx) { err += dx; y0 += sy; }
    }
}

static void emit_line(raster_t *r, vpt_t a, vpt_t b) {
    if (r->fill) fill_edge(r, a, b);
    else         stroke_line(r, a, b);
}

static void emit_quad(raster_t *r, vpt_t p0, vpt_t p1, vpt_t p2) {
    vpt_t prev = p0;
    for (int s = 1; s <= CURVE_STEPS; s++) {
        int u = CURVE_STEPS - s;
        vpt_t cur;
        cur.x = (u * u * p0.x + 2 * u * s * p1.x + s * s * p2.x) / (CURVE_STEPS * CURVE_STEPS);
        cur.y = (u * u * p0.y + 2 * u * s * p1.y + s * s * p2.y) / (CURVE_STEPS * CURVE_STEPS);
        emit_line(r, prev, cur);
        prev = cur;
    }
}

/* Point record in the file: i16 x, i16 y, u8 flags (bit 0 = on-curve). */
static vpt_t read_point(const uint8_t *pts, int i, int *on) {
    const uint8_t *p = pts + (size_t)i * 5;
    vpt_t v;
    v.x = clampi((int16_t)read_le16(p), -COORD_LIMIT, COORD_LIMIT) * FX_ONE;
    v.y = clampi((int16_t)read_le16(p + 2), -COORD_LIMIT, COORD_LIMIT) * FX_ONE;
    if (on) *on = p[4] & 1;
    return v;
}

static vpt_t midpoint(vpt_t a, vpt_t b) {
    vpt_t m = { (a.x + b.x) / 2, (a.y + b.y) / 2 };
    return m;
}

/* Walk one TrueType-style quadratic contour. Two consecutive off-curve
 * points imply an on-curve point halfway between them. */
static void draw_contour(raster_t *r, const uint8_t *pts, int n, int closed) {
    if (n < 2) return;

    int start_idx = 0, on = 0, have_ctrl = 0, first = 1, count = n;
    vpt_t start, cur, ctrl = { 0, 0 };

    if (closed) {
        while (start_idx < n) {
            read_point(pts, start_idx, &on);
            if (on) break;
            start_idx++;
        }
        if (start_idx < n) {
            start = read_point(pts, start_idx, NULL);
            count = n + 1;          /* come back round to the start point */
        } else {
            start = midpoint(read_point(pts, n - 1, NULL), read_point(pts, 0, NULL));
            start_idx = 0;
            first = 0;              /* point 0 has not been consumed yet */
        }
    } else {
        start = read_point(pts, 0, &on);
        if (!on) { ctrl = start; have_ctrl = 1; }
    }
    cur = start;

    for (int j = first; j < count; j++) {
        vpt_t q = read_point(pts, (start_idx + j) % n, &on);
        int last_open = !closed && j == n - 1;

        if (on) {
            if (have_ctrl) emit_quad(r, cur, ctrl, q);
            else           emit_line(r, cur, q);
            cur = q;
            have_ctrl = 0;
            continue;
        }
        if (have_ctrl) {
            vpt_t m = midpoint(ctrl, q);
            emit_quad(r, cur, ctrl, m);
            cur = m;
        }
        ctrl = q;
        have_ctrl = 1;
        if (last_open) emit_quad(r, cur, ctrl, q);
    }

    if (closed) {
        if (have_ctrl) emit_quad(r, cur, ctrl, start);
        else           emit_line(r, cur, start);
    }
}

/* Check the contour data of one glyph. Returns the position after it, or NULL. */
static const uint8_t *skip_contours(const uint8_t *p, const uint8_t *end) {
    if (end - p < 2) return NULL;
    uint16_t contours = read_le16(p); p += 2;
    for (uint16_t c = 0; c < contours; c++) {
        if (end - p < 3) return NULL;
        size_t bytes = (size_t)read_le16(p) * 5;
        p += 3;
        if ((size_t)(end - p) < bytes) return NULL;
        p += bytes;
    }
    return p;
}

/* p must already have been validated by skip_contours(). Fills go first so
 * that their XOR cannot erase open strokes. */
static void rasterize_glyph(const uint8_t *p, uint8_t *bits, int w, int h) {
    uint16_t contours = read_le16(p);
    for (int fill = 1; fill >= 0; fill--) {
        raster_t r = { bits, w, h, fill };
        const uint8_t *q = p + 2;
        for (uint16_t c = 0; c < contours; c++) {
            int n = read_le16(q);
            int closed = q[2] & 1;
            q += 3;
            if ((closed && n >= 3) == fill) draw_contour(&r, q, n, closed);
            q += (size_t)n * 5;
        }
    }
}

/* -----------------------------------------------------------------------
 * Loader
 * ----------------------------------------------------------------------- */

/* Walk the bitmap glyph table. row_padded selects how the FILE packs rows.
 * Returns the position after the last glyph (NULL if truncated) and the pool
 * size needed for the continuous in-memory layout. */
static const uint8_t *scan_bitmaps(const uint8_t *p, const uint8_t *end, uint32_t count,
                                   int row_padded, size_t *pool_bytes) {
    size_t total = 0;
    for (uint32_t i = 0; i < count; i++) {
        if (end - p < 10) return NULL;
        size_t bw = read_le16(p + 6);
        size_t bh = read_le16(p + 8);
        p += 10;
        if (bw > MAX_CELL || bh > MAX_CELL) return NULL;

        size_t packed = (bw * bh + 7) / 8;
        size_t stored = row_padded ? ((bw + 7) / 8) * bh : packed;
        if ((size_t)(end - p) < stored) return NULL;
        p += stored;
        total += packed;
    }
    *pool_bytes = total;
    return p;
}

fnt_font_t *fnt_load_font(const void *data, size_t size) {
    if (!data || size < 16) {
        com_write_string(COM1_PORT, "[FNT] Invalid data or size\n");
        return NULL;
    }

    const uint8_t *ptr = (const uint8_t *)data;
    const uint8_t *end = ptr + size;

    if (ptr[0] != FNT_MAGIC_0 || ptr[1] != FNT_MAGIC_1 ||
        ptr[2] != FNT_MAGIC_2 || ptr[3] != FNT_MAGIC_3) {
        com_write_string(COM1_PORT, "[FNT] Bad magic\n");
        return NULL;
    }

    uint16_t version = read_le16(ptr + 4);
    if (version < 1 || version > FNT_VERSION) {
        com_printf(COM1_PORT, "[FNT] Unsupported version %u\n", version);
        return NULL;
    }
    ptr += 6;

    /* v2 adds a one-byte font type. v1 is always bitmap. */
    uint8_t font_type = FNT_TYPE_BITMAP;
    if (version >= 2) {
        font_type = *ptr++;
        if (font_type != FNT_TYPE_BITMAP && font_type != FNT_TYPE_VECTOR) {
            com_printf(COM1_PORT, "[FNT] Unknown font type %u\n", font_type);
            return NULL;
        }
    }

    if (end - ptr < 2) return NULL;
    uint16_t name_len = read_le16(ptr);
    ptr += 2;
    if ((size_t)(end - ptr) < name_len) return NULL;
    const uint8_t *name_ptr = ptr;
    ptr += name_len;

    if (end - ptr < 10) return NULL;
    uint16_t glyph_width  = read_le16(ptr);
    uint16_t glyph_height = read_le16(ptr + 2);
    uint16_t baseline     = read_le16(ptr + 4);
    uint32_t glyph_count  = read_le32(ptr + 6);
    ptr += 10;

    if (glyph_count == 0 || glyph_count > MAX_GLYPHS) return NULL;

    /* Validate the whole glyph table and size the bitmap pool. */
    size_t pool_bytes = 0;
    int row_padded = 0;

    if (font_type == FNT_TYPE_VECTOR) {
        if (!glyph_width || !glyph_height || glyph_width > MAX_CELL || glyph_height > MAX_CELL)
            return NULL;
        const uint8_t *p = ptr;
        for (uint32_t i = 0; i < glyph_count; i++) {
            if (end - p < 6) return NULL;
            p = skip_contours(p + 6, end);
            if (!p) return NULL;
        }
        pool_bytes = (size_t)glyph_count * (((size_t)glyph_width * glyph_height + 7) / 8);
    } else {
        const uint8_t *stop = scan_bitmaps(ptr, end, glyph_count, 0, &pool_bytes);
        /* Some v1 converters in tools/FNT pad each row to a byte. Use that
         * layout only if it, and not the continuous one, fits the file exactly. */
        if (version == 1 && stop != end) {
            size_t padded_pool = 0;
            if (scan_bitmaps(ptr, end, glyph_count, 1, &padded_pool) == end) {
                pool_bytes = padded_pool;
                row_padded = 1;
                stop = end;
            }
        }
        if (!stop) return NULL;
    }

    fnt_font_t *font = (fnt_font_t *)kmalloc(sizeof(fnt_font_t));
    if (!font) return NULL;
    memset(font, 0, sizeof(fnt_font_t));

    memcpy(font->header.magic, data, 4);
    font->header.version = version;
    font->header.font_type = font_type;
    font->header.glyph_width = glyph_width;
    font->header.glyph_height = glyph_height;
    font->header.baseline = baseline;
    font->header.glyph_count = glyph_count;

    font->header.name = (char *)kmalloc(name_len + 1);
    if (!font->header.name) { fnt_free_font(font); return NULL; }
    memcpy(font->header.name, name_ptr, name_len);
    font->header.name[name_len] = '\0';

    font->glyphs = (fnt_glyph_t *)kmalloc(sizeof(fnt_glyph_t) * glyph_count);
    if (!font->glyphs) { fnt_free_font(font); return NULL; }
    memset(font->glyphs, 0, sizeof(fnt_glyph_t) * glyph_count);

    uint8_t *pool = (uint8_t *)kmalloc(pool_bytes ? pool_bytes : 1);
    if (!pool) { fnt_free_font(font); return NULL; }
    memset(pool, 0, pool_bytes ? pool_bytes : 1);
    font->_bitmap_pool = pool;

    for (uint32_t i = 0; i < glyph_count; i++) {
        fnt_glyph_t *glyph = &font->glyphs[i];

        glyph->codepoint = read_le32(ptr);
        glyph->width = read_le16(ptr + 4);
        ptr += 6;

        if (font_type == FNT_TYPE_VECTOR) {
            glyph->bitmap_width = glyph_width;
            glyph->bitmap_height = glyph_height;
        } else {
            glyph->bitmap_width = read_le16(ptr);
            glyph->bitmap_height = read_le16(ptr + 2);
            ptr += 4;
        }

        size_t pixels = (size_t)glyph->bitmap_width * glyph->bitmap_height;
        size_t packed = (pixels + 7) / 8;
        glyph->bitmap = pool;
        pool += packed;

        if (font_type == FNT_TYPE_VECTOR) {
            rasterize_glyph(ptr, glyph->bitmap, glyph_width, glyph_height);
            ptr = skip_contours(ptr, end);
        } else if (row_padded) {
            size_t row_bytes = (glyph->bitmap_width + 7) / 8;
            for (int y = 0; y < glyph->bitmap_height; y++)
                for (int x = 0; x < glyph->bitmap_width; x++)
                    if (bit_get(ptr + (size_t)y * row_bytes, (size_t)x))
                        bit_set(glyph->bitmap, y * glyph->bitmap_width + x);
            ptr += row_bytes * glyph->bitmap_height;
        } else {
            memcpy(glyph->bitmap, ptr, packed);
            ptr += packed;
        }

        if (glyph->codepoint < 128) {
            font->ascii_cache[glyph->codepoint] = glyph;
        }
    }

    com_printf(COM1_PORT, "[FNT] Loaded v%u %s font, %u glyphs\n", version,
               font_type == FNT_TYPE_VECTOR ? "VECTOR" : "BITMAP", glyph_count);
    return font;
}

void fnt_free_font(fnt_font_t *font) {
    if (!font) return;
    
    if (font->header.name) {
        kfree(font->header.name);
    }
    
    if (font->glyphs) {
        kfree(font->glyphs); // The glyph array itself
    }
    
    if (font->_bitmap_pool) {
        kfree(font->_bitmap_pool); // Frees all bitmaps in one go!
    }
    
    kfree(font); // Frees the font structure
}

fnt_glyph_t *fnt_get_glyph(fnt_font_t *font, uint32_t codepoint) {
    if (!font) return NULL;
    
    /* Fast path for ASCII */
    if (codepoint < 128) {
        return font->ascii_cache[codepoint];
    }
    
    /* Binary search for other codepoints (glyphs are sorted) */
    int left = 0;
    int right = font->header.glyph_count - 1;
    
    while (left <= right) {
        int mid = (left + right) / 2;
        fnt_glyph_t *glyph = &font->glyphs[mid];
        
        if (glyph->codepoint == codepoint) {
            return glyph;
        } else if (glyph->codepoint < codepoint) {
            left = mid + 1;
        } else {
            right = mid - 1;
        }
    }
    
    return NULL;
}

void fnt_render_glyph(const fnt_glyph_t *glyph, void *fb,
                      int x, int y, int pitch, int bpp,
                      uint32_t fg_color, uint32_t bg_color) {
    if (!glyph || !fb) return;
    
    for (int gy = 0; gy < glyph->bitmap_height; gy++) {
        for (int gx = 0; gx < glyph->bitmap_width; gx++) {
            int pixel = fnt_get_pixel(glyph, gx, gy);
            uint32_t color = pixel ? fg_color : bg_color;
            
            /* Skip transparent background */
            if (!pixel && bg_color == 0xFFFFFFFF) continue;
            
            int px = x + gx;
            int py = y + gy;
            
            /* Write pixel based on bpp */
            if (bpp == 32) {
                uint32_t *dest = (uint32_t *)((uint8_t *)fb + py * pitch + px * 4);
                *dest = color;
            } else if (bpp == 24) {
                uint8_t *dest = (uint8_t *)fb + py * pitch + px * 3;
                dest[0] = color & 0xFF;
                dest[1] = (color >> 8) & 0xFF;
                dest[2] = (color >> 16) & 0xFF;
            } else if (bpp == 16) {
                /* Convert 32-bit color to RGB565 */
                uint8_t r = (color >> 16) & 0xFF;
                uint8_t g = (color >> 8) & 0xFF;
                uint8_t b = color & 0xFF;
                uint16_t rgb565 = ((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3);
                uint16_t *dest = (uint16_t *)((uint8_t *)fb + py * pitch + px * 2);
                *dest = rgb565;
            }
        }
    }
}

/* UTF-8 decoder — decodes one codepoint from *str, advances the pointer.
 * Returns the codepoint, or 0xFFFD (replacement char) on invalid sequences. */
static uint32_t utf8_next(const char **str) {
    const uint8_t *s = (const uint8_t *)*str;
    uint32_t cp;
    int bytes;

    if (!s || !*s) return 0;

    if (*s < 0x80) {
        /* 0xxxxxxx — single byte ASCII */
        cp    = *s;
        bytes = 1;
    } else if ((*s & 0xE0) == 0xC0) {
        /* 110xxxxx 10xxxxxx — 2 bytes */
        cp    = *s & 0x1F;
        bytes = 2;
    } else if ((*s & 0xF0) == 0xE0) {
        /* 1110xxxx 10xxxxxx 10xxxxxx — 3 bytes */
        cp    = *s & 0x0F;
        bytes = 3;
    } else if ((*s & 0xF8) == 0xF0) {
        /* 11110xxx 10xxxxxx 10xxxxxx 10xxxxxx — 4 bytes */
        cp    = *s & 0x07;
        bytes = 4;
    } else {
        /* Invalid lead byte */
        *str += 1;
        return 0xFFFD;
    }

    /* Validate and consume continuation bytes */
    for (int i = 1; i < bytes; i++) {
        if ((s[i] & 0xC0) != 0x80) {
            /* Invalid continuation byte — skip the lead byte only */
            *str += 1;
            return 0xFFFD;
        }
        cp = (cp << 6) | (s[i] & 0x3F);
    }

    /* Reject overlong encodings and surrogate halves */
    if ((bytes == 2 && cp < 0x80)   ||
        (bytes == 3 && cp < 0x800)  ||
        (bytes == 4 && cp < 0x10000)||
        (cp >= 0xD800 && cp <= 0xDFFF) ||
        (cp > 0x10FFFF)) {
        *str += 1;
        return 0xFFFD;
    }

    *str += bytes;
    return cp;
}

int fnt_string_width(fnt_font_t *font, const char *text) {
    if (!font || !text) return 0;

    int width = 0;
    while (*text) {
        uint32_t cp = utf8_next(&text);
        if (cp == 0) break;

        fnt_glyph_t *glyph = fnt_get_glyph(font, cp);
        width += glyph ? glyph->width : font->header.glyph_width / 2;
    }
    return width;
}

void fnt_render_string(fnt_font_t *font, const char *text,
                       void *fb, int x, int y, int pitch, int bpp,
                       uint32_t fg_color, uint32_t bg_color) {
    if (!font || !text || !fb) return;

    int cx = x;
    while (*text) {
        uint32_t cp = utf8_next(&text);
        if (cp == 0) break;

        fnt_glyph_t *glyph = fnt_get_glyph(font, cp);
        if (!glyph) {
            /* Fall back to replacement char U+FFFD, then a box */
            glyph = fnt_get_glyph(font, 0xFFFD);
        }
        if (glyph) {
            fnt_render_glyph(glyph, fb, cx, y, pitch, bpp, fg_color, bg_color);
            cx += glyph->width;
        } else {
            cx += font->header.glyph_width / 2;
        }
    }
}