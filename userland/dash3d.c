/*
 * dash3d - a small 3D dodge-and-collect game for ModuOS.
 *
 * Steer the cyan ship along the road, jump over low orange blocks, dodge the
 * tall red walls and grab the spinning gold coins. The road speeds up the
 * longer you survive. The ship and coin are Blender models baked into
 * dash3d_models.h; the environment and hazards use procedural geometry.
 *
 *   A / D or Left / Right   steer
 *   Space or W / Up         jump
 *   Enter                   restart after a crash
 *   Esc                     quit (closing the window works too)
 *
 * dash3d is an mdw client: it opens a fixed-size window (WIN_W x WIN_H) and
 * gets keys from that window's key ring, so it only sees input while focused.
 * It asks mdw for key releases too (WM_FLAG_KEY_RELEASES), so a key is held
 * exactly while it is down; all keys are let go when the window loses focus.
 *
 * Rendering uses only the generic MVC3 GPU3D calls (gfx2d_gpu3d_*), like
 * shsphere. When the compositor accepts it, the render target BO is exported
 * and bound to the window with WM_CMD_SET_SURFACE so mdw samples the GPU
 * surface directly with no readback. Otherwise the target is CPU-mapped and
 * double-buffered: the finished previous frame is copied into the window
 * pixel buffer for WM_CMD_DAMAGE while the GPU renders the next one. The CPU
 * places every object in world space into one dynamic vertex buffer per
 * frame; the MDSL vertex shader only applies
 * the camera and the fragment shader handles the sky, lighting, and fog
 * (shaders/dash3d/*.mdsl). The score line is FNT text in a texture, drawn as
 * a quad on top, as in shsphere.
 */
#include "libc/libc.h"
#include "gfx2d.h"
#include "gpu3d_popup.h"
#include "lib_fnt.h"
#include "dash3d_shaders.h"
#include "dash3d_models.h"
#include "wm_protocol.h"
#include "../include/moduos/kernel/events/events.h"

/* 1: this file pulls in lib_gfx2d.c and lib_fnt.c itself, so the game links
 *    with the default build.sh rule (no per-app entry needed).
 * 0: link lib_gfx2d.o / lib_fnt.o from build.sh (the way shsphere does). */
#ifndef DASH3D_UNITY
#define DASH3D_UNITY 1
#endif
#if DASH3D_UNITY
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
#define Z_FAR         80.0f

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
#define DASH3D_PROFILE 1
#endif

#define MAX_OBST      24
#define MAX_COINS     16
#define MAX_VERTS     16384u    /* includes the procedural scenery and sky */

/* The Blender models (dash3d_models.h) are stored at their original size. */
#define PLAYER_MODEL_SCALE  0.50f   /* ship is 1.64 wide in Blender -> 0.82 here */
#define PLAYER_MODEL_YAW    PI_F    /* 0.0f makes the ship face the camera       */
#define COIN_MODEL_SCALE    0.28f   /* disc radius 1.08 -> 0.30 here             */
#define FPS_EVERY_MS  250u
#define HUD_MARGIN    8u
#define HUD_MAX       "SCORE 000000   BEST 000000   FPS 0000   GAME OVER - ENTER RESTART"

#define PI_F          3.14159265f
#define TWO_PI_F      6.28318531f

/* indices into the submit's bo / shader lists */
enum { BO_COLOR, BO_DEPTH, BO_VERTS, BO_CONSTS, BO_HUD, BO_HUD_VERTS, BO_COUNT };
enum { SH_VS, SH_FS, SH_HUD_VS, SH_HUD_FS, SH_COUNT };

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
static uint32_t stream[192];
static uint32_t stream_len;
static uint32_t draw_count_slot;      /* index of the world DRAW's vertex count */

static vtx_t   *vbuf;                 /* mapped dynamic vertex buffer */
static uint32_t nverts;

static fnt_font_t *font;
static uint32_t   *hud_px;
static uint32_t    hud_w, hud_h, hud_pitch;

static uint32_t rng_state = 0x1234ABCDu;

/* ── small helpers ────────────────────────────────────────────────────── */
static uint32_t fbits(float f) {
    union { float f; uint32_t u; } x;
    x.f = f;
    return x.u;
}
static void emit(uint32_t w) { stream[stream_len++] = w; }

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

/* Copies a baked triangle-list model into the vertex buffer: scaled, turned by
 * `ang` radians around Y (same convention as box()) and moved to (cx,cy,cz). */
