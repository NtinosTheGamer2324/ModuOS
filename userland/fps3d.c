/*
 * fps3d - a small first-person arena shooter for ModuOS.
 *
 * Survive wave after wave of enemies in a walled arena. Grunts run at you and
 * hit hard up close, Shooters keep their distance and fling slow orbs, Brutes
 * (from wave 3) are big and tough. Kills sometimes drop health and ammo, and
 * the health / ammo crates around the map come back every wave. Headshots do
 * double damage.
 *
 *   W / S or Up / Down      move forward / back
 *   A / D                   strafe
 *   Left / Right or Q / E   turn
 *   PageUp / PageDown       look up / down
 *   Mouse                   click the window to capture the mouse (mdw hides
 *                           the cursor and sends raw motion); Esc releases it,
 *                           a second Esc quits. With an mdw that has no
 *                           capture, hold a button and drag to look instead.
 *   Left mouse, Space, Ctrl fire (hold for automatic fire)
 *   Shift                   sprint
 *   1 / 2 / F               rifle / shotgun / switch weapon
 *   R                       reload (the shotgun loads one shell at a time and
 *                           can be interrupted by firing)
 *   N                       sound on / off (sound goes through audiod)
 *   M or Tab                toggle the minimap
 *   P                       pause
 *   Enter                   restart after dying
 *   Esc                     quit (closing the window works too)
 *
 * fps3d is built on the same pieces as dash3d: an mdw client window with a
 * key ring (plus the mouse ring), the generic MVC3 GPU3D calls (gfx2d_gpu3d_*),
 * a render target that is handed to mdw with WM_CMD_SET_SURFACE when the
 * compositor accepts it (CPU-mapped double buffer otherwise), and one dynamic
 * vertex buffer that the CPU refills every frame.
 *
 * Drawing, per frame, in one command stream:
 *   1. the world: only the wall faces that face the camera, one floor and one
 *      ceiling, enemies, pickups, orbs, sparks and tracers. The MDSL vertex
 *      shader does the full yaw + pitch camera; the fragment shader paints the
 *      brick / tile / panel detail procedurally from the world position and
 *      lights everything with a torch on the player (plus the muzzle flash),
 *      so none of it costs vertices or textures (shaders/fps3d/world.*.mdsl).
 *   2. the depth buffer is cleared and the gun is drawn on top.
 *   3. flat coloured quads with alpha blending: crosshair, hit markers, bars,
 *      damage tint and the minimap (shaders/fps3d/ui.*.mdsl).
 *   4. four text textures (FNT glyphs) drawn as alpha-blended quads: the top
 *      line, the health / ammo line, the big banner and the toast
 *      (shaders/fps3d/txt.*.mdsl).
 */
#include "libc/libc.h"
#include "gfx2d.h"
#include "gpu3d_popup.h"
#include "lib_fnt.h"
#include "fps3d_shaders.h"
#include "wm_protocol.h"
#include "audiod_ipc.h"
#include "../include/moduos/kernel/events/events.h"

/* 1: this file pulls in lib_gfx2d.c and lib_fnt.c itself, so the game links
 *    with the default build.sh rule (no per-app entry needed), like dash3d.
 * 0: link lib_gfx2d.o / lib_fnt.o from build.sh (the way shsphere does). */
#ifndef FPS3D_UNITY
#define FPS3D_UNITY 1
#endif
#if FPS3D_UNITY
#include "lib_gfx2d.c"
#include "lib_fnt.c"
#endif

#define FONT_PRIMARY  "/ModuOS/shared/assets/fonts/Terminus.fnt"
#define FONT_FALLBACK "/ModuOS/shared/assets/fonts/Unicode.fnt"

#define GPU_CAP_3D   (1u << 7)

#define PI_F          3.14159265f
#define TWO_PI_F      6.28318531f

/* ── tuning ───────────────────────────────────────────────────────────── */
#define WIN_W          640u          /* window content size = render target */
#define WIN_H          400u

#define MAP_W          24
#define MAP_H          24
#define WALL_H         3.0f
#define EYE_H          1.6f
#define PLAYER_R       0.30f
#define FOV_Y          1.15192f      /* 66 degrees, vertical */
#define Z_NEAR         0.05f
#define Z_FAR          64.0f

#define WALK_SPEED     4.6f
#define SPRINT_SPEED   7.0f
#define TURN_SPEED     2.4f          /* radians / s on the arrow keys */
#define MOUSE_SENS     0.0045f       /* radians / pixel */
#define PITCH_LIMIT    1.30f

#define MAG_SIZE       30
#define RESERVE_MAX    240
#define START_RESERVE  90
#define FIRE_INTERVAL  0.115f
#define RELOAD_TIME    1.25f
#define SG_MAG         6             /* shotgun: shells in the tube          */
#define SG_RESERVE_MAX 48
#define SG_START_RES   18
#define SG_PELLETS     9
#define SG_DMG         14.0f         /* per pellet, point blank              */
#define SG_CONE        0.050f        /* pellet spread, radians               */
#define SG_INTERVAL    0.85f         /* time between shots (pump included)   */
#define SG_SHELL_TIME  0.42f         /* time to load one shell               */
#define SG_PUMP_AT     0.55f         /* fire_cool value at which it racks    */
#define SWAP_TIME      0.30f
#define SHOT_DAMAGE    24.0f
#define SHOT_RANGE     60.0f
#define HEAD_FRAC      0.78f         /* hits above this fraction of height */

#define MAX_ENEMIES    16
#define MAX_PROJ       32
#define MAX_PARTS      128
#define MAX_TRACERS    12
#define MAX_PICKS      24
#define MAX_VERTS      24576u
#define MAX_UI_VERTS   6144u

#define MAT_FLAT       0.0f
#define MAT_WALL       1.0f
#define MAT_FLOOR      2.0f
#define MAT_CEIL       3.0f
#define MAT_EMIT       4.0f

/* indices into the submit's bo / shader lists */
enum { BO_COLOR, BO_DEPTH, BO_VERTS, BO_CONSTS, BO_UI_VERTS, BO_TXT_VERTS,
       BO_TXT0, BO_TXT1, BO_TXT2, BO_TXT3, BO_COUNT };
enum { SH_VS, SH_FS, SH_UI_VS, SH_UI_FS, SH_TXT_VS, SH_TXT_FS, SH_COUNT };
enum { TXT_TOP, TXT_BOTTOM, TXT_BANNER, TXT_TOAST, TXT_COUNT };

/* world vertex: position, normal, colour + material id */
typedef struct { float p[3]; float n[3]; float c[4]; } vtx_t;
#define VTX_STRIDE   ((uint32_t)sizeof(vtx_t))
/* ui vertex: clip position, rgba */
typedef struct { float x, y, r, g, b, a; } uiv_t;
#define UI_STRIDE    ((uint32_t)sizeof(uiv_t))
#define TXT_STRIDE   (4u * sizeof(float))

/* ── globals ──────────────────────────────────────────────────────────── */
static gfx2d_t  gfx;
static uint32_t bos[BO_COUNT];
static uint32_t shaders[SH_COUNT];
static uint32_t stream[384];
static uint32_t stream_len;
static uint32_t slot_world_count, slot_gun_first, slot_gun_count, slot_ui_count;

static vtx_t   *vbuf;                 /* mapped dynamic world vertex buffer */
static uint32_t nverts;
static uiv_t   *uibuf;                /* mapped dynamic ui vertex buffer */
static uint32_t nui;
static uint32_t rt_w, rt_h;           /* render target size */

static float cam_p[3];                /* eye, for CPU back-face culling */
static float vR[3], vU[3], vF[3];     /* camera basis (view model) */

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

static float sqrtf_(float v) {
    float r;
    if (v <= 0.0f) return 0.0f;
    __asm__("sqrtss %1, %0" : "=x"(r) : "x"(v));
    return r;
}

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

/* angle of the vector (x, y) measured from +x; max error ~1e-4 rad */
static float atan2f_(float y, float x) {
    float ax = absf(x), ay = absf(y);
    float mx = maxf(ax, ay), mn = minf(ax, ay);
    if (mx < 1e-9f) return 0.0f;
    float a = mn / mx;
    float s = a * a;
    float r = ((-0.0464964749f * s + 0.15931422f) * s - 0.327622764f) * s * a + a;
    if (ay > ax) r = 1.57079637f - r;
    if (x < 0.0f) r = PI_F - r;
    if (y < 0.0f) r = -r;
    return r;
}

static float wrap_pi(float a) { return fmodf_(a + PI_F, TWO_PI_F) - PI_F; }

/* ── geometry ─────────────────────────────────────────────────────────── */
static void put_vtx(float px, float py, float pz, float nx, float ny, float nz,
                    float r, float g, float b, float m) {
    if (nverts >= MAX_VERTS) return;
    vtx_t *v = &vbuf[nverts++];
    v->p[0] = px; v->p[1] = py; v->p[2] = pz;
    v->n[0] = nx; v->n[1] = ny; v->n[2] = nz;
    v->c[0] = r;  v->c[1] = g;  v->c[2] = b;  v->c[3] = m;
}

static void put_quad(const float q[4][3], const float n[3],
                     float r, float g, float b, float m) {
    put_vtx(q[0][0], q[0][1], q[0][2], n[0], n[1], n[2], r, g, b, m);
    put_vtx(q[1][0], q[1][1], q[1][2], n[0], n[1], n[2], r, g, b, m);
    put_vtx(q[2][0], q[2][1], q[2][2], n[0], n[1], n[2], r, g, b, m);
    put_vtx(q[0][0], q[0][1], q[0][2], n[0], n[1], n[2], r, g, b, m);
    put_vtx(q[2][0], q[2][1], q[2][2], n[0], n[1], n[2], r, g, b, m);
    put_vtx(q[3][0], q[3][1], q[3][2], n[0], n[1], n[2], r, g, b, m);
}

/* A box centred on (cx,cy,cz) with half sizes (hx,hy,hz), turned around Y by
 * the angle whose sine / cosine are s / c (local +z points along (s, c) in
 * x,z). Faces that look away from the camera are skipped. */
static void box_sc(float cx, float cy, float cz, float hx, float hy, float hz,
                   float s, float c, float r, float g, float b, float m) {
    if (nverts + 36u > MAX_VERTS) return;
    const float half[3] = { hx, hy, hz };
    static const int su[4] = { -1, 1, 1, -1 };
    static const int sv[4] = { -1, -1, 1, 1 };

    for (int axis = 0; axis < 3; axis++) {
        for (int sign = -1; sign <= 1; sign += 2) {
            int ua = (axis + 1) % 3, va = (axis + 2) % 3;
            float nl[3] = { 0.0f, 0.0f, 0.0f };
            nl[axis] = (float)sign;
            float n[3] = { nl[0] * c + nl[2] * s, nl[1], -nl[0] * s + nl[2] * c };

            float fl0 = nl[0] * half[0], fl1 = nl[1] * half[1], fl2 = nl[2] * half[2];
            float fcx = cx + fl0 * c + fl2 * s;
            float fcy = cy + fl1;
            float fcz = cz - fl0 * s + fl2 * c;
            if (n[0] * (cam_p[0] - fcx) + n[1] * (cam_p[1] - fcy) +
                n[2] * (cam_p[2] - fcz) <= 0.0f) continue;

            float q[4][3];
            for (int k = 0; k < 4; k++) {
                float l[3];
                l[axis] = (float)sign * half[axis];
                l[ua] = (float)su[k] * half[ua];
                l[va] = (float)sv[k] * half[va];
                q[k][0] = cx + l[0] * c + l[2] * s;
                q[k][1] = cy + l[1];
                q[k][2] = cz - l[0] * s + l[2] * c;
            }
            put_quad(q, n, r, g, b, m);
        }
    }
}

/* A box laid out along the camera basis (view model): (lx,ly,lz) is right /
 * up / forward from the eye. */
static void vbox(float lx, float ly, float lz, float hx, float hy, float hz,
                 float r, float g, float b, float m) {
    if (nverts + 36u > MAX_VERTS) return;
    const float *ax[3] = { vR, vU, vF };
    const float half[3] = { hx, hy, hz };
    static const int su[4] = { -1, 1, 1, -1 };
    static const int sv[4] = { -1, -1, 1, 1 };
    float ctr[3];
    for (int i = 0; i < 3; i++)
        ctr[i] = cam_p[i] + vR[i] * lx + vU[i] * ly + vF[i] * lz;

    for (int axis = 0; axis < 3; axis++) {
        for (int sign = -1; sign <= 1; sign += 2) {
            int ua = (axis + 1) % 3, va = (axis + 2) % 3;
            float n[3], fc[3];
            for (int i = 0; i < 3; i++) {
                n[i] = (float)sign * ax[axis][i];
                fc[i] = ctr[i] + n[i] * half[axis];
            }
            if (n[0] * (cam_p[0] - fc[0]) + n[1] * (cam_p[1] - fc[1]) +
                n[2] * (cam_p[2] - fc[2]) <= 0.0f) continue;
            float q[4][3];
            for (int k = 0; k < 4; k++)
                for (int i = 0; i < 3; i++)
                    q[k][i] = fc[i] + ax[ua][i] * ((float)su[k] * half[ua]) +
                                      ax[va][i] * ((float)sv[k] * half[va]);
            put_quad(q, n, r, g, b, m);
        }
    }
}

/* A flat quad (floor or ceiling) at height y spanning x0..x1, z0..z1. */
static void quad_h(float x0, float x1, float z0, float z1, float y, float ny,
                   float r, float g, float b, float m) {
    float q[4][3] = { { x0, y, z0 }, { x1, y, z0 }, { x1, y, z1 }, { x0, y, z1 } };
    float n[3] = { 0.0f, ny, 0.0f };
    put_quad(q, n, r, g, b, m);
}

/* A full-height wall face from (x0,z0) to (x1,z1) with horizontal normal. */
static void wall_face(float x0, float z0, float x1, float z1, float nx, float nz,
                      float r, float g, float b) {
    float q[4][3] = { { x0, 0.0f, z0 }, { x1, 0.0f, z1 },
                      { x1, WALL_H, z1 }, { x0, WALL_H, z0 } };
    float n[3] = { nx, 0.0f, nz };
    put_quad(q, n, r, g, b, MAT_WALL);
}

/* A glowing ribbon from a to b that always faces the camera. */
static void beam(const float a[3], const float b[3], float w,
                 float r, float g, float bl) {
    float d[3] = { b[0] - a[0], b[1] - a[1], b[2] - a[2] };
    float tc[3] = { cam_p[0] - (a[0] + b[0]) * 0.5f,
                    cam_p[1] - (a[1] + b[1]) * 0.5f,
                    cam_p[2] - (a[2] + b[2]) * 0.5f };
    float sd[3] = { d[1] * tc[2] - d[2] * tc[1],
                    d[2] * tc[0] - d[0] * tc[2],
                    d[0] * tc[1] - d[1] * tc[0] };
    float len = sqrtf_(sd[0] * sd[0] + sd[1] * sd[1] + sd[2] * sd[2]);
    float tl = sqrtf_(tc[0] * tc[0] + tc[1] * tc[1] + tc[2] * tc[2]);
    if (len < 1e-6f || tl < 1e-6f) return;
    float k = w / len;
    for (int i = 0; i < 3; i++) sd[i] *= k;
    float q[4][3] = {
        { a[0] - sd[0], a[1] - sd[1], a[2] - sd[2] },
        { a[0] + sd[0], a[1] + sd[1], a[2] + sd[2] },
        { b[0] + sd[0], b[1] + sd[1], b[2] + sd[2] },
        { b[0] - sd[0], b[1] - sd[1], b[2] - sd[2] },
    };
    float n[3] = { tc[0] / tl, tc[1] / tl, tc[2] / tl };
    put_quad(q, n, r, g, bl, MAT_EMIT);
}

static void view_basis(float yaw, float pitch, float R[3], float U[3], float F[3]) {
    float sy = sinf_(yaw), cy = cosf_(yaw), sp = sinf_(pitch), cp = cosf_(pitch);
    R[0] = cy;        R[1] = 0.0f; R[2] = -sy;
    F[0] = cp * sy;   F[1] = sp;   F[2] = cp * cy;
    U[0] = -sp * sy;  U[1] = cp;   U[2] = -sp * cy;
}

/* ── level ────────────────────────────────────────────────────────────── */
/* # stone wall   % brick wall   = tech wall   S enemy spawn
 * H health crate A ammo crate   P player start   . floor */
