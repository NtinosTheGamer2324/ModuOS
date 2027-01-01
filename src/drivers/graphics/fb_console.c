#include "moduos/drivers/graphics/fb_console.h"
#include "moduos/drivers/graphics/utf8_decode.h"
#include "moduos/kernel/memory/string.h"
#include "moduos/kernel/COM/com.h"
#include "moduos/kernel/memory/paging.h"
#include "moduos/drivers/graphics/VGA.h"
#include "moduos/kernel/gfx.h"
#include "moduos/kernel/sqrm.h"

static inline void fbcon_dirty_add(fb_console_t *c, uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    if (!c || !c->ready) return;
    if (w == 0 || h == 0) return;

    if (x + w > c->fb.width)  w = (c->fb.width  > x) ? (c->fb.width - x) : 0;
    if (y + h > c->fb.height) h = (c->fb.height > y) ? (c->fb.height - y) : 0;
    if (w == 0 || h == 0) return;

    uint32_t x0 = x;
    uint32_t y0 = y;
    uint32_t x1 = x + w;
    uint32_t y1 = y + h;

    if (!c->dirty_any) {
        c->dirty_any = true;
        c->dirty_x0 = x0; c->dirty_y0 = y0;
        c->dirty_x1 = x1; c->dirty_y1 = y1;
        return;
    }

    if (x0 < c->dirty_x0) c->dirty_x0 = x0;
    if (y0 < c->dirty_y0) c->dirty_y0 = y0;
    if (x1 > c->dirty_x1) c->dirty_x1 = x1;
    if (y1 > c->dirty_y1) c->dirty_y1 = y1;
}

static inline void fbcon_flush_rect(fb_console_t *c, uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    if (!c || !c->ready) return;

    if (c->batch_flush) {
        fbcon_dirty_add(c, x, y, w, h);
        return;
    }

    VGA_FlushRect(x, y, w, h);
}

static inline void fbcon_flush_commit(fb_console_t *c) {
    if (!c || !c->ready) return;
    if (!c->dirty_any) return;

    uint32_t x0 = c->dirty_x0;
    uint32_t y0 = c->dirty_y0;
    uint32_t w  = (c->dirty_x1 > x0) ? (c->dirty_x1 - x0) : 0;
    uint32_t h  = (c->dirty_y1 > y0) ? (c->dirty_y1 - y0) : 0;

    c->dirty_any = false;

    if (w && h) VGA_FlushRect(x0, y0, w, h);
}

/* Debug logging in fb console can stress stack/formatters; keep it off by default. */
#ifndef FBCON_DEBUG
#define FBCON_DEBUG 0
#endif

/* Forward declarations (used before their definitions) */
static void fbcon_cursor_hide(fb_console_t *c);
static void fbcon_cursor_show(fb_console_t *c);

static uint32_t fb_pack_rgb888(const framebuffer_t *fb, uint8_t r, uint8_t g, uint8_t b) {
    if (fb->red_mask_size && fb->green_mask_size && fb->blue_mask_size) {
        uint32_t rp = fb->red_pos;
        uint32_t gp = fb->green_pos;
        uint32_t bp = fb->blue_pos;

        uint32_t rm = (fb->red_mask_size >= 32) ? 0xFFFFFFFFu : ((1u << fb->red_mask_size) - 1u);
        uint32_t gm = (fb->green_mask_size >= 32) ? 0xFFFFFFFFu : ((1u << fb->green_mask_size) - 1u);
        uint32_t bm = (fb->blue_mask_size >= 32) ? 0xFFFFFFFFu : ((1u << fb->blue_mask_size) - 1u);

        uint32_t rv = ((uint32_t)r * rm) / 255u;
        uint32_t gv = ((uint32_t)g * gm) / 255u;
        uint32_t bv = ((uint32_t)b * bm) / 255u;

        return (rv << rp) | (gv << gp) | (bv << bp);
    }

    return ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
}

static void vga16_to_rgb(uint8_t idx, uint8_t *r, uint8_t *g, uint8_t *b) {
    /* Standard VGA 16-color palette approximation */
    static const uint8_t pal[16][3] = {
        {0x00,0x00,0x00}, {0x00,0x00,0xAA}, {0x00,0xAA,0x00}, {0x00,0xAA,0xAA},
        {0xAA,0x00,0x00}, {0xAA,0x00,0xAA}, {0xAA,0x55,0x00}, {0xAA,0xAA,0xAA},
        {0x55,0x55,0x55}, {0x55,0x55,0xFF}, {0x55,0xFF,0x55}, {0x55,0xFF,0xFF},
        {0xFF,0x55,0x55}, {0xFF,0x55,0xFF}, {0xFF,0xFF,0x55}, {0xFF,0xFF,0xFF},
    };
    idx &= 0x0F;
    *r = pal[idx][0];
    *g = pal[idx][1];
    *b = pal[idx][2];
}

