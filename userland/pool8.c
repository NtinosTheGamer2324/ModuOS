/* pool8 - 3D 8-ball for ModuOS (mdw client, MVC3 GPU3D).
 * Aim:   right-drag, mouse wheel (fine), A/D or arrows (hold Shift for fine).
 *        In the top view the cue also follows the mouse pointer.
 * Shoot: left-press, pull back, release. Or hold Space and release.
 *        Right-click cancels.
 * Spin:  W follow, S draw, X centre.    V view, G guide, Esc menu.
 * Window code comes from dash3d; shaders/pool8 holds the lighting. */
#include "libc/libc.h"
#include "gfx2d.h"
#include "gpu3d_popup.h"
#include "lib_fnt.h"
#include "dash3d_shaders.h"
#include "racer3d_shaders.h"
#include "pool8_light.h"
#include "wm_protocol.h"
#include "../include/moduos/kernel/events/events.h"

/* 1: this file pulls in lib_gfx2d.c and lib_fnt.c itself, so the game links
 *    with the default build.sh rule (no per-app entry needed).
 * 0: link lib_gfx2d.o / lib_fnt.o from build.sh (the way shsphere does). */
#ifndef GOLF3D_UNITY
#define GOLF3D_UNITY 1
#endif
#if GOLF3D_UNITY
#include "lib_gfx2d.c"
#include "lib_fnt.c"
#endif

#define FONT_PRIMARY  "/ModuOS/shared/assets/fonts/Terminus.fnt"
#define FONT_FALLBACK "/ModuOS/shared/assets/fonts/Unicode.fnt"

#define GPU_CAP_3D   (1u << 7)

/* ── tuning ───────────────────────────────────────────────────────────── */
#define Z_NEAR        0.5f
#define Z_FAR         300.0f
#define SCENE_CB      (100u * sizeof(float))   /* 7 camera + 16 balls + 2 cue float4s */


#define WIN_W         640u      /* window content size = render target size */
#define WIN_H         400u

/* 0 = render as fast as possible. mdw presents at most ~60 Hz, so frames beyond
 * that are never shown; a cap (e.g. 60) hands that CPU time back to the
 * compositor and makes the motion steadier, at the cost of a lower FPS number. */
#ifndef DASH3D_MAX_FPS
#define DASH3D_MAX_FPS 0
#endif
/* 1: print where each second went (scene build / submit / mdw damage round trip /
 * GPU wait / frame copy, in ms per second) to the log. */
#ifndef DASH3D_PROFILE
#define DASH3D_PROFILE 0
#endif

#define MAX_VERTS     98304u

#define FPS_EVERY_MS  250u

#define PI_F          3.14159265f
#define TWO_PI_F      6.28318531f

/* indices into the submit's bo / shader lists */
enum { BO_COLOR, BO_DEPTH, BO_VERTS, BO_CONSTS, BO_HUD, BO_HUD_VERTS, BO_SURFACE, BO_SCENE, BO_FSQ, BO_MENU, BO_MVERTS, BO_COUNT };
enum { SH_VS, SH_FS, SH_HUD_VS, SH_HUD_FS, SH_FXAA, SH_COUNT };

/* world vertex: position, normal, colour */
typedef struct { float p[3]; float n[3]; float c[3]; } vtx_t;
#define VTX_STRIDE   ((uint32_t)sizeof(vtx_t))
#define HUD_STRIDE   (4u * sizeof(float))

/* ── globals ──────────────────────────────────────────────────────────── */
static gfx2d_t  gfx;
static uint32_t bos[BO_COUNT];
static uint32_t shaders[SH_COUNT];
static uint32_t stream[512];
static uint32_t stream_len;
static uint32_t draw_count_slot;      /* index of the world DRAW's vertex count */

static vtx_t   *vbuf;                 /* mapped dynamic vertex buffer */
static uint32_t nverts;

static fnt_font_t *font;
static uint32_t   *hud_px;
static uint32_t    hud_w, hud_h, hud_pitch;

static uint32_t rng_state = 0x1234ABCDu;

static uint32_t fbits(float f) {
    union { float f; uint32_t u; } x;
    x.f = f;
    return x.u;
}
static void emit(uint32_t w) { if (stream_len < sizeof(stream) / sizeof(stream[0])) stream[stream_len++] = w; }

static uint32_t rnd(void) {
    rng_state ^= rng_state << 13;
    rng_state ^= rng_state >> 17;
    rng_state ^= rng_state << 5;
    return rng_state;
}
static float rndf(float lo, float hi) {
    return lo + (hi - lo) * ((float)(rnd() & 0xFFFFu) / 65535.0f);
}

static float absf(float v)           { return v < 0.0f ? -v : v; }
static float minf(float a, float b)  { return a < b ? a : b; }
static float maxf(float a, float b)  { return a > b ? a : b; }
static float clampf(float v, float lo, float hi) { return v < lo ? lo : (v > hi ? hi : v); }

/* floor for the modest ranges used here (|v| < 2^31) */
static float floorf_(float v) {
    int i = (int)v;
    return (float)(v < (float)i ? i - 1 : i);
}
static float fmodf_(float a, float b) { return a - b * floorf_(a / b); }

/* sine by range reduction + a 7th-order polynomial; plenty for visuals */
static float sinf_(float x) {
    x = fmodf_(x + PI_F, TWO_PI_F) - PI_F;     /* [-pi, pi) */
    if (x > PI_F * 0.5f)  x = PI_F - x;
    if (x < -PI_F * 0.5f) x = -PI_F - x;
    float x2 = x * x;
    return x * (1.0f - x2 * (1.0f / 6.0f - x2 * (1.0f / 120.0f - x2 * (1.0f / 5040.0f))));
}
static float cosf_(float x) { return sinf_(x + PI_F * 0.5f); }

static float tanf_(float x) { return sinf_(x) / cosf_(x); }

/* ── geometry ─────────────────────────────────────────────────────────── */
static void put_vertex(const float p[3], const float n[3], const float c[3]) {
    if (nverts >= MAX_VERTS) return;
    vtx_t *v = &vbuf[nverts++];
    v->p[0] = p[0]; v->p[1] = p[1]; v->p[2] = p[2];
    v->n[0] = n[0]; v->n[1] = n[1]; v->n[2] = n[2];
    v->c[0] = c[0]; v->c[1] = c[1]; v->c[2] = c[2];
}

/* A box centred on (cx,cy,cz) with half sizes (hx,hy,hz), turned by `ang`
 * radians around Y. Two triangles per face, no culling, 36 vertices. */
static void box(float cx, float cy, float cz, float hx, float hy, float hz,
                float ang, float r, float g, float b) {
    if (nverts + 36u > MAX_VERTS) return;
    const float col[3] = { r, g, b };
    const float half[3] = { hx, hy, hz };
    float s = sinf_(ang), c = cosf_(ang);

    for (int axis = 0; axis < 3; axis++) {
        for (int sign = -1; sign <= 1; sign += 2) {
            int ua = (axis + 1) % 3, va = (axis + 2) % 3;
            float q[4][3];
            static const int su[4] = { -1, 1, 1, -1 };
            static const int sv[4] = { -1, -1, 1, 1 };
            for (int k = 0; k < 4; k++) {
                float l[3];
                l[axis] = (float)sign * half[axis];
                l[ua] = (float)su[k] * half[ua];
                l[va] = (float)sv[k] * half[va];
                q[k][0] = cx + l[0] * c + l[2] * s;
                q[k][1] = cy + l[1];
                q[k][2] = cz - l[0] * s + l[2] * c;
            }
            float nl[3] = { 0, 0, 0 };
            nl[axis] = (float)sign;
            float n[3] = { nl[0] * c + nl[2] * s, nl[1], -nl[0] * s + nl[2] * c };
            put_vertex(q[0], n, col); put_vertex(q[1], n, col); put_vertex(q[2], n, col);
            put_vertex(q[0], n, col); put_vertex(q[2], n, col); put_vertex(q[3], n, col);
        }
    }
}

/* The libc memcpy is one `rep movsb`, which an emulated CPU runs a byte at a
 * time. The frame copy moves ~1 MB, so use an unrolled 64-bit loop instead. */
typedef uint64_t __attribute__((may_alias, aligned(1))) u64_t;
static void copy_fast(void *dst, const void *src, size_t bytes) {
    u64_t *d = (u64_t *)dst;
    const u64_t *s = (const u64_t *)src;
    size_t n = bytes >> 3;
    while (n >= 8) {
        u64_t a0 = s[0], a1 = s[1], a2 = s[2], a3 = s[3];
        u64_t a4 = s[4], a5 = s[5], a6 = s[6], a7 = s[7];
        d[0] = a0; d[1] = a1; d[2] = a2; d[3] = a3;
        d[4] = a4; d[5] = a5; d[6] = a6; d[7] = a7;
        d += 8; s += 8; n -= 8;
    }
    while (n--) *d++ = *s++;
    size_t rest = bytes & 7u;
    if (rest) memcpy(d, s, rest);
}

#define SURF_DIM 256u      /* tiling noise: felt nap and wood grain */
static uint32_t hash_u(uint32_t v) {
    v *= 2654435761u;
    v ^= v >> 15;
    v *= 2246822519u;
    return v ^ (v >> 13);
}
static float noise01(uint32_t v) { return (float)(hash_u(v) & 1023u) / 1023.0f; }

static float tile_noise(float x, float y, uint32_t cells) {
    uint32_t ix = (uint32_t)x, iy = (uint32_t)y;
    float fx = x - (float)ix, fy = y - (float)iy;
    fx = fx * fx * (3.0f - 2.0f * fx);
    fy = fy * fy * (3.0f - 2.0f * fy);
    uint32_t x0 = ix % cells, x1 = (ix + 1u) % cells;
    uint32_t y0 = (iy % cells) * 131u + cells * 7919u, y1 = ((iy + 1u) % cells) * 131u + cells * 7919u;
    float a = noise01(x0 + y0), b = noise01(x1 + y0);
    float c = noise01(x0 + y1), d = noise01(x1 + y1);
    float top = a + (b - a) * fx, bot = c + (d - c) * fx;
    return top + (bot - top) * fy;
}
static void make_surface(uint32_t *px, uint32_t pitch) {
    static uint8_t height[SURF_DIM][SURF_DIM], rough[SURF_DIM][SURF_DIM];
    for (uint32_t y = 0; y < SURF_DIM; y++)
        for (uint32_t x = 0; x < SURF_DIM; x++) {
            float v = 0, amp = 0.4f;
            for (uint32_t cells = 8; cells <= 64; cells *= 2) {
                float k = (float)cells / (float)SURF_DIM;
                v += amp * tile_noise((float)x * k, (float)y * k, cells);
                amp *= 0.8f;
            }
            v /= 1.18f;                                  /* sum of the amplitudes */
            height[y][x] = (uint8_t)(clampf(v, 0.0f, 1.0f) * 255.0f);
            float k = 24.0f / (float)SURF_DIM;
            rough[y][x] = (uint8_t)(tile_noise((float)x * k, (float)y * k, 24) * 255.0f);
        }
    const uint32_t m = SURF_DIM - 1u;
    for (uint32_t y = 0; y < SURF_DIM; y++) {
        uint32_t *row = (uint32_t *)((uint8_t *)px + (size_t)y * pitch);
        for (uint32_t x = 0; x < SURF_DIM; x++) {
            int dx = (int)height[y][(x + 1u) & m] - (int)height[y][(x - 1u) & m];
            int dy = (int)height[(y + 1u) & m][x] - (int)height[(y - 1u) & m][x];
            uint32_t r = (uint32_t)clampf(128.0f + 4.0f * (float)dx, 0.0f, 255.0f);
            uint32_t g8 = (uint32_t)clampf(128.0f + 4.0f * (float)dy, 0.0f, 255.0f);
            row[x] = ((uint32_t)height[y][x] << 24) | (r << 16) | (g8 << 8) | rough[y][x];
        }
    }
}

/* ── GPU setup ────────────────────────────────────────────────────────── */
static int make_image(uint32_t w, uint32_t h, uint32_t format, uint32_t usage, uint32_t *bo) {
    gfx2d_gpu3d_bo_desc_t d;
    memset(&d, 0, sizeof(d));
    d.usage = usage;
    d.placement = GPU3D_PLACE_SYSTEM;
    d.format = format;
    d.width = w;
    d.height = h;
    return gfx2d_gpu3d_bo_create(&gfx, &d, bo, NULL);
}

static int make_buffer(uint64_t bytes, uint32_t usage, uint32_t *bo, void **cpu) {
    gfx2d_gpu3d_bo_desc_t d;
    memset(&d, 0, sizeof(d));
    d.size_bytes = bytes;
    d.usage = usage | GPU3D_BO_CPU_MAP;
    d.placement = GPU3D_PLACE_SYSTEM;
    int rc = gfx2d_gpu3d_bo_create(&gfx, &d, bo, NULL);
    if (rc) return rc;
    rc = gfx2d_gpu3d_bo_map(&gfx, *bo, cpu, NULL, NULL);
    return rc ? rc : (*cpu ? 0 : -1);
}