static void model(const d3m_vert_t *m, uint32_t count,
                  float cx, float cy, float cz, float scale, float ang,
                  float r, float g, float b) {
    if (nverts + count > MAX_VERTS) return;
    const float col[3] = { r, g, b };
    float s = sinf_(ang), c = cosf_(ang);
    for (uint32_t i = 0; i < count; i++) {
        const float *l = m[i].p, *ln = m[i].n;
        float p[3] = { cx + (l[0] * c + l[2] * s) * scale,
                       cy + l[1] * scale,
                       cz + (-l[0] * s + l[2] * c) * scale };
        float n[3] = { ln[0] * c + ln[2] * s, ln[1], -ln[0] * s + ln[2] * c };
        put_vertex(p, n, col);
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

static void road_pylon(float x, float z, float h) {
    const float shaft[3] = { 0.34f, 0.20f, 0.59f };
    const float cap[3] = { 0.24f, 0.78f, 0.92f };
    box(x, 0.12f, z, 0.58f, 0.12f, 0.58f, 0.0f, 0.12f, 0.14f, 0.24f);
    tapered_prism(x, z, 0.24f, h - 0.25f, 0.38f, 0.22f, 8, shaft);
    box(x, h - 0.34f, z, 0.28f, 0.07f, 0.28f, 0.0f, 0.80f, 0.40f, 0.89f);
    tapered_prism(x, z, h - 0.25f, h + 0.20f, 0.26f, 0.0f, 8, cap);
}

static void pine_tree(float x, float z, float scale) {
    const float trunk[3] = { 0.27f, 0.17f, 0.11f };
    const float lower[3] = { 0.10f, 0.36f, 0.25f };
    const float middle[3] = { 0.12f, 0.43f, 0.29f };
    const float upper[3] = { 0.18f, 0.51f, 0.34f };
    tapered_prism(x, z, 0.0f, 1.25f * scale, 0.15f * scale,
                  0.10f * scale, 6, trunk);
    tapered_prism(x, z, 0.70f * scale, 2.15f * scale, 0.88f * scale,
                  0.0f, 7, lower);
    tapered_prism(x, z, 1.45f * scale, 2.85f * scale, 0.68f * scale,
                  0.0f, 7, middle);
    tapered_prism(x, z, 2.20f * scale, 3.55f * scale, 0.48f * scale,
                  0.0f, 7, upper);
}

/* ── game state ───────────────────────────────────────────────────────── */
typedef struct {
    float px, vx, py, vy;       /* player lateral position and height */
    float dist;                 /* distance travelled (world units)   */
    float speed;
    float since_spawn;
    int   coins;
    int   best;
    int   over;
    obst_t obst[MAX_OBST];
    coin_t coin[MAX_COINS];
} game_t;

static game_t G;

static float scene_noise(uint32_t x) {
    x ^= x >> 16;
    x *= 0x7feb352du;
    x ^= x >> 15;
    x *= 0x846ca68bu;
    x ^= x >> 16;
    return (float)(x & 0xFFFFu) / 65535.0f;
}

static void sky_background(const game_t *g) {
    const float half_w = 140.0f, half_h = 100.0f, depth = 78.0f;
    const float cp = cosf_(CAM_PITCH), sp = sinf_(CAM_PITCH);
    const float cx = g->px * 0.55f;
    /* The scene scrolls locally; only cloud phase follows total distance. */
    const float cz = CAM_Z;
    const float wind = fmodf_(g->dist * 0.0015f, 128.0f);
    static const float corners[6][2] = {
        { -1.0f, -1.0f }, { 1.0f, -1.0f }, { 1.0f, 1.0f },
        { -1.0f, -1.0f }, { 1.0f, 1.0f }, { -1.0f, 1.0f }
    };
    const float col[3] = { 6.0f, wind, 0.0f };

    for (int i = 0; i < 6; i++) {
        float vx = corners[i][0] * half_w;
        float vy = corners[i][1] * half_h;
        float d[3] = { vx, vy * cp - depth * sp, vy * sp + depth * cp };
        float p[3] = { cx + d[0], CAM_Y + d[1], cz + d[2] };
        put_vertex(p, d, col);
    }
}

static void mountain_range(const game_t *g, int side, float depth,
                           float span, float base_y, float height,
                           uint32_t seed, const float color[3]) {
    const int points = 14;
    const float camera_x = g->px * 0.55f;
    const float front_z = CAM_Z + depth;
    const float n[3] = { 0.0f, 0.30f, -0.95f };

    for (int i = 0; i < points - 1; i++) {
        float t0 = (float)i / (float)(points - 1);
        float t1 = (float)(i + 1) / (float)(points - 1);
        float x0 = camera_x + (float)side * (42.0f + span * t0);
        float x1 = camera_x + (float)side * (42.0f + span * t1);
        float j0 = scene_noise(seed + (uint32_t)i * 17u);
        float j1 = scene_noise(seed + (uint32_t)(i + 1) * 17u);
        float y0 = base_y + 3.0f + j0 * height;
        float y1 = base_y + 3.0f + j1 * height;
        float z0 = front_z + (j0 - 0.5f) * 3.0f;
        float z1 = front_z + (j1 - 0.5f) * 3.0f;
        float foot0[3] = { x0, base_y - 18.0f, z0 };
        float foot1[3] = { x1, base_y - 18.0f, z1 };
        float peak0[3] = { x0, y0, z0 - 2.0f };
        float peak1[3] = { x1, y1, z1 - 2.0f };
        float shade0[3] = { color[0] * (0.80f + j0 * 0.28f),
                            color[1] * (0.80f + j0 * 0.28f),
                            color[2] * (0.80f + j0 * 0.28f) };
        float shade1[3] = { color[0] * (0.80f + j1 * 0.28f),
                            color[1] * (0.80f + j1 * 0.28f),
                            color[2] * (0.80f + j1 * 0.28f) };
        put_vertex(foot0, n, shade0); put_vertex(foot1, n, shade1);
        put_vertex(peak1, n, shade1);
        put_vertex(foot0, n, shade0); put_vertex(peak1, n, shade1);
        put_vertex(peak0, n, shade0);
    }
}

static void warning_stripe(float x, float y0, float y1, float z,
                           float width, float slant, const float color[3]) {
    const float n[3] = { 0.0f, 0.0f, -1.0f };
    float a[3] = { x, y0, z };
    float b[3] = { x + width, y0, z };
    float c[3] = { x + width + slant, y1, z };
    float d[3] = { x + slant, y1, z };
    put_vertex(a, n, color); put_vertex(b, n, color); put_vertex(c, n, color);
    put_vertex(a, n, color); put_vertex(c, n, color); put_vertex(d, n, color);
}

static void obstacle_model(const obst_t *o) {
    float full_h = 2.0f * o->hh;
    float zfront = o->z - o->hd - 0.012f;
    const float dark[3] = { 0.12f, 0.13f, 0.18f };
    const float stripe_a[3] = { 0.96f, 0.78f, 0.22f };
    const float stripe_b[3] = { 0.18f, 0.17f, 0.19f };
    float body_r = o->tall ? 0.78f : 0.96f;
    float body_g = o->tall ? 0.12f : 0.40f;
    float body_b = o->tall ? 0.18f : 0.07f;
    float stripe_width = maxf(0.12f, minf(0.20f, o->hw * 0.22f));
    float slant = minf(0.28f, full_h * 0.16f);
    float y0 = minf(0.20f, full_h * 0.20f);
    float y1 = full_h - y0;
    float available = maxf(0.0f, 2.0f * o->hw - stripe_width - slant - 0.18f);

    box(o->x, 0.10f, o->z, o->hw + 0.03f, 0.10f, o->hd + 0.025f,
        0.0f, dark[0], dark[1], dark[2]);
    box(o->x, o->hh, o->z, o->hw, o->hh, o->hd,
        0.0f, body_r, body_g, body_b);
    box(o->x, full_h - 0.07f, o->z, o->hw * 0.88f, 0.07f,
        o->hd * 0.90f, 0.0f, body_r * 0.78f, body_g * 0.78f, body_b * 0.78f);

    for (int i = 0; i < 3; i++) {
        float x = o->x - o->hw + 0.09f + available * (float)i * 0.5f;
        warning_stripe(x, y0, y1, zfront, stripe_width, slant,
                       (i & 1) ? stripe_b : stripe_a);
    }
}

static int score_of(const game_t *g) { return (int)(g->dist * 0.1f) + g->coins * COIN_SCORE; }

static void game_reset(game_t *g) {
    int best = g->best;
    memset(g, 0, sizeof(*g));
    g->best = best;
    g->speed = START_SPEED;
}

static void spawn_obst(game_t *g, float x, float hw, int tall) {
    for (int i = 0; i < MAX_OBST; i++) {
        if (g->obst[i].on) continue;
        obst_t *o = &g->obst[i];
        o->on = 1;
        o->x = x;
        o->z = SPAWN_Z;
        o->hw = hw;
        o->hd = 0.5f;
        o->tall = tall;
        o->hh = tall ? 1.8f : rndf(0.40f, 0.65f);
        return;
    }
}

static void spawn_coins(game_t *g) {
    float x = rndf(-3.4f, 3.4f);
    float z = SPAWN_Z + 3.0f;
    for (int k = 0; k < 3; k++) {
        for (int i = 0; i < MAX_COINS; i++) {
            if (g->coin[i].on) continue;
            g->coin[i].on = 1;
            g->coin[i].x = x;
            g->coin[i].z = z + (float)k * 1.6f;
            g->coin[i].spin = rndf(0.0f, TWO_PI_F);
            break;
        }
    }
}

/* One row of obstacles, then a line of coins behind it. */
static void spawn_row(game_t *g) {
    int tall_chance = (int)clampf(g->dist / 120.0f, 0.0f, 55.0f);   /* percent */
    int two = (int)(rnd() % 100u) < (int)clampf(g->dist / 90.0f, 8.0f, 60.0f);

    if (two) {
        /* one on each side, always leaving a gap wide enough to steer through */
        spawn_obst(g, rndf(-3.4f, -1.6f), rndf(0.6f, 0.8f), (int)(rnd() % 100u) < tall_chance);
        spawn_obst(g, rndf(1.6f, 3.4f),  rndf(0.6f, 0.8f), (int)(rnd() % 100u) < tall_chance);
    } else {
        spawn_obst(g, rndf(-3.6f, 3.6f), rndf(0.6f, 1.1f), (int)(rnd() % 100u) < tall_chance);
    }
    if (rnd() % 100u < 70u) spawn_coins(g);
}

static void game_step(game_t *g, float dt, int left, int right, int jump) {
    if (g->over) return;

    /* steering: accelerate toward the target velocity for a bit of weight */
    float target = ((right ? 1.0f : 0.0f) - (left ? 1.0f : 0.0f)) * MOVE_SPEED;
    float k = clampf(dt * 14.0f, 0.0f, 1.0f);
    g->vx += (target - g->vx) * k;
    g->px = clampf(g->px + g->vx * dt, -(ROAD_HALF - PLAYER_HALF), ROAD_HALF - PLAYER_HALF);

    if (jump && g->py <= 0.0f && g->vy == 0.0f) g->vy = JUMP_SPEED;
    g->vy -= GRAVITY * dt;
    g->py += g->vy * dt;
    if (g->py <= 0.0f) { g->py = 0.0f; g->vy = 0.0f; }

    g->speed = clampf(START_SPEED + g->dist * 0.004f, START_SPEED, MAX_SPEED);
    float adv = g->speed * dt;
    g->dist += adv;

    g->since_spawn += adv;
    float gap = clampf(16.0f - g->dist / 220.0f, 8.0f, 16.0f);
    if (g->since_spawn >= gap) {
        g->since_spawn -= gap;
        spawn_row(g);
    }

    float pylo = g->py, pyhi = g->py + 2.0f * PLAYER_HALF;

    for (int i = 0; i < MAX_OBST; i++) {
        obst_t *o = &g->obst[i];
        if (!o->on) continue;
        float z_old = o->z;
        o->z -= adv;
        if (o->z < DESPAWN_Z) { o->on = 0; continue; }

        /* swept in z so a long frame cannot tunnel through a block */
        float zlo = minf(z_old, o->z) - o->hd - PLAYER_HALF;
        float zhi = maxf(z_old, o->z) + o->hd + PLAYER_HALF;
        if (zlo <= 0.0f && zhi >= 0.0f &&
            absf(o->x - g->px) < o->hw + PLAYER_HALF &&
            pylo < 2.0f * o->hh && pyhi > 0.0f) {
            g->over = 1;
            int sc = score_of(g);
            if (sc > g->best) g->best = sc;
        }
    }

    for (int i = 0; i < MAX_COINS; i++) {
        coin_t *c = &g->coin[i];
        if (!c->on) continue;
        c->z -= adv;
        c->spin += dt * 4.0f;
        if (c->z < DESPAWN_Z) { c->on = 0; continue; }
        if (absf(c->z) < 0.8f && absf(c->x - g->px) < 0.7f &&
            pylo < 1.25f && pyhi > 0.55f) {
            c->on = 0;
            g->coins++;
        }
    }
}

/* Builds the whole scene for this frame into the dynamic vertex buffer. */
static void build_scene(const game_t *g) {
    nverts = 0;

    sky_background(g);
    const float far_mountains[3] = { 0.24f, 0.34f, 0.49f };
    const float near_mountains[3] = { 0.22f, 0.36f, 0.31f };
    for (int side = -1; side <= 1; side += 2) {
        mountain_range(g, side, 68.0f, 78.0f, -2.0f, 27.0f,
                       (uint32_t)(side + 2) * 101u, far_mountains);
        mountain_range(g, side, 56.0f, 60.0f, -12.0f, 15.0f,
                       (uint32_t)(side + 5) * 211u, near_mountains);
    }

    /* road and verges, in alternating strips that scroll with distance */
    float off = fmodf_(g->dist, 8.0f);
    for (int k = -3; k < 21; k++) {
        float z0 = (float)k * 4.0f - off, z1 = z0 + 4.0f;
        int a = (k & 1);
        ground(-ROAD_HALF, ROAD_HALF, z0, z1, 0.0f,
               a ? 0.16f : 0.21f, a ? 0.17f : 0.22f, a ? 0.21f : 0.27f);
        ground(-40.0f, -ROAD_HALF, z0, z1, 0.0f,
               a ? 0.04f : 0.06f, a ? 0.11f : 0.15f, a ? 0.09f : 0.12f);
        ground(ROAD_HALF, 40.0f, z0, z1, 0.0f,
               a ? 0.04f : 0.06f, a ? 0.11f : 0.15f, a ? 0.09f : 0.12f);
        ground(-ROAD_HALF + 0.15f, -ROAD_HALF + 0.27f, z0, z1, 0.025f,
               0.78f, 0.77f, 0.67f);
        ground(ROAD_HALF - 0.27f, ROAD_HALF - 0.15f, z0, z1, 0.025f,
               0.78f, 0.77f, 0.67f);
        if ((k & 1) == 0)
            ground(-0.07f, 0.07f, z0 + 0.8f, z1 - 0.8f, 0.026f,
                   0.82f, 0.80f, 0.70f);
    }

    /* glowing rails and scenery pylons on both sides */
    box(-ROAD_HALF - 0.15f, 0.15f, 35.0f, 0.15f, 0.15f, 45.0f, 0.0f, 0.15f, 0.45f, 0.95f);
    box( ROAD_HALF + 0.15f, 0.15f, 35.0f, 0.15f, 0.15f, 45.0f, 0.0f, 0.15f, 0.45f, 0.95f);
    for (int k = -1; k < 8; k++) {
        float z = (float)k * 12.0f - fmodf_(g->dist, 12.0f);
        box(-ROAD_HALF - 0.15f, 0.42f, z, 0.10f, 0.42f, 0.10f,
            0.0f, 0.12f, 0.28f, 0.52f);
        box( ROAD_HALF + 0.15f, 0.42f, z, 0.10f, 0.42f, 0.10f,
            0.0f, 0.12f, 0.28f, 0.52f);
    }

    float poff = fmodf_(g->dist, 12.0f);
    for (int k = -1; k < 8; k++) {
        float z = (float)k * 12.0f - poff;
        float h = 1.2f + (float)(((k + (int)(g->dist / 12.0f)) & 3)) * 0.7f;
        road_pylon(-8.0f, z, h);
        road_pylon( 8.0f, z, h);
    }

    float tree_off = fmodf_(g->dist, 24.0f);
    for (int k = -1; k < 4; k++) {
        float z = (float)k * 24.0f - tree_off;
        float scale = 0.95f + 0.18f * scene_noise((uint32_t)(k + 4) * 71u);
        pine_tree(-17.0f - (float)(k & 1) * 6.0f, z, scale);
        pine_tree( 17.0f + (float)(k & 1) * 6.0f, z + 12.0f, scale);
    }

    /* obstacles */
    for (int i = 0; i < MAX_OBST; i++) {
        const obst_t *o = &g->obst[i];
        if (!o->on) continue;
        obstacle_model(o);
    }

    /* coins */
    for (int i = 0; i < MAX_COINS; i++) {
        const coin_t *c = &g->coin[i];
        if (!c->on) continue;
        model(d3m_coin, D3M_COIN_VERTS, c->x, 0.9f, c->z, COIN_MODEL_SCALE, c->spin,
              1.0f, 0.82f, 0.10f);
    }

    /* the player, with a squash-free blob shadow on the road */
    float sh = 1.0f / (1.0f + g->py * 1.5f);
    ground(g->px - 0.45f * sh, g->px + 0.45f * sh, -0.45f * sh, 0.45f * sh, 0.02f,
           0.05f, 0.05f, 0.07f);
    if (g->over) model(d3m_player, D3M_PLAYER_VERTS, g->px, g->py, 0.0f, PLAYER_MODEL_SCALE,
                       PLAYER_MODEL_YAW + 0.6f, 0.95f, 0.25f, 0.25f);
    else         model(d3m_player, D3M_PLAYER_VERTS, g->px, g->py, 0.0f, PLAYER_MODEL_SCALE,
                       PLAYER_MODEL_YAW + g->vx * -0.05f, 0.20f, 0.85f, 1.00f);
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

/* White text on an opaque dark box. */
static void draw_hud(const char *text) {
    for (uint32_t y = 0; y < hud_h; y++) {
        uint32_t *row = (uint32_t *)((uint8_t *)hud_px + (size_t)y * hud_pitch);
        for (uint32_t x = 0; x < hud_w; x++) row[x] = 0xFF101018u;
    }
    uint32_t pen = 0;
    for (; *text; text++) {
        fnt_glyph_t *gl = fnt_get_glyph(font, (uint32_t)(unsigned char)*text);
        if (!gl) continue;
        for (uint32_t y = 0; y < gl->bitmap_height && y < hud_h; y++) {
            uint32_t *row = (uint32_t *)((uint8_t *)hud_px + (size_t)y * hud_pitch);
            for (uint32_t x = 0; x < gl->bitmap_width && pen + x < hud_w; x++)
                if (fnt_get_pixel(gl, (int)x, (int)y)) row[pen + x] = 0xFFFFFFFFu;
        }
        pen += gl->width;
    }
}

/* (x, y, u, v) quad, top-left corner of the render target, clip space */
static void build_hud_quad(float *out, uint32_t w, uint32_t h) {
    static const float corner[6][2] = {
        {0, 0}, {1, 0}, {1, 1}, {0, 0}, {1, 1}, {0, 1}
    };
    for (uint32_t k = 0; k < 6; k++) {
        float px = (float)HUD_MARGIN + corner[k][0] * (float)hud_w;
        float py = (float)HUD_MARGIN + corner[k][1] * (float)hud_h;
        *out++ = px / (float)w * 2.0f - 1.0f;
        *out++ = 1.0f - py / (float)h * 2.0f;
        *out++ = corner[k][0];
        *out++ = corner[k][1];
    }
}

/* The command stream is fixed apart from the world's vertex count, which
 * is patched into stream[draw_count_slot] every frame. */
static void build_stream(uint32_t w, uint32_t h) {
    stream_len = 0;

    emit(GPU3D_CMD_HDR(GPU3D_OP_SET_RENDER_TARGETS, 7));
    emit(1);
    emit(BO_COLOR); emit(GPU3D_NO_BO); emit(GPU3D_NO_BO); emit(GPU3D_NO_BO);
    emit(BO_DEPTH);

    emit(GPU3D_CMD_HDR(GPU3D_OP_SET_VIEWPORT, 7));
    emit(fbits(0.0f)); emit(fbits(0.0f));
    emit(fbits((float)w)); emit(fbits((float)h));
    emit(fbits(0.0f)); emit(fbits(1.0f));

    emit(GPU3D_CMD_HDR(GPU3D_OP_SET_RASTER, 5));
    emit(GPU3D_CULL_NONE); emit(0); emit(0); emit(0);

    emit(GPU3D_CMD_HDR(GPU3D_OP_SET_BLEND, 9));
    emit(0);
    emit(GPU3D_BLEND_ONE); emit(GPU3D_BLEND_ZERO); emit(GPU3D_BLEND_OP_ADD);
    emit(GPU3D_BLEND_ONE); emit(GPU3D_BLEND_ZERO); emit(GPU3D_BLEND_OP_ADD);
    emit(0xF);

    emit(GPU3D_CMD_HDR(GPU3D_OP_SET_DEPTH_STENCIL, 5));
    emit(1); emit(1); emit(GPU3D_CMP_LESS); emit(0);

    emit(GPU3D_CMD_HDR(GPU3D_OP_CLEAR, 8));
    emit(GPU3D_CLEAR_COLOR | GPU3D_CLEAR_DEPTH);
    emit(fbits(0.02f)); emit(fbits(0.02f)); emit(fbits(0.06f)); emit(fbits(1.0f));
    emit(fbits(1.0f)); emit(0);

    /* world: pos (loc 0), normal (loc 1), colour (loc 2) in one buffer */
    emit(GPU3D_CMD_HDR(GPU3D_OP_SET_VERTEX_LAYOUT, 14));
    emit(3);
    emit(0); emit(0);                      emit(GPU3D_FMT_R32G32B32_FLOAT); emit(0);
    emit(0); emit(3u * sizeof(float));     emit(GPU3D_FMT_R32G32B32_FLOAT); emit(1);
    emit(0); emit(6u * sizeof(float));     emit(GPU3D_FMT_R32G32B32_FLOAT); emit(2);

    emit(GPU3D_CMD_HDR(GPU3D_OP_SET_VERTEX_BUFFER, 5));
    emit(0); emit(BO_VERTS); emit(0); emit(VTX_STRIDE);

    emit(GPU3D_CMD_HDR(GPU3D_OP_SET_CONSTANT_BUFFER, 6));
    emit(GPU3D_STAGE_VERTEX); emit(0); emit(BO_CONSTS); emit(0);
    emit(12u * sizeof(float));

    emit(GPU3D_CMD_HDR(GPU3D_OP_BIND_SHADER, 3));
    emit(GPU3D_STAGE_VERTEX); emit(SH_VS);
    emit(GPU3D_CMD_HDR(GPU3D_OP_BIND_SHADER, 3));
    emit(GPU3D_STAGE_FRAGMENT); emit(SH_FS);

    emit(GPU3D_CMD_HDR(GPU3D_OP_DRAW, 4));
    emit(GPU3D_TOPO_TRIANGLE_LIST);
    draw_count_slot = stream_len;
    emit(0);                               /* vertex count, patched per frame */
    emit(0);

    /* score line on top: no depth test, its own layout and shaders */
    emit(GPU3D_CMD_HDR(GPU3D_OP_SET_DEPTH_STENCIL, 5));
    emit(0); emit(0); emit(GPU3D_CMP_ALWAYS); emit(0);

    emit(GPU3D_CMD_HDR(GPU3D_OP_SET_SAMPLER, 6));
    emit(0);
    emit(GPU3D_FILTER_NEAREST); emit(GPU3D_FILTER_NEAREST);
    emit(GPU3D_WRAP_CLAMP); emit(GPU3D_WRAP_CLAMP);

    emit(GPU3D_CMD_HDR(GPU3D_OP_SET_TEXTURE, 4));
    emit(GPU3D_STAGE_FRAGMENT); emit(0); emit(BO_HUD);

    emit(GPU3D_CMD_HDR(GPU3D_OP_SET_VERTEX_LAYOUT, 10));
    emit(2);
    emit(0); emit(0);                      emit(GPU3D_FMT_R32G32_FLOAT); emit(0);
    emit(0); emit(2u * sizeof(float));     emit(GPU3D_FMT_R32G32_FLOAT); emit(1);

    emit(GPU3D_CMD_HDR(GPU3D_OP_SET_VERTEX_BUFFER, 5));
    emit(0); emit(BO_HUD_VERTS); emit(0); emit(HUD_STRIDE);

    emit(GPU3D_CMD_HDR(GPU3D_OP_BIND_SHADER, 3));
    emit(GPU3D_STAGE_VERTEX); emit(SH_HUD_VS);
    emit(GPU3D_CMD_HDR(GPU3D_OP_BIND_SHADER, 3));
    emit(GPU3D_STAGE_FRAGMENT); emit(SH_HUD_FS);

    emit(GPU3D_CMD_HDR(GPU3D_OP_DRAW, 4));
    emit(GPU3D_TOPO_TRIANGLE_LIST); emit(6); emit(0);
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
    printf("dash3d: %s (%d)\n", what, rc);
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

/* ── input ────────────────────────────────────────────────────────────── */
enum { ACT_NONE, ACT_LEFT, ACT_RIGHT, ACT_JUMP, ACT_COUNT };
static uint8_t held[ACT_COUNT];
static uint8_t sc_action[512];     /* scancode -> action that press started */
static int want_quit, want_restart;

static int classify(const KeyboardEventData *k) {
    char a = k->ascii;
    if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
    if (k->keycode == KEY_ARROW_LEFT  || a == 'a') return ACT_LEFT;
    if (k->keycode == KEY_ARROW_RIGHT || a == 'd') return ACT_RIGHT;
    if (k->keycode == KEY_SPACE || k->keycode == KEY_ARROW_UP || a == 'w' || a == ' ')
        return ACT_JUMP;
    return ACT_NONE;
}

static void release_all_keys(void) {
    for (int i = 0; i < ACT_COUNT; i++) held[i] = 0;
    for (int i = 0; i < 512; i++) sc_action[i] = 0;
}

static void poll_input(void) {
    KeyboardEventData k;
    int released;
    while (keys && wm_key_ring_pop_ex(keys, &k, &released)) {
        uint32_t idx = (uint32_t)k.scancode | (k.is_extended ? 0x100u : 0u);
        if (!released) {
            if (k.keycode == KEY_ESCAPE) want_quit = 1;
            if (k.keycode == KEY_ENTER)  want_restart = 1;
            int act = classify(&k);
            if (act) { held[act] = 1; sc_action[idx] = (uint8_t)act; }
        } else {
            /* release by scancode so a key can never get stuck down */
            int act = sc_action[idx];
            if (!act) act = classify(&k);
            if (act) held[act] = 0;
            sc_action[idx] = 0;
        }
    }
}

/* ── main ─────────────────────────────────────────────────────────────── */
int md_main(long argc, char **argv) {
    (void)argc; (void)argv;

    gfx2d_info_t info;
    gfx2d_gpu3d_caps_t caps;

    if (gfx2d_open(&gfx) != 0) {
        printf("dash3d: cannot open the display device\n");
        return 1;
    }
    int rc = gfx2d_get_info(&gfx, &info);
    if (rc) return fail("cannot query the display", rc);
    if (!(info.caps & GPU_CAP_3D)) return (gpu3d_popup_report(&gfx, "Dash 3D", "display has no 3D pipeline", 0), fail("display has no 3D pipeline", 0));
    rc = gfx2d_gpu3d_get_caps(&gfx, &caps);
    if (rc) return (gpu3d_popup_report(&gfx, "Dash 3D", "no 3D backend", 0), fail("no 3D backend", rc));
    if (!(caps.flags & GPU3D_CAPF_PROGRAMMABLE) || !(caps.flags & GPU3D_CAPF_DEPTH))
        return (gpu3d_popup_report(&gfx, "Dash 3D", "backend lacks shaders or depth", 0), fail("backend lacks shaders or depth", 0));

    /* the render target is exactly the window's content area */
    uint32_t w = WIN_W, h = WIN_H;
    if (w > caps.max_texture_dim) w = caps.max_texture_dim;
    if (h > caps.max_texture_dim) h = caps.max_texture_dim;

    rc = gfx2d_gpu3d_shader_create(&gfx, GPU3D_STAGE_VERTEX, dash_vs_umcs,
                                   sizeof(dash_vs_umcs), &shaders[SH_VS]);
    if (rc) return (gpu3d_popup_report(&gfx, "Dash 3D", "vertex shader rejected", 0), fail("vertex shader rejected", rc));
    rc = gfx2d_gpu3d_shader_create(&gfx, GPU3D_STAGE_FRAGMENT, dash_fs_umcs,
                                   sizeof(dash_fs_umcs), &shaders[SH_FS]);
    if (rc) return (gpu3d_popup_report(&gfx, "Dash 3D", "fragment shader rejected", 0), fail("fragment shader rejected", rc));
    rc = gfx2d_gpu3d_shader_create(&gfx, GPU3D_STAGE_VERTEX, hud_vs_umcs,
                                   sizeof(hud_vs_umcs), &shaders[SH_HUD_VS]);
    if (rc) return (gpu3d_popup_report(&gfx, "Dash 3D", "hud vertex shader rejected", 0), fail("hud vertex shader rejected", rc));
    rc = gfx2d_gpu3d_shader_create(&gfx, GPU3D_STAGE_FRAGMENT, hud_fs_umcs,
                                   sizeof(hud_fs_umcs), &shaders[SH_HUD_FS]);
    if (rc) return (gpu3d_popup_report(&gfx, "Dash 3D", "hud fragment shader rejected", 0), fail("hud fragment shader rejected", rc));

    font = load_font(FONT_PRIMARY);
    if (!font) font = load_font(FONT_FALLBACK);
    if (!font) return fail("cannot load a font", 0);
    hud_w = (uint32_t)fnt_string_width(font, HUD_MAX);
    hud_h = font->header.glyph_height;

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

    rc = make_buffer(6u * HUD_STRIDE, GPU3D_BO_VERTEX | GPU3D_BO_DIRTY_TRACKED,
                     &bos[BO_HUD_VERTS], &hvb);
    if (rc) return fail("hud vertex buffer", rc);
    rc = make_buffer((uint64_t)MAX_VERTS * VTX_STRIDE, GPU3D_BO_VERTEX | GPU3D_BO_DIRTY_TRACKED,
                     &bos[BO_VERTS], &vb);
    if (rc) return fail("vertex buffer", rc);
    vbuf = (vtx_t *)vb;
    rc = make_buffer(12u * sizeof(float), GPU3D_BO_CONSTANT, &bos[BO_CONSTS], &cb);
    if (rc) return fail("constant buffer", rc);
    rc = make_image(w, h, GPU3D_FMT_D32_FLOAT, GPU3D_BO_DEPTH_STENCIL, &bos[BO_DEPTH]);
    if (rc) return fail("depth buffer", rc);

    int shared_surface = 0;
    uint32_t fb_bo[2] = {0, 0};
    uint32_t *fb_px[2] = {NULL, NULL};
    uint32_t fb_pitch[2] = {0, 0};

    /* Prefer handing the finished render target straight to a GPU compositor;
     * if it refuses, fall back to two CPU-mapped targets for overlapped copy. */
    rc = make_image(w, h, GPU3D_FMT_B8G8R8A8_UNORM,
                    GPU3D_BO_SAMPLED | GPU3D_BO_RENDER_TARGET, &bos[BO_COLOR]);
    if (rc) return fail("render target", rc);

    build_hud_quad((float *)hvb, w, h);
    gfx2d_gpu3d_bo_dirty(&gfx, bos[BO_HUD_VERTS], 0, 0, 6u * HUD_STRIDE, 1);
    draw_hud("LOADING");
    gfx2d_gpu3d_bo_dirty(&gfx, bos[BO_HUD], 0, 0, hud_w, hud_h);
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
    req.flags = WM_FLAG_NO_MAXIMIZE | WM_FLAG_KEY_RELEASES;
    req.pid = (uint32_t)getpid();
    strcpy(req.title, "Dash3D");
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

    gfx2d_gpu3d_bo_share_t share;
    memset(&share, 0, sizeof(share));
    if (gfx2d_gpu3d_bo_export(&gfx, bos[BO_COLOR], &share) == 0 &&
        share.width == w && share.height == h &&
        share.format == GPU3D_FMT_B8G8R8A8_UNORM &&
        wm_set_surface(mb, win_id, share.share_id, w, h,
                       GPU3D_FMT_B8G8R8A8_UNORM) == 0) {
        shared_surface = 1;
    } else {
        gfx2d_gpu3d_bo_destroy(&gfx, bos[BO_COLOR]);
        bos[BO_COLOR] = 0;
        for (int i = 0; i < 2; i++) {
            rc = make_image(w, h, GPU3D_FMT_B8G8R8A8_UNORM,
                            GPU3D_BO_RENDER_TARGET | GPU3D_BO_CPU_MAP, &fb_bo[i]);
            if (rc) return fail("render target", rc);
            rc = gfx2d_gpu3d_bo_map(&gfx, fb_bo[i], (void **)&fb_px[i],
                                    NULL, &fb_pitch[i]);
            if (rc || !fb_px[i]) return fail("render target map", rc);
        }
        bos[BO_COLOR] = fb_bo[0];
    }

    /* projection constants: 60 degree vertical field of view */
    float focal  = 1.0f / tanf_(PI_F / 6.0f);
    float aspect = (float)w / (float)h;
    float *consts = (float *)cb;

    rng_state ^= (uint32_t)time_ms() * 2654435761u;
    if (!rng_state) rng_state = 1;
    game_reset(&G);

    printf("dash3d: A/D steer, Space jump, Enter restart, Esc or close the window to quit\n");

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

        if (now >= next_poll) {
            int minimized = 0, focused = 1;
            if (!window_poll(&minimized, &focused)) break;   /* window was closed */
            /* a release that happens while another window has focus never
             * reaches us, so let go of everything when focus is lost */
            if (!focused) release_all_keys();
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

        float dt = (float)(now - last) * 0.001f;
        last = now;
        if (dt > 0.05f) dt = 0.05f;          /* long stalls must not teleport things */

        if (want_restart) {
            want_restart = 0;
            if (G.over) game_reset(&G);
        }

        game_step(&G, dt, held[ACT_LEFT], held[ACT_RIGHT], held[ACT_JUMP]);
        build_scene(&G);

        /* camera follows the player sideways, a little less than 1:1 */
        float cx = G.px * 0.55f;
        consts[0] = cx;       consts[1] = CAM_Y;  consts[2] = CAM_Z;     consts[3] = 0.0f;
        consts[4] = cosf_(CAM_PITCH); consts[5] = sinf_(CAM_PITCH);
        consts[6] = focal / aspect;   consts[7] = focal;
        consts[8] = Z_NEAR;   consts[9] = Z_FAR;  consts[10] = 0.0f;    consts[11] = 0.0f;

        stream[draw_count_slot] = nverts;
        gfx2d_gpu3d_bo_dirty(&gfx, bos[BO_VERTS], 0, 0, nverts * VTX_STRIDE, 1);

        /* The previous fence has signalled, so the HUD texture is free to
         * rewrite; update it before this frame's submit reads it. */
        frames++;
        if (now - fps_since >= FPS_EVERY_MS) {
            fps = (uint32_t)((uint64_t)frames * 1000u / (now - fps_since));
            frames = 0;
            fps_since = now;
        }
        if (now - hud_at >= 100u) {
            hud_at = now;
            int sc = score_of(&G);
            int best = G.best > sc ? G.best : sc;
            snprintf(text, sizeof(text), "SCORE %06d   BEST %06d   FPS %u%s",
                     sc, best, fps, G.over ? "   GAME OVER - ENTER RESTART" : "");
            if (strcmp(text, shown) != 0) {
                strcpy(shown, text);
                draw_hud(text);
                gfx2d_gpu3d_bo_dirty(&gfx, bos[BO_HUD], 0, 0, hud_w, hud_h);
            }
        }

        if (!shared_surface) bos[BO_COLOR] = fb_bo[fallback_cur];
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
            /* The previous target is finished: copy it and report it while
             * the GPU executes the frame going into the other target. */
            if (fallback_have_prev) {
                int pi = fallback_cur ^ 1;
                if (cw > 0 && ch > 0) {
                    if (cw == win_w && fb_pitch[pi] == (uint32_t)win_w * 4u) {
                        copy_fast(win_buf, fb_px[pi],
                                  (size_t)ch * (size_t)fb_pitch[pi]);
                    } else {
                        for (int y = 0; y < ch; y++)
                            copy_fast(win_buf + (size_t)y * (size_t)win_w,
                                      (const uint8_t *)fb_px[pi] +
                                          (size_t)y * fb_pitch[pi],
                                      (size_t)cw * 4u);
                    }
                }
                t_copy1 = time_ms();
                copy_t = t_copy1 - t_copy0;
                wm_damage(mb, win_id, 0, 0, (uint32_t)cw, (uint32_t)ch);
            }
            fallback_have_prev = 1;
            fallback_cur ^= 1;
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
                printf("dash3d: %u fps | ms/s: build=%u submit=%u damage=%u gpu=%u copy=%u\n",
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