static void fb_put_pixel(const framebuffer_t *fb, uint32_t x, uint32_t y, uint32_t px) {
    if (!fb->addr) return;
    if (x >= fb->width || y >= fb->height) return;
    uint8_t *base = (uint8_t*)fb->addr + (uint64_t)y * fb->pitch;

    if (fb->bpp == 32) {
        ((uint32_t*)base)[x] = px;
    } else if (fb->bpp == 24) {
        uint8_t *p = base + x * 3;
        p[0] = (uint8_t)(px & 0xFF);
        p[1] = (uint8_t)((px >> 8) & 0xFF);
        p[2] = (uint8_t)((px >> 16) & 0xFF);
    } else if (fb->bpp == 16) {
        ((uint16_t*)base)[x] = (uint16_t)px;
    }
}

static void fb_fill_rect(const framebuffer_t *fb, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t px) {
    if (!fb->addr) return;
    if (x >= fb->width || y >= fb->height) return;

    if (x + w > fb->width) w = fb->width - x;
    if (y + h > fb->height) h = fb->height - y;

    for (uint32_t yy = 0; yy < h; yy++) {
        for (uint32_t xx = 0; xx < w; xx++) {
            fb_put_pixel(fb, x + xx, y + yy, px);
        }
    }
}

void fbcon_set_region(fb_console_t *c, uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    if (!c) return;
    c->scroll_x0 = x; c->scroll_y0 = y;
    c->scroll_w  = w; c->scroll_h  = h;
}

/* Move the rect whose top is y + dy up to y using the GPU. Reading VRAM with
 * the CPU is very slow. Returns 0 if the driver could not do it. */
static int fbcon_gpu_move_up(const fb_console_t *c, uint32_t x, uint32_t y,
                             uint32_t w, uint32_t h, uint32_t dy) {
    const sqrm_gpu_device_t *gpu = gfx_get_sqrm_gpu_device();
    if (!gpu || !gpu->blit_rect32 || c->fb.bpp != 32 ||
        gpu->fb.addr != c->fb.addr)
        return 0;
    return gpu->blit_rect32(&c->fb, x, y + dy, x, y, w, h) == 0;
}

static void fb_scroll_up(fb_console_t *c) {
    uint32_t dy = c->cell_h;
    if (!c || !c->fb.addr || c->fb.pitch == 0) return;

    fbcon_cursor_hide(c);

    uint32_t rx = c->scroll_w ? c->scroll_x0 : 0;
    uint32_t ry = c->scroll_h ? c->scroll_y0 : 0;
    uint32_t rw = c->scroll_w ? c->scroll_w  : c->fb.width;
    uint32_t rh = c->scroll_h ? c->scroll_h  : c->fb.height;

    if (dy == 0 || dy >= rh) {
        c->x = c->margin_left + rx;
        c->y = c->margin_top  + ry;
        uint8_t r,g,b; vga16_to_rgb(c->bg, &r,&g,&b);
        uint32_t px = fb_pack_rgb888(&c->fb, r,g,b);
        fb_fill_rect(&c->fb, rx, ry, rw, rh, px);   // only OUR rect
        fbcon_flush_rect(c, rx, ry, rw, rh);
        fbcon_flush_commit(c);
        return;
    }

    uint32_t bypp = c->fb.bpp / 8;
    uint64_t row_span = (uint64_t)rw * bypp;

    /* Row-by-row, confined to [rx, rx+rw) — never touches pixels outside it */
    uint32_t cpu_rows = fbcon_gpu_move_up(c, rx, ry, rw, rh - dy, dy)
                        ? 0 : rh - dy;
    for (uint32_t row = 0; row < cpu_rows; row++) {
        uint8_t *dst = (uint8_t*)c->fb.addr + (uint64_t)(ry + row)      * c->fb.pitch + (uint64_t)rx * bypp;
        uint8_t *src = (uint8_t*)c->fb.addr + (uint64_t)(ry + row + dy) * c->fb.pitch + (uint64_t)rx * bypp;
        memmove(dst, src, row_span);
    }

    uint8_t r,g,b; vga16_to_rgb(c->bg, &r,&g,&b);
    uint32_t px = fb_pack_rgb888(&c->fb, r,g,b);
    fb_fill_rect(&c->fb, rx, ry + rh - dy, rw, dy, px);   // clear only the exposed strip, only our width

    if (c->y >= dy) c->y -= dy; else c->y = ry;

    fbcon_flush_rect(c, rx, ry, rw, rh);   // flush only our rect, not the whole display
    fbcon_flush_commit(c);
    c->cursor_drawn = false;
}

