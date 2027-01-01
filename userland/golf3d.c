/* golf3d - 9-hole 3D golf for ModuOS (mdw client, MVC3 GPU3D).
 * Mouse: right-drag aims, wheel picks the club, left-drag down and release swings.
 * Renderer, window code and shaders come from dash3d. */
#include "libc/libc.h"
#include "gfx2d.h"
#include "gpu3d_popup.h"
#include "lib_fnt.h"
#include "dash3d_shaders.h"
#include "racer3d_shaders.h"
#include "golf3d_light.h"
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
#define ROAD_HALF     4.5f      /* road is x in [-4.5, 4.5] */
#define PLAYER_HALF   0.40f
#define MOVE_SPEED    9.0f
#define JUMP_SPEED    9.5f
#define GRAVITY       26.0f
#define SPAWN_Z       72.0f
#define DESPAWN_Z     (-10.0f)
#define START_SPEED   14.0f
#define MAX_SPEED     34.0f
#define COIN_SCORE    50

#define CAM_Y         3.4f
#define CAM_Z         (-6.5f)
#define CAM_PITCH     0.30f
#define Z_NEAR        0.5f
#define Z_FAR 300.0f
#define SHADOW_DIM    1024u       /* racer3d.frag.mdsl filters for this size */
#define SHADOW_HALF   55.0f       /* world units from the map's centre to its edge */
#define SHADOW_DEPTH  200.0f
#define SCENE_CB (92u * sizeof(float))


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

#define MAX_OBST      24
#define MAX_COINS     16
#define MAX_VERTS 65536u

#define FPS_EVERY_MS  250u
#define HUD_MARGIN    8u
#define HUD_MAX       "WWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWWW"

#define PI_F          3.14159265f
#define TWO_PI_F      6.28318531f

/* indices into the submit's bo / shader lists */
enum { BO_COLOR, BO_DEPTH, BO_VERTS, BO_CONSTS, BO_HUD, BO_HUD_VERTS, BO_CLOUDS, BO_SURFACE, BO_SHADOW, BO_SHADOW_Z, BO_SCENE, BO_FSQ, BO_MENU, BO_MVERTS, BO_COUNT };
enum { SH_VS, SH_FS, SH_HUD_VS, SH_HUD_FS, SH_SVS, SH_SFS, SH_FXAA, SH_COUNT };

/* world vertex: position, normal, colour */
typedef struct { float p[3]; float n[3]; float c[3]; } vtx_t;
#define VTX_STRIDE   ((uint32_t)sizeof(vtx_t))
#define HUD_STRIDE   (4u * sizeof(float))

typedef struct { float x, z, hw, hh, hd; int tall; int on; } obst_t;
typedef struct { float x, z, spin; int on; } coin_t;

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
static float view_s, view_c = 1.0f, piv_x, piv_z;  /* world turns, camera does not */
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

/* A flat quad on the ground (y), spanning x0..x1 and z0..z1. */
static void ground(float x0, float x1, float z0, float z1, float y,
                   float r, float g, float b) {
    const float col[3] = { r, g, b };
    const float n[3] = { 0, 1, 0 };
    const float a[3] = { x0, y, z0 }, bb[3] = { x1, y, z0 };
    const float cc[3] = { x1, y, z1 }, d[3] = { x0, y, z1 };
    put_vertex(a, n, col);  put_vertex(bb, n, col); put_vertex(cc, n, col);
    put_vertex(a, n, col);  put_vertex(cc, n, col); put_vertex(d, n, col);
}

