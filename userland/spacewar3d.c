/*
 * spacewar3d - a gravity-well dogfight against an AI opponent.
 *
 * W thrusts, A/D turn, S reverses, and Space fires. Enter restarts after a
 * match; Escape or closing the window quits.
 */
#include "libc/libc.h"
#include "gfx2d.h"
#include "gpu3d_popup.h"
#include "lib_fnt.h"
#include "spacewar3d_shaders.h"
#include "wm_protocol.h"
#include "../include/moduos/kernel/events/events.h"

#ifndef SPACEWAR3D_UNITY
#define SPACEWAR3D_UNITY 1
#endif
#if SPACEWAR3D_UNITY
#include "lib_gfx2d.c"
#include "lib_fnt.c"
#endif

#define FONT_PRIMARY  "/ModuOS/shared/assets/fonts/Terminus.fnt"
#define FONT_FALLBACK "/ModuOS/shared/assets/fonts/Unicode.fnt"
#define GPU_CAP_3D    (1u << 7)

#define PI_F          3.14159265f
#define TWO_PI_F      6.28318531f
#define WIN_W         800u
#define WIN_H         500u
#define CAM_Y         20.0f
#define CAM_Z         (-28.0f)
#define CAM_PITCH     0.62f
#define Z_NEAR        0.5f
#define Z_FAR         160.0f
#define MAX_SHOTS     32
#define MAX_VERTS     8192u
#define ARENA_HALF    18.0f
#define SUN_RADIUS    2.35f
#define WIN_SCORE     5
#define MAX_FPS       60u
#define HUD_MARGIN    8u
#define HUD_MAX       "SPACEWAR3D  YOU 00 LIVES 5  AI 00 LIVES 5  " \
                      "WASD THRUST/TURN S REVERSE SPACE FIRE  999 FPS"

enum { BO_COLOR, BO_DEPTH, BO_VERTS, BO_CONSTS, BO_HUD, BO_HUD_VERTS, BO_COUNT };
enum { SH_VS, SH_FS, SH_HUD_VS, SH_HUD_FS, SH_COUNT };
enum { ACT_NONE, ACT_LEFT, ACT_RIGHT, ACT_THRUST, ACT_REVERSE, ACT_FIRE, ACT_COUNT };

typedef struct { float p[3], n[3], c[3]; } vertex_t;
typedef struct {
    float x, z, vx, vz, angle;
    float fire_cd, respawn, invuln, thrusting;
    int lives, score, active;
} ship_t;
typedef struct { float x, z, vx, vz, life; int owner, active; } shot_t;
typedef struct {
    ship_t player, enemy;
    shot_t shots[MAX_SHOTS];
    int over, winner;
} game_t;

#define VTX_STRIDE ((uint32_t)sizeof(vertex_t))
#define HUD_STRIDE (4u * sizeof(float))

static gfx2d_t gfx;
static uint32_t bos[BO_COUNT];
static uint32_t shaders[SH_COUNT];
static uint32_t stream[192];
static uint32_t stream_len;
static uint32_t draw_count_slot;
static vertex_t *vbuf;
static uint32_t nverts;
static fnt_font_t *font;
static uint32_t *hud_px;
static uint32_t hud_w, hud_h, hud_pitch;

static wm_shm_t *mb;
static int win_id = -1;
static uint32_t *win_buf;
static uint64_t win_size;
static char win_shm[64];
static int win_w, win_h;
static int shared_surface;
static uint32_t fb_bo[2];
static uint32_t *fb_px[2];
static uint32_t fb_pitch[2];
static uint64_t fb_size[2];
static wm_key_ring_t *keys;
static uint64_t keys_size;
static uint8_t held[ACT_COUNT];
static uint8_t sc_action[512];
static int want_quit, want_restart;

static game_t game;

static uint32_t fbits(float f) {
    union { float f; uint32_t u; } v;
    v.f = f;
    return v.u;
}

static void emit(uint32_t word) { stream[stream_len++] = word; }

static float minf(float a, float b) { return a < b ? a : b; }
static float maxf(float a, float b) { return a > b ? a : b; }

static float fmodf_(float a, float b) {
    int q = (int)(a / b);
    if ((float)q > a / b) q--;
    return a - (float)q * b;
}

static float sinf_(float x) {
    x = fmodf_(x + PI_F, TWO_PI_F) - PI_F;
    if (x > PI_F * 0.5f) x = PI_F - x;
    if (x < -PI_F * 0.5f) x = -PI_F - x;
    float x2 = x * x;
    return x * (1.0f - x2 * (1.0f / 6.0f -
           x2 * (1.0f / 120.0f - x2 * (1.0f / 5040.0f))));
}

static float cosf_(float x) { return sinf_(x + PI_F * 0.5f); }

static float sqrtf_(float x) {
    if (x <= 0.0f) return 0.0f;
    __asm__("sqrtss %0, %0" : "+x"(x));
    return x;
}

static void put_vertex(const float p[3], const float n[3], const float c[3]) {
    if (nverts >= MAX_VERTS) return;
    vertex_t *v = &vbuf[nverts++];
    for (int i = 0; i < 3; i++) {
        v->p[i] = p[i];
        v->n[i] = n[i];
        v->c[i] = c[i];
    }
}