/* Invert a rectangle (used for cursor). */
static void fb_invert_rect(const framebuffer_t *fb, uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    if (!fb || !fb->addr || fb->pitch == 0) return;
    if (x >= fb->width || y >= fb->height) return;

    if (x + w > fb->width) w = fb->width - x;
    if (y + h > fb->height) h = fb->height - y;

    uint8_t *p = (uint8_t*)fb->addr;

    if (fb->bpp == 32) {
        for (uint32_t yy = 0; yy < h; yy++) {
            uint32_t *row = (uint32_t*)(p + (uint64_t)(y + yy) * fb->pitch);
            for (uint32_t xx = 0; xx < w; xx++) {
                row[x + xx] ^= 0x00FFFFFFu;
            }
        }
    } else if (fb->bpp == 24) {
        for (uint32_t yy = 0; yy < h; yy++) {
            uint8_t *row = (uint8_t*)(p + (uint64_t)(y + yy) * fb->pitch);
            for (uint32_t xx = 0; xx < w; xx++) {
                uint8_t *px = row + (x + xx) * 3u;
                px[0] = (uint8_t)~px[0];
                px[1] = (uint8_t)~px[1];
                px[2] = (uint8_t)~px[2];
            }
        }
    } else if (fb->bpp == 16) {
        for (uint32_t yy = 0; yy < h; yy++) {
            uint16_t *row = (uint16_t*)(p + (uint64_t)(y + yy) * fb->pitch);
            for (uint32_t xx = 0; xx < w; xx++) {
                row[x + xx] ^= 0xFFFFu;
            }
        }
    }
}

static void fbcon_cursor_hide(fb_console_t *c) {
    if (!c || !c->ready) return;
    if (!c->cursor_enabled) return;
    if (!c->cursor_drawn) return;

    /* Remove underline cursor by inverting it back */
    uint16_t cursor_width = c->cell_w;
    if (c->fnt_font_ready && c->fnt_font) {
        cursor_width = c->fnt_font->header.glyph_width / 2;
        if (cursor_width < 2) cursor_width = 2;
    }
    
    uint32_t uy = (c->y + c->cell_h >= 2) ? (c->y + c->cell_h - 2) : c->y;
    fb_invert_rect(&c->fb, c->x, uy, cursor_width, 2);
    fbcon_flush_rect(c, c->x, uy, cursor_width, 2);
    c->cursor_drawn = false;
}

static void fbcon_cursor_show(fb_console_t *c) {
    if (!c || !c->ready) return;
    if (!c->cursor_enabled) return;
    if (c->cursor_drawn) return;

    /* Draw underline cursor - use smaller width for FNT fonts */
    uint16_t cursor_width = c->cell_w;
    if (c->fnt_font_ready && c->fnt_font) {
        cursor_width = c->fnt_font->header.glyph_width / 2; /* Half the max width */
        if (cursor_width < 2) cursor_width = 2;
    }
    
    uint32_t uy = (c->y + c->cell_h >= 2) ? (c->y + c->cell_h - 2) : c->y;
    fb_invert_rect(&c->fb, c->x, uy, cursor_width, 2);
    fbcon_flush_rect(c, c->x, uy, cursor_width, 2);
    c->cursor_drawn = true;
}

void fbcon_set_cursor_enabled(fb_console_t *c, bool enabled) {
    if (!c) return;
    if (!enabled) {
        fbcon_cursor_hide(c);
        c->cursor_enabled = false;
        c->cursor_drawn = false;
        return;
    }
    c->cursor_enabled = true;
    c->cursor_drawn = false;
    fbcon_cursor_show(c);
}

void fbcon_get_cursor_pos(const fb_console_t *c, uint32_t *row, uint32_t *col) {
    if (!c || !c->ready) {
        if (row) *row = 0;
        if (col) *col = 0;
        return;
    }

    uint32_t rx = (c->x > c->margin_left) ? (c->x - c->margin_left) : 0;
    uint32_t ry = (c->y > c->margin_top)  ? (c->y - c->margin_top)  : 0;

    uint32_t r = (c->cell_h ? (ry / c->cell_h) : 0);
    uint32_t cl = (c->cell_w ? (rx / c->cell_w) : 0);

    if (row) *row = r;
    if (col) *col = cl;
}

void fbcon_set_cursor_pos(fb_console_t *c, uint32_t row, uint32_t col) {
    if (!c || !c->ready) return;

    fbcon_cursor_hide(c);

    uint32_t px = c->margin_left + col * (uint32_t)c->cell_w;
    uint32_t py = c->margin_top  + row * (uint32_t)c->cell_h;

    /* clamp to framebuffer */
    if (c->fb.width && px >= c->fb.width) {
        px = c->fb.width - (c->cell_w ? c->cell_w : 1);
    }
    if (c->fb.height && py >= c->fb.height) {
        py = c->fb.height - (c->cell_h ? c->cell_h : 1);
    }

    c->x = px;
    c->y = py;
    c->cursor_drawn = false;
    fbcon_cursor_show(c);
}

int fbcon_init(fb_console_t *c, const framebuffer_t *fb) {
    if (!c || !fb || !fb->addr || fb->width == 0 || fb->height == 0 || fb->pitch == 0) return -1;
    memset(c, 0, sizeof(*c));

    c->fb = *fb;
    c->ready = true;
    c->cursor_enabled = true;
    c->cursor_drawn = false;
    c->fg = 0x07;
    c->bg = 0x00;
    c->margin_top = 2;
    c->margin_left = 2;
    c->cell_w = BITMAP_FONT_W;
    c->cell_h = BITMAP_FONT_H;

    fbcon_clear(c);
    return 0;
}