static fnt_font_t *load_font(const char *path) {
    int fd = open(path, O_RDONLY, 0);
    if (fd < 0) return NULL;
    long len = lseek(fd, 0, SEEK_END);
    lseek(fd, 0, SEEK_SET);
    fnt_font_t *out = NULL;
    void *data = len > 0 ? malloc((size_t)len) : NULL;
    if (data) {
        size_t got = 0;
        while (got < (size_t)len) {
            ssize_t r = read(fd, (uint8_t *)data + got, (size_t)len - got);
            if (r <= 0) break;
            got += (size_t)r;
        }
        if (got == (size_t)len) out = fnt_load_font(data, got);
        free(data);
    }
    close(fd);
    return out;
}

#define MENU_W 264u
#define MENU_H 304u
#define MENU_ITEMS 7
#define ROW_Y 76
#define ROW_H 28
static uint32_t *menu_px, menu_pitch, hud_slot, menu_slot;
enum { SCR_PLAY, SCR_MAIN, SCR_PAUSE, SCR_SET };
static int screen = SCR_MAIN, set_from, menu_item, started, menu_x, menu_y;
static int opt_guide = 2, opt_cam = 1, opt_swing = 1, opt_fps;
static float view_yaw;
static float *menu_quad;
#define HUD_W 640
#define HUD_H 112                       /* top strip + bottom strip, 56 rows each */
#define C_PANEL 0xC80B1410u
#define C_ACC   0xFFF2C14Eu
#define C_DIM   0xFF9DB5A6u
static float sqrtf_(float v);
static uint32_t *cv, cv_pitch; static int cv_w, cv_h;      /* canvas being drawn */
static void canvas(uint32_t *px, uint32_t pitch, int w, int h) {
    cv = px; cv_pitch = pitch; cv_w = w; cv_h = h;
    for (int y = 0; y < h; y++) memset((uint8_t *)px + (size_t)y * pitch, 0, (size_t)w * 4u);
}
static void fill(int x0, int y0, int w, int h, uint32_t c) {
    for (int y = y0 < 0 ? 0 : y0; y < y0 + h && y < cv_h; y++)
        for (int x = x0 < 0 ? 0 : x0; x < x0 + w && x < cv_w; x++)
            ((uint32_t *)((uint8_t *)cv + (size_t)y * cv_pitch))[x] = c;
}
static void card(int x, int y, int w, int h, int r, uint32_t c) {      /* rounded */
    for (int j = 0; j < h; j++) {
        int e = j < r ? r - j : j >= h - r ? r - (h - 1 - j) : 0;
        int in = e ? r - (int)sqrtf_((float)(r * r - e * e)) : 0;
        fill(x + in, y + j, w - 2 * in, 1, c);
    }
}
static int text_w(const char *t, int k) { return (int)fnt_string_width(font, t) * k; }
static void glyphs(const char *t, int pen, int y, int k, uint32_t col) {
    for (; *t; t++) {
        fnt_glyph_t *gl = fnt_get_glyph(font, (uint32_t)(unsigned char)*t);
        if (!gl) continue;
        for (int gy = 0; gy < (int)gl->bitmap_height; gy++)
            for (int gx = 0; gx < (int)gl->bitmap_width; gx++)
                if (fnt_get_pixel(gl, gx, gy)) fill(pen + gx * k, y + gy * k, k, k, col);
        pen += (int)gl->width * k;
    }
}
static void label(const char *t, int x, int y, int k, uint32_t col) {  /* with shadow */
    glyphs(t, x + 1, y + 1, k, 0xB0000000u);
    glyphs(t, x, y, k, col);
}

/* (x, y, u, v) quad, top-left corner of the render target, clip space */
static float *hud_quad, ui_k = 1.0f;      /* UI shrinks in small windows */
static int view_w = (int)WIN_W, view_h_px = (int)WIN_H, menu_sig = -1;
static void build_hud_quad(float *out, uint32_t w, uint32_t h) {
    static const float q[6][2] = { {0,0}, {1,0}, {1,1}, {0,0}, {1,1}, {0,1} };
    static const float cut[4] = { 0, 176, 464, 640 };
    float k = (float)w / 640.0f;
    if (k > 1.0f) k = 1.0f;
    for (int strip = 0; strip < 2; strip++)
        for (int part = 0; part < 3; part++) {
            float pw = (cut[part+1] - cut[part]) * k;
            float x = part == 0 ? 0 : part == 2 ? (float)w - pw : (float)(int)(((float)w - pw) * 0.5f);
            for (int v = 0; v < 6; v++) {
                float px = x + q[v][0] * pw;
                float py = (strip ? (float)h - 56.0f * k : 0.0f) + q[v][1] * 56.0f * k;
                *out++ = px / (float)w * 2.0f - 1.0f;
                *out++ = 1.0f - py / (float)h * 2.0f;
                *out++ = (cut[part] + q[v][0] * (cut[part+1] - cut[part])) / 640.0f;
                *out++ = ((float)strip + q[v][1]) * 0.5f;
            }
        }
}

/* The command stream is fixed apart from the world's vertex count, which
 * is patched into stream[draw_count_slot] every frame. */
static void sampler(uint32_t slot, uint32_t filter, uint32_t wrap, uint32_t bo) {
    emit(GPU3D_CMD_HDR(GPU3D_OP_SET_SAMPLER, 6)); emit(slot); emit(filter); emit(filter); emit(wrap); emit(wrap);
    emit(GPU3D_CMD_HDR(GPU3D_OP_SET_TEXTURE, 4)); emit(GPU3D_STAGE_FRAGMENT); emit(slot); emit(bo);
}
static void target(uint32_t color, uint32_t depth, uint32_t w, uint32_t h, float clear) {
    emit(GPU3D_CMD_HDR(GPU3D_OP_SET_RENDER_TARGETS, 7));
    emit(1); emit(color); emit(GPU3D_NO_BO); emit(GPU3D_NO_BO); emit(GPU3D_NO_BO); emit(depth);
    emit(GPU3D_CMD_HDR(GPU3D_OP_SET_VIEWPORT, 7));
    emit(fbits(0)); emit(fbits(0)); emit(fbits((float)w)); emit(fbits((float)h)); emit(fbits(0)); emit(fbits(1.0f));
    emit(GPU3D_CMD_HDR(GPU3D_OP_CLEAR, 8)); emit(GPU3D_CLEAR_COLOR | GPU3D_CLEAR_DEPTH);
    emit(fbits(clear)); emit(fbits(clear)); emit(fbits(0)); emit(fbits(1.0f)); emit(fbits(1.0f)); emit(0);
}
static void shaders_on(uint32_t vs, uint32_t fs) {
    emit(GPU3D_CMD_HDR(GPU3D_OP_BIND_SHADER, 3)); emit(GPU3D_STAGE_VERTEX); emit(vs);
    emit(GPU3D_CMD_HDR(GPU3D_OP_BIND_SHADER, 3)); emit(GPU3D_STAGE_FRAGMENT); emit(fs);
}
static void quad_draw(uint32_t bo, uint32_t vs, uint32_t fs) {
    emit(GPU3D_CMD_HDR(GPU3D_OP_SET_VERTEX_BUFFER, 5)); emit(0); emit(bo); emit(0); emit(HUD_STRIDE);
    shaders_on(vs, fs);
    emit(GPU3D_CMD_HDR(GPU3D_OP_DRAW, 4)); emit(GPU3D_TOPO_TRIANGLE_LIST); emit(6); emit(0);
}
static void depth_state(int on) {
    emit(GPU3D_CMD_HDR(GPU3D_OP_SET_DEPTH_STENCIL, 5));
    emit(on); emit(on); emit(on ? GPU3D_CMP_LESS : GPU3D_CMP_ALWAYS); emit(0);
}
static void build_stream(uint32_t w, uint32_t h) {
    stream_len = 0;
    emit(GPU3D_CMD_HDR(GPU3D_OP_SET_RASTER, 5)); emit(GPU3D_CULL_NONE); emit(0); emit(0); emit(0);
    emit(GPU3D_CMD_HDR(GPU3D_OP_SET_BLEND, 9)); emit(0);
    emit(GPU3D_BLEND_ONE); emit(GPU3D_BLEND_ZERO); emit(GPU3D_BLEND_OP_ADD);
    emit(GPU3D_BLEND_ONE); emit(GPU3D_BLEND_ZERO); emit(GPU3D_BLEND_OP_ADD); emit(0xF);
    depth_state(1);
    emit(GPU3D_CMD_HDR(GPU3D_OP_SET_VERTEX_LAYOUT, 14)); emit(3);
    for (uint32_t i = 0; i < 3; i++) { emit(0); emit(i * 12u); emit(GPU3D_FMT_R32G32B32_FLOAT); emit(i); }
    emit(GPU3D_CMD_HDR(GPU3D_OP_SET_VERTEX_BUFFER, 5)); emit(0); emit(BO_VERTS); emit(0); emit(VTX_STRIDE);
    for (int s = 0; s < 2; s++) {
        emit(GPU3D_CMD_HDR(GPU3D_OP_SET_CONSTANT_BUFFER, 6));
        emit(s ? GPU3D_STAGE_FRAGMENT : GPU3D_STAGE_VERTEX); emit(0); emit(BO_CONSTS); emit(0); emit(SCENE_CB);
    }
    target(BO_SCENE, BO_DEPTH, w, h, 0.0f);
    sampler(0, GPU3D_FILTER_LINEAR, GPU3D_WRAP_REPEAT, BO_SURFACE);
    shaders_on(SH_VS, SH_FS);
    emit(GPU3D_CMD_HDR(GPU3D_OP_DRAW, 4)); emit(GPU3D_TOPO_TRIANGLE_LIST);
    draw_count_slot = stream_len; emit(0); emit(0);

    depth_state(0);
    emit(GPU3D_CMD_HDR(GPU3D_OP_SET_VERTEX_LAYOUT, 10)); emit(2);
    for (uint32_t i = 0; i < 2; i++) { emit(0); emit(i * 8u); emit(GPU3D_FMT_R32G32_FLOAT); emit(i); }
    target(BO_COLOR, BO_DEPTH, w, h, 0.0f);
    sampler(0, GPU3D_FILTER_LINEAR, GPU3D_WRAP_CLAMP, BO_SCENE);
    quad_draw(BO_FSQ, SH_HUD_VS, SH_FXAA);
    emit(GPU3D_CMD_HDR(GPU3D_OP_SET_BLEND, 9)); emit(1);
    emit(GPU3D_BLEND_SRC_ALPHA); emit(GPU3D_BLEND_INV_SRC_ALPHA); emit(GPU3D_BLEND_OP_ADD);
    emit(GPU3D_BLEND_ZERO); emit(GPU3D_BLEND_ONE);   /* keep the window opaque */
    emit(GPU3D_BLEND_OP_ADD); emit(0xF);
    sampler(0, GPU3D_FILTER_NEAREST, GPU3D_WRAP_CLAMP, BO_HUD);
    quad_draw(BO_HUD_VERTS, SH_HUD_VS, SH_HUD_FS);
    hud_slot = stream_len - 2;
    sampler(0, GPU3D_FILTER_NEAREST, GPU3D_WRAP_CLAMP, BO_MENU);
    quad_draw(BO_MVERTS, SH_HUD_VS, SH_HUD_FS);
    menu_slot = stream_len - 2;
}

/* ── mdw window ───────────────────────────────────────────────────────── */
static wm_shm_t       *mb;                 /* mdw's mailbox                    */
static int             win_id = -1;
static uint32_t       *win_buf;            /* the window's shared pixel buffer */
static uint64_t        win_size;
static char            win_shm[64];
static int             win_w, win_h;       /* current size of that buffer      */
static wm_key_ring_t  *keys;
static uint64_t        keys_size;

static void window_close(void) {
    if (mb && win_id >= 0) {
        wm_request_t rq;
        wm_response_t rs;
        memset(&rq, 0, sizeof(rq));
        rq.cmd = WM_CMD_CLOSE;
        rq.win_id = win_id;
        wm_ipc_call(mb, &rq, &rs, 2000);
        win_id = -1;
    }
    if (keys)    { munmap(keys, (size_t)keys_size); keys = NULL; }
    if (win_buf) { munmap(win_buf, (size_t)win_size); win_buf = NULL; }
}

static int fail(const char *what, int rc) {
    printf("pool8: %s (%d)\n", what, rc);
    window_close();
    gfx2d_close(&gfx);      /* also releases every BO and shader */
    return 1;
}

/* Maps a (new) pixel segment for our window. */
static int map_window(const char *name, uint64_t size) {
    int fd = shm_open(name, O_RDWR, 0, 0);
    if (fd < 0) return -1;
    uint32_t *p = (uint32_t *)mmap(NULL, (size_t)size, PROT_R | PROT_W, MAP_SHARED, fd);
    if (p == MAP_FAILED) return -1;
    if (win_buf) munmap(win_buf, (size_t)win_size);
    win_buf = p;
    win_size = size;
    memcpy(win_shm, name, sizeof(win_shm));
    return 0;
}

/* Returns 0 once our window is gone (closed from the title bar or by a
 * taskbar), 1 otherwise. *minimized is set while it is hidden, *focused while
 * it has the keyboard. If mdw swapped our pixel segment (a resize), the new
 * one is mapped here. */
static int window_poll(int *minimized, int *focused) {
    wm_win_info_t list[WM_MAX_WINDOWS];
    int n = wm_list_windows(mb, list);
    if (n < 0) return 1;                       /* mailbox timeout: try later */
    for (int i = 0; i < n; i++) {
        if (list[i].win_id != win_id) continue;
        *minimized = (list[i].state == WM_STATE_MINIMIZED);
        *focused = list[i].focused;
        if (strcmp(list[i].shm_name, win_shm) != 0 &&
            map_window(list[i].shm_name, list[i].shm_size) == 0) {
            win_w = list[i].w;
            win_h = list[i].h;
        }
        return 1;
    }
    return 0;
}