static const char *const LEVEL[MAP_H] = {
    "########################",
    "#S....#..........#....S#",
    "#.....#..........#.....#",
    "#..%%..............%%..#",
    "#..%%....H....H....%%..#",
    "#.....#..........#.....#",
    "##.####..........####.##",
    "#S....................S#",
    "#....==..........==....#",
    "#....=............=....#",
    "#.....A.%......%.A.....#",
    "#......................#",
    "#..........P...........#",
    "#.....A.%......%.A.....#",
    "#....=............=....#",
    "#....==..........==....#",
    "#S....................S#",
    "##.####..........####.##",
    "#.....#..........#.....#",
    "#..%%....H....H....%%..#",
    "#..%%..............%%..#",
    "#.....#..........#.....#",
    "#S....#..........#....S#",
    "########################",
};

typedef struct { float x, z; } pt_t;

static uint8_t solid[MAP_H][MAP_W];
static char    tile[MAP_H][MAP_W];
static uint8_t open_faces[MAP_H][MAP_W];   /* 1 west, 2 east, 4 z-, 8 z+ */
static pt_t    spawns[16];  static int n_spawns;
static pt_t    spots[16];   static int n_hspots, n_aspots;   /* health first */
static float   start_x = 11.5f, start_z = 12.5f;

static int is_wall(int x, int z) {
    if (x < 0 || z < 0 || x >= MAP_W || z >= MAP_H) return 1;
    return solid[z][x];
}

static void level_load(void) {
    pt_t hs[8], as[8];
    int nh = 0, na = 0;
    n_spawns = 0;
    for (int z = 0; z < MAP_H; z++) {
        for (int x = 0; x < MAP_W; x++) {
            char ch = LEVEL[z][x];
            tile[z][x] = ch;
            solid[z][x] = (ch == '#' || ch == '%' || ch == '=') ? 1 : 0;
            pt_t p = { (float)x + 0.5f, (float)z + 0.5f };
            if (ch == 'S' && n_spawns < 16) spawns[n_spawns++] = p;
            if (ch == 'H' && nh < 8) hs[nh++] = p;
            if (ch == 'A' && na < 8) as[na++] = p;
            if (ch == 'P') { start_x = p.x; start_z = p.z; }
        }
    }
    n_hspots = nh;
    n_aspots = na;
    for (int i = 0; i < nh; i++) spots[i] = hs[i];
    for (int i = 0; i < na; i++) spots[nh + i] = as[i];

    for (int z = 0; z < MAP_H; z++) {
        for (int x = 0; x < MAP_W; x++) {
            uint8_t m = 0;
            if (solid[z][x]) {
                if (!is_wall(x - 1, z)) m |= 1;
                if (!is_wall(x + 1, z)) m |= 2;
                if (!is_wall(x, z - 1)) m |= 4;
                if (!is_wall(x, z + 1)) m |= 8;
            }
            open_faces[z][x] = m;
        }
    }
}

static int blocked(float x, float z, float r) {
    return is_wall((int)floorf_(x - r), (int)floorf_(z - r)) ||
           is_wall((int)floorf_(x + r), (int)floorf_(z - r)) ||
           is_wall((int)floorf_(x - r), (int)floorf_(z + r)) ||
           is_wall((int)floorf_(x + r), (int)floorf_(z + r));
}

/* slide along walls: each axis on its own */
static void move_ent(float *x, float *z, float dx, float dz, float r) {
    if (!blocked(*x + dx, *z, r)) *x += dx;
    if (!blocked(*x, *z + dz, r)) *z += dz;
}

/* Grid ray (Amanatides & Woo). The ray is o + d*t; returns the t at which it
 * first enters a wall cell, or maxd if it gets that far clear. d need not be
 * normalised. */
static float ray2d(float ox, float oz, float dx, float dz, float maxd) {
    int mx = (int)floorf_(ox), mz = (int)floorf_(oz);
    float ddx = absf(dx) < 1e-8f ? 1e30f : absf(1.0f / dx);
    float ddz = absf(dz) < 1e-8f ? 1e30f : absf(1.0f / dz);
    int sx, sz;
    float tx, tz, t = 0.0f;
    if (dx < 0.0f) { sx = -1; tx = (ox - (float)mx) * ddx; }
    else           { sx =  1; tx = ((float)(mx + 1) - ox) * ddx; }
    if (dz < 0.0f) { sz = -1; tz = (oz - (float)mz) * ddz; }
    else           { sz =  1; tz = ((float)(mz + 1) - oz) * ddz; }
    for (int i = 0; i < 80; i++) {
        if (is_wall(mx, mz)) return t;
        if (tx < tz) { t = tx; tx += ddx; mx += sx; }
        else         { t = tz; tz += ddz; mz += sz; }
        if (t > maxd) return maxd;
    }
    return maxd;
}

/* Distance (in cells) from the player's cell along walkable cells, so enemies
 * that cannot see the player still find the way round corners. */
static int16_t df[MAP_H][MAP_W];
static int df_cx = -1000, df_cz = -1000;

static void compute_df(int cx, int cz) {
    static int qx[MAP_W * MAP_H], qz[MAP_W * MAP_H];
    for (int z = 0; z < MAP_H; z++)
        for (int x = 0; x < MAP_W; x++) df[z][x] = 9999;
    df_cx = cx;
    df_cz = cz;
    if (is_wall(cx, cz)) return;
    int head = 0, tail = 0;
    df[cz][cx] = 0;
    qx[tail] = cx; qz[tail] = cz; tail++;
    while (head < tail) {
        int x = qx[head], z = qz[head];
        head++;
        for (int dz = -1; dz <= 1; dz++) {
            for (int dx = -1; dx <= 1; dx++) {
                if (!dx && !dz) continue;
                int nx = x + dx, nz = z + dz;
                if (is_wall(nx, nz)) continue;
                if (dx && dz && (is_wall(x + dx, z) || is_wall(x, z + dz))) continue;
                if (df[nz][nx] != 9999) continue;
                df[nz][nx] = (int16_t)(df[z][x] + 1);
                qx[tail] = nx; qz[tail] = nz; tail++;
            }
        }
    }
}

/* The neighbouring cell with the smallest distance, if it beats this one. */
static int best_neighbour(int cx, int cz, int *ox, int *oz) {
    int best = df[cz][cx], found = 0;
    for (int dz = -1; dz <= 1; dz++) {
        for (int dx = -1; dx <= 1; dx++) {
            if (!dx && !dz) continue;
            int nx = cx + dx, nz = cz + dz;
            if (is_wall(nx, nz)) continue;
            if (dx && dz && (is_wall(cx + dx, cz) || is_wall(cx, cz + dz))) continue;
            if (df[nz][nx] < best) { best = df[nz][nx]; *ox = nx; *oz = nz; found = 1; }
        }
    }
    return found;
}

/* ── audio (audiod) ───────────────────────────────────────────────────── */
/* Every sound effect is synthesised once at start-up into a small pool of
 * mono S16 buffers (a few noise / tone layers per effect, see SFXD). During
 * the game up to AU_VOICES of them are mixed in software into ONE stereo
 * stream, which audiod gets through its shared-memory ring. The ring is kept
 * topped up to AU_TARGET frames once per game frame with the non-blocking
 * audiod_stream_write, so the game never waits for (or starves) audiod. If
 * audiod is not running the game simply stays silent. */
#define AU_RATE      22050u
#define AU_TARGET    2600u           /* frames kept queued (~120 ms)       */
#define AU_CHUNK     4096u           /* most frames mixed per call         */
#define AU_VOICES    14
#define AU_MASTER    0.85f
#define AU_MAXLAYERS 4

enum { SFX_RIFLE, SFX_SHOTGUN, SFX_PUMP, SFX_SHELL, SFX_MAGOUT, SFX_MAGIN, SFX_CLICK,
       SFX_SWITCH, SFX_HIT, SFX_HEAD, SFX_KILL, SFX_DIE, SFX_PICK_HP, SFX_PICK_AMMO,
       SFX_ORB, SFX_ORBHIT, SFX_HURT, SFX_SWING, SFX_SPAWN, SFX_WAVE, SFX_CLEAR,
       SFX_DEATH, SFX_HEART, SFX_STEP, SFX_COUNT };

typedef struct {
    float t0, dur;        /* start offset and length, seconds                 */
    float f0, f1;         /* tone sweep in Hz (only used when ta > 0)         */
    int   wave;           /* 0 sine, 1 square, 2 saw                          */
    float ta, tt;         /* tone amplitude and decay time constant           */
    float na, nt, nlp;    /* noise amplitude, decay, low-pass coeff (1=white) */
    float atk;            /* attack time                                      */
} layer_t;

typedef struct { float len, gain; int n; layer_t l[AU_MAXLAYERS]; } sfxdef_t;

static const sfxdef_t SFXD[SFX_COUNT] = {
 /* RIFLE    */ { 0.24f, 0.85f, 2, {
        { 0.00f, 0.22f, 200, 48, 0, 0.9f, 0.050f, 0.7f, 0.045f, 0.50f, 0 },
        { 0.00f, 0.05f, 0, 0, 0, 0, 0, 0.8f, 0.010f, 1.00f, 0 } } },
 /* SHOTGUN  */ { 0.62f, 1.00f, 3, {
        { 0.00f, 0.50f, 115, 34, 0, 1.0f, 0.120f, 0.9f, 0.130f, 0.28f, 0 },
        { 0.00f, 0.07f, 0, 0, 0, 0, 0, 1.0f, 0.016f, 1.00f, 0 },
        { 0.02f, 0.58f, 0, 0, 0, 0, 0, 0.35f, 0.200f, 0.10f, 0 } } },
 /* PUMP     */ { 0.30f, 0.70f, 4, {
        { 0.00f, 0.05f, 300, 180, 1, 0.3f, 0.015f, 0.7f, 0.012f, 0.50f, 0 },
        { 0.03f, 0.08f, 0, 0, 0, 0, 0, 0.35f, 0.030f, 0.20f, 0 },
        { 0.17f, 0.06f, 220, 120, 1, 0.35f, 0.020f, 0.8f, 0.014f, 0.70f, 0 },
        { 0.20f, 0.08f, 0, 0, 0, 0, 0, 0.30f, 0.030f, 0.20f, 0 } } },
 /* SHELL    */ { 0.12f, 0.55f, 3, {
        { 0.00f, 0.06f, 0, 0, 0, 0, 0, 0.6f, 0.010f, 0.80f, 0 },
        { 0.00f, 0.06f, 1800, 1200, 0, 0.25f, 0.020f, 0, 0, 0, 0 },
        { 0.05f, 0.06f, 900, 700, 0, 0.30f, 0.020f, 0, 0, 0, 0 } } },
 /* MAGOUT   */ { 0.14f, 0.55f, 2, {
        { 0.00f, 0.07f, 150, 100, 1, 0.3f, 0.020f, 0.8f, 0.012f, 0.60f, 0 },
        { 0.05f, 0.08f, 600, 300, 0, 0.2f, 0.030f, 0.4f, 0.020f, 0.30f, 0 } } },
 /* MAGIN    */ { 0.16f, 0.70f, 3, {
        { 0.00f, 0.08f, 180, 110, 1, 0.4f, 0.020f, 0.9f, 0.014f, 0.60f, 0 },
        { 0.08f, 0.07f, 420, 260, 1, 0.3f, 0.020f, 0.9f, 0.012f, 0.80f, 0 },
        { 0.00f, 0.15f, 0, 0, 0, 0, 0, 0.3f, 0.050f, 0.15f, 0 } } },
 /* CLICK    */ { 0.05f, 0.50f, 1, {
        { 0.00f, 0.04f, 1200, 800, 0, 0.3f, 0.008f, 0.7f, 0.006f, 0.90f, 0 } } },
 /* SWITCH   */ { 0.12f, 0.45f, 2, {
        { 0.00f, 0.10f, 0, 0, 0, 0, 0, 0.5f, 0.025f, 0.35f, 0.01f },
        { 0.06f, 0.05f, 700, 500, 1, 0.25f, 0.015f, 0.4f, 0.010f, 0.80f, 0 } } },
 /* HIT      */ { 0.09f, 0.60f, 2, {
        { 0.00f, 0.08f, 700, 300, 0, 0.6f, 0.020f, 0.4f, 0.010f, 0.70f, 0 },
        { 0.00f, 0.03f, 0, 0, 0, 0, 0, 0.6f, 0.006f, 1.00f, 0 } } },
 /* HEAD     */ { 0.18f, 0.70f, 2, {
        { 0.00f, 0.16f, 1500, 900, 0, 0.6f, 0.050f, 0.3f, 0.010f, 0.80f, 0 },
        { 0.04f, 0.14f, 2200, 1800, 0, 0.4f, 0.040f, 0, 0, 0, 0 } } },
 /* KILL     */ { 0.32f, 0.70f, 2, {
        { 0.00f, 0.30f, 400, 90, 0, 0.8f, 0.100f, 0.5f, 0.080f, 0.30f, 0 },
        { 0.00f, 0.12f, 1100, 600, 0, 0.35f, 0.040f, 0, 0, 0, 0 } } },
 /* DIE      */ { 0.50f, 0.80f, 2, {
        { 0.00f, 0.45f, 180, 45, 2, 0.7f, 0.150f, 0.4f, 0.100f, 0.20f, 0 },
        { 0.00f, 0.20f, 0, 0, 0, 0, 0, 0.6f, 0.050f, 0.40f, 0 } } },
 /* PICK_HP  */ { 0.40f, 0.60f, 3, {
        { 0.00f, 0.15f, 523, 523, 0, 0.6f, 0.100f, 0, 0, 0, 0.005f },
        { 0.08f, 0.15f, 659, 659, 0, 0.6f, 0.100f, 0, 0, 0, 0.005f },
        { 0.16f, 0.22f, 784, 784, 0, 0.6f, 0.150f, 0, 0, 0, 0.005f } } },
 /* PICK_AMMO*/ { 0.22f, 0.60f, 3, {
        { 0.00f, 0.08f, 330, 330, 1, 0.3f, 0.050f, 0.5f, 0.010f, 0.80f, 0 },
        { 0.06f, 0.10f, 440, 440, 1, 0.3f, 0.050f, 0.5f, 0.010f, 0.80f, 0 },
        { 0.10f, 0.10f, 0, 0, 0, 0, 0, 0.3f, 0.030f, 0.50f, 0 } } },
 /* ORB      */ { 0.34f, 0.65f, 2, {
        { 0.00f, 0.30f, 900, 200, 0, 0.6f, 0.120f, 0, 0, 0, 0.005f },
        { 0.00f, 0.20f, 0, 0, 0, 0, 0, 0.25f, 0.080f, 0.30f, 0 } } },
 /* ORBHIT   */ { 0.22f, 0.55f, 2, {
        { 0.00f, 0.20f, 0, 0, 0, 0, 0, 0.8f, 0.060f, 0.35f, 0 },
        { 0.00f, 0.15f, 300, 80, 0, 0.6f, 0.060f, 0, 0, 0, 0 } } },
 /* HURT     */ { 0.34f, 0.95f, 2, {
        { 0.00f, 0.30f, 120, 60, 0, 1.0f, 0.100f, 0, 0, 0, 0 },
        { 0.00f, 0.25f, 0, 0, 0, 0, 0, 0.8f, 0.080f, 0.25f, 0 } } },
 /* SWING    */ { 0.24f, 0.45f, 1, {
        { 0.00f, 0.22f, 0, 0, 0, 0, 0, 0.7f, 0.080f, 0.15f, 0.06f } } },
 /* SPAWN    */ { 0.44f, 0.55f, 2, {
        { 0.00f, 0.40f, 60, 110, 2, 0.4f, 0.200f, 0, 0, 0, 0.15f },
        { 0.00f, 0.40f, 220, 90, 0, 0.35f, 0.150f, 0, 0, 0, 0.10f } } },
 /* WAVE     */ { 1.00f, 0.80f, 3, {
        { 0.00f, 0.90f, 220, 220, 1, 0.45f, 0.500f, 0, 0, 0, 0.03f },
        { 0.00f, 0.90f, 277, 277, 1, 0.35f, 0.500f, 0, 0, 0, 0.03f },
        { 0.00f, 0.90f, 110, 110, 2, 0.35f, 0.600f, 0, 0, 0, 0.03f } } },
 /* CLEAR    */ { 0.95f, 0.70f, 4, {
        { 0.00f, 0.30f, 392, 392, 0, 0.6f, 0.150f, 0, 0, 0, 0.005f },
        { 0.18f, 0.30f, 523, 523, 0, 0.6f, 0.150f, 0, 0, 0, 0.005f },
        { 0.36f, 0.30f, 659, 659, 0, 0.6f, 0.150f, 0, 0, 0, 0.005f },
        { 0.54f, 0.40f, 784, 784, 0, 0.6f, 0.250f, 0, 0, 0, 0.005f } } },
 /* DEATH    */ { 1.40f, 0.90f, 2, {
        { 0.00f, 1.30f, 220, 30, 2, 0.8f, 0.500f, 0, 0, 0, 0.01f },
        { 0.00f, 0.60f, 0, 0, 0, 0, 0, 0.5f, 0.200f, 0.15f, 0 } } },
 /* HEART    */ { 0.30f, 0.80f, 2, {
        { 0.00f, 0.22f, 70, 45, 0, 1.0f, 0.060f, 0, 0, 0, 0 },
        { 0.16f, 0.14f, 60, 40, 0, 0.8f, 0.060f, 0, 0, 0, 0 } } },
 /* STEP     */ { 0.10f, 0.40f, 2, {
        { 0.00f, 0.08f, 0, 0, 0, 0, 0, 0.6f, 0.020f, 0.12f, 0 },
        { 0.00f, 0.08f, 90, 60, 0, 0.5f, 0.030f, 0, 0, 0, 0 } } },
};

