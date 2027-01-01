#include "libc/libc.h"
#include "NodGL.h"
#include "gfx2d.h"
#include "lib_fnt.h"
#include "libc/string.h"

/*
 * mousedemo.sqr
 *
 * Tiny graphics+input demo:
 *  - animated gradient background
 *  - cursor driven by EVENT_MOUSE_MOVE deltas from $/dev/input/event0
 *  - cursor is a 16x16 transparent BMP from /ModuOS/shared/assets/mouse/
 *  - uses the MVC3 hardware cursor when the GPU driver advertises it,
 *    otherwise draws the cursor in software; the label in each corner says which
 */

#include "../include/moduos/kernel/events/events.h"

#define CURSOR_W 16u
#define CURSOR_H 16u

#define CAP_HW_CURSOR (1u << 3) /* SQRM_GPU_CAP_HW_CURSOR */
#define HW_PUMP_ROWS  32u       /* service the HW cursor every N gradient rows */

typedef struct {
    uint32_t w;
    uint32_t h;
    /* Premultiplied alpha not required; stored as straight RGBA8888 */
    uint8_t rgba[CURSOR_W * CURSOR_H * 4u];
} cursor_img_t;

static inline int32_t clamp_i32(int32_t v, int32_t lo, int32_t hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static inline uint32_t pack_xrgb8888(uint8_t r, uint8_t g, uint8_t b) {
    return ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
}

static inline uint16_t pack_rgb565(uint8_t r, uint8_t g, uint8_t b) {
    uint16_t rr = (uint16_t)((r * 31u) / 255u);
    uint16_t gg = (uint16_t)((g * 63u) / 255u);
    uint16_t bb = (uint16_t)((b * 31u) / 255u);
    return (uint16_t)((rr << 11) | (gg << 5) | (bb));
}

static inline uint32_t u32_min(uint32_t a, uint32_t b) { return a < b ? a : b; }
static inline uint32_t u32_max(uint32_t a, uint32_t b) { return a > b ? a : b; }

static inline uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static inline int32_t rds32(const uint8_t *p) {
    return (int32_t)rd32(p);
}

/* Load a 16x16 32bpp BMP into RGBA8888.
 * Supports BI_RGB and BI_BITFIELDS (same cases as bmpview.c).
 */
static int load_cursor_bmp_rgba8888(const char *path, cursor_img_t *out) {
    fs_file_info_t st;
    if (stat(path, &st) != 0) return -1;
    if (st.is_directory) return -2;

    int fd = open(path, O_RDONLY, 0);
    if (fd < 0) return -3;

    uint32_t size = st.size;
    uint8_t *buf = (uint8_t *)malloc(size);
    if (!buf) {
        close(fd);
        return -4;
    }

    uint32_t got = 0;
    while (got < size) {
        ssize_t n = read(fd, buf + got, size - got);
        if (n <= 0) break;
        got += (uint32_t)n;
    }
    close(fd);

    if (got != size || size < 54) {
        free(buf);
        return -5;
    }

    if (buf[0] != 'B' || buf[1] != 'M') {
        free(buf);
        return -6;
    }

    uint32_t pixel_off = rd32(buf + 10);
    uint32_t dib_size = rd32(buf + 14);
    if (dib_size < 40 || 14u + dib_size > size) {
        free(buf);
        return -7;
    }

    int32_t width = rds32(buf + 18);
    int32_t height = rds32(buf + 22);
    uint16_t planes = (uint16_t)(buf[26] | (buf[27] << 8));
    uint16_t bpp = (uint16_t)(buf[28] | (buf[29] << 8));
    uint32_t comp = rd32(buf + 30);

    if (planes != 1 || bpp != 32) {
        free(buf);
        return -8;
    }

    int top_down = 0;
    if (height < 0) {
        top_down = 1;
        height = -height;
    }

    if (width != (int32_t)CURSOR_W || height != (int32_t)CURSOR_H) {
        free(buf);
        return -9;
    }

    uint32_t rmask = 0, gmask = 0, bmask = 0, amask = 0;
    if (comp == 3 || comp == 6) {
        /* Bitfields start at offset 54 for classic headers. bmpview.c handles this similarly. */
        rmask = rd32(buf + 54);
        gmask = rd32(buf + 58);
        bmask = rd32(buf + 62);
        if (dib_size >= 108) amask = rd32(buf + 66);
        else amask = 0;
    }

    uint32_t src_row_stride = width * 4u;
    if (pixel_off + (uint64_t)src_row_stride * (uint32_t)height > size) {
        free(buf);
        return -10;
    }

    out->w = CURSOR_W;
    out->h = CURSOR_H;

    for (uint32_t y = 0; y < CURSOR_H; y++) {
        uint32_t sy = top_down ? y : (CURSOR_H - 1u - y);
        const uint8_t *row = buf + pixel_off + (uint64_t)sy * src_row_stride;
        for (uint32_t x = 0; x < CURSOR_W; x++) {
            uint32_t px = rd32(row + x * 4u);
            uint8_t r, g, b, a;

            if (comp == 3 || comp == 6) {
                /* Mask/shift to 0..255. We do a simple normalize (mask assumed contiguous). */
                /* NOTE: cursor assets are expected to be standard BGRA, so this is fallback. */
                uint32_t rv = (rmask ? (px & rmask) : ((px >> 16) & 0xFF));
                uint32_t gv = (gmask ? (px & gmask) : ((px >> 8) & 0xFF));
                uint32_t bv = (bmask ? (px & bmask) : (px & 0xFF));
                r = (uint8_t)(rmask ? (rv ? 255 : 0) : rv);
                g = (uint8_t)(gmask ? (gv ? 255 : 0) : gv);
                b = (uint8_t)(bmask ? (bv ? 255 : 0) : bv);
                if (amask) {
                    uint32_t av = (px & amask);
                    a = (uint8_t)(av ? 255 : 0);
                } else {
                    a = 255;
                }
            } else {
                /* Common BI_RGB 32bpp BMP is B,G,R,A (or B,G,R,X). We'll treat last byte as alpha. */
                b = (uint8_t)(px & 0xFF);
                g = (uint8_t)((px >> 8) & 0xFF);
                r = (uint8_t)((px >> 16) & 0xFF);
                a = (uint8_t)((px >> 24) & 0xFF);
            }

            uint32_t di = (y * CURSOR_W + x) * 4u;
            out->rgba[di + 0] = r;
            out->rgba[di + 1] = g;
            out->rgba[di + 2] = b;
            out->rgba[di + 3] = a;
        }
    }

    free(buf);
    return 0;
}

static void alpha_blit_cursor_xrgb8888(uint8_t *dst, uint32_t pitch, uint32_t w, uint32_t h,
                                       const cursor_img_t *cur, int32_t x, int32_t y) {
    for (uint32_t cy = 0; cy < cur->h; cy++) {
        int32_t dy = y + (int32_t)cy;
        if ((uint32_t)dy >= h) continue;
        uint32_t *row = (uint32_t *)(dst + (uint64_t)dy * pitch);

        for (uint32_t cx = 0; cx < cur->w; cx++) {
            int32_t dx = x + (int32_t)cx;
            if ((uint32_t)dx >= w) continue;

            uint32_t si = (cy * cur->w + cx) * 4u;
            uint8_t sr = cur->rgba[si + 0];
            uint8_t sg = cur->rgba[si + 1];
            uint8_t sb = cur->rgba[si + 2];
            uint8_t sa = cur->rgba[si + 3];
            if (sa == 0) continue;

            uint32_t dp = row[dx];
            uint8_t dr = (uint8_t)((dp >> 16) & 0xFF);
            uint8_t dg = (uint8_t)((dp >> 8) & 0xFF);
            uint8_t db = (uint8_t)(dp & 0xFF);

            /* out = src*a + dst*(1-a) */
            uint32_t a = sa;
            uint32_t ia = 255u - a;
            uint8_t or = (uint8_t)((sr * a + dr * ia) / 255u);
            uint8_t og = (uint8_t)((sg * a + dg * ia) / 255u);
            uint8_t ob = (uint8_t)((sb * a + db * ia) / 255u);

            row[dx] = pack_xrgb8888(or, og, ob);
        }
    }
}

static void alpha_blit_cursor_rgb565(uint8_t *dst, uint32_t pitch, uint32_t w, uint32_t h,
                                     const cursor_img_t *cur, int32_t x, int32_t y) {
    for (uint32_t cy = 0; cy < cur->h; cy++) {
        int32_t dy = y + (int32_t)cy;
        if ((uint32_t)dy >= h) continue;
        uint16_t *row = (uint16_t *)(dst + (uint64_t)dy * pitch);

        for (uint32_t cx = 0; cx < cur->w; cx++) {
            int32_t dx = x + (int32_t)cx;
            if ((uint32_t)dx >= w) continue;

            uint32_t si = (cy * cur->w + cx) * 4u;
            uint8_t sr = cur->rgba[si + 0];
            uint8_t sg = cur->rgba[si + 1];
            uint8_t sb = cur->rgba[si + 2];
            uint8_t sa = cur->rgba[si + 3];
            if (sa == 0) continue;

            uint16_t dp = row[dx];
            uint8_t dr = (uint8_t)(((dp >> 11) & 31u) * 255u / 31u);
            uint8_t dg = (uint8_t)(((dp >> 5) & 63u) * 255u / 63u);
            uint8_t db = (uint8_t)((dp & 31u) * 255u / 31u);

            uint32_t a = sa;
            uint32_t ia = 255u - a;
            uint8_t or = (uint8_t)((sr * a + dr * ia) / 255u);
            uint8_t og = (uint8_t)((sg * a + dg * ia) / 255u);
            uint8_t ob = (uint8_t)((sb * a + db * ia) / 255u);

            row[dx] = pack_rgb565(or, og, ob);
        }
    }
}

/* Set while the HW cursor is active: lets it move during a slow redraw. */
static void (*g_pump)(void) = 0;

static void draw_gradient_xrgb8888(uint8_t *fb, uint32_t pitch, uint32_t w, uint32_t h, uint32_t t) {
    for (uint32_t y = 0; y < h; y++) {
        if (g_pump && (y % HW_PUMP_ROWS) == 0) g_pump();
        uint32_t *row = (uint32_t *)(fb + (uint64_t)y * pitch);
        for (uint32_t x = 0; x < w; x++) {
            /* Smooth-ish animated gradient */
            uint8_t r = (uint8_t)(((x + (t >> 2)) * 255u) / (w ? w : 1));
            uint8_t g = (uint8_t)(((y + (t >> 3)) * 255u) / (h ? h : 1));
            uint8_t b = (uint8_t)(((x ^ y ^ (t >> 1)) & 0xFF));
            row[x] = pack_xrgb8888(r, g, b);
        }
    }
}

static void draw_gradient_rgb565(uint8_t *fb, uint32_t pitch, uint32_t w, uint32_t h, uint32_t t) {
    for (uint32_t y = 0; y < h; y++) {
        if (g_pump && (y % HW_PUMP_ROWS) == 0) g_pump();
        uint16_t *row = (uint16_t *)(fb + (uint64_t)y * pitch);
        for (uint32_t x = 0; x < w; x++) {
            uint8_t r = (uint8_t)(((x + (t >> 2)) * 255u) / (w ? w : 1));
            uint8_t g = (uint8_t)(((y + (t >> 3)) * 255u) / (h ? h : 1));
            uint8_t b = (uint8_t)(((x ^ y ^ (t >> 1)) & 0xFF));
            row[x] = pack_rgb565(r, g, b);
        }
    }
}

static void draw_cursor_xrgb8888(uint8_t *fb, uint32_t pitch, uint32_t w, uint32_t h,
                                 int32_t mx, int32_t my, uint8_t buttons) {
    /* simple crosshair + small box */
    const int r = 6;

    uint32_t col = pack_xrgb8888(255, 255, 255);
    uint32_t col_down = pack_xrgb8888(255, 220, 0);
    if (buttons) col = col_down;

    for (int dy = -r; dy <= r; dy++) {
        int32_t y = my + dy;
        if ((uint32_t)y >= h) continue;
        int32_t x = mx;
        if ((uint32_t)x >= w) continue;
        uint32_t *row = (uint32_t *)(fb + (uint64_t)y * pitch);
        row[x] = col;
    }

    for (int dx = -r; dx <= r; dx++) {
        int32_t x = mx + dx;
        if ((uint32_t)x >= w) continue;
        int32_t y = my;
        if ((uint32_t)y >= h) continue;
        uint32_t *row = (uint32_t *)(fb + (uint64_t)y * pitch);
        row[x] = col;
    }

    /* outline box (helpful on bright backgrounds) */
    for (int oy = -2; oy <= 2; oy++) {
        for (int ox = -2; ox <= 2; ox++) {
            int32_t x = mx + ox;
            int32_t y = my + oy;
            if ((uint32_t)x >= w || (uint32_t)y >= h) continue;
            uint32_t *row = (uint32_t *)(fb + (uint64_t)y * pitch);
            row[x] = pack_xrgb8888(0, 0, 0);
        }
    }
    /* center pixel on top */
    if ((uint32_t)mx < w && (uint32_t)my < h) {
        uint32_t *row = (uint32_t *)(fb + (uint64_t)my * pitch);
        row[mx] = col;
    }
}

static void draw_cursor_rgb565(uint8_t *fb, uint32_t pitch, uint32_t w, uint32_t h,
                               int32_t mx, int32_t my, uint8_t buttons) {
    const int r = 6;
    uint16_t col = pack_rgb565(255, 255, 255);
    uint16_t col_down = pack_rgb565(255, 220, 0);
    if (buttons) col = col_down;

    for (int dy = -r; dy <= r; dy++) {
        int32_t y = my + dy;
        if ((uint32_t)y >= h) continue;
        int32_t x = mx;
        if ((uint32_t)x >= w) continue;
        uint16_t *row = (uint16_t *)(fb + (uint64_t)y * pitch);
        row[x] = col;
    }

    for (int dx = -r; dx <= r; dx++) {
        int32_t x = mx + dx;
        if ((uint32_t)x >= w) continue;
        int32_t y = my;
        if ((uint32_t)y >= h) continue;
        uint16_t *row = (uint16_t *)(fb + (uint64_t)y * pitch);
        row[x] = col;
    }

    for (int oy = -2; oy <= 2; oy++) {
        for (int ox = -2; ox <= 2; ox++) {
            int32_t x = mx + ox;
            int32_t y = my + oy;
            if ((uint32_t)x >= w || (uint32_t)y >= h) continue;
            uint16_t *row = (uint16_t *)(fb + (uint64_t)y * pitch);
            row[x] = pack_rgb565(0, 0, 0);
        }
    }

    if ((uint32_t)mx < w && (uint32_t)my < h) {
        uint16_t *row = (uint16_t *)(fb + (uint64_t)my * pitch);
        row[mx] = col;
    }
}

static int poll_input_events(int efd, int32_t *mx, int32_t *my, uint8_t *buttons,
                             uint32_t sw, uint32_t sh) {
    if (efd < 0) return 0;

    int want_exit = 0;

    for (;;) {
        Event e;
        ssize_t n = read(efd, &e, sizeof(e));
        if (n != (ssize_t)sizeof(e)) break;

        if (e.type == EVENT_KEY_PRESSED && e.data.keyboard.keycode == KEY_ESCAPE) {
            want_exit = 1;
        } else if (e.type == EVENT_MOUSE_MOVE) {
            /* Track our own cursor position from deltas, and clamp every update.
             * This prevents the cursor from ever getting "lost" off-screen.
             */
            *mx += e.data.mouse.delta_x;
            *my += e.data.mouse.delta_y;
            *mx = clamp_i32(*mx, 0, (int32_t)sw - 1);
            *my = clamp_i32(*my, 0, (int32_t)sh - 1);

            /* Some producers also fill absolute x/y. If they do, use it as a resync. */
            if (e.data.mouse.x || e.data.mouse.y) {
                int32_t ax = e.data.mouse.x;
                int32_t ay = e.data.mouse.y;
                *mx = clamp_i32(ax, 0, (int32_t)sw - 1);
                *my = clamp_i32(ay, 0, (int32_t)sh - 1);
            }
        } else if (e.type == EVENT_MOUSE_BUTTON) {
            *buttons = e.data.mouse.buttons;
            if (e.data.mouse.x || e.data.mouse.y) {
                int32_t ax = e.data.mouse.x;
                int32_t ay = e.data.mouse.y;
                *mx = clamp_i32(ax, 0, (int32_t)sw - 1);
                *my = clamp_i32(ay, 0, (int32_t)sh - 1);
            }
        }
    }

    return want_exit;
}

/* ── Corner labels (FNT font) ──────────────────────────────────────── */

#define FONT_PRIMARY  "/ModuOS/shared/assets/fonts/Terminus.fnt"
#define FONT_FALLBACK "/ModuOS/shared/assets/fonts/Unicode.fnt"
#define LABEL_SCALE   2
#define LABEL_MARGIN  8
#define LABEL_PAD     6

/* Only bitmap fonts are accepted: vector glyphs have no pixels to copy. */
static fnt_font_t *load_bitmap_font(const char *path) {
    fs_file_info_t st;
    if (stat(path, &st) != 0 || st.is_directory || st.size == 0) return 0;

    int fd = open(path, O_RDONLY, 0);
    if (fd < 0) return 0;

    uint8_t *data = (uint8_t *)malloc(st.size);
    if (!data) {
        close(fd);
        return 0;
    }

    uint32_t got = 0;
    while (got < st.size) {
        ssize_t n = read(fd, data + got, st.size - got);
        if (n <= 0) break;
        got += (uint32_t)n;
    }
    close(fd);

    fnt_font_t *font = (got == st.size) ? fnt_load_font(data, got) : 0;
    free(data);

    if (font && fnt_is_vector(font)) {
        fnt_free_font(font);
        return 0;
    }
    return font;
}

static void fill_box(uint8_t *fb, uint32_t pitch, uint32_t w, uint32_t h, uint32_t bpp,
                     int32_t x, int32_t y, int32_t bw, int32_t bh,
                     uint8_t r, uint8_t g, uint8_t b) {
    for (int32_t py = y; py < y + bh; py++) {
        if (py < 0 || (uint32_t)py >= h) continue;
        uint8_t *row = fb + (uint64_t)py * pitch;
        for (int32_t px = x; px < x + bw; px++) {
            if (px < 0 || (uint32_t)px >= w) continue;
            if (bpp == 32) ((uint32_t *)row)[px] = pack_xrgb8888(r, g, b);
            else           ((uint16_t *)row)[px] = pack_rgb565(r, g, b);
        }
    }
}

static void draw_text(uint8_t *fb, uint32_t pitch, uint32_t w, uint32_t h, uint32_t bpp,
                      fnt_font_t *font, int32_t x, int32_t y, const char *s,
                      uint8_t r, uint8_t g, uint8_t b) {
    for (; *s; s++) {
        fnt_glyph_t *gl = fnt_get_glyph(font, (uint32_t)(unsigned char)*s);
        if (!gl) continue;
        for (int gy = 0; gy < gl->bitmap_height; gy++) {
            for (int gx = 0; gx < gl->bitmap_width; gx++) {
                if (fnt_get_pixel(gl, gx, gy)) {
                    fill_box(fb, pitch, w, h, bpp, x + gx * LABEL_SCALE, y + gy * LABEL_SCALE,
                             LABEL_SCALE, LABEL_SCALE, r, g, b);
                }
            }
        }
        x += gl->width * LABEL_SCALE;
    }
}

/* "HARDWARE" (green) or "SOFTWARE" (orange) in all four corners. */
static void draw_corner_labels(uint8_t *fb, uint32_t pitch, uint32_t w, uint32_t h, uint32_t bpp,
                               fnt_font_t *font, int hw) {
    if (!font) return;

    const char *text = hw ? "HARDWARE" : "SOFTWARE";
    uint8_t r = hw ? 0 : 255;
    uint8_t g = hw ? 255 : 160;

    int32_t bw = fnt_string_width(font, text) * LABEL_SCALE + 2 * LABEL_PAD;
    int32_t bh = font->header.glyph_height * LABEL_SCALE + 2 * LABEL_PAD;

    for (int corner = 0; corner < 4; corner++) {
        int32_t x = (corner & 1) ? (int32_t)w - bw - LABEL_MARGIN : LABEL_MARGIN;
        int32_t y = (corner & 2) ? (int32_t)h - bh - LABEL_MARGIN : LABEL_MARGIN;
        fill_box(fb, pitch, w, h, bpp, x, y, bw, bh, 0, 0, 0);
        draw_text(fb, pitch, w, h, bpp, font, x + LABEL_PAD, y + LABEL_PAD, text, r, g, 0);
    }
}

/* ── Hardware cursor ───────────────────────────────────────────────── */

typedef struct {
    gfx2d_t gfx;           /* own handle: NodGL has no cursor API */
    int opened;
    int active;
    const char *why_not;   /* label text when falling back to software */

    int efd;
    int32_t *mx, *my;
    uint8_t *buttons;
    uint32_t sw, sh;
    int32_t last_x, last_y;
    int want_exit;
} hwcursor_t;

static hwcursor_t g_hw;

static void hwcursor_init(const cursor_img_t *img, int32_t x, int32_t y) {
    if (gfx2d_open(&g_hw.gfx) != 0) {
        g_hw.why_not = "NO MVC3 DEVICE";
        return;
    }
    g_hw.opened = 1;

    gfx2d_info_t gi;
    memset(&gi, 0, sizeof(gi));
    if (gfx2d_get_info(&g_hw.gfx, &gi) != 0) {
        g_hw.why_not = "GET INFO FAILED";
        return;
    }
    printf("mousedemo: driver=%s caps=0x%x\n", gi.driver, gi.caps);
    if (!(gi.caps & CAP_HW_CURSOR)) {
        g_hw.why_not = "NO HW CURSOR CAP";
        return;
    }

    /* BMP cursor, or a white crosshair with a centre hotspot if it is missing. */
    uint32_t argb[CURSOR_W * CURSOR_H];
    int32_t hot = 0;
    if (img) {
        for (uint32_t i = 0; i < CURSOR_W * CURSOR_H; i++) {
            const uint8_t *p = &img->rgba[i * 4u];
            argb[i] = ((uint32_t)p[3] << 24) | pack_xrgb8888(p[0], p[1], p[2]);
        }
    } else {
        hot = 7;
        for (uint32_t cy = 0; cy < CURSOR_H; cy++)
            for (uint32_t cx = 0; cx < CURSOR_W; cx++)
                argb[cy * CURSOR_W + cx] = (cx == 7 || cy == 7) ? 0xFFFFFFFFu : 0u;
    }

    if (gfx2d_cursor_set(&g_hw.gfx, CURSOR_W, CURSOR_H, hot, hot, argb) != 0) {
        g_hw.why_not = "CURSOR SET FAILED";
        return;
    }
    if (gfx2d_cursor_move(&g_hw.gfx, x, y) != 0) {
        g_hw.why_not = "CURSOR MOVE FAILED";
        return;
    }
    if (gfx2d_cursor_show(&g_hw.gfx, 1) != 0) {
        g_hw.why_not = "CURSOR SHOW FAILED";
        return;
    }
    g_hw.last_x = x;
    g_hw.last_y = y;
    g_hw.active = 1;
}

static void hwcursor_shutdown(void) {
    if (!g_hw.opened) return;
    if (g_hw.active) gfx2d_cursor_show(&g_hw.gfx, 0);
    gfx2d_close(&g_hw.gfx);
    g_hw.opened = 0;
    g_hw.active = 0;
}

static void hwcursor_pump(void) {
    if (poll_input_events(g_hw.efd, g_hw.mx, g_hw.my, g_hw.buttons, g_hw.sw, g_hw.sh))
        g_hw.want_exit = 1;

    if (*g_hw.mx != g_hw.last_x || *g_hw.my != g_hw.last_y) {
        gfx2d_cursor_move(&g_hw.gfx, *g_hw.mx, *g_hw.my);
        g_hw.last_x = *g_hw.mx;
        g_hw.last_y = *g_hw.my;
    }
}

int md_main(long argc, char **argv) {
    (void)argc;
    (void)argv;

    NodGL_Device device;
    NodGL_Context ctx;
    if (NodGL_CreateDevice(NodGL_FEATURE_LEVEL_1_0, &device, &ctx, NULL) != NodGL_OK) {
        puts_raw("mousedemo: NodGL init failed\n");
        return 1;
    }

    uint32_t screen_w, screen_h;
    NodGL_GetScreenResolution(device, &screen_w, &screen_h);

    NodGL_TextureDesc tex_desc = {
        .width = screen_w,
        .height = screen_h,
        .format = NodGL_FORMAT_R8G8B8A8_UNORM,
        .mip_levels = 1,
        .initial_data = NULL,
        .initial_data_size = 0
    };

    NodGL_Texture backbuffer_tex;
    if (NodGL_CreateTexture(device, &tex_desc, &backbuffer_tex) != NodGL_OK) {
        NodGL_ReleaseDevice(device);
        return 2;
    }

    uint8_t *bb;
    uint32_t pitch;
    if (NodGL_MapResource(ctx, backbuffer_tex, (void**)&bb, &pitch) != NodGL_OK) {
        NodGL_ReleaseResource(device, backbuffer_tex);
        NodGL_ReleaseDevice(device);
        return 2;
    }

    uint8_t fmt = MD64API_GRP_FMT_XRGB8888;
    md64api_grp_video_info_t info;
    info.width = screen_w;
    info.height = screen_h;
    info.bpp = 32;

    int efd = open("$/dev/input/event0", O_RDONLY | O_NONBLOCK, 0);
    if (efd < 0) {
        NodGL_ReleaseResource(device, backbuffer_tex);
        NodGL_ReleaseDevice(device);
        puts_raw("mousedemo: cannot open $/dev/input/event0\n");
        return 3;
    }

    cursor_img_t cursor;
    int have_cursor = (load_cursor_bmp_rgba8888("/ModuOS/shared/assets/mouse/arrow.bmp", &cursor) == 0);

    int32_t mx = (int32_t)(info.width / 2u);
    int32_t my = (int32_t)(info.height / 2u);
    uint8_t buttons = 0;

    hwcursor_init(have_cursor ? &cursor : 0, mx, my);
    if (g_hw.active) {
        g_hw.efd = efd;
        g_hw.mx = &mx;
        g_hw.my = &my;
        g_hw.buttons = &buttons;
        g_hw.sw = info.width;
        g_hw.sh = info.height;
        g_pump = hwcursor_pump;
        puts_raw("mousedemo: using HW accelerated cursor\n");
    } else {
        printf("mousedemo: using software cursor (%s)\n", g_hw.why_not);
    }

    fnt_font_t *font = load_bitmap_font(FONT_PRIMARY);
    if (!font) font = load_bitmap_font(FONT_FALLBACK);
    if (!font) puts_raw("mousedemo: no bitmap FNT font, corner labels off\n");

    puts_raw("mousedemo: running. Press ESC to exit.\n");

    for (;;) {
        if (g_hw.active) {
            hwcursor_pump();
            if (g_hw.want_exit) break;
        } else if (poll_input_events(efd, &mx, &my, &buttons, info.width, info.height)) {
            break;
        }

        uint32_t t = (uint32_t)time_ms();
        if (fmt == MD64API_GRP_FMT_XRGB8888 && info.bpp == 32) {
            draw_gradient_xrgb8888(bb, pitch, info.width, info.height, t);
            draw_corner_labels(bb, pitch, info.width, info.height, info.bpp, font, g_hw.active);
            if (g_hw.active) {
                /* the GPU overlays the cursor; nothing to draw */
            } else if (have_cursor) {
                alpha_blit_cursor_xrgb8888(bb, pitch, info.width, info.height, &cursor, mx, my);
            } else {
                draw_cursor_xrgb8888(bb, pitch, info.width, info.height, mx, my, buttons);
            }
        } else if (fmt == MD64API_GRP_FMT_RGB565 && info.bpp == 16) {
            draw_gradient_rgb565(bb, pitch, info.width, info.height, t);
            draw_corner_labels(bb, pitch, info.width, info.height, info.bpp, font, g_hw.active);
            if (g_hw.active) {
                /* the GPU overlays the cursor; nothing to draw */
            } else if (have_cursor) {
                alpha_blit_cursor_rgb565(bb, pitch, info.width, info.height, &cursor, mx, my);
            } else {
                draw_cursor_rgb565(bb, pitch, info.width, info.height, mx, my, buttons);
            }
        } else {
            puts_raw("mousedemo: unsupported framebuffer format\n");
            break;
        }

        NodGL_DrawTexture(ctx, backbuffer_tex, 0, 0, 0, 0, info.width, info.height);
        NodGL_PresentContext(ctx, 0);

        /* Keep CPU usage reasonable */
        yield();
    }

    g_pump = 0;
    hwcursor_shutdown();
    if (font) fnt_free_font(font);
    close(efd);
    NodGL_ReleaseResource(device, backbuffer_tex);
    NodGL_ReleaseDevice(device);
    puts_raw("mousedemo: exit\n");
    return 0;
}