/* ── 8-ball ───────────────────────────────────────────────────────────── */
#define TX 5.0f        /* half width of the cloth */
#define TZ 10.0f       /* half length */
#define BR 0.28f
#define STEP (1.0f / 240.0f)   /* fixed, so the prediction matches the real shot */
#define SPIN_GAIN 0.45f        /* share of the impact speed follow/draw gives back */
enum { ST_AIM, ST_POWER, ST_ROLL, ST_PLACE, ST_OVER };
static struct { int state, turn, group[2], first, mask, breaking, vs_ai, winner; float aim, power, meter, follow, live_follow; const char *msg; } G;
typedef struct { float x, z, vx, vz, m[3][3]; int on; } pball_t;
static pball_t B[16];
static int dragging, charging, want_quit;
static float cam_x, cam_y, cam_z, view_pitch = 0.55f, ai_wait, step_acc;
static float last_power = 0.5f;        /* what the guide assumes before you pull */
static uint32_t table_stamp = 1;       /* bumped when balls are moved by hand */
static float sqrtf_(float v) { __asm__("sqrtss %0, %0" : "+x"(v)); return v; }
static float len2d(float x, float z) { return sqrtf_(x * x + z * z); }

/* atan2 with the result measured the way G.aim is: from +z towards +x */
static float aim_of(float x, float z) {
    float ax = absf(x), az = absf(z);
    if (ax + az < 1e-6f) return 0.0f;
    float t = minf(ax, az) / maxf(ax, az), t2 = t * t;
    float a = t * (0.99997726f + t2 * (-0.33262347f + t2 * (0.19354346f + t2 * (-0.11643287f +
              t2 * (0.05265332f + t2 * -0.01172120f)))));
    if (ax > az) a = PI_F * 0.5f - a;
    if (z < 0.0f) a = PI_F - a;
    return x < 0.0f ? -a : a;
}
static float wrap_pi(float a) { return fmodf_(a + PI_F, TWO_PI_F) - PI_F; }

static const float pocket[6][2] = { {-TX,-TZ}, {TX,-TZ}, {-TX,0}, {TX,0}, {-TX,TZ}, {TX,TZ} };
static float pocket_r(int p) { return p == 2 || p == 3 ? 0.52f : 0.68f; }
static void place_ball(int i, float x, float z) {
    pball_t *b = &B[i];
    memset(b, 0, sizeof(*b));
    b->x = x; b->z = z; b->on = 1;
    b->m[0][0] = b->m[1][1] = b->m[2][2] = 1.0f;
    table_stamp++;
}
static void new_round(void) {
    static const int order[15] = { 1, 9, 2, 10, 8, 3, 11, 4, 12, 5, 6, 13, 7, 14, 15 };
    int n = 0;
    place_ball(0, rndf(-0.3f, 0.3f), -5.0f);
    for (int row = 0; row < 5; row++)
        for (int k = 0; k <= row; k++, n++)
            place_ball(order[n], ((float)k - 0.5f * row) * 2.02f * BR, 4.0f + row * 1.75f * BR);
    G.state = ST_AIM; G.turn = 0; G.group[0] = G.group[1] = 0; G.breaking = 1;
    G.aim = 0; G.power = 0; G.follow = 0; G.winner = -1; G.msg = "BREAK"; ai_wait = 0;
    dragging = charging = 0; last_power = 0.85f;
}
static int group_of(int i) { return i == 0 || i == 8 ? 0 : i < 8 ? 1 : 2; }   /* 1 solids, 2 stripes */
static int left_in(int g) { int n = 0; for (int i = 1; i < 16; i++) n += B[i].on && group_of(i) == g; return n; }
static int legal(int i) {
    int g = G.group[G.turn];
    if (!g) return i != 8 && i != 0;
    return left_in(g) ? group_of(i) == g : i == 8;
}
/* cue speed for a power of 0..1: fine control for soft shots */
static float speed_of(float p) { return 1.5f + 14.0f * p + 15.0f * p * p; }
static float power_of(float v) { return clampf((sqrtf_(196.0f + 60.0f * maxf(v - 1.5f, 0.0f)) - 14.0f) / 30.0f, 0.0f, 1.0f); }

/* point the cue at the nearest ball the player may hit */
static void auto_aim(void) {
    float best = 1e9f;
    for (int i = 1; i < 16; i++) {
        if (!B[i].on || !legal(i)) continue;
        float dx = B[i].x - B[0].x, dz = B[i].z - B[0].z, d = dx * dx + dz * dz;
        if (d < best) { best = d; G.aim = aim_of(dx, dz); }
    }
}
static void shoot(float power) {
    float v = speed_of(power);
    B[0].vx = sinf_(G.aim) * v; B[0].vz = cosf_(G.aim) * v;
    G.first = -1; G.mask = 0; G.msg = ""; G.state = ST_ROLL;
    G.live_follow = G.follow; step_acc = 0; last_power = power; dragging = charging = 0;
}
static void settle(void) {                       /* the rules, once all is still */
    int me = G.turn, g = G.group[me], scratch = G.mask & 1;
    int before = 0;                               /* own balls on the table before the shot */
    for (int i = 1; i < 16; i++) before += g && group_of(i) == g && (B[i].on || (G.mask >> i & 1));
    int want8 = g && !before;
    int foul = scratch || G.first < 0 ||
               (want8 ? G.first != 8 : g ? group_of(G.first) != g : G.first == 8 && !G.breaking);
    table_stamp++;
    if (G.mask & (1 << 8)) {
        if (G.breaking) place_ball(8, 0, 4.0f);
        else { G.winner = want8 && !foul ? me : !me; G.state = ST_OVER; G.msg = "GAME OVER"; return; }
    }
    int scored = 0;
    for (int i = 1; i < 16; i++) {
        if (!(G.mask >> i & 1) || i == 8) continue;
        if (!g && !foul && !G.breaking) { g = G.group[me] = group_of(i); G.group[!me] = 3 - g; }
        if (!g || group_of(i) == g) scored = 1;
    }
    G.breaking = 0;
    if (foul || !scored) G.turn = !me;
    if (scratch) place_ball(0, 0, -5.0f);
    G.state = foul ? ST_PLACE : ST_AIM;
    G.msg = foul ? "FOUL - BALL IN HAND" : "";
    G.power = 0; G.follow = 0; ai_wait = 0; last_power = 0.5f;
    auto_aim();
}
static void roll(pball_t *b, float dx, float dz) {       /* turn the ball's pattern */
    float d = len2d(dx, dz);
    if (d < 1e-6f) return;
    float ax = dz / d, az = -dx / d, c = cosf_(d / BR), s = sinf_(d / BR);
    for (int i = 0; i < 3; i++) {
        float *v = b->m[i], k = (ax * v[0] + az * v[2]) * (1.0f - c);
        float x = v[0] * c - az * v[1] * s + ax * k;
        float y = v[1] * c + (az * v[0] - ax * v[2]) * s;
        float z = v[2] * c + ax * v[1] * s + az * k;
        v[0] = x; v[1] = y; v[2] = z;
    }
}
/* One fixed step of a table. Used by the real game and by the prediction.
 * Returns a mask of the balls whose direction changed (hit, cushion, stop). */
static int table_step(pball_t *t, int *first, int *mask, float *follow) {
    int turned = 0;
    for (int i = 0; i < 16; i++) {
        pball_t *b = &t[i];
        if (!b->on || (b->vx == 0 && b->vz == 0)) continue;
        float v = len2d(b->vx, b->vz);
        float k = v > 1.8f * STEP + 0.03f ? (v - (1.2f + v * 0.12f) * STEP) / v : 0;
        if (k == 0) turned |= 1 << i;
        b->vx *= k; b->vz *= k;
        b->x += b->vx * STEP; b->z += b->vz * STEP;
        for (int p = 0; p < 6; p++)
            if (len2d(b->x - pocket[p][0], b->z - pocket[p][1]) < pocket_r(p)) {
                b->on = 0; b->vx = b->vz = 0; *mask |= 1 << i; turned |= 1 << i;
            }
        if (!b->on) continue;
        if (absf(b->x) > TX - BR) { b->x = clampf(b->x, BR - TX, TX - BR); b->vx *= -0.8f; turned |= 1 << i; }
        if (absf(b->z) > TZ - BR) { b->z = clampf(b->z, BR - TZ, TZ - BR); b->vz *= -0.8f; turned |= 1 << i; }
    }
    for (int i = 0; i < 16; i++) {
        pball_t *a = &t[i];
        if (!a->on) continue;
        for (int j = i + 1; j < 16; j++) {
            pball_t *b = &t[j];
            if (!b->on) continue;
            float dx = b->x - a->x, dz = b->z - a->z, d2 = dx * dx + dz * dz;
            if (d2 >= 4 * BR * BR || d2 < 1e-6f) continue;
            float d = sqrtf_(d2), nx = dx / d, nz = dz / d, push = BR - 0.5f * d;
            a->x -= nx * push; a->z -= nz * push; b->x += nx * push; b->z += nz * push;
            if (i == 0 && *first < 0) *first = j;
            float u = (a->vx - b->vx) * nx + (a->vz - b->vz) * nz;
            if (u <= 0) continue;
            float ovx = a->vx, ovz = a->vz;
            u *= 0.975f;
            a->vx -= u * nx; a->vz -= u * nz; b->vx += u * nx; b->vz += u * nz;
            turned |= (1 << i) | (1 << j);
            if (i == 0 && *follow != 0) {            /* follow / draw bites once */
                a->vx += ovx * *follow * SPIN_GAIN; a->vz += ovz * *follow * SPIN_GAIN;
                *follow = 0;
            }
        }
    }
    return turned;
}
static int table_moving(const pball_t *t) {
    for (int i = 0; i < 16; i++) if (t[i].on && (t[i].vx != 0 || t[i].vz != 0)) return 1;
    return 0;
}
static void physics(float dt) {
    float ox[16], oz[16];
    for (int i = 0; i < 16; i++) { ox[i] = B[i].x; oz[i] = B[i].z; }
    step_acc += dt;
    while (step_acc >= STEP && table_moving(B)) {
        table_step(B, &G.first, &G.mask, &G.live_follow);
        step_acc -= STEP;
    }
    for (int i = 0; i < 16; i++) if (B[i].on) roll(&B[i], B[i].x - ox[i], B[i].z - oz[i]);
    if (!table_moving(B)) settle();
}

/* ── shot prediction: play the shot on a copy of the table ─────────────── */
#define PATH_MAX_PTS 48
typedef struct { float x[PATH_MAX_PTS], z[PATH_MAX_PTS]; int n, potted; } path_t;
static struct {
    path_t path[16];
    float ghost_x, ghost_z;
    int first, mask;
    uint32_t key[5];
} P;

