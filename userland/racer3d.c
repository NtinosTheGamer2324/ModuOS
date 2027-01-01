// racer3d.c -- GPU3D circuit racer for ModuOS / mdw.
//
//   W / Up      accelerate          S / Down    brake
//   A / Left    steer left          D / Right   steer right
//   Space       nitro               P           pause
//   Enter       restart             Esc         quit
//   F3          show/hide the FPS counter
//   M           sound on/off (sound goes through audiod)
//
// Menus work with the mouse too. In a race, hold right click and drag to look
// around (let go and the camera swings back). A quick right click pauses; when paused or
// finished, left click resumes or restarts and right click opens the menu.
//
// Uses dash3d's HUD shaders (dash3d_shaders.h) and its own scene shaders
// (racer3d_shaders.h). Rendering is batched: the road, terrain, rails and
// plants are built once into a static vertex buffer, cut into chunks, and
// only the chunks near the view are drawn, neighbours merged into one call.
// Sky and cars are rebuilt each frame. A first pass renders the scene from
// the sun into a shadow map, which the main pass samples.
// Needs a programmable GPU3D backend with depth. Links with the default rule.
// With GPU compute the nitro flame is a particle system (shaders/racer3d/
// nitro.comp.mdsl); without it, two plain blue exhaust boxes are drawn.
#include "libc/libc.h"
#include "gfx2d.h"
#include "gpu3d_popup.h"
#include "lib_fnt.h"
#include "dash3d_shaders.h"
#include "racer3d_shaders.h"
#include "wm_protocol.h"
#include "../include/moduos/kernel/events/events.h"
#include "lib_gfx2d.c"
#include "lib_fnt.c"
#include "reg_ipc.h"
#include "reg.h"
#include "lib_cfg.c"
#include "racer3d_audio.h"

#define FONT_PRIMARY  "/ModuOS/shared/assets/fonts/Terminus.fnt"
#define FONT_FALLBACK "/ModuOS/shared/assets/fonts/Unicode.fnt"
#define GPU_CAP_3D    (1u << 7)

#define WIN_W         640u
#define WIN_H         400u
#define MAX_VERTS     32768u      /* rebuilt each frame: sky, lamps, cars */
#define MAX_STATIC    420000u     /* road, rails and plants, built once */
#define CHUNK_SEGS    8
#define CHUNKS        ((SAMPLES + CHUNK_SEGS - 1) / CHUNK_SEGS)
#define DRAW_DIST     230.0f
#define TREE_LOD_DIST 110.0f      /* further chunks draw the simple trees */
#define GRASS_DIST    75.0f       /* grass and flowers only this close */
#define SHADOW_DIM    1024u       /* racer3d.frag.mdsl filters for this size */
#define SHADOW_HALF   55.0f       /* world units from the map's centre to its edge */
#define SHADOW_DEPTH  200.0f
#define CLOUD_DIM     256u        /* cloud noise texture, pixels square */
#define SCENE_CB      (92u * sizeof(float))   /* camera, sun, 8 cars, 8 colours */
#define HUD_MARGIN    8
#define HUD_PAD       6
#define HUD_MAX_RACE  "LAP 3/3   POS 8/8   TIME 00:00.00   BEST 00:00.00   PAUSED"
#define HUD_MAX_END   "FINISHED  PLACE 8/8  BEST LAP 00:00.00  - CLICK: AGAIN  RIGHT: MENU"
#define DIAL          152         /* speedometer panel, pixels square */
#define DIAL_C        (DIAL / 2)
#define DIAL_R        74.0f
#define DIAL_MAX_KMH  320         /* nitro tops out at 312 */
#define DIAL_STEPS    128         /* needle positions over the 270 degree sweep */
#define NITRO_W       220
#define NITRO_SEGS    20

/* ARGB; the HUD is alpha blended over the scene */
#define COL_PANEL     0xB0101018u
#define COL_WHITE     0xFFFFFFFFu
#define COL_GREY      0xFF9098A8u
#define COL_RED       0xFFF03838u
#define COL_AMBER     0xFFFFB020u
#define COL_CYAN      0xFF30D8F0u
#define COL_BLUE      0xFF3888FFu
#define COL_OFF       0xFF383C4Cu

#define PI_F          3.14159265f
#define CAM_BACK      9.0f
#define CAM_UP        3.6f
#define CAM_PITCH     0.22f
#define Z_NEAR        0.5f
#define Z_FAR         300.0f

#define ROAD_HALF     7.0f
#define WALL_X        2.0f      /* barriers, in road half-widths */
#define SAMPLES       356
#define SUB           64
#define LAPS          3
#define AI_COUNT      7
#define TICK_HZ       60
#define DT            (1.0f / TICK_HZ)
#define MAX_SPEED     60.0f
#define CAR_HIT       0.30f     /* car width in road half-widths */
#define CAR_LEN       4.0f
_Static_assert(AI_COUNT + 1 == 8, "racer3d.frag.mdsl takes exactly 8 cars");

/* added to a vertex's red to tell the fragment shader what it is */
#define TAG_GRASS     8.0f
#define TAG_ROAD      10.0f
#define TAG_WATER     12.05f
#define NITRO_PARTS   1024u     /* matches nitro.comp.mdsl: 512 per exhaust */
#define NITRO_VERTS   (NITRO_PARTS * 6u)
#define NITRO_CB      (20u * sizeof(float))
#define TERRAIN_EDGE  (WALL_X * ROAD_HALF + 14.0f)
#define TERRAIN_REACH 126.0f
#define TERRAIN_STEPS 16
#define LAKE_COUNT    2

/* the nitro entries come last: without compute they are left out of a submit */
enum { BO_COLOR, BO_DEPTH, BO_VERTS, BO_CONSTS, BO_HUD, BO_HUD_VERTS,
       BO_STATIC, BO_SHADOW, BO_SHADOW_Z, BO_CLOUDS, BO_SURFACE, BO_SCENE, BO_BASE,
       BO_NITRO_VERTS = BO_BASE, BO_NITRO_CONSTS, BO_COUNT };
enum { SH_VS, SH_FS, SH_HUD_VS, SH_HUD_FS,
       SH_SHADOW_VS, SH_SHADOW_FS, SH_FXAA, SH_BASE,
       SH_NITRO_CS = SH_BASE, SH_NITRO_FS, SH_COUNT };

typedef struct { float p[3]; float n[3]; float c[3]; } vtx_t;
#define VTX_STRIDE   ((uint32_t)sizeof(vtx_t))
#define HUD_STRIDE   (4u * sizeof(float))

static gfx2d_t  gfx;
static uint32_t bos[BO_COUNT];
static uint32_t shaders[SH_COUNT];
static float   *hud_vbuf;
static uint32_t stream[1024];
static uint32_t stream_len;
static int      use_compute;
static float   *nitro_consts;
static vtx_t   *vbuf;
static uint32_t nverts, vmax = MAX_VERTS;
static uint32_t sky_verts, caster_start;    /* layout of this frame's buffer */

/* A batch of the static buffer: flat ground (only receives shadows) and the
 * things standing on it (also cast them). */
enum { R_GROUND, R_CAST, R_TREES, R_FAR, R_DETAIL, R_COUNT };
typedef struct {
    uint32_t first[R_COUNT], count[R_COUNT];
    float    x, z, radius;
} chunk_t;
static chunk_t chunks[CHUNKS];

static fnt_font_t *font;
static uint32_t   *hud_px;
static uint32_t    hud_w, hud_h, hud_pitch;   /* the HUD texture atlas */
static uint32_t    hud_tex_w, hud_tex_h;
static int         f3_down;
static int         f4_down;
static uint32_t    fps_value;

/* ── math ─────────────────────────────────────────────────────────────── */
static uint32_t fbits(float f) {
    union { float f; uint32_t u; } x;
    x.f = f;
    return x.u;
}
static void emit(uint32_t w) { stream[stream_len++] = w; }

static float absf(float v) { return v < 0 ? -v : v; }
static float clampf(float v, float a, float b) { return v < a ? a : (v > b ? b : v); }

/* no libm: take the SSE instruction directly */
static float sqrtf_(float v) {
    float r;
    __asm__("sqrtss %1, %0" : "=x"(r) : "x"(v));
    return r;
}

/* only used for the fixed camera angles, all below 1 radian */
static float sinf_(float x) {
    /* bring any angle into -pi/2..pi/2, where the series is accurate */
    while (x >  PI_F) x -= 2.0f * PI_F;
    while (x < -PI_F) x += 2.0f * PI_F;
    if (x >  0.5f * PI_F) x =  PI_F - x;
    if (x < -0.5f * PI_F) x = -PI_F - x;
    float x2 = x * x;
    return x * (1.0f - x2 * (1.0f / 6.0f - x2 * (1.0f / 120.0f -
                x2 * (1.0f / 5040.0f - x2 * (1.0f / 362880.0f)))));
}
static float cosf_(float x) { return sinf_(x + 0.5f * PI_F); }

/* ── track ────────────────────────────────────────────────────────────── */
typedef struct {
    float x, y, z;
    float fx, fz;       /* unit heading; right is (fz, -fx) */
    float curv;         /* radians per unit, positive turns right */
} sample_t;

static sample_t trk[SAMPLES];
static float    seg_len, track_len;

/* Each map is a closed loop of x, height, z points. The first stretch must be
 * straight (the grid and gantry stand on it), stretches must stay more than
 * two barrier widths apart, and no bend may be tighter than the barriers. */
static const float pts_valley[][3] = {
    {   0,  0,    0 }, {   0,  0,  150 }, {  30,  4,  260 }, { 130, 10,  300 },
    { 230,  6,  260 }, { 220,  0,  170 }, { 150,  0,  130 }, { 180,  3,   50 },
    { 300,  8,   20 }, { 320,  4, -100 }, { 220,  0, -170 }, {  80,  0, -150 },
    {  10,  0,  -90 }
};
static const float pts_dunes[][3] = {
    {   0,  0,    0 }, {   0,  0,  150 }, {  40,  0,  250 }, { 140,  0,  270 },
    { 210,  2,  200 }, { 290,  4,  225 }, { 370,  2,  170 }, { 370,  0,   50 },
    { 290,  0,  -30 }, { 280,  3, -130 }, { 180,  5, -180 }, {  60,  1, -150 },
    {  10,  0,  -80 }
};
static const float pts_frost[][3] = {
    {   0,  0,    0 }, {   0,  0,  140 }, { -30,  5,  230 }, {  30, 12,  300 },
    { 120, 16,  270 }, { 130, 12,  190 }, { 190,  8,  160 }, { 260, 14,  220 },
    { 340, 10,  160 }, { 290,  6,   70 }, { 340,  4,  -20 }, { 270,  2, -100 },
    { 160,  4,  -70 }, {  90,  2, -140 }, {  15,  0,  -100 }
};
static const float pts_speedway[][3] = {
    {   0,  0,    0 }, {   0,  0,  140 }, {   0,  0,  250 }, {  50,  0,  330 },
    { 140,  0,  345 }, { 210,  0,  280 }, { 225,  0,  150 }, { 225,  0,    0 },
    { 190,  0, -110 }, { 110,  0, -150 }, {  30,  0, -120 }
};
typedef struct {
    const char *name;
    const float (*pts)[3];
    int   count;
    float ground[3];        /* red must stay below 1.5: it shares a tag */
    int   trees;            /* out of 100, how many places get one */
    int   pines;            /* out of 100 trees, how many are pines */
    int   grass, flowers;   /* tufts and flowers per road segment */
    int   bushes, rocks;    /* out of 100, per side of a segment */
} map_t;
#define PTS(a) a, (int)(sizeof(a) / sizeof(a[0]))
#define MAP_COUNT 4
#define MAX_PTS   24
static const map_t maps[MAP_COUNT] = {
    { "GREEN VALLEY", PTS(pts_valley),   { 0.23f, 0.39f, 0.13f }, 100, 60, 14, 4, 45, 12 },
    { "SUNSET DUNES", PTS(pts_dunes),    { 0.56f, 0.42f, 0.20f },  18,  0,  4, 1, 16, 35 },
    { "FROST PEAKS",  PTS(pts_frost),    { 0.62f, 0.66f, 0.74f },  85, 100, 3, 0, 14, 30 },
    { "SPEEDWAY",     PTS(pts_speedway), { 0.20f, 0.34f, 0.12f },  45, 25, 10, 3, 28,  6 },
};
static int map_sel, map_loaded = -1;
#define CTRL_N (maps[map_sel].count)

/* closed Catmull-Rom spline; u runs over [0, CTRL_N) */
static void spline(float u, float out[3]) {
    int i = (int)u;
    float t = u - (float)i, t2 = t * t, t3 = t2 * t;
    const float (*ctrl)[3] = maps[map_sel].pts;
    const float *a = ctrl[(i + CTRL_N - 1) % CTRL_N], *b = ctrl[i % CTRL_N];
    const float *c = ctrl[(i + 1) % CTRL_N],          *d = ctrl[(i + 2) % CTRL_N];
    for (int k = 0; k < 3; k++)
        out[k] = 0.5f * (2 * b[k] + (c[k] - a[k]) * t +
                         (2 * a[k] - 5 * b[k] + 4 * c[k] - d[k]) * t2 +
                         (3 * b[k] - a[k] - 3 * c[k] + d[k]) * t3);
}

static void build_track(void) {
    static float len[MAX_PTS * SUB + 1];
    float prev[3], p[3];

    spline(0, prev);
    len[0] = 0;
    for (int i = 1; i <= CTRL_N * SUB; i++) {
        spline((float)i / SUB, p);
        float dx = p[0] - prev[0], dz = p[2] - prev[2];
        len[i] = len[i - 1] + sqrtf_(dx * dx + dz * dz);
        memcpy(prev, p, sizeof(p));
    }
    track_len = len[CTRL_N * SUB];
    seg_len = track_len / SAMPLES;

    /* resample at equal spacing */
    int j = 0;
    for (int i = 0; i < SAMPLES; i++) {
        float s = seg_len * i;
        while (j < CTRL_N * SUB - 1 && len[j + 1] < s) j++;
        float t = (s - len[j]) / (len[j + 1] - len[j]);
        spline((j + t) / SUB, p);
        trk[i].x = p[0]; trk[i].y = p[1]; trk[i].z = p[2];
    }
    for (int i = 0; i < SAMPLES; i++) {
        const sample_t *a = &trk[(i + SAMPLES - 1) % SAMPLES], *b = &trk[(i + 1) % SAMPLES];
        float dx = b->x - a->x, dz = b->z - a->z, l = sqrtf_(dx * dx + dz * dz);
        trk[i].fx = dx / l;
        trk[i].fz = dz / l;
    }
    for (int i = 0; i < SAMPLES; i++) {
        const sample_t *n = &trk[(i + 1) % SAMPLES];
        trk[i].curv = (n->fx * trk[i].fz - n->fz * trk[i].fx) / seg_len;
    }
}

static float wrap_len(float v) {
    while (v >= track_len) v -= track_len;
    while (v < 0) v += track_len;
    return v;
}
static int seg_at(float s) { return (int)(wrap_len(s) / seg_len) % SAMPLES; }

/* signed gap from b to a along the circuit, ignoring laps */
static float track_gap(float a, float b) {
    float d = wrap_len(a - b);
    return d > track_len * 0.5f ? d - track_len : d;
}

/* interpolated centre line at distance s */
static sample_t track_at(float s) {
    s = wrap_len(s);
    int i = seg_at(s);
    float t = s / seg_len - (float)(int)(s / seg_len);
    const sample_t *a = &trk[i], *b = &trk[(i + 1) % SAMPLES];
    sample_t r;
    r.x = a->x + (b->x - a->x) * t;
    r.y = a->y + (b->y - a->y) * t;
    r.z = a->z + (b->z - a->z) * t;
    float fx = a->fx + (b->fx - a->fx) * t, fz = a->fz + (b->fz - a->fz) * t;
    float l = sqrtf_(fx * fx + fz * fz);
    r.fx = fx / l;
    r.fz = fz / l;
    r.curv = a->curv;
    return r;
}

/* ── race logic ───────────────────────────────────────────────────────── */
typedef struct {
    float dist, x, lane, speed, pace;
    float skill;            /* 0..1: later braking, sharper moves */
    float nitro;
    int   boosting;
    float col[3];
    int   finished;
} car_t;

static car_t ai[AI_COUNT];
static float p_dist, p_x, p_speed, nitro;
static int   countdown, race_ticks, lap_ticks, best_lap;
static int   cur_lap, finish_count, p_place, p_finished, paused, boosting, braking;
static float wheel;             /* steering position, -1..1 */
static float p_vx;              /* sideways speed, road half-widths per second */
static float body_roll, body_pitch;
static float cam_x;             /* camera's lateral position, trails the car */
static int   rumble;            /* on the grass or against a barrier */
static int   scraping, hits;    /* for the sound: barrier contact, car bumps */
static float squeal;            /* 0..1, tyres sliding */
static float flame_power, flame_flash;  /* nitro flame strength, ignition flare */

/* free roam: a walled town, a grid of blocks with streets between them */
#define ROAM_NX     7
#define ROAM_NZ     6
#define ROAM_CELL   60.0f
#define ROAM_X0     (-0.5f * ROAM_NX * ROAM_CELL)
#define ROAM_Z0     (-0.5f * ROAM_NZ * ROAM_CELL)
#define ROAM_ROAD   7.0f        /* half a street, on each side of a block edge */
#define MAX_SOLIDS  320
_Static_assert(ROAM_NX * ROAM_NZ <= CHUNKS, "free roam draws one chunk per block");
typedef struct { float x, z, hx, hz; } solid_t;
static solid_t solids[MAX_SOLIDS];
static int     nsolids, roam;
static float   roam_x, roam_z, roam_fx, roam_fz;    /* the car */
static float   cam_fx, cam_fz;                      /* camera heading, trails it */
static float   roam_wheel_distance;

/* looking around with the right button held */
static float   cam_yaw, cam_lift;       /* radians: turned right, tipped down */
static int     cam_drag, drag_x, drag_y, drag_dist;

/* front end: title, then the colour picker, then the race */
enum { SCR_MENU, SCR_SELECT, SCR_RACE, SCR_SET };

/* settings: one number each, saved between runs */
enum { O_MASTER, O_ENGINE, O_FX, O_SOUND,
       O_AA, O_SHADOW, O_BOUNCE, O_REFLECT, O_DETAIL, O_DIST, O_FPS,
       O_MOTION_BLUR, O_COUNT };
static int opt[O_COUNT] = { 10, 10, 10, 1,  2, 1, 1, 1, 1, 1, 0, 0 };
static const int opt_max[O_COUNT] = { 10, 10, 10, 1,  2, 1, 1, 1, 1, 1, 1, 1 };
static const char *opt_name[O_COUNT] = {
    "Master volume", "Engine volume", "Effects volume", "Sound",
    "Anti-aliasing", "Shadows", "Bounce light", "Car reflections",
    "Detail", "View distance", "FPS counter", "Motion blur" };
#define BINDS 5
static const int bind_def[BINDS] = { 'w', 's', 'a', 'd', ' ' };
static int bind[BINDS] = { 'w', 's', 'a', 'd', ' ' };
static const char *bind_name[BINDS] = { "Accelerate", "Brake", "Steer left", "Steer right", "Nitro" };
static int tab, row = -1, binding;      /* row -1 is the tab bar */
static const int tab_first[2] = { O_MASTER, O_AA }, tab_rows[3] = { 4, 8, BINDS + 1 };
#define SETTINGS_ROW_Y    84
#define SETTINGS_ROW_STEP 23
#define CFG_KEY  "Software/Racer3D"     /* registry: "options" and "controls" */
#define COLOURS (AI_COUNT + 1)      /* the AI take the ones you leave */
static const float paints[COLOURS][3] = {
    {0.95f, 0.10f, 0.10f},
    {0.18f, 0.42f, 1.00f}, {1.00f, 0.76f, 0.10f}, {0.18f, 0.75f, 0.35f}, {0.70f, 0.33f, 0.88f},
    {1.00f, 0.48f, 0.10f}, {0.12f, 0.80f, 0.80f}, {0.90f, 0.90f, 0.90f}
};
static const char *paint_names[COLOURS] = {
    "ROSSO RED", "ELECTRIC BLUE", "SUNBURST YELLOW", "APEX GREEN",
    "NIGHT VIOLET", "LAVA ORANGE", "ARCTIC CYAN", "GHOST WHITE"
};
static int   screen = SCR_MENU, menu_item, paint_sel, menu_dirty = 1;
/* what the pointer is over on the race setup and settings screens */
enum { HOT_NONE, HOT_MAP_PREV, HOT_MAP_NEXT, HOT_BACK, HOT_RACE, HOT_PAINT };
static int   hot, pointing, want_pointing;
static float spin, orbit;           /* preview car and title camera angles */

static void reset_race(void) {
    for (int i = 0; i < AI_COUNT; i++) {
        car_t *c = &ai[i];
        c->dist = 8.0f + i * 7.0f;
        if (screen == SCR_MENU || screen == SCR_SET) c->dist += 80.0f;  /* clear of the gantry */
        c->lane = c->x = (i & 1) ? 0.45f : -0.45f;
        c->speed = 0;
        c->pace = 0.88f + 0.018f * i;
        c->skill = (float)i / (AI_COUNT - 1);
        c->nitro = 1.0f;
        c->boosting = 0;
        memcpy(c->col, paints[i < paint_sel ? i : i + 1], sizeof(c->col));
        c->finished = 0;
    }
    p_dist = 0; p_x = 0; p_speed = 0; nitro = 1.0f;
    countdown = 3 * TICK_HZ;
    race_ticks = lap_ticks = best_lap = 0;
    cur_lap = 1; finish_count = 0; p_finished = 0; p_place = AI_COUNT + 1;
    paused = 0; boosting = 0; braking = 0;
    wheel = 0; p_vx = 0; body_roll = body_pitch = 0; cam_x = 0; rumble = 0;
    scraping = 0; squeal = 0; flame_power = flame_flash = 0;
    if (roam) {
        countdown = 0;
        roam_x = ROAM_X0 + 3 * ROAM_CELL + 3.0f; roam_z = -25.0f;   /* on a street */
        roam_fx = cam_fx = 0; roam_fz = cam_fz = 1;
    }
}

/* The fastest a car can go here and still slow down in time for the bends
 * ahead. Skilled drivers carry more speed through them. */
static float ai_bend_speed(const car_t *c) {
    float best = MAX_SPEED * 2.0f, grip = 1.5f + 0.5f * c->skill;
    for (float d = 0.0f; d <= 70.0f; d += 5.0f) {
        float k = absf(trk[seg_at(c->dist + d)].curv);
        if (k < 0.005f) continue;
        float corner = clampf(grip / k, MAX_SPEED * 0.6f, MAX_SPEED * 2.0f);
        float here = sqrtf_(corner * corner + 2.0f * MAX_SPEED * 0.6f * d);
        if (here < best) best = here;
    }
    return best;
}

/* Racing line: swing wide before a bend, then cut to the inside of it. */
static float ai_line(const car_t *c) {
    float near = trk[seg_at(c->dist + 10.0f)].curv;
    float far  = trk[seg_at(c->dist + 45.0f)].curv;
    if (absf(near) > 0.012f) return near > 0 ? 0.6f : -0.6f;
    if (absf(far)  > 0.012f) return far  > 0 ? -0.55f : 0.55f;
    return c->lane;
}

/* Is there room at lateral position x? Looks further ahead the faster car i
 * is closing on whoever is there. */
static int ai_clear(int i, float x) {
    const car_t *c = &ai[i];
    for (int j = 0; j <= AI_COUNT; j++) {
        if (j == i) continue;
        if (j == AI_COUNT && screen != SCR_RACE) continue;
        float d  = track_gap(j == AI_COUNT ? p_dist : ai[j].dist, c->dist);
        float ox = j == AI_COUNT ? p_x : ai[j].x;
        float closing = c->speed - (j == AI_COUNT ? p_speed : ai[j].speed);
        float reach = CAR_LEN * 2.0f + (closing > 0 ? closing * 0.9f : 0.0f);
        if (d > -CAR_LEN && d < reach && absf(ox - x) < CAR_HIT + 0.08f) return 0;
    }
    return 1;
}

