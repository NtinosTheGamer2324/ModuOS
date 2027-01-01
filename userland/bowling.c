/* bowling - 3D ten-pin bowling for ModuOS (mdw client, MVC3 GPU3D).
 * Move:  A/D or arrows.   Aim: Q/E, right-drag or wheel.   Hook: W/S, X resets.
 * Throw: left-press, pull back, release. Or hold Space and release.
 * G guide, M mute, Esc menu. Window code comes from pool8 and dash3d. */
#include "libc/libc.h"
#include "gfx2d.h"
#include "gpu3d_popup.h"
#include "lib_fnt.h"
#include "dash3d_shaders.h"
#include "racer3d_shaders.h"
#include "bowling_light.h"
#include "bowling_audio.h"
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
#define Z_NEAR        0.1f
#define Z_FAR         80.0f
#define SCENE_CB      (76u * sizeof(float))    /* 7 camera + ball, colour, 10 pins */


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

#define MAX_VERTS     131072u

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
static int opt_guide = 1, opt_swing = 1, opt_fps;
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
    float k = minf(1.0f, (float)w / (float)HUD_W), pw = HUD_W * k;
    float x = (float)(int)(((float)w - pw) * 0.5f);
    for (int strip = 0; strip < 2; strip++)
        for (int v = 0; v < 6; v++) {
            float px = x + q[v][0] * pw;
            float py = (strip ? (float)h - 56.0f * k : 0.0f) + q[v][1] * 56.0f * k;
            *out++ = px / (float)w * 2.0f - 1.0f;
            *out++ = 1.0f - py / (float)h * 2.0f;
            *out++ = q[v][0];
            *out++ = ((float)strip + q[v][1]) * 0.5f;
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
    printf("bowling: %s (%d)\n", what, rc);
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

/* ── bowling ──────────────────────────────────────────────────────────── */
/* metres: x right, z down the lane, foul line at z = 0 */
#define LANE_HW   0.527f
#define BALL_R    0.109f
#define PIN_R     0.058f
#define PIN_H     0.381f
#define HEAD_Z    18.29f
#define PIT_Z     19.6f
#define STEP      (1.0f / 240.0f)   /* fixed, so the prediction matches the throw */
#define MAX_AIM   0.06f
#define MAX_POS   0.45f
#define FRAMES    10

enum { ST_AIM, ST_POWER, ST_ROLL, ST_SHOW, ST_OVER };
typedef struct { float x, z, vx, vz, th, om, dx, dz; int present, falling; } pin_t;   /* present: 0 gone, 1 on deck, 2 in the pit */
typedef struct { float x, z, vx, vz, spin; int gutter, hit, done; } bball_t;
typedef struct { bball_t b; pin_t p[10]; float t; } world_t;

static world_t W;
static struct {
    int state, players, vs_ai, turn, frame, ball_no, before;
    int rolls[2][21], nrolls[2], fstart[2][FRAMES];
    float pos, aim, spin, power, meter, wait;
    const char *msg;
} G;
static int dragging, charging, want_quit;
static float cam_x, cam_y = 1.6f, cam_z = -3.8f, view_pitch = 0.15f, view_yaw, step_acc;
static float m_ball[3][3];
static uint32_t shot_stamp = 1;
static float sqrtf_(float v) { __asm__("sqrtss %0, %0" : "+x"(v)); return v; }
static float len2d(float x, float z) { return sqrtf_(x * x + z * z); }

static float speed_of(float p) { return 5.0f + 4.5f * p; }

static void rack(void) {
    int n = 0;
    for (int row = 0; row < 4; row++)
        for (int k = 0; k <= row; k++, n++) {
            pin_t *p = &W.p[n];
            memset(p, 0, sizeof(*p));
            p->x = ((float)k - 0.5f * row) * 0.3048f;
            p->z = HEAD_Z + (float)row * 0.264f;
            p->dz = 1.0f; p->present = 1;
        }
    shot_stamp++;
}
static int pin_down(const pin_t *p) { return p->present != 1 || p->falling; }
static int standing(const world_t *w) {
    int n = 0;
    for (int i = 0; i < 10; i++) n += !pin_down(&w->p[i]);
    return n;
}
static void ready_ball(void) {
    W.b.x = G.pos; W.b.z = -0.15f; W.b.vx = W.b.vz = 0; W.b.gutter = W.b.hit = W.b.done = 0;
    memset(m_ball, 0, sizeof(m_ball));
    m_ball[0][0] = m_ball[1][1] = m_ball[2][2] = 1.0f;
    G.state = ST_AIM; G.power = 0; G.wait = 0; dragging = charging = 0;
    shot_stamp++;
}
static void new_game(int players, int vs_ai) {
    memset(&G, 0, sizeof(G));
    G.players = players; G.vs_ai = vs_ai; G.msg = "FRAME 1";
    rack(); ready_ball();
}
static int ai_turn(void) { return screen == SCR_MAIN || (screen == SCR_SET && set_from == SCR_MAIN) || (G.vs_ai && G.turn == 1); }

/* ── physics ──────────────────────────────────────────────────────────── */
static void topple(pin_t *p, float dvx, float dvz) {
    float kick = len2d(dvx, dvz), v = len2d(p->vx, p->vz);
    if (p->falling || kick < 0.32f || v < 1e-4f) return;
    p->falling = 1; p->dx = p->vx / v; p->dz = p->vz / v;
    p->th = 0.12f; p->om = minf(kick * 2.5f, 9.0f);
}
/* the far end of a pin's footprint: its top, once it leans */
static void pin_head(const pin_t *p, float *x, float *z) {
    float reach = p->falling ? (PIN_H - PIN_R) * sinf_(p->th) : 0.0f;
    *x = p->x + p->dx * reach; *z = p->z + p->dz * reach;
}
static float nearest(float ax, float az, float bx, float bz, float px, float pz, float *cx, float *cz) {
    float dx = bx - ax, dz = bz - az, l2 = dx * dx + dz * dz;
    float t = l2 > 1e-8f ? clampf(((px - ax) * dx + (pz - az) * dz) / l2, 0.0f, 1.0f) : 0.0f;
    *cx = ax + dx * t; *cz = az + dz * t;
    return (px - *cx) * (px - *cx) + (pz - *cz) * (pz - *cz);
}
static void ball_vs_pin(bball_t *b, pin_t *p) {
    float hx, hz, cx, cz;
    pin_head(p, &hx, &hz);
    float d2 = nearest(p->x, p->z, hx, hz, b->x, b->z, &cx, &cz), r = BALL_R + PIN_R;
    if (d2 >= r * r || d2 < 1e-8f) return;
    float d = sqrtf_(d2), nx = (cx - b->x) / d, nz = (cz - b->z) / d;
    p->x += nx * (r - d); p->z += nz * (r - d);
    float u = (b->vx - p->vx) * nx + (b->vz - p->vz) * nz;
    b->hit = 1;
    if (u <= 0) return;
    const float ib = 1.0f / 7.0f, ip = 1.0f / 1.5f;
    float j = 1.7f * u / (ib + ip);
    b->vx -= j * ib * nx; b->vz -= j * ib * nz;
    p->vx += j * ip * nx; p->vz += j * ip * nz;
    topple(p, j * ip * nx, j * ip * nz);
}
static void pin_vs_pin(pin_t *a, pin_t *b) {
    float gx = b->x - a->x, gz = b->z - a->z;
    if (gx * gx + gz * gz > 0.64f) return;
    float ax, az, bx, bz, cx, cz, qx = 0, qz = 0, rx = 0, rz = 0, best = 1e9f, d2;
    pin_head(a, &ax, &az); pin_head(b, &bx, &bz);
    /* closest points of the two footprints: try every end against the other */
    d2 = nearest(b->x, b->z, bx, bz, a->x, a->z, &cx, &cz); if (d2 < best) { best = d2; qx = a->x; qz = a->z; rx = cx; rz = cz; }
    d2 = nearest(b->x, b->z, bx, bz, ax, az, &cx, &cz);     if (d2 < best) { best = d2; qx = ax; qz = az; rx = cx; rz = cz; }
    d2 = nearest(a->x, a->z, ax, az, b->x, b->z, &cx, &cz); if (d2 < best) { best = d2; qx = cx; qz = cz; rx = b->x; rz = b->z; }
    d2 = nearest(a->x, a->z, ax, az, bx, bz, &cx, &cz);     if (d2 < best) { best = d2; qx = cx; qz = cz; rx = bx; rz = bz; }
    float r = 2.0f * PIN_R;
    if (best >= r * r || best < 1e-8f) return;
    float d = sqrtf_(best), nx = (rx - qx) / d, nz = (rz - qz) / d, push = (r - d) * 0.5f;
    a->x -= nx * push; a->z -= nz * push; b->x += nx * push; b->z += nz * push;
    float u = (a->vx - b->vx) * nx + (a->vz - b->vz) * nz;
    if (u <= 0) return;
    float j = 0.83f * u;
    a->vx -= j * nx; a->vz -= j * nz; b->vx += j * nx; b->vz += j * nz;
    topple(a, j * nx, j * nz); topple(b, j * nx, j * nz);
}
static int pin_moving(const pin_t *p) {
    return p->present == 1 && (p->vx * p->vx + p->vz * p->vz > 0.0004f || (p->falling && p->th < 1.57f));
}
static void world_step(world_t *w) {
    bball_t *b = &w->b;
    w->t += STEP;
    if (!b->done) {
        if (!b->gutter) {
            if (!b->hit) b->vx += b->spin * 0.9f * clampf((b->z - 7.0f) / 5.0f, 0.0f, 1.0f) * STEP;
            b->vx *= 1.0f - 0.04f * STEP; b->vz *= 1.0f - 0.04f * STEP;
        }
        b->x += b->vx * STEP; b->z += b->vz * STEP;
        if (!b->gutter && absf(b->x) > LANE_HW && b->z < HEAD_Z - 0.3f) {
            b->gutter = 1; b->x = b->x < 0 ? -0.66f : 0.66f; b->vx = 0;
        }
        if (!b->gutter && absf(b->x) > 0.67f) { b->x = b->x < 0 ? -0.67f : 0.67f; b->vx *= -0.4f; }
        if (b->z > PIT_Z || b->vz < 0.3f) b->done = 1;
    }
    for (int i = 0; i < 10; i++) {
        pin_t *p = &w->p[i];
        if (p->present != 1) continue;
        float v = p->vx != 0 || p->vz != 0 ? len2d(p->vx, p->vz) : 0.0f;
        if (v > 0) {
            float k = maxf(0.0f, v - (p->falling ? 2.2f : 3.0f) * STEP) / v;
            p->vx *= k; p->vz *= k;
            p->x += p->vx * STEP; p->z += p->vz * STEP;
        }
        if (p->falling && p->th < 1.5708f) {
            p->om += 22.0f * sinf_(p->th) * STEP;
            p->th += p->om * STEP;
            if (p->th >= 1.5708f) { p->th = 1.5708f; p->om = 0; }
        }
        if (absf(p->x) > 0.72f) { p->x = p->x < 0 ? -0.72f : 0.72f; p->vx *= -0.55f; }
        if (p->z > PIT_Z) p->present = 2;
        if (!b->done && !b->gutter && absf(p->x - b->x) < 0.55f && absf(p->z - b->z) < 0.55f) ball_vs_pin(b, p);
    }
    int moving = 0;                     /* two pins at rest never need checking */
    for (int i = 0; i < 10; i++) moving |= pin_moving(&w->p[i]) << i;
    if (!moving) return;
    for (int i = 0; i < 10; i++) {
        if (w->p[i].present != 1) continue;
        for (int j = i + 1; j < 10; j++)
            if (w->p[j].present == 1 && ((moving >> i | moving >> j) & 1)) pin_vs_pin(&w->p[i], &w->p[j]);
    }
}
static int world_busy(const world_t *w) {
    if (w->t > 9.0f) return 0;
    if (!w->b.done) return 1;
    for (int i = 0; i < 10; i++) {
        const pin_t *p = &w->p[i];
        if (p->present == 1 && (len2d(p->vx, p->vz) > 0.02f || (p->falling && p->th < 1.57f))) return 1;
    }
    return 0;
}
static void launch(world_t *w, float pos, float aim, float spin, float power) {
    float v = speed_of(power);
    w->b.x = pos; w->b.z = -0.15f;
    w->b.vx = sinf_(aim) * v; w->b.vz = cosf_(aim) * v;
    w->b.spin = spin; w->b.gutter = w->b.hit = w->b.done = 0;
    w->t = 0;
}
static void throw_ball(float power) {
    G.before = standing(&W);
    launch(&W, G.pos, G.aim, G.spin, power);
    G.state = ST_ROLL; G.power = power; G.msg = ""; G.wait = 0; step_acc = 0;
    dragging = charging = 0;
    ba_thud(0.35f + 0.45f * power, 130.0f);          /* the ball meets the lane */
}
static void roll_ball(float dx, float dz) {
    float d = len2d(dx, dz);
    if (d < 1e-6f) return;
    float ax = dz / d, az = -dx / d, c = cosf_(d / BALL_R), s = sinf_(d / BALL_R);
    for (int i = 0; i < 3; i++) {
        float *v = m_ball[i], k = (ax * v[0] + az * v[2]) * (1.0f - c);
        float x = v[0] * c - az * v[1] * s + ax * k;
        float y = v[1] * c + (az * v[0] - ax * v[2]) * s;
        float z = v[2] * c + ax * v[1] * s + az * k;
        v[0] = x; v[1] = y; v[2] = z;
    }
}

/* ── scoring ──────────────────────────────────────────────────────────── */
/* running total after each frame of player p; -1 while it is still open */
static void score(int p, int out[FRAMES]) {
    int i = 0, total = 0, n = G.nrolls[p];
    const int *r = G.rolls[p];
    for (int f = 0; f < FRAMES; f++) out[f] = -1;
    for (int f = 0; f < FRAMES; f++) {
        if (i >= n) return;
        if (r[i] == 10) {                                   /* strike */
            if (i + 2 >= n) return;
            total += 10 + r[i + 1] + r[i + 2]; i += 1;
        } else {
            if (i + 1 >= n) return;
            if (r[i] + r[i + 1] == 10) {                    /* spare */
                if (i + 2 >= n) return;
                total += 10 + r[i + 2];
            } else total += r[i] + r[i + 1];
            i += 2;
        }
        out[f] = total;
    }
}
static void marks(int p, int f, char out[4]) {
    int from = G.fstart[p][f], n = 0, left = 10;
    int begun = f < G.frame || (f == G.frame && (p <= G.turn || G.state == ST_OVER));
    int to = !begun ? from : f < G.frame && f < FRAMES - 1 ? G.fstart[p][f + 1] : G.nrolls[p];
    for (int i = from; i < to && n < 3; i++) {
        int r = G.rolls[p][i];
        if (r == left && left == 10) out[n++] = 'X';
        else if (r == left) { out[n++] = '/'; left = 10; }
        else { out[n++] = r ? (char)('0' + r) : '-'; left -= r; }
    }
    out[n] = 0;
}
/* the throw is over: count, then decide what comes next */
static int next_fresh, next_frame_over;
static void count_pins(void) {
    int p = G.turn, down = G.before - standing(&W);
    if (G.nrolls[p] < 21) G.rolls[p][G.nrolls[p]++] = down;
    int fresh = G.before == 10;
    G.msg = down == 10 && fresh ? "STRIKE!" : standing(&W) == 0 ? "SPARE!"
          : W.b.gutter && down == 0 ? "GUTTER BALL" : down == 0 ? "MISS" : "NICE";
    next_fresh = 0; next_frame_over = 0;
    if (G.frame < FRAMES - 1) {
        next_frame_over = G.ball_no == 1 || down == 10;
    } else {                                    /* the tenth frame */
        next_fresh = standing(&W) == 0;
        int first = G.rolls[p][G.fstart[p][FRAMES - 1]];
        if (G.ball_no == 2) next_frame_over = 1;
        else if (G.ball_no == 1 && first < 10 && standing(&W) != 0) next_frame_over = 1;
    }
    ba_result(down == 10 && fresh ? BA_STRIKE : standing(&W) == 0 ? BA_SPARE
              : W.b.gutter && down == 0 ? BA_GUTTERBALL : down == 0 ? BA_MISS : BA_NICE);
    G.state = ST_SHOW; G.wait = 0;
}
static void advance(void) {
    if (next_frame_over) {
        G.ball_no = 0;
        if (++G.turn >= G.players) { G.turn = 0; G.frame++; }
        if (G.frame >= FRAMES) { G.frame = FRAMES - 1; G.turn = G.players - 1; G.state = ST_OVER; G.msg = "GAME OVER"; G.wait = 0; ba_result(BA_GAMEOVER); return; }
        G.fstart[G.turn][G.frame] = G.nrolls[G.turn];
        rack();
    } else {
        G.ball_no++;
        if (next_fresh) rack();
        else for (int i = 0; i < 10; i++) {             /* sweep the deck */
            pin_t *p = &W.p[i];
            if (pin_down(p)) p->present = 0;
            p->vx = p->vz = 0;
        }
    }
    G.msg = "";
    ba_sweep();
    ready_ball();
}

/* ── shot prediction ──────────────────────────────────────────────────── */
#define PATH_PTS 64
static struct { float x[PATH_PTS], z[PATH_PTS]; int n, falls, will[10]; uint32_t key[5]; } P;
static void predict(float power) {
    static uint64_t changed_at;
    static int pins_due;
    uint32_t key[5] = { fbits(G.pos), fbits(G.aim), fbits(G.spin), fbits(power), shot_stamp * 4u + (uint32_t)opt_guide };
    if (memcmp(key, P.key, sizeof(key)) != 0) {
        memcpy(P.key, key, sizeof(key));
        world_t t = W;
        launch(&t, G.pos, G.aim, G.spin, power);
        P.n = 0; P.falls = 0;
        memset(P.will, 0, sizeof(P.will));
        float next = -0.15f;
        for (int n = 0; n < 240 * 5 && !t.b.hit && !t.b.done; n++) {
            world_step(&t);
            if (t.b.z >= next && P.n < PATH_PTS) {
                P.x[P.n] = t.b.x; P.z[P.n] = t.b.z; P.n++;
                next = t.b.z + 0.35f;
            }
        }
        changed_at = time_ms();
        pins_due = opt_guide == 2;
    } else if (pins_due && time_ms() - changed_at >= 200u) {
        pins_due = 0;
        world_t t = W;
        launch(&t, G.pos, G.aim, G.spin, power);
        while (world_busy(&t)) world_step(&t);
        for (int i = 0; i < 10; i++) {
            P.will[i] = W.p[i].present == 1 && pin_down(&t.p[i]);
            P.falls += P.will[i];
        }
    }
}

/* ── AI: try throws on a copy of the deck, a few every frame ──────────── */
#define AI_TRIES 45
#define AI_STEPS 800                /* physics steps per frame */
static int ai_i, ai_best, ai_live;
static float ai_pos, ai_aim, ai_spin, try_pos, try_aim, try_spin;
static world_t ai_world;
static void ai_think(void) {
    for (int n = 0; n < AI_STEPS && ai_i < AI_TRIES; n++) {
        if (!ai_live) {
            try_pos = (float)(ai_i % 5 - 2) * 0.17f;
            try_spin = (float)(ai_i / 5 % 3 - 1) * 0.5f;
            try_aim = (float)(ai_i / 15 - 1) * 0.012f - try_pos / HEAD_Z + rndf(-0.004f, 0.004f);
            ai_world = W;
            launch(&ai_world, try_pos, try_aim, try_spin, 0.75f);
            ai_live = 1;
        }
        world_step(&ai_world);
        if (!world_busy(&ai_world)) {
            int got = (standing(&W) - standing(&ai_world)) * 4 + (ai_world.b.gutter ? 0 : 1);
            if (got > ai_best) { ai_best = got; ai_pos = try_pos; ai_aim = try_aim; ai_spin = try_spin; }
            ai_live = 0; ai_i++;
        }
    }
}
static void ai_step(float dt) {
    static const float err[3] = { 0.017f, 0.008f, 0.0025f };
    if (G.state == ST_AIM) {
        if (G.wait == 0) { ai_i = 0; ai_live = 0; ai_best = -1; ai_pos = G.pos; ai_aim = 0; ai_spin = 0; }
        G.wait += dt;
        ai_think();
        float k = minf(1.0f, dt * 4.0f);            /* walk to the chosen spot */
        G.pos += (ai_pos - G.pos) * k; G.aim += (ai_aim - G.aim) * k; G.spin += (ai_spin - G.spin) * k;
        if (ai_i >= AI_TRIES && G.wait > 1.2f) {
            G.pos = ai_pos; G.spin = ai_spin; G.aim = ai_aim + rndf(-err[opt_swing], err[opt_swing]);
            G.state = ST_POWER; G.wait = 0;
        }
    } else if (G.state == ST_POWER) {
        G.wait += dt;
        G.power = minf(0.75f, G.wait);
        if (G.wait > 1.0f) throw_ball(0.75f);
    }
}
/* ── control ──────────────────────────────────────────────────────────── */
static uint8_t held[4];                 /* A, D, Q, E */
static int shift_down;
static float key_held;
/* sounds for whatever changed on the real deck this frame (never called for
 * the copies the guide and the AI simulate) */
static void hear(const world_t *was) {
    float hit = 0;
    int landed = 0, wall = 0, pit = 0;
    for (int i = 0; i < 10; i++) {
        const pin_t *a = &was->p[i], *p = &W.p[i];
        if (a->present != 1) continue;
        float gain = len2d(p->vx, p->vz) - len2d(a->vx, a->vz);   /* only a knock speeds a pin up */
        if (gain > 0.15f) hit += gain;
        landed += p->falling && p->th >= 1.57f && a->th < 1.57f;
        wall |= a->vx * p->vx < 0 && absf(p->x) > 0.71f;
        pit += p->present == 2;
    }
    if (!was->b.hit && W.b.hit) ba_crash(clampf(len2d(was->b.vx, was->b.vz) / 8.0f, 0.4f, 1.0f));
    else if (hit > 0.15f) ba_clack(clampf(0.25f + hit * 0.12f, 0.25f, 1.0f), 0);
    if (wall) ba_clack(0.45f, 0.01f);
    if (landed) ba_clack(minf(0.2f + 0.1f * (float)landed, 0.6f), 0.02f);
    if (pit) ba_thud(0.35f, 90.0f);
    if (!was->b.gutter && W.b.gutter) ba_thud(0.8f, 120.0f);
    if (!was->b.done && W.b.done && W.b.z > PIT_Z) ba_thud(0.9f, 75.0f);
}
static void game_step(float dt) {
    int demo = screen != SCR_PLAY;
    if (G.state == ST_ROLL) {
        float ox = W.b.x, oz = W.b.z;
        world_t was = W;
        step_acc += dt;
        while (step_acc >= STEP && world_busy(&W)) { world_step(&W); step_acc -= STEP; }
        roll_ball(W.b.x - ox, W.b.z - oz);
        hear(&was);
        if (!world_busy(&W)) count_pins();
        return;
    }
    if (G.state == ST_SHOW) { G.wait += dt; if (G.wait > 2.2f) advance(); return; }
    if (G.state == ST_OVER) { G.wait += dt; if (demo && G.wait > 3.0f) new_game(1, 0); return; }
    if (ai_turn()) { ai_step(dt); W.b.x = G.pos; return; }
    int move = held[1] - held[0], turn = held[3] - held[2];
    key_held = move || turn ? minf(key_held + dt, 1.0f) : 0.0f;
    float ramp = shift_down ? 0.15f : 0.25f + key_held * key_held * 0.75f;
    if (G.state == ST_AIM) G.pos = clampf(G.pos + (float)move * ramp * 0.5f * dt, -MAX_POS, MAX_POS);
    G.aim = clampf(G.aim + (float)turn * ramp * 0.04f * dt, -MAX_AIM, MAX_AIM);
    W.b.x = G.pos;
    if (G.state == ST_POWER && charging) {
        G.meter += dt * 0.7f;
        float m = fmodf_(G.meter, 2.0f);
        G.power = m > 1.0f ? 2.0f - m : m;
    }
}
static void cancel_shot(void) {
    if (G.state == ST_POWER) { G.state = ST_AIM; G.power = 0; }
    dragging = charging = 0;
}
static void press_action(void) {
    if (G.state == ST_OVER) new_game(G.players, G.vs_ai);
    else if (G.state == ST_SHOW) advance();
}

/* ── menus and HUD ────────────────────────────────────────────────────── */
static __typeof__(G) parked_g;
static world_t parked_w;
static void main_menu(void) {
    parked_g = G; parked_w = W;
    screen = SCR_MAIN; menu_item = 0; new_game(1, 0);
}
/* main menu: CONTINUE, VS AI, SOLO, 2 PLAYERS, SETTINGS, QUIT */
static int menu_count(void) { return screen == SCR_SET ? 5 : screen == SCR_PAUSE ? 5 : started ? 6 : 5; }
static void item_text(int i, char *o, size_t n) {
    static const char *onoff[2] = { "OFF", "ON" }, *skill[3] = { "EASY", "NORMAL", "HARD" };
    static const char *guide[3] = { "OFF", "LINE", "PINS" };
    static const char *pm[5] = { "RESUME", "NEW GAME", "SETTINGS", "MAIN MENU", "QUIT" };
    static const char *mm[6] = { "CONTINUE", "PLAY VS AI", "SOLO", "2 PLAYERS", "SETTINGS", "QUIT" };
    if (screen == SCR_PAUSE) snprintf(o, n, "%s", pm[i]);
    else if (screen == SCR_MAIN) snprintf(o, n, "%s", mm[started ? i : i + 1]);
    else if (i == 0) snprintf(o, n, "AI: %s", skill[opt_swing]);
    else if (i == 1) snprintf(o, n, "GUIDE: %s", guide[opt_guide]);
    else if (i == 2) snprintf(o, n, "SHOW FPS: %s", onoff[opt_fps]);
    else if (i == 3) snprintf(o, n, "SOUND: %s", onoff[!ba_mute]);
    else snprintf(o, n, "BACK");
}
static void draw_menu(void) {
    char t[32];
    canvas(menu_px, menu_pitch, MENU_W, MENU_H);
    card(0, 0, MENU_W, MENU_H, 14, C_PANEL);
    label(screen == SCR_MAIN ? "BOWLING" : screen == SCR_PAUSE ? "PAUSED" : "SETTINGS", 20, 16, 3, 0xFFFFFFFFu);
    for (int i = 0; i < menu_count(); i++) {
        int y = ROW_Y + i * ROW_H, on = i == menu_item;
        if (on) card(10, y, MENU_W - 20, ROW_H - 4, 8, C_ACC);
        item_text(i, t, sizeof(t));
        glyphs(t, 20, y + 4, 1, on ? 0xFF10201Au : 0xFFFFFFFFu);
    }
    label("ENTER OR CLICK: SELECT", 20, MENU_H - 22, 1, C_DIM);
}
static void hud_update(unsigned fps) {
    static uint32_t last;
    char a[48];
    uint32_t sig = (uint32_t)G.state + 8u * (uint32_t)(G.turn + 2 * (G.frame + 16 * G.ball_no));
    sig = sig * 131u + (uint32_t)(G.nrolls[0] * 32 + G.nrolls[1]) + (uint32_t)(uintptr_t)G.msg;
    sig = sig * 131u + (uint32_t)(int)(G.power * 100) + 128u * (uint32_t)(int)(G.spin * 4.0f + 8.0f);
    sig = sig * 131u + (uint32_t)(opt_fps ? fps : 0) + 4096u * (uint32_t)(P.falls + 16 * opt_guide + 64 * G.vs_ai);
    if (sig == last) return;
    last = sig;
    canvas(hud_px, hud_pitch, HUD_W, HUD_H);
    /* score sheet: name, ten frames, total */
    card(0, 2, HUD_W, G.players > 1 ? 54 : 30, 8, C_PANEL);
    for (int p = 0; p < G.players; p++) {
        int y = 4 + p * 26, tot[FRAMES], sum = 0;
        uint32_t col = G.turn == p ? C_ACC : C_DIM;
        score(p, tot);
        label(p && G.vs_ai ? "AI" : p ? "P2" : "P1", 14, y + 5, 1, col);
        for (int f = 0; f < FRAMES; f++) {
            int x = 52 + f * 52;
            if (f == G.frame && p == G.turn && G.state != ST_OVER) fill(x, y, 50, 24, 0x50F2C14Eu);
            fill(x + 50, y + 2, 1, 20, 0x60FFFFFFu);
            char m[4]; marks(p, f, m);
            label(m, x + 3, y + 4, 1, 0xFFFFFFFFu);
            if (tot[f] >= 0) {
                sum = tot[f];
                snprintf(a, sizeof(a), "%d", tot[f]);
                label(a, x + 48 - text_w(a, 1), y + 4, 1, C_ACC);
            }
        }
        snprintf(a, sizeof(a), "%d", sum);
        label(a, HUD_W - 12 - text_w(a, 1), y + 5, 1, col);
    }
    const char *m = G.state == ST_OVER ? "GAME OVER - CLICK TO PLAY AGAIN" : G.msg;
    if (m[0]) label(m, (HUD_W - text_w(m, 2)) / 2, 58, 2, C_ACC);
    if ((G.state == ST_AIM || G.state == ST_POWER) && !ai_turn()) {
        card(194, 92, 252, 18, 8, C_PANEL);
        fill(200, 96, (int)(G.power * 240), 10, C_ACC);
        if (opt_guide == 2 && !m[0]) { snprintf(a, sizeof(a), "PREDICTED: %d PINS", P.falls); label(a, (HUD_W - text_w(a, 1)) / 2, 62, 1, 0xFFFFFFFFu); }
        card(470, 90, 120, 20, 8, C_PANEL);                 /* hook */
        fill(529, 93, 2, 14, 0x80FFFFFFu);
        card(526 + (int)(G.spin * 50.0f), 96, 8, 8, 4, C_ACC);
        label("HOOK W/S", 500, 72, 1, C_DIM);
        label("A/D MOVE  Q/E AIM", 8, 92, 1, C_DIM);
    }
    if (opt_fps) { snprintf(a, sizeof(a), "%u FPS", fps); label(a, 600 - text_w(a, 1) / 2, 62, 1, C_DIM); }
    gfx2d_gpu3d_bo_dirty(&gfx, bos[BO_HUD], 0, 0, HUD_W, HUD_H);
}
static void change(int i, int d) {
    if (i == 0) opt_swing = (opt_swing + 3 + d) % 3;
    else if (i == 1) opt_guide = (opt_guide + 3 + d) % 3;
    else if (i == 2) opt_fps = !opt_fps;
    else if (i == 3) ba_mute = !ba_mute;
}
static void back(void) {
    if (screen == SCR_SET) { screen = set_from; menu_item = 0; }
    else if (screen == SCR_PAUSE) screen = SCR_PLAY;
}
static void menu_choose(int *quit) {
    int i = menu_item, k = screen == SCR_MAIN && !started ? i + 1 : i;
    ba_select();
    if (screen == SCR_SET) { if (i == 4) back(); else change(i, 1); }
    else if (screen == SCR_PAUSE) {
        if (i == 0) screen = SCR_PLAY;
        else if (i == 1) { new_game(G.players, G.vs_ai); screen = SCR_PLAY; }
        else if (i == 2) { set_from = screen; screen = SCR_SET; menu_item = 0; }
        else if (i == 3) main_menu();
        else *quit = 1;
    } else if (k == 0) { G = parked_g; W = parked_w; shot_stamp++; screen = SCR_PLAY; }
    else if (k <= 3) { new_game(k == 2 ? 1 : 2, k == 1); screen = SCR_PLAY; started = 1; }
    else if (k == 4) { set_from = screen; screen = SCR_SET; menu_item = 0; }
    else *quit = 1;
}
static void menu_side(int d) { if (screen == SCR_SET) change(menu_item, d); }
static void open_pause(void) { cancel_shot(); screen = SCR_PAUSE; menu_item = 0; }

/* ── mouse ────────────────────────────────────────────────────────────── */
static wm_mouse_ring_t *mice;
static int pull_y, turn_x;
static float pull_power(int my) { return clampf((float)(my - pull_y) / maxf(80.0f, (float)view_h_px * 0.3f), 0.0f, 1.0f); }
static void poll_mouse(void) {
    wm_mouse_event_t e;
    while (mice && wm_mouse_ring_pop(mice, &e)) {
        if (screen != SCR_PLAY) {
            int y = (int)((float)((int)e.y - menu_y) / ui_k) - ROW_Y, x = (int)((float)((int)e.x - menu_x) / ui_k);
            int row = (x >= 12 && x < (int)MENU_W - 12 && y >= 0) ? y / ROW_H : -1;
            if (row >= 0 && row < menu_count()) {
                if (e.type == WM_MOUSE_MOVE && menu_item != row) { menu_item = row; ba_tick(); }
                if (e.type == WM_MOUSE_DOWN && (e.changed & WM_MBTN_LEFT)) { menu_item = row; menu_choose(&want_quit); }
            }
            continue;
        }
        int left = e.type == WM_MOUSE_DOWN && (e.changed & WM_MBTN_LEFT);
        if (G.state == ST_OVER || G.state == ST_SHOW) { if (left) press_action(); continue; }
        if (ai_turn() || G.state == ST_ROLL) continue;
        if (e.type == WM_MOUSE_WHEEL) G.aim = clampf(G.aim + (float)e.wheel * 0.001f, -MAX_AIM, MAX_AIM);
        if (left && G.state == ST_AIM) { G.state = ST_POWER; G.power = 0; G.msg = ""; dragging = 1; pull_y = e.y; }
        if (e.type == WM_MOUSE_DOWN && (e.changed & WM_MBTN_RIGHT)) { turn_x = e.x; cancel_shot(); }
        if (e.type == WM_MOUSE_MOVE) {
            if (dragging) G.power = pull_power((int)e.y);       /* aim stays locked */
            else if ((e.buttons & WM_MBTN_RIGHT) && G.state == ST_AIM) {
                G.aim = clampf(G.aim + (float)(e.x - turn_x) * 0.0002f, -MAX_AIM, MAX_AIM);
                turn_x = e.x;
            }
        }
        if (e.type == WM_MOUSE_UP && (e.changed & WM_MBTN_LEFT) && dragging) {
            G.power = pull_power((int)e.y);
            if (G.power < 0.03f) cancel_shot(); else throw_ball(G.power);
        }
    }
}

/* ── geometry ─────────────────────────────────────────────────────────── */
#define M_GLOW(r) ((r) + 2.0f)
#define M_LANE(r) ((r) + 4.0f)
#define M_PIN(r)  ((r) + 8.0f)
#define M_WALL(r)    ((r) + 12.0f)
#define M_CEIL(r)    ((r) + 14.0f)
#define M_CARPET(r)  ((r) + 16.0f)
static void quad(const float a[3], const float b[3], const float c[3], const float d[3], const float n[3], const float col[3]) {
    put_vertex(a, n, col); put_vertex(b, n, col); put_vertex(c, n, col);
    put_vertex(a, n, col); put_vertex(c, n, col); put_vertex(d, n, col);
}
/* a floor strip, cut into pieces so long thin triangles stay well behaved */
static void strip(float x0, float x1, float z0, float z1, float y, float r, float g, float b) {
    const float col[3] = { r, g, b }, n[3] = { 0, 1, 0 };
    for (float z = z0; z < z1 - 0.01f; z += 2.0f) {
        float e = minf(z1, z + 2.0f);
        const float p[3] = { x0, y, z }, q[3] = { x1, y, z }, u[3] = { x1, y, e }, v[3] = { x0, y, e };
        quad(p, q, u, v, n, col);
    }
}
#define WALL_X   5.4f
#define CEIL_Y   3.6f
#define BACK_Z   (PIT_Z + 0.36f)
#define FRONT_Z  (-8.0f)
/* ── rounded shapes ───────────────────────────────────────────────────── */
static void unit3(float v[3]) {
    float l = sqrtf_(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
    if (l > 1e-6f) { v[0] /= l; v[1] /= l; v[2] /= l; }
}
static void smooth_quad(float p[4][3], float n[4][3], const float col[3]) {
    static const int q[6] = { 0, 1, 2, 0, 2, 3 };
    for (int k = 0; k < 6; k++) put_vertex(p[q[k]], n[q[k]], col);
}
/* turned around a vertical axis; prof is {radius, height} from the bottom up */
static void lathe(float cx, float cy, float cz, const float (*prof)[2], int count, int sides, const float col[3]) {
    float s0 = 0.0f, c0 = 1.0f;
    for (int i = 0; i < sides; i++) {
        float a = TWO_PI_F * (float)(i + 1) / (float)sides, s1 = sinf_(a), c1 = cosf_(a);
        for (int k = 0; k + 1 < count; k++) {
            float p[4][3], n[4][3];
            for (int v = 0; v < 4; v++) {
                int j = k + (v >= 2), lo = j ? j - 1 : j, hi = j + 1 < count ? j + 1 : j;
                float c = v == 1 || v == 2 ? c1 : c0, sn = v == 1 || v == 2 ? s1 : s0;
                float dr = prof[hi][0] - prof[lo][0], dy = prof[hi][1] - prof[lo][1];
                p[v][0] = cx + c * prof[j][0]; p[v][1] = cy + prof[j][1]; p[v][2] = cz + sn * prof[j][0];
                n[v][0] = c * dy; n[v][1] = -dr; n[v][2] = sn * dy;
                unit3(n[v]);
            }
            smooth_quad(p, n, col);
        }
        s0 = s1; c0 = c1;
    }
}
static void ellipsoid(float cx, float cy, float cz, float rx, float ry, float rz, int rows, int cols, const float col[3]) {
    for (int i = 0; i < rows; i++)
        for (int j = 0; j < cols; j++) {
            float p[4][3], n[4][3];
            for (int v = 0; v < 4; v++) {
                float a = PI_F * ((float)(i + (v >= 2)) / (float)rows - 0.5f);
                float o = TWO_PI_F * (float)(j + (v == 1 || v == 2)) / (float)cols;
                float d[3] = { cosf_(a) * cosf_(o), sinf_(a), cosf_(a) * sinf_(o) };
                p[v][0] = cx + d[0] * rx; p[v][1] = cy + d[1] * ry; p[v][2] = cz + d[2] * rz;
                n[v][0] = d[0] / rx; n[v][1] = d[1] / ry; n[v][2] = d[2] / rz;
                unit3(n[v]);
            }
            smooth_quad(p, n, col);
        }
}
/* a round rod from a to b, with ball ends */
static void rod(float ax, float ay, float az, float bx, float by, float bz, float r, const float col[3]) {
    float d[3] = { bx - ax, by - ay, bz - az }, u[3], w[3];
    int steep = absf(d[1]) > absf(d[0]) + absf(d[2]);
    float rx = steep ? 1.0f : 0.0f, ry = steep ? 0.0f : 1.0f;
    u[0] = -d[2] * ry; u[1] = d[2] * rx; u[2] = d[0] * ry - d[1] * rx; unit3(u);
    w[0] = d[1] * u[2] - d[2] * u[1]; w[1] = d[2] * u[0] - d[0] * u[2]; w[2] = d[0] * u[1] - d[1] * u[0]; unit3(w);
    for (int i = 0; i < 8; i++) {
        float p[4][3], n[4][3];
        for (int v = 0; v < 4; v++) {
            float t = TWO_PI_F * (float)(i + (v == 1 || v == 2)) / 8.0f, c = cosf_(t), sn = sinf_(t);
            for (int m = 0; m < 3; m++) {
                n[v][m] = u[m] * c + w[m] * sn;
                p[v][m] = (v < 2 ? (m == 0 ? ax : m == 1 ? ay : az) : (m == 0 ? bx : m == 1 ? by : bz)) + n[v][m] * r;
            }
        }
        smooth_quad(p, n, col);
    }
    ellipsoid(ax, ay, az, r, r, r, 2, 8, col);
    ellipsoid(bx, by, bz, r, r, r, 2, 8, col);
}
/* a cross-section {across, height} swept from t0 to t1. along_x 0: runs down
 * the lane, `across` is x; 1: runs across, `across` is z. Ends are capped. */
static void sweep(int along_x, float at, float t0, float t1, const float (*sec)[2], int count, const float col[3]) {
    float mid_a = 0, mid_y = 0;
    for (int k = 0; k < count; k++) { mid_a += sec[k][0] / (float)count; mid_y += sec[k][1] / (float)count; }
    for (int k = 0; k + 1 < count; k++) {
        float p[4][3], n[4][3];
        for (int v = 0; v < 4; v++) {
            int j = k + (v == 1 || v == 2), lo = j ? j - 1 : j, hi = j + 1 < count ? j + 1 : j;
            float t = v >= 2 ? t1 : t0;
            float na = -(sec[hi][1] - sec[lo][1]), ny = sec[hi][0] - sec[lo][0];
            if (na * (sec[j][0] - mid_a) + ny * (sec[j][1] - mid_y) < 0) { na = -na; ny = -ny; }
            p[v][1] = sec[j][1]; n[v][1] = ny;
            if (along_x) { p[v][0] = t; p[v][2] = at + sec[j][0]; n[v][0] = 0; n[v][2] = na; }
            else         { p[v][2] = t; p[v][0] = at + sec[j][0]; n[v][2] = 0; n[v][0] = na; }
            unit3(n[v]);
        }
        smooth_quad(p, n, col);
    }
    for (int end = 0; end < 2; end++) {
        float t = end ? t1 : t0, sgn = end ? 1.0f : -1.0f;
        const float n[3] = { along_x ? sgn : 0.0f, 0.0f, along_x ? 0.0f : sgn };
        for (int k = 0; k < count; k++) {
            int k2 = (k + 1) % count;
            float tri[3][3];
            const float a[3] = { mid_a, sec[k][0], sec[k2][0] }, y[3] = { mid_y, sec[k][1], sec[k2][1] };
            for (int v = 0; v < 3; v++) {
                tri[v][0] = along_x ? t : at + a[v]; tri[v][1] = y[v]; tri[v][2] = along_x ? at + a[v] : t;
                put_vertex(tri[v], n, col);
            }
        }
    }
}

/* the sign: neon tube strokes on a grid 2 wide and 4 high */
static void sign(float cx, float y, float z) {
    static const uint8_t seg[][5] = {       /* letter, x0, y0, x1, y1 */
        {0,0,0,0,4}, {0,0,4,1,4}, {0,1,4,2,3}, {0,2,3,1,2}, {0,0,2,1,2}, {0,1,2,2,1}, {0,2,1,1,0}, {0,1,0,0,0},
        {1,0,1,0,3}, {1,0,3,1,4}, {1,1,4,2,3}, {1,2,3,2,1}, {1,2,1,1,0}, {1,1,0,0,1},
        {2,0,4,0,0}, {2,0,0,1,2}, {2,1,2,2,0}, {2,2,0,2,4},
        {3,0,4,0,0}, {3,0,0,2,0} };
    const float u = 0.16f;
    const float back[3] = { 0.05f, 0.03f, 0.12f };
    const float frame[3] = { M_GLOW(0.98f), 0.80f, 0.25f };
    float w = 7.2f * u, h0 = y - 0.14f, h1 = y + 4.0f * u + 0.14f;
    box(cx, y + 2.0f * u, z + 0.05f, w, 2.0f * u + 0.14f, 0.02f, 0, back[0], back[1], back[2]);
    rod(cx - w, h0, z, cx + w, h0, z, 0.018f, frame); rod(cx - w, h1, z, cx + w, h1, z, 0.018f, frame);
    rod(cx - w, h0, z, cx - w, h1, z, 0.018f, frame); rod(cx + w, h0, z, cx + w, h1, z, 0.018f, frame);
    for (unsigned k = 0; k < sizeof(seg) / sizeof(seg[0]); k++) {
        float left = cx - 6.0f * u + (float)seg[k][0] * 3.33f * u;
        const float col[3] = { M_GLOW(0.98f), seg[k][0] & 1 ? 0.95f : 0.35f, seg[k][0] & 1 ? 0.98f : 0.80f };
        rod(left + seg[k][1] * u, y + seg[k][2] * u, z - 0.02f, left + seg[k][3] * u, y + seg[k][4] * u, z - 0.02f, 0.028f, col);
    }
}
static void flat(const float a[3], const float b[3], const float c[3], const float d[3], float nx, float ny, float nz, float r, float g, float bl) {
    const float n[3] = { nx, ny, nz }, col[3] = { r, g, bl };
    quad(a, b, c, d, n, col);
}
static void room(void) {
    for (int s = -1; s <= 1; s += 2) {                      /* side walls */
        float x = (float)s * WALL_X;
        const float a[3] = { x, -0.16f, FRONT_Z }, b[3] = { x, -0.16f, BACK_Z }, c[3] = { x, CEIL_Y, BACK_Z }, d[3] = { x, CEIL_Y, FRONT_Z };
        flat(a, b, c, d, (float)-s, 0, 0, M_WALL(0.2f), 0.1f, 0.3f);
    }
    {                                                       /* the mural wall */
        const float a[3] = { -WALL_X, 1.50f, BACK_Z }, b[3] = { WALL_X, 1.50f, BACK_Z };
        const float c[3] = { WALL_X, CEIL_Y, BACK_Z }, d[3] = { -WALL_X, CEIL_Y, BACK_Z };
        flat(a, b, c, d, 0, 0, -1, M_WALL(0.2f), 0.1f, 0.3f);
    }
    box(0, 0.67f, BACK_Z + 0.06f, WALL_X, 0.85f, 0.05f, 0, 0.02f, 0.015f, 0.03f);   /* the dark pit */
    box(0, 1.0f, FRONT_Z - 0.05f, WALL_X, 2.7f, 0.05f, 0, 0.12f, 0.07f, 0.18f);
    {
        const float a[3] = { -WALL_X, CEIL_Y, FRONT_Z }, b[3] = { WALL_X, CEIL_Y, FRONT_Z };
        const float c[3] = { WALL_X, CEIL_Y, BACK_Z }, d[3] = { -WALL_X, CEIL_Y, BACK_Z };
        flat(a, b, c, d, 0, -1, 0, M_CEIL(0.1f), 0.1f, 0.15f);
    }
    static const float dome[5][2] = { {0.0f,-0.075f}, {0.16f,-0.065f}, {0.26f,-0.035f}, {0.30f,-0.01f}, {0.31f,0.0f} };
    static const float trim[4][2] = { {0.30f,-0.03f}, {0.35f,-0.035f}, {0.37f,-0.015f}, {0.37f,0.0f} };
    const float glow[3] = { M_GLOW(1.0f), 0.93f, 0.80f }, brass[3] = { 0.55f, 0.40f, 0.18f };
    for (int lane = -2; lane <= 2; lane++)                  /* ceiling lamps */
        for (int k = 0; k < 5; k++) {
            float x = (float)lane * 1.72f, z = (float)k * 4.0f;
            lathe(x, CEIL_Y, z, dome, 5, 12, glow);
            lathe(x, CEIL_Y, z, trim, 4, 12, brass);
        }
    static const float column[9][2] = { {0.19f,-0.16f}, {0.19f,-0.08f}, {0.12f,-0.02f}, {0.09f,0.10f}, {0.085f,3.20f},
                                        {0.10f,3.34f}, {0.15f,3.42f}, {0.19f,3.52f}, {0.19f,3.60f} };
    const float stone[3] = { 0.55f, 0.48f, 0.62f };
    for (int s = -1; s <= 1; s += 2) {
        float x = (float)s * (WALL_X - 0.10f);
        for (int k = -1; k <= 6; k++) lathe(x, 0, (float)k * 3.0f, column, 9, 12, stone);
        const float neon[3] = { M_GLOW(s < 0 ? 0.95f : 0.15f), s < 0 ? 0.25f : 0.80f, s < 0 ? 0.75f : 0.98f };
        rod((float)s * (WALL_X - 0.2f), CEIL_Y - 0.09f, -7.5f, (float)s * (WALL_X - 0.2f), CEIL_Y - 0.09f, BACK_Z - 0.1f, 0.03f, neon);
    }
    sign(0.0f, 2.45f, BACK_Z - 0.08f);
    strip(-WALL_X, WALL_X, FRONT_Z, BACK_Z, -0.16f, M_CARPET(0.1f), 0.05f, 0.1f);   /* floor, last */
}

static void alley(void) {
    for (int lane = -2; lane <= 2; lane++) {
        float x = (float)lane * 1.72f, dim = lane ? 0.6f : 1.0f;
        strip(x - LANE_HW, x + LANE_HW, -6.0f, PIT_Z - 0.25f, 0.0f, M_LANE(0.72f * dim), 0.50f * dim, 0.27f * dim);
        for (int s = -1; s <= 1; s += 2) {
            strip(x + s * 0.66f - 0.133f, x + s * 0.66f + 0.133f, 0.0f, PIT_Z, -0.075f, 0.07f, 0.07f, 0.09f);
            const float wood[3] = { 0.42f * dim, 0.19f * dim, 0.09f }, side[3] = { 0.20f, 0.18f, 0.30f };
            const float neon[3] = { M_GLOW(0.15f), 0.75f, 0.95f };
            static const float rail[7][2] = { {-0.040f,-0.08f}, {-0.040f,0.015f}, {-0.026f,0.042f}, {0.0f,0.052f},
                                              {0.026f,0.042f}, {0.040f,0.015f}, {0.040f,-0.08f} };
            static const float kick[7][2] = { {-0.035f,-0.08f}, {-0.035f,0.34f}, {-0.024f,0.40f}, {0.0f,0.425f},
                                              {0.024f,0.40f}, {0.035f,0.34f}, {0.035f,-0.08f} };
            sweep(0, x + s * 0.83f, 0.0f, PIT_Z, rail, 7, wood);
            sweep(0, x + s * 0.80f, HEAD_Z - 0.9f, HEAD_Z + 1.6f, kick, 7, side);
            rod(x + s * 0.80f, 0.43f, HEAD_Z - 0.9f, x + s * 0.80f, 0.43f, HEAD_Z + 1.5f, 0.012f, neon);
        }
        strip(x - 0.56f, x + 0.56f, -0.01f, 0.0f, -0.075f, 0.05f, 0.05f, 0.05f);
        /* the masking unit over the pins: a curved hood with a badge */
        static const float hood[8][2] = { {0.10f,0.72f}, {-0.02f,0.75f}, {-0.09f,0.90f}, {-0.12f,1.12f},
                                          {-0.09f,1.34f}, {-0.02f,1.47f}, {0.06f,1.53f}, {0.10f,1.54f} };
        const float shell[3] = { 0.24f * dim, 0.10f * dim, 0.42f * dim };
        const float pink[3] = { M_GLOW(0.95f), 0.20f, 0.55f }, blue[3] = { M_GLOW(0.15f), 0.75f, 0.95f };
        const float gold[3] = { M_GLOW(0.98f * dim), 0.72f * dim, 0.15f }, white[3] = { M_PIN(0.95f), 0.93f, 0.87f };
        float z = HEAD_Z + 0.90f;
        sweep(1, z, x - 0.80f, x + 0.80f, hood, 8, shell);
        rod(x - 0.80f, 0.735f, z - 0.03f, x + 0.80f, 0.735f, z - 0.03f, 0.018f, pink);
        rod(x - 0.80f, 1.50f, z - 0.01f, x + 0.80f, 1.50f, z - 0.01f, 0.018f, blue);
        ellipsoid(x, 1.12f, z - 0.12f, 0.24f, 0.24f, 0.035f, 6, 20, gold);
        static const float emblem[7][2] = { {0.0f,-0.16f}, {0.045f,-0.13f}, {0.065f,-0.05f}, {0.028f,0.05f},
                                            {0.042f,0.11f}, {0.030f,0.155f}, {0.0f,0.17f} };
        lathe(x, 1.12f, z - 0.19f, emblem, 7, 12, white);
    }
    room();
}

/* profile of a pin: height, radius, and whether the band up to the next is red */
#define PIN_RINGS 12
#define PIN_SIDES 16
static const float prof[PIN_RINGS][3] = { {0.000f,0.028f,0}, {0.030f,0.042f,0}, {0.070f,0.055f,0}, {0.115f,0.0605f,0}, {0.160f,0.052f,0},
    {0.215f,0.031f,0}, {0.245f,0.0245f,1}, {0.262f,0.0232f,0}, {0.278f,0.0235f,1}, {0.296f,0.026f,0}, {0.345f,0.033f,0}, {0.375f,0.020f,0} };
static float ring_cs[PIN_SIDES + 1][2];
static void pin_point(const pin_t *p, float c, float s, float lx, float ly, float lz, int lift, float out[3]) {
    float u = lx * p->dx + lz * p->dz, w = -lx * p->dz + lz * p->dx;
    float u2 = u * c + ly * s, y2 = ly * c - u * s;
    out[0] = (lift ? p->x : 0) + u2 * p->dx - w * p->dz;
    out[1] = y2 + (lift ? s * 0.052f : 0);
    out[2] = (lift ? p->z : 0) + u2 * p->dz + w * p->dx;
}
static void draw_pin(const pin_t *p) {
    const float lean = p->falling ? p->th : 0.0f, lc = cosf_(lean), ls = sinf_(lean);
    const float white[3] = { M_PIN(0.95f), 0.93f, 0.87f }, red[3] = { M_PIN(0.80f), 0.04f, 0.04f };
    for (int r = 0; r + 1 < PIN_RINGS; r++) {
        float y0 = prof[r][0], r0 = prof[r][1], y1 = prof[r+1][0], r1 = prof[r+1][1];
        float slope = (r0 - r1) / (y1 - y0);
        const float *col = prof[r][2] != 0 ? red : white;
        for (int i = 0; i < PIN_SIDES; i++) {
            float v[4][3], n[4][3];
            for (int k = 0; k < 4; k++) {
                const float *cs = ring_cs[i + (k == 1 || k == 2)];
                float rad = k < 2 ? r0 : r1, y = k < 2 ? y0 : y1;
                pin_point(p, lc, ls, cs[0] * rad, y, cs[1] * rad, 1, v[k]);
                pin_point(p, lc, ls, cs[0], slope, cs[1], 0, n[k]);
            }
            static const int q[6] = { 0, 1, 2, 0, 2, 3 };
            for (int k = 0; k < 6; k++) put_vertex(v[q[k]], n[q[k]], col);
        }
    }
    for (int i = 0; i < PIN_SIDES; i++) {                           /* the cap */
        float a[3], b[3], t[3], n[3];
        pin_point(p, lc, ls, ring_cs[i][0] * 0.020f, 0.375f, ring_cs[i][1] * 0.020f, 1, a);
        pin_point(p, lc, ls, ring_cs[i+1][0] * 0.020f, 0.375f, ring_cs[i+1][1] * 0.020f, 1, b);
        pin_point(p, lc, ls, 0, PIN_H, 0, 1, t);
        pin_point(p, lc, ls, 0, 1, 0, 0, n);
        put_vertex(a, n, white); put_vertex(b, n, white); put_vertex(t, n, white);
    }
}
#define SPH_LA 16
#define SPH_LO 24
static float sphere[SPH_LA + 1][SPH_LO + 1][3];
static void make_sphere(void) {
    for (int la = 0; la <= SPH_LA; la++)
        for (int lo = 0; lo <= SPH_LO; lo++) {
            float a = PI_F * ((float)la / SPH_LA - 0.5f), o = TWO_PI_F * (float)lo / SPH_LO;
            sphere[la][lo][0] = cosf_(a) * cosf_(o); sphere[la][lo][1] = sinf_(a); sphere[la][lo][2] = cosf_(a) * sinf_(o);
        }
}
static void draw_ball(float x, float y, float z) {
    for (int la = 0; la < SPH_LA; la++)
        for (int lo = 0; lo < SPH_LO; lo++) {
            static const int q[6][2] = { {0,0}, {0,1}, {1,1}, {0,0}, {1,1}, {1,0} };
            for (int v = 0; v < 6; v++) {
                const float *d = sphere[la + q[v][0]][lo + q[v][1]];
                float c[3];
                for (int m = 0; m < 3; m++) c[m] = d[0] * m_ball[m][0] + d[1] * m_ball[m][1] + d[2] * m_ball[m][2];
                c[0] += 20.0f;
                const float p[3] = { x + d[0] * BALL_R, y + d[1] * BALL_R, z + d[2] * BALL_R };
                put_vertex(p, d, c);
            }
        }
}
/* things that never move: pins on the lanes beside ours, and ball returns */
static void furniture(void) {
    for (int lane = -1; lane <= 1; lane += 2) {
        int n = 0;
        for (int row = 0; row < 4; row++)
            for (int k = 0; k <= row; k++, n++) {
                if ((n * 7 + lane + 8) % 9 == 0) continue;       /* a few knocked over */
                pin_t p;
                memset(&p, 0, sizeof(p));
                p.x = (float)lane * 1.72f + ((float)k - 0.5f * row) * 0.3048f;
                p.z = HEAD_Z + (float)row * 0.264f;
                p.dz = 1.0f; p.present = 1;
                draw_pin(&p);
            }
    }
    static const float paint[4][3] = { {0.75f,0.06f,0.08f}, {0.06f,0.20f,0.70f}, {0.05f,0.50f,0.20f}, {0.55f,0.10f,0.60f} };
    static const float base[6][2] = { {-0.13f,-0.16f}, {-0.12f,0.02f}, {-0.07f,0.07f}, {0.07f,0.07f}, {0.12f,0.02f}, {0.13f,-0.16f} };
    static const float hood[9][2] = { {-0.17f,-0.16f}, {-0.17f,0.12f}, {-0.14f,0.23f}, {-0.08f,0.30f}, {0.0f,0.325f},
                                      {0.08f,0.30f}, {0.14f,0.23f}, {0.17f,0.12f}, {0.17f,-0.16f} };
    const float body[3] = { 0.20f, 0.16f, 0.30f }, shell[3] = { 0.62f, 0.12f, 0.36f };
    const float chrome[3] = { 0.75f, 0.78f, 0.85f }, hole[3] = { 0.02f, 0.02f, 0.02f };
    for (int s = -1; s <= 1; s += 2) {
        float x = (float)s * 0.86f;
        sweep(0, x, -1.75f, -0.05f, base, 6, body);
        sweep(0, x, -0.08f, 0.34f, hood, 9, shell);
        ellipsoid(x, 0.10f, -0.085f, 0.11f, 0.11f, 0.01f, 4, 14, hole);       /* where balls come out */
        rod(x - 0.075f, 0.12f, -1.70f, x - 0.075f, 0.12f, -0.10f, 0.014f, chrome);
        rod(x + 0.075f, 0.12f, -1.70f, x + 0.075f, 0.12f, -0.10f, 0.014f, chrome);
        rod(x - 0.075f, 0.12f, -1.70f, x + 0.075f, 0.12f, -1.70f, 0.014f, chrome);
        for (int b = 0; b < 3; b++) {
            const float *c = paint[(b + (s > 0)) % 4];
            const float col[3] = { M_PIN(c[0]), c[1], c[2] };
            ellipsoid(x, 0.215f, -0.90f + (float)b * 0.23f, BALL_R, BALL_R, BALL_R, 9, 16, col);
        }
    }
    /* the lounge along both side walls */
    static const float table[8][2] = { {0.22f,-0.16f}, {0.21f,-0.13f}, {0.035f,-0.10f}, {0.030f,0.68f},
                                       {0.28f,0.70f}, {0.30f,0.735f}, {0.28f,0.765f}, {0.0f,0.77f} };
    static const float stool[8][2] = { {0.14f,-0.16f}, {0.028f,-0.12f}, {0.025f,0.30f}, {0.12f,0.32f},
                                       {0.145f,0.37f}, {0.13f,0.42f}, {0.07f,0.445f}, {0.0f,0.45f} };
    static const float cup[5][2] = { {0.0f,0.0f}, {0.030f,0.0f}, {0.045f,0.14f}, {0.042f,0.15f}, {0.0f,0.14f} };
    static const float pot[5][2] = { {0.0f,-0.16f}, {0.13f,-0.16f}, {0.20f,0.22f}, {0.22f,0.26f}, {0.0f,0.24f} };
    const float top[3] = { 0.55f, 0.30f, 0.14f }, red[3] = { 0.70f, 0.08f, 0.12f }, teal[3] = { 0.05f, 0.45f, 0.52f };
    const float clay[3] = { 0.55f, 0.24f, 0.12f }, leaf[3] = { 0.06f, 0.36f, 0.14f };
    for (int s = -1; s <= 1; s += 2) {
        float x = (float)s * 4.75f;
        for (int k = 0; k < 6; k++) {
            float z = 1.5f + (float)k * 3.0f;
            if (k & 1) {                                    /* a potted plant */
                lathe(x + s * 0.25f, 0, z, pot, 5, 10, clay);
                for (int l = 0; l < 6; l++) {
                    float a = TWO_PI_F * (float)l / 6.0f;
                    ellipsoid(x + s * 0.25f + cosf_(a) * 0.14f, 0.48f + 0.07f * (float)(l % 3), z + sinf_(a) * 0.14f,
                              0.10f, 0.24f, 0.10f, 5, 8, leaf);
                }
                continue;
            }
            lathe(x, 0, z, table, 8, 12, top);
            lathe(x, 0, z - 0.52f, stool, 8, 10, s < 0 ? red : teal);
            lathe(x, 0, z + 0.52f, stool, 8, 10, s < 0 ? red : teal);
            lathe(x - s * 0.08f, 0.77f, z + 0.07f, cup, 5, 8, chrome);
        }
    }
}

static void draw_guide(void) {
    predict(G.state == ST_POWER && G.power >= 0.03f ? G.power : 0.6f);
    const float line[3] = { M_GLOW(0.20f), 0.95f, 0.95f }, hit[3] = { M_GLOW(0.98f), 0.80f, 0.20f };
    const float n[3] = { 0, 1, 0 };
    for (int i = 1; i + 1 < P.n; i += 2) {                          /* dashed */
        float dx = P.x[i+1] - P.x[i], dz = P.z[i+1] - P.z[i], l = len2d(dx, dz);
        if (l < 1e-4f) continue;
        float ox = dz / l * 0.012f, oz = -dx / l * 0.012f;
        const float a[3] = { P.x[i] + ox, 0.004f, P.z[i] + oz }, b[3] = { P.x[i+1] + ox, 0.004f, P.z[i+1] + oz };
        const float c[3] = { P.x[i+1] - ox, 0.004f, P.z[i+1] - oz }, d[3] = { P.x[i] - ox, 0.004f, P.z[i] - oz };
        quad(a, b, c, d, n, line);
    }
    for (int i = 0; i < 10; i++) {                                  /* pins that will fall */
        if (!P.will[i]) continue;
        const pin_t *p = &W.p[i];
        static const float marker[4][2] = { {0.0f,0.0f}, {0.038f,0.07f}, {0.028f,0.082f}, {0.0f,0.085f} };
        lathe(p->x, 0.42f, p->z, marker, 4, 8, hit);
    }
}

static uint32_t alley_verts, dirty_from;
static float shade_pins[10][4];
/* The vertex buffer stays mapped: a pin that has not moved since the last
 * frame is still there, and is neither rebuilt nor uploaded. */
static struct { pin_t p; int i; } pin_cache[10];       /* one per buffer slot */
#define PIN_VERTS ((PIN_RINGS - 1) * PIN_SIDES * 6 + PIN_SIDES * 3)
static void build_scene(float dt) {
    int demo = screen == SCR_MAIN || (screen == SCR_SET && set_from == SCR_MAIN);
    /* camera: behind the bowler, then after the ball down to the deck */
    float x = G.pos * 0.6f, y = 1.6f, z = -3.8f, pitch = 0.15f, k = minf(1.0f, dt * 5.0f);
    if (demo) { x = 0.9f; y = 1.3f; z = 13.2f; pitch = 0.17f; }
    else if (G.state == ST_ROLL || G.state == ST_SHOW) {
        z = clampf(W.b.z - 3.6f, -3.8f, 14.6f);
        x = W.b.x * 0.3f;
        float near = clampf((z - 8.0f) / 6.0f, 0.0f, 1.0f);
        y = 1.6f - 0.35f * near; pitch = 0.15f + 0.10f * near;
    }
    if (G.state == ST_AIM && z < cam_z - 2.0f) k = 1.0f;            /* cut back to the bowler */
    cam_x += (x - cam_x) * k; cam_y += (y - cam_y) * k; cam_z += (z - cam_z) * k;
    view_pitch += (pitch - view_pitch) * k;
    view_yaw = demo ? -0.16f : 0.0f;

    if (!alley_verts) { nverts = 0; alley(); furniture(); alley_verts = nverts; dirty_from = 0; }
    else { nverts = alley_verts; dirty_from = 0xFFFFFFFFu; }
    int slot = 0, changed = 0;
    for (int i = 0; i < 10; i++) {
        const pin_t *p = &W.p[i];
        float *s = shade_pins[i];
        if (p->present != 1) { s[0] = s[2] = 100.0f; s[1] = s[3] = 0.0f; continue; }
        if (!changed && pin_cache[slot].i == i + 1 && memcmp(&pin_cache[slot].p, p, sizeof(pin_t)) == 0) {
            nverts += PIN_VERTS;
        } else {
            if (!changed) { changed = 1; if (nverts < dirty_from) dirty_from = nverts; }
            draw_pin(p);
            pin_cache[slot].p = *p; pin_cache[slot].i = i + 1;
        }
        slot++;
        s[0] = p->x; s[1] = p->z; pin_head(p, &s[2], &s[3]);
    }
    if (nverts < dirty_from) dirty_from = nverts;       /* ball and guide: always */
    for (; slot < 10; slot++) pin_cache[slot].i = 0;    /* they reuse free slots */
    if (W.b.z < PIT_Z) draw_ball(W.b.x, BALL_R - (W.b.gutter ? 0.075f : 0.0f), W.b.z);
    if ((G.state == ST_AIM || G.state == ST_POWER) && opt_guide && !ai_turn()) draw_guide();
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
        if (a == 'q') held[2] = !up;
        if (a == 'e') held[3] = !up;
        if (a == 'm' && !up) ba_mute = !ba_mute;
        if (screen != SCR_PLAY) {
            if (up) continue;
            int n = menu_count(), was_item = menu_item;
            if (k.keycode == KEY_ARROW_UP || a == 'w') menu_item = (menu_item + n - 1) % n;
            if (k.keycode == KEY_ARROW_DOWN || a == 's') menu_item = (menu_item + 1) % n;
            if (k.keycode == KEY_ARROW_LEFT || a == 'a') { menu_side(-1); ba_tick(); }
            if (k.keycode == KEY_ARROW_RIGHT || a == 'd') { menu_side(1); ba_tick(); }
            if (menu_item != was_item) ba_tick();
            if (k.keycode == KEY_ENTER || k.keycode == KEY_SPACE || a == ' ') menu_choose(&want_quit);
            if (k.keycode == KEY_ESCAPE) back();
            continue;
        }
        int mine = !ai_turn() && (G.state == ST_AIM || G.state == ST_POWER);
        if (k.keycode == KEY_SPACE || a == ' ' || k.keycode == KEY_ENTER) {
            if (up) {
                if (charging && G.state == ST_POWER) { if (G.power >= 0.03f) throw_ball(G.power); else cancel_shot(); }
            } else if (G.state == ST_OVER || G.state == ST_SHOW) press_action();
            else if (mine && G.state == ST_AIM && !dragging) { G.state = ST_POWER; G.power = 0; G.meter = 0; G.msg = ""; charging = 1; }
            continue;
        }
        if (up) continue;
        if (k.keycode == KEY_ESCAPE) { if (dragging || charging) cancel_shot(); else open_pause(); }
        if (a == 'g') { opt_guide = (opt_guide + 1) % 3; ba_tick(); }
        if (mine) {                                     /* hook: + curves right */
            if (k.keycode == KEY_ARROW_UP || a == 'w') { G.spin = minf(1.0f, G.spin + 0.25f); ba_tick(); }
            if (k.keycode == KEY_ARROW_DOWN || a == 's') { G.spin = maxf(-1.0f, G.spin - 0.25f); ba_tick(); }
            if (a == 'x') { G.spin = 0; G.aim = 0; }
        }
    }
}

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
/* ── main ─────────────────────────────────────────────────────────────── */
int md_main(long argc, char **argv) {
    (void)argc; (void)argv;

    gfx2d_info_t info;
    gfx2d_gpu3d_caps_t caps;

    if (gfx2d_open(&gfx) != 0) {
        printf("bowling: cannot open the display device\n");
        return 1;
    }
    int rc = gfx2d_get_info(&gfx, &info);
    if (rc) return fail("cannot query the display", rc);
    if (!(info.caps & GPU_CAP_3D)) return (gpu3d_popup_report(&gfx, "Bowling", "display has no 3D pipeline", 0), fail("display has no 3D pipeline", 0));
    rc = gfx2d_gpu3d_get_caps(&gfx, &caps);
    if (rc) return (gpu3d_popup_report(&gfx, "Bowling", "no 3D backend", 0), fail("no 3D backend", rc));
    if (!(caps.flags & GPU3D_CAPF_PROGRAMMABLE) || !(caps.flags & GPU3D_CAPF_DEPTH))
        return (gpu3d_popup_report(&gfx, "Bowling", "backend lacks shaders or depth", 0), fail("backend lacks shaders or depth", 0));

    /* the render target is exactly the window's content area */
    uint32_t w = WIN_W, h = WIN_H;
    if (w > caps.max_texture_dim) w = caps.max_texture_dim;
    if (h > caps.max_texture_dim) h = caps.max_texture_dim;

    rc = gfx2d_gpu3d_shader_create(&gfx, GPU3D_STAGE_VERTEX, racer_vs_umcs,
                                   sizeof(racer_vs_umcs), &shaders[SH_VS]);
    if (rc) return (gpu3d_popup_report(&gfx, "Bowling", "vertex shader rejected", 0), fail("vertex shader rejected", rc));
    rc = gfx2d_gpu3d_shader_create(&gfx, GPU3D_STAGE_FRAGMENT, bowl_fs_umcs,
                                   sizeof(bowl_fs_umcs), &shaders[SH_FS]);
    if (rc) return (gpu3d_popup_report(&gfx, "Bowling", "fragment shader rejected", 0), fail("fragment shader rejected", rc));
    rc = gfx2d_gpu3d_shader_create(&gfx, GPU3D_STAGE_VERTEX, hud_vs_umcs,
                                   sizeof(hud_vs_umcs), &shaders[SH_HUD_VS]);
    if (rc) return (gpu3d_popup_report(&gfx, "Bowling", "hud vertex shader rejected", 0), fail("hud vertex shader rejected", rc));
    rc = gfx2d_gpu3d_shader_create(&gfx, GPU3D_STAGE_FRAGMENT, hud_fs_umcs,
                                   sizeof(hud_fs_umcs), &shaders[SH_HUD_FS]);
    if (rc) return (gpu3d_popup_report(&gfx, "Bowling", "hud fragment shader rejected", 0), fail("hud fragment shader rejected", rc));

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

    rc = make_buffer(12u * HUD_STRIDE, GPU3D_BO_VERTEX | GPU3D_BO_DIRTY_TRACKED,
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
        if (rc) return (gpu3d_popup_report(&gfx, "Bowling", "shader rejected", 0), fail("shader rejected", rc));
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
    gfx2d_gpu3d_bo_dirty(&gfx, bos[BO_HUD_VERTS], 0, 0, 12u * HUD_STRIDE, 1);
    menu_quad = (float *)mvb;
    menu_y = ((int)h - (int)MENU_H) / 2; menu_x = 12;
    place_menu();
    make_sphere();
    for (int i = 0; i <= PIN_SIDES; i++) {
        ring_cs[i][0] = cosf_(TWO_PI_F * (float)i / PIN_SIDES); ring_cs[i][1] = sinf_(TWO_PI_F * (float)i / PIN_SIDES);
    }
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
    strcpy(req.title, "Bowling");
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
        printf("bowling: surface sharing unavailable, copying frames\n");
    }

    /* projection constants: 36 degree vertical field of view */
    float focal  = 1.0f / tanf_(PI_F / 10.0f);
    float aspect = (float)w / (float)h;
    float *consts = (float *)cb;

    rng_state ^= (uint32_t)time_ms() * 2654435761u;
    if (!rng_state) rng_state = 1;

    printf("bowling: A/D move, Q/E aim, W/S hook, pull back and release to throw\n");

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

    ba_open();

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
            gfx2d_gpu3d_bo_dirty(&gfx, bos[BO_HUD_VERTS], 0, 0, 12u * HUD_STRIDE, 1);
        }

        float dt = (float)(now - last) * 0.001f;
        last = now;
        if (dt > 0.05f) dt = 0.05f;          /* long stalls must not teleport things */

        if (screen == SCR_PLAY || screen == SCR_MAIN || (screen == SCR_SET && set_from == SCR_MAIN)) game_step(dt);
        {
            int running = screen == SCR_PLAY || screen == SCR_MAIN || (screen == SCR_SET && set_from == SCR_MAIN);
            float roll = running && G.state == ST_ROLL && !W.b.done ? clampf(len2d(W.b.vx, W.b.vz) / 9.5f, 0.0f, 1.0f) : 0.0f;
            ba_world = screen == SCR_PLAY ? 1.0f : 0.3f;        /* quieter behind the menus */
            ba_update(roll, W.b.gutter);
        }
        if (screen != SCR_PLAY) {
            int sig = screen + 4 * (menu_item + 8 * (opt_guide + 3 *
                      (opt_swing + 3 * (opt_fps + 2 * (started + 2 * (set_from + 4 * ba_mute))))));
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
        consts[28] = W.b.x; consts[29] = W.b.z; consts[30] = W.b.z < PIT_Z && !W.b.gutter ? 1.0f : 0.0f;
        /* each player bowls their own colour */
        consts[32] = G.turn ? 0.55f : 0.05f; consts[33] = G.turn ? 0.04f : 0.18f; consts[34] = G.turn ? 0.07f : 0.62f;
        for (int i = 0; i < 10; i++)
            for (int m = 0; m < 4; m++) consts[36 + i * 4 + m] = shade_pins[i][m];

        stream[draw_count_slot] = nverts;
        stream[hud_slot] = screen != SCR_PLAY ? 0 : 12;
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
                printf("bowling: %u fps | ms/s: build=%u submit=%u damage=%u gpu=%u copy=%u\n",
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

    ba_close();
    window_close();
    gfx2d_close(&gfx);
    return 0;
}