typedef struct {
    const int16_t *d;
    uint32_t n, pos, step;     /* pos and step are 16.16 fixed point */
    int      vl, vr;           /* 0..256 per channel                 */
    int      on;
} voice_t;

static audiod_shm_t          *au_mb;
static audiod_client_stream_t au_st;
static int       au_ok;
static int       au_mute;
static int16_t  *au_pool;
static const int16_t *sfx_data[SFX_COUNT];
static uint32_t  sfx_len[SFX_COUNT];
static voice_t   au_v[AU_VOICES];
static int32_t   au_acc[AU_CHUNK * 2];
static int16_t   au_out[AU_CHUNK * 2];

static void sfx_render(int id, int16_t *out, float *tmp, uint32_t n) {
    const sfxdef_t *d = &SFXD[id];
    for (uint32_t i = 0; i < n; i++) tmp[i] = 0.0f;

    for (int li = 0; li < d->n; li++) {
        const layer_t *L = &d->l[li];
        uint32_t s0 = (uint32_t)(L->t0 * (float)AU_RATE);
        uint32_t cnt = (uint32_t)(L->dur * (float)AU_RATE);
        float kt = L->tt > 0.0f ? 1.0f - 1.0f / ((float)AU_RATE * L->tt) : 1.0f;
        float kn = L->nt > 0.0f ? 1.0f - 1.0f / ((float)AU_RATE * L->nt) : 1.0f;
        float et = 1.0f, en = 1.0f, ph = 0.0f, lp = 0.0f;
        float ncomp = (L->nlp > 0.0f && L->nlp < 1.0f)
                          ? sqrtf_((2.0f - L->nlp) / L->nlp) * 0.55f : 1.0f;
        float atk = L->atk * (float)AU_RATE;
        for (uint32_t j = 0; j < cnt && s0 + j < n; j++) {
            float u = (float)j / (float)cnt;
            float s = 0.0f;
            if (L->ta > 0.0f) {
                float fr = L->f1 + (L->f0 - L->f1) * (1.0f - u) * (1.0f - u);
                ph += fr / (float)AU_RATE;
                if (ph >= 1.0f) ph -= 1.0f;
                float w;
                if (L->wave == 0)      w = sinf_(ph * TWO_PI_F);
                else if (L->wave == 1) w = ph < 0.5f ? 0.6f : -0.6f;
                else                   w = (2.0f * ph - 1.0f) * 0.6f;
                s += w * L->ta * et;
            }
            if (L->na > 0.0f) {
                float x = rndf(-1.0f, 1.0f);
                lp += (x - lp) * L->nlp;
                s += lp * ncomp * L->na * en;
            }
            float a = 1.0f;
            if (atk > 1.0f && (float)j < atk) a = (float)j / atk;
            float rem = (float)(cnt - j);
            if (rem < 110.0f) a *= rem / 110.0f;
            tmp[s0 + j] += s * a;
            et *= kt;
            en *= kn;
        }
    }

    float peak = 0.001f;
    for (uint32_t i = 0; i < n; i++) peak = maxf(peak, absf(tmp[i]));
    float k = d->gain * 27000.0f / peak;
    for (uint32_t i = 0; i < n; i++) out[i] = (int16_t)clampf(tmp[i] * k, -32000.0f, 32000.0f);
}

static void audio_init(void) {
    uint32_t total = 0;
    uint32_t maxn = 0;
    for (int i = 0; i < SFX_COUNT; i++) {
        uint32_t n = (uint32_t)(SFXD[i].len * (float)AU_RATE) + 1u;
        sfx_len[i] = n;
        total += n;
        if (n > maxn) maxn = n;
    }

    au_mb = audiod_connect(1500);
    if (!au_mb) { printf("fps3d: audiod is not running, sound is off\n"); return; }
    if (audiod_stream_open(au_mb, AU_RATE, 2, AUDIOD_CARD_DEFAULT, &au_st) != 0) {
        printf("fps3d: audiod refused a stream, sound is off\n");
        munmap(au_mb, sizeof(audiod_shm_t));
        au_mb = NULL;
        return;
    }

    au_pool = (int16_t *)malloc((size_t)total * sizeof(int16_t));
    float *tmp = (float *)malloc((size_t)maxn * sizeof(float));
    if (!au_pool || !tmp) {
        printf("fps3d: out of memory for the sound effects, sound is off\n");
        if (tmp) free(tmp);
        if (au_pool) { free(au_pool); au_pool = NULL; }
        audiod_stream_close(au_mb, &au_st);
        munmap(au_mb, sizeof(audiod_shm_t));
        au_mb = NULL;
        return;
    }

    uint32_t off = 0;
    for (int i = 0; i < SFX_COUNT; i++) {
        sfx_data[i] = au_pool + off;
        sfx_render(i, au_pool + off, tmp, sfx_len[i]);
        off += sfx_len[i];
    }
    free(tmp);
    au_ok = 1;
    printf("fps3d: sound on (audiod stream %u, %u Hz stereo)\n", au_st.id, (unsigned)AU_RATE);
}

static void audio_shutdown(void) {
    if (au_mb) {
        if (au_st.ring) audiod_stream_close(au_mb, &au_st);
        munmap(au_mb, sizeof(audiod_shm_t));
        au_mb = NULL;
    }
    au_ok = 0;
    if (au_pool) { free(au_pool); au_pool = NULL; }
}

static void sfx_play(int id, float vol, float pan, float pitch) {
    if (!au_ok || au_mute || id < 0 || id >= SFX_COUNT || vol < 0.02f) return;
    int slot = -1;
    uint32_t least = 0xFFFFFFFFu;
    for (int i = 0; i < AU_VOICES; i++) {
        if (!au_v[i].on) { slot = i; break; }
        uint32_t left = au_v[i].n - (au_v[i].pos >> 16);
        if (left < least) { least = left; slot = i; }
    }
    voice_t *v = &au_v[slot];
    pan = clampf(pan, -1.0f, 1.0f);
    float l = vol * AU_MASTER * (pan > 0.0f ? 1.0f - pan * 0.85f : 1.0f);
    float r = vol * AU_MASTER * (pan < 0.0f ? 1.0f + pan * 0.85f : 1.0f);
    v->d = sfx_data[id];
    v->n = sfx_len[id];
    v->pos = 0;
    v->step = (uint32_t)(clampf(pitch, 0.5f, 2.0f) * 65536.0f);
    v->vl = (int)(clampf(l, 0.0f, 1.5f) * 256.0f);
    v->vr = (int)(clampf(r, 0.0f, 1.5f) * 256.0f);
    v->on = 1;
}

/* centred effect with a little pitch variation */
static void sfx(int id, float vol) { sfx_play(id, vol, 0.0f, 1.0f + rndf(-0.05f, 0.05f)); }

/* effect placed in the world: quieter with distance, panned by direction */
static void sfx_at(int id, float x, float z, float px, float pz, float pyaw, float vol) {
    float dx = x - px, dz = z - pz;
    float d = sqrtf_(dx * dx + dz * dz);
    float rx = cosf_(pyaw), rz = -sinf_(pyaw);
    float pan = d > 0.05f ? (dx * rx + dz * rz) / d : 0.0f;
    pan *= clampf(d * 0.5f, 0.0f, 1.0f);
    sfx_play(id, vol / (1.0f + d * 0.22f), pan, 1.0f + rndf(-0.05f, 0.05f));
}

/* Tops the stream up to AU_TARGET queued frames; call once per game frame. */
static void audio_pump(void) {
    if (!au_ok) return;
    audiod_stream_t *r = au_st.ring;
    uint32_t head = __atomic_load_n(&r->head, __ATOMIC_ACQUIRE);
    uint32_t tail = __atomic_load_n(&r->tail, __ATOMIC_ACQUIRE);
    uint32_t queued = head - tail;
    if (queued >= AU_TARGET) return;
    uint32_t n = AU_TARGET - queued;
    if (n > AU_CHUNK) n = AU_CHUNK;

    for (uint32_t i = 0; i < n * 2u; i++) au_acc[i] = 0;
    for (int vi = 0; vi < AU_VOICES; vi++) {
        voice_t *v = &au_v[vi];
        if (!v->on) continue;
        for (uint32_t i = 0; i < n; i++) {
            uint32_t idx = v->pos >> 16;
            if (idx >= v->n) { v->on = 0; break; }
            int32_t a = v->d[idx];
            int32_t b = (idx + 1u < v->n) ? v->d[idx + 1u] : 0;
            int32_t s = a + (((b - a) * (int32_t)(v->pos & 0xFFFFu)) >> 16);
            au_acc[i * 2u]      += (s * v->vl) >> 8;
            au_acc[i * 2u + 1u] += (s * v->vr) >> 8;
            v->pos += v->step;
        }
    }
    for (uint32_t i = 0; i < n * 2u; i++) {
        int32_t s = au_acc[i];
        if (s > 32767) s = 32767;
        if (s < -32768) s = -32768;
        au_out[i] = (int16_t)s;
    }
    audiod_stream_write(&au_st, au_out, n);
}

/* ── game state ───────────────────────────────────────────────────────── */
enum { E_GRUNT, E_SHOOTER, E_BRUTE, E_TYPES };
enum { PK_HEALTH, PK_AMMO };
enum { WS_INTRO, WS_FIGHT, WS_CLEAR };

typedef struct {
    float hp, speed, radius, height, scale;
    int   score;
    float dmg, range, cool;
    int   ranged;
    float cr, cg, cb;
} etype_t;

static const etype_t ET[E_TYPES] = {
    /* hp   speed radius height scale score dmg  range cool ranged  colour */
    {  70.0f, 3.2f, 0.38f, 1.8f, 1.00f, 100, 12.0f, 1.05f, 0.90f, 0, 0.62f, 0.20f, 0.16f },
    {  45.0f, 2.3f, 0.36f, 1.8f, 1.00f, 150,  9.0f, 0.00f, 1.60f, 1, 0.38f, 0.22f, 0.72f },
    { 260.0f, 1.9f, 0.60f, 2.6f, 1.45f, 400, 28.0f, 1.55f, 1.40f, 0, 0.28f, 0.46f, 0.22f },
};

typedef struct {
    float x, z, yaw, hp, anim, cool, hurt, atk, strafe_t;
    int   type, on, strafe_dir;
} enemy_t;

typedef struct { float x, y, z, vx, vy, vz, life, dmg; int on; } proj_t;
typedef struct { float x, y, z, vx, vy, vz, life, maxlife, size, r, g, b; int on; } part_t;
typedef struct { float a[3], b[3], life; int on; } tracer_t;
typedef struct { float x, z, t; int type, spot, on; } pick_t;

typedef struct {
    float x, z, vx, vz, yaw, pitch, eye_y, bob, speed;
    float hp;
    int   mag, reserve;
    float fire_cool, reload, flash, kick, hurt, shake, hitmark, killmark, spread;
    int   weapon, smag, sres, sg_load, pump_pend, rl_snd, last_step, hit_snd;
    float swap, heart;
    float dead_t, time;
    int   alive;
    int   score, kills, best;
    int   wave, wstate, to_spawn;
    float wtimer, spawn_timer;
    float msg_t;
    char  msg[48];
    enemy_t  en[MAX_ENEMIES];
    proj_t   pr[MAX_PROJ];
    part_t   pa[MAX_PARTS];
    tracer_t tr[MAX_TRACERS];
    pick_t   pk[MAX_PICKS];
} game_t;

static game_t G;

#define SFX_AT(g, id, ex, ez, v) sfx_at(id, ex, ez, (g)->x, (g)->z, (g)->yaw, v)

static int   cur_mag(const game_t *g)     { return g->weapon ? g->smag : g->mag; }
static int   cur_mag_max(const game_t *g) { return g->weapon ? SG_MAG : MAG_SIZE; }
static int   cur_res(const game_t *g)     { return g->weapon ? g->sres : g->reserve; }
static float reload_total(const game_t *g){ return g->weapon ? SG_SHELL_TIME : RELOAD_TIME; }

static void toast(game_t *g, const char *s, float secs) {
    snprintf(g->msg, sizeof(g->msg), "%s", s);
    g->msg_t = secs;
}

static void spawn_part(game_t *g, float x, float y, float z, float vx, float vy, float vz,
                       float life, float size, float r, float gc, float b) {
    for (int i = 0; i < MAX_PARTS; i++) {
        part_t *p = &g->pa[i];
        if (p->on) continue;
        p->on = 1;
        p->x = x; p->y = y; p->z = z;
        p->vx = vx; p->vy = vy; p->vz = vz;
        p->life = p->maxlife = life;
        p->size = size;
        p->r = r; p->g = gc; p->b = b;
        return;
    }
}

static void burst(game_t *g, float x, float y, float z, int n, float speed, float size,
                  float r, float gc, float b) {
    for (int i = 0; i < n; i++)
        spawn_part(g, x, y, z, rndf(-1.0f, 1.0f) * speed, rndf(0.1f, 1.0f) * speed,
                   rndf(-1.0f, 1.0f) * speed, rndf(0.25f, 0.6f), size, r, gc, b);
}

static void add_pickup(game_t *g, int type, float x, float z, int spot) {
    for (int i = 0; i < MAX_PICKS; i++) {
        pick_t *p = &g->pk[i];
        if (p->on) continue;
        p->on = 1; p->type = type; p->x = x; p->z = z; p->spot = spot;
        p->t = rndf(0.0f, TWO_PI_F);
        return;
    }
}

static void start_wave(game_t *g) {
    g->wave++;
    sfx(SFX_WAVE, 0.7f);
    g->wstate = WS_INTRO;
    g->wtimer = 2.6f;
    int total = n_hspots + n_aspots;
    for (int s = 0; s < total; s++) {
        int have = 0;
        for (int i = 0; i < MAX_PICKS; i++)
            if (g->pk[i].on && g->pk[i].spot == s) have = 1;
        if (!have) add_pickup(g, s < n_hspots ? PK_HEALTH : PK_AMMO, spots[s].x, spots[s].z, s);
    }
    if (g->wave > 1) {
        g->reserve += 15;
        if (g->reserve > RESERVE_MAX) g->reserve = RESERVE_MAX;
        g->sres = (int)minf((float)(g->sres + 4), (float)SG_RESERVE_MAX);
    }
}

static void game_reset(game_t *g) {
    int best = g->best;
    memset(g, 0, sizeof(*g));
    g->best = best;
    g->x = start_x;
    g->z = start_z;
    g->yaw = 0.0f;
    g->eye_y = EYE_H;
    g->hp = 100.0f;
    g->mag = MAG_SIZE;
    g->reserve = START_RESERVE;
    g->weapon = 0;
    g->smag = SG_MAG;
    g->sres = SG_START_RES;
    g->alive = 1;
    df_cx = -1000;
    start_wave(g);
    toast(g, "CLICK: MOUSE LOOK   1/2: WEAPONS   ESC: FREE", 6.0f);
}