static void path_add(int i, float x, float z) {
    path_t *p = &P.path[i];
    if (p->n && len2d(x - p->x[p->n - 1], z - p->z[p->n - 1]) < 0.06f) return;
    if (p->n < PATH_MAX_PTS) { p->x[p->n] = x; p->z[p->n] = z; p->n++; }
}
static void predict(float power) {
    uint32_t key[5] = { fbits(G.aim), fbits(power), fbits(G.follow), table_stamp, fbits(B[0].x + 31.0f * B[0].z) };
    if (memcmp(key, P.key, sizeof(key)) == 0) return;
    memcpy(P.key, key, sizeof(key));

    pball_t t[16];
    memcpy(t, B, sizeof(t));
    for (int i = 0; i < 16; i++) { P.path[i].n = 0; P.path[i].potted = 0; }
    float v = speed_of(power), follow = G.follow;
    t[0].vx = sinf_(G.aim) * v; t[0].vz = cosf_(G.aim) * v;
    path_add(0, t[0].x, t[0].z);
    int first = -1, mask = 0, started_mask = 1;
    for (int n = 0; n < 240 * 12 && table_moving(t); n++) {
        float px[16], pz[16];
        for (int i = 0; i < 16; i++) { px[i] = t[i].x; pz[i] = t[i].z; }
        int had = first;
        int turned = table_step(t, &first, &mask, &follow);
        if (had < 0 && first >= 0) { P.ghost_x = t[0].x; P.ghost_z = t[0].z; }
        for (int i = 0; i < 16; i++) {
            if (!(turned >> i & 1)) continue;
            if (!(started_mask >> i & 1)) { path_add(i, px[i], pz[i]); started_mask |= 1 << i; }
            path_add(i, t[i].x, t[i].z);
        }
    }
    for (int i = 0; i < 16; i++) {
        if (P.path[i].n) path_add(i, t[i].x, t[i].z);
        P.path[i].potted = mask >> i & 1;
    }
    P.first = first; P.mask = mask;
}
static void press_action(void);
static int resize_targets(uint32_t w, uint32_t h, int shared, uint32_t **px, uint64_t *size, uint32_t *pitch) {
    uint32_t color, depth, scene;
    if (make_image(w, h, GPU3D_FMT_B8G8R8A8_UNORM,
                   GPU3D_BO_SAMPLED | GPU3D_BO_RENDER_TARGET | (shared ? 0 : GPU3D_BO_CPU_MAP), &color) ||
        make_image(w, h, GPU3D_FMT_D32_FLOAT, GPU3D_BO_DEPTH_STENCIL, &depth) ||
        make_image(w, h, GPU3D_FMT_B8G8R8A8_UNORM, GPU3D_BO_SAMPLED | GPU3D_BO_RENDER_TARGET, &scene)) return -1;
    if (shared) {
        gfx2d_gpu3d_bo_share_t sh;
        if (gfx2d_gpu3d_bo_export(&gfx, color, &sh) ||
            wm_set_surface(mb, win_id, sh.share_id, w, h, GPU3D_FMT_B8G8R8A8_UNORM)) return -1;
    } else {
        if (*px) munmap(*px, (size_t)*size);
        if (gfx2d_gpu3d_bo_map(&gfx, color, (void **)px, size, pitch)) return -1;
    }
    gfx2d_gpu3d_bo_destroy(&gfx, bos[BO_COLOR]);
    gfx2d_gpu3d_bo_destroy(&gfx, bos[BO_DEPTH]);
    gfx2d_gpu3d_bo_destroy(&gfx, bos[BO_SCENE]);
    bos[BO_COLOR] = color; bos[BO_DEPTH] = depth; bos[BO_SCENE] = scene;
    return 0;
}
static void place_menu(void) {
    static const float q[6][2] = { {0,0}, {1,0}, {1,1}, {0,0}, {1,1}, {0,1} };
    float *o = menu_quad;
    for (int i = 0; i < 6; i++) {
        *o++ = ((float)menu_x + q[i][0] * MENU_W * ui_k) / (float)view_w * 2.0f - 1.0f;
        *o++ = 1.0f - ((float)menu_y + q[i][1] * MENU_H * ui_k) / (float)view_h_px * 2.0f;
        *o++ = q[i][0]; *o++ = q[i][1];
    }
    gfx2d_gpu3d_bo_dirty(&gfx, bos[BO_MVERTS], 0, 0, 6u * HUD_STRIDE, 1);
}
/* ── AI: line up "ghost ball" shots, take the easiest ──────────────────── */
static int clear_path(float x0, float z0, float x1, float z1, int skip) {
    float dx = x1 - x0, dz = z1 - z0, l2 = dx * dx + dz * dz + 1e-6f;
    for (int i = 1; i < 16; i++) {
        if (i == skip || !B[i].on) continue;
        float u = clampf(((B[i].x - x0) * dx + (B[i].z - z0) * dz) / l2, 0, 1);
        if (len2d(B[i].x - x0 - u * dx, B[i].z - z0 - u * dz) < 1.95f * BR) return 0;
    }
    return 1;
}
static float ai_power;
static void ai_plan(void) {
    float best = -1.0f;
    pball_t *c = &B[0];
    for (int i = 1; i < 16; i++) {
        if (!B[i].on || !legal(i)) continue;
        if (best < 0) {                                       /* fallback */
            G.aim = aim_of(B[i].x - c->x, B[i].z - c->z);
            ai_power = 0.5f; best = 0; }
        for (int p = 0; p < 6; p++) {
            float px = pocket[p][0] * 0.96f - B[i].x, pz = pocket[p][1] * 0.98f - B[i].z, pl = len2d(px, pz);
            float gx = B[i].x - px / pl * 2 * BR, gz = B[i].z - pz / pl * 2 * BR;
            float cx = gx - c->x, cz = gz - c->z, cl = len2d(cx, cz) + 1e-4f;
            float cut = (cx * px + cz * pz) / (cl * pl), score = cut * cut / (1.0f + 0.15f * (cl + pl));
            if (cut < 0.3f || score <= best || !clear_path(c->x, c->z, gx, gz, i) ||
                !clear_path(B[i].x, B[i].z, pocket[p][0], pocket[p][1], i)) continue;
            best = score;
            G.aim = aim_of(cx, cz);
            ai_power = power_of(3.0f + 27.0f * clampf((cl + pl / cut) * 0.035f + 0.12f, 0.15f, 0.85f));
        }
    }
    if (G.breaking) ai_power = 1.0f;
}
static int ai_turn(void) { return screen == SCR_MAIN || (screen == SCR_SET && set_from == SCR_MAIN) || (G.vs_ai && G.turn == 1); }
static void ai_step(float dt) {
    ai_wait += dt;
    if (G.state == ST_PLACE && ai_wait > 0.6f) { G.state = ST_AIM; ai_wait = 0; }
    else if (G.state == ST_AIM && ai_wait > 0.8f) {
        static const float err[3] = { 0.035f, 0.012f, 0.002f };
        G.follow = 0; ai_plan(); G.aim += rndf(-err[opt_swing], err[opt_swing]);
        G.state = ST_POWER; ai_wait = 0;
    } else if (G.state == ST_POWER) {
        G.power = minf(ai_power, ai_wait);
        if (ai_wait > ai_power + 0.3f) shoot(ai_power);
    } else if (G.state == ST_OVER && ai_wait > 3.0f && screen == SCR_MAIN) new_round();
}
static int spot_free(void) {
    for (int i = 1; i < 16; i++)
        if (B[i].on && len2d(B[i].x - B[0].x, B[i].z - B[0].z) < 2 * BR) return 0;
    return 1;
}
static uint8_t held[4];                 /* left, right, up, down */
static int shift_down;
static float aim_held;
static void game_step(float dt, int live) {
    if (G.state == ST_ROLL) { physics(dt); return; }
    if (ai_turn()) { ai_step(dt); return; }
    if (!live) return;
    int side = held[1] - held[0];
    if (G.state == ST_AIM || G.state == ST_POWER) {
        /* a tap nudges, holding speeds up; Shift stays slow */
        aim_held = side ? minf(aim_held + dt, 1.2f) : 0.0f;
        float rate = shift_down ? 0.03f : 0.06f + aim_held * aim_held * 0.9f;
        G.aim = wrap_pi(G.aim + (float)side * rate * dt);
    }
    if (G.state == ST_POWER && charging) {
        G.meter += dt * 0.7f;
        float m = fmodf_(G.meter, 2.0f);
        G.power = m > 1.0f ? 2.0f - m : m;
    }
    if (G.state == ST_PLACE) {
        float fwd = (float)(held[2] - held[3]) * 4.0f * dt, right = (float)side * 4.0f * dt;
        float s = sinf_(view_yaw), c = cosf_(view_yaw);
        B[0].x = clampf(B[0].x + s * fwd + c * right, BR - TX, TX - BR);
        B[0].z = clampf(B[0].z + c * fwd - s * right, BR - TZ, TZ - BR);
    }
}
static void cancel_shot(void) {
    if (G.state == ST_POWER) { G.state = ST_AIM; G.power = 0; }
    dragging = charging = 0;
}
/* a click or Space / Enter that is not the start of a swing */
static void press_action(void) {
    if (G.state == ST_OVER) new_round();
    else if (ai_turn()) return;
    else if (G.state == ST_PLACE) {
        if (spot_free()) { G.state = ST_AIM; G.msg = ""; table_stamp++; auto_aim(); }
    }
}

/* ── menus and HUD ────────────────────────────────────────────────────── */
static __typeof__(G) parked;
static pball_t parked_b[16];
static void main_menu(void) {
    parked = G; memcpy(parked_b, B, sizeof(B));
    screen = SCR_MAIN; menu_item = 0; new_round(); G.vs_ai = 0;
}
static int menu_count(void) { return screen == SCR_SET ? 5 : screen == SCR_PAUSE ? 5 : started ? 5 : 4; }
static void item_text(int i, char *o, size_t n) {
    static const char *onoff[2] = { "OFF", "ON" }, *skill[3] = { "EASY", "NORMAL", "HARD" };
    static const char *guide[3] = { "OFF", "SHORT", "FULL" };
    static const char *pm[5] = { "RESUME", "NEW RACK", "SETTINGS", "MAIN MENU", "QUIT" };
    static const char *mm[5] = { "CONTINUE", "PLAY VS AI", "2 PLAYERS", "SETTINGS", "QUIT" };
    if (screen == SCR_PAUSE) snprintf(o, n, "%s", pm[i]);
    else if (screen == SCR_MAIN) snprintf(o, n, "%s", mm[started ? i : i + 1]);
    else if (i == 0) snprintf(o, n, "AI: %s", skill[opt_swing]);
    else if (i == 1) snprintf(o, n, "VIEW: %s", opt_cam == 2 ? "TOP" : "CUE");
    else if (i == 2) snprintf(o, n, "AIM GUIDE: %s", guide[opt_guide]);
    else if (i == 3) snprintf(o, n, "SHOW FPS: %s", onoff[opt_fps]);
    else snprintf(o, n, "BACK");
}
static void draw_menu(void) {
    char t[32];
    canvas(menu_px, menu_pitch, MENU_W, MENU_H);
    card(0, 0, MENU_W, MENU_H, 14, C_PANEL);
    label(screen == SCR_MAIN ? "8-BALL" : screen == SCR_PAUSE ? "PAUSED" : "SETTINGS", 20, 16, 3, 0xFFFFFFFFu);
    for (int i = 0; i < menu_count(); i++) {
        int y = ROW_Y + i * ROW_H, on = i == menu_item;
        if (on) card(10, y, MENU_W - 20, ROW_H - 4, 8, C_ACC);
        item_text(i, t, sizeof(t));
        glyphs(t, 20, y + 4, 1, on ? 0xFF10201Au : 0xFFFFFFFFu);
    }
    label("ENTER OR CLICK: SELECT", 20, MENU_H - 22, 1, C_DIM);
}
static const uint32_t ball_argb[8] = { 0xFFF2EBD1u, 0xFFF5B808u, 0xFF1033B8u, 0xFFD6100Du,
                                       0xFF571485u, 0xFFF56605u, 0xFF057033u, 0xFF7A0A17u };
static void hud_ball(int x, int y, int i) {
    if (i == 8) card(x - 1, y - 1, 14, 14, 7, 0xFFC8C8C8u);
    if (i <= 8) card(x, y, 12, 12, 6, i == 8 ? 0xFF090909u : ball_argb[i]);
    else {                                                  /* striped */
        card(x, y, 12, 12, 6, 0xFFF2EBD1u);
        fill(x, y + 3, 12, 6, ball_argb[i - 8]);
    }
}
static void hud_update(unsigned fps) {
    static uint32_t last;
    static const char *gn[3] = { "OPEN TABLE", "SOLIDS", "STRIPES" };
    char a[48];
    int scratch_risk = opt_guide == 2 && (G.state == ST_AIM || G.state == ST_POWER) && !ai_turn() && (P.mask & 1);
    uint32_t sig = (uint32_t)G.state + 8u * (uint32_t)(G.turn + 2 * (G.group[0] + 3 * (int)(G.power * 100)));
    sig = sig * 31u + (uint32_t)(left_in(1) * 16 + left_in(2)) + (uint32_t)(uintptr_t)G.msg + (opt_fps ? fps * 7919u : 0) + (uint32_t)G.vs_ai;
    sig = sig * 31u + (uint32_t)(int)(G.follow * 4.0f + 8.0f) + 32u * (uint32_t)scratch_risk + table_stamp * 64u;
    if (sig == last) return;
    last = sig;
    canvas(hud_px, hud_pitch, HUD_W, HUD_H);
    for (int p = 0; p < 2; p++) {
        int x = p ? HUD_W - 168 : 8, g = G.group[p];
        card(x, 4, 160, 50, 10, C_PANEL);
        if (G.turn == p) fill(x + 10, 51, 140, 3, C_ACC);
        label(p && G.vs_ai ? "AI" : p ? "PLAYER 2" : "PLAYER 1", x + 10, 8, 2, G.turn == p ? C_ACC : C_DIM);
        if (!g) label(gn[0], x + 10, 36, 1, 0xFFFFFFFFu);
        else if (!left_in(g)) { hud_ball(x + 10, 37, 8); label("ON THE 8", x + 28, 36, 1, 0xFFFFFFFFu); }
        else {
            int bx = x + 10;
            for (int i = 1; i < 16; i++)
                if (B[i].on && group_of(i) == g) { hud_ball(bx, 37, i); bx += 18; }
        }
    }
    const char *m = G.state == ST_OVER ? (G.winner == 0 ? "PLAYER 1 WINS - CLICK" : G.vs_ai ? "AI WINS - CLICK" : "PLAYER 2 WINS - CLICK")
                  : G.state == ST_PLACE ? "FOUL: MOVE CUE BALL, CLICK" : scratch_risk ? "CUE BALL WILL DROP!" : G.msg;
    if (m[0]) label(m, (HUD_W - text_w(m, 1)) / 2, 62, 1, scratch_risk ? 0xFFFF6B5Au : C_ACC);
    if (G.state == ST_AIM || G.state == ST_POWER) {
        card(194, 82, 252, 18, 8, C_PANEL);
        fill(200, 86, (int)(G.power * 240), 10, G.power < 0.7f ? C_ACC : 0xFFE8603Cu);
        for (int q = 1; q < 4; q++) fill(200 + q * 60, 86, 1, 10, 0x80FFFFFFu);
        /* where the tip strikes the cue ball */
        card(586, 66, 36, 36, 18, 0xFFF2EBD1u);
        card(601, 81 - (int)(G.follow * 11.0f), 7, 7, 3, 0xFFC0261Cu);
        label(G.follow > 0 ? "FOLLOW" : G.follow < 0 ? "DRAW" : "CENTRE", 524, 78, 1, C_DIM);
        label("W/S SPIN", 16, 72, 1, C_DIM);
        label("V VIEW  G GUIDE", 16, 90, 1, C_DIM);
    }
    if (opt_fps) { snprintf(a, sizeof(a), "%u FPS", fps); label(a, 290, 8, 1, C_DIM); }
    gfx2d_gpu3d_bo_dirty(&gfx, bos[BO_HUD], 0, 0, HUD_W, HUD_H);
}
static void change(int i, int d) {
    if (i == 0) opt_swing = (opt_swing + 3 + d) % 3;
    else if (i == 1) opt_cam = opt_cam == 2 ? 1 : 2;
    else if (i == 2) opt_guide = (opt_guide + 3 + d) % 3;
    else if (i == 3) opt_fps = !opt_fps;
}
static void back(void) {
    if (screen == SCR_SET) { screen = set_from; menu_item = 0; }
    else if (screen == SCR_PAUSE) screen = SCR_PLAY;
}
static void menu_choose(int *quit) {
    int i = menu_item, k = screen == SCR_MAIN && !started ? i + 1 : i;
    if (screen == SCR_SET) { if (i == 4) back(); else change(i, 1); }
    else if (screen == SCR_PAUSE) {
        if (i == 0) screen = SCR_PLAY;
        else if (i == 1) { new_round(); screen = SCR_PLAY; }
        else if (i == 2) { set_from = screen; screen = SCR_SET; menu_item = 0; }
        else if (i == 3) main_menu();
        else *quit = 1;
    } else if (k == 0) { G = parked; memcpy(B, parked_b, sizeof(B)); table_stamp++; screen = SCR_PLAY; }
    else if (k <= 2) { new_round(); G.vs_ai = k == 1; screen = SCR_PLAY; started = 1; }
    else if (k == 3) { set_from = screen; screen = SCR_SET; menu_item = 0; }
    else *quit = 1;
}
static void menu_side(int d) { if (screen == SCR_SET) change(menu_item, d); }
static void open_pause(void) {
    cancel_shot();
    screen = SCR_PAUSE; menu_item = 0;
}