void fbcon_set_pf2_font(fb_console_t *c, const pf2_font_t *font) {
    if (!c) return;
    c->pf2_font = font;
    c->pf2_font_ready = (font != NULL);
    if (c->pf2_font_ready && font) {
        if (font->maxw) c->cell_w = font->maxw;
        if (font->maxh) c->cell_h = font->maxh;
    }
}

void fbcon_set_fnt_font(fb_console_t *c, const fnt_font_t *font) {
    if (!c) return;
    c->fnt_font = font;
    c->fnt_font_ready = (font != NULL);
    if (c->fnt_font_ready && font) {
        if (font->header.glyph_width) c->cell_w = font->header.glyph_width;
        if (font->header.glyph_height) c->cell_h = font->header.glyph_height;
    }
}

void fbcon_set_text_color(fb_console_t *c, uint8_t fg, uint8_t bg) {
    if (!c) return;
    c->fg = (uint8_t)(fg & 0x0F);
    c->bg = (uint8_t)(bg & 0x0F);
}

void fbcon_clear(fb_console_t *c) {
    if (!c || !c->ready) return;
    fbcon_cursor_hide(c);
    uint8_t r,g,b;
    vga16_to_rgb(c->bg, &r,&g,&b);
    uint32_t px = fb_pack_rgb888(&c->fb, r,g,b);
    fb_fill_rect(&c->fb, 0, 0, c->fb.width, c->fb.height, px);
    c->x = c->margin_left;
    c->y = c->margin_top;
    fbcon_cursor_show(c);
    fbcon_flush_rect(c, 0, 0, c->fb.width, c->fb.height);
    fbcon_flush_commit(c);
}

static void fbcon_newline(fb_console_t *c) {
    fbcon_cursor_hide(c);
    c->x = c->margin_left;
    c->y += c->cell_h;
    if (c->y + c->cell_h > c->fb.height) {
        fb_scroll_up(c);
        /* keep cursor on last row */
        if (c->fb.height >= c->cell_h) c->y = c->fb.height - c->cell_h;
        else c->y = 0;
    }
    fbcon_cursor_show(c);
}


static int fbcon_draw_glyph_pf2(fb_console_t *c, uint32_t cp) {
    if (!c || !c->ready || !c->pf2_font_ready || !c->pf2_font) return 0;
    pf2_glyph_t g;
    if (!pf2_get_glyph(c->pf2_font, cp, &g)) return 0;

    // Clear cell background
    uint8_t br,bg,bb;
    vga16_to_rgb(c->bg, &br,&bg,&bb);
    uint32_t bgpx = fb_pack_rgb888(&c->fb, br,bg,bb);
    fb_fill_rect(&c->fb, c->x, c->y, c->cell_w, c->cell_h, bgpx);

    // Foreground
    uint8_t fr,fg,fb2;
    vga16_to_rgb(c->fg, &fr,&fg,&fb2);
    uint32_t fgpx = fb_pack_rgb888(&c->fb, fr,fg,fb2);

    uint32_t row_bytes = (g.width + 7u) / 8u;
    if (row_bytes == 0) return 0;

    int32_t ox = (int32_t)c->x + g.xoff;
    int32_t oy = (int32_t)c->y + g.yoff;
    for (uint32_t yy = 0; yy < g.height; yy++) {
        const uint8_t *row = g.bitmap + yy * row_bytes;
        for (uint32_t xx = 0; xx < g.width; xx++) {
            uint8_t b = row[xx >> 3];
            if (b & (0x80u >> (xx & 7u))) {
                int32_t px = ox + (int32_t)xx;
                int32_t py = oy + (int32_t)yy;
                if (px >= 0 && py >= 0 && (uint32_t)px < c->fb.width && (uint32_t)py < c->fb.height) {
                    fb_put_pixel(&c->fb, (uint32_t)px, (uint32_t)py, fgpx);
                }
            }
        }
    }
    return 1;
}

static int fbcon_draw_glyph_fnt(fb_console_t *c, uint32_t cp, uint16_t *out_advance) {
    if (!c || !c->ready || !c->fnt_font_ready || !c->fnt_font) return 0;
    fnt_glyph_t *glyph = fnt_get_glyph((fnt_font_t *)c->fnt_font, cp);
    if (!glyph) return 0;
    
    uint16_t draw_w = c->cell_w;

    /* Clear the cell background */
    uint8_t br, bg, bb;
    vga16_to_rgb(c->bg, &br, &bg, &bb);
    uint32_t bgpx = fb_pack_rgb888(&c->fb, br, bg, bb);
    fb_fill_rect(&c->fb, c->x, c->y, draw_w, c->cell_h, bgpx);
    
    /* Render the glyph pixels */
    uint8_t fr, fg, fb2;
    vga16_to_rgb(c->fg, &fr, &fg, &fb2);
    uint32_t fgpx = fb_pack_rgb888(&c->fb, fr, fg, fb2);
    for (int yy = 0; yy < glyph->bitmap_height && yy < c->cell_h; yy++) {
        for (int xx = 0; xx < glyph->bitmap_width && xx < glyph->width; xx++) {
            if (fnt_get_pixel(glyph, xx, yy)) {
                int px = (int)c->x + xx;
                int py = (int)c->y + yy;
                if (px >= 0 && py >= 0 && (uint32_t)px < c->fb.width && (uint32_t)py < c->fb.height) {
                    fb_put_pixel(&c->fb, (uint32_t)px, (uint32_t)py, fgpx);
                }
            }
        }
    }
    
    /* Return the actual glyph width for proper spacing */
    if (out_advance) *out_advance = c->cell_w;
    return 1;
}