static void hurt_player(game_t *g, float dmg) {
    if (!g->alive) return;
    g->hp -= dmg;
    g->hurt = 0.45f;
    g->shake = 0.05f;
    sfx(SFX_HURT, clampf(0.5f + dmg * 0.02f, 0.5f, 1.0f));
    if (g->hp <= 0.0f) {
        sfx(SFX_DEATH, 1.0f);
        g->hp = 0.0f;
        g->alive = 0;
        g->dead_t = 0.0f;
        if (g->score > g->best) g->best = g->score;
    }
}

static int count_enemies(const game_t *g) {
    int n = 0;
    for (int i = 0; i < MAX_ENEMIES; i++) if (g->en[i].on) n++;
    return n;
}

static void spawn_enemy(game_t *g, int type) {
    enemy_t *e = NULL;
    for (int i = 0; i < MAX_ENEMIES; i++) if (!g->en[i].on) { e = &g->en[i]; break; }
    if (!e) return;

    /* a spawn point well away from the player, picked at random */
    int cand[16], nc = 0, far_i = 0;
    float far_d = -1.0f;
    for (int i = 0; i < n_spawns; i++) {
        float dx = spawns[i].x - g->x, dz = spawns[i].z - g->z;
        float d = dx * dx + dz * dz;
        if (d > far_d) { far_d = d; far_i = i; }
        if (d > 81.0f) cand[nc++] = i;
    }
    int pick = nc ? cand[rnd() % (uint32_t)nc] : far_i;

    float scale = 1.0f + 0.08f * (float)(g->wave - 1);
    memset(e, 0, sizeof(*e));
    e->on = 1;
    e->type = type;
    e->x = spawns[pick].x + rndf(-0.3f, 0.3f);
    e->z = spawns[pick].z + rndf(-0.3f, 0.3f);
    e->hp = ET[type].hp * scale;
    e->yaw = rndf(-PI_F, PI_F);
    e->anim = rndf(0.0f, TWO_PI_F);
    e->cool = rndf(0.4f, 1.2f);
    e->strafe_dir = (rnd() & 1u) ? 1 : -1;
    e->strafe_t = rndf(0.8f, 2.0f);
    SFX_AT(g, SFX_SPAWN, e->x, e->z, 0.7f);
}

static void kill_enemy(game_t *g, enemy_t *e, int head) {
    const etype_t *t = &ET[e->type];
    e->on = 0;
    g->kills++;
    g->score += t->score + (head ? 50 : 0);
    g->killmark = 0.35f;
    sfx(SFX_KILL, 0.55f);
    SFX_AT(g, SFX_DIE, e->x, e->z, 0.9f);
    burst(g, e->x, t->height * 0.6f, e->z, 16, 4.5f, 0.09f * t->scale, 0.9f, 0.25f, 0.15f);
    burst(g, e->x, t->height * 0.6f, e->z, 6, 3.0f, 0.06f, 1.0f, 0.7f, 0.2f);
    uint32_t r = rnd() % 100u;
    if (r < 14u)      add_pickup(g, PK_HEALTH, e->x, e->z, -1);
    else if (r < 40u) add_pickup(g, PK_AMMO, e->x, e->z, -1);
}

/* ── player ───────────────────────────────────────────────────────────── */
/* One hitscan ray. falloff > 0: damage drops with distance (shotgun pellets);
 * light: fewer sparks, for many rays per shot. */
static void fire_ray(game_t *g, float yaw, float pit, float dmg, float falloff, int light) {
    float cp = cosf_(pit);
    float dx = cp * sinf_(yaw), dy = sinf_(pit), dz = cp * cosf_(yaw);
    float ox = g->x, oy = g->eye_y, oz = g->z;

    float t = SHOT_RANGE;
    t = minf(t, ray2d(ox, oz, dx, dz, t));
    if (dy < -1e-5f) t = minf(t, -oy / dy);
    if (dy >  1e-5f) t = minf(t, (WALL_H - oy) / dy);

    int hit = -1;
    float ht = t, hy = 0.0f;
    for (int i = 0; i < MAX_ENEMIES; i++) {
        const enemy_t *e = &g->en[i];
        if (!e->on) continue;
        const etype_t *et = &ET[e->type];
        float rx = ox - e->x, rz = oz - e->z;
        float a = dx * dx + dz * dz;
        float b = rx * dx + rz * dz;
        float c = rx * rx + rz * rz - et->radius * et->radius;
        float disc = b * b - a * c;
        if (disc < 0.0f || a < 1e-6f) continue;
        float t0 = (-b - sqrtf_(disc)) / a;
        if (t0 < 0.0f || t0 > ht) continue;
        float y = oy + dy * t0;
        if (y < 0.0f || y > et->height) continue;
        hit = i; ht = t0; hy = y;
    }

    float px = ox + dx * ht, py = oy + dy * ht, pz = oz + dz * ht;
    if (hit >= 0) {
        enemy_t *e = &g->en[hit];
        const etype_t *et = &ET[e->type];
        int head = hy > et->height * HEAD_FRAC;
        float mult = falloff > 0.0f ? clampf(1.0f - 0.65f * (ht - 5.0f) / falloff, 0.35f, 1.0f) : 1.0f;
        e->hp -= (head ? dmg * 2.0f : dmg) * mult;
        if (!g->hit_snd) { g->hit_snd = 1; sfx(head ? SFX_HEAD : SFX_HIT, 0.7f); }
        e->hurt = 0.14f;
        g->hitmark = 0.18f;
        burst(g, px, py, pz, light ? 3 : 5, 2.5f, 0.05f, 0.9f, 0.2f, 0.12f);
        if (e->hp <= 0.0f) kill_enemy(g, e, head);
    } else {
        burst(g, px, py, pz, light ? 2 : 6, 2.2f, 0.04f, 1.0f, 0.8f, 0.4f);
    }

    /* tracer from the muzzle to wherever the shot ended */
    float R[3], U[3], F[3];
    view_basis(g->yaw, g->pitch, R, U, F);
    for (int i = 0; i < MAX_TRACERS; i++) {
        tracer_t *tr = &g->tr[i];
        if (tr->on) continue;
        tr->on = 1;
        tr->life = 0.07f;
        tr->a[0] = ox + R[0] * 0.23f - U[0] * 0.15f + F[0] * 1.0f;
        tr->a[1] = oy + R[1] * 0.23f - U[1] * 0.15f + F[1] * 1.0f;
        tr->a[2] = oz + R[2] * 0.23f - U[2] * 0.15f + F[2] * 1.0f;
        tr->b[0] = px; tr->b[1] = py; tr->b[2] = pz;
        break;
    }
}

static void player_shoot(game_t *g) {
    g->hit_snd = 0;
    if (g->weapon == 0) {
        float yaw = g->yaw + rndf(-g->spread, g->spread);
        float pit = g->pitch + rndf(-g->spread, g->spread);
        fire_ray(g, yaw, pit, SHOT_DAMAGE, 0.0f, 0);
        g->mag--;
        g->fire_cool = FIRE_INTERVAL;
        g->flash = 0.06f;
        g->kick = 1.0f;
        g->pitch = clampf(g->pitch + 0.010f, -PITCH_LIMIT, PITCH_LIMIT);
        g->spread = minf(g->spread + 0.006f, 0.035f);
        sfx_play(SFX_RIFLE, 0.9f, 0.0f, 1.0f + rndf(-0.05f, 0.05f));
    } else {
        for (int i = 0; i < SG_PELLETS; i++) {
            float a = rndf(0.0f, TWO_PI_F);
            float r = i == 0 ? 0.0f : sqrtf_(rndf(0.0f, 1.0f)) * SG_CONE;
            fire_ray(g, g->yaw + cosf_(a) * r, g->pitch + sinf_(a) * r, SG_DMG, 20.0f, 1);
        }
        g->smag--;
        g->fire_cool = SG_INTERVAL;
        g->pump_pend = 1;
        g->flash = 0.09f;
        g->kick = 2.2f;
        g->pitch = clampf(g->pitch + 0.045f, -PITCH_LIMIT, PITCH_LIMIT);
        g->spread = minf(g->spread + 0.02f, 0.05f);
        sfx_play(SFX_SHOTGUN, 1.0f, 0.0f, 1.0f + rndf(-0.04f, 0.04f));
    }
}

static void player_update(game_t *g, float dt, int fwd, int back, int left, int right,
                          int turnl, int turnr, int lookup, int lookdn, int fire,
                          int sprint, float mdx, float mdy, int want_reload, int want_weapon) {
    g->time += dt;

    if (g->alive) {
        g->yaw = wrap_pi(g->yaw + (float)(turnr - turnl) * TURN_SPEED * dt + mdx * MOUSE_SENS);
        g->pitch = clampf(g->pitch + (float)(lookup - lookdn) * 1.5f * dt - mdy * MOUSE_SENS,
                          -PITCH_LIMIT, PITCH_LIMIT);

        float fx = sinf_(g->yaw), fz = cosf_(g->yaw);
        float rx = fz, rz = -fx;
        float fw = (float)(fwd - back), st = (float)(right - left);
        float wx = fx * fw + rx * st, wz = fz * fw + rz * st;
        float wl = sqrtf_(wx * wx + wz * wz);
        float spd = sprint ? SPRINT_SPEED : WALK_SPEED;
        if (wl > 1.0f) { wx /= wl; wz /= wl; }
        float k = clampf(dt * 11.0f, 0.0f, 1.0f);
        g->vx += (wx * spd - g->vx) * k;
        g->vz += (wz * spd - g->vz) * k;
        move_ent(&g->x, &g->z, g->vx * dt, g->vz * dt, PLAYER_R);
        g->speed = sqrtf_(g->vx * g->vx + g->vz * g->vz);

        float mv = clampf(g->speed / WALK_SPEED, 0.0f, 1.4f);
        g->bob += dt * (6.0f + 3.0f * mv) * (mv > 0.05f ? 1.0f : 0.0f);
        g->eye_y = EYE_H + sinf_(g->bob * 1.0f) * 0.045f * mv;

        /* timers */
        g->fire_cool = maxf(0.0f, g->fire_cool - dt);
        g->spread = maxf(0.004f + mv * 0.008f, g->spread - dt * 0.07f);

        g->swap = maxf(0.0f, g->swap - dt);
        if (want_weapon) {
            int nw = want_weapon == 3 ? !g->weapon : want_weapon - 1;
            if (nw != g->weapon) {
                g->weapon = nw;
                g->reload = 0.0f; g->sg_load = 0; g->rl_snd = 0; g->pump_pend = 0;
                g->swap = SWAP_TIME; g->flash = 0.0f; g->fire_cool = 0.0f;
                sfx(SFX_SWITCH, 0.6f);
            }
        }

        if (g->weapon == 0) {
            if (g->reload > 0.0f) {
                g->reload -= dt;
                if (g->rl_snd && g->reload < 0.32f) { g->rl_snd = 0; sfx(SFX_MAGIN, 0.8f); }
                if (g->reload <= 0.0f) {
                    int need = MAG_SIZE - g->mag;
                    if (need > g->reserve) need = g->reserve;
                    g->mag += need;
                    g->reserve -= need;
                    g->reload = 0.0f;
                }
            } else if (g->swap <= 0.0f &&
                       ((want_reload && g->mag < MAG_SIZE && g->reserve > 0) ||
                        (g->mag <= 0 && g->reserve > 0))) {
                g->reload = RELOAD_TIME;
                g->rl_snd = 1;
                sfx(SFX_MAGOUT, 0.8f);
            }
            if (fire && g->reload <= 0.0f && g->fire_cool <= 0.0f && g->swap <= 0.0f) {
                if (g->mag > 0) player_shoot(g);
                else if (g->reserve <= 0) { g->fire_cool = 0.3f; sfx(SFX_CLICK, 0.7f); }
            }
        } else {
            if (g->pump_pend && g->fire_cool <= SG_PUMP_AT) {
                g->pump_pend = 0;
                sfx(SFX_PUMP, 0.8f);
            }
            if (g->sg_load) {
                g->reload -= dt;
                if (fire && g->smag > 0 && g->fire_cool <= 0.0f) {
                    g->sg_load = 0;                 /* firing interrupts loading */
                    g->reload = 0.0f;
                } else if (g->reload <= 0.0f) {
                    g->smag++;
                    g->sres--;
                    sfx(SFX_SHELL, 0.75f);
                    if (g->smag < SG_MAG && g->sres > 0) g->reload = SG_SHELL_TIME;
                    else { g->sg_load = 0; g->reload = 0.0f; }
                }
            } else if (g->swap <= 0.0f && g->fire_cool <= 0.0f && g->sres > 0 &&
                       g->smag < SG_MAG && (want_reload || g->smag <= 0)) {
                g->sg_load = 1;
                g->reload = SG_SHELL_TIME;
            }
            if (!g->sg_load && fire && g->fire_cool <= 0.0f && g->swap <= 0.0f) {
                if (g->smag > 0) player_shoot(g);
                else if (g->sres <= 0) { g->fire_cool = 0.3f; sfx(SFX_CLICK, 0.7f); }
            }
        }

        /* footsteps on every half bob cycle, a heartbeat when badly hurt */
        int stp = (int)floorf_(g->bob / PI_F);
        if (mv > 0.25f && stp != g->last_step) sfx(SFX_STEP, 0.2f + 0.1f * mv);
        g->last_step = stp;
        if (g->hp < 30.0f) {
            g->heart -= dt;
            if (g->heart <= 0.0f) { g->heart = 0.85f; sfx(SFX_HEART, 0.7f); }
        }
    } else {
        g->dead_t += dt;
        g->vx = g->vz = 0.0f;
        g->speed = 0.0f;
        g->eye_y += (0.45f - g->eye_y) * clampf(dt * 3.0f, 0.0f, 1.0f);
        g->pitch += (0.5f - g->pitch) * clampf(dt * 1.5f, 0.0f, 1.0f);
    }

    g->flash   = maxf(0.0f, g->flash - dt);
    g->kick    = maxf(0.0f, g->kick - dt * 9.0f);
    g->hurt    = maxf(0.0f, g->hurt - dt);
    g->shake   = maxf(0.0f, g->shake - dt * 0.2f);
    g->hitmark = maxf(0.0f, g->hitmark - dt);
    g->killmark = maxf(0.0f, g->killmark - dt);
    if (g->msg_t > 0.0f) g->msg_t -= dt;
}

/* ── enemies ──────────────────────────────────────────────────────────── */
static void enemy_fire(game_t *g, enemy_t *e) {
    for (int i = 0; i < MAX_PROJ; i++) {
        proj_t *p = &g->pr[i];
        if (p->on) continue;
        float sx = e->x + sinf_(e->yaw) * 0.5f, sz = e->z + cosf_(e->yaw) * 0.5f, sy = 1.25f;
        float tx = g->x + rndf(-0.15f, 0.15f), ty = g->eye_y - 0.35f, tz = g->z + rndf(-0.15f, 0.15f);
        float dx = tx - sx, dy = ty - sy, dz = tz - sz;
        float len = sqrtf_(dx * dx + dy * dy + dz * dz);
        if (len < 0.01f) return;
        float spd = minf(9.0f + 0.4f * (float)g->wave, 15.0f);
        p->on = 1;
        p->x = sx; p->y = sy; p->z = sz;
        p->vx = dx / len * spd; p->vy = dy / len * spd; p->vz = dz / len * spd;
        p->life = 4.0f;
        p->dmg = ET[E_SHOOTER].dmg + (float)g->wave * 0.5f;
        e->cool = maxf(0.9f, ET[E_SHOOTER].cool + rndf(0.0f, 0.8f) - 0.04f * (float)g->wave);
        e->atk = 0.25f;
        SFX_AT(g, SFX_ORB, e->x, e->z, 0.8f);
        return;
    }
}