static void tapered_prism(float cx, float cz, float y0, float y1,
                          float r0, float r1, int sides, const float col[3]) {
    if (sides < 3 || nverts + (uint32_t)sides * (r1 > 0.001f ? 12u : 6u) > MAX_VERTS)
        return;

    for (int i = 0; i < sides; i++) {
        float a0 = TWO_PI_F * (float)i / (float)sides;
        float a1 = TWO_PI_F * (float)(i + 1) / (float)sides;
        float am = 0.5f * (a0 + a1);
        float cs0 = cosf_(a0), sn0 = sinf_(a0);
        float cs1 = cosf_(a1), sn1 = sinf_(a1);
        float n[3] = { cosf_(am), 0.0f, sinf_(am) };
        float p0[3] = { cx + cs0 * r0, y0, cz + sn0 * r0 };
        float p1[3] = { cx + cs1 * r0, y0, cz + sn1 * r0 };
        float q0[3] = { cx + cs0 * r1, y1, cz + sn0 * r1 };
        float q1[3] = { cx + cs1 * r1, y1, cz + sn1 * r1 };

        if (r1 <= 0.001f) {
            float tip[3] = { cx, y1, cz };
            put_vertex(p0, n, col); put_vertex(p1, n, col); put_vertex(tip, n, col);
        } else {
            put_vertex(p0, n, col); put_vertex(p1, n, col); put_vertex(q1, n, col);
            put_vertex(p0, n, col); put_vertex(q1, n, col); put_vertex(q0, n, col);
        }

        float down[3] = { 0.0f, -1.0f, 0.0f };
        float bottom[3] = { cx, y0, cz };
        put_vertex(bottom, down, col); put_vertex(p1, down, col); put_vertex(p0, down, col);
        if (r1 > 0.001f) {
            float up[3] = { 0.0f, 1.0f, 0.0f };
            float top[3] = { cx, y1, cz };
            put_vertex(top, up, col); put_vertex(q0, up, col); put_vertex(q1, up, col);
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

#define CLOUD_DIM 256u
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
static void make_clouds(uint32_t *px, uint32_t pitch) {
    for (uint32_t y = 0; y < CLOUD_DIM; y++) {
        uint32_t *row = (uint32_t *)((uint8_t *)px + (size_t)y * pitch);
        for (uint32_t x = 0; x < CLOUD_DIM; x++) {
            float v = 0, amp = 0.5f;
            for (uint32_t cells = 4; cells <= 64; cells *= 2) {
                float k = (float)cells / (float)CLOUD_DIM;
                v += amp * tile_noise((float)x * k, (float)y * k, cells);
                amp *= 0.55f;
            }
            v /= 1.06f;                                  /* sum of the amplitudes */
            uint32_t g8 = (uint32_t)(clampf(v, 0.0f, 1.0f) * 255.0f);
            row[x] = 0xFF000000u | (g8 << 16) | (g8 << 8) | g8;
        }
    }
}

static void make_surface(uint32_t *px, uint32_t pitch) {
    static uint8_t height[CLOUD_DIM][CLOUD_DIM], rough[CLOUD_DIM][CLOUD_DIM];
    for (uint32_t y = 0; y < CLOUD_DIM; y++)
        for (uint32_t x = 0; x < CLOUD_DIM; x++) {
            float v = 0, amp = 0.4f;
            for (uint32_t cells = 8; cells <= 64; cells *= 2) {
                float k = (float)cells / (float)CLOUD_DIM;
                v += amp * tile_noise((float)x * k, (float)y * k, cells);
                amp *= 0.8f;
            }
            v /= 1.18f;                                  /* sum of the amplitudes */
            height[y][x] = (uint8_t)(clampf(v, 0.0f, 1.0f) * 255.0f);
            float k = 24.0f / (float)CLOUD_DIM;
            rough[y][x] = (uint8_t)(tile_noise((float)x * k, (float)y * k, 24) * 255.0f);
        }
    const uint32_t m = CLOUD_DIM - 1u;
    for (uint32_t y = 0; y < CLOUD_DIM; y++) {
        uint32_t *row = (uint32_t *)((uint8_t *)px + (size_t)y * pitch);
        for (uint32_t x = 0; x < CLOUD_DIM; x++) {
            int dx = (int)height[y][(x + 1u) & m] - (int)height[y][(x - 1u) & m];
            int dy = (int)height[(y + 1u) & m][x] - (int)height[(y - 1u) & m][x];
            uint32_t r = (uint32_t)clampf(128.0f + 4.0f * (float)dx, 0.0f, 255.0f);
            uint32_t g8 = (uint32_t)clampf(128.0f + 4.0f * (float)dy, 0.0f, 255.0f);
            row[x] = ((uint32_t)height[y][x] << 24) | (r << 16) | (g8 << 8) | rough[y][x];
        }
    }
}

static void sun_uniforms(float *k, float cx, float cz) {
    /* towards the sun (behind the golfer's left shoulder), then the map's axes */
    static const float L[3] = { -0.50f, 0.70f, -0.51f };          /* as in the shader */
    static const float U[3] = { -0.7141f, 0.0f, 0.7001f };
    static const float V[3] = { 0.4901f, 0.7142f, 0.4999f };
    const float texel = 2.0f * SHADOW_HALF / (float)SHADOW_DIM;

    float cu = cx * U[0] + cz * U[2], cv = cx * V[0] + cz * V[2];
    cu = (float)(int)(cu / texel) * texel;
    cv = (float)(int)(cv / texel) * texel;
    float cd = cx * L[0] + cz * L[2];

    for (int m = 0; m < 3; m++) {
        k[m] = U[m] / SHADOW_HALF;
        k[4 + m] = V[m] / SHADOW_HALF;
        k[8 + m] = -L[m] / SHADOW_DEPTH;
    }
    k[3] = -cu / SHADOW_HALF;
    k[7] = -cv / SHADOW_HALF;
    k[11] = 0.5f + cd / SHADOW_DEPTH;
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
static int opt_guide = 1, opt_cam = 1, opt_swing = 1, opt_shadow = 1, opt_fps;
static float view_yaw, view_dist = 8.5f, view_h = 3.9f, demo_t;
static float *menu_quad;
#define HUD_W 640
#define HUD_H 112                       /* top strip + bottom strip, 56 rows each */
#define C_PANEL 0xC80B1410u
#define C_ACC   0xFFF2C14Eu
#define C_DIM   0xFF9DB5A6u
static float sqrtf_(float v);
static int ai_i;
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
    static const float cut[4] = { 0, 176, 512, 640 };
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
static uint32_t shadow_slot, caster_start;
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
    target(BO_SHADOW, BO_SHADOW_Z, SHADOW_DIM, SHADOW_DIM, 1.0f);
    shaders_on(SH_SVS, SH_SFS);
    emit(GPU3D_CMD_HDR(GPU3D_OP_DRAW, 4)); emit(GPU3D_TOPO_TRIANGLE_LIST);
    shadow_slot = stream_len; emit(0); emit(0);

    target(BO_SCENE, BO_DEPTH, w, h, 0.0f);
    sampler(0, GPU3D_FILTER_NEAREST, GPU3D_WRAP_CLAMP, BO_SHADOW);
    sampler(1, GPU3D_FILTER_LINEAR, GPU3D_WRAP_REPEAT, BO_CLOUDS);
    sampler(2, GPU3D_FILTER_LINEAR, GPU3D_WRAP_REPEAT, BO_SURFACE);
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
    printf("golf3d: %s (%d)\n", what, rc);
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

static float scene_noise(uint32_t x) {
    x ^= x >> 16;
    x *= 0x7feb352du;
    x ^= x >> 15;
    x *= 0x846ca68bu;
    x ^= x >> 16;
    return (float)(x & 0xFFFFu) / 65535.0f;
}


/* ── course ───────────────────────────────────────────────────────────── */
#define HOLES 9
#define GRAV  10.0f
typedef struct { float x, z; int par; float wx, wz, wr, sx, sz, sr; } hole_t;
#define MAPS 3
static const hole_t courses[MAPS][HOLES] = {{   /* meadow: */
    /* pin, par, water, sand */
    {  0, 34, 3,   0,  0, 0,   4, 31, 2.5f }, {  8, 58, 4,  -6, 30, 5,   4, 55, 3 },
    { -10,46, 4,  -2, 24, 6,  -14,44, 3 },    {  0, 24, 3,   0, 13, 5,   4, 25, 2 },
    { 12, 74, 5,  -4, 40, 6,   7, 70, 3.5f }, { -6, 52, 4,   6, 34, 6,  -2, 49, 3 },
    {  4, 30, 3,  -5, 22, 4,   8, 29, 3 },    { -12,68, 5,   2, 36, 7,  -9, 63, 3 },
    {  0, 62, 4,   0, 36, 6,   5, 60, 3 },
}, {   /* desert: long, lots of sand */
    {  6, 44, 4,   0, 0, 0,    1, 40, 4 },    { -8, 66, 5,   0, 0, 0,   -3, 36, 6 },
    {  0, 28, 3,   0, 0, 0,   -4, 26, 3.5f }, { 14, 58, 4,   2, 28, 4,   9, 55, 4 },
    { -5, 76, 5,   0, 0, 0,    1, 48, 7 },    { 10, 36, 3,   3, 18, 4,  14, 33, 3 },
    { -13,54, 4,   0, 0, 0,   -8, 50, 4 },    {  3, 70, 5,  -5, 38, 5,   8, 66, 4 },
    {  0, 48, 4,   0, 0, 0,    0, 41, 3.5f },
}, {   /* winter: water everywhere */
    {  0, 30, 3,   0, 16, 6,   6, 30, 2 },    {  9, 52, 4,   4, 28, 7,   4, 50, 2.5f },
    { -7, 64, 5,   3, 30, 8,  -2, 60, 2.5f }, {  4, 26, 3,  -3, 13, 5,   9, 26, 2 },
    { -12,56, 4,  -6, 30, 8,  -7, 53, 2.5f }, {  0, 72, 5,  -6, 36, 7,   5, 68, 3 },
    { 11, 40, 3,   5, 21, 7,  16, 39, 2 },    { -4, 60, 4,   5, 34, 7,  -9, 58, 3 },
    {  0, 78, 5,   0, 44, 9,   5, 74, 3 },
}};
static const char *map_name[MAPS] = { "MEADOW", "DESERT", "WINTER" };
typedef struct { float ground[3], fair[3], green[3], leaf[3]; } theme_t;
static const theme_t themes[MAPS] = {
    { {.13f,.27f,.07f}, {.22f,.43f,.09f}, {.32f,.60f,.16f}, {.07f,.25f,.11f} },
    { {.66f,.48f,.27f}, {.34f,.44f,.14f}, {.36f,.58f,.18f}, {.16f,.36f,.14f} },
    { {.80f,.84f,.90f}, {.62f,.74f,.70f}, {.40f,.66f,.44f}, {.05f,.20f,.16f} },
};
typedef struct { float x, y, z, vx, vy, vz, ox, oy, oz; } ball_t;   /* o: spin, rad/s */
enum { ST_AIM, ST_POWER, ST_FLY, ST_HOLED, ST_DONE };
static struct {
    int state, hole, strokes, total, par_total, club, map;
    float swing;                 /* >0: downswing left, <=0: since impact */
    union { ball_t b; struct { float x, y, z, vx, vy, vz, ox, oy, oz; }; };
    float lx, lz, aim, power, meter, wx, wz;
    const char *msg;
} G;

#define course (courses[G.map])
static int wind_off;
static int dragging;                     /* left button is pulling a swing */
static float dist2(float x, float z, float a, float b) { return (x-a)*(x-a) + (z-b)*(z-b); }
static float sqrtf_(float v) { __asm__("sqrtss %0, %0" : "+x"(v)); return v; }
static float pin_dist(void) { return sqrtf_(dist2(G.x, G.z, course[G.hole].x, course[G.hole].z)); }

/* ── ball physics (SI units) ──────────────────────────────────────────── */
/* Gravity, quadratic drag and Magnus lift in the air; rigid-sphere impulses
 * with friction and spin on bounce; sliding, then rolling, on the ground. */
#define BALL_R   0.02135f     /* m, regulation ball */
#define AERO_K   0.01911f     /* air density * area / (2 * 45.9 g) */
#define DRAG_CD  0.25f
typedef struct { float bounce, grip, roll; } surf_t;
static surf_t surface_at(float x, float z) {
    const hole_t *h = &course[G.hole];
    if (dist2(x, z, h->sx, h->sz) < h->sr * h->sr) return (surf_t){ 0.08f, 0.80f, 14.0f };
    if (dist2(x, z, h->x, h->z) < 44.0f)           return (surf_t){ 0.38f, 0.30f, 1.8f };
    if (absf(x - h->x * clampf(z / h->z, 0, 1)) < 6.0f) return (surf_t){ 0.40f, 0.42f, 6.5f };
    return (surf_t){ 0.28f, 0.55f, 12.0f };
}
/* friction changes the velocity by (dx, dz); a solid sphere's spin follows */
static void friction(ball_t *b, float dx, float dz) {
    b->vx += dx; b->vz += dz;
    b->ox -= 2.5f * dz / BALL_R; b->oz += 2.5f * dx / BALL_R;
}
static int ball_step(ball_t *b, float t) {          /* 1: at rest */
    if (b->y > 0.0f || b->vy > 0.0f) {
        float rx = b->vx - G.wx, ry = b->vy, rz = b->vz - G.wz;   /* through the air */
        float v = sqrtf_(rx * rx + ry * ry + rz * rz);
        float w = sqrtf_(b->ox * b->ox + b->oy * b->oy + b->oz * b->oz);
        float lift = 0.0f;
        if (w > 1.0f && v > 0.5f) lift = AERO_K * minf(0.30f, 1.4f * w * BALL_R / v) * v / w;
        float d = AERO_K * DRAG_CD * v;
        b->vx += (-d * rx + lift * (b->oy * rz - b->oz * ry)) * t;
        b->vy += (-d * ry + lift * (b->oz * rx - b->ox * rz) - 9.81f) * t;
        b->vz += (-d * rz + lift * (b->ox * ry - b->oy * rx)) * t;
        float decay = 1.0f - t / 25.0f;
        b->ox *= decay; b->oy *= decay; b->oz *= decay;
        b->x += b->vx * t; b->y += b->vy * t; b->z += b->vz * t;
        return 0;
    }
    surf_t s = surface_at(b->x, b->z);
    float ux = b->vx + b->oz * BALL_R, uz = b->vz - b->ox * BALL_R;  /* slip */
    float u = sqrtf_(ux * ux + uz * uz);
    b->y = 0.0f;
    if (b->vy < -0.7f) {                                             /* bounce */
        float limit = s.grip * (1.0f + s.bounce) * -b->vy;
        float k = u > 0.001f ? minf(2.0f / 7.0f, limit / u) : 0.0f;
        friction(b, -ux * k, -uz * k);
        b->vy *= -s.bounce;
        b->y = 0.0001f;
        return 0;
    }
    b->vy = 0.0f;
    if (u > 0.15f) {                                                 /* sliding */
        float dv = minf(s.grip * 9.81f * t, u * 2.0f / 7.0f);
        friction(b, -ux / u * dv, -uz / u * dv);
    } else {                                                         /* rolling */
        float v = sqrtf_(b->vx * b->vx + b->vz * b->vz);
        if (v <= s.roll * t + 0.08f) { b->vx = b->vz = 0; return 1; }
        float k = (v - s.roll * t) / v;
        b->vx *= k; b->vz *= k;
        b->ox = b->vz / BALL_R; b->oz = -b->vx / BALL_R; b->oy = 0;
    }
    b->x += b->vx * t; b->z += b->vz * t;
    return 0;
}
typedef struct { const char *name; float speed, ang, spin; } club_t;
/* put a ball in motion: heading `aim`, backspin about the axis across it */
static void launch(ball_t *b, const club_t *c, float power, float aim) {
    float lie = dist2(b->x, b->z, course[G.hole].sx, course[G.hole].sz)
                < course[G.hole].sr * course[G.hole].sr ? 0.65f : 1.0f;
    float p = maxf(power, 0.04f), v = c->speed * sqrtf_(p) * lie;
    float s = sinf_(aim), k = cosf_(aim);
    b->vx = v * cosf_(c->ang) * s; b->vy = v * sinf_(c->ang); b->vz = v * cosf_(c->ang) * k;
    b->ox = -k * c->spin * sqrtf_(p); b->oy = 0; b->oz = s * c->spin * sqrtf_(p);
}
static const club_t clubs[4] = {   /* speed m/s, launch rad, backspin rad/s */
    { "DRIVER", 28.26f, 0.26f, 280 }, { "IRON", 20.75f, 0.40f, 550 },
    { "WEDGE", 13.56f, 0.80f, 800 },  { "PUTTER", 8.78f, 0.0f, 0 },
};

/* point the player at the pin (bisection-free: search the best heading) and
 * suggest a club for the distance */
static void address_ball(void) {
    const hole_t *h = &course[G.hole];
    float best = -2.0f, dx = h->x - G.x, dz = h->z - G.z, d = pin_dist();
    for (int i = -314; i <= 314; i++) {
        float a = (float)i * 0.01f, dot = sinf_(a) * dx + cosf_(a) * dz;
        if (d > 0.001f && dot / d > best) { best = dot / d; G.aim = a; }
    }
    G.club = d < 7.0f ? 3 : d < 20.0f ? 2 : d < 40.0f ? 1 : 0;
    G.state = ST_AIM;
    G.power = 0;
    G.swing = 0;
}
static void load_hole(int n) {
    G.hole = n; G.strokes = 0;
    G.x = G.y = G.z = 0; G.lx = G.lz = 0;
    G.wx = rndf(-1.5f, 1.5f); G.wz = rndf(-1.0f, 1.0f);
    if (wind_off) G.wx = G.wz = 0;
    G.msg = "";
    address_ball();
}
static void new_round(void) { G.total = 0; G.par_total = 0; load_hole(0); }

/* trees line both sides of the straight line from tee to pin */
#define TREES 48
static void tree_pos(int i, float *x, float *z) {
    const hole_t *h = &course[G.hole];
    float t = (float)(i / 2) / 23.0f * 1.35f - 0.1f;
    float off = 11.0f + 9.0f * scene_noise((uint32_t)(i + G.hole * 31));
    *x = h->x * t + ((i & 1) ? off : -off);
    *z = h->z * t;
}

static void game_step(float dt, int left, int right) {
    const hole_t *h = &course[G.hole];
    if (G.state == ST_AIM) G.aim += (float)(right - left) * 0.9f * dt;
    if (G.state == ST_POWER && !dragging) {
        G.meter += dt * 0.8f;
        float m = fmodf_(G.meter, 2.0f);
        G.power = m > 1.0f ? 2.0f - m : m;
    }
    if (G.state != ST_FLY) return;
    G.swing -= dt;
    if (G.swing > 0.0f) return;             /* club has not reached the ball */

    int steps = (int)(dt * 240.0f) + 1;
    for (int step = 0; step < steps; step++) {
        float t = dt / (float)steps;
        int rest = ball_step(&G.b, t);

        for (int i = 0; i < TREES; i++) {                       /* trunks and crowns */
            float tx, tz; tree_pos(i, &tx, &tz);
            float d2 = dist2(G.x, G.z, tx, tz), into = (G.x - tx) * G.vx + (G.z - tz) * G.vz;
            if (G.y < 3.0f && d2 < 0.8f && d2 > 0.01f && into < 0.0f) {
                float k = 1.4f * into / d2;                     /* restitution 0.4 */
                G.vx -= k * (G.x - tx); G.vz -= k * (G.z - tz);
                G.vx *= 0.7f; G.vz *= 0.7f;
                rest = 0;
            }
        }
        float pin = dist2(G.x, G.z, h->x, h->z), v2 = G.vx * G.vx + G.vz * G.vz;
        if (G.y < 0.05f && pin < 0.17f) {                       /* over the cup */
            if (v2 < 16.0f) {                                   /* slow enough to drop */
                G.x = h->x; G.z = h->z; G.y = 0;
                G.total += G.strokes; G.par_total += h->par;
                int d = G.strokes - h->par;
                G.msg = G.strokes == 1 ? "HOLE IN ONE" : d <= -2 ? "EAGLE" : d == -1 ? "BIRDIE"
                      : d == 0 ? "PAR" : d == 1 ? "BOGEY" : "IN THE CUP";
                G.state = G.hole == HOLES - 1 ? ST_DONE : ST_HOLED;
                return;
            }
            if (G.vy == 0.0f) G.vy = 0.12f * sqrtf_(v2);        /* too fast: hops the lip */
        }
        if (G.y <= 0.001f) {
            int water = h->wr > 0 && dist2(G.x, G.z, h->wx, h->wz) < h->wr * h->wr;
            if (water || absf(G.x) > 30.0f || G.z < -12.0f || G.z > h->z + 20.0f) {
                G.msg = water ? "WATER +1" : "OUT +1";
                G.strokes++;
                G.x = G.lx; G.z = G.lz; G.y = 0;
                address_ball();
                return;
            }
        }
        if (rest) { address_ball(); return; }
    }
}

static void press_action(void);
static int resize_targets(uint32_t w, uint32_t h, int shared, uint32_t **px, uint64_t *size, uint32_t *pitch) {
    uint32_t color, depth, scene;
    if (make_image(w, h, GPU3D_FMT_B8G8R8A8_UNORM, GPU3D_BO_SAMPLED | GPU3D_BO_RENDER_TARGET, &color) ||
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
static int menu_count(void) { return screen == SCR_SET ? 7 : screen == SCR_PAUSE ? 5 : started ? 5 : 4; }
static void item_text(int i, char *o, size_t n) {
    static const char *onoff[2] = { "OFF", "ON" }, *cam[3] = { "NEAR", "NORMAL", "FAR" }, *sw[3] = { "LOW", "NORMAL", "HIGH" };
    const char *t = "";
    if (screen == SCR_PAUSE) {
        static const char *p[5] = { "RESUME", "RESTART HOLE", "SETTINGS", "MAIN MENU", "QUIT" };
        t = p[i];
    } else if (screen == SCR_MAIN) {
        static const char *a[5] = { "CONTINUE", "NEW GAME", "COURSE", "SETTINGS", "QUIT" };
        int k = started ? i : i == 0 ? -1 : i + 1;
        if (k == 2) { snprintf(o, n, "COURSE: < %s >", map_name[G.map]); return; }
        t = k < 0 ? "PLAY" : a[k];
    } else if (i == 0) { snprintf(o, n, "WIND: %s", onoff[!wind_off]); return; }
    else if (i == 1) { snprintf(o, n, "AIM GUIDE: %s", onoff[opt_guide]); return; }
    else if (i == 2) { snprintf(o, n, "CAMERA: %s", cam[opt_cam]); return; }
    else if (i == 3) { snprintf(o, n, "SWING SPEED: %s", sw[opt_swing]); return; }
    else if (i == 4) { snprintf(o, n, "SHADOWS: %s", onoff[opt_shadow]); return; }
    else if (i == 5) { snprintf(o, n, "SHOW FPS: %s", onoff[opt_fps]); return; }
    else t = "BACK";
    snprintf(o, n, "%s", t);
}
static void draw_menu(void) {
    char t[32];
    int main_m = screen == SCR_MAIN;
    canvas(menu_px, menu_pitch, MENU_W, MENU_H);
    card(0, 0, MENU_W, MENU_H, 14, C_PANEL);
    const char *title = main_m ? "GOLF 3D" : screen == SCR_PAUSE ? "PAUSED" : "SETTINGS";
    label(title, 20, 16, main_m ? 4 : 3, 0xFFFFFFFFu);
    fill(20, ROW_Y - 8, 48, 3, C_ACC);
    for (int i = 0; i < menu_count(); i++) {
        int y = ROW_Y + i * ROW_H, on = i == menu_item;
        uint32_t col = on ? 0xFF10201Au : 0xFFFFFFFFu;
        if (on) card(10, y, MENU_W - 20, ROW_H - 4, 8, C_ACC);
        item_text(i, t, sizeof(t));
        char *v = strstr(t, ": ");
        if (v) { *v = 0; v += 2; }
        glyphs(t, 20, y + 4, 1, col);
        if (v) glyphs(v, MENU_W - 20 - text_w(v, 1), y + 4, 1, on ? col : C_ACC);
    }
    label(screen == SCR_SET ? "LEFT / RIGHT: CHANGE" : "ENTER OR CLICK: SELECT", 20, MENU_H - 22, 1, C_DIM);
}
/* ---- in-game HUD: redrawn only when something on it changes */
static void hud_update(unsigned fps) {
    static uint32_t last = 0;
    char a[48], b[48];
    float s = sinf_(G.aim), c = cosf_(G.aim);
    float wr = G.wx * c - G.wz * s, wf = G.wx * s + G.wz * c, ws = sqrtf_(wr * wr + wf * wf);
    int v[10] = { G.state, G.map * 9 + G.hole, G.strokes, G.club, (int)(G.power * 100), (int)pin_dist(),
                  (int)(wr * 8), (int)(wf * 8), opt_fps ? (int)fps : -1, G.total };
    uint32_t sig = 2166136261u;
    for (int i = 0; i < 10; i++) sig = (sig ^ (uint32_t)v[i]) * 16777619u;
    sig = (sig ^ (uint32_t)(uintptr_t)G.msg) * 16777619u;
    if (sig == last) return;
    last = sig;
    canvas(hud_px, hud_pitch, HUD_W, HUD_H);
    card(8, 4, 160, 50, 10, C_PANEL);
    snprintf(a, sizeof(a), "HOLE %d", G.hole + 1); label(a, 18, 8, 2, 0xFFFFFFFFu);
    snprintf(a, sizeof(a), "PAR %d   SHOTS %d", course[G.hole].par, G.strokes); label(a, 18, 36, 1, C_DIM);
    card(HUD_W - 120, 4, 112, 50, 10, C_PANEL);
    snprintf(a, sizeof(a), "WIND %d.%d", (int)ws, (int)(ws * 10) % 10); label(a, HUD_W - 110, 20, 1, 0xFFFFFFFFu);
    if (ws > 0.05f) {                                   /* arrow, relative to the aim */
        float dx = wr / ws, dy = -wf / ws;
        for (int i = -12; i <= 12; i++) fill(HUD_W - 27 + (int)(dx * i), 28 + (int)(dy * i), 2, 2, C_ACC);
        for (int i = 0; i < 8; i++)
            for (int side = -1; side <= 1; side += 2)
                fill(HUD_W - 27 + (int)(dx * (12 - i) - side * dy * i * 0.7f),
                     28 + (int)(dy * (12 - i) + side * dx * i * 0.7f), 2, 2, C_ACC);
    }
    if (G.msg[0]) {
        int w = text_w(G.msg, 2) + 32;
        card((HUD_W - w) / 2, 8, w, 40, 12, C_PANEL); label(G.msg, (HUD_W - w) / 2 + 16, 14, 2, C_ACC);
    }
    card(8, 60, 160, 46, 10, C_PANEL);
    label(clubs[G.club].name, 18, 66, 2, C_ACC);
    card(HUD_W - 120, 60, 112, 46, 10, C_PANEL);
    snprintf(a, sizeof(a), "%dm", (int)pin_dist()); label(a, HUD_W - 110, 66, 2, 0xFFFFFFFFu);
    b[0] = 0;
    if (G.state == ST_POWER) {
        card(194, 78, 252, 22, 8, C_PANEL);
        fill(200, 84, (int)(G.power * 240), 10, G.power > 0.85f ? 0xFFE8573Fu : C_ACC);
        snprintf(b, sizeof(b), "POWER %d%%", (int)(G.power * 100));
    } else if (G.state == ST_DONE) snprintf(b, sizeof(b), "ROUND %d (PAR %d) - CLICK", G.total, G.par_total);
    else if (G.state == ST_HOLED) snprintf(b, sizeof(b), "TOTAL %d - CLICK FOR NEXT", G.total);
    else if (!G.hole && !G.strokes) snprintf(b, sizeof(b), "%s - DRAG TO SWING", map_name[G.map]);
    if (b[0]) label(b, (HUD_W - text_w(b, 1)) / 2, 62, 1, 0xFFFFFFFFu);
    if (opt_fps) { snprintf(a, sizeof(a), "%u FPS", fps); label(a, 176, 8, 1, C_DIM); }
    gfx2d_gpu3d_bo_dirty(&gfx, bos[BO_HUD], 0, 0, HUD_W, HUD_H);
}

/* the main menu plays by itself; the player's round is parked meanwhile */
static __typeof__(G) parked;
static float ai_power;
static void main_menu(void) {
    ai_i = 0; parked = G; screen = SCR_MAIN; menu_item = 0; demo_t = 0;
    new_round();
}
static void start_play(int resume) {
    if (resume) G = parked; else new_round();
    started = 1; screen = SCR_PLAY;
}
/* try clubs, powers and headings; keep the shot that finishes nearest the pin */
static int ai_plan(void) {
    const hole_t *h = &course[G.hole];
    static float base, best, aim; static int club;
    if (ai_i == 0) { base = aim = G.aim; best = 1e12f; club = G.club; }
    for (int n = 0; n < 5 && ai_i < 200; n++, ai_i++) {
                int c = ai_i / 50, p = ai_i / 5 % 10 + 1, a = ai_i % 5 - 2;
                ball_t b = G.b;
                float pw = (float)p * 0.1f, an = base + (float)a * 0.07f, score = -1.0f;
                launch(&b, &clubs[c], pw, an);
                for (int i = 0; i < 1500; i++) {
                    int rest = ball_step(&b, 1.0f / 120.0f);
                    if (b.y <= 0.001f && h->wr > 0 && dist2(b.x, b.z, h->wx, h->wz) < h->wr * h->wr) { score = 1e9f; break; }
                    if (b.y < 0.05f && dist2(b.x, b.z, h->x, h->z) < 0.17f && b.vx * b.vx + b.vz * b.vz < 16.0f) { score = 0; break; }
                    if (rest) break;
                }
                if (score < 0) score = dist2(b.x, b.z, h->x, h->z);
                if (score < best) { best = score; club = c; aim = an; ai_power = pw; }
            }
    if (ai_i < 200) return 0;
    ai_i = 0; G.club = club; G.aim = aim;
    return 1;
}
static void demo_step(float dt) {
    demo_t += dt;
    if (G.state == ST_AIM && demo_t > 1.0f) { if (!ai_plan()) return; G.state = ST_POWER; G.power = 0; demo_t = 0; }
    else if (G.state == ST_POWER) {
        G.power = minf(ai_power, demo_t * 0.9f);
        if (demo_t > ai_power / 0.9f + 0.25f) { press_action(); demo_t = 0; }
    } else if (G.state == ST_FLY) {
        dragging = 0;
        game_step(dt, 0, 0);
        if (G.state != ST_FLY) demo_t = 0;
        if (G.state == ST_AIM && G.strokes >= 8) load_hole((G.hole + 1) % HOLES);
    } else if ((G.state == ST_HOLED || G.state == ST_DONE) && demo_t > 2.0f) {
        press_action(); demo_t = 0;
    }
}
static void change(int i, int d) {                 /* a settings row */
    if (i == 0) { wind_off = !wind_off; if (wind_off) G.wx = G.wz = parked.wx = parked.wz = 0; }
    else if (i == 1) opt_guide = !opt_guide;
    else if (i == 2) opt_cam = (opt_cam + 3 + d) % 3;
    else if (i == 3) opt_swing = (opt_swing + 3 + d) % 3;
    else if (i == 4) opt_shadow = !opt_shadow;
    else if (i == 5) opt_fps = !opt_fps;
}
static void change_course(int d) { ai_i = 0; G.map = (G.map + MAPS + d) % MAPS; started = 0; menu_item = 1; new_round(); demo_t = 0; }
static void back(void) {
    if (screen == SCR_SET) { screen = set_from; menu_item = 0; }
    else if (screen == SCR_PAUSE) screen = SCR_PLAY;
}
static void menu_choose(int *quit) {
    int i = menu_item;
    if (screen == SCR_SET) { if (i == 6) back(); else change(i, 1); return; }
    if (screen == SCR_PAUSE) {
        if (i == 0) screen = SCR_PLAY;
        else if (i == 1) { load_hole(G.hole); screen = SCR_PLAY; }
        else if (i == 2) { set_from = screen; screen = SCR_SET; menu_item = 0; }
        else if (i == 3) main_menu();
        else *quit = 1;
        return;
    }
    int k = started ? i : i == 0 ? -1 : i + 1;
    if (k <= 0) start_play(k == 0);
    else if (k == 1) start_play(0);
    else if (k == 2) change_course(1);
    else if (k == 3) { set_from = screen; screen = SCR_SET; menu_item = 0; }
    else *quit = 1;
}
static void menu_side(int d) {                     /* left / right */
    if (screen == SCR_SET) change(menu_item, d);
    else if (screen == SCR_MAIN && menu_item == (started ? 2 : 1)) change_course(d);
}
static void open_pause(void) {
    if (dragging) { dragging = 0; G.state = ST_AIM; }
    screen = SCR_PAUSE; menu_item = 0;
}

static void press_action(void) {
    if (G.state == ST_AIM) { G.state = ST_POWER; G.meter = 0; G.msg = ""; }
    else if (G.state == ST_POWER) {
        G.lx = G.x; G.lz = G.z;
        launch(&G.b, &clubs[G.club], G.power, G.aim);
        G.strokes++;
        G.swing = 0.18f;
        G.state = ST_FLY;
    }
    else if (G.state == ST_HOLED) load_hole(G.hole + 1);
    else if (G.state == ST_DONE) new_round();
}

/* ── mouse ────────────────────────────────────────────────────────────── */
static wm_mouse_ring_t *mice;
static int want_quit;
static int pull_y, turn_x;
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
        if (e.type == WM_MOUSE_WHEEL && G.state == ST_AIM && !dragging)
            G.club = (G.club + (e.wheel > 0 ? 3 : 1)) % 4;
        if (e.type == WM_MOUSE_DOWN && (e.changed & WM_MBTN_LEFT)) {
            if (G.state == ST_AIM) { G.state = ST_POWER; G.power = 0; G.msg = ""; dragging = 1; pull_y = e.y; turn_x = e.x; }
            else if (G.state == ST_HOLED || G.state == ST_DONE) press_action();
        }
        if (e.type == WM_MOUSE_DOWN && (e.changed & WM_MBTN_RIGHT)) {
            turn_x = e.x;
            if (dragging) { dragging = 0; G.state = ST_AIM; }   /* cancel swing */
        }
        if (e.type == WM_MOUSE_MOVE) {
            if ((e.buttons & WM_MBTN_RIGHT) && (G.state == ST_AIM || G.state == ST_POWER)) {
                G.aim += (float)(e.x - turn_x) * 0.005f;
                turn_x = e.x;
            }
            if (dragging) { G.aim += (float)(e.x - turn_x) * 0.0015f; turn_x = e.x; }
            if (dragging) G.power = clampf((float)(e.y - pull_y) / (opt_swing == 0 ? 220.0f : opt_swing == 1 ? 150.0f : 100.0f), 0.0f, 1.0f);
        }
        if (e.type == WM_MOUSE_UP && (e.changed & WM_MBTN_LEFT) && dragging) {
            dragging = 0;
            G.power = clampf((float)(e.y - pull_y) / (opt_swing == 0 ? 220.0f : opt_swing == 1 ? 150.0f : 100.0f), 0.0f, 1.0f);
            if (G.power < 0.03f) G.state = ST_AIM;      /* no pull: cancel */
            else press_action();
        }
    }
}

/* ── scene ────────────────────────────────────────────────────────────── */
static void disc(float x, float z, float rad, float y, float r, float g, float b) {
    const float col[3] = { r, g, b }, n[3] = { 0, 1, 0 }, o[3] = { x, y, z };
    for (int i = 0; i < 32; i++) {
        float a = TWO_PI_F * (float)i / 32.0f, e = TWO_PI_F * (float)(i + 1) / 32.0f;
        const float p[3] = { x + cosf_(a) * rad, y, z + sinf_(a) * rad };
        const float q[3] = { x + cosf_(e) * rad, y, z + sinf_(e) * rad };
        put_vertex(o, n, col); put_vertex(p, n, col); put_vertex(q, n, col);
    }
}
static float cam_x, cam_y, cam_z;
static void sky_and_hills(void) {
    float s = sinf_(view_yaw), c = cosf_(view_yaw);
    static const float q[6][2] = { {-1,-1}, {1,-1}, {1,1}, {-1,-1}, {1,1}, {-1,1} };
    const float col[3] = { 6.0f, fmodf_((float)(time_ms() % 1000000u) * 0.000004f, 1.0f), 0.0f };
    for (int i = 0; i < 6; i++) {                       /* racer3d's sky */
        float x = q[i][0] * 320.0f, y = q[i][1] * 230.0f, z = 270.0f;
        float d[3] = { x * c + z * s, y, z * c - x * s };
        float p[3] = { cam_x + d[0], cam_y + d[1], cam_z + d[2] };
        put_vertex(p, d, col);
    }
    for (int ring = 0; ring < 2; ring++) {              /* two mountain ridges */
        float rad = ring ? 190.0f : 240.0f;
        const float top[3] = { ring ? 2.20f : 2.45f, ring ? 2.34f : 2.55f, ring ? 2.30f : 2.74f };
        const float foot[3] = { 2.55f, 2.68f, 2.80f };
        for (int i = 0; i < 48; i++) {
            float a = TWO_PI_F * (float)i / 48.0f, e = TWO_PI_F * (float)(i + 1) / 48.0f;
            float h0 = (ring ? 6.0f : 18.0f) + 22.0f * noise01(i + ring * 97);
            float h1 = (ring ? 6.0f : 18.0f) + 22.0f * noise01((i + 1) % 48 + ring * 97);
            float p[4][3] = { { sinf_(a) * rad, -3, cosf_(a) * rad }, { sinf_(e) * rad, -3, cosf_(e) * rad },
                              { sinf_(e) * rad, h1, cosf_(e) * rad }, { sinf_(a) * rad, h0, cosf_(a) * rad } };
            static const int k[6] = { 0, 1, 2, 0, 2, 3 };
            const float n[3] = { 0, 1, 0 };
            for (int v = 0; v < 6; v++) put_vertex(p[k[v]], n, k[v] < 2 ? foot : top);
        }
    }
}
static void marker(float x, float y, float z, float s, float r, float g, float b) {
    box(x, y, z, s, s, s, G.aim, r + 2.0f, g + 2.0f, b + 2.0f);        /* unlit */
}
/* the flight the shot would take, its landing ring and a meter by the ball */
static void swing_guide(void) {
    float p = G.state == ST_POWER ? G.power : 1.0f;
    float s = sinf_(G.aim), c = cosf_(G.aim);
    float g = 1.0f - p * 0.8f;                         /* white to orange */
    static float pts[100][3], end[2], key[6]; static int n = -1;
    float now[6] = { G.aim, (float)G.club, (float)(int)(p * 50), G.x, G.z, (float)(G.map * 9 + G.hole) };
    if (n < 0 || memcmp(now, key, sizeof(key)) != 0) {       /* simulate only on change */
        memcpy(key, now, sizeof(key));
        ball_t b = G.b;
        launch(&b, &clubs[G.club], p, G.aim);
        int flew = 0;
        n = 0;
        for (int i = 1; i < 1200; i++) {
            if (ball_step(&b, 1.0f / 120.0f)) break;
            if (G.club != 3 && flew && b.y <= 0.01f) break;          /* first landing */
            if (b.y > 0.05f) flew = 1;
            if (i % 12 == 0 && n < 100) { pts[n][0] = b.x; pts[n][1] = b.y; pts[n][2] = b.z; n++; }
        }
        end[0] = b.x; end[1] = b.z;
    }
    for (int i = 0; i < n; i++) marker(pts[i][0], pts[i][1] + 0.12f, pts[i][2], 0.045f, 1, 1, g);
    for (int i = 0; i < 24; i++) {                     /* landing ring */
        float a = TWO_PI_F * (float)i / 24.0f;
        marker(end[0] + cosf_(a) * 1.1f, 0.12f, end[1] + sinf_(a) * 1.1f, 0.07f, 1, g, 0.15f);
    }
}
static void pine(float x, float z, uint32_t seed) {
    float k = 0.8f + 0.6f * scene_noise(seed);
    float tint = 0.06f * scene_noise(seed + 7);
    const float *l = themes[G.map].leaf;
    const float leaf[3] = { 4.0f + l[0] + tint, l[1] + tint, l[2] };
    const float snow[3] = { 4.82f, 0.86f, 0.92f };
    if (G.map == 1) {                                   /* saguaro cactus */
        box(x, 1.4f * k, z, 0.26f, 1.4f * k, 0.26f, 0, leaf[0], leaf[1], leaf[2]);
        for (int d = -1; d <= 1; d += 2) {
            float y = (1.3f + 0.3f * (float)d) * k;
            box(x + 0.45f * d, y, z, 0.3f, 0.16f, 0.16f, 0, leaf[0], leaf[1], leaf[2]);
            box(x + 0.72f * d, y + 0.45f, z, 0.16f, 0.6f, 0.16f, 0, leaf[0], leaf[1], leaf[2]);
        }
        return;
    }
    box(x, 0.6f * k, z, 0.18f * k, 0.6f * k, 0.18f * k, 0, 0.30f, 0.18f, 0.09f);
    if (G.map == 0 && scene_noise(seed + 3) > 0.6f) {   /* round oak */
        tapered_prism(x, z, 1.0f * k, 2.1f * k, 0.8f * k, 1.6f * k, 10, leaf);
        tapered_prism(x, z, 2.1f * k, 3.5f * k, 1.6f * k, 0.5f * k, 10, leaf);
        return;
    }
    for (int t = 0; t < 4; t++)
        tapered_prism(x, z, (0.8f + 0.8f * t) * k, (2.3f + 0.8f * t) * k, (1.7f - 0.34f * t) * k, 0.0f, 9,
                      G.map == 2 && t == 3 ? snow : leaf);
}
/* flowers, scrub and rocks in the rough between fairway and trees */
static void scenery(const hole_t *h) {
    for (int i = 0; i < 80; i++) {
        uint32_t n = (uint32_t)(i * 7 + G.hole * 131 + G.map * 977);
        float t = scene_noise(n) * 1.3f - 0.1f;
        float off = (6.8f + 3.4f * scene_noise(n + 1)) * ((i & 1) ? 1.0f : -1.0f);
        float x = h->x * t + off, z = h->z * t, k = 0.5f + scene_noise(n + 2);
        if (h->wr > 0 && dist2(x, z, h->wx, h->wz) < (h->wr + 1.0f) * (h->wr + 1.0f)) continue;
        if (i % 8 == 0) {
            const float rock[3] = { 0.45f, 0.43f, 0.42f };
            tapered_prism(x, z, 0.0f, 0.4f * k, 0.55f * k, 0.25f * k, 6, rock);
        } else if (G.map == 0 && (i % 3) == 0) {
            box(x, 0.12f, z, 0.09f, 0.12f, 0.09f, k, 0.95f, (i & 2) ? 0.85f : 0.25f, 0.20f);
        } else {
            const float tuft[3] = { 4.0f + themes[G.map].fair[0], themes[G.map].fair[1], themes[G.map].fair[2] };
            tapered_prism(x, z, 0.0f, 0.35f * k, 0.2f * k, 0.0f, 5, tuft);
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
/* point in the club head's frame: x towards the toe, y up the face, z at the target */
static float hd_o[3], hd_x[3], hd_y[3], hd_z[3];
static void hp(float x, float y, float z, float o[3]) {
    for (int m = 0; m < 3; m++) o[m] = hd_o[m] + hd_x[m]*x + hd_y[m]*y + hd_z[m]*z;
}
/* skin between cross sections of `n` points, ends capped */
#define SEC 12
static void loft(float p[][SEC][3], int ns, int n, const float col[3]) {
    float mid[2][3];
    for (int i = 0; i + 1 < ns; i++) {
        float in[3] = { 0, 0, 0 };
        for (int k = 0; k < n; k++)
            for (int m = 0; m < 3; m++) in[m] += (p[i][k][m] + p[i+1][k][m]) / (float)(2 * n);
        for (int k = 0; k < n; k++) {
            int j = (k + 1) % n;
            tri(p[i][k], p[i][j], p[i+1][j], in, 1, col);
            tri(p[i][k], p[i+1][j], p[i+1][k], in, 1, col);
        }
    }
    for (int m = 0; m < 3; m++) mid[0][m] = mid[1][m] = 0;
    for (int k = 0; k < n; k++)
        for (int m = 0; m < 3; m++) { mid[0][m] += p[0][k][m] / (float)n; mid[1][m] += p[ns-1][k][m] / (float)n; }
    for (int k = 0; k < n; k++) {
        tri(mid[0], p[0][k], p[0][(k+1)%n], mid[1], 1, col);
        tri(mid[1], p[ns-1][k], p[ns-1][(k+1)%n], mid[0], 1, col);
    }
}
static void club_head(int club) {
    float p[5][SEC][3];
    const float steel[3] = { 0.72f, 0.74f, 0.78f }, white[3] = { 0.95f, 0.95f, 0.95f };
    if (club == 0) {                                        /* driver: rounded wood */
        const float body[3] = { 0.10f, 0.12f, 0.28f };
        static const float x[5] = { -0.17f, -0.10f, 0.03f, 0.15f, 0.21f };
        static const float r[5] = { 0.35f, 0.82f, 1.0f, 0.80f, 0.35f };
        for (int i = 0; i < 5; i++)
            for (int k = 0; k < SEC; k++) {
                float t = TWO_PI_F * (float)k / (float)SEC, z = cosf_(t) * 0.17f * r[i] - 0.05f;
                hp(x[i], sinf_(t) * 0.095f * r[i], minf(z, 0.07f), p[i][k]);   /* flat face */
            }
        loft(p, 5, SEC, body);
        float f[4][3], in[3];
        hp(-0.09f, -0.06f, 0.074f, f[0]); hp(0.12f, -0.06f, 0.074f, f[1]);
        hp(0.12f, 0.06f, 0.074f, f[2]); hp(-0.09f, 0.06f, 0.074f, f[3]); hp(0, 0, -0.2f, in);
        tri(f[0], f[1], f[2], in, 1, steel); tri(f[0], f[2], f[3], in, 1, steel);
        return;
    }
    if (club == 3) {                                        /* putter: blade and sight line */
        for (int i = 0; i < 2; i++) {
            float x = i ? 0.20f : -0.16f;
            hp(x, -0.045f, 0.05f, p[i][0]); hp(x, 0.045f, 0.05f, p[i][1]);
            hp(x, 0.045f, -0.08f, p[i][2]); hp(x, -0.045f, -0.11f, p[i][3]);
        }
        loft(p, 2, 4, steel);
        float a[3], b[3];
        hp(0.02f, 0.05f, 0.05f, a); hp(0.02f, 0.05f, -0.08f, b); tube(a, b, 0.012f, 0.012f, white);
        return;
    }
    const float wedge[3] = { 0.62f, 0.50f, 0.26f };
    const float *col = club == 2 ? wedge : steel;
    float loftz = club == 2 ? 0.09f : 0.045f;               /* face leans back */
    for (int i = 0; i < 3; i++) {                           /* low heel, tall toe */
        float x = -0.14f + 0.13f * (float)i, top = 0.025f + 0.04f * (float)i + (club == 2 ? 0.02f : 0.0f);
        hp(x, -0.055f, 0.045f, p[i][0]); hp(x, top, 0.045f - loftz, p[i][1]);
        hp(x, top, 0.015f - loftz, p[i][2]); hp(x, -0.055f, -0.045f, p[i][3]);
    }
    loft(p, 3, 4, col);
}
static void club_model(void) {
    float th = -0.14f;                                        /* at address */
    float bx = G.x, bz = G.z;
    if (G.state == ST_POWER) th -= G.power * 2.5f;
    if (G.state == ST_FLY) {
        bx = G.lx; bz = G.lz;
        if (G.swing > 0.0f) th -= G.power * 2.5f * G.swing / 0.18f;
        else if (G.swing > -0.8f) th = minf(-G.swing / 0.25f, 1.0f) * (0.3f + 2.2f * G.power);
        else return;
    }
    float s = sinf_(G.aim), c = cosf_(G.aim), st = sinf_(th), ct = cosf_(th);
    float len = G.club == 0 ? 1.45f : G.club == 3 ? 1.1f : 1.25f;
    float side = 0.6f - 0.6f * maxf(ct, 0.0f);
    float hands[3] = { bx - c * 0.6f, len + 0.10f, bz + s * 0.6f };
    hd_o[0] = bx - c * side + s * st * len; hd_o[1] = hands[1] - ct * len; hd_o[2] = bz + s * side + c * st * len;
    hd_x[0] = c; hd_x[1] = 0; hd_x[2] = -s;
    hd_y[0] = -s * st; hd_y[1] = ct; hd_y[2] = -c * st;
    hd_z[0] = s * ct; hd_z[1] = st; hd_z[2] = c * ct;
    float neck[3], grip[3], cap[3];
    hp(-0.15f, 0.05f, -0.02f, neck);
    for (int m = 0; m < 3; m++) {
        grip[m] = hands[m] + (neck[m] - hands[m]) * 0.26f;
        cap[m] = hands[m] - (neck[m] - hands[m]) * 0.05f;
    }
    const float chrome[3] = { 0.80f, 0.82f, 0.86f }, black[3] = { 0.05f, 0.05f, 0.06f };
    const float band[3] = { 0.80f, 0.10f, 0.08f };
    tube(cap, grip, 0.052f, 0.036f, black);
    tube(grip, neck, 0.022f, 0.016f, chrome);
    float hosel[3];
    for (int m = 0; m < 3; m++) hosel[m] = neck[m] + (hands[m] - neck[m]) * 0.10f;
    tube(hosel, neck, 0.026f, 0.034f, G.club == 0 ? black : chrome);
    tube(cap, hands, 0.056f, 0.054f, band);
    club_head(G.club);
}
static void ball_mesh(float x, float y, float z, float rad) {
    const float col[3] = { 0.98f, rad < 0.1f ? 0.75f : 0.98f, rad < 0.1f ? 0.15f : 0.98f };
    static const int k[6][2] = { {0,0}, {1,0}, {1,1}, {0,0}, {1,1}, {0,1} };
    for (int i = 0; i < 10; i++)                        /* latitude */
        for (int j = 0; j < 16; j++)                    /* longitude */
            for (int v = 0; v < 6; v++) {
                float la = PI_F * ((float)(i + k[v][0]) / 10.0f - 0.5f);
                float lo = TWO_PI_F * (float)(j + k[v][1]) / 16.0f;
                float n[3] = { cosf_(la) * cosf_(lo), sinf_(la), cosf_(la) * sinf_(lo) };
                float p[3] = { x + n[0] * rad, y + n[1] * rad, z + n[2] * rad };
                put_vertex(p, n, col);                   /* smooth normals */
            }
}
/* striped round pole, gold knob and a cloth that flies with the wind */
static void flag_model(const hole_t *h) {
    const float white[3] = { 0.95f, 0.95f, 0.92f }, red[3] = { 0.90f, 0.05f, 0.04f };
    const float gold[3] = { 0.95f, 0.72f, 0.12f };
    for (int i = 0; i < 6; i++) {
        float a[3] = { h->x, 0.55f * i, h->z }, b[3] = { h->x, 0.55f * (i + 1), h->z };
        tube(a, b, 0.035f, 0.035f, (i & 1) ? red : white);
    }
    ball_mesh(h->x, 3.36f, h->z, 0.08f);
    float dx = G.wx, dz = G.wz, w = sqrtf_(dx*dx + dz*dz);
    if (w > 0.05f) { dx /= w; dz /= w; } else { dx = 1; dz = 0; }
    float t = (float)(time_ms() % 62832u) * 0.006f, blow = clampf(w / 1.5f, 0.15f, 1.0f);
    float top[13][3], bot[13][3];
    for (int i = 0; i <= 12; i++) {
        float u = (float)i / 12.0f, wave = sinf_(u * 7.0f - t) * 0.12f * u;
        float x = h->x + dx * u * 1.2f - dz * wave, z = h->z + dz * u * 1.2f + dx * wave;
        float droop = (1.0f - blow) * u * 0.7f;
        top[i][0] = bot[i][0] = x; top[i][2] = bot[i][2] = z;
        top[i][1] = 3.27f - droop - 0.10f * u; bot[i][1] = 2.55f - droop + 0.22f * u;
    }
    const float eye[3] = { cam_x, cam_y, cam_z };
    for (int i = 0; i < 12; i++) {
        tri(top[i], bot[i], bot[i+1], eye, -1, i == 3 || i == 4 ? gold : red);
        tri(top[i], bot[i+1], top[i+1], eye, -1, i == 3 || i == 4 ? gold : red);
    }
}
static uint32_t static_end, cast_end; static int cache_key = -1;
static void build_static(void) {
    const hole_t *h = &course[G.hole];
    nverts = 0;
    const theme_t *th = &themes[G.map];
    ground(-200, 200, -200, 260, -0.06f, 8.0f + th->ground[0], th->ground[1], th->ground[2]);  /* +8: grass */
    for (int i = 0; i < 24; i++) {                                       /* mown stripes */
        float a = (float)i / 24.0f, b = (float)(i + 1) / 24.0f;
        float x = h->x * (a + b) * 0.5f, s = (i & 1) ? 0.07f : 0.0f;
        float r = 8.0f + th->fair[0], g = th->fair[1], bl = th->fair[2];
        ground(x - 6.0f, x, h->z * a, h->z * b, 0.0f, r, g + s, bl);       /* checkered cut */
        ground(x, x + 6.0f, h->z * a, h->z * b, 0.0f, r, g + 0.07f - s, bl);
    }
    ground(-1.5f, 1.5f, -1.5f, 1.5f, 0.015f, 8.0f + th->green[0], th->green[1], th->green[2]);
    for (int d = -1; d <= 1; d += 2) box(1.3f * d, 0.12f, 0.6f, 0.12f, 0.12f, 0.12f, 0, 0.95f, 0.75f, 0.10f);
    disc(h->x, h->z, 7.4f, 0.018f, 8.0f + th->fair[0], th->fair[1], th->fair[2]);                /* fringe */
    disc(h->x, h->z, 6.6f, 0.028f, 8.0f + th->green[0], th->green[1], th->green[2]);                /* green */
    if (h->wr > 0) {
        disc(h->wx, h->wz, h->wr + 0.5f, 0.032f, 0.45f, 0.40f, 0.28f);
        disc(h->wx, h->wz, h->wr, 0.045f, 2.16f, 2.42f, 2.66f);
    }
    disc(h->sx, h->sz, h->sr + 0.3f, 0.050f, 0.55f, 0.43f, 0.24f);
    disc(h->sx, h->sz, h->sr, 0.056f, 0.82f, 0.70f, 0.44f);
    disc(h->x, h->z, 0.50f, 0.065f, 2.92f, 2.92f, 2.88f);               /* cup rim */
    disc(h->x, h->z, 0.41f, 0.070f, 2.03f, 2.03f, 2.02f);               /* cup */
    caster_start = nverts;
    for (int t = 0; t < TREES; t++) {
        float x, z; tree_pos(t, &x, &z);
        pine(x, z, (uint32_t)(t + G.hole * 53 + G.map * 611));
    }
    scenery(h);
    static_end = nverts;
    gfx2d_gpu3d_bo_dirty(&gfx, bos[BO_VERTS], 0, 0, static_end * VTX_STRIDE, 1);
}
static void build_scene(void) {
    const hole_t *h = &course[G.hole];
    static const float cd[3] = { 4.8f, 6.5f, 9.0f }, ch[3] = { 2.8f, CAM_Y, 4.3f };
    int demo = screen == SCR_MAIN || (screen == SCR_SET && set_from == SCR_MAIN);
    if (!demo) view_yaw = G.aim;
    float dist = demo ? view_dist : cd[opt_cam];
    cam_x = G.x - sinf_(view_yaw) * dist;
    cam_z = G.z - cosf_(view_yaw) * dist;
    cam_y = (demo ? view_h : ch[opt_cam]) + G.y * 0.8f;
    int key = G.map * HOLES + G.hole;
    if (key != cache_key) { cache_key = key; build_static(); }
    nverts = static_end;
    flag_model(h);
    if (G.state != ST_HOLED && G.state != ST_DONE) ball_mesh(G.x, G.y + 0.15f, G.z, 0.14f);
    if (G.state == ST_AIM || G.state == ST_POWER || G.state == ST_FLY) club_model();
    if (opt_guide && screen == SCR_PLAY && (G.state == ST_AIM || G.state == ST_POWER)) swing_guide();
    cast_end = nverts;
    sky_and_hills();
}

/* ── input ────────────────────────────────────────────────────────────── */
static uint8_t held[2];
static int space_down;
static void release_all_keys(void) { held[0] = held[1] = 0; space_down = 0; }
static void poll_input(void) {
    KeyboardEventData k;
    int up;
    while (keys && wm_key_ring_pop_ex(keys, &k, &up)) {
        char a = k.ascii;
        if (a >= 'A' && a <= 'Z') a = (char)(a + 32);
        if (k.keycode == KEY_ARROW_LEFT  || a == 'a') held[0] = !up;
        if (k.keycode == KEY_ARROW_RIGHT || a == 'd') held[1] = !up;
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
        if (k.keycode == KEY_SPACE || a == ' ') {
            if (!up && !space_down && !dragging) press_action();
            space_down = !up;
        }
        if (up) continue;
        if (k.keycode == KEY_ESCAPE) open_pause();
        if (k.keycode == KEY_ENTER && G.state == ST_DONE) new_round();
        if (G.state == ST_AIM) {
            if (k.keycode == KEY_ARROW_UP   || a == 'w') G.club = (G.club + 3) % 4;
            if (k.keycode == KEY_ARROW_DOWN || a == 's') G.club = (G.club + 1) % 4;
        }
    }
}
/* ── main ─────────────────────────────────────────────────────────────── */
int md_main(long argc, char **argv) {
    (void)argc; (void)argv;

    gfx2d_info_t info;
    gfx2d_gpu3d_caps_t caps;

    if (gfx2d_open(&gfx) != 0) {
        printf("golf3d: cannot open the display device\n");
        return 1;
    }
    int rc = gfx2d_get_info(&gfx, &info);
    if (rc) return fail("cannot query the display", rc);
    if (!(info.caps & GPU_CAP_3D)) return (gpu3d_popup_report(&gfx, "Golf 3D", "display has no 3D pipeline", 0), fail("display has no 3D pipeline", 0));
    rc = gfx2d_gpu3d_get_caps(&gfx, &caps);
    if (rc) return (gpu3d_popup_report(&gfx, "Golf 3D", "no 3D backend", 0), fail("no 3D backend", rc));
    if (!(caps.flags & GPU3D_CAPF_PROGRAMMABLE) || !(caps.flags & GPU3D_CAPF_DEPTH))
        return (gpu3d_popup_report(&gfx, "Golf 3D", "backend lacks shaders or depth", 0), fail("backend lacks shaders or depth", 0));

    /* the render target is exactly the window's content area */
    uint32_t w = WIN_W, h = WIN_H;
    if (w > caps.max_texture_dim) w = caps.max_texture_dim;
    if (h > caps.max_texture_dim) h = caps.max_texture_dim;

    rc = gfx2d_gpu3d_shader_create(&gfx, GPU3D_STAGE_VERTEX, racer_vs_umcs,
                                   sizeof(racer_vs_umcs), &shaders[SH_VS]);
    if (rc) return (gpu3d_popup_report(&gfx, "Golf 3D", "vertex shader rejected", 0), fail("vertex shader rejected", rc));
    rc = gfx2d_gpu3d_shader_create(&gfx, GPU3D_STAGE_FRAGMENT, golf_light_fs_umcs,
                                   sizeof(golf_light_fs_umcs), &shaders[SH_FS]);
    if (rc) return (gpu3d_popup_report(&gfx, "Golf 3D", "fragment shader rejected", 0), fail("fragment shader rejected", rc));
    rc = gfx2d_gpu3d_shader_create(&gfx, GPU3D_STAGE_VERTEX, hud_vs_umcs,
                                   sizeof(hud_vs_umcs), &shaders[SH_HUD_VS]);
    if (rc) return (gpu3d_popup_report(&gfx, "Golf 3D", "hud vertex shader rejected", 0), fail("hud vertex shader rejected", rc));
    rc = gfx2d_gpu3d_shader_create(&gfx, GPU3D_STAGE_FRAGMENT, hud_fs_umcs,
                                   sizeof(hud_fs_umcs), &shaders[SH_HUD_FS]);
    if (rc) return (gpu3d_popup_report(&gfx, "Golf 3D", "hud fragment shader rejected", 0), fail("hud fragment shader rejected", rc));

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

    void *clouds = NULL;
    uint32_t cloud_pitch = 0;
    td.width = td.height = CLOUD_DIM;
    rc = gfx2d_gpu3d_bo_create(&gfx, &td, &bos[BO_CLOUDS], NULL);
    if (rc) return fail("cloud texture", rc);
    rc = gfx2d_gpu3d_bo_map(&gfx, bos[BO_CLOUDS], &clouds, NULL, &cloud_pitch);
    if (rc || !clouds) return fail("cloud texture map", rc);
    make_clouds((uint32_t *)clouds, cloud_pitch);
    gfx2d_gpu3d_bo_dirty(&gfx, bos[BO_CLOUDS], 0, 0, CLOUD_DIM, CLOUD_DIM);

    static const struct { int sh, stage; const uint8_t *code; uint32_t len; } extra[3] = {
        { SH_SVS, GPU3D_STAGE_VERTEX, racer_shadow_vs_umcs, sizeof(racer_shadow_vs_umcs) },
        { SH_SFS, GPU3D_STAGE_FRAGMENT, racer_shadow_fs_umcs, sizeof(racer_shadow_fs_umcs) },
        { SH_FXAA, GPU3D_STAGE_FRAGMENT, racer_fxaa_fs_umcs, sizeof(racer_fxaa_fs_umcs) } };
    for (int i = 0; i < 3; i++) {
        rc = gfx2d_gpu3d_shader_create(&gfx, extra[i].stage, extra[i].code, extra[i].len, &shaders[extra[i].sh]);
        if (rc) return (gpu3d_popup_report(&gfx, "Golf 3D", "shader rejected", 0), fail("shader rejected", rc));
    }
    void *surf = NULL, *fsq = NULL;
    uint32_t surf_pitch = 0;
    rc = gfx2d_gpu3d_bo_create(&gfx, &td, &bos[BO_SURFACE], NULL);
    if (!rc) rc = gfx2d_gpu3d_bo_map(&gfx, bos[BO_SURFACE], &surf, NULL, &surf_pitch);
    if (rc || !surf) return fail("surface texture", rc);
    make_surface((uint32_t *)surf, surf_pitch);
    gfx2d_gpu3d_bo_dirty(&gfx, bos[BO_SURFACE], 0, 0, CLOUD_DIM, CLOUD_DIM);
    rc = make_image(SHADOW_DIM, SHADOW_DIM, GPU3D_FMT_B8G8R8A8_UNORM, GPU3D_BO_SAMPLED | GPU3D_BO_RENDER_TARGET, &bos[BO_SHADOW]);
    if (!rc) rc = make_image(SHADOW_DIM, SHADOW_DIM, GPU3D_FMT_D32_FLOAT, GPU3D_BO_DEPTH_STENCIL, &bos[BO_SHADOW_Z]);
    if (!rc) rc = make_image(w, h, GPU3D_FMT_B8G8R8A8_UNORM, GPU3D_BO_SAMPLED | GPU3D_BO_RENDER_TARGET, &bos[BO_SCENE]);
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
    strcpy(req.title, "Golf3D");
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
        printf("golf3d: surface sharing unavailable, copying frames\n");
    }

    /* projection constants: 60 degree vertical field of view */
    float focal  = 1.0f / tanf_(PI_F / 6.0f);
    float aspect = (float)w / (float)h;
    float *consts = (float *)cb;

    rng_state ^= (uint32_t)time_ms() * 2654435761u;
    if (!rng_state) rng_state = 1;
    new_round();

    printf("golf3d: right-drag aim, wheel club, left-drag down and release to swing\n");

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
                if (dragging) { dragging = 0; G.state = ST_AIM; }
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

        if (screen == SCR_MAIN || (screen == SCR_SET && set_from == SCR_MAIN)) { view_yaw += dt * 0.25f; demo_step(dt); }
        else if (screen == SCR_PLAY) game_step(dt, held[0], held[1]);
        if (screen != SCR_PLAY) {
            int sig = screen + 4 * (menu_item + 8 * (G.map + 3 * (wind_off + 2 * (opt_guide + 2 * (opt_cam + 3 *
                      (opt_swing + 3 * (opt_shadow + 2 * (opt_fps + 2 * (started + 2 * set_from)))))))));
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
        build_scene();

        /* camera follows the player sideways, a little less than 1:1 */
        memset(consts, 0, SCENE_CB);
        consts[0] = cam_x; consts[1] = cam_y; consts[2] = cam_z;
        consts[4] = sinf_(view_yaw); consts[5] = cosf_(view_yaw); consts[6] = 1.0f; consts[7] = 2.0f;
        consts[8] = cosf_(CAM_PITCH); consts[9] = sinf_(CAM_PITCH);
        consts[10] = focal / aspect; consts[11] = focal;
        consts[12] = Z_NEAR; consts[13] = Z_FAR; consts[14] = opt_shadow ? 1.0f : 0.0f; consts[15] = 1.0f;
        sun_uniforms(&consts[16], G.x + consts[4] * 18.0f, G.z + consts[5] * 18.0f);
        for (int i = 0; i < 8; i++) consts[28 + i * 4] = consts[29 + i * 4] = 100000.0f;

        stream[draw_count_slot] = nverts;
        stream[hud_slot] = screen != SCR_PLAY ? 0 : 36;
        stream[menu_slot] = screen != SCR_PLAY ? 6 : 0;
        stream[shadow_slot] = cast_end - caster_start;
        stream[shadow_slot + 1] = caster_start;
        gfx2d_gpu3d_bo_dirty(&gfx, bos[BO_VERTS], static_end * VTX_STRIDE, 0, nverts * VTX_STRIDE, 1);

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
                printf("golf3d: %u fps | ms/s: build=%u submit=%u damage=%u gpu=%u copy=%u\n",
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