/* ── mouse ────────────────────────────────────────────────────────────── */
static wm_mouse_ring_t *mice;
static int pull_y, turn_x;
static float press_x, press_z;          /* table point where a top-view pull began */
/* cast a ray through the pointer onto the plane of the ball centres */
static int pick(int mx, int my, float *x, float *z) {
    float nx = 2.0f * mx / view_w - 1.0f, ny = 1.0f - 2.0f * my / view_h_px;
    float hx = nx * view_w / view_h_px / 1.732f, vy = ny / 1.732f;
    float c = cosf_(view_pitch), s = sinf_(view_pitch);
    float dy = vy * c - s, hz = vy * s + c;
    if (dy > -0.05f) return 0;
    float t = (BR - cam_y) / dy, sy = sinf_(view_yaw), cy = cosf_(view_yaw);
    *x = cam_x + t * (hx * cy + hz * sy);
    *z = cam_z + t * (-hx * sy + hz * cy);
    return 1;
}
static void move_cue(int mx, int my) {
    float x, z;
    if (!pick(mx, my, &x, &z)) return;
    B[0].x = clampf(x, BR - TX, TX - BR);
    B[0].z = clampf(z, BR - TZ, TZ - BR);
}
/* how hard the current pull is, 0..1 */
static float pull_power(int mx, int my) {
    if (opt_cam == 2) {                          /* top view: drag away from the shot */
        float x, z;
        if (!pick(mx, my, &x, &z)) return G.power;
        return clampf(-((x - press_x) * sinf_(G.aim) + (z - press_z) * cosf_(G.aim)) / 5.0f, 0.0f, 1.0f);
    }
    return clampf((float)(my - pull_y) / maxf(80.0f, (float)view_h_px * 0.38f), 0.0f, 1.0f);
}
static void poll_mouse(void) {
    wm_mouse_event_t e;
    while (mice && wm_mouse_ring_pop(mice, &e)) {
        if (screen != SCR_PLAY) {
            int y = (int)((float)((int)e.y - menu_y) / ui_k) - ROW_Y, x = (int)((float)((int)e.x - menu_x) / ui_k);
            int row = (x >= 12 && x < (int)MENU_W - 12 && y >= 0) ? y / ROW_H : -1;
            if (row >= 0 && row < menu_count()) {
                if (e.type == WM_MOUSE_MOVE) menu_item = row;
                if (e.type == WM_MOUSE_DOWN && (e.changed & WM_MBTN_LEFT)) { menu_item = row; menu_choose(&want_quit); }
            }
            continue;
        }
        if (ai_turn() && G.state != ST_OVER) continue;
        if (G.state == ST_PLACE) {
            if (e.type == WM_MOUSE_MOVE) move_cue((int)e.x, (int)e.y);
            if (e.type == WM_MOUSE_DOWN && (e.changed & WM_MBTN_LEFT)) press_action();
            continue;
        }
        if (e.type == WM_MOUSE_WHEEL && (G.state == ST_AIM || G.state == ST_POWER))
            G.aim = wrap_pi(G.aim + (float)e.wheel * 0.004f);
        if (e.type == WM_MOUSE_DOWN && (e.changed & WM_MBTN_LEFT)) {
            if (G.state == ST_AIM) {
                if (pick((int)e.x, (int)e.y, &press_x, &press_z)) {
                    G.state = ST_POWER; G.power = 0; G.msg = ""; dragging = 1; pull_y = e.y;
                }
            } else if (G.state == ST_OVER) press_action();
        }
        if (e.type == WM_MOUSE_DOWN && (e.changed & WM_MBTN_RIGHT)) { turn_x = e.x; cancel_shot(); }
        if (e.type == WM_MOUSE_MOVE) {
            /* the aim is locked while pulling, so a shaky hand cannot spoil it */
            if (dragging) G.power = pull_power((int)e.x, (int)e.y);
            else if ((e.buttons & WM_MBTN_RIGHT) && G.state == ST_AIM) {
                G.aim = wrap_pi(G.aim + (float)(e.x - turn_x) * 0.004f);
                turn_x = e.x;
            } else if (opt_cam == 2 && G.state == ST_AIM) {
                float x, z;
                if (pick((int)e.x, (int)e.y, &x, &z) && len2d(x - B[0].x, z - B[0].z) > 2 * BR)
                    G.aim = aim_of(x - B[0].x, z - B[0].z);
            }
        }
        if (e.type == WM_MOUSE_UP && (e.changed & WM_MBTN_LEFT) && dragging) {
            G.power = pull_power((int)e.x, (int)e.y);
            if (G.power < 0.03f) cancel_shot();         /* no pull: cancel */
            else shoot(G.power);
        }
    }
}

static void cross3(const float a[3], const float b[3], float o[3]) {
    o[0] = a[1]*b[2] - a[2]*b[1]; o[1] = a[2]*b[0] - a[0]*b[2]; o[2] = a[0]*b[1] - a[1]*b[0];
}
static void unit3(float v[3]) {
    float l = sqrtf_(v[0]*v[0] + v[1]*v[1] + v[2]*v[2]);
    if (l > 1e-6f) { v[0] /= l; v[1] /= l; v[2] /= l; }
}
/* flat triangle whose normal points away from `in` (or towards it: sign -1) */
static void tri(const float a[3], const float b[3], const float c[3], const float in[3], float sign, const float col[3]) {
    float e[3], f[3], n[3];
    for (int m = 0; m < 3; m++) { e[m] = b[m] - a[m]; f[m] = c[m] - a[m]; }
    cross3(e, f, n); unit3(n);
    float d = n[0]*(a[0]-in[0]) + n[1]*(a[1]-in[1]) + n[2]*(a[2]-in[2]);
    if (d * sign < 0) { n[0] = -n[0]; n[1] = -n[1]; n[2] = -n[2]; }
    put_vertex(a, n, col); put_vertex(b, n, col); put_vertex(c, n, col);
}
/* round, smooth-shaded tube from a (radius r0) to b (radius r1) */
static void tube(const float a[3], const float b[3], float r0, float r1, const float col[3]) {
    float d[3] = { b[0]-a[0], b[1]-a[1], b[2]-a[2] }, u[3], v[3];
    const float ref[3] = { absf(d[1]) > absf(d[0]) ? 1.0f : 0.0f, absf(d[1]) > absf(d[0]) ? 0.0f : 1.0f, 0.0f };
    cross3(d, ref, u); unit3(u); cross3(d, u, v); unit3(v);
    for (int i = 0; i < 8; i++) {
        float p[4][3], n[4][3];
        for (int k = 0; k < 4; k++) {
            float t = TWO_PI_F * (float)(i + (k == 1 || k == 2)) / 8.0f, cs = cosf_(t), sn = sinf_(t);
            for (int m = 0; m < 3; m++) {
                n[k][m] = u[m]*cs + v[m]*sn;
                p[k][m] = (k < 2 ? a[m] : b[m]) + n[k][m] * (k < 2 ? r0 : r1);
            }
        }
        static const int q[6] = { 0, 1, 2, 0, 2, 3 };
        for (int k = 0; k < 6; k++) put_vertex(p[q[k]], n[q[k]], col);
    }
}
/* ── scene ────────────────────────────────────────────────────────────── */
/* material tags in the red channel, read by pool8.frag.mdsl */
#define M_GLOW(r) ((r) + 2.0f)
#define M_FELT(r) ((r) + 4.0f)
#define M_WOOD(r) ((r) + 8.0f)
#define M_FLOOR(r) ((r) + 12.0f)

static const float ball_rgb[9][3] = { {0.95f,0.93f,0.85f}, {0.96f,0.72f,0.03f}, {0.10f,0.30f,0.90f}, {0.90f,0.08f,0.06f},
    {0.55f,0.16f,0.80f}, {0.96f,0.40f,0.03f}, {0.05f,0.62f,0.28f}, {0.70f,0.08f,0.14f}, {0.02f,0.02f,0.02f} };

static void quad(const float a[3], const float b[3], const float c[3], const float d[3], const float n[3], const float col[3]) {
    put_vertex(a, n, col); put_vertex(b, n, col); put_vertex(c, n, col);
    put_vertex(a, n, col); put_vertex(c, n, col); put_vertex(d, n, col);
}
static void plane(float x0, float x1, float z0, float z1, float y, float r, float g, float b) {
    const float col[3] = { r, g, b }, n[3] = { 0, 1, 0 };
    const float p[3] = { x0, y, z0 }, q[3] = { x1, y, z0 }, u[3] = { x1, y, z1 }, v[3] = { x0, y, z1 };
    quad(p, q, u, v, n, col);
}
/* flat ring (r0 = 0: a disc). clip: keep only the parts beyond the cushions */
static void ring(float x, float z, float r0, float r1, float y, int sides, int clip, const float col[3]) {
    const float n[3] = { 0, 1, 0 };
    float s0 = 0.0f, c0 = 1.0f;
    for (int i = 0; i < sides; i++) {
        float a = TWO_PI_F * (float)(i + 1) / (float)sides, s1 = sinf_(a), c1 = cosf_(a);
        float mx = x + (c0 + c1) * 0.25f * r1, mz = z + (s0 + s1) * 0.25f * r1;
        if (!clip || absf(mx) > TX || absf(mz) > TZ) {
            const float p[3] = { x + c0 * r0, y, z + s0 * r0 }, q[3] = { x + c0 * r1, y, z + s0 * r1 };
            const float u[3] = { x + c1 * r1, y, z + s1 * r1 }, v[3] = { x + c1 * r0, y, z + s1 * r0 };
            quad(p, q, u, v, n, col);
        }
        s0 = s1; c0 = c1;
    }
}
static void ribbon(float x0, float z0, float x1, float z1, float w, float y, const float col[3]) {
    float dx = x1 - x0, dz = z1 - z0, l = len2d(dx, dz);
    if (l < 1e-4f) return;
    float ox = dz / l * w, oz = -dx / l * w;
    const float n[3] = { 0, 1, 0 };
    const float a[3] = { x0 + ox, y, z0 + oz }, b[3] = { x1 + ox, y, z1 + oz };
    const float c[3] = { x1 - ox, y, z1 - oz }, d[3] = { x0 - ox, y, z0 - oz };
    quad(a, b, c, d, n, col);
}
/* a length of cushion: nose from a to b on the edge of the cloth, (ox, oz)
 * pointing out to the rail; the ends are cut back to form the pocket jaws */