static void enemy_update(game_t *g, int idx, float dt) {
    enemy_t *e = &g->en[idx];
    const etype_t *t = &ET[e->type];
    float dx = g->x - e->x, dz = g->z - e->z;
    float dist = sqrtf_(dx * dx + dz * dz);
    if (dist < 0.001f) dist = 0.001f;

    e->hurt = maxf(0.0f, e->hurt - dt);
    e->cool = maxf(0.0f, e->cool - dt);
    e->atk  = maxf(0.0f, e->atk - dt);

    float want = atan2f_(dx, dz);
    float turn = 8.0f * dt;
    e->yaw = wrap_pi(e->yaw + clampf(wrap_pi(want - e->yaw), -turn, turn));

    int los = ray2d(e->x, e->z, dx, dz, 1.0f) >= 0.999f;
    float mx = 0.0f, mz = 0.0f, spd = t->speed;

    if (g->alive) {
        /* head for the player: straight if visible, else down the distance field */
        float tx = dx / dist, tz = dz / dist;
        if (!los) {
            int nx, nz;
            if (best_neighbour((int)floorf_(e->x), (int)floorf_(e->z), &nx, &nz)) {
                float ax = (float)nx + 0.5f - e->x, az = (float)nz + 0.5f - e->z;
                float al = sqrtf_(ax * ax + az * az);
                if (al > 0.001f) { tx = ax / al; tz = az / al; }
            }
        }

        if (t->ranged) {
            if (los && dist < 12.0f) {
                e->strafe_t -= dt;
                if (e->strafe_t <= 0.0f) {
                    e->strafe_dir = -e->strafe_dir;
                    e->strafe_t = rndf(1.0f, 2.5f);
                }
                if (dist < 5.5f) { mx = -tx * 0.9f; mz = -tz * 0.9f; }
                else if (dist > 9.0f) { mx = tx; mz = tz; }
                mx += -tz * (float)e->strafe_dir * 0.6f;
                mz +=  tx * (float)e->strafe_dir * 0.6f;
                if (e->cool <= 0.0f && dist < 16.0f) enemy_fire(g, e);
            } else {
                mx = tx; mz = tz;
            }
        } else {
            if (dist > t->radius + PLAYER_R + 0.15f) { mx = tx; mz = tz; }
            if (dist < t->range && e->cool <= 0.0f) {
                SFX_AT(g, SFX_SWING, e->x, e->z, 0.8f);
                hurt_player(g, t->dmg);
                e->cool = t->cool;
                e->atk = 0.35f;
            }
        }
    }

    float ml = sqrtf_(mx * mx + mz * mz);
    if (ml > 0.01f) {
        if (ml > 1.0f) { mx /= ml; mz /= ml; ml = 1.0f; }
        move_ent(&e->x, &e->z, mx * spd * dt, mz * spd * dt, t->radius);
        e->anim += dt * (4.0f + spd * 1.6f) * ml;
    }

    /* keep enemies from standing inside each other */
    for (int j = 0; j < MAX_ENEMIES; j++) {
        if (j == idx || !g->en[j].on) continue;
        const enemy_t *o = &g->en[j];
        float ox = e->x - o->x, oz = e->z - o->z;
        float rs = t->radius + ET[o->type].radius;
        float d2 = ox * ox + oz * oz;
        if (d2 < rs * rs && d2 > 1e-6f) {
            float d = sqrtf_(d2);
            float push = (rs - d) * 0.5f / d;
            move_ent(&e->x, &e->z, ox * push, oz * push, t->radius);
        }
    }
}

static void proj_update(game_t *g, float dt) {
    for (int i = 0; i < MAX_PROJ; i++) {
        proj_t *p = &g->pr[i];
        if (!p->on) continue;
        p->life -= dt;
        if (p->life <= 0.0f) { p->on = 0; continue; }
        for (int s = 0; s < 2 && p->on; s++) {
            p->x += p->vx * dt * 0.5f;
            p->y += p->vy * dt * 0.5f;
            p->z += p->vz * dt * 0.5f;
            if (is_wall((int)floorf_(p->x), (int)floorf_(p->z)) || p->y < 0.0f || p->y > WALL_H) {
                burst(g, p->x, clampf(p->y, 0.05f, WALL_H - 0.05f), p->z, 6, 2.0f, 0.05f, 1.0f, 0.5f, 0.15f);
                SFX_AT(g, SFX_ORBHIT, p->x, p->z, 0.6f);
                p->on = 0;
                break;
            }
            if (g->alive) {
                float ddx = p->x - g->x, ddz = p->z - g->z;
                if (ddx * ddx + ddz * ddz < 0.45f * 0.45f && p->y > 0.1f && p->y < g->eye_y + 0.2f) {
                    hurt_player(g, p->dmg);
                    sfx(SFX_ORBHIT, 0.6f);
                    burst(g, p->x, p->y, p->z, 8, 2.5f, 0.05f, 1.0f, 0.5f, 0.15f);
                    p->on = 0;
                }
            }
        }
    }
}

static void fx_update(game_t *g, float dt) {
    for (int i = 0; i < MAX_PARTS; i++) {
        part_t *p = &g->pa[i];
        if (!p->on) continue;
        p->life -= dt;
        if (p->life <= 0.0f) { p->on = 0; continue; }
        p->vy -= 9.0f * dt;
        p->x += p->vx * dt; p->y += p->vy * dt; p->z += p->vz * dt;
        if (p->y < 0.03f) { p->y = 0.03f; p->vx *= 0.5f; p->vz *= 0.5f; p->vy = 0.0f; }
        if (is_wall((int)floorf_(p->x), (int)floorf_(p->z))) {
            p->x -= p->vx * dt;
            p->z -= p->vz * dt;
            p->vx = p->vz = 0.0f;
        }
    }
    for (int i = 0; i < MAX_TRACERS; i++) {
        tracer_t *t = &g->tr[i];
        if (!t->on) continue;
        t->life -= dt;
        if (t->life <= 0.0f) t->on = 0;
    }
    for (int i = 0; i < MAX_PICKS; i++) {
        pick_t *p = &g->pk[i];
        if (!p->on) continue;
        p->t += dt;
        if (!g->alive) continue;
        float dx = p->x - g->x, dz = p->z - g->z;
        if (dx * dx + dz * dz > 0.85f * 0.85f) continue;
        if (p->type == PK_HEALTH) {
            if (g->hp >= 100.0f) continue;
            g->hp = minf(100.0f, g->hp + 35.0f);
            toast(g, "+35 HEALTH", 1.4f);
            sfx(SFX_PICK_HP, 0.8f);
        } else {
            if (g->reserve >= RESERVE_MAX && g->sres >= SG_RESERVE_MAX) continue;
            g->reserve += 30;
            if (g->reserve > RESERVE_MAX) g->reserve = RESERVE_MAX;
            g->sres += 8;
            if (g->sres > SG_RESERVE_MAX) g->sres = SG_RESERVE_MAX;
            toast(g, "+30 AMMO  +8 SHELLS", 1.4f);
            sfx(SFX_PICK_AMMO, 0.8f);
        }
        p->on = 0;
    }
}

static void wave_update(game_t *g, float dt) {
    int alive_en = count_enemies(g);
    switch (g->wstate) {
    case WS_INTRO:
        g->wtimer -= dt;
        if (g->wtimer <= 0.0f) {
            g->wstate = WS_FIGHT;
            g->to_spawn = 5 + 2 * g->wave;
            if (g->to_spawn > 40) g->to_spawn = 40;
            g->spawn_timer = 0.3f;
        }
        break;
    case WS_FIGHT: {
        int cap = 7 + g->wave / 2;
        if (cap > 14) cap = 14;
        if (g->to_spawn > 0) {
            g->spawn_timer -= dt;
            if (g->spawn_timer <= 0.0f && alive_en < cap) {
                int roll = (int)(rnd() % 100u);
                int brute_pct = g->wave >= 3 ? 8 + (g->wave - 3) * 4 : 0;
                if (brute_pct > 28) brute_pct = 28;
                int shoot_pct = g->wave >= 2 ? 30 : 0;
                int type = E_GRUNT;
                if (roll < brute_pct) type = E_BRUTE;
                else if (roll < brute_pct + shoot_pct) type = E_SHOOTER;
                spawn_enemy(g, type);
                g->to_spawn--;
                g->spawn_timer = maxf(0.35f, 1.0f - 0.05f * (float)g->wave);
            }
        } else if (alive_en == 0) {
            g->wstate = WS_CLEAR;
            g->wtimer = 3.0f;
            g->score += 250 * g->wave;
            if (g->score > g->best) g->best = g->score;
            toast(g, "WAVE BONUS", 2.5f);
            sfx(SFX_CLEAR, 0.8f);
        }
        break;
    }
    case WS_CLEAR:
        g->wtimer -= dt;
        if (g->wtimer <= 0.0f) start_wave(g);
        break;
    }
}

static void game_step(game_t *g, float dt, int fwd, int back, int left, int right,
                      int turnl, int turnr, int lookup, int lookdn, int fire,
                      int sprint, float mdx, float mdy, int want_reload, int want_weapon) {
    player_update(g, dt, fwd, back, left, right, turnl, turnr, lookup, lookdn, fire,
                  sprint, mdx, mdy, want_reload, want_weapon);

    int cx = (int)floorf_(g->x), cz = (int)floorf_(g->z);
    if (cx != df_cx || cz != df_cz) compute_df(cx, cz);

    for (int i = 0; i < MAX_ENEMIES; i++)
        if (g->en[i].on) enemy_update(g, i, dt);
    proj_update(g, dt);
    fx_update(g, dt);
    if (g->alive) wave_update(g, dt);
}

/* ── scene ────────────────────────────────────────────────────────────── */
static void ebox(const enemy_t *e, float s, float c, float lx, float ly, float lz,
                 float hx, float hy, float hz, float r, float g, float b, float m) {
    box_sc(e->x + lx * c + lz * s, ly, e->z - lx * s + lz * c, hx, hy, hz, s, c, r, g, b, m);
}

static void draw_enemy(const enemy_t *e) {
    const etype_t *t = &ET[e->type];
    float s = sinf_(e->yaw), c = cosf_(e->yaw), k = t->scale;
    float cr = t->cr, cg = t->cg, cb = t->cb;
    if (e->hurt > 0.0f) {
        float m = clampf(e->hurt * 7.0f, 0.0f, 1.0f) * 0.85f;
        cr += (1.0f - cr) * m; cg += (1.0f - cg) * m; cb += (1.0f - cb) * m;
    }
    float sw = sinf_(e->anim) * 0.17f * k;
    float arm = e->atk > 0.0f ? 0.34f * k : -sw * 0.8f;
    float lean = e->atk > 0.0f ? 0.10f * k : 0.0f;

    /* legs */
    ebox(e, s, c, -0.14f * k, 0.40f * k,  sw, 0.10f * k, 0.40f * k, 0.12f * k, cr * 0.5f, cg * 0.5f, cb * 0.5f, MAT_FLAT);
    ebox(e, s, c,  0.14f * k, 0.40f * k, -sw, 0.10f * k, 0.40f * k, 0.12f * k, cr * 0.5f, cg * 0.5f, cb * 0.5f, MAT_FLAT);
    /* torso and belt */
    ebox(e, s, c, 0.0f, 1.12f * k, lean, 0.28f * k, 0.34f * k, 0.16f * k, cr, cg, cb, MAT_FLAT);
    ebox(e, s, c, 0.0f, 0.80f * k, lean, 0.29f * k, 0.05f * k, 0.17f * k, cr * 0.4f, cg * 0.4f, cb * 0.4f, MAT_FLAT);
    /* arms */
    ebox(e, s, c, -0.38f * k, 1.10f * k, arm + lean, 0.08f * k, 0.32f * k, 0.09f * k, cr * 0.8f, cg * 0.8f, cb * 0.8f, MAT_FLAT);
    ebox(e, s, c,  0.38f * k, 1.10f * k, -arm * 0.5f + lean, 0.08f * k, 0.32f * k, 0.09f * k, cr * 0.8f, cg * 0.8f, cb * 0.8f, MAT_FLAT);
    /* head and glowing eyes */
    ebox(e, s, c, 0.0f, 1.66f * k, lean, 0.17f * k, 0.17f * k, 0.17f * k, 0.55f, 0.52f, 0.50f, MAT_FLAT);
    ebox(e, s, c, -0.08f * k, 1.69f * k, 0.17f * k + lean, 0.045f * k, 0.03f * k, 0.012f * k, 1.0f, 0.15f, 0.08f, MAT_EMIT);
    ebox(e, s, c,  0.08f * k, 1.69f * k, 0.17f * k + lean, 0.045f * k, 0.03f * k, 0.012f * k, 1.0f, 0.15f, 0.08f, MAT_EMIT);
    if (t->ranged)
        ebox(e, s, c, 0.38f, 1.10f, 0.32f, 0.05f, 0.06f, 0.30f, 0.12f, 0.12f, 0.14f, MAT_FLAT);
    if (e->type == E_SHOOTER)
        ebox(e, s, c, 0.0f, 1.20f, 0.17f, 0.10f, 0.10f, 0.012f, 0.8f, 0.3f, 1.0f, MAT_EMIT);
    if (e->type == E_BRUTE) {
        ebox(e, s, c, -0.36f * k, 1.50f * k, lean, 0.12f * k, 0.06f * k, 0.14f * k, cr * 0.6f, cg * 0.6f, cb * 0.6f, MAT_FLAT);
        ebox(e, s, c,  0.36f * k, 1.50f * k, lean, 0.12f * k, 0.06f * k, 0.14f * k, cr * 0.6f, cg * 0.6f, cb * 0.6f, MAT_FLAT);
    }
}

static void draw_pickup(const pick_t *p) {
    float bob = 0.18f + 0.07f * sinf_(p->t * 2.5f);
    float s = sinf_(p->t * 1.4f), c = cosf_(p->t * 1.4f);
    if (p->type == PK_HEALTH) {
        float y = bob + 0.22f;
        box_sc(p->x, y, p->z, 0.20f, 0.20f, 0.20f, s, c, 0.92f, 0.92f, 0.95f, MAT_FLAT);
        box_sc(p->x, y, p->z, 0.21f, 0.07f, 0.21f, s, c, 0.95f, 0.10f, 0.10f, MAT_EMIT);
        box_sc(p->x, y, p->z, 0.07f, 0.21f, 0.21f, s, c, 0.95f, 0.10f, 0.10f, MAT_EMIT);
        box_sc(p->x, y, p->z, 0.21f, 0.21f, 0.07f, s, c, 0.95f, 0.10f, 0.10f, MAT_EMIT);
    } else {
        float y = bob + 0.16f;
        box_sc(p->x, y, p->z, 0.24f, 0.15f, 0.15f, s, c, 0.40f, 0.36f, 0.12f, MAT_FLAT);
        box_sc(p->x, y, p->z, 0.04f, 0.16f, 0.16f, s, c, 1.0f, 0.80f, 0.15f, MAT_EMIT);
        box_sc(p->x + 0.0f, y, p->z, 0.25f, 0.03f, 0.03f, s, c, 1.0f, 0.80f, 0.15f, MAT_EMIT);
    }
}