static void fbcon_draw_glyph(fb_console_t *c, uint8_t ch) {
    uint8_t fr, fg, fb, br, bg, bb;
    vga16_to_rgb(c->fg, &fr, &fg, &fb);
    vga16_to_rgb(c->bg, &br, &bg, &bb);
    uint32_t fpx = fb_pack_rgb888(&c->fb, fr, fg, fb);
    uint32_t bpx = fb_pack_rgb888(&c->fb, br, bg, bb);

    fb_fill_rect(&c->fb, c->x, c->y, c->cell_w, c->cell_h, bpx);

    const uint8_t *g = bitmap_font_glyph8x16(ch);
    if (!g) return;

    for (uint32_t yy = 0; yy < BITMAP_FONT_H; yy++) {
        uint8_t row = g[yy];
        for (uint32_t xx = 0; xx < BITMAP_FONT_W; xx++) {
            if (row & (0x80u >> xx)) {
                fb_put_pixel(&c->fb, c->x + xx, c->y + yy, fpx);
            }
        }
    }
}

static void fbcon_putc_raw(fb_console_t *c, char ch) {
    /* Byte-oriented output used after UTF-8 has been decoded/mapped to CP437/ASCII. */
    if (!c || !c->ready) return;

    fbcon_cursor_hide(c);

    if (ch == '\n') {
        fbcon_newline(c);
        return;
    }
    if (ch == '\r') {
        c->x = c->margin_left;
        fbcon_cursor_show(c);
        return;
    }
    if (ch == '\b') {
        fbcon_backspace(c);
        return;
    }
    if (ch == '\t') {
        for (int i = 0; i < 4; i++) fbcon_putc_raw(c, ' ');
        return;
    }

    if (c->x + c->cell_w > c->fb.width) {
        fbcon_newline(c);
    }

    fbcon_draw_glyph(c, (uint8_t)ch);
    fbcon_flush_rect(c, c->x, c->y, c->cell_w, c->cell_h);
    c->x += c->cell_w;
    fbcon_cursor_show(c);
}

/* Forward declarations for helpers used by UTF-8 emission */
static const char *fbcon_unicode_to_ascii_fallback(uint32_t cp);
static uint8_t fbcon_unicode_to_cp437(uint32_t cp);

static size_t fbcon_utf8_encode(uint32_t cp, char out[4]) {
    if (cp <= 0x7Fu) {
        out[0] = (char)cp;
        return 1;
    }
    if (cp <= 0x7FFu) {
        out[0] = (char)(0xC0u | ((cp >> 6) & 0x1Fu));
        out[1] = (char)(0x80u | (cp & 0x3Fu));
        return 2;
    }
    if (cp <= 0xFFFFu) {
        /* skip surrogates */
        if (cp >= 0xD800u && cp <= 0xDFFFu) {
            out[0] = '?';
            return 1;
        }
        out[0] = (char)(0xE0u | ((cp >> 12) & 0x0Fu));
        out[1] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
        out[2] = (char)(0x80u | (cp & 0x3Fu));
        return 3;
    }
    if (cp <= 0x10FFFFu) {
        out[0] = (char)(0xF0u | ((cp >> 18) & 0x07u));
        out[1] = (char)(0x80u | ((cp >> 12) & 0x3Fu));
        out[2] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
        out[3] = (char)(0x80u | (cp & 0x3Fu));
        return 4;
    }
    out[0] = '?';
    return 1;
}

static void fbcon_emit_codepoint(fb_console_t *c, uint32_t cp) {
    if (!c) return;

    /* Skip variation selector */
    if (cp == 0xFE0F) return;

    if (cp == '\n') {
        fbcon_newline(c);
        return;
    }
    if (cp == '\r') {
        fbcon_cursor_hide(c);
        c->x = c->margin_left;
        fbcon_cursor_show(c);
        return;
    }
    if (cp == '\b') {
        fbcon_backspace(c);
        return;
    }
    if (cp == '\t') {
        for (int i = 0; i < 4; i++) fbcon_putc_raw(c, ' ');
        return;
    }

    uint16_t advance = c->cell_w;

    if (c->x + advance > c->fb.width) {
        fbcon_newline(c);
    }

    // Prefer FNT font first (custom format)
    if (c->fnt_font_ready && c->fnt_font) {
        fbcon_cursor_hide(c);
        if (fbcon_draw_glyph_fnt(c, cp, &advance)) {
            fbcon_flush_rect(c, c->x, c->y, advance, c->cell_h);
            c->x += advance;
            fbcon_cursor_show(c);
            return;
        }
        fbcon_cursor_show(c);
    }
    
    // Fallback to PF2 Unicode glyphs when available
    if (c->pf2_font_ready && c->pf2_font) {
        fbcon_cursor_hide(c);
        if (fbcon_draw_glyph_pf2(c, cp)) {
            fbcon_flush_rect(c, c->x, c->y, c->cell_w, c->cell_h);
            c->x += c->cell_w;
            fbcon_cursor_show(c);
            return;
        }
        fbcon_cursor_show(c);
    }
    const char *exp = fbcon_unicode_to_ascii_fallback(cp);
    if (exp) {
        while (*exp) fbcon_putc_raw(c, *exp++);
        return;
    }

    uint8_t ch = fbcon_unicode_to_cp437(cp);
    fbcon_putc_raw(c, (char)ch);
}