static void cushion(float ax, float az, float bx, float bz, float ox, float oz) {
    const float col[3] = { M_FELT(0.03f), 0.34f, 0.22f };
    float dx = bx - ax, dz = bz - az, l = len2d(dx, dz);
    dx /= l; dz /= l;
    const float na[3] = { ax, 0.30f, az }, nb[3] = { bx, 0.30f, bz };
    const float ta[3] = { ax + ox * 0.44f - dx * 0.24f, 0.46f, az + oz * 0.44f - dz * 0.24f };
    const float tb[3] = { bx + ox * 0.44f + dx * 0.24f, 0.46f, bz + oz * 0.44f + dz * 0.24f };
    const float la[3] = { ax + ox * 0.14f - dx * 0.08f, 0.0f, az + oz * 0.14f - dz * 0.08f };
    const float lb[3] = { bx + ox * 0.14f + dx * 0.08f, 0.0f, bz + oz * 0.14f + dz * 0.08f };
    const float oa[3] = { ta[0], 0.0f, ta[2] }, ob[3] = { tb[0], 0.0f, tb[2] };
    const float in[3] = { (ax + bx) * 0.5f + ox * 0.3f, 0.2f, (az + bz) * 0.5f + oz * 0.3f };
    tri(na, nb, tb, in, 1, col); tri(na, tb, ta, in, 1, col);       /* top */
    tri(la, lb, nb, in, 1, col); tri(la, nb, na, in, 1, col);       /* nose face */
    tri(oa, la, na, in, 1, col); tri(oa, na, ta, in, 1, col);       /* jaws */
    tri(ob, lb, nb, in, 1, col); tri(ob, nb, tb, in, 1, col);
}
/* the leather cup behind a pocket, from the cloth up to the rail top */
static void pocket_wall(float x, float z, float r) {
    const float col[3] = { 0.07f, 0.04f, 0.025f };
    float s0 = 0.0f, c0 = 1.0f;
    for (int i = 0; i < 24; i++) {
        float a = TWO_PI_F * (float)(i + 1) / 24.0f, s1 = sinf_(a), c1 = cosf_(a);
        float mx = x + (c0 + c1) * 0.5f * r, mz = z + (s0 + s1) * 0.5f * r;
        if (absf(mx) > TX || absf(mz) > TZ) {
            const float p[3] = { x + c0 * r, 0.012f, z + s0 * r }, q[3] = { x + c1 * r, 0.012f, z + s1 * r };
            const float u[3] = { q[0], 0.505f, q[2] }, v[3] = { p[0], 0.505f, p[2] };
            const float n[3] = { -(c0 + c1) * 0.5f, 0.0f, -(s0 + s1) * 0.5f };
            quad(p, q, u, v, n, col);
        }
        s0 = s1; c0 = c1;
    }
}
static void table(void) {
    const float black[3] = { 0.008f, 0.006f, 0.005f }, leather[3] = { 0.16f, 0.09f, 0.05f };
    const float brass[3] = { 0.72f, 0.53f, 0.20f };
    const float ivory[3] = { M_GLOW(0.80f), 0.74f, 0.55f };
    plane(-TX - 0.3f, TX + 0.3f, -TZ - 0.3f, TZ + 0.3f, 0.0f, M_FELT(0.04f), 0.43f, 0.28f);

    for (int d = -1; d <= 1; d += 2) {
        float x = d * TX, z = d * TZ;
        cushion(x, -TZ + 0.78f, x, -0.58f, (float)d, 0);
        cushion(x, 0.58f, x, TZ - 0.78f, (float)d, 0);
        cushion(-TX + 0.78f, z, TX - 0.78f, z, 0, (float)d);
        /* varnished rails, open at the pockets, then the apron */
        for (int e = -1; e <= 1; e += 2) {
            box(d * (TX + 0.93f), 0.20f, e * TZ * 0.5f, 0.51f, 0.30f, TZ * 0.5f - 0.62f, 0, M_WOOD(0.36f), 0.16f, 0.06f);
            box(d * (TX + 0.995f), 0.198f, e * 0.31f, 0.445f, 0.30f, 0.31f, 0, M_WOOD(0.36f), 0.16f, 0.06f);   /* behind a side pocket */
            /* the two blocks around a corner pocket */
            box(e * (TX + 1.05f), 0.199f, d * (TZ + 0.41f), 0.39f, 0.30f, 1.03f, 0, M_WOOD(0.36f), 0.16f, 0.06f);
            box(e * (TX + 0.02f), 0.197f, d * (TZ + 1.05f), 0.64f, 0.30f, 0.39f, 0, M_WOOD(0.36f), 0.16f, 0.06f);
        }
        box(0, 0.199f, d * (TZ + 0.93f), TX - 0.62f, 0.30f, 0.51f, 0, M_WOOD(0.36f), 0.16f, 0.06f);
        box(d * (TX + 1.25f), -0.62f, 0, 0.14f, 0.52f, TZ + 1.39f, 0, M_WOOD(0.22f), 0.09f, 0.035f);
        box(0, -0.62f, d * (TZ + 1.25f), TX + 1.11f, 0.52f, 0.14f, 0, M_WOOD(0.22f), 0.09f, 0.035f);
        for (int e = -1; e <= 1; e += 2)
            box(d * (TX + 0.3f), -3.55f, e * (TZ - 0.1f), 0.5f, 2.45f, 0.5f, 0, M_WOOD(0.24f), 0.10f, 0.04f);
        /* sights on the rails */
        for (int k = 1; k < 8; k++)
            if (k != 4) ring(d * (TX + 0.95f), -TZ + 2.5f * k, 0, 0.09f, 0.505f, 8, 0, ivory);
        for (int k = 1; k < 4; k++) ring(-TX + 2.5f * k, d * (TZ + 0.95f), 0, 0.09f, 0.505f, 8, 0, ivory);
    }
    for (int p = 0; p < 6; p++) {
        float r = pocket_r(p) - (p == 2 || p == 3 ? 0.0f : 0.02f);
        ring(pocket[p][0], pocket[p][1], 0, r, 0.012f, 24, 0, black);
        pocket_wall(pocket[p][0], pocket[p][1], r);
        ring(pocket[p][0], pocket[p][1], r, r + 0.10f, 0.507f, 24, 1, leather);
        ring(pocket[p][0], pocket[p][1], r + 0.10f, r + 0.26f, 0.505f, 24, 1, brass);
    }
    /* last: the depth test then skips the floor pixels the table hides */
    plane(-40, 40, -40, 40, -6.0f, M_FLOOR(0.16f), 0.07f, 0.07f);
}

#define SPH_LA 14
#define SPH_LO 24
static float sphere[SPH_LA + 1][SPH_LO + 1][3];
static void make_sphere(void) {
    for (int la = 0; la <= SPH_LA; la++)
        for (int lo = 0; lo <= SPH_LO; lo++) {
            float a = PI_F * ((float)la / SPH_LA - 0.5f), o = TWO_PI_F * (float)lo / SPH_LO;
            sphere[la][lo][0] = cosf_(a) * cosf_(o);
            sphere[la][lo][1] = sinf_(a);
            sphere[la][lo][2] = cosf_(a) * sinf_(o);
        }
}
/* The colour carries the ball number and each vertex's direction in the ball's
 * own frame; the fragment shader paints stripes and numbers from that. */
static void draw_ball(int i) {
    const pball_t *b = &B[i];
    for (int la = 0; la < SPH_LA; la++)
        for (int lo = 0; lo < SPH_LO; lo++) {
            static const int q[6][2] = { {0,0}, {0,1}, {1,1}, {0,0}, {1,1}, {1,0} };
            for (int v = 0; v < 6; v++) {
                const float *d = sphere[la + q[v][0]][lo + q[v][1]];
                float c[3];
                for (int m = 0; m < 3; m++) c[m] = d[0] * b->m[m][0] + d[1] * b->m[m][1] + d[2] * b->m[m][2];
                c[0] += 20.0f + 4.0f * (float)i;
                const float p[3] = { b->x + d[0] * BR, BR + d[1] * BR, b->z + d[2] * BR };
                put_vertex(p, d, c);
            }
        }
}

/* paths the balls will take; `limit` cuts off the drawn length */
static void draw_path(int i, int from, int to, float limit, float w, const float col[3]) {
    const path_t *p = &P.path[i];
    for (int k = from; k < to && k + 1 < p->n && limit > 0.0f; k++) {
        float dx = p->x[k + 1] - p->x[k], dz = p->z[k + 1] - p->z[k], l = len2d(dx, dz);
        float f = l > limit ? limit / l : 1.0f;
        ribbon(p->x[k], p->z[k], p->x[k] + dx * f, p->z[k] + dz * f, w, 0.025f + 0.001f * (float)i, col);
        limit -= l;
    }
}
static void draw_guide(void) {
    predict(G.state == ST_POWER && G.power >= 0.03f ? G.power : last_power);
    const float white[3] = { M_GLOW(0.95f), 0.95f, 0.90f }, red[3] = { M_GLOW(0.95f), 0.20f, 0.12f };
    const float after[3] = { M_GLOW(0.55f), 0.80f, 0.90f };
    int bad = P.first >= 0 && !legal(P.first);      /* wrong ball first: a foul */
    const float *aim = bad ? red : white;
    const path_t *cue = &P.path[0];
    if (P.first < 0) {
        draw_path(0, 0, PATH_MAX_PTS, opt_guide == 2 ? 100.0f : 14.0f, 0.03f, aim);
    } else {
        /* up to the first contact: the points before the ghost ball */
        int hit = 0;
        for (int k = 1; k < cue->n; k++)
            if (len2d(cue->x[k] - P.ghost_x, cue->z[k] - P.ghost_z) < 0.08f) { hit = k; break; }
        draw_path(0, 0, hit, 100.0f, 0.03f, aim);
        ring(P.ghost_x, P.ghost_z, BR - 0.05f, BR, 0.04f, 24, 0, aim);
        draw_path(0, hit, PATH_MAX_PTS, opt_guide == 2 ? 100.0f : 1.6f, 0.022f, after);
    }
    for (int i = 1; i < 16; i++) {
        const path_t *p = &P.path[i];
        if (p->n < 2 || (opt_guide == 1 && i != P.first)) continue;
        const float col[3] = { M_GLOW(ball_rgb[i > 8 ? i - 8 : i][0]), ball_rgb[i > 8 ? i - 8 : i][1], ball_rgb[i > 8 ? i - 8 : i][2] };
        const float *c = i == 8 ? white : col;
        if (opt_guide == 1) draw_path(i, 0, 1, 2.5f, 0.035f, c);
        else {
            draw_path(i, 0, PATH_MAX_PTS, 100.0f, 0.03f, c);
            if (!p->potted) ring(p->x[p->n - 1], p->z[p->n - 1], BR - 0.04f, BR, 0.035f, 16, 0, c);
        }
    }
    if (opt_guide != 2) return;
    if (!(P.mask & 1) && cue->n > 1)
        ring(cue->x[cue->n - 1], cue->z[cue->n - 1], BR - 0.06f, BR, 0.045f, 24, 0, after);
    for (int i = 0; i < 16; i++) {                  /* light up the pockets that receive a ball */
        const path_t *p = &P.path[i];
        if (!p->potted || !p->n) continue;
        int best = 0;
        for (int k = 1; k < 6; k++)
            if (len2d(p->x[p->n-1] - pocket[k][0], p->z[p->n-1] - pocket[k][1]) <
                len2d(p->x[p->n-1] - pocket[best][0], p->z[p->n-1] - pocket[best][1])) best = k;
        const float col[3] = { M_GLOW(ball_rgb[i > 8 ? i - 8 : i][0]), ball_rgb[i > 8 ? i - 8 : i][1], ball_rgb[i > 8 ? i - 8 : i][2] };
        ring(pocket[best][0], pocket[best][1], pocket_r(best) + 0.20f, pocket_r(best) + 0.32f, 0.53f, 24, 0,
             i == 0 ? red : i == 8 ? white : col);
    }
}

static float cue_line[2][3];            /* for the shader's cue shadow */
static int cue_shown;
static void draw_cue(void) {
    float s = sinf_(G.aim), c = cosf_(G.aim);
    float back = BR + 0.12f + (G.state == ST_POWER ? G.power * 2.0f : 0);
    float a[3] = { B[0].x - s * back, BR + 0.05f + G.follow * BR * 0.6f, B[0].z - c * back };
    float e[3] = { B[0].x - s * (back + 7.5f), 1.15f, B[0].z - c * (back + 7.5f) };
    static const float at[6] = { 0.0f, 0.012f, 0.045f, 0.62f, 0.66f, 1.0f };
    static const float rad[6] = { 0.045f, 0.048f, 0.056f, 0.095f, 0.098f, 0.125f };
    static const float col[5][3] = { {0.10f,0.30f,0.62f}, {0.92f,0.90f,0.84f}, {M_WOOD(0.78f),0.58f,0.30f},
                                     {0.80f,0.62f,0.20f}, {M_WOOD(0.20f),0.05f,0.04f} };
    for (int k = 0; k < 5; k++) {
        float p[3], q[3];
        for (int m = 0; m < 3; m++) { p[m] = a[m] + (e[m] - a[m]) * at[k]; q[m] = a[m] + (e[m] - a[m]) * at[k + 1]; }
        tube(p, q, rad[k], rad[k + 1], col[k]);
    }
    memcpy(cue_line[0], a, sizeof(a)); memcpy(cue_line[1], e, sizeof(e));
    cue_shown = 1;
}

static float cam_fx, cam_fz, cam_dist = 20.0f, cam_high = 12.0f;

/* The vertex buffer stays mapped, so geometry that has not changed is neither
 * rebuilt nor uploaded again: the table is made once, and a ball only when it
 * has moved. Everything from dirty_from on was written this frame. */