static void step_ai(void) {
    for (int i = 0; i < AI_COUNT; i++) {
        car_t *c = &ai[i];
        float top  = MAX_SPEED * c->pace;
        float safe = ai_bend_speed(c);

        /* nitro on the straights, saved for when there is room to use it */
        if (c->boosting) c->boosting = c->nitro > 0.0f && safe > top * 1.1f;
        else             c->boosting = c->nitro > 0.6f - 0.3f * c->skill && safe > top * 1.4f &&
                                       c->speed > MAX_SPEED * 0.5f && !c->finished;
        c->nitro = clampf(c->nitro + (c->boosting ? -0.45f : 0.07f) * DT, 0.0f, 1.0f);
        if (c->boosting) top *= 1.2f;

        /* gentle catch-up, so the race stays close */
        float lead = c->dist - p_dist;
        if (screen == SCR_RACE) {
            if (lead > 100.0f)      top *= 0.95f;
            else if (lead < -80.0f) top *= 1.06f;
        }
        float target = top < safe ? top : safe;

        /* where to drive: the racing line, or the nearest gap beside it */
        float want = ai_line(c);

        /* better drivers move over to block a player closing from behind */
        float behind = track_gap(c->dist, p_dist);
        if (screen == SCR_RACE && c->skill > 0.5f && p_speed > c->speed &&
            behind > CAR_LEN * 2.5f && behind < 22.0f)
            want += clampf(p_x - want, -0.35f, 0.35f);
        want = clampf(want, -0.85f, 0.85f);

        if (!ai_clear(i, want)) {
            float pick = want, cost = 100.0f;
            for (float x = -0.85f; x <= 0.86f; x += 0.17f) {
                float price = absf(x - want) + absf(x - c->x);
                if (price < cost && ai_clear(i, x)) { pick = x; cost = price; }
            }
            want = pick;
        }
        float move = (0.8f + 0.5f * c->skill) * DT;
        float nx = clampf(c->x + clampf(want - c->x, -move, move), -0.85f, 0.85f);

        /* do not steer into a car alongside, or drive into one ahead */
        for (int j = 0; j <= AI_COUNT; j++) {
            if (j == i) continue;
            if (j == AI_COUNT && screen != SCR_RACE) continue;
            float d  = track_gap(j == AI_COUNT ? p_dist : ai[j].dist, c->dist);
            float ox = j == AI_COUNT ? p_x : ai[j].x;
            float os = j == AI_COUNT ? p_speed : ai[j].speed;
            if (absf(d) < CAR_LEN && absf(ox - nx) < CAR_HIT &&
                absf(ox - nx) < absf(ox - c->x))
                nx = c->x;
            if (d > 0 && d < CAR_LEN * 1.6f && absf(ox - c->x) < CAR_HIT && os * 0.97f < target)
                target = os * 0.97f;
        }
        c->x = nx;

        if (c->speed < target) {
            float accel = MAX_SPEED / (c->boosting ? 2.4f : 4.2f - 0.6f * c->skill);
            c->speed += accel * DT;
        } else {
            c->speed -= MAX_SPEED * 0.8f * DT;
            if (c->speed < target) c->speed = target;
        }

        c->dist += c->speed * DT;
        if (!c->finished && c->dist >= track_len * LAPS) {
            c->finished = 1;
            finish_count++;
        }
    }
}

static void step_player(int gas, int brake, int left, int right, int boost) {
    float pct = p_speed / MAX_SPEED;
    float pull = clampf(trk[seg_at(p_dist)].curv * 60.0f, -1.3f, 1.3f);

    if (p_finished) { gas = left = right = boost = 0; brake = p_speed > MAX_SPEED * 0.3f; }

    int grass = absf(p_x) > 1.1f;
    float old_speed = p_speed;

    /* the wheel takes a moment to turn, and the tyres a moment to bite: the
     * car has weight. Grass gives much less grip. */
    wheel += clampf((float)(right - left) - wheel, -6.0f * DT, 6.0f * DT);
    float speed_f = pct > 1.0f ? 1.0f : pct;
    float want_vx = 1.6f * speed_f * (wheel - pct * pull);
    float grip = (grass ? 3.0f : 8.0f) * DT;
    p_vx += clampf(want_vx - p_vx, -grip, grip);
    p_x += p_vx * DT;

    int was_boosting = boosting;
    boosting = boost && gas && nitro > 0.0f;
    if (boosting && !was_boosting) flame_flash = 1.0f;
    flame_power += ((boosting ? 1.0f : 0.0f) - flame_power) * (boosting ? 0.25f : 0.16f);
    flame_flash *= 0.90f;
    if (boosting) nitro -= 0.45f * DT;
    else          nitro += 0.07f * DT;
    nitro = clampf(nitro, 0.0f, 1.0f);

    /* hard pull from a standstill, tapering off as air drag builds up */
    float top = boosting ? MAX_SPEED * 1.3f : MAX_SPEED;
    float load = p_speed / top;
    braking = brake;
    if (brake)
        p_speed -= MAX_SPEED * 1.1f * DT;
    else if (gas && p_speed < top)
        p_speed += MAX_SPEED / (boosting ? 1.8f : 3.2f) * (1.0f - 0.85f * load * load) * DT;
    else                                    /* rolling resistance plus drag */
        p_speed -= MAX_SPEED * (0.04f + 0.14f * pct * pct) * DT;

    /* sliding tyres scrub off speed */
    p_speed -= absf(want_vx - p_vx) * 2.0f * DT;
    if (grass && p_speed > MAX_SPEED * 0.25f) p_speed -= MAX_SPEED * 0.6f * DT;
    rumble = grass && p_speed > 3.0f;
    squeal = grass ? 0.0f : clampf((absf(p_vx) - 1.0f) * 1.4f + absf(want_vx - p_vx) * 1.5f,
                                   0.0f, 1.0f) * clampf(pct * 2.0f - 0.4f, 0.0f, 1.0f);
    scraping = 0;

    /* barrier: scrape and lose speed */
    if (absf(p_x) > WALL_X - CAR_HIT * 0.5f) {
        p_x = clampf(p_x, -(WALL_X - CAR_HIT * 0.5f), WALL_X - CAR_HIT * 0.5f);
        p_speed -= MAX_SPEED * 0.5f * DT;
        p_vx = 0;
        rumble = p_speed > 3.0f;
        scraping = rumble;
    }
    p_speed = clampf(p_speed, 0.0f, MAX_SPEED * 1.3f);
    p_dist += p_speed * DT;

    /* body leans out of turns, dips under braking and squats under power */
    float roll  = clampf((wheel * 0.5f + pull * 0.5f) * speed_f * 0.07f, -0.08f, 0.08f);
    float pitch = clampf((p_speed - old_speed) / DT * 0.0009f, -0.045f, 0.03f);
    body_roll  += (roll - body_roll) * 0.12f;
    body_pitch += (pitch - body_pitch) * 0.12f;
    cam_x += (p_x - cam_x) * 0.12f;

    for (int i = 0; i < AI_COUNT; i++) {
        car_t *c = &ai[i];
        if (absf(c->x - p_x) >= CAR_HIT) continue;
        float d = track_gap(c->dist, p_dist);
        if (d >= 0 && d < CAR_LEN && p_speed > c->speed) {
            p_speed = c->speed * 0.7f;
            p_dist -= CAR_LEN - d;
            hits++;
        } else if (d < 0 && d > -CAR_LEN && c->speed > p_speed) {
            c->speed = p_speed * 0.85f;
            hits++;
        }
    }
}

/* is there something solid within r of (x, z)? */
static int blocked(float x, float z, float r) {
    if (absf(x) > -ROAM_X0 - r || absf(z) > -ROAM_Z0 - r) return 1;
    for (int i = 0; i < nsolids; i++)
        if (absf(x - solids[i].x) < solids[i].hx + r &&
            absf(z - solids[i].z) < solids[i].hz + r) return 1;
    return 0;
}

static int on_street(float x, float z) {
    float u = x - ROAM_X0, v = z - ROAM_Z0;
    u -= ROAM_CELL * (float)(int)(u / ROAM_CELL);
    v -= ROAM_CELL * (float)(int)(v / ROAM_CELL);
    return u < ROAM_ROAD || u > ROAM_CELL - ROAM_ROAD ||
           v < ROAM_ROAD || v > ROAM_CELL - ROAM_ROAD;
}

/* driving in the open: a position and a heading instead of a track */
static void roam_step(int gas, int brake, int left, int right, int boost) {
    float old_speed = p_speed, pct = clampf(absf(p_speed) / MAX_SPEED, 0.0f, 1.0f);
    int grass = !on_street(roam_x, roam_z);

    wheel += clampf((float)(right - left) - wheel, -6.0f * DT, 6.0f * DT);

    int was_boosting = boosting;
    boosting = boost && gas && nitro > 0.0f;
    if (boosting && !was_boosting) flame_flash = 1.0f;
    flame_power += ((boosting ? 1.0f : 0.0f) - flame_power) * (boosting ? 0.25f : 0.16f);
    flame_flash *= 0.90f;
    nitro = clampf(nitro + (boosting ? -0.45f : 0.07f) * DT, 0.0f, 1.0f);

    float top = boosting ? MAX_SPEED * 1.3f : MAX_SPEED;
    braking = brake && p_speed > 0.5f;
    if (brake) {                /* brake, then reverse */
        p_speed -= MAX_SPEED * (p_speed > 0.5f ? 1.1f : 0.25f) * DT;
        if (p_speed < -MAX_SPEED * 0.25f) p_speed = -MAX_SPEED * 0.25f;
    } else if (gas && p_speed < top) {
        float load = p_speed > 0 ? p_speed / top : 0;
        p_speed += MAX_SPEED / (boosting ? 1.8f : 3.2f) * (1.0f - 0.85f * load * load) * DT;
    } else {                    /* coast to a stop, forwards or backwards */
        float drag = MAX_SPEED * (0.06f + 0.14f * pct * pct) * DT;
        p_speed -= clampf(p_speed, -drag, drag);
    }
    if (grass && p_speed > MAX_SPEED * 0.45f) p_speed -= MAX_SPEED * 0.4f * DT;
    rumble = grass && absf(p_speed) > 3.0f;

    /* turns with the road speed, less sharply when fast; mirrored in reverse */
    float turn = wheel * clampf(p_speed / 12.0f, -1.0f, 1.0f) * (2.0f - 1.1f * pct) * DT;
    float cs = cosf_(turn), sn = sinf_(turn);
    float fx = roam_fx * cs + roam_fz * sn, fz = roam_fz * cs - roam_fx * sn;
    float l = sqrtf_(fx * fx + fz * fz);
    roam_fx = fx / l;
    roam_fz = fz / l;
    squeal = grass ? 0.0f : clampf((absf(wheel) - 0.7f) * 2.0f, 0.0f, 1.0f) *
                            clampf(pct * 3.0f - 1.5f, 0.0f, 1.0f);

    /* slide along whatever is hit */
    float old_x = roam_x, old_z = roam_z;
    float nx = roam_x + roam_fx * p_speed * DT, nz = roam_z + roam_fz * p_speed * DT;
    int hit_x = blocked(nx, roam_z, 1.6f);
    if (!hit_x) roam_x = nx;
    int hit_z = blocked(roam_x, nz, 1.6f);
    if (!hit_z) roam_z = nz;
    scraping = 0;
    if (hit_x || hit_z) {
        if (absf(p_speed) > 15.0f) hits++;
        p_speed -= p_speed * 2.5f * DT;
        scraping = absf(p_speed) > 3.0f;
    }
    roam_wheel_distance += (roam_x - old_x) * roam_fx +
                           (roam_z - old_z) * roam_fz;

    float speed_f = p_speed > 0 ? pct : 0;
    body_roll  += (clampf(wheel * speed_f * 0.09f, -0.08f, 0.08f) - body_roll) * 0.12f;
    body_pitch += (clampf((p_speed - old_speed) / DT * 0.0009f, -0.045f, 0.03f) - body_pitch) * 0.12f;

    cam_fx += (roam_fx - cam_fx) * 0.09f;
    cam_fz += (roam_fz - cam_fz) * 0.09f;
    l = sqrtf_(cam_fx * cam_fx + cam_fz * cam_fz);
    if (l > 0.1f) { cam_fx /= l; cam_fz /= l; }
    else          { cam_fx = roam_fx; cam_fz = roam_fz; }
}

static sample_t roam_frame(void) {
    sample_t o = { roam_x, 0, roam_z, roam_fx, roam_fz, 0 };
    return o;
}

static void step(int gas, int brake, int left, int right, int boost) {
    if (paused) return;
    if (countdown > 0) { countdown--; return; }
    if (roam) { roam_step(gas, brake, left, right, boost); return; }

    step_ai();
    step_player(gas, brake, left, right, boost);
    race_ticks++;
    if (p_finished) return;

    lap_ticks++;
    if (p_dist >= track_len * cur_lap) {
        if (!best_lap || lap_ticks < best_lap) best_lap = lap_ticks;
        lap_ticks = 0;
        if (cur_lap == LAPS) {
            p_finished = 1;
            p_place = ++finish_count;
            return;
        }
        cur_lap++;
    }

    p_place = 1;
    for (int i = 0; i < AI_COUNT; i++)
        if (ai[i].finished || ai[i].dist > p_dist) p_place++;
}

/* ── geometry ─────────────────────────────────────────────────────────── */
static float view_x, view_z, view_fx, view_fz;   /* camera origin and heading */
static float view_y;                             /* camera height */
static float view_pitch = CAM_PITCH;             /* camera tilt, downwards */
static float sky_wind;                           /* cloud drift, 0..1, wraps */
static float car_shade[AI_COUNT + 1][4];         /* x, z, heading of each car */
static float car_tint[AI_COUNT + 1][4];          /* and its paint */

/* world space in; the vertex shader does the camera */
static void vert(const float p[3], const float n[3], const float c[3]) {
    if (nverts >= vmax) return;
    vtx_t *v = &vbuf[nverts++];
    v->p[0] = p[0];
    v->p[1] = p[1];
    v->p[2] = p[2];
    v->n[0] = n[0]; v->n[1] = n[1]; v->n[2] = n[2];
    v->c[0] = c[0]; v->c[1] = c[1]; v->c[2] = c[2];
}

static void face(const float a[3], const float b[3], const float c[3], const float d[3],
                 const float n[3], const float col[3]) {
    vert(a, n, col); vert(b, n, col); vert(c, n, col);
    vert(a, n, col); vert(c, n, col); vert(d, n, col);
}

/* point on the road: lateral offset in world units, lifted by h */
static void road_point(const sample_t *s, float lat, float h, float out[3]) {
    out[0] = s->x + s->fz * lat;
    out[1] = s->y + h;
    out[2] = s->z - s->fx * lat;
}

/* flat strip from sample a to b between two lateral offsets */
static void strip(const sample_t *a, const sample_t *b, float l0, float l1, float h,
                  float r, float g, float bl) {
    const float col[3] = { TAG_ROAD + r, g, bl }, up[3] = { 0, 1, 0 };
    float p0[3], p1[3], p2[3], p3[3];
    road_point(a, l0, h, p0); road_point(a, l1, h, p1);
    road_point(b, l1, h, p2); road_point(b, l0, h, p3);
    face(p0, p1, p2, p3, up, col);
}

/* A strip of grass from l0 to l1. The length of its normal is the ambient
 * occlusion at each edge (1 = open sky). */
static void grass_strip(const sample_t *a, const sample_t *b, float l0, float l1,
                        float ao0, float ao1) {
    const float *g = maps[map_sel].ground;
    const float col[3] = { TAG_GRASS + g[0], g[1], g[2] };
    const float n0[3] = { 0, ao0, 0 }, n1[3] = { 0, ao1, 0 };
    float p0[3], p1[3], p2[3], p3[3];
    road_point(a, l0, -0.05f, p0); road_point(a, l1, -0.05f, p1);
    road_point(b, l1, -0.05f, p2); road_point(b, l0, -0.05f, p3);
    vert(p0, n0, col); vert(p1, n1, col); vert(p2, n1, col);
    vert(p0, n0, col); vert(p2, n1, col); vert(p3, n0, col);
}

/* upright strip from sample a to b */
static void wall(const sample_t *a, const sample_t *b, float lat, float h0, float h1,
                 float r, float g, float bl) {
    const float col[3] = { r, g, bl };
    float side = lat > 0 ? -1.0f : 1.0f;
    const float n[3] = { a->fz * side, 0, -a->fx * side };
    float p0[3], p1[3], p2[3], p3[3];
    road_point(a, lat, h0, p0); road_point(b, lat, h0, p1);
    road_point(b, lat, h1, p2); road_point(a, lat, h1, p3);
    /* lower edge a little darker */
    const float low[3] = { r * 0.6f, g * 0.6f, bl * 0.6f };
    vert(p0, n, low); vert(p1, n, low); vert(p2, n, col);
    vert(p0, n, low); vert(p2, n, col); vert(p3, n, col);
}

/* box in the local frame of `o`: offsets right/up/forward and half sizes */
static void box(const sample_t *o, float ox, float oy, float oz,
                float hx, float hy, float hz, float r, float g, float b) {
    const float col[3] = { r, g, b };
    const float axis[3][3] = { { o->fz, 0, -o->fx }, { 0, 1, 0 }, { o->fx, 0, o->fz } };
    const float half[3] = { hx, hy, hz };
    float c[3] = { o->x + o->fz * ox + o->fx * oz, o->y + oy, o->z - o->fx * ox + o->fz * oz };

    for (int a = 0; a < 3; a++) {
        int u = (a + 1) % 3, v = (a + 2) % 3;
        for (int sign = -1; sign <= 1; sign += 2) {
            static const float su[4] = { -1, 1, 1, -1 }, sv[4] = { -1, -1, 1, 1 };
            float q[4][3], n[3];
            for (int k = 0; k < 3; k++) {
                n[k] = axis[a][k] * sign;
                for (int m = 0; m < 4; m++)
                    q[m][k] = c[k] + n[k] * half[a] + axis[u][k] * half[u] * su[m]
                                                    + axis[v][k] * half[v] * sv[m];
            }
            face(q[0], q[1], q[2], q[3], n, col);
        }
    }
}

/* A point in the local frame of `o`: right, up, forward. */
static void local_point(const sample_t *o, float x, float y, float z, float out[3]) {
    out[0] = o->x + o->fz * x + o->fx * z;
    out[1] = o->y + y;
    out[2] = o->z - o->fx * x + o->fz * z;
}

/* quad with a normal worked out from its corners, turned away from `inside` */
static void quad_out(const float a[3], const float b[3], const float c[3], const float d[3],
                     const float inside[3], const float col[3]) {
    float u[3], v[3], n[3], dot = 0;
    for (int k = 0; k < 3; k++) { u[k] = c[k] - a[k]; v[k] = d[k] - b[k]; }
    n[0] = u[1] * v[2] - u[2] * v[1];
    n[1] = u[2] * v[0] - u[0] * v[2];
    n[2] = u[0] * v[1] - u[1] * v[0];
    for (int k = 0; k < 3; k++) dot += n[k] * (a[k] + c[k] - 2.0f * inside[k]);
    if (dot < 0) for (int k = 0; k < 3; k++) n[k] = -n[k];
    face(a, b, c, d, n, col);
}

/* ── car model ────────────────────────────────────────────────────────── */
static void tri_smooth(const float a[3], const float na[3], const float ca[3],
                       const float b[3], const float nb[3], const float cb[3],
                       const float c[3], const float nc[3], const float cc[3]);

#define PAINT 12.0f     /* added to red: glossy, as in racer3d.frag.mdsl */

typedef struct { const sample_t *o; float roll, pitch; } body_t;

/* a point on the sprung body, which leans and dips */
static void body_point(const body_t *m, float x, float y, float z, float out[3]) {
    local_point(m->o, x, y + m->roll * x + m->pitch * z, z, out);
}

/* a direction in the car's frame, in world space */
static void local_dir(const sample_t *o, float x, float y, float z, float out[3]) {
    out[0] = o->fz * x + o->fx * z;
    out[1] = y;
    out[2] = -o->fx * x + o->fz * z;
}

static void body_quad(const body_t *m, const float q[4][3], const float col[3]) {
    float p[4][3], mid[3];
    for (int k = 0; k < 4; k++) body_point(m, q[k][0], q[k][1], q[k][2], p[k]);
    for (int k = 0; k < 3; k++)     /* "inside" is below the quad */
        mid[k] = (p[0][k] + p[2][k]) * 0.5f;
    mid[1] -= 1.0f;
    quad_out(p[0], p[1], p[2], p[3], mid, col);
}

static void body_box(const body_t *m, float x, float y, float z,
                     float hx, float hy, float hz, const float col[3]) {
    box(m->o, x, y + m->roll * x + m->pitch * z, z, hx, hy, hz, col[0], col[1], col[2]);
}

/* A cross section: floor, widest line and top, with half widths at each. */
typedef struct { float z, lo, belt, top, wl, wb, wt; } sec_t;
#define RING 10
#define MAX_SECS 8

/* a smooth skin stretched over the sections, closed at both ends */
static void loft(const body_t *m, const sec_t *s, int count, const float col[3]) {
    float p[MAX_SECS][RING][3], n[MAX_SECS][RING][3], mid[MAX_SECS][3];

    for (int i = 0; i < count; i++) {
        const float x[RING] = { 0, s[i].wl, s[i].wb, s[i].wb, s[i].wt,
                                0, -s[i].wt, -s[i].wb, -s[i].wb, -s[i].wl };
        const float edge = s[i].lo + 0.12f;
        const float y[RING] = { s[i].lo, s[i].lo, edge, s[i].belt, s[i].top,
                                s[i].top + 0.04f, s[i].top, s[i].belt, edge, s[i].lo };
        for (int k = 0; k < RING; k++) body_point(m, x[k], y[k], s[i].z, p[i][k]);
        body_point(m, 0, (s[i].lo + s[i].top) * 0.5f, s[i].z, mid[i]);
    }
    for (int i = 0; i < count; i++)
        for (int k = 0; k < RING; k++) {
            float u[3], v[3], dot = 0;
            for (int a = 0; a < 3; a++) {
                u[a] = p[i][(k + 1) % RING][a] - p[i][(k + RING - 1) % RING][a];
                v[a] = p[i < count - 1 ? i + 1 : i][k][a] - p[i > 0 ? i - 1 : i][k][a];
            }
            n[i][k][0] = u[1] * v[2] - u[2] * v[1];
            n[i][k][1] = u[2] * v[0] - u[0] * v[2];
            n[i][k][2] = u[0] * v[1] - u[1] * v[0];
            for (int a = 0; a < 3; a++) dot += n[i][k][a] * (p[i][k][a] - mid[i][a]);
            float len = sqrtf_(n[i][k][0] * n[i][k][0] + n[i][k][1] * n[i][k][1] +
                               n[i][k][2] * n[i][k][2]);
            float scale = (dot < 0 ? -1.0f : 1.0f) / (len > 0.0001f ? len : 1.0f);
            for (int a = 0; a < 3; a++) n[i][k][a] *= scale;
        }
    for (int i = 0; i + 1 < count; i++)
        for (int k = 0; k < RING; k++) {
            int j = (k + 1) % RING;
            tri_smooth(p[i][k], n[i][k], col, p[i][j], n[i][j], col,
                       p[i + 1][j], n[i + 1][j], col);
            tri_smooth(p[i][k], n[i][k], col, p[i + 1][j], n[i + 1][j], col,
                       p[i + 1][k], n[i + 1][k], col);
        }
    for (int e = 0; e < 2; e++) {
        int i = e ? count - 1 : 0;
        float f[3];
        local_dir(m->o, 0, 0, e ? 1.0f : -1.0f, f);
        for (int k = 0; k < RING; k++)
            tri_smooth(mid[i], f, col, p[i][k], f, col, p[i][(k + 1) % RING], f, col);
    }
}

#define WHEEL_R 0.42f
#define WHEEL_W 0.20f   /* half width */