static void build_scene(const game_t *g, float ryaw) {
    nverts = 0;

    /* walls: only the faces that look at the camera and are not behind it */
    float fx = sinf_(ryaw), fz = cosf_(ryaw);
    for (int z = 0; z < MAP_H; z++) {
        for (int x = 0; x < MAP_W; x++) {
            uint8_t mask = open_faces[z][x];
            if (!mask) continue;
            float tx = (float)x + 0.5f - cam_p[0], tz = (float)z + 0.5f - cam_p[2];
            if (tx * fx + tz * fz < -1.2f) continue;
            float r = 0.50f, gg = 0.53f, b = 0.62f;
            if (tile[z][x] == '%') { r = 0.72f; gg = 0.30f; b = 0.26f; }
            if (tile[z][x] == '=') { r = 0.22f; gg = 0.55f; b = 0.60f; }
            float x0 = (float)x, z0 = (float)z;
            if ((mask & 1) && cam_p[0] < x0)          wall_face(x0, z0, x0, z0 + 1.0f, -1.0f, 0.0f, r, gg, b);
            if ((mask & 2) && cam_p[0] > x0 + 1.0f)   wall_face(x0 + 1.0f, z0, x0 + 1.0f, z0 + 1.0f, 1.0f, 0.0f, r, gg, b);
            if ((mask & 4) && cam_p[2] < z0)          wall_face(x0, z0, x0 + 1.0f, z0, 0.0f, -1.0f, r, gg, b);
            if ((mask & 8) && cam_p[2] > z0 + 1.0f)   wall_face(x0, z0 + 1.0f, x0 + 1.0f, z0 + 1.0f, 0.0f, 1.0f, r, gg, b);
        }
    }

    /* floor and ceiling in 6x6 cell chunks; the shader draws the pattern */
    for (int cz = 0; cz < MAP_H; cz += 6) {
        for (int cx = 0; cx < MAP_W; cx += 6) {
            quad_h((float)cx, (float)(cx + 6), (float)cz, (float)(cz + 6), 0.0f, 1.0f,
                   0.62f, 0.62f, 0.68f, MAT_FLOOR);
            quad_h((float)cx, (float)(cx + 6), (float)cz, (float)(cz + 6), WALL_H, -1.0f,
                   0.45f, 0.47f, 0.56f, MAT_CEIL);
        }
    }

    for (int i = 0; i < MAX_PICKS; i++)
        if (g->pk[i].on) draw_pickup(&g->pk[i]);

    for (int i = 0; i < MAX_ENEMIES; i++) {
        const enemy_t *e = &g->en[i];
        if (!e->on) continue;
        float tx = e->x - cam_p[0], tz = e->z - cam_p[2];
        if (tx * fx + tz * fz < -1.5f) continue;
        draw_enemy(e);
    }

    for (int i = 0; i < MAX_PROJ; i++) {
        const proj_t *p = &g->pr[i];
        if (!p->on) continue;
        box_sc(p->x, p->y, p->z, 0.13f, 0.13f, 0.13f, 0.0f, 1.0f, 1.0f, 0.55f, 0.15f, MAT_EMIT);
        box_sc(p->x, p->y, p->z, 0.07f, 0.07f, 0.07f, 0.7f, 0.7f, 1.0f, 0.95f, 0.7f, MAT_EMIT);
    }

    for (int i = 0; i < MAX_PARTS; i++) {
        const part_t *p = &g->pa[i];
        if (!p->on) continue;
        float f = p->life / p->maxlife;
        float sz = p->size * (0.4f + 0.6f * f);
        box_sc(p->x, p->y, p->z, sz, sz, sz, 0.0f, 1.0f, p->r, p->g, p->b, MAT_EMIT);
    }

    for (int i = 0; i < MAX_TRACERS; i++) {
        const tracer_t *t = &g->tr[i];
        if (!t->on) continue;
        beam(t->a, t->b, 0.012f + 0.02f * (t->life / 0.07f), 1.0f, 0.9f, 0.5f);
    }

    /* never hand the GPU an empty draw */
    if (nverts == 0) {
        for (int i = 0; i < 3; i++) put_vtx(0, 0, 0, 0, 1, 0, 0, 0, 0, 0);
    }
}

static void build_gun(const game_t *g, float ryaw, float rpitch) {
    view_basis(ryaw, rpitch, vR, vU, vF);
    if (!g->alive) {
        for (int i = 0; i < 3; i++) put_vtx(0, 0, 0, 0, 1, 0, 0, 0, 0, 0);
        return;
    }
    float mv = clampf(g->speed / WALK_SPEED, 0.0f, 1.4f);
    float bobx = sinf_(g->bob * 0.5f) * 0.014f * mv;
    float boby = absf(sinf_(g->bob)) * 0.012f * mv;
    float dip = 0.0f;
    float pump = 0.0f;
    if (g->weapon == 0) {
        if (g->reload > 0.0f) dip = sinf_((1.0f - g->reload / RELOAD_TIME) * PI_F) * 0.24f;
    } else {
        if (g->sg_load) dip = 0.08f + 0.04f * sinf_((1.0f - g->reload / SG_SHELL_TIME) * PI_F);
        else if (g->fire_cool > 0.2f && g->fire_cool < 0.7f)
            pump = sinf_((0.7f - g->fire_cool) / 0.5f * PI_F);
    }
    float sw = g->swap / SWAP_TIME;
    float ox = 0.23f + bobx;
    float oy = -0.20f + boby - dip - sw * sw * 0.40f + (g->weapon ? g->kick * 0.012f : 0.0f);
    float oz = -g->kick * 0.07f;

    float mzf = 1.08f, mzy = 0.015f, mzs = 1.0f;
    if (g->weapon == 0) {
        vbox(ox, oy + 0.000f, oz + 0.50f, 0.032f, 0.045f, 0.240f, 0.17f, 0.18f, 0.21f, MAT_FLAT);   /* receiver */
        vbox(ox, oy + 0.015f, oz + 0.86f, 0.013f, 0.013f, 0.200f, 0.36f, 0.38f, 0.43f, MAT_FLAT);   /* barrel   */
        vbox(ox, oy + 0.012f, oz + 0.72f, 0.022f, 0.022f, 0.100f, 0.12f, 0.12f, 0.14f, MAT_FLAT);   /* shroud   */
        vbox(ox, oy + 0.058f, oz + 0.62f, 0.008f, 0.014f, 0.080f, 0.10f, 0.10f, 0.12f, MAT_FLAT);   /* sight    */
        vbox(ox, oy - 0.080f, oz + 0.36f, 0.022f, 0.060f, 0.025f, 0.12f, 0.10f, 0.09f, MAT_FLAT);   /* grip     */
        vbox(ox, oy - 0.085f, oz + 0.55f, 0.020f, 0.065f, 0.035f, 0.20f, 0.22f, 0.25f, MAT_FLAT);   /* magazine */
        vbox(ox + 0.034f, oy + 0.005f, oz + 0.50f, 0.003f, 0.012f, 0.140f, 0.20f, 0.90f, 1.00f, MAT_EMIT);
        vbox(ox - 0.034f, oy + 0.005f, oz + 0.50f, 0.003f, 0.012f, 0.140f, 0.20f, 0.90f, 1.00f, MAT_EMIT);
        vbox(ox - 0.012f, oy - 0.120f, oz + 0.40f, 0.040f, 0.050f, 0.050f, 0.26f, 0.22f, 0.20f, MAT_FLAT);  /* hand     */
        vbox(ox - 0.015f, oy - 0.030f, oz + 0.78f, 0.035f, 0.030f, 0.060f, 0.26f, 0.22f, 0.20f, MAT_FLAT); /* off hand */
    } else {
        float pz = 0.86f - pump * 0.14f;
        vbox(ox, oy + 0.000f, oz + 0.46f, 0.034f, 0.050f, 0.200f, 0.16f, 0.16f, 0.18f, MAT_FLAT);   /* receiver  */
        vbox(ox, oy + 0.030f, oz + 0.92f, 0.015f, 0.015f, 0.340f, 0.38f, 0.40f, 0.45f, MAT_FLAT);   /* barrel    */
        vbox(ox, oy - 0.012f, oz + 0.88f, 0.013f, 0.013f, 0.280f, 0.30f, 0.31f, 0.35f, MAT_FLAT);   /* mag tube  */
        vbox(ox, oy + 0.030f, oz + 1.255f, 0.020f, 0.020f, 0.012f, 0.10f, 0.10f, 0.11f, MAT_FLAT);  /* muzzle    */
        vbox(ox, oy + 0.052f, oz + 1.220f, 0.004f, 0.008f, 0.008f, 1.00f, 0.50f, 0.10f, MAT_FLAT);  /* bead      */
        vbox(ox + 0.035f, oy + 0.015f, oz + 0.50f, 0.003f, 0.015f, 0.040f, 0.04f, 0.04f, 0.04f, MAT_FLAT); /* port */
        vbox(ox, oy - 0.030f, oz + pz, 0.030f, 0.026f, 0.095f, 0.42f, 0.26f, 0.13f, MAT_FLAT);      /* pump      */
        vbox(ox, oy - 0.075f, oz + 0.30f, 0.024f, 0.055f, 0.030f, 0.36f, 0.22f, 0.11f, MAT_FLAT);   /* grip      */
        vbox(ox, oy - 0.030f, oz + 0.16f, 0.028f, 0.040f, 0.100f, 0.36f, 0.22f, 0.11f, MAT_FLAT);   /* stock     */
        vbox(ox - 0.012f, oy - 0.110f, oz + 0.34f, 0.040f, 0.050f, 0.050f, 0.26f, 0.22f, 0.20f, MAT_FLAT);  /* hand */
        vbox(ox - 0.015f, oy - 0.028f, oz + pz, 0.038f, 0.034f, 0.060f, 0.26f, 0.22f, 0.20f, MAT_FLAT);     /* off hand */
        mzf = 1.34f; mzy = 0.03f; mzs = 1.7f;
    }

    if (g->flash > 0.0f) {
        float s = (0.6f + 0.4f * clampf(g->flash / 0.06f, 0.0f, 1.5f)) * mzs;
        vbox(ox, oy + mzy, oz + mzf, 0.09f * s, 0.008f, 0.09f * s, 1.0f, 0.9f, 0.5f, MAT_EMIT);
        vbox(ox, oy + mzy, oz + mzf, 0.008f, 0.09f * s, 0.09f * s, 1.0f, 0.9f, 0.5f, MAT_EMIT);
        vbox(ox, oy + mzy, oz + mzf - 0.02f, 0.025f * mzs, 0.025f * mzs, 0.03f, 1.0f, 1.0f, 0.9f, MAT_EMIT);
    }
}

/* ── ui ───────────────────────────────────────────────────────────────── */
static void ui_rect(float x0, float y0, float x1, float y1,
                    float r, float g, float b, float a) {
    if (nui + 6u > MAX_UI_VERTS) return;
    float cx0 = x0 / (float)rt_w * 2.0f - 1.0f, cx1 = x1 / (float)rt_w * 2.0f - 1.0f;
    float cy0 = 1.0f - y0 / (float)rt_h * 2.0f, cy1 = 1.0f - y1 / (float)rt_h * 2.0f;
    uiv_t *v = &uibuf[nui];
    const float px[6] = { cx0, cx1, cx1, cx0, cx1, cx0 };
    const float py[6] = { cy0, cy0, cy1, cy0, cy1, cy1 };
    for (int i = 0; i < 6; i++) {
        v[i].x = px[i]; v[i].y = py[i];
        v[i].r = r; v[i].g = g; v[i].b = b; v[i].a = a;
    }
    nui += 6u;
}

static int txt_top_y(int which);

static void build_ui(const game_t *g, int show_map) {
    nui = 0;
    float W = (float)rt_w, H = (float)rt_h;
    float cx = W * 0.5f, cy = H * 0.5f;

    if (g->alive) {
        /* damage tint, and a slow red pulse when health is low */
        if (g->hurt > 0.0f) ui_rect(0, 0, W, H, 0.8f, 0.0f, 0.0f, clampf(g->hurt * 0.8f, 0.0f, 0.4f));
        if (g->hp < 30.0f) {
            float pulse = 0.06f + 0.05f * sinf_(g->time * 6.0f);
            ui_rect(0, 0, W, 10, 0.8f, 0.0f, 0.0f, pulse * 2.0f);
            ui_rect(0, H - 10, W, H, 0.8f, 0.0f, 0.0f, pulse * 2.0f);
            ui_rect(0, 10, 10, H - 10, 0.8f, 0.0f, 0.0f, pulse * 2.0f);
            ui_rect(W - 10, 10, W, H - 10, 0.8f, 0.0f, 0.0f, pulse * 2.0f);
        }

        /* crosshair, opened up by the current spread */
        float gap = 4.0f + (g->spread + (g->weapon ? 0.040f : 0.0f)) * 320.0f;
        float cr = 0.85f, cg = 1.0f, cb = 0.85f, ca = 0.9f;
        ui_rect(cx - gap - 8, cy - 1, cx - gap, cy + 1, cr, cg, cb, ca);
        ui_rect(cx + gap, cy - 1, cx + gap + 8, cy + 1, cr, cg, cb, ca);
        ui_rect(cx - 1, cy - gap - 8, cx + 1, cy - gap, cr, cg, cb, ca);
        ui_rect(cx - 1, cy + gap, cx + 1, cy + gap + 8, cr, cg, cb, ca);
        ui_rect(cx - 1, cy - 1, cx + 1, cy + 1, cr, cg, cb, 0.6f);

        /* hit marker (white) and kill marker (red) */
        if (g->hitmark > 0.0f || g->killmark > 0.0f) {
            float hr = g->killmark > 0.0f ? 1.0f : 1.0f;
            float hg = g->killmark > 0.0f ? 0.2f : 1.0f;
            float hb = g->killmark > 0.0f ? 0.2f : 1.0f;
            for (int k = 0; k < 3; k++) {
                float o = 6.0f + 3.0f * (float)k;
                ui_rect(cx - o - 2, cy - o - 2, cx - o + 1, cy - o + 1, hr, hg, hb, 0.95f);
                ui_rect(cx + o - 1, cy - o - 2, cx + o + 2, cy - o + 1, hr, hg, hb, 0.95f);
                ui_rect(cx - o - 2, cy + o - 1, cx - o + 1, cy + o + 2, hr, hg, hb, 0.95f);
                ui_rect(cx + o - 1, cy + o - 1, cx + o + 2, cy + o + 2, hr, hg, hb, 0.95f);
            }
        }

        /* reload progress under the crosshair */
        if (g->reload > 0.0f) {
            float p = 1.0f - g->reload / reload_total(g);
            ui_rect(cx - 30, cy + 30, cx + 30, cy + 34, 0.0f, 0.0f, 0.0f, 0.5f);
            ui_rect(cx - 29, cy + 31, cx - 29 + 58.0f * p, cy + 33, 1.0f, 0.85f, 0.3f, 0.95f);
        }

        /* health bar and ammo ticks above the bottom text line */
        float by = (float)txt_top_y(TXT_BOTTOM) - 8.0f;
        float hf = clampf(g->hp / 100.0f, 0.0f, 1.0f);
        ui_rect(12, by - 6, 176, by + 2, 0.0f, 0.0f, 0.0f, 0.55f);
        ui_rect(14, by - 4, 14 + 160.0f * hf, by, 1.0f - hf, 0.25f + 0.75f * hf, 0.15f, 0.95f);
        if (g->weapon == 0) {
            for (int i = 0; i < MAG_SIZE; i++) {
                float x1 = W - 14.0f - (float)i * 6.0f;
                int have = i < g->mag;
                ui_rect(x1 - 4, by - 8, x1, by + 2, have ? 1.0f : 0.2f, have ? 0.85f : 0.2f,
                        have ? 0.3f : 0.2f, have ? 0.95f : 0.45f);
            }
        } else {
            for (int i = 0; i < SG_MAG; i++) {
                float x1 = W - 14.0f - (float)i * 16.0f;
                int have = i < g->smag;
                ui_rect(x1 - 12, by - 10, x1, by + 2, have ? 0.9f : 0.2f, have ? 0.25f : 0.2f,
                        have ? 0.2f : 0.2f, have ? 0.95f : 0.45f);
                if (have) ui_rect(x1 - 12, by - 10, x1, by - 6, 0.9f, 0.75f, 0.3f, 0.95f);
            }
        }
    } else {
        float a = clampf(g->dead_t * 0.8f, 0.0f, 0.55f);
        ui_rect(0, 0, W, H, 0.35f, 0.0f, 0.0f, a);
    }

    /* minimap */
    if (show_map) {
        const float cell = 5.0f;
        float mx0 = W - 8.0f - (float)MAP_W * cell, my0 = 26.0f;
        ui_rect(mx0 - 2, my0 - 2, mx0 + (float)MAP_W * cell + 2, my0 + (float)MAP_H * cell + 2,
                0.0f, 0.0f, 0.0f, 0.55f);
        for (int z = 0; z < MAP_H; z++) {
            int x = 0;
            while (x < MAP_W) {
                if (!solid[z][x]) { x++; continue; }
                int x1 = x;
                while (x1 < MAP_W && solid[z][x1]) x1++;
                ui_rect(mx0 + (float)x * cell, my0 + (float)z * cell,
                        mx0 + (float)x1 * cell, my0 + (float)(z + 1) * cell, 0.55f, 0.58f, 0.68f, 0.85f);
                x = x1;
            }
        }
        for (int i = 0; i < MAX_PICKS; i++) {
            const pick_t *p = &g->pk[i];
            if (!p->on) continue;
            float px = mx0 + p->x * cell, py = my0 + p->z * cell;
            if (p->type == PK_HEALTH) ui_rect(px - 1.5f, py - 1.5f, px + 1.5f, py + 1.5f, 0.2f, 1.0f, 0.3f, 0.95f);
            else                      ui_rect(px - 1.5f, py - 1.5f, px + 1.5f, py + 1.5f, 1.0f, 0.85f, 0.2f, 0.95f);
        }
        for (int i = 0; i < MAX_ENEMIES; i++) {
            const enemy_t *e = &g->en[i];
            if (!e->on) continue;
            float px = mx0 + e->x * cell, py = my0 + e->z * cell;
            ui_rect(px - 2, py - 2, px + 2, py + 2, 1.0f, 0.15f, 0.15f, 1.0f);
        }
        float px = mx0 + g->x * cell, py = my0 + g->z * cell;
        float fx = sinf_(g->yaw), fz = cosf_(g->yaw);
        for (int k = 1; k <= 3; k++)
            ui_rect(px + fx * 3.0f * (float)k - 1, py + fz * 3.0f * (float)k - 1,
                    px + fx * 3.0f * (float)k + 1, py + fz * 3.0f * (float)k + 1, 0.4f, 1.0f, 0.6f, 0.9f);
        ui_rect(px - 2, py - 2, px + 2, py + 2, 0.3f, 1.0f, 0.5f, 1.0f);
    }

    if (nui == 0) ui_rect(0, 0, 1, 1, 0, 0, 0, 0);
}