static uint32_t table_verts, dirty_from;
static struct { pball_t b; int i; } ball_cache[16];     /* one per buffer slot */
static void scene_balls(void) {
    int slot = 0, changed = 0;
    for (int i = 0; i < 16; i++) {
        if (!B[i].on) continue;
        /* slots follow each other, so after one change the rest are redone */
        if (!changed && ball_cache[slot].i == i + 1 && memcmp(&ball_cache[slot].b, &B[i], sizeof(pball_t)) == 0) {
            nverts += SPH_LA * SPH_LO * 6;
        } else {
            if (!changed) { changed = 1; if (nverts < dirty_from) dirty_from = nverts; }
            draw_ball(i);
            ball_cache[slot].b = B[i]; ball_cache[slot].i = i + 1;
        }
        slot++;
    }
    if (nverts < dirty_from) dirty_from = nverts;
    /* the guide and cue overwrite the unused slots, so forget those */
    for (; slot < 16; slot++) ball_cache[slot].i = 0;
}
static void build_scene(float dt) {
    int demo = screen == SCR_MAIN || (screen == SCR_SET && set_from == SCR_MAIN);
    int top = !demo && opt_cam == 2;
    /* where the camera wants to be; it glides there */
    int behind = !demo && !top && (G.state == ST_AIM || G.state == ST_POWER);
    float pitch = top ? 1.56f : demo ? 0.52f : behind ? 0.55f : 0.72f;
    float dist = top ? 0.2f : demo ? 20.0f : behind ? 9.0f : 16.0f;
    float high = top ? 19.0f : demo ? 12.0f : behind ? 6.0f : 14.0f;
    float fx = behind ? B[0].x : 0, fz = behind ? B[0].z : 0;
    float k = minf(1.0f, dt * 6.0f);
    if (!demo) {
        float yaw = top ? PI_F * 0.5f : behind ? G.aim : view_yaw;
        view_yaw += wrap_pi(yaw - view_yaw) * (behind ? minf(1.0f, dt * 14.0f) : k);
    }
    view_pitch += (pitch - view_pitch) * k;
    cam_dist += (dist - cam_dist) * k; cam_high += (high - cam_high) * k;
    cam_fx += (fx - cam_fx) * k; cam_fz += (fz - cam_fz) * k;
    cam_x = cam_fx - sinf_(view_yaw) * cam_dist; cam_z = cam_fz - cosf_(view_yaw) * cam_dist; cam_y = cam_high;

    cue_shown = 0;
    if (!table_verts) {
        nverts = 0;
        table();
        table_verts = nverts;
        dirty_from = 0;
    } else {
        nverts = table_verts;
        dirty_from = 0xFFFFFFFFu;
    }
    scene_balls();
    if (G.state == ST_AIM || G.state == ST_POWER) {
        if (opt_guide && !ai_turn()) draw_guide();
        draw_cue();
    }
    if (G.state == ST_PLACE) {
        const float ok[3] = { M_GLOW(0.95f), 0.90f, 0.45f }, no[3] = { M_GLOW(0.95f), 0.18f, 0.10f };
        ring(B[0].x, B[0].z, BR + 0.10f, BR + 0.17f, 0.03f, 32, 0, spot_free() ? ok : no);
    }
}