static float wheel_phase(float distance) {
    float phase = -distance / WHEEL_R;
    float turn = 2.0f * PI_F;
    phase -= (float)(int)(phase / turn) * turn;
    return phase;
}

/* a point on a wheel: `ax` along the axle, then radius and angle around it */
static void wheel_point(const sample_t *o, float x, float z, float turn,
                        float ax, float r, const float a[2], float out[3]) {
    local_point(o, x + ax + turn * a[0] * r, WHEEL_R + a[1] * r,
                z + a[0] * r - turn * ax, out);
}

static void wheel_at(const sample_t *o, float x, float z, float turn,
                     float phase, int fine) {
    static const float tyre[3] = { 0.045f, 0.045f, 0.05f }, well[3] = { 0.09f, 0.09f, 0.10f };
    static const float rim[3] = { PAINT + 0.60f, 0.62f, 0.68f };
    int sides = fine ? 14 : 8;
    float side = x > 0 ? 1.0f : -1.0f;
    float out_n[3], in_n[3], hub[3];
    static const float zero[2] = { 0, 0 };
    local_dir(o, side, 0, -turn * side, out_n);
    local_dir(o, -side, 0, turn * side, in_n);
    wheel_point(o, x, z, turn, side * (WHEEL_W + 0.03f), 0, zero, hub);

    float prev[2] = { cosf_(phase), sinf_(phase) };
    for (int k = 1; k <= sides; k++) {
        float ang = 2.0f * PI_F * (float)k / (float)sides + phase;
        float cur[2] = { cosf_(ang), sinf_(ang) };
        float t[4][3], f[4][3], np[3], nc[3], face_c[3], face_p[3];

        /* tread, smooth around the wheel */
        wheel_point(o, x, z, turn, -WHEEL_W, WHEEL_R, prev, t[0]);
        wheel_point(o, x, z, turn,  WHEEL_W, WHEEL_R, prev, t[1]);
        wheel_point(o, x, z, turn,  WHEEL_W, WHEEL_R, cur,  t[2]);
        wheel_point(o, x, z, turn, -WHEEL_W, WHEEL_R, cur,  t[3]);
        local_dir(o, 0, prev[1], prev[0], np);
        local_dir(o, 0, cur[1], cur[0], nc);
        tri_smooth(t[0], np, tyre, t[1], np, tyre, t[2], nc, tyre);
        tri_smooth(t[0], np, tyre, t[2], nc, tyre, t[3], nc, tyre);

        /* outer sidewall and the wheel well inside it */
        wheel_point(o, x, z, turn, side * WHEEL_W, WHEEL_R, prev, f[0]);
        wheel_point(o, x, z, turn, side * WHEEL_W, WHEEL_R, cur,  f[1]);
        wheel_point(o, x, z, turn, side * WHEEL_W, WHEEL_R * 0.68f, cur,  f[2]);
        wheel_point(o, x, z, turn, side * WHEEL_W, WHEEL_R * 0.68f, prev, f[3]);
        face(f[0], f[1], f[2], f[3], out_n, tyre);
        wheel_point(o, x, z, turn, side * WHEEL_W, 0, zero, face_c);
        tri_smooth(face_c, out_n, fine ? well : rim, f[3], out_n, fine ? well : rim,
                   f[2], out_n, fine ? well : rim);

        /* inner side */
        wheel_point(o, x, z, turn, -side * WHEEL_W, 0, zero, face_c);
        wheel_point(o, x, z, turn, -side * WHEEL_W, WHEEL_R, prev, face_p);
        wheel_point(o, x, z, turn, -side * WHEEL_W, WHEEL_R, cur, np);
        tri_smooth(face_c, in_n, tyre, face_p, in_n, tyre, np, in_n, tyre);

        prev[0] = cur[0]; prev[1] = cur[1];
    }
    if (!fine) return;
    for (int k = 0; k < 5; k++) {       /* five spokes */
        float ang = 2.0f * PI_F * (float)k / 5.0f + phase;
        float l[2] = { cosf_(ang - 0.30f), sinf_(ang - 0.30f) };
        float r[2] = { cosf_(ang + 0.30f), sinf_(ang + 0.30f) };
        float a[3], b[3];
        wheel_point(o, x, z, turn, side * (WHEEL_W + 0.01f), WHEEL_R * 0.66f, l, a);
        wheel_point(o, x, z, turn, side * (WHEEL_W + 0.01f), WHEEL_R * 0.66f, r, b);
        tri_smooth(hub, out_n, rim, a, out_n, rim, b, out_n, rim);
    }
}

/* painted arch over a wheel */
static void fender(const body_t *m, float side, float z, const float col[3]) {
    static const float arc[5][2] = {
        { 0.940f, 0.342f }, { 0.643f, 0.766f }, { 0.0f, 1.0f },
        { -0.643f, 0.766f }, { -0.940f, 0.342f }
    };
    const float r0 = 0.46f, r1 = 0.56f, in = side * 0.78f, out = side * 1.14f;
    for (int k = 0; k < 4; k++) {
        const float *a = arc[k], *b = arc[k + 1];
        const float top[4][3] = {
            { in,  WHEEL_R + a[1] * r1, z + a[0] * r1 }, { out, WHEEL_R + a[1] * r1, z + a[0] * r1 },
            { out, WHEEL_R + b[1] * r1, z + b[0] * r1 }, { in,  WHEEL_R + b[1] * r1, z + b[0] * r1 } };
        body_quad(m, top, col);
        float p[4][3], n[3];
        body_point(m, out, WHEEL_R + a[1] * r1, z + a[0] * r1, p[0]);
        body_point(m, out, WHEEL_R + b[1] * r1, z + b[0] * r1, p[1]);
        body_point(m, out, WHEEL_R + b[1] * r0, z + b[0] * r0, p[2]);
        body_point(m, out, WHEEL_R + a[1] * r0, z + a[0] * r0, p[3]);
        local_dir(m->o, side, 0, 0, n);
        face(p[0], p[1], p[2], p[3], n, col);
    }
}

/* `fine` adds the small parts; far cars go without. `style` 0..2 changes the
 * wing and stripe so that the field is not eight copies. */
static void car(const sample_t *o, const float col[3], int flame, int brake,
                float steer, float roll, float pitch, float phase, int fine, int style) {
    const float paint[3] = { PAINT + col[0], col[1], col[2] };
    const float dark[3]  = { PAINT + col[0] * 0.4f, col[1] * 0.4f, col[2] * 0.4f };
    static const float glass[3]  = { PAINT + 0.04f, 0.07f, 0.11f };
    static const float black[3]  = { 0.04f, 0.04f, 0.05f };
    static const float stripe[3] = { PAINT + 0.85f, 0.86f, 0.88f };
    static const float lamp[3]   = { 2.75f, 2.85f, 2.80f };     /* unlit white */
    const body_t m = { o, roll, pitch };

    for (int sx = -1; sx <= 1; sx += 2) {
        wheel_at(o, sx * 0.92f, -1.25f, 0, phase, fine);
        wheel_at(o, sx * 0.92f,  1.30f, steer * 0.3f, phase, fine);
        fender(&m, (float)sx, -1.25f, paint);
        fender(&m, (float)sx,  1.30f, paint);
    }

    /*                        z,    floor, belt,  top,  half widths */
    static const sec_t hull[] = {
        { -2.00f, 0.36f, 0.76f, 0.90f, 0.72f, 0.86f, 0.74f },
        { -1.65f, 0.28f, 0.82f, 0.98f, 0.82f, 0.95f, 0.82f },
        { -0.70f, 0.28f, 0.76f, 0.94f, 0.72f, 0.84f, 0.74f },
        {  0.45f, 0.28f, 0.74f, 0.93f, 0.72f, 0.84f, 0.74f },
        {  1.30f, 0.28f, 0.72f, 0.83f, 0.82f, 0.94f, 0.70f },
        {  1.80f, 0.28f, 0.60f, 0.69f, 0.80f, 0.89f, 0.64f },
        {  2.10f, 0.32f, 0.44f, 0.50f, 0.64f, 0.72f, 0.48f },
    };
    static const sec_t cabin[] = {
        { -1.20f, 0.88f, 0.92f, 0.98f, 0.68f, 0.68f, 0.56f },
        { -0.60f, 0.88f, 1.02f, 1.32f, 0.72f, 0.72f, 0.52f },
        {  0.15f, 0.88f, 1.02f, 1.34f, 0.72f, 0.72f, 0.52f },
        {  0.95f, 0.86f, 0.90f, 0.95f, 0.68f, 0.68f, 0.58f },
    };
    static const sec_t roof[] = {
        { -0.62f, 1.32f, 1.335f, 1.35f, 0.44f, 0.46f, 0.42f },
        {  0.16f, 1.34f, 1.355f, 1.37f, 0.44f, 0.46f, 0.42f },
    };
    loft(&m, hull, 7, paint);
    loft(&m, cabin, 4, glass);
    loft(&m, roof, 2, paint);

    /* stripes along bonnet, roof and tail */
    if (style != 2) {
        for (int i = 0; i < 6; i++) {
            if (i == 2) continue;                       /* under the cabin */
            float w = style ? 0.08f : 0.17f, off = style ? 0.24f : 0.0f;
            for (int sx = -1; sx <= 1; sx += 2) {
                if (!style && sx > 0) break;
                float x = sx * off;
                const float q[4][3] = {
                    { x - w, hull[i].top + 0.05f, hull[i].z },
                    { x + w, hull[i].top + 0.05f, hull[i].z },
                    { x + w, hull[i + 1].top + 0.05f, hull[i + 1].z },
                    { x - w, hull[i + 1].top + 0.05f, hull[i + 1].z } };
                body_quad(&m, q, stripe);
            }
        }
        const float q[4][3] = { { -0.17f, 1.40f, -0.62f }, { 0.17f, 1.40f, -0.62f },
                                { 0.17f, 1.42f, 0.16f }, { -0.17f, 1.42f, 0.16f } };
        body_quad(&m, q, stripe);
    }

    /* wing */
    float wing = style == 1 ? 1.36f : 1.22f;
    body_box(&m, 0, wing, -1.86f, 1.00f, 0.03f, 0.20f, dark);
    for (int sx = -1; sx <= 1; sx += 2) {
        body_box(&m, sx * 0.55f, (wing + 0.90f) * 0.5f, -1.84f,
                 0.04f, (wing - 0.90f) * 0.5f, 0.07f, black);
        if (fine) body_box(&m, sx * 1.00f, wing, -1.86f, 0.03f, 0.11f, 0.23f, paint);
    }

    /* tail lamps flare under braking; headlamps at the front */
    const float tail[3] = { brake ? 3.0f : 0.50f, brake ? 2.25f : 0.03f, brake ? 2.15f : 0.03f };
    for (int sx = -1; sx <= 1; sx += 2) {
        body_box(&m, sx * 0.52f, 0.72f, -2.01f, 0.22f, 0.07f, 0.03f, tail);
        body_box(&m, sx * 0.42f, 0.50f,  2.10f, 0.17f, 0.045f, 0.03f, lamp);
    }
    if (fine) {
        body_box(&m, 0, 0.29f,  2.08f, 0.86f, 0.03f, 0.16f, black);     /* splitter */
        body_box(&m, 0, 0.45f,  2.11f, 0.36f, 0.08f, 0.02f, black);     /* intake */
        body_box(&m, 0, 0.36f, -1.96f, 0.66f, 0.09f, 0.08f, black);     /* diffuser */
        for (int sx = -1; sx <= 1; sx += 2) {
            body_box(&m, sx * 0.84f, 0.31f, 0.02f, 0.07f, 0.06f, 0.78f, black);  /* skirt */
            body_box(&m, sx * 0.40f, 0.42f, -2.04f, 0.09f, 0.07f, 0.04f, black); /* exhaust */
            body_box(&m, sx * 0.82f, 0.99f, 0.66f, 0.10f, 0.02f, 0.03f, black);  /* mirror arm */
            body_box(&m, sx * 0.96f, 1.02f, 0.66f, 0.08f, 0.07f, 0.06f, paint);
        }
    }
    if (flame) {                                /* only without compute */
        float l = 0.30f + (race_ticks & 3) * 0.12f;
        for (int sx = -1; sx <= 1; sx += 2)
            box(o, sx * 0.4f, 0.42f, -2.05f - l, 0.09f, 0.09f, l, 2.15f, 2.55f, 3.0f);
    }
}

/* a car's frame: on the road at (dist, x), optionally turned by the steering */
static sample_t car_frame(float dist, float x, float turn) {
    sample_t s = track_at(dist), o = s;
    road_point(&s, x * ROAD_HALF, 0, &o.x);
    float fx = s.fx + s.fz * turn, fz = s.fz - s.fx * turn;
    float l = sqrtf_(fx * fx + fz * fz);
    o.fx = fx / l;
    o.fz = fz / l;
    return o;
}

/* where the two exhausts are this frame, for the flame's compute shader */
static void nitro_uniforms(const sample_t *o) {
    float *u = nitro_consts;
    for (int k = 0; k < 2; k++) {
        float x = k ? 0.4f : -0.4f, z = -2.08f, p[3];
        local_point(o, x, 0.42f + body_roll * x + body_pitch * z, z, p);
        u[k * 4] = p[0]; u[k * 4 + 1] = p[1]; u[k * 4 + 2] = p[2];
    }
    u[3] = (float)(race_ticks % 36000) / (float)TICK_HZ;
    u[7] = flame_power;

    float il = 1.0f / sqrtf_(1.0f + body_pitch * body_pitch);
    u[8] = -o->fx * il; u[9] = -body_pitch * il; u[10] = -o->fz * il;
    u[11] = flame_flash;

    u[12] = cosf_(view_pitch);
    u[13] = sinf_(view_pitch);
    u[14] = o->y + 0.08f;
    u[15] = 0.0f;
    u[16] = view_fx; u[17] = view_fz; u[18] = u[19] = 0.0f;
}

static uint32_t hash_u(uint32_t v) {
    v *= 2654435761u;
    v ^= v >> 15;
    v *= 2246822519u;
    return v ^ (v >> 13);
}
static float noise01(uint32_t v) { return (float)(hash_u(v) & 1023u) / 1023.0f; }

/* ── clouds ───────────────────────────────────────────────────────────── */
/* value noise on a lattice that repeats every `cells`, so the texture tiles */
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

/* fractal noise the sky shader turns into clouds */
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

/* Normal, roughness and height maps for grass and asphalt, generated here:
 * red/green = slope along x/z, blue = roughness noise, alpha = height. */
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

/* ── trees ────────────────────────────────────────────────────────────── */
static void tri_smooth(const float a[3], const float na[3], const float ca[3],
                       const float b[3], const float nb[3], const float cb[3],
                       const float c[3], const float nc[3], const float cc[3]) {
    vert(a, na, ca); vert(b, nb, cb); vert(c, nc, cc);
}

/* unit directions round a trunk or a pine tier */
static const float round10[10][2] = {
    { 1, 0 }, { 0.809f, 0.588f }, { 0.309f, 0.951f }, { -0.309f, 0.951f }, { -0.809f, 0.588f },
    { -1, 0 }, { -0.809f, -0.588f }, { -0.309f, -0.951f }, { 0.309f, -0.951f }, { 0.809f, -0.588f }
};

static const float brown[3] = { 0.30f, 0.20f, 0.12f };

/* tapered six-sided limb between two points */
static void limb(const float a[3], const float b[3], float ra, float rb,
                 const float bark[3]) {
    static const float six[6][2] = {
        { 1, 0 }, { 0.5f, 0.866f }, { -0.5f, 0.866f }, { -1, 0 }, { -0.5f, -0.866f }, { 0.5f, -0.866f }
    };
    for (int k = 0; k < 6; k++) {
        int j = (k + 1) % 6;
        const float n0[3] = { six[k][0], 0, six[k][1] }, n1[3] = { six[j][0], 0, six[j][1] };
        float p0[3] = { a[0] + n0[0] * ra, a[1], a[2] + n0[2] * ra };
        float p1[3] = { a[0] + n1[0] * ra, a[1], a[2] + n1[2] * ra };
        float p2[3] = { b[0] + n1[0] * rb, b[1], b[2] + n1[2] * rb };
        float p3[3] = { b[0] + n0[0] * rb, b[1], b[2] + n0[2] * rb };
        tri_smooth(p0, n0, bark, p1, n1, bark, p2, n1, bark);
        tri_smooth(p0, n0, bark, p2, n1, bark, p3, n0, bark);
    }
}

/* five drooping tiers with ragged edges, darker towards the trunk */
static void pine(const float at[3], float k, uint32_t seed) {
    float top[3] = { at[0], at[1] + 2.2f * k, at[2] };
    limb(at, top, 0.28f * k, 0.16f * k, brown);
    float shade = 0.85f + 0.3f * noise01(seed);
    for (int t = 0; t < 5; t++) {
        float base = at[1] + (1.1f + 0.95f * t) * k;
        float rad = (2.25f - 0.37f * t) * k;
        float tip[3] = { at[0], base + (2.0f - 0.14f * t) * k, at[2] };
        float rim[10][3], rn[10][3];
        const float inner[3] = { 4.0f + 0.03f * shade, 0.13f * shade, 0.09f * shade };
        const float outer[3] = { 4.0f + 0.10f * shade, (0.30f + 0.02f * t) * shade, 0.13f * shade };
        for (int i = 0; i < 10; i++) {
            const float *d = round10[(i + t * 3 + (int)(seed % 10u)) % 10];
            int point = i & 1;
            float r = rad * (point ? 1.0f : 0.66f) * (0.88f + 0.24f * noise01(seed + t * 17u + i));
            rim[i][0] = at[0] + d[0] * r;
            rim[i][1] = base + (point ? -0.22f : 0.18f) * k;
            rim[i][2] = at[2] + d[1] * r;
            rn[i][0] = d[0] * 0.85f; rn[i][1] = 0.53f; rn[i][2] = d[1] * 0.85f;
        }
        for (int i = 0; i < 10; i++) {
            int j = (i + 1) % 10;
            const float tn[3] = { (rn[i][0] + rn[j][0]) * 0.35f, 0.8f,
                                  (rn[i][2] + rn[j][2]) * 0.35f };
            tri_smooth(rim[i], rn[i], outer, rim[j], rn[j], outer, tip, tn, inner);
        }
    }
}

/* a lumpy ball of leaves: an icosahedron with uneven corners */
static void leaf_blob(const float at[3], float rad, const float green[3], uint32_t seed) {
    static const float iv[12][3] = {
        { -0.526f, 0.851f, 0 }, { 0.526f, 0.851f, 0 }, { -0.526f, -0.851f, 0 }, { 0.526f, -0.851f, 0 },
        { 0, -0.526f, 0.851f }, { 0, 0.526f, 0.851f }, { 0, -0.526f, -0.851f }, { 0, 0.526f, -0.851f },
        { 0.851f, 0, -0.526f }, { 0.851f, 0, 0.526f }, { -0.851f, 0, -0.526f }, { -0.851f, 0, 0.526f }
    };
    static const uint8_t face_of[20][3] = {
        {0,11,5}, {0,5,1}, {0,1,7}, {0,7,10}, {0,10,11}, {1,5,9}, {5,11,4}, {11,10,2}, {10,7,6},
        {7,1,8}, {3,9,4}, {3,4,2}, {3,2,6}, {3,6,8}, {3,8,9}, {4,9,5}, {2,4,11}, {6,2,10},
        {8,6,7}, {9,8,1}
    };
    float p[12][3], c[12][3];
    for (int i = 0; i < 12; i++) {
        float r = rad * (0.75f + 0.5f * noise01(seed * 13u + i));
        float light = 0.75f + 0.35f * iv[i][1];     /* dark underneath */
        for (int m = 0; m < 3; m++) p[i][m] = at[m] + iv[i][m] * r;
        c[i][0] = 4.0f + green[0] * light;
        c[i][1] = green[1] * light;
        c[i][2] = green[2] * light;
    }
    for (int f = 0; f < 20; f++) {
        int a = face_of[f][0], b = face_of[f][1], d = face_of[f][2];
        tri_smooth(p[a], iv[a], c[a], p[b], iv[b], c[b], p[d], iv[d], c[d]);
    }
}

static void oak(const float at[3], float k, uint32_t seed) {
    static const float greens[3][3] = {
        { 0.16f, 0.36f, 0.10f }, { 0.22f, 0.38f, 0.08f }, { 0.11f, 0.30f, 0.11f }
    };
    static const float crown[5][4] = {     /* x, y, z, radius */
        { 0, 4.2f, 0, 2.0f }, { 1.6f, 3.4f, 0.3f, 1.35f }, { -1.5f, 3.5f, -0.4f, 1.4f },
        { 0.1f, 3.4f, -1.4f, 1.2f }, { -0.2f, 3.7f, 1.4f, 1.3f }
    };
    const float *g = greens[seed % 3u];
    float fork[3] = { at[0], at[1] + 2.4f * k, at[2] };
    limb(at, fork, 0.46f * k, 0.28f * k, brown);
    for (int i = 0; i < 5; i++) {
        float c[3] = { at[0] + crown[i][0] * k, at[1] + crown[i][1] * k, at[2] + crown[i][2] * k };
        if (i == 1 || i == 2) limb(fork, c, 0.18f * k, 0.06f * k, brown);
        leaf_blob(c, crown[i][3] * k, g, seed + i * 31u);
    }
}

/* slim white trunk with dark bands and a light, tall crown */
static void birch(const float at[3], float k, uint32_t seed) {
    static const float white[3] = { 0.84f, 0.84f, 0.78f }, dark[3] = { 0.13f, 0.12f, 0.11f };
    static const float greens[2][3] = { { 0.36f, 0.50f, 0.12f }, { 0.46f, 0.52f, 0.12f } };
    static const float level[7] = { 0, 0.9f, 1.05f, 2.1f, 2.25f, 3.2f, 4.4f };
    for (int i = 0; i < 6; i++) {
        float a[3] = { at[0], at[1] + level[i] * k, at[2] };
        float b[3] = { at[0], at[1] + level[i + 1] * k, at[2] };
        limb(a, b, (0.22f - 0.018f * i) * k, (0.22f - 0.018f * (i + 1)) * k,
             (i == 1 || i == 3) ? dark : white);
    }
    const float *g = greens[seed & 1u];
    float low[3]  = { at[0] + 0.45f * k, at[1] + 3.6f * k, at[2] };
    float mid[3]  = { at[0] - 0.35f * k, at[1] + 4.5f * k, at[2] + 0.2f * k };
    float high[3] = { at[0], at[1] + 5.5f * k, at[2] };
    leaf_blob(low, 1.05f * k, g, seed);
    leaf_blob(mid, 1.20f * k, g, seed + 31u);
    leaf_blob(high, 0.85f * k, g, seed + 62u);
}

/* one tree of the current map's mix */
static void tree(const float at[3], float k, uint32_t h) {
    if ((int)((h >> 3) % 100u) < maps[map_sel].pines) pine(at, k, h >> 5);
    else if ((h >> 13) & 1u)                          oak(at, k, h >> 5);
    else                                              birch(at, k, h >> 5);
}

/* the same tree for the distance: two crossed outlines, 12 vertices */
static void tree_far(const float at[3], float k, uint32_t h) {
    int is_pine = (int)((h >> 3) % 100u) < maps[map_sel].pines;
    int is_oak = !is_pine && ((h >> 13) & 1u);
    float w = (is_pine ? 2.0f : is_oak ? 2.5f : 1.3f) * k;
    float low = (is_pine ? 0.8f : 2.0f) * k, high = (is_pine ? 7.0f : is_oak ? 6.0f : 6.4f) * k;
    const float col[3] = { 4.0f + (is_pine ? 0.08f : is_oak ? 0.18f : 0.38f),
                           is_pine ? 0.25f : is_oak ? 0.36f : 0.49f, 0.11f };
    for (int d = 0; d < 2; d++) {
        float x = d ? 0 : w, z = d ? w : 0;
        const float n[3] = { d ? 1.0f : 0, 0.3f, d ? 0 : 1.0f };
        float base[3] = { at[0], at[1], at[2] }, top[3] = { at[0], at[1] + high, at[2] };
        float wy = at[1] + (is_pine ? low : (low + high) * 0.5f);
        float l[3] = { at[0] - x, wy, at[2] - z }, r[3] = { at[0] + x, wy, at[2] + z };
        vert(base, n, col); vert(l, n, col); vert(r, n, col);
        vert(l, n, col); vert(top, n, col); vert(r, n, col);
    }
}