static void triangle(const float a[3], const float b[3], const float c[3],
                     const float color[3]) {
    float u[3] = { b[0] - a[0], b[1] - a[1], b[2] - a[2] };
    float v[3] = { c[0] - a[0], c[1] - a[1], c[2] - a[2] };
    float n[3] = {
        u[1] * v[2] - u[2] * v[1],
        u[2] * v[0] - u[0] * v[2],
        u[0] * v[1] - u[1] * v[0]
    };
    float length = sqrtf_(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
    if (length > 0.0001f) {
        n[0] /= length; n[1] /= length; n[2] /= length;
    } else {
        n[0] = 0.0f; n[1] = 1.0f; n[2] = 0.0f;
    }
    put_vertex(a, n, color);
    put_vertex(b, n, color);
    put_vertex(c, n, color);
}

static void box(float cx, float cy, float cz, float hx, float hy, float hz,
                float r, float g, float b) {
    if (nverts + 36u > MAX_VERTS) return;
    const float color[3] = { r, g, b };
    const float half[3] = { hx, hy, hz };
    for (int axis = 0; axis < 3; axis++) {
        for (int sign = -1; sign <= 1; sign += 2) {
            int ua = (axis + 1) % 3, va = (axis + 2) % 3;
            static const int su[4] = { -1, 1, 1, -1 };
            static const int sv[4] = { -1, -1, 1, 1 };
            float p[4][3];
            for (int k = 0; k < 4; k++) {
                float local[3];
                local[axis] = (float)sign * half[axis];
                local[ua] = (float)su[k] * half[ua];
                local[va] = (float)sv[k] * half[va];
                p[k][0] = cx + local[0];
                p[k][1] = cy + local[1];
                p[k][2] = cz + local[2];
            }
            float n[3] = { 0.0f, 0.0f, 0.0f };
            n[axis] = (float)sign;
            put_vertex(p[0], n, color); put_vertex(p[1], n, color);
            put_vertex(p[2], n, color); put_vertex(p[0], n, color);
            put_vertex(p[2], n, color); put_vertex(p[3], n, color);
        }
    }
}

static void sphere(float cx, float cy, float cz, float radius,
                   int rings, int slices, const float color[3]) {
    for (int y = 0; y < rings; y++) {
        float a0 = PI_F * (float)y / (float)rings;
        float a1 = PI_F * (float)(y + 1) / (float)rings;
        float sy0 = cosf_(a0), sy1 = cosf_(a1);
        float sr0 = sinf_(a0), sr1 = sinf_(a1);
        for (int x = 0; x < slices; x++) {
            float b0 = TWO_PI_F * (float)x / (float)slices;
            float b1 = TWO_PI_F * (float)(x + 1) / (float)slices;
            float p[4][3], n[4][3];
            float sy[4] = { sy0, sy0, sy1, sy1 };
            float sr[4] = { sr0, sr0, sr1, sr1 };
            float ang[4] = { b0, b1, b1, b0 };
            for (int k = 0; k < 4; k++) {
                n[k][0] = sr[k] * sinf_(ang[k]);
                n[k][1] = sy[k];
                n[k][2] = sr[k] * cosf_(ang[k]);
                p[k][0] = cx + n[k][0] * radius;
                p[k][1] = cy + n[k][1] * radius;
                p[k][2] = cz + n[k][2] * radius;
            }
            put_vertex(p[0], n[0], color); put_vertex(p[1], n[1], color);
            put_vertex(p[2], n[2], color); put_vertex(p[0], n[0], color);
            put_vertex(p[2], n[2], color); put_vertex(p[3], n[3], color);
        }
    }
}

static void octahedron(float cx, float cy, float cz, float r,
                       float angle, const float color[3]) {
    float s = sinf_(angle), c = cosf_(angle);
    float p[6][3] = {
        { cx, cy + r, cz }, { cx, cy - r, cz },
        { cx - r, cy, cz }, { cx + r, cy, cz },
        { cx, cy, cz - r }, { cx, cy, cz + r }
    };
    for (int i = 2; i < 6; i++) {
        float x = p[i][0] - cx, z = p[i][2] - cz;
        p[i][0] = cx + x * c + z * s;
        p[i][2] = cz - x * s + z * c;
    }
    static const uint8_t faces[8][3] = {
        {0, 2, 4}, {0, 4, 3}, {0, 3, 5}, {0, 5, 2},
        {1, 4, 2}, {1, 3, 4}, {1, 5, 3}, {1, 2, 5}
    };
    for (int i = 0; i < 8; i++)
        triangle(p[faces[i][0]], p[faces[i][1]], p[faces[i][2]], color);
}

static void sky_background(void) {
    const float cam_y = CAM_Y, cam_z = CAM_Z, depth = Z_FAR - 10.0f;
    const float cp = cosf_(CAM_PITCH), sp = sinf_(CAM_PITCH);
    const float half_w = 300.0f, half_h = 220.0f;
    static const float corners[6][2] = {
        { -1.0f, -1.0f }, { 1.0f, -1.0f }, { 1.0f, 1.0f },
        { -1.0f, -1.0f }, { 1.0f, 1.0f }, { -1.0f, 1.0f }
    };
    const float tag[3] = { 6.0f, 0.0f, 0.0f };
    for (int i = 0; i < 6; i++) {
        float vx = corners[i][0] * half_w;
        float vy = corners[i][1] * half_h;
        float d[3] = { vx, vy * cp - depth * sp, vy * sp + depth * cp };
        float p[3] = { d[0], cam_y + d[1], cam_z + d[2] };
        put_vertex(p, d, tag);
    }
}

static float wrap_delta(float d) {
    if (d > ARENA_HALF) d -= 2.0f * ARENA_HALF;
    if (d < -ARENA_HALF) d += 2.0f * ARENA_HALF;
    return d;
}

static float wrap_position(float x) {
    if (x > ARENA_HALF) x -= 2.0f * ARENA_HALF;
    if (x < -ARENA_HALF) x += 2.0f * ARENA_HALF;
    return x;
}

static void gravity(float x, float z, float strength, float *ax, float *az) {
    float r2 = x * x + z * z;
    float d = sqrtf_(r2 + 25.0f);
    float scale = strength / (d * d * d);
    *ax = -x * scale;
    *az = -z * scale;
}

static void ship_body(ship_t *s, int side) {
    s->x = side < 0 ? -10.0f : 10.0f;
    s->z = 0.0f;
    s->vx = s->vz = 0.0f;
    s->angle = side < 0 ? PI_F * 0.5f : -PI_F * 0.5f;
    s->fire_cd = 0.0f;
    s->thrusting = 0.0f;
    s->active = 1;
}

static void game_reset(game_t *g) {
    memset(g, 0, sizeof(*g));
    g->player.lives = 5;
    g->enemy.lives = 5;
    ship_body(&g->player, -1);
    ship_body(&g->enemy, 1);
    g->player.invuln = 1.5f;
    g->enemy.invuln = 1.5f;
}

static void fire_shot(game_t *g, ship_t *s, int owner) {
    for (int i = 0; i < MAX_SHOTS; i++) {
        shot_t *b = &g->shots[i];
        if (b->active) continue;
        float dx = sinf_(s->angle), dz = cosf_(s->angle);
        b->x = wrap_position(s->x + dx * 1.15f);
        b->z = wrap_position(s->z + dz * 1.15f);
        b->vx = s->vx + dx * 17.0f;
        b->vz = s->vz + dz * 17.0f;
        b->life = 2.3f;
        b->owner = owner;
        b->active = 1;
        s->fire_cd = 0.28f;
        return;
    }
}

static void kill_ship(game_t *g, ship_t *target, int scorer) {
    if (!target->active || target->invuln > 0.0f) return;
    target->active = 0;
    target->lives--;
    target->respawn = 1.4f;
    if (scorer == 0) g->player.score++;
    else if (scorer == 1) g->enemy.score++;

    if (g->player.score >= WIN_SCORE || g->enemy.lives <= 0 ||
        g->player.lives <= 0 || g->enemy.score >= WIN_SCORE) {
        g->over = 1;
        g->winner = (g->player.score >= WIN_SCORE || g->enemy.lives <= 0) ? 0 : 1;
    }
}

static void step_ship(ship_t *s, float dt, int turn, int thrust, int reverse) {
    s->fire_cd = maxf(0.0f, s->fire_cd - dt);
    s->invuln = maxf(0.0f, s->invuln - dt);
    s->thrusting = (float)thrust;
    s->angle += (float)turn * 3.2f * dt;
    if (s->angle > PI_F) s->angle -= TWO_PI_F;
    if (s->angle < -PI_F) s->angle += TWO_PI_F;

    float ax, az;
    gravity(s->x, s->z, 110.0f, &ax, &az);
    float forward_x = sinf_(s->angle), forward_z = cosf_(s->angle);
    float thrust_power = thrust ? 10.0f : 0.0f;
    float reverse_power = reverse ? -5.0f : 0.0f;
    ax += forward_x * (thrust_power + reverse_power);
    az += forward_z * (thrust_power + reverse_power);
    s->vx = (s->vx + ax * dt) * (1.0f - 0.025f * dt);
    s->vz = (s->vz + az * dt) * (1.0f - 0.025f * dt);
    float speed = sqrtf_(s->vx * s->vx + s->vz * s->vz);
    if (speed > 14.0f) {
        s->vx *= 14.0f / speed;
        s->vz *= 14.0f / speed;
    }
    s->x = wrap_position(s->x + s->vx * dt);
    s->z = wrap_position(s->z + s->vz * dt);
}

static void ai_step(game_t *g, float dt) {
    ship_t *ai = &g->enemy;
    if (!ai->active) return;
    int turn = 0, thrust = 0, fire = 0;
    float dx = 0.0f, dz = 1.0f, distance = 20.0f;

    if (g->player.active) {
        float raw_dx = wrap_delta(g->player.x - ai->x);
        float raw_dz = wrap_delta(g->player.z - ai->z);
        distance = sqrtf_(raw_dx * raw_dx + raw_dz * raw_dz);
        float lead = minf(distance / 17.0f, 0.75f);
        dx = wrap_delta(g->player.x + g->player.vx * lead - ai->x);
        dz = wrap_delta(g->player.z + g->player.vz * lead - ai->z);
        distance = sqrtf_(dx * dx + dz * dz);
    }
    float star_distance = sqrtf_(ai->x * ai->x + ai->z * ai->z);
    if (star_distance < 6.0f) {
        dx = ai->x;
        dz = ai->z;
        distance = 6.0f - star_distance;
    }
    float target_len = sqrtf_(dx * dx + dz * dz);
    if (target_len > 0.001f) {
        dx /= target_len;
        dz /= target_len;
        float fx = sinf_(ai->angle), fz = cosf_(ai->angle);
        float cross = fz * dx - fx * dz;
        float dot = fx * dx + fz * dz;
        if (cross > 0.045f) turn = 1;
        else if (cross < -0.045f) turn = -1;
        else if (dot < 0.0f) turn = ai->x < 0.0f ? 1 : -1;
        thrust = distance > 8.0f || star_distance < 6.0f ||
                 sqrtf_(ai->vx * ai->vx + ai->vz * ai->vz) < 4.0f;
        fire = g->player.active && distance < 25.0f && dot > 0.94f;
    }

    step_ship(ai, dt, turn, thrust, 0);
    if (fire && ai->fire_cd <= 0.0f) fire_shot(g, ai, 1);
}

static void game_step(game_t *g, float dt, const uint8_t *keys_down) {
    while (dt > 0.0f && !g->over) {
        float step = minf(dt, 1.0f / 60.0f);
        ship_t *p = &g->player, *e = &g->enemy;

        if (!p->active && p->lives > 0) {
            p->respawn -= step;
            if (p->respawn <= 0.0f) {
                ship_body(p, -1);
                p->invuln = 1.4f;
            }
        }
        if (!e->active && e->lives > 0) {
            e->respawn -= step;
            if (e->respawn <= 0.0f) {
                ship_body(e, 1);
                e->invuln = 1.4f;
            }
        }

        if (p->active) {
            step_ship(p, step, (int)keys_down[ACT_RIGHT] - (int)keys_down[ACT_LEFT],
                      keys_down[ACT_THRUST], keys_down[ACT_REVERSE]);
            if (keys_down[ACT_FIRE] && p->fire_cd <= 0.0f)
                fire_shot(g, p, 0);
        }
        ai_step(g, step);

        if (p->active && p->invuln <= 0.0f &&
            p->x * p->x + p->z * p->z < (SUN_RADIUS + 0.3f) * (SUN_RADIUS + 0.3f))
            kill_ship(g, p, 1);
        if (!g->over && e->active && e->invuln <= 0.0f &&
            e->x * e->x + e->z * e->z < (SUN_RADIUS + 0.3f) * (SUN_RADIUS + 0.3f))
            kill_ship(g, e, 0);

        for (int i = 0; i < MAX_SHOTS && !g->over; i++) {
            shot_t *b = &g->shots[i];
            if (!b->active) continue;
            float ax, az;
            gravity(b->x, b->z, 42.0f, &ax, &az);
            b->vx += ax * step;
            b->vz += az * step;
            b->x = wrap_position(b->x + b->vx * step);
            b->z = wrap_position(b->z + b->vz * step);
            b->life -= step;
            if (b->life <= 0.0f ||
                b->x * b->x + b->z * b->z < (SUN_RADIUS + 0.15f) * (SUN_RADIUS + 0.15f)) {
                b->active = 0;
                continue;
            }
            ship_t *target = b->owner == 0 ? e : p;
            if (target->active && target->invuln <= 0.0f) {
                float dx = wrap_delta(target->x - b->x);
                float dz = wrap_delta(target->z - b->z);
                if (dx * dx + dz * dz < 0.95f * 0.95f) {
                    kill_ship(g, target, b->owner);
                    b->active = 0;
                }
            }
        }
        dt -= step;
    }
}

static void ring(float radius, float width, float y, const float color[3]) {
    const int count = 72;
    const float n[3] = { 0.0f, 1.0f, 0.0f };
    for (int i = 0; i < count; i++) {
        float a0 = TWO_PI_F * (float)i / (float)count;
        float a1 = TWO_PI_F * (float)(i + 1) / (float)count;
        float c0 = cosf_(a0), s0 = sinf_(a0);
        float c1 = cosf_(a1), s1 = sinf_(a1);
        float p0[3] = { c0 * (radius - width), y, s0 * (radius - width) };
        float p1[3] = { c0 * (radius + width), y, s0 * (radius + width) };
        float p2[3] = { c1 * (radius + width), y, s1 * (radius + width) };
        float p3[3] = { c1 * (radius - width), y, s1 * (radius - width) };
        put_vertex(p0, n, color); put_vertex(p1, n, color); put_vertex(p2, n, color);
        put_vertex(p0, n, color); put_vertex(p2, n, color); put_vertex(p3, n, color);
    }
}

static void ship_vertex(const ship_t *s, float lx, float y, float lz,
                        float out[3]) {
    float sn = sinf_(s->angle), cs = cosf_(s->angle);
    out[0] = s->x + lx * cs + lz * sn;
    out[1] = y;
    out[2] = s->z - lx * sn + lz * cs;
}

static void draw_ship(const ship_t *s, int enemy, float time) {
    static const float player_col[3] = { 0.16f, 0.78f, 1.0f };
    static const float enemy_col[3] = { 1.0f, 0.24f, 0.17f };
    static const float wing_col[3] = { 0.12f, 0.36f, 0.75f };
    static const float enemy_wing[3] = { 0.66f, 0.12f, 0.18f };
    static const float glass[3] = { 0.60f, 0.91f, 1.0f };
    static const float flame_a[3] = { 1.0f, 0.77f, 0.22f };
    static const float flame_b[3] = { 1.0f, 0.28f, 0.06f };
    const float *hull = enemy ? enemy_col : player_col;
    const float *wing = enemy ? enemy_wing : wing_col;
    float nose[3], left[3], right[3], tail[3], cockpit[3];
    ship_vertex(s, 0.0f, 0.88f, 1.15f, nose);
    ship_vertex(s, -0.78f, 0.68f, -0.68f, left);
    ship_vertex(s, 0.78f, 0.68f, -0.68f, right);
    ship_vertex(s, 0.0f, 0.74f, -0.95f, tail);
    ship_vertex(s, 0.0f, 1.05f, 0.05f, cockpit);
    triangle(nose, left, cockpit, hull);
    triangle(nose, cockpit, right, hull);
    triangle(cockpit, left, tail, wing);
    triangle(cockpit, tail, right, wing);
    octahedron(cockpit[0], cockpit[1], cockpit[2], 0.20f,
               s->angle, glass);
    if (s->thrusting > 0.0f) {
        float flame_len = 1.35f + 0.20f * sinf_(time * 31.0f + (float)enemy);
        float a[3], b[3], tip[3];
        ship_vertex(s, -0.20f, 0.72f, -0.80f, a);
        ship_vertex(s, 0.20f, 0.72f, -0.80f, b);
        ship_vertex(s, 0.0f, 0.73f, -0.80f - flame_len, tip);
        triangle(a, b, tip, flame_a);
        ship_vertex(s, -0.10f, 0.75f, -0.84f, a);
        ship_vertex(s, 0.10f, 0.75f, -0.84f, b);
        ship_vertex(s, 0.0f, 0.75f, -0.84f - flame_len * 0.62f, tip);
        triangle(a, b, tip, flame_b);
    }
}

static void build_scene(const game_t *g, float time) {
    nverts = 0;
    sky_background();

    box(0.0f, 0.02f, -ARENA_HALF, ARENA_HALF, 0.08f, 0.12f,
        0.05f, 0.35f, 0.62f);
    box(0.0f, 0.02f, ARENA_HALF, ARENA_HALF, 0.08f, 0.12f,
        0.05f, 0.35f, 0.62f);
    box(-ARENA_HALF, 0.02f, 0.0f, 0.12f, 0.08f, ARENA_HALF,
        0.05f, 0.35f, 0.62f);
    box(ARENA_HALF, 0.02f, 0.0f, 0.12f, 0.08f, ARENA_HALF,
        0.05f, 0.35f, 0.62f);

    static const float orbit_a[3] = { 0.45f, 0.18f, 0.08f };
    static const float orbit_b[3] = { 0.18f, 0.27f, 0.62f };
    static const float sun_col[3] = { 1.0f, 0.53f, 0.10f };
    ring(SUN_RADIUS + 0.65f, 0.035f, 0.12f, orbit_a);
    ring(SUN_RADIUS + 1.25f, 0.025f, 0.10f, orbit_b);
    sphere(0.0f, 0.0f, 0.0f, SUN_RADIUS, 10, 20, sun_col);

    if (g->player.active &&
        (g->player.invuln <= 0.0f || ((int)(time * 12.0f) & 1) == 0))
        draw_ship(&g->player, 0, time);
    if (g->enemy.active &&
        (g->enemy.invuln <= 0.0f || ((int)(time * 12.0f) & 1) == 0))
        draw_ship(&g->enemy, 1, time);

    static const float player_shot[3] = { 0.28f, 0.88f, 1.0f };
    static const float enemy_shot[3] = { 1.0f, 0.37f, 0.15f };
    for (int i = 0; i < MAX_SHOTS; i++) {
        const shot_t *b = &g->shots[i];
        if (b->active)
            octahedron(b->x, 0.75f, b->z, 0.19f, time * 4.0f,
                       b->owner == 0 ? player_shot : enemy_shot);
    }
}

static void draw_hud(const char *text) {
    for (uint32_t y = 0; y < hud_h; y++) {
        uint32_t *row = (uint32_t *)((uint8_t *)hud_px + (size_t)y * hud_pitch);
        for (uint32_t x = 0; x < hud_w; x++) row[x] = 0xFF080B18u;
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

static void build_hud_quad(float *out, uint32_t w, uint32_t h) {
    static const float corner[6][2] = {
        { 0, 0 }, { 1, 0 }, { 1, 1 }, { 0, 0 }, { 1, 1 }, { 0, 1 }
    };
    for (int i = 0; i < 6; i++) {
        float px = (float)HUD_MARGIN + corner[i][0] * (float)hud_w;
        float py = (float)HUD_MARGIN + corner[i][1] * (float)hud_h;
        *out++ = px / (float)w * 2.0f - 1.0f;
        *out++ = 1.0f - py / (float)h * 2.0f;
        *out++ = corner[i][0];
        *out++ = corner[i][1];
    }
}

static void build_stream(uint32_t w, uint32_t h) {
    stream_len = 0;
    emit(GPU3D_CMD_HDR(GPU3D_OP_SET_RENDER_TARGETS, 7));
    emit(1); emit(BO_COLOR); emit(GPU3D_NO_BO); emit(GPU3D_NO_BO);
    emit(GPU3D_NO_BO); emit(BO_DEPTH);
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
    emit(fbits(0.004f)); emit(fbits(0.006f)); emit(fbits(0.018f)); emit(fbits(1.0f));
    emit(fbits(1.0f)); emit(0);

    emit(GPU3D_CMD_HDR(GPU3D_OP_SET_VERTEX_LAYOUT, 14));
    emit(3);
    emit(0); emit(0); emit(GPU3D_FMT_R32G32B32_FLOAT); emit(0);
    emit(0); emit(3u * sizeof(float)); emit(GPU3D_FMT_R32G32B32_FLOAT); emit(1);
    emit(0); emit(6u * sizeof(float)); emit(GPU3D_FMT_R32G32B32_FLOAT); emit(2);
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
    emit(0); emit(0);

    emit(GPU3D_CMD_HDR(GPU3D_OP_SET_DEPTH_STENCIL, 5));
    emit(0); emit(0); emit(GPU3D_CMP_ALWAYS); emit(0);
    emit(GPU3D_CMD_HDR(GPU3D_OP_SET_SAMPLER, 6));
    emit(0); emit(GPU3D_FILTER_NEAREST); emit(GPU3D_FILTER_NEAREST);
    emit(GPU3D_WRAP_CLAMP); emit(GPU3D_WRAP_CLAMP);
    emit(GPU3D_CMD_HDR(GPU3D_OP_SET_TEXTURE, 4));
    emit(GPU3D_STAGE_FRAGMENT); emit(0); emit(BO_HUD);
    emit(GPU3D_CMD_HDR(GPU3D_OP_SET_VERTEX_LAYOUT, 10));
    emit(2);
    emit(0); emit(0); emit(GPU3D_FMT_R32G32_FLOAT); emit(0);
    emit(0); emit(2u * sizeof(float)); emit(GPU3D_FMT_R32G32_FLOAT); emit(1);
    emit(GPU3D_CMD_HDR(GPU3D_OP_SET_VERTEX_BUFFER, 5));
    emit(0); emit(BO_HUD_VERTS); emit(0); emit(HUD_STRIDE);
    emit(GPU3D_CMD_HDR(GPU3D_OP_BIND_SHADER, 3));
    emit(GPU3D_STAGE_VERTEX); emit(SH_HUD_VS);
    emit(GPU3D_CMD_HDR(GPU3D_OP_BIND_SHADER, 3));
    emit(GPU3D_STAGE_FRAGMENT); emit(SH_HUD_FS);
    emit(GPU3D_CMD_HDR(GPU3D_OP_DRAW, 4));
    emit(GPU3D_TOPO_TRIANGLE_LIST); emit(6); emit(0);
}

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
    if (keys) { munmap(keys, (size_t)keys_size); keys = NULL; }
    if (win_buf) { munmap(win_buf, (size_t)win_size); win_buf = NULL; }
}

static int fail(const char *what, int rc) {
    printf("spacewar3d: %s (%d)\n", what, rc);
    window_close();
    gfx2d_close(&gfx);
    return 1;
}

static int map_window(const char *name, uint64_t size) {
    int fd = shm_open(name, O_RDWR, 0, 0);
    if (fd < 0) return -1;
    uint32_t *p = (uint32_t *)mmap(NULL, (size_t)size, PROT_R | PROT_W,
                                   MAP_SHARED, fd);
    close(fd);
    if (p == MAP_FAILED) return -1;
    if (win_buf) munmap(win_buf, (size_t)win_size);
    win_buf = p;
    win_size = size;
    strncpy(win_shm, name, sizeof(win_shm) - 1);
    win_shm[sizeof(win_shm) - 1] = 0;
    return 0;
}

static int window_poll(int *minimized, int *focused) {
    wm_win_info_t list[WM_MAX_WINDOWS];
    int count = wm_list_windows(mb, list);
    if (count < 0) return 1;
    for (int i = 0; i < count; i++) {
        if (list[i].win_id != win_id) continue;
        *minimized = list[i].state == WM_STATE_MINIMIZED;
        *focused = list[i].focused;
        if (strcmp(list[i].shm_name, win_shm) != 0 ||
            list[i].w != win_w || list[i].h != win_h) {
            if (map_window(list[i].shm_name, list[i].shm_size) != 0)
                return -1;
            win_w = list[i].w;
            win_h = list[i].h;
        }
        return 1;
    }
    return 0;
}

static int classify(const KeyboardEventData *k) {
    char a = k->ascii;
    if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
    if (k->keycode == KEY_ARROW_LEFT || a == 'a') return ACT_LEFT;
    if (k->keycode == KEY_ARROW_RIGHT || a == 'd') return ACT_RIGHT;
    if (k->keycode == KEY_ARROW_UP || a == 'w') return ACT_THRUST;
    if (k->keycode == KEY_ARROW_DOWN || a == 's') return ACT_REVERSE;
    if (k->keycode == KEY_SPACE || a == ' ') return ACT_FIRE;
    return ACT_NONE;
}

static void release_all_keys(void) {
    memset(held, 0, sizeof(held));
    memset(sc_action, 0, sizeof(sc_action));
}

static void poll_input(void) {
    KeyboardEventData k;
    int released;
    while (keys && wm_key_ring_pop_ex(keys, &k, &released)) {
        uint32_t idx = (uint32_t)k.scancode | (k.is_extended ? 0x100u : 0u);
        if (idx >= sizeof(sc_action)) continue;
        if (!released) {
            if (k.keycode == KEY_ESCAPE) want_quit = 1;
            if (k.keycode == KEY_ENTER) want_restart = 1;
            int action = classify(&k);
            if (action) {
                held[action] = 1;
                sc_action[idx] = (uint8_t)action;
            }
        } else {
            int action = sc_action[idx];
            if (!action) action = classify(&k);
            if (action) held[action] = 0;
            sc_action[idx] = 0;
        }
    }
}

static int make_image(uint32_t w, uint32_t h, uint32_t format,
                      uint32_t usage, uint32_t *bo) {
    gfx2d_gpu3d_bo_desc_t d;
    memset(&d, 0, sizeof(d));
    d.usage = usage;
    d.placement = GPU3D_PLACE_SYSTEM;
    d.format = format;
    d.width = w;
    d.height = h;
    return gfx2d_gpu3d_bo_create(&gfx, &d, bo, NULL);
}

static int map_render_target(uint32_t w, uint32_t h, uint32_t *bo,
                             uint32_t **pixels, uint32_t *pitch, uint64_t *size) {
    int rc = make_image(w, h, GPU3D_FMT_B8G8R8A8_UNORM,
                        GPU3D_BO_RENDER_TARGET | GPU3D_BO_CPU_MAP, bo);
    if (rc) return rc;
    rc = gfx2d_gpu3d_bo_map(&gfx, *bo, (void **)pixels, size, pitch);
    if (rc || !*pixels || !*size) {
        gfx2d_gpu3d_bo_destroy(&gfx, *bo);
        *bo = 0;
        return rc ? rc : -1;
    }
    return 0;
}

static void discard_render_target(uint32_t bo, uint32_t *pixels, uint64_t size) {
    if (pixels && size) munmap(pixels, (size_t)size);
    if (bo) gfx2d_gpu3d_bo_destroy(&gfx, bo);
}

static int resize_render_targets(uint32_t w, uint32_t h) {
    uint32_t new_color = 0, new_depth = 0;
    uint32_t new_fb_bo[2] = { 0, 0 };
    uint32_t *new_fb_px[2] = { NULL, NULL };
    uint32_t new_fb_pitch[2] = { 0, 0 };
    uint64_t new_fb_size[2] = { 0, 0 };
    int rc = make_image(w, h, GPU3D_FMT_D32_FLOAT, GPU3D_BO_DEPTH_STENCIL,
                        &new_depth);
    if (rc) goto failed;

    if (shared_surface) {
        gfx2d_gpu3d_bo_share_t share;
        rc = make_image(w, h, GPU3D_FMT_B8G8R8A8_UNORM,
                        GPU3D_BO_SAMPLED | GPU3D_BO_RENDER_TARGET, &new_color);
        if (rc) goto failed;
        rc = gfx2d_gpu3d_bo_export(&gfx, new_color, &share);
        if (rc || share.width != w || share.height != h ||
            share.format != GPU3D_FMT_B8G8R8A8_UNORM ||
            wm_set_surface(mb, win_id, share.share_id, w, h,
                           GPU3D_FMT_B8G8R8A8_UNORM) != 0) {
            if (!rc) rc = -1;
            goto failed;
        }
    } else {
        for (int i = 0; i < 2; i++) {
            rc = map_render_target(w, h, &new_fb_bo[i], &new_fb_px[i],
                                   &new_fb_pitch[i], &new_fb_size[i]);
            if (rc) goto failed;
        }
    }

    {
        uint32_t old_depth = bos[BO_DEPTH];
        bos[BO_DEPTH] = new_depth;
        new_depth = 0;
        if (shared_surface) {
            uint32_t old_color = bos[BO_COLOR];
            bos[BO_COLOR] = new_color;
            new_color = 0;
            gfx2d_gpu3d_bo_destroy(&gfx, old_color);
        } else {
            for (int i = 0; i < 2; i++) {
                discard_render_target(fb_bo[i], fb_px[i], fb_size[i]);
                fb_bo[i] = new_fb_bo[i];
                fb_px[i] = new_fb_px[i];
                fb_pitch[i] = new_fb_pitch[i];
                fb_size[i] = new_fb_size[i];
                new_fb_bo[i] = 0;
                new_fb_px[i] = NULL;
                new_fb_size[i] = 0;
            }
            bos[BO_COLOR] = fb_bo[0];
        }
        gfx2d_gpu3d_bo_destroy(&gfx, old_depth);
    }
    return 0;

failed:
    discard_render_target(new_color, NULL, 0);
    discard_render_target(new_depth, NULL, 0);
    for (int i = 0; i < 2; i++)
        discard_render_target(new_fb_bo[i], new_fb_px[i], new_fb_size[i]);
    return rc;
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
    void *data = len > 0 ? malloc((size_t)len) : NULL;
    fnt_font_t *out = NULL;
    if (data) {
        size_t got = 0;
        while (got < (size_t)len) {
            ssize_t n = read(fd, (uint8_t *)data + got, (size_t)len - got);
            if (n <= 0) break;
            got += (size_t)n;
        }
        if (got == (size_t)len) out = fnt_load_font(data, got);
        free(data);
    }
    close(fd);
    return out;
}

typedef uint64_t __attribute__((may_alias, aligned(1))) u64_t;

static void copy_fast(void *dst, const void *src, size_t bytes) {
    u64_t *d = (u64_t *)dst;
    const u64_t *s = (const u64_t *)src;
    size_t n = bytes >> 3;
    while (n--) *d++ = *s++;
    if (bytes & 7u)
        memcpy(d, s, bytes & 7u);
}

int md_main(long argc, char **argv) {
    (void)argc;
    (void)argv;
    gfx2d_info_t info;
    gfx2d_gpu3d_caps_t caps;

    if (gfx2d_open(&gfx) != 0) return fail("cannot open display", 0);
    int rc = gfx2d_get_info(&gfx, &info);
    if (rc) return fail("cannot query display", rc);
    if (!(info.caps & GPU_CAP_3D)) return (gpu3d_popup_report(&gfx, "Spacewar 3D", "display has no 3D pipeline", 0), fail("display has no 3D pipeline", 0));
    rc = gfx2d_gpu3d_get_caps(&gfx, &caps);
    if (rc) return (gpu3d_popup_report(&gfx, "Spacewar 3D", "no 3D backend", 0), fail("no 3D backend", rc));
    if (!(caps.flags & GPU3D_CAPF_PROGRAMMABLE) || !(caps.flags & GPU3D_CAPF_DEPTH))
        return (gpu3d_popup_report(&gfx, "Spacewar 3D", "backend lacks shaders or depth", 0), fail("backend lacks shaders or depth", 0));

    uint32_t w = WIN_W < caps.max_texture_dim ? WIN_W : caps.max_texture_dim;
    uint32_t h = WIN_H < caps.max_texture_dim ? WIN_H : caps.max_texture_dim;
    if (!w || !h) return fail("invalid render-target size", 0);
    rc = gfx2d_gpu3d_shader_create(&gfx, GPU3D_STAGE_VERTEX, sw_vs_umcs,
                                   sizeof(sw_vs_umcs), &shaders[SH_VS]);
    if (rc) return (gpu3d_popup_report(&gfx, "Spacewar 3D", "vertex shader rejected", 0), fail("vertex shader rejected", rc));
    rc = gfx2d_gpu3d_shader_create(&gfx, GPU3D_STAGE_FRAGMENT, sw_fs_umcs,
                                   sizeof(sw_fs_umcs), &shaders[SH_FS]);
    if (rc) return (gpu3d_popup_report(&gfx, "Spacewar 3D", "fragment shader rejected", 0), fail("fragment shader rejected", rc));
    rc = gfx2d_gpu3d_shader_create(&gfx, GPU3D_STAGE_VERTEX, hud_vs_umcs,
                                   sizeof(hud_vs_umcs), &shaders[SH_HUD_VS]);
    if (rc) return (gpu3d_popup_report(&gfx, "Spacewar 3D", "HUD vertex shader rejected", 0), fail("HUD vertex shader rejected", rc));
    rc = gfx2d_gpu3d_shader_create(&gfx, GPU3D_STAGE_FRAGMENT, hud_fs_umcs,
                                   sizeof(hud_fs_umcs), &shaders[SH_HUD_FS]);
    if (rc) return (gpu3d_popup_report(&gfx, "Spacewar 3D", "HUD fragment shader rejected", 0), fail("HUD fragment shader rejected", rc));

    font = load_font(FONT_PRIMARY);
    if (!font) font = load_font(FONT_FALLBACK);
    if (!font) return fail("cannot load a font", 0);
    hud_w = (uint32_t)fnt_string_width(font, HUD_MAX);
    hud_h = font->header.glyph_height;

    void *texture = NULL, *hud_vb = NULL, *world_vb = NULL, *constant_buf = NULL;
    gfx2d_gpu3d_bo_desc_t td;
    memset(&td, 0, sizeof(td));
    td.usage = GPU3D_BO_SAMPLED | GPU3D_BO_CPU_MAP | GPU3D_BO_DIRTY_TRACKED;
    td.placement = GPU3D_PLACE_SYSTEM;
    td.format = GPU3D_FMT_B8G8R8A8_UNORM;
    td.width = hud_w;
    td.height = hud_h;
    rc = gfx2d_gpu3d_bo_create(&gfx, &td, &bos[BO_HUD], NULL);
    if (rc) return fail("HUD texture", rc);
    rc = gfx2d_gpu3d_bo_map(&gfx, bos[BO_HUD], &texture, NULL, &hud_pitch);
    if (rc || !texture) return fail("HUD texture map", rc);
    hud_px = (uint32_t *)texture;

    rc = make_buffer(6u * HUD_STRIDE, GPU3D_BO_VERTEX | GPU3D_BO_DIRTY_TRACKED,
                     &bos[BO_HUD_VERTS], &hud_vb);
    if (rc) return fail("HUD vertex buffer", rc);
    rc = make_buffer((uint64_t)MAX_VERTS * VTX_STRIDE,
                     GPU3D_BO_VERTEX | GPU3D_BO_DIRTY_TRACKED,
                     &bos[BO_VERTS], &world_vb);
    if (rc) return fail("world vertex buffer", rc);
    vbuf = (vertex_t *)world_vb;
    rc = make_buffer(12u * sizeof(float), GPU3D_BO_CONSTANT,
                     &bos[BO_CONSTS], &constant_buf);
    if (rc) return fail("constant buffer", rc);
    rc = make_image(w, h, GPU3D_FMT_D32_FLOAT, GPU3D_BO_DEPTH_STENCIL, &bos[BO_DEPTH]);
    if (rc) return fail("depth buffer", rc);
    rc = make_image(w, h, GPU3D_FMT_B8G8R8A8_UNORM,
                    GPU3D_BO_SAMPLED | GPU3D_BO_RENDER_TARGET, &bos[BO_COLOR]);
    if (rc) return fail("render target", rc);

    build_hud_quad((float *)hud_vb, w, h);
    gfx2d_gpu3d_bo_dirty(&gfx, bos[BO_HUD_VERTS], 0, 0, 6u * HUD_STRIDE, 1);
    build_stream(w, h);

    mb = wm_ipc_connect(3000);
    if (!mb) return fail("window manager unavailable", 0);
    wm_request_t req;
    wm_response_t resp;
    memset(&req, 0, sizeof(req));
    req.cmd = WM_CMD_CREATE;
    req.w = w;
    req.h = h;
    req.flags = WM_FLAG_KEY_RELEASES;
    req.pid = (uint32_t)getpid();
    strcpy(req.title, "Spacewar3D");
    if (wm_ipc_call(mb, &req, &resp, 3000) != 0 || !resp.success)
        return fail("window creation failed", 0);
    win_id = resp.win_id;
    win_w = (int)w;
    win_h = (int)h;
    if (map_window(resp.shm_name, resp.shm_size) != 0)
        return fail("cannot map window", 0);
    int key_fd = shm_open(resp.key_shm_name, O_RDWR, 0, 0);
    if (key_fd < 0) return fail("cannot open window input", key_fd);
    void *key_map = mmap(NULL, (size_t)resp.key_shm_size, PROT_R | PROT_W,
                         MAP_SHARED, key_fd);
    close(key_fd);
    if (key_map == MAP_FAILED) return fail("cannot map window input", 0);
    keys = (wm_key_ring_t *)key_map;
    keys_size = resp.key_shm_size;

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
            rc = map_render_target(w, h, &fb_bo[i], &fb_px[i],
                                   &fb_pitch[i], &fb_size[i]);
            if (rc) return fail("fallback render target", rc);
        }
        bos[BO_COLOR] = fb_bo[0];
    }

    const float focal = 1.0f / 0.57735027f;
    float aspect = (float)w / (float)h;
    float *constants = (float *)constant_buf;
    game_reset(&game);

    uint64_t last = time_ms(), next_poll = last + 250u;
    uint64_t fps_since = last;
    uint32_t frames = 0, fps = 0;
    uint64_t hud_at = 0, previous_fence = 0;
    int paused = 0, fallback_index = 0, fallback_has_frame = 0;
    char hud[128], shown[128] = "";
    snprintf(hud, sizeof(hud),
             "SPACEWAR3D YOU %02d LIVES %d AI %02d LIVES %d  WASD THRUST/TURN S REVERSE SPACE FIRE",
             game.player.score, game.player.lives, game.enemy.score, game.enemy.lives);
    draw_hud(hud);
    strncpy(shown, hud, sizeof(shown) - 1);
    gfx2d_gpu3d_bo_dirty(&gfx, bos[BO_HUD], 0, 0, hud_w, hud_h);

    while (!want_quit) {
        uint64_t now = time_ms();
        poll_input();
        if (now >= next_poll) {
            int old_w = win_w, old_h = win_h;
            int minimized = 0, focused = 1;
            int poll_rc = window_poll(&minimized, &focused);
            if (poll_rc == 0) break;
            if (poll_rc < 0) return fail("cannot remap resized window", -1);
            if (win_w != old_w || win_h != old_h) {
                if (win_w <= 0 || win_h <= 0 ||
                    (uint32_t)win_w > caps.max_texture_dim ||
                    (uint32_t)win_h > caps.max_texture_dim)
                    return fail("window exceeds GPU texture limits", 0);
                if (previous_fence) {
                    rc = gfx2d_gpu3d_fence_wait(&gfx, previous_fence, 10000);
                    if (rc) return fail("render failed during resize", rc);
                    previous_fence = 0;
                }
                w = (uint32_t)win_w;
                h = (uint32_t)win_h;
                rc = resize_render_targets(w, h);
                if (rc) return fail("cannot resize render targets", rc);
                aspect = (float)w / (float)h;
                build_hud_quad((float *)hud_vb, w, h);
                gfx2d_gpu3d_bo_dirty(&gfx, bos[BO_HUD_VERTS], 0, 0,
                                     6u * HUD_STRIDE, 1);
                build_stream(w, h);
                fallback_index = 0;
                fallback_has_frame = 0;
            }
            if (!focused) release_all_keys();
            paused = minimized;
            next_poll = now + (paused ? 200u : 250u);
        }
        if (paused) {
            last = now;
            yield();
            continue;
        }
        if (previous_fence) {
            rc = gfx2d_gpu3d_fence_wait(&gfx, previous_fence, 0);
            if (rc) return fail("render fence failed", rc);
            previous_fence = 0;
        }

        float dt = (float)(now - last) * 0.001f;
        last = now;
        dt = minf(dt, 0.05f);
        if (want_restart) {
            if (game.over) game_reset(&game);
            want_restart = 0;
        }
        if (!game.over) game_step(&game, dt, held);
        float game_time = (float)now * 0.001f;
        build_scene(&game, game_time);

        constants[0] = 0.0f; constants[1] = CAM_Y; constants[2] = CAM_Z; constants[3] = 0.0f;
        constants[4] = cosf_(CAM_PITCH); constants[5] = sinf_(CAM_PITCH);
        constants[6] = focal / aspect; constants[7] = focal;
        constants[8] = Z_NEAR; constants[9] = Z_FAR;
        constants[10] = constants[11] = 0.0f;

        stream[draw_count_slot] = nverts;
        gfx2d_gpu3d_bo_dirty(&gfx, bos[BO_VERTS], 0, 0,
                             nverts * VTX_STRIDE, 1);
        frames++;
        if (now - fps_since >= 500u) {
            fps = (uint32_t)((uint64_t)frames * 1000u / (now - fps_since));
            frames = 0;
            fps_since = now;
        }
        if (now - hud_at >= 100u) {
            hud_at = now;
            if (game.over)
                snprintf(hud, sizeof(hud), "SPACEWAR3D  %s  ENTER RESTART",
                         game.winner == 0 ? "YOU WIN!" : "AI WINS");
            else
                snprintf(hud, sizeof(hud),
                         "SPACEWAR3D  YOU %02d LIVES %d  AI %02d LIVES %d  "
                         "WASD THRUST/TURN S REVERSE SPACE FIRE  %u FPS",
                         game.player.score, game.player.lives, game.enemy.score,
                         game.enemy.lives, fps);
            if (strcmp(hud, shown) != 0) {
                strncpy(shown, hud, sizeof(shown) - 1);
                shown[sizeof(shown) - 1] = 0;
                draw_hud(shown);
                gfx2d_gpu3d_bo_dirty(&gfx, bos[BO_HUD], 0, 0, hud_w, hud_h);
            }
        }

        if (!shared_surface) bos[BO_COLOR] = fb_bo[fallback_index];
        uint64_t fence = 0;
        rc = gfx2d_gpu3d_submit(&gfx, stream, stream_len, bos, BO_COUNT,
                                shaders, SH_COUNT, &fence);
        if (rc) return fail("GPU submit failed", rc);
        previous_fence = fence;

        int cw = win_w < (int)w ? win_w : (int)w;
        int ch = win_h < (int)h ? win_h : (int)h;
        if (shared_surface) {
            wm_damage(mb, win_id, 0, 0, (uint32_t)cw, (uint32_t)ch);
        } else {
            if (fallback_has_frame) {
                int previous = fallback_index ^ 1;
                for (int y = 0; y < ch; y++)
                    copy_fast(win_buf + (size_t)y * (size_t)win_w,
                              (const uint8_t *)fb_px[previous] +
                                  (size_t)y * fb_pitch[previous],
                              (size_t)cw * 4u);
                wm_damage(mb, win_id, 0, 0, (uint32_t)cw, (uint32_t)ch);
            }
            fallback_has_frame = 1;
            fallback_index ^= 1;
        }

        uint64_t due = now + 1000u / MAX_FPS;
        while (time_ms() < due) yield();
    }

    window_close();
    gfx2d_close(&gfx);
    return 0;
}