void fbcon_putc(fb_console_t *c, char ch) {
    if (!c || !c->ready) return;

    /* Fast path for ASCII control chars: flush pending UTF-8 and handle immediately. */
    if ((unsigned char)ch < 0x20 || ch == 0x7F) {
        c->utf8_pending_len = 0;
        c->utf8_pending_used = 0;
        fbcon_putc_raw(c, ch);
        return;
    }

    uint8_t b = (uint8_t)ch;

    /* If not currently collecting a UTF-8 sequence, decide what to do. */
    if (c->utf8_pending_len == 0) {
        if (b < 0x80) {
            fbcon_emit_codepoint(c, (uint32_t)b);
            return;
        }

        /* Start sequence */
        uint8_t need = 0;
        if ((b & 0xE0) == 0xC0) need = 2;
        else if ((b & 0xF0) == 0xE0) need = 3;
        else if ((b & 0xF8) == 0xF0) need = 4;
        else {
            fbcon_putc_raw(c, '?');
            return;
        }

        c->utf8_pending_len = need;
        c->utf8_pending_used = 0;
    }

    /* Collect bytes */
    if (c->utf8_pending_used < 4) {
        c->utf8_pending[c->utf8_pending_used++] = b;
    }

    /* Validate continuation bytes if we're past the first byte */
    if (c->utf8_pending_used > 1) {
        if ((b & 0xC0) != 0x80) {
            c->utf8_pending_len = 0;
            c->utf8_pending_used = 0;
            fbcon_putc_raw(c, '?');
            return;
        }
    }

    /* If complete, decode */
    if (c->utf8_pending_used >= c->utf8_pending_len) {
        uint32_t cp = 0;
        size_t seq_len = c->utf8_pending_len;
        uint8_t seq_bytes[4] = {0,0,0,0};
        for (size_t bi = 0; bi < seq_len && bi < 4; bi++) seq_bytes[bi] = c->utf8_pending[bi];

        size_t used = utf8_decode_one((const char*)seq_bytes, seq_len, &cp);
        c->utf8_pending_len = 0;
        c->utf8_pending_used = 0;

        if (used == 0) {
            fbcon_putc_raw(c, '?');
            return;
        }

        /* Debug logging is handled in fbcon_emit_codepoint so buffered and bytewise output behave the same. */

        fbcon_emit_codepoint(c, cp);
    }
}

/* Map a subset of Unicode codepoints to CP437 glyph indices.
 * This keeps rendering fast while supporting common UTF-8 text and box-drawing.
 */
/* If cp should expand to an ASCII string (emojis/checkmarks), return it; else NULL. */
static const char *fbcon_unicode_to_ascii_fallback(uint32_t cp) {
    switch (cp) {
        /* Checkmarks */
        case 0x2713: /* ✓ */ return "[OK]";
        case 0x2714: /* ✔ */ return "[OK]";
        case 0x2705: /* ✅ */ return "[OK]";
        case 0x11: /* ☑ */ return "[x]";
        case 0x10: /* ☐ */ return "[ ]";

        /* Common emojis (fallbacks) */
        case 0x1F600: /* 😀 */ return ":D";
        case 0x1F603: /* 😃 */ return ":D";
        case 0x1F604: /* 😄 */ return ":D";
        case 0x1F642: /* 🙂 */ return ":)";
        case 0x1F610: /* 😐 */ return ":|";
        case 0x1F622: /* 😢 */ return ":'(";
        case 0x1F62D: /* 😭 */ return ":'(";
        case 0x1F602: /* 😂 */ return "xD";
        case 0x1F525: /* 🔥 */ return "!!";
        case 0x1F44D: /* 👍 */ return "+1";
        case 0x1F44E: /* 👎 */ return "-1";
        case 0x1F4A9: /* 💩 */ return "[poop]";
        case 0x1F680: /* 🚀 */ return "->";
        case 0x1F389: /* 🎉 */ return "*";
        case 0x1F496: /* 💖 */ return "<3";
        case 0x1F499: /* 💙 */ return "<3";
        case 0x1F49A: /* 💚 */ return "<3";
        case 0x1F49B: /* 💛 */ return "<3";
        case 0x1F49C: /* 💜 */ return "<3";

        /* Heart (sometimes comes as U+2764 U+FE0F) */
        case 0x2764: /* ❤ */ return "<3";

        default: return NULL;
    }
}