static void bush(const float at[3], float k, uint32_t seed) {
    static const float green[3] = { 0.17f, 0.34f, 0.09f };
    float a[3] = { at[0], at[1] + 0.45f * k, at[2] };
    float b[3] = { at[0] + 0.8f * k, at[1] + 0.3f * k, at[2] + 0.4f * k };
    leaf_blob(a, 0.85f * k, green, seed);
    leaf_blob(b, 0.55f * k, green, seed + 7u);
}

/* a squashed, uneven octahedron */
static void rock(const float at[3], float k, uint32_t seed) {
    static const float grey[3] = { 0.42f, 0.41f, 0.40f };
    static const float inside_up = 0.0f;
    float p[6][3];
    for (int i = 0; i < 6; i++) {
        float r = k * (0.6f + 0.8f * noise01(seed + i * 19u));
        for (int m = 0; m < 3; m++) p[i][m] = at[m];
        p[i][i / 2] += (i & 1) ? -r : r;
        if (i / 2 == 1) p[i][1] = at[1] + ((i & 1) ? -0.1f : r * 0.8f);
    }
    const float mid[3] = { at[0], at[1] + inside_up, at[2] };
    for (int f = 0; f < 8; f++) {
        const float *a = p[f & 1], *b = p[2 + ((f >> 1) & 1)], *c = p[4 + ((f >> 2) & 1)];
        float u[3], v[3], n[3], dot = 0;
        for (int m = 0; m < 3; m++) { u[m] = b[m] - a[m]; v[m] = c[m] - a[m]; }
        n[0] = u[1] * v[2] - u[2] * v[1];
        n[1] = u[2] * v[0] - u[0] * v[2];
        n[2] = u[0] * v[1] - u[1] * v[0];
        for (int m = 0; m < 3; m++) dot += n[m] * (a[m] - mid[m]);
        if (dot < 0) for (int m = 0; m < 3; m++) n[m] = -n[m];
        tri_smooth(a, n, grey, b, n, grey, c, n, grey);
    }
}

/* Grass and flowers are drawn unlit (red + 2): the cheapest pixels there are. */
static void blade(const float a[3], const float b[3], const float tip[3],
                  const float low[3], const float high[3]) {
    static const float up[3] = { 0, 1, 0 };
    const float c0[3] = { 2.0f + low[0], low[1], low[2] };
    const float c1[3] = { 2.0f + high[0], high[1], high[2] };
    vert(a, up, c0); vert(b, up, c0); vert(tip, up, c1);
}

/* three blades of real grass, in the colour of the ground */
static void tuft(const float at[3], uint32_t seed) {
    const float *g = maps[map_sel].ground;
    float low[3], high[3];
    float shade = 0.85f + 0.35f * noise01(seed);
    for (int m = 0; m < 3; m++) {
        low[m]  = clampf(g[m] * 0.85f * shade, 0.0f, 1.0f);
        high[m] = clampf(g[m] * 1.75f * shade, 0.0f, 1.0f);
    }
    for (int i = 0; i < 3; i++) {
        const float *d = round10[(seed + i * 3u) % 10u];
        float tall = 0.30f + 0.35f * noise01(seed + i + 5u);
        float x = at[0] + d[0] * 0.18f, z = at[2] + d[1] * 0.18f;
        float a[3] = { x - d[1] * 0.07f, at[1], z + d[0] * 0.07f };
        float b[3] = { x + d[1] * 0.07f, at[1], z - d[0] * 0.07f };
        float tip[3] = { x + d[0] * 0.22f, at[1] + tall, z + d[1] * 0.22f };
        blade(a, b, tip, low, high);
    }
}

static void flower(const float at[3], uint32_t seed) {
    static const float petals[4][3] = {
        { 0.95f, 0.18f, 0.16f }, { 1.0f, 0.85f, 0.12f }, { 0.95f, 0.95f, 0.92f }, { 0.68f, 0.35f, 0.90f }
    };
    static const float stem[3] = { 0.16f, 0.36f, 0.08f };
    const float *p = petals[(seed >> 4) % 4u];
    float y = at[1] + 0.32f + 0.2f * noise01(seed), r = 0.17f;
    float a[3] = { at[0] - 0.03f, at[1], at[2] }, b[3] = { at[0] + 0.03f, at[1], at[2] };
    float c[3] = { at[0], y, at[2] };
    blade(a, b, c, stem, stem);
    /* a tilted diamond, seen from the side as well as from above */
    float w[3] = { at[0] - r, y, at[2] }, e[3] = { at[0] + r, y, at[2] };
    float n[3] = { at[0], y + r * 0.8f, at[2] - r * 0.5f };
    float s[3] = { at[0], y - r * 0.5f, at[2] + r * 0.5f };
    blade(w, e, n, p, p);
    blade(w, e, s, p, p);
}

/* is this point at least `keep` from every stretch of the circuit? */
static int clear_of(const float p[3], float keep) {
    for (int i = 0; i < SAMPLES; i++) {
        float dx = trk[i].x - p[0], dz = trk[i].z - p[2];
        if (dx * dx + dz * dz < keep * keep) return 0;
    }
    return 1;
}
static int clear_of_road(const float p[3]) { return clear_of(p, WALL_X * ROAD_HALF + 2.0f); }

static int has_tree(uint32_t h) {
    return (int)((h >> 24) % 100u) < maps[map_sel].trees;
}

static void scenery(int i, int distant) {
    const sample_t *s = &trk[i];
    for (int side = -1; side <= 1; side += 2) {
        uint32_t h = hash_u((uint32_t)i * 2u + (uint32_t)(side + 1));
        float lat = side * (WALL_X * ROAD_HALF + 2.5f + (float)((h >> 8) % 11u));
        float k = 0.8f + (float)((h >> 16) % 100u) * 0.006f;
        float at[3];
        road_point(s, lat, -0.1f, at);
        if (!has_tree(h) || !clear_of_road(at)) continue;
        if (distant) tree_far(at, k, h);
        else         tree(at, k, h);
    }
}

/* a point beside segment i: t along it, lat across it */
static void verge_point(int i, float t, float lat, float out[3]) {
    float a[3], b[3];
    road_point(&trk[i], lat, -0.06f, a);
    road_point(&trk[(i + 1) % SAMPLES], lat, -0.06f, b);
    for (int m = 0; m < 3; m++) out[m] = a[m] + (b[m] - a[m]) * t;
}

typedef struct {
    int sample;
    float x, y, z, fx, fz;
    float radius_x, radius_z, level;
} lake_t;
static lake_t lakes[LAKE_COUNT];
static int lake_count;