/* ── text textures ────────────────────────────────────────────────────── */
static fnt_font_t *font;

typedef struct {
    uint32_t  bo;
    uint32_t *px;
    uint32_t  w, h, pitch;
    int       scale, y;
    uint32_t  color;
    char      key[192];
} txt_t;

static txt_t T[TXT_COUNT];

static int txt_top_y(int which) { return T[which].y; }

static void txt_blit(txt_t *t, const char *s, int x, int y, uint32_t color) {
    for (; *s; s++) {
        fnt_glyph_t *gl = fnt_get_glyph(font, (uint32_t)(unsigned char)*s);
        if (!gl) continue;
        for (uint32_t gy = 0; gy < gl->bitmap_height; gy++) {
            for (uint32_t gx = 0; gx < gl->bitmap_width; gx++) {
                if (!fnt_get_pixel(gl, (int)gx, (int)gy)) continue;
                for (int sy = 0; sy < t->scale; sy++) {
                    int py = y + (int)gy * t->scale + sy;
                    if (py < 0 || py >= (int)t->h) continue;
                    uint32_t *row = (uint32_t *)((uint8_t *)t->px + (size_t)py * t->pitch);
                    for (int sx = 0; sx < t->scale; sx++) {
                        int pxx = x + (int)gx * t->scale + sx;
                        if (pxx >= 0 && pxx < (int)t->w) row[pxx] = color;
                    }
                }
            }
        }
        x += (int)gl->width * t->scale;
    }
}

/* Redraws the texture when its text or colour changed; each of left / centre /
 * right may be NULL or empty. */
static void txt_set(txt_t *t, const char *l, const char *c, const char *r) {
    char key[192];
    snprintf(key, sizeof(key), "%u|%s|%s|%s", (unsigned)t->color, l ? l : "", c ? c : "", r ? r : "");
    if (strcmp(key, t->key) == 0) return;
    strcpy(t->key, key);

    for (uint32_t y = 0; y < t->h; y++) {
        uint32_t *row = (uint32_t *)((uint8_t *)t->px + (size_t)y * t->pitch);
        for (uint32_t x = 0; x < t->w; x++) row[x] = 0x00000000u;
    }
    int sh = t->scale;
    int ty = 1;
    if (l && l[0]) {
        txt_blit(t, l, 4 + sh, ty + sh, 0xFF000000u);
        txt_blit(t, l, 4, ty, t->color);
    }
    if (c && c[0]) {
        int w = fnt_string_width(font, c) * t->scale;
        int x = ((int)t->w - w) / 2;
        txt_blit(t, c, x + sh, ty + sh, 0xFF000000u);
        txt_blit(t, c, x, ty, t->color);
    }
    if (r && r[0]) {
        int w = fnt_string_width(font, r) * t->scale;
        int x = (int)t->w - w - 4;
        txt_blit(t, r, x + sh, ty + sh, 0xFF000000u);
        txt_blit(t, r, x, ty, t->color);
    }
    gfx2d_gpu3d_bo_dirty(&gfx, t->bo, 0, 0, t->w, t->h);
}