static uint8_t fbcon_unicode_to_cp437(uint32_t cp) {
    if (cp < 0x80) return (uint8_t)cp;

    /* Latin-1 supplement (partial) */
    switch (cp) {
        case 0x00A0: return 0x20; /* NBSP -> space */
        case 0x00A9: return 0xA9; /* © */
        case 0x00AE: return 0xAE; /* ® */
        case 0x00B0: return 0xF8; /* ° */
        case 0x00B1: return 0xF1; /* ± */
        case 0x00B5: return 0xE6; /* µ */
        case 0x00D7: return 0xD9; /* × */
        case 0x00F7: return 0xF6; /* ÷ */
        default: break;
    }

    /* Box drawing (Unicode) -> CP437 */
    switch (cp) {
        case 0x2500: return 0xC4; /* ─ */
        case 0x2502: return 0xB3; /* │ */
        case 0x250C: return 0xDA; /* ┌ */
        case 0x2510: return 0xBF; /* ┐ */
        case 0x2514: return 0xC0; /* └ */
        case 0x2518: return 0xD9; /* ┘ */
        case 0x251C: return 0xC3; /* ├ */
        case 0x2524: return 0xB4; /* ┤ */
        case 0x252C: return 0xC2; /* ┬ */
        case 0x2534: return 0xC1; /* ┴ */
        case 0x253C: return 0xC5; /* ┼ */
        case 0x2588: return 0xDB; /* █ */
        case 0x2591: return 0xB0; /* ░ */
        case 0x2592: return 0xB1; /* ▒ */
        case 0x2593: return 0xB2; /* ▓ */
        default: break;
    }

    /* Fallback */
    return '?';
}

void fbcon_write(fb_console_t *c, const char *s) {
    if (!c || !s) return;

    bool prev_batch = c->batch_flush;
    c->batch_flush = true;
    c->dirty_any = false;

    /* Ensure we don't mix buffered UTF-8 decoding with an in-progress bytewise sequence. */
    c->utf8_pending_len = 0;
    c->utf8_pending_used = 0;

    size_t i = 0;
    size_t n = strlen(s);
    while (i < n) {
        uint32_t cp = 0;
        size_t used = utf8_decode_one(s + i, n - i, &cp);
        if (used == 0) {
            fbcon_putc_raw(c, '?');
            i++;
            continue;
        }

        fbcon_emit_codepoint(c, cp);
        i += used;
    }

    c->batch_flush = prev_batch;
    fbcon_flush_commit(c);
}

void fbcon_write_n(fb_console_t *c, const char *s, size_t n) {
    if (!c || !s) return;

    bool prev_batch = c->batch_flush;
    c->batch_flush = true;
    c->dirty_any = false;

    c->utf8_pending_len = 0;
    c->utf8_pending_used = 0;

    size_t i = 0;
    while (i < n) {
        uint32_t cp = 0;
        size_t used = utf8_decode_one(s + i, n - i, &cp);
        if (used == 0) {
            fbcon_putc_raw(c, '?');
            i++;
            continue;
        }

        fbcon_emit_codepoint(c, cp);
        i += used;
    }

    c->batch_flush = prev_batch;
    fbcon_flush_commit(c);
}

void fbcon_write_at(fb_console_t *c, uint32_t row, uint32_t col, const char *s) {
    if (!c || !c->ready || !s) return;

    /* Save cursor (pixels) */
    uint32_t saved_x = c->x;
    uint32_t saved_y = c->y;

    /* Convert cell coords to pixels */
    uint32_t px = c->margin_left + col * c->cell_w;
    uint32_t py = c->margin_top + row * c->cell_h;

    c->x = px;
    c->y = py;
    fbcon_write(c, s);

    /* Restore cursor */
    c->x = saved_x;
    c->y = saved_y;
}

void fbcon_backspace(fb_console_t *c) {
    if (!c || !c->ready) return;
    fbcon_cursor_hide(c);
    /* Don’t backspace into the margin area */
    if (c->y == c->margin_top && c->x <= c->margin_left) return;

    if (c->x >= c->cell_w) c->x -= c->cell_w;
    else {
        /* move to previous line */
        if (c->y >= c->cell_h) {
            c->y -= c->cell_h;
            c->x = (c->fb.width >= c->cell_w) ? (c->fb.width - c->cell_w) : 0;
        } else {
            c->x = 0;
            c->y = 0;
        }
    }

    uint8_t r,g,b;
    vga16_to_rgb(c->bg, &r,&g,&b);
    uint32_t px = fb_pack_rgb888(&c->fb, r,g,b);
    fb_fill_rect(&c->fb, c->x, c->y, c->cell_w, c->cell_h, px);
    fbcon_flush_rect(c, c->x, c->y, c->cell_w, c->cell_h);
    fbcon_cursor_show(c);
    fbcon_flush_commit(c);
}