/* ── input ────────────────────────────────────────────────────────────── */
static void release_all_keys(void) { memset(held, 0, sizeof(held)); shift_down = 0; }
static void poll_input(void) {
    KeyboardEventData k;
    int up;
    while (keys && wm_key_ring_pop_ex(keys, &k, &up)) {
        char a = k.ascii;
        if (a >= 'A' && a <= 'Z') a = (char)(a + 32);
        /* releases carry no ascii: remember what each scancode typed, or a
         * letter key would stay held for ever */
        static char typed[512];
        unsigned sc = (unsigned)k.scancode | (k.is_extended ? 256u : 0u);
        if (!up) typed[sc] = a; else a = typed[sc];
        if (k.keycode == KEY_LEFT_SHIFT || k.keycode == KEY_RIGHT_SHIFT) shift_down = !up;
        else if (!up) shift_down = (k.modifiers & MOD_SHIFT) != 0;
        if (k.keycode == KEY_ARROW_LEFT  || a == 'a') held[0] = !up;
        if (k.keycode == KEY_ARROW_RIGHT || a == 'd') held[1] = !up;
        if (k.keycode == KEY_ARROW_UP    || a == 'w') held[2] = !up;
        if (k.keycode == KEY_ARROW_DOWN  || a == 's') held[3] = !up;
        if (screen != SCR_PLAY) {
            if (up) continue;
            int n = menu_count();
            if (k.keycode == KEY_ARROW_UP || a == 'w') menu_item = (menu_item + n - 1) % n;
            if (k.keycode == KEY_ARROW_DOWN || a == 's') menu_item = (menu_item + 1) % n;
            if (k.keycode == KEY_ARROW_LEFT || a == 'a') menu_side(-1);
            if (k.keycode == KEY_ARROW_RIGHT || a == 'd') menu_side(1);
            if (k.keycode == KEY_ENTER || k.keycode == KEY_SPACE || a == ' ') menu_choose(&want_quit);
            if (k.keycode == KEY_ESCAPE) back();
            continue;
        }
        int mine = !ai_turn() || G.state == ST_OVER;
        if (k.keycode == KEY_SPACE || a == ' ' || k.keycode == KEY_ENTER) {
            if (up) {                                   /* let go: the shot is played */
                if (charging && G.state == ST_POWER) {
                    if (G.power >= 0.03f) shoot(G.power); else cancel_shot();
                }
            } else if (mine && !dragging && !charging) {
                if (G.state == ST_AIM) { G.state = ST_POWER; G.power = 0; G.meter = 0; G.msg = ""; charging = 1; }
                else press_action();
            }
            continue;
        }
        if (up) continue;
        if (k.keycode == KEY_ESCAPE) { if (dragging || charging) cancel_shot(); else open_pause(); }
        if (a == 'v') { cancel_shot(); opt_cam = opt_cam == 2 ? 1 : 2; }
        if (a == 'g') opt_guide = (opt_guide + 1) % 3;
        if (mine && (G.state == ST_AIM || G.state == ST_POWER)) {
            if (k.keycode == KEY_ARROW_UP || a == 'w') G.follow = minf(1.0f, G.follow + 0.5f);
            if (k.keycode == KEY_ARROW_DOWN || a == 's') G.follow = maxf(-1.0f, G.follow - 0.5f);
            if (a == 'x') G.follow = 0;
        }
    }
}
/* ── main ─────────────────────────────────────────────────────────────── */
int md_main(long argc, char **argv) {
    (void)argc; (void)argv;

    gfx2d_info_t info;
    gfx2d_gpu3d_caps_t caps;

    if (gfx2d_open(&gfx) != 0) {
        printf("pool8: cannot open the display device\n");
        return 1;
    }
    int rc = gfx2d_get_info(&gfx, &info);
    if (rc) return fail("cannot query the display", rc);
    if (!(info.caps & GPU_CAP_3D)) return (gpu3d_popup_report(&gfx, "8-Ball Pool", "display has no 3D pipeline", 0), fail("display has no 3D pipeline", 0));
    rc = gfx2d_gpu3d_get_caps(&gfx, &caps);
    if (rc) return (gpu3d_popup_report(&gfx, "8-Ball Pool", "no 3D backend", 0), fail("no 3D backend", rc));
    if (!(caps.flags & GPU3D_CAPF_PROGRAMMABLE) || !(caps.flags & GPU3D_CAPF_DEPTH))
        return (gpu3d_popup_report(&gfx, "8-Ball Pool", "backend lacks shaders or depth", 0), fail("backend lacks shaders or depth", 0));

    /* the render target is exactly the window's content area */
    uint32_t w = WIN_W, h = WIN_H;
    if (w > caps.max_texture_dim) w = caps.max_texture_dim;
    if (h > caps.max_texture_dim) h = caps.max_texture_dim;

    rc = gfx2d_gpu3d_shader_create(&gfx, GPU3D_STAGE_VERTEX, racer_vs_umcs,
                                   sizeof(racer_vs_umcs), &shaders[SH_VS]);
    if (rc) return (gpu3d_popup_report(&gfx, "8-Ball Pool", "vertex shader rejected", 0), fail("vertex shader rejected", rc));
    rc = gfx2d_gpu3d_shader_create(&gfx, GPU3D_STAGE_FRAGMENT, pool_fs_umcs,
                                   sizeof(pool_fs_umcs), &shaders[SH_FS]);
    if (rc) return (gpu3d_popup_report(&gfx, "8-Ball Pool", "fragment shader rejected", 0), fail("fragment shader rejected", rc));
    rc = gfx2d_gpu3d_shader_create(&gfx, GPU3D_STAGE_VERTEX, hud_vs_umcs,
                                   sizeof(hud_vs_umcs), &shaders[SH_HUD_VS]);
    if (rc) return (gpu3d_popup_report(&gfx, "8-Ball Pool", "hud vertex shader rejected", 0), fail("hud vertex shader rejected", rc));
    rc = gfx2d_gpu3d_shader_create(&gfx, GPU3D_STAGE_FRAGMENT, hud_fs_umcs,
                                   sizeof(hud_fs_umcs), &shaders[SH_HUD_FS]);
    if (rc) return (gpu3d_popup_report(&gfx, "8-Ball Pool", "hud fragment shader rejected", 0), fail("hud fragment shader rejected", rc));

    font = load_font(FONT_PRIMARY);
    if (!font) font = load_font(FONT_FALLBACK);
    if (!font) return fail("cannot load a font", 0);
    hud_w = HUD_W;
    hud_h = HUD_H;

    void *tex = NULL, *hvb = NULL, *vb = NULL, *cb = NULL;
    gfx2d_gpu3d_bo_desc_t td;
    memset(&td, 0, sizeof(td));
    td.usage = GPU3D_BO_SAMPLED | GPU3D_BO_CPU_MAP | GPU3D_BO_DIRTY_TRACKED;
    td.placement = GPU3D_PLACE_SYSTEM;
    td.format = GPU3D_FMT_B8G8R8A8_UNORM;
    td.width = hud_w;
    td.height = hud_h;
    rc = gfx2d_gpu3d_bo_create(&gfx, &td, &bos[BO_HUD], NULL);
    if (rc) return fail("hud texture", rc);
    rc = gfx2d_gpu3d_bo_map(&gfx, bos[BO_HUD], &tex, NULL, &hud_pitch);
    if (rc || !tex) return fail("hud texture map", rc);
    hud_px = (uint32_t *)tex;

    rc = make_buffer(36u * HUD_STRIDE, GPU3D_BO_VERTEX | GPU3D_BO_DIRTY_TRACKED,
                     &bos[BO_HUD_VERTS], &hvb);
    if (rc) return fail("hud vertex buffer", rc);
    void *mtex = NULL, *mvb = NULL;
    td.width = MENU_W; td.height = MENU_H;
    rc = gfx2d_gpu3d_bo_create(&gfx, &td, &bos[BO_MENU], NULL);
    if (rc) return fail("menu texture", rc);
    rc = gfx2d_gpu3d_bo_map(&gfx, bos[BO_MENU], &mtex, NULL, &menu_pitch);
    if (rc || !mtex) return fail("menu texture map", rc);
    menu_px = (uint32_t *)mtex;
    rc = make_buffer(6u * HUD_STRIDE, GPU3D_BO_VERTEX | GPU3D_BO_DIRTY_TRACKED, &bos[BO_MVERTS], &mvb);
    if (rc) return fail("menu vertex buffer", rc);
    rc = make_buffer((uint64_t)MAX_VERTS * VTX_STRIDE, GPU3D_BO_VERTEX | GPU3D_BO_DIRTY_TRACKED,
                     &bos[BO_VERTS], &vb);
    if (rc) return fail("vertex buffer", rc);
    vbuf = (vtx_t *)vb;
    rc = make_buffer(SCENE_CB, GPU3D_BO_CONSTANT, &bos[BO_CONSTS], &cb);
    if (rc) return fail("constant buffer", rc);
    rc = make_image(w, h, GPU3D_FMT_D32_FLOAT, GPU3D_BO_DEPTH_STENCIL, &bos[BO_DEPTH]);
    if (rc) return fail("depth buffer", rc);

    int shared_surface = 0;
    uint32_t fb_bo[2] = {0, 0};
    uint32_t *fb_px[2] = {NULL, NULL};
    uint64_t fb_size = 0;
    uint32_t fb_pitch[2] = {0, 0};

    /* Prefer handing the finished render target straight to a GPU compositor;
     * if it refuses, fall back to two CPU-mapped targets for overlapped copy. */
    rc = make_image(w, h, GPU3D_FMT_B8G8R8A8_UNORM,
                    GPU3D_BO_SAMPLED | GPU3D_BO_RENDER_TARGET | GPU3D_BO_CPU_MAP, &bos[BO_COLOR]);
    if (rc) return fail("color target", rc);

    td.width = td.height = SURF_DIM;
    static const struct { int sh, stage; const uint8_t *code; uint32_t len; } extra[1] = {
        { SH_FXAA, GPU3D_STAGE_FRAGMENT, racer_fxaa_fs_umcs, sizeof(racer_fxaa_fs_umcs) } };
    for (int i = 0; i < 1; i++) {
        rc = gfx2d_gpu3d_shader_create(&gfx, extra[i].stage, extra[i].code, extra[i].len, &shaders[extra[i].sh]);
        if (rc) return (gpu3d_popup_report(&gfx, "8-Ball Pool", "shader rejected", 0), fail("shader rejected", rc));
    }
    void *surf = NULL, *fsq = NULL;
    uint32_t surf_pitch = 0;
    rc = gfx2d_gpu3d_bo_create(&gfx, &td, &bos[BO_SURFACE], NULL);
    if (!rc) rc = gfx2d_gpu3d_bo_map(&gfx, bos[BO_SURFACE], &surf, NULL, &surf_pitch);
    if (rc || !surf) return fail("surface texture", rc);
    make_surface((uint32_t *)surf, surf_pitch);
    gfx2d_gpu3d_bo_dirty(&gfx, bos[BO_SURFACE], 0, 0, SURF_DIM, SURF_DIM);
    rc = make_image(w, h, GPU3D_FMT_B8G8R8A8_UNORM, GPU3D_BO_SAMPLED | GPU3D_BO_RENDER_TARGET, &bos[BO_SCENE]);
    if (!rc) rc = make_buffer(6u * HUD_STRIDE, GPU3D_BO_VERTEX | GPU3D_BO_DIRTY_TRACKED, &bos[BO_FSQ], &fsq);
    if (rc) return fail("render buffers", rc);
    static const float full[24] = { -1,1,0,0,  1,1,1,0,  1,-1,1,1,  -1,1,0,0,  1,-1,1,1,  -1,-1,0,1 };
    memcpy(fsq, full, sizeof(full));
    gfx2d_gpu3d_bo_dirty(&gfx, bos[BO_FSQ], 0, 0, sizeof(full), 1);

    hud_quad = (float *)hvb;
    build_hud_quad(hud_quad, w, h);
    gfx2d_gpu3d_bo_dirty(&gfx, bos[BO_HUD_VERTS], 0, 0, 36u * HUD_STRIDE, 1);
    menu_quad = (float *)mvb;
    menu_y = ((int)h - (int)MENU_H) / 2; menu_x = 12;
    place_menu();
    make_sphere();
    main_menu();
    draw_menu();
    gfx2d_gpu3d_bo_dirty(&gfx, bos[BO_MENU], 0, 0, MENU_W, MENU_H);
    build_stream(w, h);

    /* connect to mdw and open the window (fixed size: no maximize button, so
     * mdw never has to reallocate the buffer under the render target) */
    mb = wm_ipc_connect(3000);
    if (!mb) return fail("mdw never came up - start the window manager first", 0);

    wm_request_t req;
    wm_response_t resp;
    memset(&req, 0, sizeof(req));
    req.cmd = WM_CMD_CREATE;
    req.w = (uint32_t)w;
    req.h = (uint32_t)h;
    req.flags = WM_FLAG_KEY_RELEASES;     /* resizable and maximisable */
    req.pid = (uint32_t)getpid();
    strcpy(req.title, "8-Ball");
    if (wm_ipc_call(mb, &req, &resp, 3000) != 0 || !resp.success)
        return fail("mdw refused to create the window", 0);
    win_id = resp.win_id;
    win_w = (int)w;
    win_h = (int)h;
    if (map_window(resp.shm_name, resp.shm_size) != 0) return fail("cannot map the window", 0);

    int kfd = shm_open(resp.key_shm_name, O_RDWR, 0, 0);
    if (kfd >= 0) {
        void *p = mmap(NULL, (size_t)resp.key_shm_size, PROT_R | PROT_W, MAP_SHARED, kfd);
        if (p != MAP_FAILED) { keys = (wm_key_ring_t *)p; keys_size = resp.key_shm_size; }
    }

    int mfd = shm_open(resp.mouse_shm_name, O_RDWR, 0, 0);
    if (mfd >= 0) {
        void *p = mmap(NULL, (size_t)resp.mouse_shm_size, PROT_R | PROT_W, MAP_SHARED, mfd);
        if (p != MAP_FAILED) mice = (wm_mouse_ring_t *)p;
    }

    gfx2d_gpu3d_bo_share_t share;
    memset(&share, 0, sizeof(share));
    if (gfx2d_gpu3d_bo_export(&gfx, bos[BO_COLOR], &share) == 0 &&
        share.width == w && share.height == h &&
        share.format == GPU3D_FMT_B8G8R8A8_UNORM &&
        wm_set_surface(mb, win_id, share.share_id, w, h,
                       GPU3D_FMT_B8G8R8A8_UNORM) == 0) {
        shared_surface = 1;
    } else {
        /* no surface sharing: map the same target and copy it out each frame */
        rc = gfx2d_gpu3d_bo_map(&gfx, bos[BO_COLOR], (void **)&fb_px[0], &fb_size, &fb_pitch[0]);
        if (rc || !fb_px[0]) return fail("color target map", rc);
        printf("pool8: surface sharing unavailable, copying frames\n");
    }

    /* projection constants: 60 degree vertical field of view */
    float focal  = 1.0f / tanf_(PI_F / 6.0f);
    float aspect = (float)w / (float)h;
    float *consts = (float *)cb;

    rng_state ^= (uint32_t)time_ms() * 2654435761u;
    if (!rng_state) rng_state = 1;
    new_round();

    printf("pool8: right-drag or A/D aim, left-drag back and release (or hold Space), W/S spin\n");

    uint64_t last = time_ms();
    uint64_t fps_since = last;
    uint32_t frames = 0, fps = 0;
    char text[96];
    char shown[96];
    shown[0] = 0;
    uint64_t hud_at = 0;
    uint64_t next_poll = last + 250u;
    int paused = 0;
    int fallback_cur = 0;        /* next fallback target index */
    int fallback_have_prev = 0;  /* previous target holds a finished frame */
    uint64_t prev_fence = 0;     /* fence of the previous frame's GPU work */
#if DASH3D_PROFILE
    uint64_t prof_build = 0, prof_submit = 0, prof_damage = 0, prof_gpu = 0, prof_copy = 0, prof_t0 = last;
#endif

    while (!want_quit) {
        uint64_t now = time_ms();
        poll_input();
        poll_mouse();

        if (now >= next_poll) {
            int minimized = 0, focused = 1;
            if (!window_poll(&minimized, &focused)) break;   /* window was closed */
            /* a release that happens while another window has focus never
             * reaches us, so let go of everything when focus is lost */
            if (!focused) {
                release_all_keys();
                cancel_shot();
            }
            paused = minimized;
            next_poll = now + (paused ? 200u : 250u);
        }
        if (paused) {                                 /* hidden: no rendering */
            last = now;
            yield();
            continue;
        }

        /* Wait for the previous frame's GPU work before any CPU-mapped
         * dynamic buffer or the HUD texture is rewritten. */
        uint64_t t_wait0 = time_ms();
        if (prev_fence) {
            rc = gfx2d_gpu3d_fence_wait(&gfx, prev_fence, 0);
            if (rc) return fail("render failed", rc);
            prev_fence = 0;
        }
        uint64_t t_wait1 = time_ms();

        /* the window changed size: new render targets to match */
        uint32_t nw = (uint32_t)(win_w < 64 ? 64 : win_w), nh = (uint32_t)(win_h < 64 ? 64 : win_h);
        if (nw > caps.max_texture_dim) nw = caps.max_texture_dim;
        if (nh > caps.max_texture_dim) nh = caps.max_texture_dim;
        if (nw != w || nh != h) {
            w = nw; h = nh;
            if (resize_targets(w, h, shared_surface, &fb_px[0], &fb_size, &fb_pitch[0]))
                return fail("cannot resize the window", 0);
            aspect = (float)w / (float)h;
            view_w = (int)w; view_h_px = (int)h; menu_sig = -1;
            build_stream(w, h);
            build_hud_quad(hud_quad, w, h);
            gfx2d_gpu3d_bo_dirty(&gfx, bos[BO_HUD_VERTS], 0, 0, 36u * HUD_STRIDE, 1);
        }

        float dt = (float)(now - last) * 0.001f;
        last = now;
        if (dt > 0.05f) dt = 0.05f;          /* long stalls must not teleport things */

        if (screen == SCR_MAIN || (screen == SCR_SET && set_from == SCR_MAIN)) { view_yaw += dt * 0.15f; game_step(dt, 0); }
        else if (screen == SCR_PLAY) game_step(dt, 1);
        if (screen != SCR_PLAY) {
            int sig = screen + 4 * (menu_item + 8 * (opt_guide + 3 * (opt_cam + 3 *
                      (opt_swing + 3 * (opt_fps + 2 * (started + 2 * set_from))))));
            if (sig != menu_sig) {
                menu_sig = sig;
                menu_x = screen == SCR_MAIN || (screen == SCR_SET && set_from == SCR_MAIN) ? 20 : (view_w - (int)(MENU_W * ui_k)) / 2;
                ui_k = minf(1.0f, minf((float)view_h_px / MENU_H, (float)view_w / (MENU_W + 20)));
                menu_x = screen == SCR_MAIN || (screen == SCR_SET && set_from == SCR_MAIN) ? (int)(20 * ui_k) : (view_w - (int)(MENU_W * ui_k)) / 2;
                menu_y = (view_h_px - (int)(MENU_H * ui_k)) / 2;
                place_menu();
                draw_menu();
                gfx2d_gpu3d_bo_dirty(&gfx, bos[BO_MENU], 0, 0, MENU_W, MENU_H);
            }
        }
        build_scene(dt);

        memset(consts, 0, SCENE_CB);
        consts[0] = cam_x; consts[1] = cam_y; consts[2] = cam_z;
        consts[4] = sinf_(view_yaw); consts[5] = cosf_(view_yaw); consts[6] = 1.0f; consts[7] = 2.0f;
        consts[8] = cosf_(view_pitch); consts[9] = sinf_(view_pitch);
        consts[10] = focal / aspect; consts[11] = focal;
        consts[12] = Z_NEAR; consts[13] = Z_FAR;
        for (int i = 0; i < 16; i++) {                 /* ball shadows */
            consts[28 + i * 4] = B[i].x; consts[29 + i * 4] = B[i].z; consts[30 + i * 4] = B[i].on ? 1.0f : 0.0f;
        }
        for (int m = 0; m < 3; m++) { consts[92 + m] = cue_line[0][m]; consts[96 + m] = cue_line[1][m]; }
        consts[95] = cue_shown ? 1.0f : 0.0f;

        stream[draw_count_slot] = nverts;
        stream[hud_slot] = screen != SCR_PLAY ? 0 : 36;
        stream[menu_slot] = screen != SCR_PLAY ? 6 : 0;
        if (nverts > dirty_from)        /* only the bytes written this frame */
            gfx2d_gpu3d_bo_dirty(&gfx, bos[BO_VERTS], dirty_from * VTX_STRIDE, 0, nverts * VTX_STRIDE, 1);

        /* The previous fence has signalled, so the HUD texture is free to
         * rewrite; update it before this frame's submit reads it. */
        frames++;
        if (now - fps_since >= FPS_EVERY_MS) {
            fps = (uint32_t)((uint64_t)frames * 1000u / (now - fps_since));
            frames = 0;
            fps_since = now;
        }
        if (screen == SCR_PLAY) hud_update((unsigned)fps);

        uint64_t t_build = time_ms();

        uint64_t fence = 0;
        rc = gfx2d_gpu3d_submit(&gfx, stream, stream_len, bos, BO_COUNT,
                                shaders, SH_COUNT, &fence);
        if (rc) return fail("submit failed", rc);
        uint64_t t_submit = time_ms();
        prev_fence = fence;

        int cw = win_w < (int)w ? win_w : (int)w;
        int ch = win_h < (int)h ? win_h : (int)h;
        uint64_t t_copy0 = time_ms();
        uint64_t copy_t = 0;
        uint64_t t_copy1 = t_copy0;
        if (shared_surface) {
            /* mdw samples the shared target after this render job in the GPU
             * queue; tell it to repaint while the frame is still executing. */
            wm_damage(mb, win_id, 0, 0, (uint32_t)cw, (uint32_t)ch);
        } else {
            rc = gfx2d_gpu3d_fence_wait(&gfx, fence, 0);
            if (rc) return fail("render failed", rc);
            prev_fence = 0;
            if (cw > 0 && ch > 0) {
                for (int y = 0; y < ch; y++)
                    copy_fast(win_buf + (size_t)y * (size_t)win_w,
                              (const uint8_t *)fb_px[0] + (size_t)y * fb_pitch[0],
                              (size_t)cw * 4u);
                wm_damage(mb, win_id, 0, 0, (uint32_t)cw, (uint32_t)ch);
            }
        }
        uint64_t t_end = time_ms();
#if DASH3D_PROFILE
        {
            prof_gpu += t_wait1 - t_wait0;
            prof_build += t_build - t_wait1;
            prof_submit += t_submit - t_build;
            prof_copy += copy_t;
            prof_damage += t_end - t_copy1;
            if (t_end - prof_t0 >= 1000u) {
                printf("pool8: %u fps | ms/s: build=%u submit=%u damage=%u gpu=%u copy=%u\n",
                       fps, (unsigned)prof_build, (unsigned)prof_submit, (unsigned)prof_damage,
                       (unsigned)prof_gpu, (unsigned)prof_copy);
                prof_build = prof_submit = prof_damage = prof_gpu = prof_copy = 0;
                prof_t0 = t_end;
            }
        }
#endif
        (void)t_wait0; (void)t_wait1; (void)t_build; (void)t_submit;
        (void)t_copy0; (void)t_copy1; (void)copy_t; (void)t_end;

#if DASH3D_MAX_FPS
        {
            uint64_t due = now + 1000u / (uint64_t)DASH3D_MAX_FPS;
            while (time_ms() < due) yield();
        }
#endif
        yield();
    }

    window_close();
    gfx2d_close(&gfx);
    return 0;
}