static void update_text(const game_t *g, int paused, uint32_t fps) {
    char a[64], b[64], c[64];

    T[TXT_TOP].color = 0xFFFFFFFFu;
    snprintf(a, sizeof(a), "WAVE %d   SCORE %06d   KILLS %d   BEST %06d",
             g->wave, g->score, g->kills, g->best > g->score ? g->best : g->score);
    snprintf(b, sizeof(b), "FPS %u", (unsigned)fps);
    txt_set(&T[TXT_TOP], a, NULL, b);

    T[TXT_BOTTOM].color = g->hp < 30.0f ? 0xFFFF5050u : 0xFFFFFFFFu;
    snprintf(a, sizeof(a), "HP %d", (int)(g->hp + 0.5f));
    if (g->reload > 0.0f)                         snprintf(b, sizeof(b), g->weapon ? "LOADING" : "RELOADING");
    else if (cur_mag(g) <= 0 && cur_res(g) <= 0)  snprintf(b, sizeof(b), "NO AMMO");
    else                                          snprintf(b, sizeof(b), "%d / %d", cur_mag(g), cur_res(g));
    txt_set(&T[TXT_BOTTOM], a, g->weapon ? "SHOTGUN" : "RIFLE", b);

    const char *banner = "";
    uint32_t bcol = 0xFFFFFFFFu;
    c[0] = 0;
    if (paused) {
        banner = "PAUSED";
    } else if (!g->alive) {
        banner = "YOU DIED";
        bcol = 0xFFFF4040u;
    } else if (g->wstate == WS_INTRO) {
        snprintf(c, sizeof(c), "WAVE %d", g->wave);
        banner = c;
    } else if (g->wstate == WS_CLEAR) {
        banner = "WAVE CLEARED";
        bcol = 0xFF80FF90u;
    }
    T[TXT_BANNER].color = bcol;
    txt_set(&T[TXT_BANNER], NULL, banner, NULL);

    T[TXT_TOAST].color = 0xFFFFE080u;
    if (!g->alive) {
        snprintf(a, sizeof(a), "SCORE %06d   WAVE %d   PRESS ENTER", g->score, g->wave);
        txt_set(&T[TXT_TOAST], NULL, a, NULL);
    } else if (g->msg_t > 0.0f) {
        txt_set(&T[TXT_TOAST], NULL, g->msg, NULL);
    } else {
        txt_set(&T[TXT_TOAST], NULL, NULL, NULL);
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

/* (x, y, u, v) quad in clip space for a texture whose top-left is at (0, y) */
static void build_txt_quad(float *out, float y, float w, float h) {
    static const float corner[6][2] = {
        {0, 0}, {1, 0}, {1, 1}, {0, 0}, {1, 1}, {0, 1}
    };
    for (uint32_t k = 0; k < 6; k++) {
        float px = corner[k][0] * w;
        float py = y + corner[k][1] * h;
        *out++ = px / (float)rt_w * 2.0f - 1.0f;
        *out++ = 1.0f - py / (float)rt_h * 2.0f;
        *out++ = corner[k][0];
        *out++ = corner[k][1];
    }
}

/* The command stream is fixed apart from four slots patched every frame: the
 * world vertex count, the first / count of the gun's vertices, and the count
 * of ui vertices. */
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
    emit(fbits(0.015f)); emit(fbits(0.015f)); emit(fbits(0.03f)); emit(fbits(1.0f));
    emit(fbits(1.0f)); emit(0);

    /* world and gun: pos (loc 0), normal (loc 1), colour + material (loc 2) */
    emit(GPU3D_CMD_HDR(GPU3D_OP_SET_VERTEX_LAYOUT, 14));
    emit(3);
    emit(0); emit(0);                      emit(GPU3D_FMT_R32G32B32_FLOAT);    emit(0);
    emit(0); emit(3u * sizeof(float));     emit(GPU3D_FMT_R32G32B32_FLOAT);    emit(1);
    emit(0); emit(6u * sizeof(float));     emit(GPU3D_FMT_R32G32B32A32_FLOAT); emit(2);

    emit(GPU3D_CMD_HDR(GPU3D_OP_SET_VERTEX_BUFFER, 5));
    emit(0); emit(BO_VERTS); emit(0); emit(VTX_STRIDE);

    emit(GPU3D_CMD_HDR(GPU3D_OP_SET_CONSTANT_BUFFER, 6));
    emit(GPU3D_STAGE_VERTEX); emit(0); emit(BO_CONSTS); emit(0);
    emit(16u * sizeof(float));

    emit(GPU3D_CMD_HDR(GPU3D_OP_BIND_SHADER, 3));
    emit(GPU3D_STAGE_VERTEX); emit(SH_VS);
    emit(GPU3D_CMD_HDR(GPU3D_OP_BIND_SHADER, 3));
    emit(GPU3D_STAGE_FRAGMENT); emit(SH_FS);

    emit(GPU3D_CMD_HDR(GPU3D_OP_DRAW, 4));
    emit(GPU3D_TOPO_TRIANGLE_LIST);
    slot_world_count = stream_len;
    emit(0);                               /* vertex count, patched per frame */
    emit(0);

    /* the gun sits on top of the world: fresh depth, same shaders */
    emit(GPU3D_CMD_HDR(GPU3D_OP_CLEAR, 8));
    emit(GPU3D_CLEAR_DEPTH);
    emit(fbits(0.0f)); emit(fbits(0.0f)); emit(fbits(0.0f)); emit(fbits(0.0f));
    emit(fbits(1.0f)); emit(0);

    emit(GPU3D_CMD_HDR(GPU3D_OP_DRAW, 4));
    emit(GPU3D_TOPO_TRIANGLE_LIST);
    slot_gun_count = stream_len;
    emit(0);                               /* patched per frame */
    slot_gun_first = stream_len;
    emit(0);                               /* patched per frame */

    /* 2D from here on: no depth, alpha blending (rgb only, alpha stays 1) */
    emit(GPU3D_CMD_HDR(GPU3D_OP_SET_DEPTH_STENCIL, 5));
    emit(0); emit(0); emit(GPU3D_CMP_ALWAYS); emit(0);

    emit(GPU3D_CMD_HDR(GPU3D_OP_SET_BLEND, 9));
    emit(1);
    emit(GPU3D_BLEND_SRC_ALPHA); emit(GPU3D_BLEND_INV_SRC_ALPHA); emit(GPU3D_BLEND_OP_ADD);
    emit(GPU3D_BLEND_ZERO);      emit(GPU3D_BLEND_ONE);           emit(GPU3D_BLEND_OP_ADD);
    emit(0xF);

    /* flat coloured quads: crosshair, bars, tints, minimap */
    emit(GPU3D_CMD_HDR(GPU3D_OP_SET_VERTEX_LAYOUT, 10));
    emit(2);
    emit(0); emit(0);                      emit(GPU3D_FMT_R32G32_FLOAT);       emit(0);
    emit(0); emit(2u * sizeof(float));     emit(GPU3D_FMT_R32G32B32A32_FLOAT); emit(1);

    emit(GPU3D_CMD_HDR(GPU3D_OP_SET_VERTEX_BUFFER, 5));
    emit(0); emit(BO_UI_VERTS); emit(0); emit(UI_STRIDE);

    emit(GPU3D_CMD_HDR(GPU3D_OP_BIND_SHADER, 3));
    emit(GPU3D_STAGE_VERTEX); emit(SH_UI_VS);
    emit(GPU3D_CMD_HDR(GPU3D_OP_BIND_SHADER, 3));
    emit(GPU3D_STAGE_FRAGMENT); emit(SH_UI_FS);

    emit(GPU3D_CMD_HDR(GPU3D_OP_DRAW, 4));
    emit(GPU3D_TOPO_TRIANGLE_LIST);
    slot_ui_count = stream_len;
    emit(0);                               /* patched per frame */
    emit(0);

    /* text: one quad per texture, drawn last */
    emit(GPU3D_CMD_HDR(GPU3D_OP_SET_SAMPLER, 6));
    emit(0);
    emit(GPU3D_FILTER_NEAREST); emit(GPU3D_FILTER_NEAREST);
    emit(GPU3D_WRAP_CLAMP); emit(GPU3D_WRAP_CLAMP);

    emit(GPU3D_CMD_HDR(GPU3D_OP_SET_VERTEX_LAYOUT, 10));
    emit(2);
    emit(0); emit(0);                      emit(GPU3D_FMT_R32G32_FLOAT); emit(0);
    emit(0); emit(2u * sizeof(float));     emit(GPU3D_FMT_R32G32_FLOAT); emit(1);

    emit(GPU3D_CMD_HDR(GPU3D_OP_SET_VERTEX_BUFFER, 5));
    emit(0); emit(BO_TXT_VERTS); emit(0); emit(TXT_STRIDE);

    emit(GPU3D_CMD_HDR(GPU3D_OP_BIND_SHADER, 3));
    emit(GPU3D_STAGE_VERTEX); emit(SH_TXT_VS);
    emit(GPU3D_CMD_HDR(GPU3D_OP_BIND_SHADER, 3));
    emit(GPU3D_STAGE_FRAGMENT); emit(SH_TXT_FS);

    for (uint32_t i = 0; i < TXT_COUNT; i++) {
        emit(GPU3D_CMD_HDR(GPU3D_OP_SET_TEXTURE, 4));
        emit(GPU3D_STAGE_FRAGMENT); emit(0); emit(BO_TXT0 + i);
        emit(GPU3D_CMD_HDR(GPU3D_OP_DRAW, 4));
        emit(GPU3D_TOPO_TRIANGLE_LIST); emit(6); emit(6u * i);
    }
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
static wm_mouse_ring_t *mice;
static uint64_t        mice_size;

static void window_close(void) {
    audio_shutdown();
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
    if (mice)    { munmap(mice, (size_t)mice_size); mice = NULL; }
    if (win_buf) { munmap(win_buf, (size_t)win_size); win_buf = NULL; }
}

static int fail(const char *what, int rc) {
    printf("fps3d: %s (%d)\n", what, rc);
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
enum { ACT_NONE, ACT_FWD, ACT_BACK, ACT_LEFT, ACT_RIGHT, ACT_TURNL, ACT_TURNR,
       ACT_LOOKUP, ACT_LOOKDN, ACT_FIRE, ACT_SPRINT, ACT_COUNT };
static uint8_t held[ACT_COUNT];
static uint8_t sc_action[512];     /* scancode -> action that press started */
static uint8_t sc_down[512];       /* scancode is currently down            */
static int want_quit, want_restart, want_reload, want_map, want_pause, want_weapon, want_mute;

static int mouse_btn, mouse_have, mouse_lx, mouse_ly;
static float mouse_dx, mouse_dy;
static int captured;          /* mdw is sending us relative mouse motion */
static int capture_ok = 1;    /* cleared once mdw refuses WM_CMD_SET_CAPTURE */
static int want_capture, want_release;
static int click_eaten;       /* the click that captured the mouse must not fire */

static int classify(const KeyboardEventData *k) {
    char a = k->ascii;
    if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
    if (k->keycode == KEY_ARROW_UP)    return ACT_FWD;
    if (k->keycode == KEY_ARROW_DOWN)  return ACT_BACK;
    if (k->keycode == KEY_ARROW_LEFT)  return ACT_TURNL;
    if (k->keycode == KEY_ARROW_RIGHT) return ACT_TURNR;
    if (k->keycode == KEY_PAGE_UP)     return ACT_LOOKUP;
    if (k->keycode == KEY_PAGE_DOWN)   return ACT_LOOKDN;
    if (k->keycode == KEY_LEFT_SHIFT)  return ACT_SPRINT;
    if (k->keycode == KEY_SPACE || k->keycode == KEY_LEFT_CTRL || a == ' ') return ACT_FIRE;
    if (a == 'w') return ACT_FWD;
    if (a == 's') return ACT_BACK;
    if (a == 'a') return ACT_LEFT;
    if (a == 'd') return ACT_RIGHT;
    if (a == 'q') return ACT_TURNL;
    if (a == 'e') return ACT_TURNR;
    return ACT_NONE;
}

static void release_all_keys(void) {
    for (int i = 0; i < ACT_COUNT; i++) held[i] = 0;
    for (int i = 0; i < 512; i++) { sc_action[i] = 0; sc_down[i] = 0; }
    mouse_btn = 0;
    mouse_have = 0;
    click_eaten = 0;
}

static void poll_input(void) {
    KeyboardEventData k;
    int released;
    while (keys && wm_key_ring_pop_ex(keys, &k, &released)) {
        uint32_t idx = (uint32_t)k.scancode | (k.is_extended ? 0x100u : 0u);
        if (!released) {
            int repeat = sc_down[idx];
            sc_down[idx] = 1;
            if (!repeat) {
                char a = k.ascii;
                if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
                if (k.keycode == KEY_ESCAPE) {
                    if (captured) want_release = 1;
                    else          want_quit = 1;
                }
                if (k.keycode == KEY_ENTER)  want_restart = 1;
                if (a == 'r') want_reload = 1;
                if (a == 'm' || k.keycode == KEY_TAB) want_map = 1;
                if (a == 'p') want_pause = 1;
                if (a == '1') want_weapon = 1;
                if (a == '2') want_weapon = 2;
                if (a == 'f') want_weapon = 3;
                if (a == 'n') want_mute = 1;
            }
            int act = classify(&k);
            if (act) { held[act] = 1; sc_action[idx] = (uint8_t)act; }
        } else {
            /* release by scancode so a key can never get stuck down */
            int act = sc_action[idx];
            if (!act) act = classify(&k);
            if (act) held[act] = 0;
            sc_action[idx] = 0;
            sc_down[idx] = 0;
        }
    }

    /* mdw grabs the pointer for us while a button is down, so dragging keeps
     * working outside the window: that drag is the mouse look. */
    wm_mouse_event_t m;
    while (mice && wm_mouse_ring_pop(mice, &m)) {
        if (m.type == WM_MOUSE_REL) {
            mouse_dx += (float)m.x;
            mouse_dy += (float)m.y;
            mouse_btn = (int)m.buttons;
        } else if (m.type == WM_MOUSE_CAPTURE_LOST) {
            captured = 0;
            mouse_btn = 0;
        } else if (m.type == WM_MOUSE_DOWN) {
            mouse_btn = (int)m.buttons;
            mouse_lx = m.x; mouse_ly = m.y;
            mouse_have = 1;
            if (!captured && capture_ok) { want_capture = 1; click_eaten = 1; }
        } else if (m.type == WM_MOUSE_UP) {
            mouse_btn = (int)m.buttons;
            mouse_lx = m.x; mouse_ly = m.y;
            if (!mouse_btn) { mouse_have = 0; click_eaten = 0; }
        } else if (m.type == WM_MOUSE_MOVE) {
            if (mouse_btn && mouse_have && !captured) {
                mouse_dx += (float)(m.x - mouse_lx);
                mouse_dy += (float)(m.y - mouse_ly);
            }
            mouse_lx = m.x; mouse_ly = m.y;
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

/* ── main ─────────────────────────────────────────────────────────────── */
int md_main(long argc, char **argv) {
    (void)argc; (void)argv;

    gfx2d_info_t info;
    gfx2d_gpu3d_caps_t caps;

    if (gfx2d_open(&gfx) != 0) {
        printf("fps3d: cannot open the display device\n");
        return 1;
    }
    int rc = gfx2d_get_info(&gfx, &info);
    if (rc) return fail("cannot query the display", rc);
    if (!(info.caps & GPU_CAP_3D)) return (gpu3d_popup_report(&gfx, "FPS 3D", "display has no 3D pipeline", 0), fail("display has no 3D pipeline", 0));
    rc = gfx2d_gpu3d_get_caps(&gfx, &caps);
    if (rc) return (gpu3d_popup_report(&gfx, "FPS 3D", "no 3D backend", 0), fail("no 3D backend", rc));
    if (!(caps.flags & GPU3D_CAPF_PROGRAMMABLE) || !(caps.flags & GPU3D_CAPF_DEPTH))
        return (gpu3d_popup_report(&gfx, "FPS 3D", "backend lacks shaders or depth", 0), fail("backend lacks shaders or depth", 0));

    /* the render target is exactly the window's content area */
    uint32_t w = WIN_W, h = WIN_H;
    if (w > caps.max_texture_dim) w = caps.max_texture_dim;
    if (h > caps.max_texture_dim) h = caps.max_texture_dim;
    rt_w = w;
    rt_h = h;

    rc = gfx2d_gpu3d_shader_create(&gfx, GPU3D_STAGE_VERTEX, fps_vs_umcs,
                                   sizeof(fps_vs_umcs), &shaders[SH_VS]);
    if (rc) return (gpu3d_popup_report(&gfx, "FPS 3D", "world vertex shader rejected", 0), fail("world vertex shader rejected", rc));
    rc = gfx2d_gpu3d_shader_create(&gfx, GPU3D_STAGE_FRAGMENT, fps_fs_umcs,
                                   sizeof(fps_fs_umcs), &shaders[SH_FS]);
    if (rc) return (gpu3d_popup_report(&gfx, "FPS 3D", "world fragment shader rejected", 0), fail("world fragment shader rejected", rc));
    rc = gfx2d_gpu3d_shader_create(&gfx, GPU3D_STAGE_VERTEX, ui_vs_umcs,
                                   sizeof(ui_vs_umcs), &shaders[SH_UI_VS]);
    if (rc) return (gpu3d_popup_report(&gfx, "FPS 3D", "ui vertex shader rejected", 0), fail("ui vertex shader rejected", rc));
    rc = gfx2d_gpu3d_shader_create(&gfx, GPU3D_STAGE_FRAGMENT, ui_fs_umcs,
                                   sizeof(ui_fs_umcs), &shaders[SH_UI_FS]);
    if (rc) return (gpu3d_popup_report(&gfx, "FPS 3D", "ui fragment shader rejected", 0), fail("ui fragment shader rejected", rc));
    rc = gfx2d_gpu3d_shader_create(&gfx, GPU3D_STAGE_VERTEX, txt_vs_umcs,
                                   sizeof(txt_vs_umcs), &shaders[SH_TXT_VS]);
    if (rc) return (gpu3d_popup_report(&gfx, "FPS 3D", "text vertex shader rejected", 0), fail("text vertex shader rejected", rc));
    rc = gfx2d_gpu3d_shader_create(&gfx, GPU3D_STAGE_FRAGMENT, txt_fs_umcs,
                                   sizeof(txt_fs_umcs), &shaders[SH_TXT_FS]);
    if (rc) return (gpu3d_popup_report(&gfx, "FPS 3D", "text fragment shader rejected", 0), fail("text fragment shader rejected", rc));

    font = load_font(FONT_PRIMARY);
    if (!font) font = load_font(FONT_FALLBACK);
    if (!font) return fail("cannot load a font", 0);
    uint32_t gh = font->header.glyph_height;

    /* text textures: full window width, transparent where there is no glyph */
    static const int scale_of[TXT_COUNT] = { 1, 2, 3, 1 };
    for (int i = 0; i < TXT_COUNT; i++) {
        txt_t *t = &T[i];
        void *tex = NULL;
        t->scale = scale_of[i];
        t->w = w;
        t->h = gh * (uint32_t)t->scale + 4u * (uint32_t)t->scale;
        gfx2d_gpu3d_bo_desc_t td;
        memset(&td, 0, sizeof(td));
        td.usage = GPU3D_BO_SAMPLED | GPU3D_BO_CPU_MAP | GPU3D_BO_DIRTY_TRACKED;
        td.placement = GPU3D_PLACE_SYSTEM;
        td.format = GPU3D_FMT_B8G8R8A8_UNORM;
        td.width = t->w;
        td.height = t->h;
        rc = gfx2d_gpu3d_bo_create(&gfx, &td, &bos[BO_TXT0 + i], NULL);
        if (rc) return fail("text texture", rc);
        t->bo = bos[BO_TXT0 + i];
        rc = gfx2d_gpu3d_bo_map(&gfx, t->bo, &tex, NULL, &t->pitch);
        if (rc || !tex) return fail("text texture map", rc);
        t->px = (uint32_t *)tex;
        t->color = 0xFFFFFFFFu;
        t->key[0] = 0;
    }
    T[TXT_TOP].y    = 4;
    T[TXT_BOTTOM].y = (int)h - (int)T[TXT_BOTTOM].h - 4;
    T[TXT_BANNER].y = (int)(h * 0.26f);
    T[TXT_TOAST].y  = (int)(h * 0.68f);

    void *tvb = NULL, *uvb = NULL, *vb = NULL, *cb = NULL;
    rc = make_buffer((uint64_t)TXT_COUNT * 6u * TXT_STRIDE,
                     GPU3D_BO_VERTEX | GPU3D_BO_DIRTY_TRACKED, &bos[BO_TXT_VERTS], &tvb);
    if (rc) return fail("text vertex buffer", rc);
    rc = make_buffer((uint64_t)MAX_UI_VERTS * UI_STRIDE,
                     GPU3D_BO_VERTEX | GPU3D_BO_DIRTY_TRACKED, &bos[BO_UI_VERTS], &uvb);
    if (rc) return fail("ui vertex buffer", rc);
    uibuf = (uiv_t *)uvb;
    rc = make_buffer((uint64_t)MAX_VERTS * VTX_STRIDE,
                     GPU3D_BO_VERTEX | GPU3D_BO_DIRTY_TRACKED, &bos[BO_VERTS], &vb);
    if (rc) return fail("vertex buffer", rc);
    vbuf = (vtx_t *)vb;
    rc = make_buffer(16u * sizeof(float), GPU3D_BO_CONSTANT, &bos[BO_CONSTS], &cb);
    if (rc) return fail("constant buffer", rc);
    rc = make_image(w, h, GPU3D_FMT_D32_FLOAT, GPU3D_BO_DEPTH_STENCIL, &bos[BO_DEPTH]);
    if (rc) return fail("depth buffer", rc);

    for (int i = 0; i < TXT_COUNT; i++) {
        build_txt_quad((float *)tvb + i * 24, (float)T[i].y, (float)T[i].w, (float)T[i].h);
        txt_set(&T[i], "", "", "");           /* clears it to transparent */
    }
    gfx2d_gpu3d_bo_dirty(&gfx, bos[BO_TXT_VERTS], 0, 0,
                         (uint32_t)TXT_COUNT * 6u * TXT_STRIDE, 1);

    int shared_surface = 0;
    uint32_t fb_bo[2] = {0, 0};
    uint32_t *fb_px[2] = {NULL, NULL};
    uint32_t fb_pitch[2] = {0, 0};

    /* Prefer handing the finished render target straight to a GPU compositor;
     * if it refuses, fall back to two CPU-mapped targets for overlapped copy. */
    rc = make_image(w, h, GPU3D_FMT_B8G8R8A8_UNORM,
                    GPU3D_BO_SAMPLED | GPU3D_BO_RENDER_TARGET, &bos[BO_COLOR]);
    if (rc) return fail("render target", rc);

    level_load();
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
    strcpy(req.title, "FPS3D");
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
        if (p != MAP_FAILED) { mice = (wm_mouse_ring_t *)p; mice_size = resp.mouse_shm_size; }
    }
    wm_set_cursor(mb, win_id, WM_CURSOR_CROSS);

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

    /* projection constants */
    float focal  = 1.0f / tanf_(FOV_Y * 0.5f);
    float aspect = (float)w / (float)h;
    float *consts = (float *)cb;

    rng_state ^= (uint32_t)time_ms() * 2654435761u;
    if (!rng_state) rng_state = 1;
    audio_init();
    game_reset(&G);

    printf("fps3d: WASD move, arrows/Q/E turn, Space or left mouse fire, R reload, 1/2/F weapons, N sound, "
           "P pause, M map, Enter restart, Esc quit\n");

    uint64_t last = time_ms();
    uint64_t fps_since = last;
    uint32_t frames = 0, fps = 0;
    uint64_t next_poll = last + 250u;
    int paused = 0;              /* window hidden */
    int game_paused = 0;         /* P pressed */
    int show_map = 1;
    int fallback_cur = 0;        /* next fallback target index */
    int fallback_have_prev = 0;  /* previous target holds a finished frame */
    uint64_t prev_fence = 0;     /* fence of the previous frame's GPU work */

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
         * dynamic buffer or text texture is rewritten. */
        if (prev_fence) {
            rc = gfx2d_gpu3d_fence_wait(&gfx, prev_fence, 0);
            if (rc) return fail("render failed", rc);
            prev_fence = 0;
        }

        float dt = (float)(now - last) * 0.001f;
        last = now;
        if (dt > 0.05f) dt = 0.05f;          /* long stalls must not teleport things */

        if (want_capture) {
            want_capture = 0;
            if (wm_set_capture(mb, win_id, 1) == 0) {
                captured = 1;
            } else {
                capture_ok = 0;          /* older mdw: fall back to drag-look */
                click_eaten = 0;
            }
        }
        if (want_pause) {
            want_pause = 0;
            game_paused = !game_paused;
            if (game_paused) want_release = 1;
        }
        if (want_release) {
            want_release = 0;
            if (captured) { wm_set_capture(mb, win_id, 0); captured = 0; }
        }
        if (want_map)   { want_map = 0;   show_map = !show_map; }
        if (want_restart) {
            want_restart = 0;
            if (!G.alive) { game_reset(&G); game_paused = 0; }
        }
        int reload_now = want_reload;
        want_reload = 0;
        int weapon_now = want_weapon;
        want_weapon = 0;
        if (want_mute) {
            want_mute = 0;
            au_mute = !au_mute;
            toast(&G, au_mute ? "SOUND OFF" : "SOUND ON", 1.2f);
        }

        float mdx = mouse_dx, mdy = mouse_dy;
        mouse_dx = mouse_dy = 0.0f;

        if (!game_paused) {
            int fire = held[ACT_FIRE] || ((mouse_btn & (int)WM_MBTN_LEFT) && !click_eaten);
            game_step(&G, dt, held[ACT_FWD], held[ACT_BACK], held[ACT_LEFT], held[ACT_RIGHT],
                      held[ACT_TURNL], held[ACT_TURNR], held[ACT_LOOKUP], held[ACT_LOOKDN],
                      fire, held[ACT_SPRINT], mdx, mdy, reload_now, weapon_now);
        }
        audio_pump();

        /* camera, with a little shake after a hit */
        float shk = G.shake;
        float ryaw = G.yaw + rndf(-1.0f, 1.0f) * shk;
        float rpitch = clampf(G.pitch + rndf(-1.0f, 1.0f) * shk, -PITCH_LIMIT, PITCH_LIMIT);
        cam_p[0] = G.x; cam_p[1] = G.eye_y; cam_p[2] = G.z;

        build_scene(&G, ryaw);
        uint32_t n_world = nverts;
        build_gun(&G, ryaw, rpitch);
        uint32_t n_gun = nverts - n_world;
        build_ui(&G, show_map);

        consts[0] = cam_p[0];  consts[1] = cam_p[1];  consts[2] = cam_p[2];  consts[3] = 0.0f;
        consts[4] = cosf_(ryaw);   consts[5] = sinf_(ryaw);
        consts[6] = cosf_(rpitch); consts[7] = sinf_(rpitch);
        consts[8] = focal / aspect; consts[9] = focal; consts[10] = Z_NEAR; consts[11] = Z_FAR;
        consts[12] = clampf(G.flash / 0.06f, 0.0f, 1.0f);
        consts[13] = G.time;
        consts[14] = 0.0f; consts[15] = 0.0f;

        stream[slot_world_count] = n_world;
        stream[slot_gun_first] = n_world;
        stream[slot_gun_count] = n_gun;
        stream[slot_ui_count] = nui;
        gfx2d_gpu3d_bo_dirty(&gfx, bos[BO_VERTS], 0, 0, nverts * VTX_STRIDE, 1);
        gfx2d_gpu3d_bo_dirty(&gfx, bos[BO_UI_VERTS], 0, 0, nui * UI_STRIDE, 1);

        /* The previous fence has signalled, so the text textures are free to
         * rewrite; update them before this frame's submit reads them. */
        frames++;
        if (now - fps_since >= 250u) {
            fps = (uint32_t)((uint64_t)frames * 1000u / (now - fps_since));
            frames = 0;
            fps_since = now;
        }
        update_text(&G, game_paused, fps);

        if (!shared_surface) bos[BO_COLOR] = fb_bo[fallback_cur];

        uint64_t fence = 0;
        rc = gfx2d_gpu3d_submit(&gfx, stream, stream_len, bos, BO_COUNT,
                                shaders, SH_COUNT, &fence);
        if (rc) return fail("submit failed", rc);
        prev_fence = fence;

        int cw = win_w < (int)w ? win_w : (int)w;
        int ch = win_h < (int)h ? win_h : (int)h;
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
                wm_damage(mb, win_id, 0, 0, (uint32_t)cw, (uint32_t)ch);
            }
            fallback_have_prev = 1;
            fallback_cur ^= 1;
        }
        yield();
    }

    window_close();
    gfx2d_close(&gfx);
    return 0;
}