/* ======================================================================
 * Cell-addressed API used by the kernel TTY layer (src/kernel/tty/vt.c)
 * ====================================================================== */

void fbcon_get_geometry(const fb_console_t *c, uint32_t *rows, uint32_t *cols) {
    if (!c || !c->ready || !c->cell_w || !c->cell_h) { if (rows) *rows = 0; if (cols) *cols = 0; return; }
    uint32_t w = c->fb.width  > c->margin_left ? c->fb.width  - c->margin_left : 0;
    uint32_t h = c->fb.height > c->margin_top  ? c->fb.height - c->margin_top  : 0;
    if (cols) *cols = w / c->cell_w;
    if (rows) *rows = h / c->cell_h;
}

void fbcon_begin_batch(fb_console_t *c) {
    if (!c || !c->ready) return;
    c->batch_flush = true;
}

void fbcon_end_batch(fb_console_t *c) {
    if (!c || !c->ready) return;
    c->batch_flush = false;
    fbcon_flush_commit(c);
}

void fbcon_draw_cell(fb_console_t *c, uint32_t row, uint32_t col, uint32_t cp,
                     uint8_t fg, uint8_t bg, uint8_t underline) {
    if (!c || !c->ready || !c->fb.addr) return;

    uint32_t px0 = c->margin_left + col * c->cell_w;
    uint32_t py0 = c->margin_top  + row * c->cell_h;
    if (px0 + c->cell_w > c->fb.width || py0 + c->cell_h > c->fb.height) return;

    uint8_t sfg = c->fg, sbg = c->bg;
    uint32_t sx = c->x, sy = c->y;
    c->fg = fg & 0x0F; c->bg = bg & 0x0F;
    c->x = px0; c->y = py0;
    bool drawn = false;

    if (cp == ' ' || cp == 0 || cp == 0xA0) {
        uint8_t r, g, b; vga16_to_rgb(c->bg, &r, &g, &b);
        fb_fill_rect(&c->fb, px0, py0, c->cell_w, c->cell_h, fb_pack_rgb888(&c->fb, r, g, b));
        drawn = true;
    }
    if (!drawn && c->fnt_font_ready && c->fnt_font) {
        uint16_t adv = c->cell_w;
        drawn = fbcon_draw_glyph_fnt(c, cp, &adv) != 0;
    }
    if (!drawn && c->pf2_font_ready && c->pf2_font)
        drawn = fbcon_draw_glyph_pf2(c, cp) != 0;
    if (!drawn)
        fbcon_draw_glyph(c, fbcon_unicode_to_cp437(cp));

    if (underline) {
        uint8_t r, g, b; vga16_to_rgb(c->fg, &r, &g, &b);
        fb_fill_rect(&c->fb, px0, py0 + c->cell_h - 2, c->cell_w, 1, fb_pack_rgb888(&c->fb, r, g, b));
    }

    fbcon_flush_rect(c, px0, py0, c->cell_w, c->cell_h);

    c->fg = sfg; c->bg = sbg; c->x = sx; c->y = sy;
}

/* lines > 0 scrolls the cell rows [top,bot] up, < 0 down. Exposed rows get bg. */
void fbcon_scroll_cells(fb_console_t *c, uint32_t top, uint32_t bot, int lines, uint8_t bg) {
    if (!c || !c->ready || !c->fb.addr || !lines || bot < top) return;
    uint32_t n = (uint32_t)(lines > 0 ? lines : -lines);
    uint32_t h_rows = bot - top + 1;
    if (n > h_rows) n = h_rows;

    uint32_t bypp = c->fb.bpp / 8;
    uint32_t y0   = c->margin_top + top * c->cell_h;
    uint32_t hpx  = h_rows * c->cell_h;
    uint32_t dy   = n * c->cell_h;
    uint64_t span = (uint64_t)c->fb.width * bypp;
    if (y0 + hpx > c->fb.height) return;

    uint8_t *base = (uint8_t *)c->fb.addr;
    if (n < h_rows) {
        if (lines > 0) {
            if (!fbcon_gpu_move_up(c, 0, y0, c->fb.width, hpx - dy, dy))
            for (uint32_t y = 0; y < hpx - dy; y++)
                memmove(base + (uint64_t)(y0 + y) * c->fb.pitch,
                        base + (uint64_t)(y0 + y + dy) * c->fb.pitch, span);
        } else {
            for (uint32_t y = hpx - dy; y-- > 0; )
                memmove(base + (uint64_t)(y0 + y + dy) * c->fb.pitch,
                        base + (uint64_t)(y0 + y) * c->fb.pitch, span);
        }
    }
    uint8_t r, g, b; vga16_to_rgb(bg & 0x0F, &r, &g, &b);
    uint32_t px = fb_pack_rgb888(&c->fb, r, g, b);
    uint32_t fy = (lines > 0) ? y0 + hpx - dy : y0;
    fb_fill_rect(&c->fb, 0, fy, c->fb.width, dy, px);

    fbcon_flush_rect(c, 0, y0, c->fb.width, hpx);
}