static float terrain_smooth(float a, float b, float x) {
    float t = clampf((x - a) / (b - a), 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

static float terrain_value(float x, float z, uint32_t seed) {
    int ix = (int)x, iz = (int)z;
    if (x < (float)ix) ix--;
    if (z < (float)iz) iz--;
    float fx = x - (float)ix, fz = z - (float)iz;
    fx = fx * fx * (3.0f - 2.0f * fx);
    fz = fz * fz * (3.0f - 2.0f * fz);
    uint32_t x0 = (uint32_t)ix, z0 = (uint32_t)iz;
    float a = noise01(seed ^ (x0 * 0x8da6b343u) ^ (z0 * 0xd8163841u));
    float b = noise01(seed ^ ((x0 + 1u) * 0x8da6b343u) ^ (z0 * 0xd8163841u));
    float c = noise01(seed ^ (x0 * 0x8da6b343u) ^ ((z0 + 1u) * 0xd8163841u));
    float d = noise01(seed ^ ((x0 + 1u) * 0x8da6b343u) ^
                       ((z0 + 1u) * 0xd8163841u));
    float low = a + (b - a) * fx, high = c + (d - c) * fx;
    return low + (high - low) * fz;
}

static float terrain_height(float x, float z, float base, float q) {
    float broad = terrain_value(x * 0.008f, z * 0.008f,
                                0x39a17u + (uint32_t)map_sel * 113u);
    float ridge = terrain_value(x * 0.022f, z * 0.022f,
                                0x8f21du + (uint32_t)map_sel * 197u);
    float detail = terrain_value(x * 0.052f, z * 0.052f,
                                 0x127ab9u + (uint32_t)map_sel * 271u);
    float relief = map_sel == 2 ? 40.0f : (map_sel == 1 ? 24.0f : 32.0f);
    float rise = terrain_smooth(0.14f, 0.38f, q) *
                 (1.0f - terrain_smooth(0.78f, 1.0f, q));
    float y = base + rise * (2.0f + broad * relief * 0.40f +
                             (1.0f - absf(ridge * 2.0f - 1.0f)) * relief * 0.72f +
                             detail * 4.0f);
    float outer = terrain_smooth(0.82f, 1.0f, q);
    y += (-2.15f - y) * outer;

    for (int i = 0; i < lake_count; i++) {
        const lake_t *lake = &lakes[i];
        float dx = x - lake->x, dz = z - lake->z;
        float along = dx * lake->fx + dz * lake->fz;
        float across = dx * lake->fz - dz * lake->fx;
        float r = sqrtf_(along * along / (lake->radius_x * lake->radius_x) +
                         across * across / (lake->radius_z * lake->radius_z));
        if (r < 1.5f) {
            float basin = lake->level - 5.0f +
                          6.0f * terrain_smooth(0.0f, 1.5f, r);
            if (y > basin) y = basin;
        }
    }

    float nearest_d2 = 1.0e30f;
    int nearest = 0;
    for (int i = 0; i < SAMPLES; i++) {
        float dx = x - trk[i].x, dz = z - trk[i].z;
        float d2 = dx * dx + dz * dz;
        if (d2 < nearest_d2) { nearest_d2 = d2; nearest = i; }
    }
    float road_blend = 1.0f - terrain_smooth(TERRAIN_EDGE - 2.0f,
                        TERRAIN_EDGE + 12.0f, sqrtf_(nearest_d2));
    float road_limit = trk[nearest].y - 0.08f;
    if (y > road_limit) y += (road_limit - y) * road_blend;
    return y;
}

static void build_lakes(void) {
    static const int first_sample[LAKE_COUNT] = { SAMPLES / 6, SAMPLES * 2 / 3 };
    static const int side[LAKE_COUNT] = { 1, -1 };
    lake_count = 0;
    for (int i = 0; i < LAKE_COUNT; i++) {
        for (int attempt = 0; attempt < 8; attempt++) {
            int sample = (first_sample[i] + attempt * 19) % SAMPLES;
            float at[3];
            float lat = (float)side[i] * (TERRAIN_EDGE + 42.0f);
            road_point(&trk[sample], lat, 0.0f, at);
            if (!clear_of(at, WALL_X * ROAD_HALF + 14.0f)) continue;
            int apart = 1;
            for (int j = 0; j < lake_count; j++) {
                float dx = at[0] - lakes[j].x, dz = at[2] - lakes[j].z;
                if (dx * dx + dz * dz < 48.0f * 48.0f) apart = 0;
            }
            if (!apart) continue;
            lake_t *lake = &lakes[lake_count++];
            lake->sample = sample;
            lake->x = at[0]; lake->y = at[1]; lake->z = at[2];
            lake->fx = trk[sample].fx; lake->fz = trk[sample].fz;
            lake->radius_x = 17.0f; lake->radius_z = 13.0f;
            lake->level = at[1] + 0.7f;
            break;
        }
    }
}

static void lake_surface(const lake_t *lake) {
    static const float up[3] = { 0, 1, 0 };
    const float col[3] = { TAG_WATER, 0.16f, 0.32f };
    const float centre[3] = { lake->x, lake->level, lake->z };
    for (int i = 0; i < 24; i++) {
        float a0 = (float)i * (2.0f * PI_F / 24.0f);
        float a1 = (float)(i + 1) * (2.0f * PI_F / 24.0f);
        float p0[3] = {
            lake->x + lake->fx * cosf_(a0) * lake->radius_x +
                lake->fz * sinf_(a0) * lake->radius_z,
            lake->level + 0.025f * sinf_(a0 * 3.0f),
            lake->z + lake->fz * cosf_(a0) * lake->radius_x -
                lake->fx * sinf_(a0) * lake->radius_z
        };
        float p1[3] = {
            lake->x + lake->fx * cosf_(a1) * lake->radius_x +
                lake->fz * sinf_(a1) * lake->radius_z,
            lake->level + 0.025f * sinf_(a1 * 3.0f),
            lake->z + lake->fz * cosf_(a1) * lake->radius_x -
                lake->fx * sinf_(a1) * lake->radius_z
        };
        vert(centre, up, col); vert(p0, up, col); vert(p1, up, col);
    }
}

static void terrain_segment(int i) {
    static const float rock_col[3] = { 2.30f, 2.31f, 2.24f };
    const float *ground = maps[map_sel].ground;
    const float grass_col[3] = {
        TAG_GRASS + ground[0], ground[1], ground[2]
    };
    const sample_t *a = &trk[i], *b = &trk[(i + 1) % SAMPLES];
    float step = (TERRAIN_REACH - TERRAIN_EDGE) / (float)TERRAIN_STEPS;
    for (int side = -1; side <= 1; side += 2) {
        for (int j = 0; j < TERRAIN_STEPS; j++) {
            float q0 = (float)j / (float)TERRAIN_STEPS;
            float q1 = (float)(j + 1) / (float)TERRAIN_STEPS;
            float lat0 = (float)side * (TERRAIN_EDGE + q0 *
                                       (TERRAIN_REACH - TERRAIN_EDGE));
            float lat1 = (float)side * (TERRAIN_EDGE + q1 *
                                       (TERRAIN_REACH - TERRAIN_EDGE));
            float p[4][3], centre[3];
            verge_point(i, 0.0f, lat0, p[0]);
            verge_point(i, 0.0f, lat1, p[1]);
            verge_point(i, 1.0f, lat1, p[2]);
            verge_point(i, 1.0f, lat0, p[3]);
            p[0][1] = terrain_height(p[0][0], p[0][2], p[0][1], q0);
            p[1][1] = terrain_height(p[1][0], p[1][2], p[1][1], q1);
            p[2][1] = terrain_height(p[2][0], p[2][2], p[2][1], q1);
            p[3][1] = terrain_height(p[3][0], p[3][2], p[3][1], q0);
            for (int k = 0; k < 3; k++)
                centre[k] = (p[0][k] + p[1][k] + p[2][k] + p[3][k]) * 0.25f;

            float cross_slope = absf(p[1][1] - p[0][1]) / step;
            float along_slope = absf(p[3][1] - p[0][1]) / seg_len;
            float high = p[0][1];
            for (int k = 1; k < 4; k++)
                if (p[k][1] > high) high = p[k][1];
            int cliff = high > (a->y + b->y) * 0.5f + 7.0f &&
                        (cross_slope > 0.62f || along_slope > 0.9f);
            float col[3];
            if (cliff) {
                float shade = noise01((uint32_t)(i * TERRAIN_STEPS + j) +
                                      (uint32_t)(side + 2) * 7919u) * 0.12f;
                col[0] = rock_col[0] + shade;
                col[1] = rock_col[1] + shade * 0.7f;
                col[2] = rock_col[2] + shade * 0.5f;
            } else {
                memcpy(col, grass_col, sizeof(col));
            }
            float inside[3] = { centre[0], centre[1] - 8.0f, centre[2] };
            quad_out(p[0], p[1], p[2], p[3], inside, col);
        }
    }
    for (int lake = 0; lake < lake_count; lake++)
        if (lakes[lake].sample == i) lake_surface(&lakes[lake]);
}

/* bushes and rocks behind the barriers */
static void shrubs(int i) {
    for (int side = -1; side <= 1; side += 2) {
        for (int kind = 0; kind < 2; kind++) {
            uint32_t h = hash_u((uint32_t)i * 4u + (uint32_t)(side + 1) + (uint32_t)kind + 5000u);
            if ((int)(h % 100u) >= (kind ? maps[map_sel].rocks : maps[map_sel].bushes)) continue;
            float lat = side * (WALL_X * ROAD_HALF + 1.6f + (float)((h >> 8) % 110u) * 0.1f);
            float k = 0.6f + (float)((h >> 16) % 100u) * 0.008f, at[3];
            verge_point(i, (float)((h >> 24) & 15u) / 16.0f, lat, at);
            if (!clear_of(at, WALL_X * ROAD_HALF + 1.2f)) continue;
            if (kind) rock(at, k, h >> 3);
            else      bush(at, k, h >> 3);
        }
    }
}

/* grass tufts and flowers on both verges */
static void ground_cover(int i) {
    int grass = maps[map_sel].grass, n = grass + maps[map_sel].flowers;
    for (int j = 0; j < n; j++) {
        uint32_t h = hash_u((uint32_t)(i * 32 + j) + 20000u);
        float side = (h & 1u) ? 1.0f : -1.0f;
        float lat = side * (ROAD_HALF + 1.3f + (float)((h >> 1) % 190u) * 0.1f);
        float at[3];
        verge_point(i, (float)((h >> 10) % 64u) / 64.0f, lat, at);
        if (!clear_of(at, ROAD_HALF + 1.4f)) continue;
        if (j < grass) tuft(at, h >> 16);
        else           flower(at, h >> 16);
    }
}

/* Unit directions round the horizon, for the sky and the mountains. */
#define SKY_N 48
static float sky_dir[SKY_N + 1][2];

static void build_sky_dirs(void) {
    const float step = 2.0f * PI_F / SKY_N, cs = cosf_(step), sn = sinf_(step);
    float x = 0, z = 1;
    for (int i = 0; i < SKY_N; i++) {
        sky_dir[i][0] = x;
        sky_dir[i][1] = z;
        float nx = x * cs - z * sn;
        z = x * sn + z * cs;
        x = nx;
    }
    sky_dir[SKY_N][0] = sky_dir[0][0];
    sky_dir[SKY_N][1] = sky_dir[0][1];
}

/* vertex on a ring centred on the camera, so it stays infinitely far away */
static void sky_vert(int i, float radius, float y, const float col[3]) {
    static const float n[3] = { 0, 1, 0 };
    const float p[3] = { view_x + sky_dir[i][0] * radius, y, view_z + sky_dir[i][1] * radius };
    const float raw[3] = { col[0] + 2.0f, col[1] + 2.0f, col[2] + 2.0f };
    vert(p, n, raw);
}

/* The sky itself is painted per pixel by the fragment shader: red 6 tags it,
 * green carries the cloud drift, and the normal slot holds the view direction. */
static void sky_dome_vert(int i, float y) {
    const float p[3] = { view_x + sky_dir[i][0] * 285.0f, y, view_z + sky_dir[i][1] * 285.0f };
    const float dir[3] = { p[0] - view_x, y - view_y, p[2] - view_z };
    const float tag[3] = { 6.0f, sky_wind, 0.0f };
    vert(p, dir, tag);
}

/* a jagged ridge: a peak or saddle at every half step round the horizon */
static void mountains(float radius, float base, float range, uint32_t seed,
                      const float top[3], const float foot[3], int snow) {
    static const float white[3] = { 0.90f, 0.93f, 0.98f };
    for (int i = 0; i < SKY_N; i++) {
        int j = (i + 1) % SKY_N;
        float h0 = base + range * noise01(seed + (uint32_t)i);
        float h1 = base + range * noise01(seed + (uint32_t)j);
        sky_vert(i, radius, -5.0f, foot); sky_vert(i + 1, radius, -5.0f, foot);
        sky_vert(i + 1, radius, h1, top);
        sky_vert(i, radius, -5.0f, foot); sky_vert(i + 1, radius, h1, top);
        sky_vert(i, radius, h0, top);
        /* snow cap on the tall ones, a touch nearer than the rock */
        if (snow && h0 > base + range * 0.55f) {
            int p = (i + SKY_N - 1) % SKY_N;
            float hp = base + range * noise01(seed + (uint32_t)p), r = radius - 0.5f;
            sky_vert(i, r, h0, white);
            sky_vert(p, r, h0 + (hp - h0) * 0.35f - 3.0f, white);
            sky_vert(i, r, h0 - 11.0f, white);
            sky_vert(i, r, h0, white);
            sky_vert(i, r, h0 - 11.0f, white);
            sky_vert(i + 1, r, h0 + (h1 - h0) * 0.35f - 3.0f, white);
        }
    }
}

static void sky(void) {
    static const float rock[3]  = { 0.38f, 0.47f, 0.62f };
    static const float foot[3]  = { 0.62f, 0.71f, 0.81f };
    static const float hill[3]  = { 0.24f, 0.37f, 0.40f };
    static const float haze[3]  = { 0.50f, 0.62f, 0.70f };

    for (int i = 0; i < SKY_N; i++) {
        sky_dome_vert(i, -30.0f);  sky_dome_vert(i + 1, -30.0f); sky_dome_vert(i + 1, 170.0f);
        sky_dome_vert(i, -30.0f);  sky_dome_vert(i + 1, 170.0f); sky_dome_vert(i, 170.0f);

    }
    /* two mountain ranges just in front of the sky: far snowy peaks, then
     * darker wooded foothills */
    mountains(280.0f, 28.0f, 46.0f, 77u, rock, foot, 1);
    mountains(270.0f, 7.0f, 17.0f, 311u, hill, haze, 0);
}

/* start gantry: the frame is static, the lamps show the countdown */
static void gantry_frame(void) {
    const sample_t *s = &trk[3];
    box(s, -ROAD_HALF - 1.0f, 2.8f, 0, 0.3f, 2.8f, 0.3f, 0.55f, 0.55f, 0.62f);
    box(s,  ROAD_HALF + 1.0f, 2.8f, 0, 0.3f, 2.8f, 0.3f, 0.55f, 0.55f, 0.62f);
    box(s, 0, 5.6f, 0, ROAD_HALF + 1.3f, 0.5f, 0.3f, 0.20f, 0.20f, 0.28f);
}

static void gantry_lamps(void) {
    const sample_t *s = &trk[3];
    int lit = countdown > 0 ? 3 - (countdown - 1) / TICK_HZ : 3;
    for (int k = 0; k < 3; k++) {
        float r = 0.15f, g = 0.05f;
        if (countdown > 0 && k < lit) r = 1.0f;
        if (countdown == 0) g = 1.0f;
        box(s, (k - 1) * 1.4f, 5.6f, -0.35f, 0.4f, 0.35f, 0.05f,
            2.0f + (countdown ? r : 0.1f), 2.0f + g, 2.05f);
    }
}

/* soft occlusion on the grass under each tree of segment i; places the trees
 * exactly as scenery() does */
static void tree_shade(int i) {
    static const float ring[8][2] = {
        { 1, 0 }, { 0.707f, 0.707f }, { 0, 1 }, { -0.707f, 0.707f },
        { -1, 0 }, { -0.707f, -0.707f }, { 0, -1 }, { 0.707f, -0.707f }
    };
    const float *g = maps[map_sel].ground;
    const float col[3] = { TAG_GRASS + g[0], g[1], g[2] };
    static const float mid_n[3] = { 0, 0.35f, 0 }, rim_n[3] = { 0, 1, 0 };
    if (i % 3 != 0) return;
    const sample_t *s = &trk[i], *next = &trk[(i + 1) % SAMPLES];
    float slope = (next->y - s->y) / seg_len;
    for (int side = -1; side <= 1; side += 2) {
        uint32_t h = hash_u((uint32_t)i * 2u + (uint32_t)(side + 1));
        float lat = side * (WALL_X * ROAD_HALF + 2.5f + (float)((h >> 8) % 11u));
        float rad = 2.4f * (0.8f + (float)((h >> 16) % 100u) * 0.006f);
        float at[3], p[8][3];
        road_point(s, lat, -0.03f, at);
        if (!has_tree(h) || !clear_of_road(at)) continue;
        for (int k = 0; k < 8; k++) {
            p[k][0] = at[0] + ring[k][0] * rad;
            p[k][2] = at[2] + ring[k][1] * rad;
            /* follow the hill along the track */
            p[k][1] = at[1] + slope * rad * (ring[k][0] * s->fx + ring[k][1] * s->fz);
        }
        for (int k = 0; k < 8; k++) {
            vert(at, mid_n, col); vert(p[k], rim_n, col); vert(p[(k + 1) & 7], rim_n, col);
        }
    }
}

/* flat things of one road segment: they receive shadows but cast none */
static void road_segment(int i) {
    const sample_t *a = &trk[i], *b = &trk[(i + 1) % SAMPLES];
    int light = (i / 2) & 1;

    /* grass, darkened in the crease at the foot of each barrier */
    float verge = WALL_X * ROAD_HALF + 14.0f, at = WALL_X * ROAD_HALF, edge = ROAD_HALF + 0.8f;
    for (int side = -1; side <= 1; side += 2) {
        float k = (float)side;
        grass_strip(a, b, k * edge,         k * (at - 1.8f), 1.0f, 1.0f);
        grass_strip(a, b, k * (at - 1.8f),  k * at,          1.0f, 0.5f);
        grass_strip(a, b, k * at,           k * (at + 1.8f), 0.5f, 1.0f);
        grass_strip(a, b, k * (at + 1.8f),  k * verge,       1.0f, 1.0f);
    }
    tree_shade(i);
    terrain_segment(i);

    /* asphalt in six ribbons; the two the tyres run on are worn darker. The
     * grain and patches come from the shader. */
    for (int l = 0; l < 6; l++) {
        float road = l == 2 || l == 3 ? 0.265f : 0.31f;
        strip(a, b, -ROAD_HALF + l * (ROAD_HALF / 3), -ROAD_HALF + (l + 1) * (ROAD_HALF / 3),
              0.0f, road, road, road + 0.015f);
    }

    float rr = light ? 0.92f : 0.82f, rg = light ? 0.90f : 0.10f;
    strip(a, b, -ROAD_HALF - 0.8f, -ROAD_HALF, 0.02f, rr, rg, rg);
    strip(a, b, ROAD_HALF, ROAD_HALF + 0.8f,   0.02f, rr, rg, rg);

    /* solid edge lines, dashed lane lines */
    strip(a, b, -ROAD_HALF + 0.15f, -ROAD_HALF + 0.4f, 0.03f, 0.85f, 0.85f, 0.82f);
    strip(a, b,  ROAD_HALF - 0.4f,   ROAD_HALF - 0.15f, 0.03f, 0.85f, 0.85f, 0.82f);
    if (light) {
        strip(a, b, -ROAD_HALF / 3 - 0.09f, -ROAD_HALF / 3 + 0.09f, 0.03f, 0.80f, 0.80f, 0.78f);
        strip(a, b,  ROAD_HALF / 3 - 0.09f,  ROAD_HALF / 3 + 0.09f, 0.03f, 0.80f, 0.80f, 0.78f);
    }
    if (i == 0) {
        for (int c = 0; c < 14; c++) {
            float w = (c & 1) ? 0.05f : 0.95f;
            strip(a, b, -ROAD_HALF + c, -ROAD_HALF + c + 1, 0.04f, w, w, w);
        }
    }
}

/* upright things of one segment: two-beam guardrail on posts, trees, gantry */
static void roadside(int i) {
    const sample_t *a = &trk[i], *b = &trk[(i + 1) % SAMPLES];
    for (int side = -1; side <= 1; side += 2) {
        float at = side * WALL_X * ROAD_HALF;
        wall(a, b, at, 0.40f, 0.62f, 0.66f, 0.69f, 0.74f);
        wall(a, b, at, 0.75f, 0.97f, 0.74f, 0.77f, 0.82f);
        if (!(i & 1)) box(a, at + side * 0.12f, 0.5f, 0, 0.09f, 0.52f, 0.09f, 0.30f, 0.31f, 0.34f);
    }
    shrubs(i);
    if (i == 3) gantry_frame();
}

static void flat_quad(float x0, float z0, float x1, float z1, float y, const float col[3]) {
    static const float up[3] = { 0, 1, 0 };
    float a[3] = { x0, y, z0 }, b[3] = { x1, y, z0 }, c[3] = { x1, y, z1 }, d[3] = { x0, y, z1 };
    face(a, b, c, d, up, col);
}

/* streets and ground of one block */
static void roam_ground(int i, int j) {
    static const float grass[3] = { TAG_GRASS + 0.23f, 0.39f, 0.13f };
    static const float road[3]  = { TAG_ROAD + 0.29f, 0.29f, 0.31f };
    static const float paint[3] = { 0.80f, 0.80f, 0.78f };
    float x0 = ROAM_X0 + i * ROAM_CELL, z0 = ROAM_Z0 + j * ROAM_CELL;
    float x1 = x0 + ROAM_CELL, z1 = z0 + ROAM_CELL, w = ROAM_ROAD;
    flat_quad(x0 + w, z0 + w, x1 - w, z1 - w, 0.0f, grass);
    flat_quad(x0, z0, x0 + w, z1, 0.0f, road);
    flat_quad(x1 - w, z0, x1, z1, 0.0f, road);
    flat_quad(x0 + w, z0, x1 - w, z0 + w, 0.0f, road);
    flat_quad(x0 + w, z1 - w, x1 - w, z1, 0.0f, road);
    for (float d = w + 2.0f; d < ROAM_CELL - w - 3.0f; d += 8.0f) {     /* centre lines */
        flat_quad(x0, z0 + d, x0 + 0.12f, z0 + d + 3.0f, 0.03f, paint);
        flat_quad(x1 - 0.12f, z0 + d, x1, z0 + d + 3.0f, 0.03f, paint);
        flat_quad(x0 + d, z0, x0 + d + 3.0f, z0 + 0.12f, 0.03f, paint);
        flat_quad(x0 + d, z1 - 0.12f, x0 + d + 3.0f, z1, 0.03f, paint);
    }
}

static void add_solid(float x, float z, float hx, float hz) {
    if (nsolids >= MAX_SOLIDS) return;
    solid_t s = { x, z, hx, hz };
    solids[nsolids++] = s;
}

static void roam_block(float x, float z, float hx, float height, float hz, const float col[3]) {
    sample_t o = { x, 0, z, 0, 1, 0 };
    box(&o, 0, height * 0.5f, 0, hx, height * 0.5f, hz, col[0], col[1], col[2]);
    add_solid(x, z, hx, hz);
}

/* what stands on one block: buildings, a park or a yard of crates */
static void roam_things(int i, int j) {
    static const float walls[4][3] = {
        { 0.72f, 0.42f, 0.30f }, { 0.62f, 0.66f, 0.72f }, { 0.80f, 0.72f, 0.52f }, { 0.42f, 0.55f, 0.66f }
    };
    static const float kerb[3] = { 0.55f, 0.55f, 0.60f }, crate[3] = { 0.62f, 0.44f, 0.20f };
    float x0 = ROAM_X0 + i * ROAM_CELL, z0 = ROAM_Z0 + j * ROAM_CELL;
    float cx = x0 + ROAM_CELL * 0.5f, cz = z0 + ROAM_CELL * 0.5f;
    uint32_t h = hash_u((uint32_t)(j * ROAM_NX + i) + 911u);
    int kind = (int)(h % 5u);                   /* 0,1 town  2,3 park  4 yard */

    for (int k = 0; k < 4; k++) {
        uint32_t r = hash_u(h + (uint32_t)k * 77u);
        float x = cx + ((k & 1) ? 11.0f : -11.0f), z = cz + ((k & 2) ? 11.0f : -11.0f);
        if (kind < 2) {
            float tall = 6.0f + (float)(r % 14u);
            roam_block(x, z, 6.0f + (float)((r >> 8) % 3u), tall,
                       6.0f + (float)((r >> 12) % 3u), walls[(r >> 4) % 4u]);
        } else if (kind < 4) {
            float at[3] = { x + (float)(r % 7u) - 3.0f, 0, z + (float)((r >> 8) % 7u) - 3.0f };
            if ((r >> 16) % 3u == 0)      pine(at, 1.0f, r >> 5);
            else if ((r >> 16) % 3u == 1) oak(at, 1.0f, r >> 5);
            else                          birch(at, 1.0f, r >> 5);
            add_solid(at[0], at[2], 0.4f, 0.4f);
        } else if (r % 4u != 0) {
            roam_block(x, z, 1.5f, 2.0f, 1.5f, crate);
        }
    }

    /* the wall round the town */
    float half = ROAM_CELL * 0.5f;
    if (i == 0)           roam_block(x0, cz, 0.5f, 1.6f, half, kerb);
    if (i == ROAM_NX - 1) roam_block(x0 + ROAM_CELL, cz, 0.5f, 1.6f, half, kerb);
    if (j == 0)           roam_block(cx, z0, half, 1.6f, 0.5f, kerb);
    if (j == ROAM_NZ - 1) roam_block(cx, z0 + ROAM_CELL, half, 1.6f, 0.5f, kerb);
}

/* grass, flowers, bushes and rocks in the parks */
static void roam_plants(int i, int j, int solid_things) {
    uint32_t h = hash_u((uint32_t)(j * ROAM_NX + i) + 911u);
    if (h % 5u != 2u && h % 5u != 3u) return;           /* not a park */
    float x0 = ROAM_X0 + i * ROAM_CELL + ROAM_ROAD + 1.5f;
    float z0 = ROAM_Z0 + j * ROAM_CELL + ROAM_ROAD + 1.5f;
    uint32_t span = (uint32_t)((ROAM_CELL - 2.0f * ROAM_ROAD - 3.0f) * 10.0f);
    int n = solid_things ? 14 : 300;
    for (int k = 0; k < n; k++) {
        uint32_t r = hash_u(h + (uint32_t)k * 13u + (solid_things ? 7001u : 3u));
        float at[3] = { x0 + (float)(r % span) * 0.1f, 0, z0 + (float)((r >> 10) % span) * 0.1f };
        if (solid_things) {
            if (k < 10) bush(at, 0.9f, r >> 5);
            else        rock(at, 0.6f, r >> 5);
        } else if (k < 230) tuft(at, r >> 16);
        else                flower(at, r >> 16);
    }
}

static void roam_world(void) {
    nsolids = 0;
    memset(chunks, 0, sizeof(chunks));
    static const int order[3] = { R_GROUND, R_CAST, R_DETAIL };
    for (int pass = 0; pass < 3; pass++)
        for (int j = 0; j < ROAM_NZ; j++)
            for (int i = 0; i < ROAM_NX; i++) {
                chunk_t *ch = &chunks[j * ROAM_NX + i];
                uint32_t start = nverts;
                if (pass == 0)      roam_ground(i, j);
                else if (pass == 1) { roam_things(i, j); roam_plants(i, j, 1); }
                else                roam_plants(i, j, 0);
                ch->first[order[pass]] = start;
                ch->count[order[pass]] = nverts - start;
                ch->x = ROAM_X0 + (i + 0.5f) * ROAM_CELL;
                ch->z = ROAM_Z0 + (j + 0.5f) * ROAM_CELL;
                ch->radius = ROAM_CELL * 0.75f;
            }
}

/* Fills the static buffer once: all the ground first, then all that stands on
 * it, each in track order so that neighbouring chunks are contiguous. */
static uint32_t build_static(vtx_t *out) {
    vtx_t *frame_buf = vbuf;
    vbuf = out;
    nverts = 0;
    vmax = MAX_STATIC;

    if (roam) roam_world();
    else for (int pass = 0; pass < R_COUNT; pass++)
        for (int c = 0; c < CHUNKS; c++) {
            chunk_t *ch = &chunks[c];
            int first = c * CHUNK_SEGS, end = first + CHUNK_SEGS;
            if (end > SAMPLES) end = SAMPLES;
            uint32_t start = nverts;
            for (int i = first; i < end; i++) {
                if (pass == R_GROUND)      road_segment(i);
                else if (pass == R_CAST)   roadside(i);
                else if (pass == R_DETAIL) ground_cover(i);
                else if (i % 3 == 0)       scenery(i, pass == R_FAR);
            }
            ch->first[pass] = start;
            ch->count[pass] = nverts - start;

            const sample_t *mid = &trk[(first + end) / 2];
            float half = (float)(end - first) * 0.5f * seg_len;
            ch->x = mid->x;
            ch->z = mid->z;
            ch->radius = half + TERRAIN_REACH + 4.0f;
        }

    uint32_t total = nverts;
    vbuf = frame_buf;
    vmax = MAX_VERTS;
    return total;
}

static void set_car_shade(int k, const sample_t *o, const float col[3]) {
    for (int m = 0; m < 3; m++) car_tint[k][m] = col[m];
    car_shade[k][0] = o->x;  car_shade[k][1] = o->z;
    car_shade[k][2] = o->fx; car_shade[k][3] = o->fz;
}

/* This frame's moving geometry: sky and ground, start lamps, then the cars. */
static void build_scene(void) {
    nverts = 0;

    sky();

    /* ground under everything, centred on the camera */
    {
        const float *g = maps[map_sel].ground;
        const float col[3] = { TAG_GRASS + g[0], g[1], g[2] }, up[3] = { 0, 1, 0 };
        float a[3] = { view_x - 350, -2.0f, view_z - 350 }, b[3] = { view_x + 350, -2.0f, view_z - 350 };
        float c[3] = { view_x + 350, -2.0f, view_z + 350 }, d[3] = { view_x - 350, -2.0f, view_z + 350 };
        face(a, b, c, d, up, col);
    }
    sky_verts = nverts;
    if (!roam) gantry_lamps();
    caster_start = nverts;

    for (int i = 0; i <= AI_COUNT; i++) {    /* cars not drawn: far away */
        car_shade[i][0] = car_shade[i][1] = 1.0e5f;
        car_shade[i][2] = 1.0f;
        car_shade[i][3] = 0.0f;
        car_tint[i][0] = car_tint[i][1] = car_tint[i][2] = car_tint[i][3] = 0.0f;
    }

    for (int i = 0; i < AI_COUNT; i++) {
        if (screen == SCR_SELECT || roam) break;        /* just your car */
        float ahead = track_gap(ai[i].dist, p_dist);
        if (screen == SCR_RACE && absf(ahead) > 250.0f) continue;
        if (screen == SCR_RACE && absf(cam_yaw) < 0.3f && ahead < -CAM_BACK + 3.0f) continue;
        sample_t o = car_frame(ai[i].dist, ai[i].x, 0);
        car(&o, ai[i].col, 0, 0, 0, 0, 0, wheel_phase(ai[i].dist),
            opt[O_DETAIL] && absf(ahead) < 35.0f, i % 3);
        set_car_shade(i, &o, ai[i].col);
    }

    if (screen == SCR_MENU || screen == SCR_SET) return;
    const float *mine = paints[paint_sel];
    sample_t o = roam ? roam_frame() : car_frame(p_dist, p_x, p_vx * 0.09f);
    if (screen == SCR_SELECT) { o.fx = cosf_(spin); o.fz = sinf_(spin); }
    float distance = roam ? roam_wheel_distance : p_dist;
    car(&o, mine, boosting && !use_compute, braking, wheel, body_roll,
        body_pitch, wheel_phase(distance), opt[O_DETAIL], 0);
    set_car_shade(AI_COUNT, &o, mine);
    if (use_compute) nitro_uniforms(&o);
}

/* The sun's view: a square of ground ahead of the car, snapped to whole texels
 * so that shadow edges do not crawl as it moves. Fills consts[16..27]. */
static void sun_uniforms(float *k, float cx, float cz) {
    /* towards the sun, then the map's two axes across it */
    static const float L[3] = { -0.3150f, 0.6157f, 0.7223f };    /* as in the shader */
    static const float U[3] = { 0.9167f, 0.0f, 0.3997f };
    static const float V[3] = { 0.2461f, 0.7880f, -0.5645f };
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

static void format_time(char *out, size_t n, int ticks) {
    int cs = ticks * 100 / TICK_HZ;
    snprintf(out, n, "%d:%02d.%02d", cs / 6000, (cs / 100) % 60, cs % 100);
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

/* The nitro flame's shaders and buffers. 0 on success; on failure the game
 * runs on without them. */
static int nitro_init(void) {
    if (gfx2d_compute_supported(&gfx) != 1) return -1;
    if (gfx2d_compute_shader_create(&gfx, racer_nitro_cs_umcs, sizeof(racer_nitro_cs_umcs),
                                    &shaders[SH_NITRO_CS]) ||
        gfx2d_gpu3d_shader_create(&gfx, GPU3D_STAGE_FRAGMENT, racer_nitro_fs_umcs,
                                  sizeof(racer_nitro_fs_umcs), &shaders[SH_NITRO_FS]))
        return -1;

    /* written and read by the GPU only: not CPU-mapped, so never copied */
    gfx2d_gpu3d_bo_desc_t d;
    memset(&d, 0, sizeof(d));
    d.size_bytes = (uint64_t)NITRO_VERTS * VTX_STRIDE;
    d.usage = GPU3D_BO_STORAGE | GPU3D_BO_VERTEX;
    d.placement = GPU3D_PLACE_SYSTEM;
    if (gfx2d_gpu3d_bo_create(&gfx, &d, &bos[BO_NITRO_VERTS], NULL)) return -1;

    void *p = NULL;
    if (gfx2d_compute_constants_create(&gfx, NITRO_CB, &bos[BO_NITRO_CONSTS], &p) || !p)
        return -1;
    nitro_consts = (float *)p;
    return 0;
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

/* ── HUD ──────────────────────────────────────────────────────────────── */
/* Four panels share one texture and each is its own quad on screen, so only
 * the pixels under a panel get blended. The FPS panel is last: hiding it is
 * just drawing six vertices fewer. */
enum { PANEL_RACE, PANEL_SPEED, PANEL_NITRO, PANEL_FPS,
       PANEL_TITLE, PANEL_MENU, PANEL_SET, PANEL_COUNT };
typedef struct {
    int tx, ty;     /* position in the texture */
    int w, h;
    int sx, sy;     /* position on screen */
} panel_t;
typedef struct { uint32_t *px; int w, h, stride; } canvas_t;

static panel_t   panels[PANEL_COUNT];
static uint32_t *dial_face;                     /* the parts that never move */
static float     dial_dir[DIAL_STEPS + 1][2];   /* needle direction, y down  */

/* what each panel currently shows, so unchanged ones are left alone */
static char     race_shown[128];
static int      speed_shown, nitro_shown, boost_shown;
static uint32_t fps_shown;

static canvas_t panel_canvas(int id) {
    const panel_t *p = &panels[id];
    canvas_t c;
    c.stride = (int)(hud_pitch / 4u);
    c.px = hud_px + (size_t)p->ty * (size_t)c.stride + p->tx;
    c.w = p->w;
    c.h = p->h;
    return c;
}

static void panel_dirty(int id) {
    const panel_t *p = &panels[id];
    gfx2d_gpu3d_bo_dirty(&gfx, bos[BO_HUD], (uint32_t)p->tx, (uint32_t)p->ty,
                         (uint32_t)(p->tx + p->w), (uint32_t)(p->ty + p->h));
}

static void fill(canvas_t c, int x, int y, int w, int h, uint32_t col) {
    for (int j = y < 0 ? 0 : y; j < y + h && j < c.h; j++)
        for (int i = x < 0 ? 0 : x; i < x + w && i < c.w; i++)
            c.px[j * c.stride + i] = col;
}

/* mix an opaque colour into a pixel by `cov` (0..1), for smooth edges */
static void blend_px(canvas_t c, int x, int y, uint32_t col, float cov) {
    if (x < 0 || y < 0 || x >= c.w || y >= c.h || cov <= 0.0f) return;
    uint32_t *d = &c.px[y * c.stride + x];
    uint32_t t = cov >= 1.0f ? 256u : (uint32_t)(cov * 256.0f);
    uint32_t out = 0;
    for (int shift = 0; shift < 32; shift += 8) {
        uint32_t a = (*d >> shift) & 255u, b = (col >> shift) & 255u;
        out |= ((a * (256u - t) + b * t) >> 8) << shift;
    }
    *d = out;
}

/* anti-aliased line with round ends; w0, w1 are the half widths */
static void line(canvas_t c, float x0, float y0, float x1, float y1,
                 float w0, float w1, uint32_t col) {
    float dx = x1 - x0, dy = y1 - y0, len2 = dx * dx + dy * dy;
    float pad = (w0 > w1 ? w0 : w1) + 1.0f;
    int lx = (int)((x0 < x1 ? x0 : x1) - pad), hx = (int)((x0 > x1 ? x0 : x1) + pad);
    int ly = (int)((y0 < y1 ? y0 : y1) - pad), hy = (int)((y0 > y1 ? y0 : y1) + pad);
    for (int y = ly; y <= hy; y++)
        for (int x = lx; x <= hx; x++) {
            float px = (float)x + 0.5f - x0, py = (float)y + 0.5f - y0;
            float t = len2 > 0 ? clampf((px * dx + py * dy) / len2, 0.0f, 1.0f) : 0.0f;
            float ex = px - dx * t, ey = py - dy * t;
            float half = w0 + (w1 - w0) * t;
            blend_px(c, x, y, col, half + 0.5f - sqrtf_(ex * ex + ey * ey));
        }
}

static void text(canvas_t c, int x, int y, const char *s, int scale, uint32_t col) {
    for (; *s; s++) {
        fnt_glyph_t *gl = fnt_get_glyph(font, (uint32_t)(unsigned char)*s);
        if (!gl) continue;
        for (int gy = 0; gy < (int)gl->bitmap_height; gy++)
            for (int gx = 0; gx < (int)gl->bitmap_width; gx++)
                if (fnt_get_pixel(gl, gx, gy))
                    fill(c, x + gx * scale, y + gy * scale, scale, scale, col);
        x += gl->width * scale;
    }
}

static void text_centred(canvas_t c, int cx, int cy, const char *s, int scale, uint32_t col) {
    text(c, cx - fnt_string_width(font, s) * scale / 2,
         cy - (int)font->header.glyph_height * scale / 2, s, scale, col);
}

/* Round face with a 270 degree scale: 0 bottom left, clockwise to bottom right. */
static void build_dial_face(void) {
    const float sweep = 1.5f * PI_F, step = sweep / DIAL_STEPS;
    const float cs = cosf_(step), sn = sinf_(step);
    float x = -0.70710678f, y = 0.70710678f;            /* 225 degrees on screen */
    for (int i = 0; i <= DIAL_STEPS; i++) {
        dial_dir[i][0] = x;
        dial_dir[i][1] = y;
        float nx = x * cs - y * sn;
        y = x * sn + y * cs;
        x = nx;
    }

    canvas_t c = { dial_face, DIAL, DIAL, DIAL };
    memset(dial_face, 0, (size_t)DIAL * DIAL * 4u);

    for (int py = 0; py < DIAL; py++)
        for (int px = 0; px < DIAL; px++) {
            float dx = (float)px + 0.5f - DIAL_C, dy = (float)py + 0.5f - DIAL_C;
            float d = sqrtf_(dx * dx + dy * dy);
            float cov = clampf(DIAL_R + 0.5f - d, 0.0f, 1.0f);
            if (cov <= 0.0f) continue;
            uint32_t a = (uint32_t)(cov * (float)(COL_PANEL >> 24));
            c.px[py * DIAL + px] = (a << 24) | (COL_PANEL & 0x00FFFFFFu);

            /* outer ring, open at the bottom; the last quarter is the red zone */
            if (dy > absf(dx)) continue;
            float ring = 2.0f - absf(d - (DIAL_R - 4.0f));
            int red = dy > -0.41421356f * dx && dx > 0;
            blend_px(c, px, py, red ? COL_RED : COL_GREY, ring);
        }

    /* a tick every 20 km/h, a long one and a number every 80 */
    for (int kmh = 0; kmh <= DIAL_MAX_KMH; kmh += 20) {
        int i = kmh * DIAL_STEPS / DIAL_MAX_KMH;
        float ux = dial_dir[i][0], uy = dial_dir[i][1];
        int major = kmh % 80 == 0;
        float in = major ? DIAL_R - 16.0f : DIAL_R - 12.0f, out = DIAL_R - 7.0f;
        uint32_t col = kmh >= 240 ? COL_RED : COL_WHITE;
        float half = major ? 1.2f : 0.6f;
        line(c, DIAL_C + ux * in, DIAL_C + uy * in, DIAL_C + ux * out, DIAL_C + uy * out,
             half, half, col);
        if (major) {
            char num[8];
            snprintf(num, sizeof(num), "%d", kmh);
            text_centred(c, DIAL_C + (int)(ux * (DIAL_R - 25.0f)),
                         DIAL_C + (int)(uy * (DIAL_R - 25.0f)), num, 1, COL_GREY);
        }
    }
    text_centred(c, DIAL_C, DIAL_C + 24, "KM/H", 1, COL_GREY);
}

static void draw_speed(int kmh) {
    canvas_t c = panel_canvas(PANEL_SPEED);
    for (int y = 0; y < DIAL; y++)
        memcpy(c.px + (size_t)y * c.stride, dial_face + (size_t)y * DIAL, DIAL * 4u);

    int i = (kmh * DIAL_STEPS + DIAL_MAX_KMH / 2) / DIAL_MAX_KMH;
    if (i > DIAL_STEPS) i = DIAL_STEPS;
    float ux = dial_dir[i][0], uy = dial_dir[i][1];
    line(c, DIAL_C - ux * 8.0f, DIAL_C - uy * 8.0f,
         DIAL_C + ux * (DIAL_R - 14.0f), DIAL_C + uy * (DIAL_R - 14.0f), 3.0f, 0.8f, COL_AMBER);
    line(c, DIAL_C, DIAL_C, DIAL_C, DIAL_C, 6.0f, 6.0f, COL_WHITE);      /* hub */

    char num[8];
    snprintf(num, sizeof(num), "%d", kmh);
    text_centred(c, DIAL_C, DIAL_C + 48, num, 2, COL_WHITE);
}

static void draw_nitro(int pct, int boost) {
    canvas_t c = panel_canvas(PANEL_NITRO);
    int gh = (int)font->header.glyph_height;
    uint32_t col = boost ? COL_BLUE : (pct < 20 ? COL_RED : COL_CYAN);

    fill(c, 0, 0, c.w, c.h, COL_PANEL);
    text(c, HUD_PAD, HUD_PAD / 2, "NITRO", 1, col);
    char num[8];
    snprintf(num, sizeof(num), "%d%%", pct);
    text(c, c.w - HUD_PAD - fnt_string_width(font, num), HUD_PAD / 2, num, 1, COL_WHITE);

    int lit = (pct * NITRO_SEGS + 99) / 100;
    int seg = (c.w - 2 * HUD_PAD) / NITRO_SEGS;
    for (int k = 0; k < NITRO_SEGS; k++)
        fill(c, HUD_PAD + k * seg + 1, gh + HUD_PAD, seg - 2, c.h - gh - 2 * HUD_PAD,
             k < lit ? col : COL_OFF);
}

/* the box hugs the text; the rest of the panel stays see-through */
static void draw_label(int id, const char *s) {
    canvas_t c = panel_canvas(id);
    fill(c, 0, 0, c.w, c.h, 0);
    fill(c, 0, 0, fnt_string_width(font, s) + 2 * HUD_PAD, c.h, COL_PANEL);
    text(c, HUD_PAD, HUD_PAD / 2, s, 1, COL_WHITE);
}

static void race_line(char *out, size_t n) {
    char t[16], best[16];
    format_time(t, sizeof(t), lap_ticks);
    format_time(best, sizeof(best), best_lap);
    if (roam)
        snprintf(out, n, "FREE ROAM   ENTER respawn   ESC menu%s", paused ? "   PAUSED" : "");
    else if (p_finished)
        snprintf(out, n, "%s  PLACE %d/%d  BEST LAP %s  - CLICK: AGAIN  RIGHT: MENU",
                 p_place == 1 ? "YOU WIN" : "FINISHED", p_place, AI_COUNT + 1, best);
    else
        snprintf(out, n, "LAP %d/%d   POS %d/%d   TIME %s   BEST %s%s",
                 cur_lap, LAPS, p_place, AI_COUNT + 1, t,
                 best_lap ? best : "-", paused ? "   PAUSED" : "");
}

/* Lays the panels out in the atlas (race bar on top, dial below it, nitro and
 * FPS stacked beside the dial) and on screen. */
static void hud_layout(int screen_w, int screen_h) {
    int gh = (int)font->header.glyph_height;
    int race_w = fnt_string_width(font, HUD_MAX_RACE);
    int end_w = fnt_string_width(font, HUD_MAX_END);
    if (end_w > race_w) race_w = end_w;

    panel_t *r = &panels[PANEL_RACE], *s = &panels[PANEL_SPEED];
    panel_t *n = &panels[PANEL_NITRO], *f = &panels[PANEL_FPS];
    r->w = race_w + 2 * HUD_PAD;                              r->h = gh + HUD_PAD;
    s->w = DIAL;                                              s->h = DIAL;
    n->w = NITRO_W;                                           n->h = gh + 10 + 2 * HUD_PAD;
    f->w = fnt_string_width(font, "FPS 9999") + 2 * HUD_PAD;  f->h = gh + HUD_PAD;

    r->tx = 0;            r->ty = 0;
    s->tx = 0;            s->ty = r->h + 1;
    n->tx = s->w + 1;     n->ty = s->ty;
    f->tx = n->tx;        f->ty = n->ty + n->h + 1;

    r->sx = HUD_MARGIN;                     r->sy = HUD_MARGIN;
    s->sx = screen_w - HUD_MARGIN - s->w;   s->sy = screen_h - HUD_MARGIN - s->h;
    n->sx = HUD_MARGIN;                     n->sy = screen_h - HUD_MARGIN - n->h;
    f->sx = screen_w - HUD_MARGIN - f->w;   f->sy = r->sy + r->h + 4;

    hud_w = (uint32_t)r->w;
    if ((uint32_t)(n->tx + n->w) > hud_w) hud_w = (uint32_t)(n->tx + n->w);
    if ((uint32_t)(f->tx + f->w) > hud_w) hud_w = (uint32_t)(f->tx + f->w);
    hud_h = (uint32_t)(s->ty + s->h);
    if ((uint32_t)(f->ty + f->h) > hud_h) hud_h = (uint32_t)(f->ty + f->h);

    panel_t *t = &panels[PANEL_TITLE], *m = &panels[PANEL_MENU];
    t->w = m->w = screen_w < 600 ? screen_w : 600;
    t->h = 5 * gh + 30;                     m->h = 120;
    t->tx = m->tx = 0;
    t->ty = (int)hud_h + 1;                 m->ty = t->ty + t->h + 1;
    t->sx = m->sx = (screen_w - t->w) / 2;
    t->sy = 24;                             m->sy = screen_h - m->h - 16;
    panel_t *o = &panels[PANEL_SET];
    o->w = t->w;                            o->h = 320;
    o->tx = 0;                              o->ty = m->ty + m->h + 1;
    o->sx = t->sx;                          o->sy = (screen_h - o->h) / 2;
    if ((uint32_t)t->w > hud_w) hud_w = (uint32_t)t->w;
    hud_h = (uint32_t)(o->ty + o->h);
}

/* clear the atlas and force every panel to draw on the first update */
static void hud_reset(void) {
    memset(hud_px, 0, (size_t)hud_pitch * hud_tex_h);
    build_dial_face();
    race_shown[0] = 0;
    speed_shown = nitro_shown = boost_shown = -1;
    fps_shown = 0xFFFFFFFFu;
    menu_dirty = 1;
    gfx2d_gpu3d_bo_dirty(&gfx, bos[BO_HUD], 0, 0, hud_tex_w, hud_tex_h);
}

/* big leaning letters, coloured from `top` to `bottom` */
static void title_text(canvas_t c, int cx, int y, const char *str, int scale,
                       uint32_t top, uint32_t bottom) {
    int gh = (int)font->header.glyph_height;
    int x = cx - (fnt_string_width(font, str) * scale + gh * scale / 4) / 2;
    for (; *str; str++) {
        fnt_glyph_t *gl = fnt_get_glyph(font, (uint32_t)(unsigned char)*str);
        if (!gl) continue;
        for (int gy = 0; gy < (int)gl->bitmap_height; gy++) {
            uint32_t col = gy < (int)gl->bitmap_height / 2 ? top : bottom;
            int lean = (gh - gy) * scale / 4;
            for (int gx = 0; gx < (int)gl->bitmap_width; gx++)
                if (fnt_get_pixel(gl, gx, gy)) {
                    int px = x + gx * scale + lean, py = y + gy * scale;
                    fill(c, px + 5, py + 5, scale, scale, 0xC0000000u);   /* shadow */
                    fill(c, px, py, scale, scale, col);
                }
        }
        x += gl->width * scale;
    }
}

/* a parallelogram, for the buttons and stripes */
static void slant(canvas_t c, int x, int y, int w, int h, uint32_t col) {
    for (int j = 0; j < h; j++) fill(c, x + (h - j) / 3, y + j, w, 1, col);
}

/* map name between two arrows, and its outline with the start marked */
static void draw_map_picker(canvas_t c) {
    int mid = c.w / 2;
    fill(c, mid - 180, 0, 360, c.h, COL_PANEL);
    slant(c, mid - 176, 3, 30, 26, hot == HOT_MAP_PREV ? 0xF0E02828u : COL_OFF);
    slant(c, mid + 138, 3, 30, 26, hot == HOT_MAP_NEXT ? 0xF0E02828u : COL_OFF);
    text_centred(c, mid - 157, 16, "<", 2, COL_WHITE);
    text_centred(c, mid + 157, 16, ">", 2, COL_WHITE);
    text_centred(c, mid, 16, maps[map_sel].name, 2, COL_AMBER);

    float x0 = trk[0].x, x1 = x0, z0 = trk[0].z, z1 = z0;
    for (int i = 1; i < SAMPLES; i++) {
        if (trk[i].x < x0) x0 = trk[i].x;
        if (trk[i].x > x1) x1 = trk[i].x;
        if (trk[i].z < z0) z0 = trk[i].z;
        if (trk[i].z > z1) z1 = trk[i].z;
    }
    /* z across the panel, which is wider than it is tall */
    float high = (float)(c.h - 42), kx = 260.0f / (z1 - z0), kz = high / (x1 - x0);
    float k = kx < kz ? kx : kz;
    float ox = (float)mid - (z0 + z1) * 0.5f * k;
    float oy = 34.0f + high * 0.5f - (x0 + x1) * 0.5f * k;
    for (int i = 0; i < SAMPLES; i += 2) {
        const sample_t *a = &trk[i], *b = &trk[(i + 2) % SAMPLES];
        line(c, ox + a->z * k, oy + a->x * k, ox + b->z * k, oy + b->x * k,
             2.0f, 2.0f, COL_WHITE);
    }
    line(c, ox + trk[0].z * k, oy + trk[0].x * k, ox + trk[0].z * k, oy + trk[0].x * k,
         4.5f, 4.5f, COL_RED);
}

static void draw_menus(void) {
    canvas_t t = panel_canvas(PANEL_TITLE), m = panel_canvas(PANEL_MENU);
    int mid = t.w / 2;
    fill(t, 0, 0, t.w, t.h, 0);
    fill(m, 0, 0, m.w, m.h, 0);

    if (screen == SCR_MENU) {
        title_text(t, mid, 0, "RACER 3D", 5, COL_AMBER, COL_RED);
        slant(t, mid - 200, t.h - 20, 270, 6, COL_RED);
        slant(t, mid + 80, t.h - 20, 70, 6, COL_WHITE);
        slant(t, mid + 160, t.h - 20, 30, 6, COL_WHITE);
        static const char *items[4] = { "PLAY", "FREE ROAM", "SETTINGS", "QUIT" };
        for (int i = 0; i < 4; i++) {
            int y = 1 + i * 27, on = i == menu_item;
            slant(m, mid - 110, y, 220, 24, on ? 0xF0E02828u : COL_PANEL);
            if (on) slant(m, mid - 128, y, 10, 24, COL_AMBER);
            text_centred(m, mid + 6, y + 12, items[i], 1, on ? COL_WHITE : COL_GREY);
        }
        text_centred(m, mid, 112, "UP / DOWN  choose     ENTER  select", 1, COL_WHITE);
    } else {
        draw_map_picker(t);
        slant(m, mid - 130, 0, 260, 34, COL_PANEL);
        text_centred(m, mid, 17, paint_names[paint_sel], 2, COL_WHITE);
        for (int i = 0; i < COLOURS; i++) {
            const float *p = paints[i];
            uint32_t col = 0xFF000000u | ((uint32_t)(p[0] * 255) << 16) |
                           ((uint32_t)(p[1] * 255) << 8) | (uint32_t)(p[2] * 255);
            int x = mid - COLOURS * 22 + i * 44, on = i == paint_sel;
            if (on) slant(m, x - 3, 45, 42, 36, COL_WHITE);
            slant(m, x, 48, 36, 30, col);
        }
        slant(m, mid - 160, 83, 120, 20, hot == HOT_BACK ? 0xF0E02828u : COL_PANEL);
        text_centred(m, mid - 97, 93, "BACK", 1, COL_WHITE);
        slant(m, mid + 40, 83, 120, 20, hot == HOT_RACE ? 0xF0E02828u : 0xF0902020u);
        text_centred(m, mid + 103, 93, "RACE", 1, COL_WHITE);
        text_centred(m, mid, 112, "UP / DOWN  map   LEFT / RIGHT  colour   ENTER  race",
                     1, COL_WHITE);
    }
    panel_dirty(PANEL_TITLE);
    panel_dirty(PANEL_MENU);
}

static const char *key_label(int code) {
    static char one[2];
    if (code == ' ') return "SPACE";
    if (code < 0x100) { one[0] = (char)(code >= 'a' && code <= 'z' ? code - 32 : code); return one; }
    return "SPECIAL KEY";
}

static void draw_settings(void) {
    canvas_t c = panel_canvas(PANEL_SET);
    int mid = c.w / 2;
    static const char *tabs[3] = { "AUDIO", "GRAPHICS", "CONTROLS" };
    static const char *aa[3] = { "Off", "FXAA fast", "FXAA smooth" };
    fill(c, 0, 0, c.w, c.h, 0);
    fill(c, 30, 0, c.w - 60, c.h, 0xD0101018u);
    title_text(c, mid, 6, "SETTINGS", 2, COL_AMBER, COL_RED);
    for (int i = 0; i < 3; i++) {
        int x = mid - 225 + i * 155;
        slant(c, x, 46, 135, 26, i == tab ? 0xF0E02828u : COL_OFF);
        if (i == tab && row < 0) slant(c, x, 73, 135, 3, COL_AMBER);
        text_centred(c, x + 72, 59, tabs[i], 1, COL_WHITE);
    }
    for (int r = 0; r < tab_rows[tab]; r++) {
        int y = SETTINGS_ROW_Y + r * SETTINGS_ROW_STEP, on = r == row;
        char val[32] = "";
        const char *name;
        if (tab == 2) {
            name = r < BINDS ? bind_name[r] : "Reset to defaults";
            if (r < BINDS)
                snprintf(val, sizeof(val), "%s", on && binding ? "press a key..." : key_label(bind[r]));
        } else {
            int o = tab_first[tab] + r, v = opt[o];
            name = opt_name[o];
            if (o <= O_FX)        snprintf(val, sizeof(val), "<  %d  >", v);
            else if (o == O_AA)   snprintf(val, sizeof(val), "<  %s  >", aa[v]);
            else if (o == O_DETAIL) snprintf(val, sizeof(val), "<  %s  >", v ? "High" : "Low");
            else if (o == O_DIST) snprintf(val, sizeof(val), "<  %s  >", v ? "Far" : "Near");
            else                  snprintf(val, sizeof(val), "<  %s  >", v ? "On" : "Off");
        }
        if (on) slant(c, 45, y, c.w - 100, 24, 0x90E02828u);
        text(c, 70, y + 4, name, 1, on ? COL_WHITE : COL_GREY);
        text_centred(c, c.w - 160, y + 12, val, 1, on ? COL_AMBER : COL_WHITE);
    }
    slant(c, mid - 60, 274, 120, 22, hot == HOT_BACK ? 0xF0E02828u : COL_OFF);
    text_centred(c, mid + 4, 285, "BACK", 1, COL_WHITE);
    text_centred(c, mid, c.h - 14, tab == 2
                 ? "ENTER rebind    arrows always drive too    ESC back"
                 : "UP / DOWN  choose    LEFT / RIGHT  change    ESC  back", 1, COL_CYAN);
    panel_dirty(PANEL_SET);
}

static void hud_update(void) {
    if (screen != SCR_RACE && menu_dirty) {
        if (screen == SCR_SET) draw_settings();
        else                   draw_menus();
        menu_dirty = 0;
    }
    char s[128];
    race_line(s, sizeof(s));
    if (strcmp(s, race_shown) != 0) {
        strcpy(race_shown, s);
        draw_label(PANEL_RACE, s);
        panel_dirty(PANEL_RACE);
    }

    int kmh = (int)(absf(p_speed) / MAX_SPEED * 240.0f);
    if (kmh != speed_shown) {
        speed_shown = kmh;
        draw_speed(kmh);
        panel_dirty(PANEL_SPEED);
    }

    int pct = (int)(nitro * 100.0f);
    if (pct != nitro_shown || boosting != boost_shown) {
        nitro_shown = pct;
        boost_shown = boosting;
        draw_nitro(pct, boosting);
        panel_dirty(PANEL_NITRO);
    }

    if (opt[O_FPS] && fps_value != fps_shown) {
        fps_shown = fps_value;
        if (fps_value) snprintf(s, sizeof(s), "FPS %u", fps_value > 9999u ? 9999u : fps_value);
        else           strcpy(s, "FPS --");
        draw_label(PANEL_FPS, s);
        panel_dirty(PANEL_FPS);
    }
}

/* one (x, y, u, v) quad per panel, in clip space */
static void build_hud_quads(float *out, uint32_t w, uint32_t h) {
    static const float corner[6][2] = {
        {0, 0}, {1, 0}, {1, 1}, {0, 0}, {1, 1}, {0, 1}
    };
    for (int i = 0; i < PANEL_COUNT; i++) {
        const panel_t *p = &panels[i];
        for (uint32_t k = 0; k < 6; k++) {
            float cx = corner[k][0] * (float)p->w, cy = corner[k][1] * (float)p->h;
            *out++ = ((float)p->sx + cx) / (float)w * 2.0f - 1.0f;
            *out++ = 1.0f - ((float)p->sy + cy) / (float)h * 2.0f;
            *out++ = ((float)p->tx + cx) / (float)hud_tex_w;
            *out++ = ((float)p->ty + cy) / (float)hud_tex_h;
        }
    }
    for (uint32_t k = 0; k < 6; k++) {          /* whole screen, for FXAA */
        *out++ = corner[k][0] * 2.0f - 1.0f;
        *out++ = 1.0f - corner[k][1] * 2.0f;
        *out++ = corner[k][0];
        *out++ = corner[k][1];
    }
}

static void emit_draw(uint32_t first, uint32_t count) {
    if (!count) return;
    emit(GPU3D_CMD_HDR(GPU3D_OP_DRAW, 4));
    emit(GPU3D_TOPO_TRIANGLE_LIST);
    emit(count);
    emit(first);
}

/* Draws one kind of range from the chosen chunks, joining neighbours. */
static void emit_chunks(const uint8_t *on, int kind) {
    uint32_t first = 0, count = 0;
    for (int c = 0; c < CHUNKS; c++) {
        if (!on[c]) continue;
        uint32_t f = chunks[c].first[kind];
        uint32_t n = chunks[c].count[kind];
        if (count && first + count == f) { count += n; continue; }
        emit_draw(first, count);
        first = f;
        count = n;
    }
    emit_draw(first, count);
}

static void emit_vertex_buffer(uint32_t bo) {
    emit(GPU3D_CMD_HDR(GPU3D_OP_SET_VERTEX_BUFFER, 5));
    emit(0); emit(bo); emit(0); emit(VTX_STRIDE);
}

static void emit_shaders(uint32_t vs, uint32_t fs) {
    emit(GPU3D_CMD_HDR(GPU3D_OP_BIND_SHADER, 3));
    emit(GPU3D_STAGE_VERTEX); emit(vs);
    emit(GPU3D_CMD_HDR(GPU3D_OP_BIND_SHADER, 3));
    emit(GPU3D_STAGE_FRAGMENT); emit(fs);
}

static void emit_target(uint32_t color, uint32_t depth, uint32_t w, uint32_t h,
                        float r, float g, float b) {
    emit(GPU3D_CMD_HDR(GPU3D_OP_SET_RENDER_TARGETS, 7));
    emit(1);
    emit(color); emit(GPU3D_NO_BO); emit(GPU3D_NO_BO); emit(GPU3D_NO_BO);
    emit(depth);

    emit(GPU3D_CMD_HDR(GPU3D_OP_SET_VIEWPORT, 7));
    emit(fbits(0.0f)); emit(fbits(0.0f));
    emit(fbits((float)w)); emit(fbits((float)h));
    emit(fbits(0.0f)); emit(fbits(1.0f));

    emit(GPU3D_CMD_HDR(GPU3D_OP_CLEAR, 8));
    emit(GPU3D_CLEAR_COLOR | GPU3D_CLEAR_DEPTH);
    emit(fbits(r)); emit(fbits(g)); emit(fbits(b)); emit(fbits(1.0f));
    emit(fbits(1.0f)); emit(0);
}

/* The whole frame: compute, shadow pass, scene, flame, HUD. Rebuilt each time,
 * as the visible batches change. */
static void build_stream(uint32_t w, uint32_t h, const uint8_t *seen,
                         const uint8_t *shaded) {
    stream_len = 0;
    int postprocess = opt[O_AA] ||
                      (opt[O_MOTION_BLUR] && screen == SCR_RACE);

    /* first of all, compute builds this frame's flame vertices */
    if (use_compute) {
        emit(GPU3D_CMD_HDR(GPU3D_OP_SET_STORAGE_BUFFER, 6));
        emit(0); emit(BO_NITRO_VERTS); emit(0); emit(NITRO_VERTS * VTX_STRIDE);
        emit(GPU3D_STORAGE_WRITE);
        emit(GPU3D_CMD_HDR(GPU3D_OP_SET_CONSTANT_BUFFER, 6));
        emit(GPU3D_STAGE_COMPUTE); emit(0); emit(BO_NITRO_CONSTS); emit(0); emit(NITRO_CB);
        emit(GPU3D_CMD_HDR(GPU3D_OP_BIND_SHADER, 3));
        emit(GPU3D_STAGE_COMPUTE); emit(SH_NITRO_CS);
        emit(GPU3D_CMD_HDR(GPU3D_OP_DISPATCH, 4));
        emit(NITRO_PARTS / 64u); emit(1); emit(1);
    }

    emit(GPU3D_CMD_HDR(GPU3D_OP_SET_RASTER, 5));
    emit(GPU3D_CULL_NONE); emit(0); emit(0); emit(0);

    emit(GPU3D_CMD_HDR(GPU3D_OP_SET_BLEND, 9));
    emit(0);
    emit(GPU3D_BLEND_ONE); emit(GPU3D_BLEND_ZERO); emit(GPU3D_BLEND_OP_ADD);
    emit(GPU3D_BLEND_ONE); emit(GPU3D_BLEND_ZERO); emit(GPU3D_BLEND_OP_ADD);
    emit(0xF);

    emit(GPU3D_CMD_HDR(GPU3D_OP_SET_DEPTH_STENCIL, 5));
    emit(1); emit(1); emit(GPU3D_CMP_LESS); emit(0);

    /* pos (loc 0), normal (loc 1), colour (loc 2) in one buffer */
    emit(GPU3D_CMD_HDR(GPU3D_OP_SET_VERTEX_LAYOUT, 14));
    emit(3);
    emit(0); emit(0);                      emit(GPU3D_FMT_R32G32B32_FLOAT); emit(0);
    emit(0); emit(3u * sizeof(float));     emit(GPU3D_FMT_R32G32B32_FLOAT); emit(1);
    emit(0); emit(6u * sizeof(float));     emit(GPU3D_FMT_R32G32B32_FLOAT); emit(2);

    emit(GPU3D_CMD_HDR(GPU3D_OP_SET_CONSTANT_BUFFER, 6));
    emit(GPU3D_STAGE_VERTEX); emit(0); emit(BO_CONSTS); emit(0);
    emit(SCENE_CB);

    /* 1: from the sun. Cleared to "far away". */
    emit_target(BO_SHADOW, BO_SHADOW_Z, SHADOW_DIM, SHADOW_DIM, 1.0f, 1.0f, 0.0f);
    emit_shaders(SH_SHADOW_VS, SH_SHADOW_FS);
    emit_vertex_buffer(BO_STATIC);
    if (opt[O_SHADOW]) {
        emit_chunks(shaded, R_CAST);
        emit_chunks(shaded, R_TREES);
        emit_vertex_buffer(BO_VERTS);
        emit_draw(caster_start, nverts - caster_start);
    }

    /* 2: the scene */
    emit_target(postprocess ? BO_SCENE : BO_COLOR, BO_DEPTH, w, h,
                0.02f, 0.02f, 0.06f);

    emit(GPU3D_CMD_HDR(GPU3D_OP_SET_SAMPLER, 6));
    emit(0);
    emit(GPU3D_FILTER_NEAREST); emit(GPU3D_FILTER_NEAREST);
    emit(GPU3D_WRAP_CLAMP); emit(GPU3D_WRAP_CLAMP);
    emit(GPU3D_CMD_HDR(GPU3D_OP_SET_TEXTURE, 4));
    emit(GPU3D_STAGE_FRAGMENT); emit(0); emit(BO_SHADOW);
    emit(GPU3D_CMD_HDR(GPU3D_OP_SET_SAMPLER, 6));
    emit(1);
    emit(GPU3D_FILTER_LINEAR); emit(GPU3D_FILTER_LINEAR);
    emit(GPU3D_WRAP_REPEAT); emit(GPU3D_WRAP_REPEAT);
    emit(GPU3D_CMD_HDR(GPU3D_OP_SET_TEXTURE, 4));
    emit(GPU3D_STAGE_FRAGMENT); emit(1); emit(BO_CLOUDS);
    emit(GPU3D_CMD_HDR(GPU3D_OP_SET_SAMPLER, 6));
    emit(2);
    emit(GPU3D_FILTER_LINEAR); emit(GPU3D_FILTER_LINEAR);
    emit(GPU3D_WRAP_REPEAT); emit(GPU3D_WRAP_REPEAT);
    emit(GPU3D_CMD_HDR(GPU3D_OP_SET_TEXTURE, 4));
    emit(GPU3D_STAGE_FRAGMENT); emit(2); emit(BO_SURFACE);
    emit(GPU3D_CMD_HDR(GPU3D_OP_SET_CONSTANT_BUFFER, 6));
    emit(GPU3D_STAGE_FRAGMENT); emit(0); emit(BO_CONSTS); emit(0);
    emit(SCENE_CB);

    emit_shaders(SH_VS, SH_FS);
    emit_vertex_buffer(BO_STATIC);      /* near things first: less overdraw */
    uint8_t close[CHUNKS], distant[CHUNKS], cover[CHUNKS];
    for (int c = 0; c < CHUNKS; c++) {
        const chunk_t *ch = &chunks[c];
        float dx = ch->x - view_x, dz = ch->z - view_z, d2 = dx * dx + dz * dz;
        float lod = opt[O_DETAIL] ? TREE_LOD_DIST : TREE_LOD_DIST * 0.6f;
        float near = GRASS_DIST + (roam ? ch->radius :
                     ch->radius - TERRAIN_REACH + WALL_X * ROAD_HALF + 18.0f) * 0.5f;
        close[c]   = seen[c] && d2 < lod * lod;
        distant[c] = seen[c] && !close[c];
        cover[c]   = seen[c] && opt[O_DETAIL] && d2 < near * near;
    }
    emit_chunks(close, R_TREES);
    emit_chunks(seen, R_CAST);
    emit_chunks(cover, R_DETAIL);
    emit_chunks(distant, R_FAR);
    emit_chunks(seen, R_GROUND);
    emit_vertex_buffer(BO_VERTS);
    emit_draw(sky_verts, nverts - sky_verts);
    emit_draw(0, sky_verts);

    /* the flame: added onto the scene, hidden by what is in front of it but
     * not writing depth, so its particles need no sorting */
    if (use_compute && flame_power > 0.01f) {
        emit(GPU3D_CMD_HDR(GPU3D_OP_SET_DEPTH_STENCIL, 5));
        emit(1); emit(0); emit(GPU3D_CMP_LESS); emit(0);

        emit(GPU3D_CMD_HDR(GPU3D_OP_SET_BLEND, 9));
        emit(1);
        emit(GPU3D_BLEND_ONE);  emit(GPU3D_BLEND_ONE); emit(GPU3D_BLEND_OP_ADD);
        emit(GPU3D_BLEND_ZERO); emit(GPU3D_BLEND_ONE); emit(GPU3D_BLEND_OP_ADD);
        emit(0xF);

        emit_vertex_buffer(BO_NITRO_VERTS);
        emit(GPU3D_CMD_HDR(GPU3D_OP_BIND_SHADER, 3));
        emit(GPU3D_STAGE_FRAGMENT); emit(SH_NITRO_FS);
        emit_draw(0, NITRO_VERTS);
    }

    /* full screen and HUD passes: no depth test, their own layout */
    emit(GPU3D_CMD_HDR(GPU3D_OP_SET_DEPTH_STENCIL, 5));
    emit(0); emit(0); emit(GPU3D_CMP_ALWAYS); emit(0);

    emit(GPU3D_CMD_HDR(GPU3D_OP_SET_VERTEX_LAYOUT, 10));
    emit(2);
    emit(0); emit(0);                      emit(GPU3D_FMT_R32G32_FLOAT); emit(0);
    emit(0); emit(2u * sizeof(float));     emit(GPU3D_FMT_R32G32_FLOAT); emit(1);

    emit(GPU3D_CMD_HDR(GPU3D_OP_SET_VERTEX_BUFFER, 5));
    emit(0); emit(BO_HUD_VERTS); emit(0); emit(HUD_STRIDE);

    /* post-process the scene before drawing the HUD */
    if (postprocess) {
        emit_target(BO_COLOR, BO_DEPTH, w, h, 0.0f, 0.0f, 0.0f);
        emit(GPU3D_CMD_HDR(GPU3D_OP_SET_BLEND, 9));
        emit(0);
        emit(GPU3D_BLEND_ONE); emit(GPU3D_BLEND_ZERO); emit(GPU3D_BLEND_OP_ADD);
        emit(GPU3D_BLEND_ONE); emit(GPU3D_BLEND_ZERO); emit(GPU3D_BLEND_OP_ADD);
        emit(0xF);
        emit(GPU3D_CMD_HDR(GPU3D_OP_SET_SAMPLER, 6));
        emit(0);
        emit(GPU3D_FILTER_LINEAR); emit(GPU3D_FILTER_LINEAR);
        emit(GPU3D_WRAP_CLAMP); emit(GPU3D_WRAP_CLAMP);
        emit(GPU3D_CMD_HDR(GPU3D_OP_SET_TEXTURE, 4));
        emit(GPU3D_STAGE_FRAGMENT); emit(0); emit(BO_SCENE);
        emit_shaders(SH_HUD_VS, SH_FXAA);
        emit_draw(6u * PANEL_COUNT, 6);
        emit(GPU3D_CMD_HDR(GPU3D_OP_SET_SAMPLER, 6));
        emit(0);
        emit(GPU3D_FILTER_NEAREST); emit(GPU3D_FILTER_NEAREST);
        emit(GPU3D_WRAP_CLAMP); emit(GPU3D_WRAP_CLAMP);
    }

    emit(GPU3D_CMD_HDR(GPU3D_OP_SET_BLEND, 9));
    emit(1);
    emit(GPU3D_BLEND_SRC_ALPHA); emit(GPU3D_BLEND_INV_SRC_ALPHA); emit(GPU3D_BLEND_OP_ADD);
    emit(GPU3D_BLEND_ONE);       emit(GPU3D_BLEND_INV_SRC_ALPHA); emit(GPU3D_BLEND_OP_ADD);
    emit(0xF);

    emit(GPU3D_CMD_HDR(GPU3D_OP_SET_TEXTURE, 4));
    emit(GPU3D_STAGE_FRAGMENT); emit(0); emit(BO_HUD);

    emit_shaders(SH_HUD_VS, SH_HUD_FS);
    if (screen == SCR_RACE) {
        emit_draw(0, 6u * (opt[O_FPS] ? PANEL_FPS + 1 : PANEL_FPS));
    } else {
        if (screen == SCR_SET) emit_draw(6u * PANEL_SET, 6);
        else                   emit_draw(6u * PANEL_TITLE, 12);
        if (opt[O_FPS]) emit_draw(6u * PANEL_FPS, 6);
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
static int              shared_surface;
static uint32_t         fb_bo[2];
static uint32_t        *fb_px[2];
static uint32_t         fb_pitch[2];
static uint64_t         fb_size[2];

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
    if (mice)    { munmap(mice, (size_t)mice_size); mice = NULL; }
    if (win_buf) { munmap(win_buf, (size_t)win_size); win_buf = NULL; }
}

static int fail(const char *what, int rc) {
    printf("racer3d: %s (%d)\n", what, rc);
    ra_close();
    window_close();
    gfx2d_close(&gfx);      /* also releases every BO and shader */
    return 1;
}

/* Maps a (new) pixel segment for our window. */
static int map_window(const char *name, uint64_t size) {
    int fd = shm_open(name, O_RDWR, 0, 0);
    if (fd < 0) return -1;
    uint32_t *p = (uint32_t *)mmap(NULL, (size_t)size, PROT_R | PROT_W, MAP_SHARED, fd);
    close(fd);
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
    uint32_t new_color = 0, new_depth = 0, new_scene = 0;
    uint32_t new_fb_bo[2] = {0, 0};
    uint32_t *new_fb_px[2] = {NULL, NULL};
    uint32_t new_fb_pitch[2] = {0, 0};
    uint64_t new_fb_size[2] = {0, 0};
    int rc;

    rc = make_image(w, h, GPU3D_FMT_D32_FLOAT, GPU3D_BO_DEPTH_STENCIL,
                    &new_depth);
    if (rc) goto failed;
    rc = make_image(w, h, GPU3D_FMT_B8G8R8A8_UNORM,
                    GPU3D_BO_SAMPLED | GPU3D_BO_RENDER_TARGET, &new_scene);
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
        uint32_t old_color = bos[BO_COLOR];
        uint32_t old_depth = bos[BO_DEPTH];
        uint32_t old_scene = bos[BO_SCENE];
        bos[BO_DEPTH] = new_depth;
        bos[BO_SCENE] = new_scene;
        if (shared_surface) {
            bos[BO_COLOR] = new_color;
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
            }
            bos[BO_COLOR] = fb_bo[0];
        }
        gfx2d_gpu3d_bo_destroy(&gfx, old_depth);
        gfx2d_gpu3d_bo_destroy(&gfx, old_scene);
    }
    return 0;

failed:
    discard_render_target(new_color, NULL, 0);
    discard_render_target(new_depth, NULL, 0);
    discard_render_target(new_scene, NULL, 0);
    for (int i = 0; i < 2; i++)
        discard_render_target(new_fb_bo[i], new_fb_px[i], new_fb_size[i]);
    return rc;
}

/* ── input ────────────────────────────────────────────────────────────── */
enum { ACT_NONE, ACT_GAS, ACT_BRAKE, ACT_LEFT, ACT_RIGHT, ACT_NITRO, ACT_COUNT };
static uint8_t held[ACT_COUNT];
static uint8_t sc_action[512];  /* releases carry no ascii, so remember by scancode */
static int     want_quit;

/* what a key is called in the bindings: its character, else its keycode */
static int key_code(const KeyboardEventData *k) {
    char a = k->ascii;
    if (k->keycode == KEY_SPACE) return ' ';
    if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
    return a >= ' ' && a < 127 ? a : 0x100 | (int)k->keycode;
}

static int arrow(const KeyboardEventData *k) {
    if (k->keycode == KEY_ARROW_UP)    return ACT_GAS;
    if (k->keycode == KEY_ARROW_DOWN)  return ACT_BRAKE;
    if (k->keycode == KEY_ARROW_LEFT)  return ACT_LEFT;
    if (k->keycode == KEY_ARROW_RIGHT) return ACT_RIGHT;
    return ACT_NONE;
}

static int classify(const KeyboardEventData *k) {
    static const int acts[BINDS] = { ACT_GAS, ACT_BRAKE, ACT_LEFT, ACT_RIGHT, ACT_NITRO };
    for (int i = 0; i < BINDS; i++)
        if (key_code(k) == bind[i]) return acts[i];
    return arrow(k);
}

/* menus keep fixed keys, whatever the driving keys are */
static int menu_dir(const KeyboardEventData *k) {
    int c = key_code(k);
    if (c == 'w') return ACT_GAS;
    if (c == 's') return ACT_BRAKE;
    if (c == 'a') return ACT_LEFT;
    if (c == 'd') return ACT_RIGHT;
    return c == ' ' ? ACT_NITRO : arrow(k);
}

static void apply_audio(void) {
    ra_vol_master = opt[O_MASTER] / 10.0f;
    ra_vol_engine = opt[O_ENGINE] / 10.0f;
    ra_vol_fx     = opt[O_FX] / 10.0f;
    ra_mute       = !opt[O_SOUND];
}

/* a list of numbers as one registry string, and back */
static void list_format(char *out, size_t size, const int *v, int n) {
    size_t at = 0;
    for (int i = 0; i < n && at < size; i++)
        at += (size_t)snprintf(out + at, size - at, i ? " %d" : "%d", v[i]);
}

static int list_parse(const char *s, int *v, int n) {
    int count = 0;
    while (count < n) {
        while (*s == ' ') s++;
        if (*s < '0' || *s > '9') break;
        int x = 0;
        while (*s >= '0' && *s <= '9' && x < 100000) x = x * 10 + (*s++ - '0');
        v[count++] = x;
    }
    return count;
}

static char saved_opt[128], saved_bind[64], saved_map[16];     /* what the registry holds */

static void cfg_load(void) {
    config_file_t reg;
    if (reg_open(&reg) == 0) {
        int v[O_COUNT], n;
        if (GetStringValue(CFG_KEY, "options", &reg, saved_opt, sizeof(saved_opt)) == 0) {
            n = list_parse(saved_opt, v, O_COUNT);
            for (int i = 0; i < n; i++)
                if (v[i] <= opt_max[i]) opt[i] = v[i];
        }
        if (GetStringValue(CFG_KEY, "controls", &reg, saved_bind, sizeof(saved_bind)) == 0) {
            n = list_parse(saved_bind, v, BINDS);
            for (int i = 0; i < n; i++)
                if (v[i] > 0) bind[i] = v[i];
        }
        if (GetStringValue(CFG_KEY, "map", &reg, saved_map, sizeof(saved_map)) == 0 &&
            list_parse(saved_map, v, 1) == 1 && v[0] < MAP_COUNT)
            map_sel = v[0];
        CloseFile(&reg);
    }
    apply_audio();
}

/* writes go through regsvc, and only when something changed */
static void cfg_save_value(const char *name, const int *v, int n, char *saved, size_t size) {
    static reg_shm_t *svc;              /* one connection per process */
    char now[128];
    list_format(now, sizeof(now), v, n);
    if (strcmp(now, saved) == 0) return;
    if (!svc) svc = reg_attach();
    int rc = reg_set_value(svc, CFG_KEY, name, now);
    if (rc) printf("racer3d: could not save %s to the registry (%d)\n", name, rc);
    else    strlcpy(saved, now, size);
}

static void cfg_save(void) {
    cfg_save_value("options", opt, O_COUNT, saved_opt, sizeof(saved_opt));
    cfg_save_value("controls", bind, BINDS, saved_bind, sizeof(saved_bind));
    cfg_save_value("map", &map_sel, 1, saved_map, sizeof(saved_map));
}

static void release_all_keys(void) {
    memset(held, 0, sizeof(held));
    memset(sc_action, 0, sizeof(sc_action));
    f3_down = 0;
    f4_down = 0;
    cam_drag = 0;
}

static void go_to(int next) {
    screen = next;
    if (next != SCR_RACE) roam = 0;
    cam_yaw = cam_lift = 0;
    menu_dirty = 1;
    hot = HOT_NONE;
    want_pointing = 0;
    release_all_keys();
    reset_race();
    if (next == SCR_SELECT) { p_dist = 40.0f; spin = 2.4f; }
}

static void change_option(int move) {
    int o = tab_first[tab] + row, v = opt[o] + move;
    if (opt_max[o] < 10) v = (v + opt_max[o] + 1) % (opt_max[o] + 1);   /* wraps */
    if (v >= 0 && v <= opt_max[o]) opt[o] = v;
    apply_audio();
    if (tab == 0) ra_beep(660.0f, 0.10f, 0, 0.30f);     /* hear the level */
}

static void pick_paint(int sel) {
    paint_sel = sel;
    reset_race();                   /* repaints the AI */
    p_dist = 40.0f;
    menu_dirty = 1;
}

/* the main loop rebuilds the track once the GPU is done with the old one */
static void change_map(int move) {
    map_sel = (map_sel + MAP_COUNT + move) % MAP_COUNT;
    menu_dirty = 1;
}

static void menu_choose(void) {
    if (menu_item == 3) want_quit = 1;
    else if (menu_item == 2) { tab = 0; row = -1; go_to(SCR_SET); }
    else if (menu_item == 1) { roam = 1; go_to(SCR_RACE); }
    else go_to(SCR_SELECT);
}

static void settings_key(const KeyboardEventData *k) {
    int act = menu_dir(k), n = tab_rows[tab];
    if (binding) {
        int c = key_code(k);
        binding = 0;
        if (k->keycode == KEY_ESCAPE || k->keycode == KEY_ENTER || k->keycode == KEY_F3 ||
            k->keycode == KEY_F4 || arrow(k) || c == 'p' || c == 'm') return;
        for (int i = 0; i < BINDS; i++)
            if (bind[i] == c) bind[i] = bind[row];      /* swap, never double up */
        bind[row] = c;
        return;
    }
    if (k->keycode == KEY_ESCAPE) { cfg_save(); go_to(SCR_MENU); return; }
    if (act == ACT_GAS)   row = row < 0 ? n - 1 : row - 1;
    if (act == ACT_BRAKE) row = row >= n - 1 ? -1 : row + 1;
    int move = act == ACT_RIGHT ? 1 : (act == ACT_LEFT ? -1 : 0);
    if (row < 0) {
        tab = (tab + 3 + move) % 3;
    } else if (tab == 2) {
        if (k->keycode != KEY_ENTER) return;
        if (row < BINDS) binding = 1;
        else memcpy(bind, bind_def, sizeof(bind));
    } else if (move) {
        change_option(move);
    }
}

static void menu_key(const KeyboardEventData *k) {
    int act = menu_dir(k);
    int ok = k->keycode == KEY_ENTER || act == ACT_NITRO;
    menu_dirty = 1;
    if (screen == SCR_SET) {
        settings_key(k);
    } else if (screen == SCR_MENU) {
        if (act == ACT_GAS)   menu_item = (menu_item + 3) % 4;
        if (act == ACT_BRAKE) menu_item = (menu_item + 1) % 4;
        if (k->keycode == KEY_ESCAPE) want_quit = 1;
        else if (ok) menu_choose();
    } else {
        int move = act == ACT_RIGHT ? 1 : (act == ACT_LEFT ? COLOURS - 1 : 0);
        if (move) pick_paint((paint_sel + move) % COLOURS);
        if (act == ACT_GAS)   change_map(-1);
        if (act == ACT_BRAKE) change_map(1);
        if (k->keycode == KEY_ESCAPE) go_to(SCR_MENU);
        else if (ok) go_to(SCR_RACE);
    }
}

/* is (x, y) inside a rectangle given in panel coordinates? */
static int over(int id, int x, int y, int rx, int ry, int rw, int rh) {
    x -= panels[id].sx + rx;
    y -= panels[id].sy + ry;
    return x >= 0 && x < rw && y >= 0 && y < rh;
}

static void mouse_race(int click, int back) {
    if (p_finished) {
        if (click) reset_race();
        if (back) go_to(SCR_MENU);
    } else if (paused) {
        if (click) paused = 0;
        if (back) go_to(SCR_MENU);
    } else if (back) {
        paused = 1;
    }
}

static void mouse_menu(int x, int y, int click) {
    int mid = panels[PANEL_MENU].w / 2;
    for (int i = 0; i < 4; i++) {
        if (!over(PANEL_MENU, x, y, mid - 120, 1 + i * 27, 240, 26)) continue;
        want_pointing = 1;
        if (menu_item != i) { menu_item = i; menu_dirty = 1; }
        if (click) menu_choose();
        return;
    }
}

static void mouse_setup(int x, int y, int click) {
    int mid = panels[PANEL_MENU].w / 2, now = HOT_NONE;
    if (over(PANEL_TITLE, x, y, mid - 176, 3, 40, 28))      now = HOT_MAP_PREV;
    else if (over(PANEL_TITLE, x, y, mid + 138, 3, 40, 28)) now = HOT_MAP_NEXT;
    else if (over(PANEL_MENU, x, y, mid - 157, 83, 123, 20)) now = HOT_BACK;
    else if (over(PANEL_MENU, x, y, mid + 43, 83, 123, 20))  now = HOT_RACE;
    int paint = -1;
    for (int i = 0; i < COLOURS; i++)
        if (over(PANEL_MENU, x, y, mid - COLOURS * 22 + i * 44, 45, 44, 36)) paint = i;
    if (paint >= 0) now = HOT_PAINT;
    if (now != hot) { hot = now; menu_dirty = 1; }
    want_pointing = now != HOT_NONE;
    if (!click) return;
    if (now == HOT_MAP_PREV)      change_map(-1);
    else if (now == HOT_MAP_NEXT) change_map(1);
    else if (now == HOT_BACK)     go_to(SCR_MENU);
    else if (now == HOT_RACE)     go_to(SCR_RACE);
    else if (now == HOT_PAINT)    pick_paint(paint);
}

static void mouse_settings(int x, int y, int click) {
    int w = panels[PANEL_SET].w, mid = w / 2;
    int back = over(PANEL_SET, x, y, mid - 60, 274, 128, 22);
    if ((back ? HOT_BACK : HOT_NONE) != hot) { hot = back ? HOT_BACK : HOT_NONE; menu_dirty = 1; }
    want_pointing = back;
    if (click) { binding = 0; menu_dirty = 1; }
    if (back) {
        if (click) { cfg_save(); go_to(SCR_MENU); }
        return;
    }
    for (int i = 0; i < 3; i++) {
        if (!over(PANEL_SET, x, y, mid - 225 + i * 155, 46, 143, 27)) continue;
        want_pointing = 1;
        if (click) { tab = i; row = -1; }
        return;
    }
    for (int r = 0; r < tab_rows[tab]; r++) {
        int row_y = SETTINGS_ROW_Y + r * SETTINGS_ROW_STEP;
        if (!over(PANEL_SET, x, y, 45, row_y, w - 92, SETTINGS_ROW_STEP)) continue;
        want_pointing = 1;
        if (!binding && row != r) { row = r; menu_dirty = 1; }
        if (!click) return;
        row = r;
        if (tab == 2) {
            if (r < BINDS) binding = 1;
            else memcpy(bind, bind_def, sizeof(bind));
        } else if (over(PANEL_SET, x, y, w - 260, row_y, 213, SETTINGS_ROW_STEP)) {
            /* left half of the value lowers it, right half raises it */
            change_option(over(PANEL_SET, x, y, w - 260, row_y, 100,
                               SETTINGS_ROW_STEP) ? -1 : 1);
        }
        return;
    }
}

/* right button: a drag turns the camera, a click without one pauses */
static void mouse_camera(const wm_mouse_event_t *e) {
    if (e->type == WM_MOUSE_DOWN && (e->changed & WM_MBTN_RIGHT)) {
        cam_drag = 1;
        drag_x = e->x; drag_y = e->y; drag_dist = 0;
    } else if (cam_drag && (e->type == WM_MOUSE_MOVE || e->type == WM_MOUSE_UP)) {
        int dx = e->x - drag_x, dy = e->y - drag_y;
        drag_x = e->x; drag_y = e->y;
        drag_dist += (dx < 0 ? -dx : dx) + (dy < 0 ? -dy : dy);
        if (drag_dist > 5) {            /* ignore the wobble of a plain click */
            cam_yaw += (float)dx * 0.01f;
            if (cam_yaw >  PI_F) cam_yaw -= 2.0f * PI_F;
            if (cam_yaw < -PI_F) cam_yaw += 2.0f * PI_F;
            cam_lift = clampf(cam_lift + (float)dy * 0.004f, -0.12f, 0.6f);
        }
        if (!(e->buttons & WM_MBTN_RIGHT)) {
            cam_drag = 0;
            if (drag_dist <= 5) mouse_race(0, 1);
        }
    }
}

static void poll_mouse(void) {
    wm_mouse_event_t e;
    while (mice && wm_mouse_ring_pop(mice, &e)) {
        int click = e.type == WM_MOUSE_DOWN && (e.changed & WM_MBTN_LEFT);
        int back  = e.type == WM_MOUSE_DOWN && (e.changed & WM_MBTN_RIGHT);
        if (screen == SCR_RACE) {
            if (click) mouse_race(1, 0);
            mouse_camera(&e);
            continue;
        }
        if (back && screen != SCR_MENU) {
            if (screen == SCR_SET) { binding = 0; cfg_save(); }
            go_to(SCR_MENU);
            continue;
        }
        if (e.type == WM_MOUSE_WHEEL) {
            int step = e.wheel > 0 ? -1 : 1;
            if (screen == SCR_SELECT) change_map(step);
            else if (screen == SCR_MENU) { menu_item = (menu_item + 4 + step) % 4; menu_dirty = 1; }
            continue;
        }
        if (e.type != WM_MOUSE_MOVE && !click) continue;
        want_pointing = 0;
        if (screen == SCR_MENU)        mouse_menu(e.x, e.y, click);
        else if (screen == SCR_SELECT) mouse_setup(e.x, e.y, click);
        else                           mouse_settings(e.x, e.y, click);
    }
    if (want_pointing != pointing) {        /* a hand over anything clickable */
        pointing = want_pointing;
        wm_set_cursor(mb, win_id, pointing ? WM_CURSOR_HAND : WM_CURSOR_POINTER);
    }
}

static void poll_input(void) {
    KeyboardEventData k;
    int released;
    while (keys && wm_key_ring_pop_ex(keys, &k, &released)) {
        uint32_t idx = ((uint32_t)k.scancode | (k.is_extended ? 0x100u : 0u)) & 511u;
        if (released) {
            if (k.keycode == KEY_F3) f3_down = 0;
            if (k.keycode == KEY_F4) f4_down = 0;
            int act = sc_action[idx] ? sc_action[idx] : classify(&k);
            if (act) held[act] = 0;
            sc_action[idx] = 0;
            continue;
        }
        if ((k.ascii == 'm' || k.ascii == 'M') && !binding) {
            opt[O_SOUND] = !opt[O_SOUND];
            menu_dirty = 1;
            apply_audio();
        }
        if (k.keycode == KEY_F3 && !f3_down) {      /* ignore typematic repeats */
            f3_down = 1;
            opt[O_FPS] = !opt[O_FPS];
        }
        if (k.keycode == KEY_F4 && !f4_down) {      /* anti-aliasing on/off */
            f4_down = 1;
            opt[O_AA] = opt[O_AA] ? 0 : 2;
        }
        if (screen != SCR_RACE) {
            if (binding || (k.keycode != KEY_F3 && k.keycode != KEY_F4)) menu_key(&k);
            continue;
        }
        if (k.keycode == KEY_ESCAPE) { go_to(SCR_MENU); continue; }
        if (k.keycode == KEY_ENTER)  reset_race();
        if ((k.ascii == 'p' || k.ascii == 'P') && !p_finished) paused = !paused;
        int act = classify(&k);
        if (act) { held[act] = 1; sc_action[idx] = (uint8_t)act; }
    }
}

static int wanted_world(void) { return roam ? MAP_COUNT : map_sel; }

static void load_map(vtx_t *out) {
    if (!roam) {
        build_track();
        build_lakes();
    }
    uint32_t n = build_static(out);
    if (n >= MAX_STATIC) printf("racer3d: static buffer full, scenery is cut off\n");
    gfx2d_gpu3d_bo_dirty(&gfx, bos[BO_STATIC], 0, 0, n * VTX_STRIDE, 1);
    map_loaded = wanted_world();
}

int md_main(long argc, char **argv) {
    (void)argc; (void)argv;

    gfx2d_info_t info;
    gfx2d_gpu3d_caps_t caps;

    if (gfx2d_open(&gfx) != 0) {
        printf("racer3d: cannot open the display device\n");
        return 1;
    }
    int rc = gfx2d_get_info(&gfx, &info);
    if (rc) return fail("cannot query the display", rc);
    if (!(info.caps & GPU_CAP_3D)) return (gpu3d_popup_report(&gfx, "Racer 3D", "display has no 3D pipeline", 0), fail("display has no 3D pipeline", 0));
    rc = gfx2d_gpu3d_get_caps(&gfx, &caps);
    if (rc) return (gpu3d_popup_report(&gfx, "Racer 3D", "no 3D backend", 0), fail("no 3D backend", rc));
    if (!(caps.flags & GPU3D_CAPF_PROGRAMMABLE) || !(caps.flags & GPU3D_CAPF_DEPTH))
        return (gpu3d_popup_report(&gfx, "Racer 3D", "backend lacks shaders or depth", 0), fail("backend lacks shaders or depth", 0));

    /* the render target is exactly the window's content area */
    uint32_t w = WIN_W, h = WIN_H;
    if (w > caps.max_texture_dim) w = caps.max_texture_dim;
    if (h > caps.max_texture_dim) h = caps.max_texture_dim;

    rc = gfx2d_gpu3d_shader_create(&gfx, GPU3D_STAGE_VERTEX, racer_vs_umcs,
                                   sizeof(racer_vs_umcs), &shaders[SH_VS]);
    if (rc) return (gpu3d_popup_report(&gfx, "Racer 3D", "vertex shader rejected", 0), fail("vertex shader rejected", rc));
    rc = gfx2d_gpu3d_shader_create(&gfx, GPU3D_STAGE_FRAGMENT, racer_fs_umcs,
                                   sizeof(racer_fs_umcs), &shaders[SH_FS]);
    if (rc) return (gpu3d_popup_report(&gfx, "Racer 3D", "fragment shader rejected", 0), fail("fragment shader rejected", rc));
    rc = gfx2d_gpu3d_shader_create(&gfx, GPU3D_STAGE_VERTEX, hud_vs_umcs,
                                   sizeof(hud_vs_umcs), &shaders[SH_HUD_VS]);
    if (rc) return (gpu3d_popup_report(&gfx, "Racer 3D", "hud vertex shader rejected", 0), fail("hud vertex shader rejected", rc));
    rc = gfx2d_gpu3d_shader_create(&gfx, GPU3D_STAGE_FRAGMENT, hud_fs_umcs,
                                   sizeof(hud_fs_umcs), &shaders[SH_HUD_FS]);
    if (rc) return (gpu3d_popup_report(&gfx, "Racer 3D", "hud fragment shader rejected", 0), fail("hud fragment shader rejected", rc));
    rc = gfx2d_gpu3d_shader_create(&gfx, GPU3D_STAGE_VERTEX, racer_shadow_vs_umcs,
                                   sizeof(racer_shadow_vs_umcs), &shaders[SH_SHADOW_VS]);
    if (rc) return (gpu3d_popup_report(&gfx, "Racer 3D", "shadow vertex shader rejected", 0), fail("shadow vertex shader rejected", rc));
    rc = gfx2d_gpu3d_shader_create(&gfx, GPU3D_STAGE_FRAGMENT, racer_shadow_fs_umcs,
                                   sizeof(racer_shadow_fs_umcs), &shaders[SH_SHADOW_FS]);
    if (rc) return (gpu3d_popup_report(&gfx, "Racer 3D", "shadow fragment shader rejected", 0), fail("shadow fragment shader rejected", rc));

    rc = gfx2d_gpu3d_shader_create(&gfx, GPU3D_STAGE_FRAGMENT, racer_fxaa_fs_umcs,
                                   sizeof(racer_fxaa_fs_umcs), &shaders[SH_FXAA]);
    if (rc) return (gpu3d_popup_report(&gfx, "Racer 3D", "anti-aliasing shader rejected", 0), fail("anti-aliasing shader rejected", rc));

    font = load_font(FONT_PRIMARY);
    if (!font) font = load_font(FONT_FALLBACK);
    if (!font) return fail("cannot load a font", 0);
    hud_layout((int)w, (int)h);
    hud_tex_w = hud_w;
    hud_tex_h = hud_h;
    dial_face = (uint32_t *)malloc((size_t)DIAL * DIAL * 4u);
    if (!dial_face) return fail("out of memory", 0);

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

    rc = make_buffer((PANEL_COUNT + 1) * 6u * HUD_STRIDE, GPU3D_BO_VERTEX | GPU3D_BO_DIRTY_TRACKED,
                     &bos[BO_HUD_VERTS], &hvb);
    if (rc) return fail("hud vertex buffer", rc);
    hud_vbuf = (float *)hvb;
    rc = make_buffer((uint64_t)MAX_VERTS * VTX_STRIDE, GPU3D_BO_VERTEX | GPU3D_BO_DIRTY_TRACKED,
                     &bos[BO_VERTS], &vb);
    if (rc) return fail("vertex buffer", rc);
    vbuf = (vtx_t *)vb;
    rc = make_buffer(SCENE_CB, GPU3D_BO_CONSTANT, &bos[BO_CONSTS], &cb);
    if (rc) return fail("constant buffer", rc);
    rc = make_image(w, h, GPU3D_FMT_D32_FLOAT, GPU3D_BO_DEPTH_STENCIL, &bos[BO_DEPTH]);
    if (rc) return fail("depth buffer", rc);

    void *sb = NULL;
    rc = make_buffer((uint64_t)MAX_STATIC * VTX_STRIDE, GPU3D_BO_VERTEX | GPU3D_BO_DIRTY_TRACKED,
                     &bos[BO_STATIC], &sb);
    if (rc) return fail("static vertex buffer", rc);
    if (SHADOW_DIM > caps.max_texture_dim) return fail("textures too small for shadows", 0);
    rc = make_image(SHADOW_DIM, SHADOW_DIM, GPU3D_FMT_B8G8R8A8_UNORM,
                    GPU3D_BO_SAMPLED | GPU3D_BO_RENDER_TARGET, &bos[BO_SHADOW]);
    if (rc) return fail("shadow map", rc);
    rc = make_image(SHADOW_DIM, SHADOW_DIM, GPU3D_FMT_D32_FLOAT, GPU3D_BO_DEPTH_STENCIL,
                    &bos[BO_SHADOW_Z]);
    if (rc) return fail("shadow depth buffer", rc);

    void *clouds = NULL;
    uint32_t cloud_pitch = 0;
    td.width = td.height = CLOUD_DIM;
    rc = gfx2d_gpu3d_bo_create(&gfx, &td, &bos[BO_CLOUDS], NULL);
    if (rc) return fail("cloud texture", rc);
    rc = gfx2d_gpu3d_bo_map(&gfx, bos[BO_CLOUDS], &clouds, NULL, &cloud_pitch);
    if (rc || !clouds) return fail("cloud texture map", rc);
    make_clouds((uint32_t *)clouds, cloud_pitch);
    gfx2d_gpu3d_bo_dirty(&gfx, bos[BO_CLOUDS], 0, 0, CLOUD_DIM, CLOUD_DIM);

    void *surface = NULL;
    uint32_t surface_pitch = 0;
    rc = gfx2d_gpu3d_bo_create(&gfx, &td, &bos[BO_SURFACE], NULL);
    if (rc) return fail("surface texture", rc);
    rc = gfx2d_gpu3d_bo_map(&gfx, bos[BO_SURFACE], &surface, NULL, &surface_pitch);
    if (rc || !surface) return fail("surface texture map", rc);
    make_surface((uint32_t *)surface, surface_pitch);
    gfx2d_gpu3d_bo_dirty(&gfx, bos[BO_SURFACE], 0, 0, CLOUD_DIM, CLOUD_DIM);

    /* Prefer handing the finished render target straight to a GPU compositor;
     * if it refuses, fall back to two CPU-mapped targets for overlapped copy. */
    rc = make_image(w, h, GPU3D_FMT_B8G8R8A8_UNORM,
                    GPU3D_BO_SAMPLED | GPU3D_BO_RENDER_TARGET, &bos[BO_COLOR]);
    if (rc) return fail("render target", rc);

    rc = make_image(w, h, GPU3D_FMT_B8G8R8A8_UNORM,
                    GPU3D_BO_SAMPLED | GPU3D_BO_RENDER_TARGET, &bos[BO_SCENE]);
    if (rc) return fail("anti-aliasing target", rc);

    use_compute = nitro_init() == 0;
    if (!use_compute) printf("racer3d: no GPU compute, using the simple nitro flame\n");

    build_hud_quads((float *)hvb, w, h);
    gfx2d_gpu3d_bo_dirty(&gfx, bos[BO_HUD_VERTS], 0, 0, (PANEL_COUNT + 1) * 6u * HUD_STRIDE, 1);
    hud_reset();

    /* connect to mdw and open the resizable game window */
    mb = wm_ipc_connect(3000);
    if (!mb) return fail("mdw never came up - start the window manager first", 0);

    wm_request_t req;
    wm_response_t resp;
    memset(&req, 0, sizeof(req));
    req.cmd = WM_CMD_CREATE;
    req.w = (uint32_t)w;
    req.h = (uint32_t)h;
    req.flags = WM_FLAG_KEY_RELEASES;
    req.pid = (uint32_t)getpid();
    strcpy(req.title, "Racer 3D");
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
            if (rc) return fail("render target map", rc);
        }
        bos[BO_COLOR] = fb_bo[0];
    }

    cfg_load();                     /* first: it says which map was last used */
    build_sky_dirs();
    load_map((vtx_t *)sb);
    reset_race();
    ra_open();

    float aspect = (float)w / (float)h;
    float *consts = (float *)cb;

    uint64_t last = time_ms(), next_poll = last, hud_at = 0, prev_fence = 0;
    uint64_t fps_at = last;
    uint32_t fps_frames = 0;
    int acc = 0, minimized = 0, focused = 1;
    int fallback_cur = 0, fallback_have_prev = 0;

    while (!want_quit) {
        uint64_t now = time_ms();
        poll_input();
        poll_mouse();

        if (now >= next_poll) {
            int old_w = win_w, old_h = win_h;
            int poll_rc = window_poll(&minimized, &focused);
            if (poll_rc == 0) break;
            if (poll_rc < 0) return fail("cannot remap resized window", -1);
            if (win_w != old_w || win_h != old_h) {
                if (win_w <= 0 || win_h <= 0 ||
                    (uint32_t)win_w > caps.max_texture_dim ||
                    (uint32_t)win_h > caps.max_texture_dim)
                    return fail("window exceeds GPU texture limits", 0);
                if (prev_fence) {
                    rc = gfx2d_gpu3d_fence_wait(&gfx, prev_fence, 10000);
                    if (rc) return fail("render failed during resize", rc);
                    prev_fence = 0;
                }
                w = (uint32_t)win_w;
                h = (uint32_t)win_h;
                rc = resize_render_targets(w, h);
                if (rc) return fail("cannot resize render targets", rc);
                aspect = (float)w / (float)h;
                hud_layout(win_w, win_h);
                build_hud_quads(hud_vbuf, w, h);
                gfx2d_gpu3d_bo_dirty(&gfx, bos[BO_HUD_VERTS], 0, 0,
                                     (PANEL_COUNT + 1) * 6u * HUD_STRIDE, 1);
                hud_reset();
                fallback_cur = 0;
                fallback_have_prev = 0;
            }
            if (!focused) {
                release_all_keys();
                if (!p_finished && countdown < 3 * TICK_HZ) paused = 1;
            }
            next_poll = now + 250u;
        }

        uint64_t dt = now - last;
        last = now;
        if (dt > 100) dt = 100;
        if (minimized) { fps_at = now; fps_frames = 0; yield(); continue; }

        /* the last frame must be done before its buffers are rewritten */
        if (prev_fence) {
            rc = gfx2d_gpu3d_fence_wait(&gfx, prev_fence, 10000);  /* never hang */
            if (rc) return fail("render failed", rc);
            prev_fence = 0;
        }

        if (wanted_world() != map_loaded) {
            load_map((vtx_t *)sb);
            reset_race();
            if (screen == SCR_SELECT) p_dist = 40.0f;
        }

        acc += (int)dt * TICK_HZ;
        while (acc >= 1000) {
            if (!cam_drag) { cam_yaw *= 0.90f; cam_lift *= 0.90f; }
            if (screen == SCR_RACE) {
                step(held[ACT_GAS], held[ACT_BRAKE], held[ACT_LEFT], held[ACT_RIGHT], held[ACT_NITRO]);
            } else if (screen != SCR_SELECT) {  /* the AI race behind the title */
                step_ai();
                if (ai[AI_COUNT - 1].dist > track_len * (LAPS - 1)) reset_race();
                orbit += 0.12f * DT;
                if (orbit > 2.0f * PI_F) orbit -= 2.0f * PI_F;
            } else {
                spin += 0.8f * DT;
                if (spin > 2.0f * PI_F) spin -= 2.0f * PI_F;
            }
            acc -= 1000;
        }

        ra_state_t snd = {
            .speed = clampf(absf(p_speed) / (MAX_SPEED * 1.3f), 0.0f, 1.0f),
            .squeal = squeal,
            .throttle = held[ACT_GAS] && !p_finished,
            .boosting = boosting,
            .rumble = rumble && !scraping,
            .scrape = scraping,
            .lights = screen != SCR_RACE ? 0 :
                      countdown > 0 ? 3 - (countdown - 1) / TICK_HZ : 4,
            .lap = cur_lap,
            .finished = p_finished,
            .paused = paused || screen != SCR_RACE,
            .menu = screen != SCR_RACE,
            .hits = hits,
        };
        ra_update(&snd);

        /* chase camera: straight behind the car, heading a little up the road */
        sample_t me = car_frame(p_dist, cam_x, 0);
        sample_t ahead = track_at(p_dist + 6.0f);
        view_fx = ahead.fx;
        view_fz = ahead.fz;
        float back = CAM_BACK, up = CAM_UP;
        if (roam) {
            me = roam_frame();
            view_fx = cam_fx;
            view_fz = cam_fz;
        }
        view_pitch = CAM_PITCH;
        if (screen == SCR_RACE) {
            float cs = cosf_(cam_yaw), sn = sinf_(cam_yaw), fx = view_fx;
            view_fx = fx * cs + view_fz * sn;
            view_fz = view_fz * cs - fx * sn;
            view_pitch += cam_lift;
            up += cam_lift * back;
        }
        if (roam) {
            while (back > 2.0f && blocked(me.x - view_fx * back, me.z - view_fz * back, 0.3f))
                back -= 0.5f;           /* stay out of the walls */
        }
        if (screen == SCR_MENU || screen == SCR_SET) {  /* circle a car in the pack */
            p_dist = ai[3].dist;
            me = car_frame(p_dist, ai[3].x * 0.3f, 0);   /* stay near mid-road */
            view_fx = cosf_(orbit);
            view_fz = sinf_(orbit);
            back = 9.0f; up = 3.1f;             /* inside the barriers */
        } else if (screen == SCR_SELECT) {  /* close up */
            me = car_frame(p_dist, 0, 0);
            view_fx = ahead.fx;
            view_fz = ahead.fz;
            back = 6.2f; up = 2.15f;
        }
        view_x = me.x - view_fx * back;
        view_z = me.z - view_fz * back;
        view_y = me.y + up;
        sky_wind = (float)(uint32_t)(now % 300000u) / 300000.0f;
        build_scene();

        /* the view widens with speed (60 to 70 degrees) and shakes on rough
         * ground or under nitro */
        float fast = clampf(p_speed / (MAX_SPEED * 1.3f), 0.0f, 1.0f);
        float half_fov = PI_F / 6.0f + 0.09f * fast * fast;
        float focal = cosf_(half_fov) / sinf_(half_fov);
        float shake = 0.0f;
        if (!paused && (rumble || boosting))
            shake = (noise01((uint32_t)now) - 0.5f) * (rumble ? 0.14f : 0.05f);

        consts[0] = view_x;           consts[1] = view_y + shake;
        consts[2] = view_z;
        /* cam.w is unused by the scene shaders and carries blur strength here. */
        consts[3] = opt[O_MOTION_BLUR] && screen == SCR_RACE && !paused
                  ? clampf(absf(p_speed) / (MAX_SPEED * 1.3f), 0.0f, 1.0f) : 0.0f;
        consts[4] = view_fx;          consts[5] = view_fz;       consts[6] = (float)opt[O_REFLECT];  consts[7] = (float)opt[O_AA];
        consts[8] = cosf_(view_pitch); consts[9] = sinf_(view_pitch);
        consts[10] = focal / aspect;  consts[11] = focal;
        consts[12] = Z_NEAR;          consts[13] = Z_FAR;        consts[14] = (float)opt[O_SHADOW];  consts[15] = (float)opt[O_BOUNCE];

        float sx = view_x + view_fx * 44.0f, sz = view_z + view_fz * 44.0f;
        sun_uniforms(&consts[16], sx, sz);
        memcpy(&consts[28], car_shade, sizeof(car_shade));
        memcpy(&consts[60], car_tint, sizeof(car_tint));

        /* pick the batches: in front and inside the view's width for the
         * camera, near the shadow map's square for the sun */
        uint8_t seen[CHUNKS], shaded[CHUNKS];
        float spread = aspect / focal;
        for (int c = 0; c < CHUNKS; c++) {
            const chunk_t *ch = &chunks[c];
            float dx = ch->x - view_x, dz = ch->z - view_z;
            float fwd = dx * view_fx + dz * view_fz;
            float side = absf(dx * view_fz - dz * view_fx);
            seen[c] = fwd > -ch->radius && fwd < (opt[O_DIST] ? DRAW_DIST : 170.0f) + ch->radius &&
                      side < (fwd > 0 ? fwd : 0) * spread + ch->radius * 1.5f;
            float ex = ch->x - sx, ez = ch->z - sz, reach = ch->radius + SHADOW_HALF * 1.4f;
            shaded[c] = ex * ex + ez * ez < reach * reach;
        }

        gfx2d_gpu3d_bo_dirty(&gfx, bos[BO_VERTS], 0, 0, nverts * VTX_STRIDE, 1);

        if (now - fps_at >= 500u) {
            fps_value = (uint32_t)((uint64_t)fps_frames * 1000u / (now - fps_at));
            fps_frames = 0;
            fps_at = now;
        }
        if (now - hud_at >= 50u) {
            hud_at = now;
            hud_update();
        }

        if (!shared_surface) bos[BO_COLOR] = fb_bo[fallback_cur];
        build_stream(w, h, seen, shaded);
        uint64_t fence = 0;
        rc = gfx2d_gpu3d_submit(&gfx, stream, stream_len,
                                bos, use_compute ? BO_COUNT : BO_BASE,
                                shaders, use_compute ? SH_COUNT : SH_BASE, &fence);
        if (rc) return fail("submit failed", rc);
        prev_fence = fence;
        fps_frames++;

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

    cfg_save();
    ra_close();
    window_close();
    gfx2d_close(&gfx);
    return 0;
}