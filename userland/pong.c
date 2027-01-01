/* pong - 3D ping pong for ModuOS (mdw client, MVC3 GPU3D).
 * Move: mouse, A/D or left/right.  Click or Space: serve, and SMASH just before
 * your hit. Swipe while hitting to curve it.  P: pause.  R: restart.  Esc: quit.
 * First to 11, win by 2. Lighting: shaders/pong. */
#include "libc/libc.h"
#include "gfx2d.h"
#include "gpu3d_popup.h"
#include "dash3d_shaders.h"
#include "racer3d_shaders.h"
#include "pong_light.h"
#include "wm_protocol.h"
#include "../include/moduos/kernel/events/events.h"
#include "lib_gfx2d.c"

#define GPU_CAP_3D (1u << 7)
#define MAX_VERTS  131072u
#define PI_F       3.14159265f
#define TWO_PI_F   6.28318531f
#define HUD_STRIDE (4u * sizeof(float))
#define SCENE_CB   (32u * sizeof(float))
#define TX 100.0f
#define TZ 100.0f
enum { BO_COLOR, BO_DEPTH, BO_VERTS, BO_CONSTS, BO_SCENE, BO_FSQ, BO_COUNT };
enum { SH_VS, SH_FS, SH_HUD_VS, SH_FXAA, SH_COUNT };
typedef struct { float p[3]; float n[3]; float c[3]; } vtx_t;
#define VTX_STRIDE ((uint32_t)sizeof(vtx_t))
static gfx2d_t gfx;
static uint32_t bos[BO_COUNT], shaders[SH_COUNT], stream[256], stream_len, draw_count_slot, nverts;
static vtx_t *vbuf;
static uint32_t rng_state = 0x1234ABCDu;
static float sqrtf_(float v) { __asm__("sqrtss %0, %0" : "+x"(v)); return v; }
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
    printf("pong: %s (%d)\n", what, rc);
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
static void cross3(const float a[3], const float b[3], float o[3]) {
    o[0] = a[1]*b[2] - a[2]*b[1]; o[1] = a[2]*b[0] - a[0]*b[2]; o[2] = a[0]*b[1] - a[1]*b[0];
}
static void unit3(float v[3]) {
    float l = sqrtf_(v[0]*v[0] + v[1]*v[1] + v[2]*v[2]);
    if (l > 1e-6f) { v[0] /= l; v[1] /= l; v[2] /= l; }
}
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
#define G 9.0f
static float px0, ax, bx, by, bz, vx, vy, vz, aim_err, spin, padv, prev_px;
static float trail_t;
static uint32_t fps, static_verts;
static float swing, shake, heat, clock_s, bnc_x, bnc_z, bnc_t = 9.0f;
static int score[2], live, over, server, rally;
#define TRAIL 14
static float tr[TRAIL][3];
#define SPARKS 40
static struct { float p[3], v[3], life; } sp[SPARKS];

static float limit(float v) { return v < -0.9f ? -0.9f : v > 0.9f ? 0.9f : v; }
static float jit(float r) { return ((int)(rnd() % 2001u) - 1000) * 0.001f * r; }
static void park(void) { live = 0; rally = 0; spin = heat = 0; bx = 0; by = 0.35f; bz = server ? 1.5f : -1.5f; }
static void restart(void) { score[0] = score[1] = over = server = 0; px0 = ax = 0; park(); }
static void burst(void) {
    for (int i = 0; i < SPARKS; i++) {
        sp[i].p[0] = bx; sp[i].p[1] = by; sp[i].p[2] = bz;
        sp[i].v[0] = jit(1.6f); sp[i].v[1] = jit(1.6f) + 0.5f; sp[i].v[2] = jit(0.9f);
        sp[i].life = 0.25f + (rnd() % 100u) * 0.003f;
    }
}
/* land on (tx, tz) despite the sideways pull of the spin */
static void launch(float tx, float tz, int smash) {
    float t = 0.82f - rally * 0.018f;
    if (t < 0.55f) t = 0.55f;
    if (smash) t = 0.42f;
    heat = smash ? 1.0f : 0.0f;
    vx = (tx - bx) / t - 0.5f * spin * t;
    vz = (tz - bz) / t;
    vy = (0.5f * G * t * t - by) / t;
    aim_err = jit(smash ? 0.45f : 0.2f);
    shake = smash ? 0.07f : 0.012f;
    burst();
}
static void serve(void) {
    bx = server ? ax : px0;
    live = 1; spin = 0;
    launch(jit(0.5f), server ? -0.8f : 0.8f, 0);
}
static void point(int who) {
    score[who]++;
    server = who;             /* the serve goes towards whoever lost */
    over = score[who] >= 11 && score[who] - score[!who] >= 2;
    shake = 0.05f; burst();
    park();
}
static void step(float dt) {
    clock_s += dt; bnc_t += dt; swing -= dt; shake *= 1.0f - 8.0f * dt;
    if (dt > 0) {
        padv += ((px0 - prev_px) / dt - padv) * (dt < 0.066f ? dt * 15.0f : 1.0f);
        prev_px = px0;
    }
    for (int i = 0; i < SPARKS; i++) if (sp[i].life > 0) {
        sp[i].life -= dt; sp[i].v[1] -= 3.0f * dt;
        for (int m = 0; m < 3; m++) sp[i].p[m] += sp[i].v[m] * dt;
    }
    float skill = 1.15f + (score[0] + score[1]) * 0.03f;
    float want = vz > 0 ? bx + aim_err : 0, d = want - ax, m = skill * dt;
    ax = limit(ax + (d > m ? m : d < -m ? -m : d));
    if (!live) { bx = server ? ax : px0; }
    else {
        float old = bz, off;
        vy -= G * dt; vx += spin * dt;
        bx += vx * dt; by += vy * dt; bz += vz * dt;
        if (by < 0.04f && vy < 0 && bx > -0.8f && bx < 0.8f && bz > -1.4f && bz < 1.4f) {
            by = 0.04f; vy *= -0.8f; bnc_x = bx; bnc_z = bz; bnc_t = 0;
        }
        if (vz < 0 && old >= -1.5f && bz < -1.5f && (off = bx - px0) > -0.24f && off < 0.24f) {
            bz = -1.5f; rally++;
            spin = padv * 0.7f; spin = spin > 2.0f ? 2.0f : spin < -2.0f ? -2.0f : spin;
            launch(off * 2.9f, 0.85f, swing > 0);
        }
        if (vz > 0 && old <= 1.5f && bz > 1.5f && (off = bx - ax) > -0.24f && off < 0.24f) {
            bz = 1.5f; rally++; spin = jit(rally > 3 ? 1.3f : 0.5f);
            launch(jit(0.68f), -0.85f, rally > 2 && by > 0.3f && rnd() % 4u == 0);
        }
        if (bz < -2.0f) point(1);
        else if (bz > 2.0f) point(0);
    }
    trail_t += dt;
    if (trail_t >= 0.016f) { trail_t = 0;
    for (int i = TRAIL - 1; i > 0; i--) memcpy(tr[i], tr[i - 1], sizeof(tr[0]));
    tr[0][0] = bx; tr[0][1] = by; tr[0][2] = bz;
    }
}

/* ── scene ── */
static void disc(float x, float y, float z, float r, float cr, float cg, float cb) {
    const float col[3] = { cr, cg, cb }, n[3] = { 0, 0.25f, -0.97f }, c[3] = { x, y, z };
    for (int i = 0; i < 24; i++) {
        float a = TWO_PI_F * i / 24.0f, e = TWO_PI_F * (i + 1) / 24.0f;
        float p[3] = { x + cosf_(a) * r, y + sinf_(a) * r, z };
        float q[3] = { x + cosf_(e) * r, y + sinf_(e) * r, z };
        put_vertex(c, n, col); put_vertex(p, n, col); put_vertex(q, n, col);
    }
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
/* ellipsoid; sa / so skip sphere rows and columns for cheaper shapes */
static void blob(float x, float y, float z, float rx, float ry, float rz, int sa, int so,
                 float cr, float cg, float cb) {
    const float col[3] = { cr, cg, cb };
    for (int la = 0; la < SPH_LA; la += sa)
        for (int lo = 0; lo < SPH_LO; lo += so) {
            const int q[6][2] = { {0,0}, {0,so}, {sa,so}, {0,0}, {sa,so}, {sa,0} };
            for (int v = 0; v < 6; v++) {
                const float *d = sphere[la + q[v][0]][lo + q[v][1]];
                const float p[3] = { x + d[0] * rx, y + d[1] * ry, z + d[2] * rz };
                put_vertex(p, d, col);
            }
        }
}
static void rod(float x0, float y0, float z0, float x1, float y1, float z1, float r0, float r1,
                float cr, float cg, float cb) {
    const float a[3] = { x0, y0, z0 }, b[3] = { x1, y1, z1 }, col[3] = { cr, cg, cb };
    tube(a, b, r0, r1, col);
}
/* thick oval blade with wooden edge, neon trim, flared handle and a gloved hand */
static void paddle(float x, float y, float z, float r, float g, float b) {
    for (int i = 0; i < 32; i++) {
        float a = TWO_PI_F * i / 32.0f, e = TWO_PI_F * (i + 1) / 32.0f;
        float c0 = cosf_(a), s0 = sinf_(a), c1 = cosf_(e), s1 = sinf_(e);
        for (int f = -1; f <= 1; f += 2) {          /* two domed rubber faces + bevel */
            const float wood[3] = { 0.75f, 0.50f, 0.25f }, red[3] = { r * 0.75f, g * 0.75f, b * 0.75f };
            const float trim[3] = { 2.0f + r, g, b };
            const float n[3] = { 0, 0.15f, f * 0.99f }, mid[3] = { x, y, z + f * 0.024f };
            const float p[3] = { x + c0 * 0.135f, y + s0 * 0.145f, z + f * 0.020f };
            const float q[3] = { x + c1 * 0.135f, y + s1 * 0.145f, z + f * 0.020f };
            const float u[3] = { x + c0 * 0.152f, y + s0 * 0.163f, z + f * 0.018f };
            const float v[3] = { x + c1 * 0.152f, y + s1 * 0.163f, z + f * 0.018f };
            const float w[3] = { x + c0 * 0.165f, y + s0 * 0.176f, z };
            const float t[3] = { x + c1 * 0.165f, y + s1 * 0.176f, z };
            const float side[3] = { c0, s0, f * 0.5f };
            put_vertex(mid, n, red); put_vertex(p, n, red); put_vertex(q, n, red);
            quad(p, u, v, q, n, trim);
            quad(u, w, t, v, side, wood);
        }
    }
    rod(x, y - 0.145f, z, x, y - 0.21f, z, 0.055f, 0.030f, 0.80f, 0.55f, 0.28f);
    rod(x, y - 0.21f, z, x, y - 0.33f, z, 0.030f, 0.040f, 0.35f, 0.18f, 0.08f);
    blob(x, y - 0.34f, z, 0.042f, 0.02f, 0.042f, 2, 2, 0.80f, 0.55f, 0.28f);
    blob(x + 0.008f, y - 0.255f, z - 0.01f, 0.062f, 0.058f, 0.055f, 1, 1, 0.92f, 0.66f, 0.50f);
    for (int i = 0; i < 3; i++)
        blob(x - 0.035f, y - 0.225f - i * 0.032f, z - 0.035f, 0.028f, 0.016f, 0.022f, 2, 2, 0.95f, 0.70f, 0.54f);
    rod(x + 0.03f, y - 0.29f, z - 0.03f, x + 0.14f, y - 0.46f, z - 0.16f, 0.042f, 0.058f, r * 0.5f, g * 0.5f, b * 0.5f);
}
static void glowbox(float x, float y, float z, float hx, float hy, float hz, float r, float g, float b) {
    box(x, y, z, hx, hy, hz, 0, 2.0f + r, g, b);
}
static void digits(int v, float x, float y, float z, float k, float r, float g, float b) {
    static const uint8_t seg[10] = { 0x3F,0x06,0x5B,0x4F,0x66,0x6D,0x7D,0x07,0x7F,0x6F };
    static const float s[7][4] = { {0,.2f,.07f,.018f}, {.08f,.1f,.018f,.09f}, {.08f,-.1f,.018f,.09f},
        {0,-.2f,.07f,.018f}, {-.08f,-.1f,.018f,.09f}, {-.08f,.1f,.018f,.09f}, {0,0,.07f,.018f} };
    int n = v > 999 ? 4 : v > 99 ? 3 : v > 9 ? 2 : 1;
    for (int d = n - 1; d >= 0; d--, v /= 10)
        for (int i = 0; i < 7; i++)
            if (seg[v % 10] >> i & 1)
                box(x + (d - (n - 1) * 0.5f) * 0.23f * k + s[i][0] * k, y + s[i][1] * k, z,
                    s[i][2] * k, s[i][3] * k, 0.01f * k, 0, 2.0f + r, g, b);
}
static unsigned hash_i(int i) { unsigned v = (unsigned)i * 2654435761u; return v >> 16; }
/* a paddle, then scaled and tilted about its blade centre */
static void bat(float x, float y, float z, float k, float ang, float r, float g, float b) {
    uint32_t first = nverts;
    paddle(x, y, z, r, g, b);
    float c = cosf_(ang), s_ = sinf_(ang);
    for (uint32_t i = first; i < nverts; i++) {
        vtx_t *v = &vbuf[i];
        float dx = (v->p[0] - x) * k, dy = (v->p[1] - y) * k, nx = v->n[0];
        v->p[0] = x + dx * c - dy * s_; v->p[1] = y + dx * s_ + dy * c; v->p[2] = z + (v->p[2] - z) * k;
        v->n[0] = nx * c - v->n[1] * s_; v->n[1] = nx * s_ + v->n[1] * c;
    }
}
/* 3x5 block letters and digits */
static unsigned glyph(char ch) {
    static const char *k = "0123456789PINGOARCDE";
    static const uint16_t f[20] = { 0x7B6F,0x2C97,0x73E7,0x73CF,0x5BC9,0x79CF,0x79EF,0x7249,0x7BEF,0x7BCF,
        0x7BE4,0x7497,0x6B6D,0x796F,0x7B6F,0x7BED,0x6BAD,0x7927,0x6B6E,0x79E7 };
    for (int i = 0; k[i]; i++) if (k[i] == ch) return f[i];
    return 0;
}
/* screen overlay: u, v in half-screen heights from the centre, d = distance */
static float ov_x, ov_y;
static void ov_pt(float u, float v, float d, float p[3]) {
    float X = u * d / 2.7f, Y = v * d / 2.7f;
    p[0] = ov_x + X; p[1] = ov_y - 0.292f * d + 0.956f * Y; p[2] = -3.4f + 0.956f * d + 0.292f * Y;
}
static void rect3(float x0, float y0, float x1, float y1, float z, int screen, float r, float g, float b) {
    const float col[3] = { 2.0f + r, g, b }, n[3] = { 0, 0, -1 };
    float p[4][3] = { {x0,y0,z}, {x1,y0,z}, {x1,y1,z}, {x0,y1,z} };
    if (screen) { ov_pt(x0, y0, z, p[0]); ov_pt(x1, y0, z, p[1]); ov_pt(x1, y1, z, p[2]); ov_pt(x0, y1, z, p[3]); }
    quad(p[0], p[1], p[2], p[3], n, col);
}
/* centred on x; screen: overlay at distance z, else a sign standing at depth z */
static void text(const char *t, float x, float y, float cell, float z, int screen, float r, float g, float b) {
    int len = (int)strlen(t);
    x -= (len * 4 - 1) * cell * 0.5f;
    y += 2.5f * cell;
    for (int c = 0; c < len; c++, x += 4 * cell)
        for (int i = 0; i < 15; i++)
            if (glyph(t[c]) >> (14 - i) & 1)
                rect3(x + i % 3 * cell, y - (i / 3 + 1) * cell, x + (i % 3 + 1) * cell, y - i / 3 * cell, z, screen, r, g, b);
}
static void seat_of(int i, float p[3]) {      /* 6 rows of 56, two tiers */
    int row = i / 56;
    p[0] = -6.6f + (i % 56) * 0.24f + (row & 1) * 0.1f;
    p[1] = -0.28f + row * 0.22f + (row > 2 ? 0.2f : 0);
    p[2] = 4.4f + row * 0.55f;
}
/* never moves: built once and left in the vertex buffer */
static void static_scene(void) {
    /* table: green top, white lines, blue frame */
    plane(-0.76f, 0.76f, -1.37f, 1.37f, -0.002f, 4.92f, 0.95f, 0.96f);
    plane(-0.733f, 0.733f, -1.343f, 1.343f, 0.0f, 4.04f, 0.52f, 0.34f);
    plane(-0.007f, 0.007f, -1.343f, 1.343f, 0.001f, 4.9f, 0.92f, 0.93f);
    box(0, -0.042f, 0, 0.755f, 0.038f, 1.365f, 0, 0.03f, 0.12f, 0.35f);
    for (int i = -1; i <= 1; i += 2) {
        for (int e = -1; e <= 1; e += 2)
            rod(i * 0.6f, -0.05f, e * 1.0f, i * 0.66f, -0.76f, e * 1.08f, 0.04f, 0.03f, 0.18f, 0.2f, 0.25f);
        rod(i * 0.82f, -0.04f, 0, i * 0.82f, 0.17f, 0, 0.016f, 0.016f, 0.1f, 0.1f, 0.12f);
        box(i * 0.79f, -0.01f, 0, 0.04f, 0.022f, 0.03f, 0, 0.85f, 0.65f, 0.15f);
    }
    for (int i = -27; i <= 27; i++) box(i * 0.03f, 0.074f, 0, 0.0014f, 0.068f, 0.0014f, 0, 0.8f, 0.82f, 0.85f);
    for (int i = 1; i < 6; i++) box(0, i * 0.024f, 0, 0.81f, 0.0012f, 0.0012f, 0, 0.8f, 0.82f, 0.85f);
    glowbox(0, 0.148f, 0, 0.81f, 0.009f, 0.004f, 0.9f, 0.92f, 0.95f);
    /* sponsor boards around the court */
    box(0, -0.53f, 3.3f, 3.6f, 0.23f, 0.04f, 0, 0.04f, 0.30f, 0.85f);
    for (int i = -3; i <= 3; i++) text("PING PONG", i * 2.0f, -0.53f, 0.042f, 3.25f, 0, 0.95f, 0.95f, 0.97f);
    for (int i = -1; i <= 1; i += 2) {
        for (int e = 0; e < 6; e++) {
            float z = 2.85f - e * 0.8f;
            box(i * 3.1f, -0.53f, z, 0.04f, 0.23f, 0.39f, 0, 0.04f, e & 1 ? 0.55f : 0.30f, 0.85f);
            box(i * 3.05f, -0.53f, z, 0.01f, 0.05f, 0.25f, 0, 0.9f, e & 1 ? 0.9f : 0.15f, e & 1 ? 0.9f : 0.15f);
        }
        rect3(i * 1.9f - 0.015f, -0.758f, i * 1.9f + 0.015f, -0.758f, 0, 0, 1, 1, 1);
        plane(i * 1.9f - 0.02f, i * 1.9f + 0.02f, -3.0f, 2.6f, -0.755f, 2.9f, 0.9f, 0.9f);
    }
    plane(-1.9f, 1.9f, 2.6f, 2.64f, -0.755f, 2.9f, 0.9f, 0.9f);
    /* stands: walls with blue light strips, red seats, spectators */
    box(0, -0.55f, 4.2f, 7.5f, 0.21f, 0.05f, 0, 0.03f, 0.05f, 0.16f);
    box(0, 0.36f, 5.95f, 7.5f, 0.09f, 0.05f, 0, 0.03f, 0.08f, 0.30f);
    glowbox(0, -0.36f, 4.14f, 7.5f, 0.012f, 0.01f, 0.05f, 0.45f, 0.9f);
    glowbox(0, 0.43f, 5.88f, 7.5f, 0.012f, 0.01f, 0.05f, 0.45f, 0.9f);
    static const float shirt[6][3] = { {0.55f,0.1f,0.1f}, {0.1f,0.25f,0.6f}, {0.6f,0.6f,0.62f}, {0.12f,0.12f,0.14f}, {0.55f,0.42f,0.1f}, {0.15f,0.4f,0.3f} };
    for (int i = 0; i < 336; i++) {
        float p[3];
        seat_of(i, p);
        if (i % 14 == 7) { glowbox(p[0], p[1] - 0.06f, p[2], 0.05f, 0.01f, 0.2f, 0.05f, 0.35f, 0.8f); continue; }  /* aisle */
        box(p[0], p[1] - 0.05f, p[2] + 0.1f, 0.10f, 0.10f, 0.03f, 0, 0.55f, 0.03f, 0.08f);
        if (hash_i(i) % 6 == 0) continue;                                     /* empty seat */
        const float *c = shirt[hash_i(i + 3) % 6];
        float sh = 0.45f + (hash_i(i + 5) % 5) * 0.14f;
        box(p[0], p[1], p[2], 0.075f, 0.08f, 0.04f, 0, c[0] * sh, c[1] * sh, c[2] * sh);
        box(p[0], p[1] + 0.125f, p[2], 0.038f, 0.045f, 0.035f, 0, 0.75f * sh, 0.5f * sh, 0.36f * sh);
    }
    /* roof beam and floodlight banks */
    box(0, 2.15f, 8.2f, 8.0f, 0.22f, 0.1f, 0, 0.04f, 0.04f, 0.09f);
    for (int g = -2; g <= 2; g++)
        for (int i = 0; i < 4; i++)
            glowbox(g * 2.3f + (i - 1.5f) * 0.24f, 1.82f, 8.0f, 0.07f, 0.055f, 0.02f, 1.0f, 1.0f, 1.0f);
    plane(-15, 15, -5, 25, -0.76f, 8.62f, 0.07f, 0.13f);             /* red court */
}
static void build_scene(int paused) {
    if (!static_verts) { nverts = 0; static_scene(); static_verts = nverts; }
    nverts = static_verts;
    /* small angled bats, so they never hide the play */
    bat(px0, vz < 0 && by > 0.15f ? by : 0.3f, -1.5f + (swing > 0.3f ? 0.09f : 0), 0.6f, 0.7f, 0.95f, 0.08f, 0.08f);
    bat(ax, vz > 0 && by > 0.15f ? by : 0.3f, 1.5f, 0.75f, -0.5f, 0.08f, 0.2f, 0.85f);
    blob(bx, by, bz, 0.037f, 0.037f, 0.037f, 1, 1, 2.96f, 0.96f - 0.5f * heat, 0.92f - 0.75f * heat);
    if (live && heat > 0) for (int i = 2; i < TRAIL; i += 2) {
        float r = 0.032f * (1.0f - (float)i / TRAIL);
        blob(tr[i][0], tr[i][1], tr[i][2], r, r, r, 2, 2, 3.0f, 0.5f - i * 0.03f, 0.05f);
    }
    for (int i = 0; i < SPARKS; i++) if (sp[i].life > 0)
        glowbox(sp[i].p[0], sp[i].p[1], sp[i].p[2], 0.006f, 0.006f, 0.006f, 1.0f, 0.85f, 0.4f);
    for (int i = 0; i < 336; i++)                     /* camera flashes */
        if ((hash_i(i) + (int)(clock_s * 8.0f)) % 397 == 0) {
            float p[3];
            seat_of(i, p);
            glowbox(p[0], p[1] + 0.14f, p[2] - 0.08f, 0.022f, 0.022f, 0.01f, 1, 1, 1);
        }
    (void)paused;
}
static void draw_hud(float camx, float camy, float aspect, int paused) {
    char t[8];
    ov_x = camx; ov_y = camy;
    int title = !live && !over && !score[0] && !score[1];
    if (!title) {                                     /* score board */
        rect3(-0.34f, 0.76f, -0.005f, 0.96f, 0.82f, 1, 0.82f, 0.08f, 0.10f);
        rect3(0.005f, 0.76f, 0.34f, 0.96f, 0.82f, 1, 0.06f, 0.32f, 0.85f);
        for (int i = 0; i < 2; i++) {
            snprintf(t, sizeof(t), "%d", score[i]);
            text(t, i ? 0.17f : -0.17f, 0.86f, 0.028f, 0.8f, 1, 1, 1, 1);
        }
    } else {                                          /* title card */
        rect3(-0.72f, 0.38f, 0.72f, 0.72f, 0.82f, 1, 0.08f, 0.42f, 0.90f);
        rect3(-0.55f, 0.16f, 0.55f, 0.38f, 0.82f, 1, 0.90f, 0.05f, 0.07f);
        text("PING PONG", 0.012f, 0.538f, 0.036f, 0.81f, 1, 0.02f, 0.18f, 0.50f);
        text("PING PONG", 0, 0.55f, 0.036f, 0.8f, 1, 1, 1, 1);
        text("ARCADE", 0, 0.27f, 0.030f, 0.8f, 1, 1, 1, 1);
    }
    if (paused) for (int i = -1; i <= 1; i += 2) rect3(i * 0.05f - 0.025f, -0.12f, i * 0.05f + 0.025f, 0.12f, 0.8f, 1, 1, 1, 1);
    if (over) rect3(score[0] > score[1] ? -0.34f : 0.005f, 0.71f, score[0] > score[1] ? -0.005f : 0.34f, 0.745f, 0.8f, 1, 1.0f, 0.85f, 0.2f);
    snprintf(t, sizeof(t), "%u", fps > 9999 ? 9999u : fps);
    text(t, -aspect + 0.14f, 0.91f, 0.014f, 0.8f, 1, 0.3f, 0.75f, 0.4f);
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
    shaders_on(SH_VS, SH_FS);
    emit(GPU3D_CMD_HDR(GPU3D_OP_DRAW, 4)); emit(GPU3D_TOPO_TRIANGLE_LIST);
    draw_count_slot = stream_len; emit(0); emit(0);
    depth_state(0);
    emit(GPU3D_CMD_HDR(GPU3D_OP_SET_VERTEX_LAYOUT, 10)); emit(2);
    for (uint32_t i = 0; i < 2; i++) { emit(0); emit(i * 8u); emit(GPU3D_FMT_R32G32_FLOAT); emit(i); }
    target(BO_COLOR, BO_DEPTH, w, h, 0.0f);
    sampler(0, GPU3D_FILTER_LINEAR, GPU3D_WRAP_CLAMP, BO_SCENE);
    quad_draw(BO_FSQ, SH_HUD_VS, SH_FXAA);
}
int md_main(long argc, char **argv) {
    (void)argc; (void)argv;
    gfx2d_info_t info;
    gfx2d_gpu3d_caps_t caps;
    if (gfx2d_open(&gfx) != 0) { printf("pong: cannot open the display device\n"); return 1; }
    if (gfx2d_get_info(&gfx, &info) || !(info.caps & GPU_CAP_3D) || gfx2d_gpu3d_get_caps(&gfx, &caps) ||
        !(caps.flags & GPU3D_CAPF_PROGRAMMABLE) || !(caps.flags & GPU3D_CAPF_DEPTH))
        return (gpu3d_popup_report(&gfx, "Pong", "no usable 3D backend", 0), fail("no usable 3D backend", 0));
#define SHADER(i, stage, code) if (gfx2d_gpu3d_shader_create(&gfx, stage, code, sizeof(code), &shaders[i])) return (gpu3d_popup_report(&gfx, "Pong", "shader rejected", 0), fail("shader rejected", i))
    SHADER(SH_VS, GPU3D_STAGE_VERTEX, racer_vs_umcs);
    SHADER(SH_FS, GPU3D_STAGE_FRAGMENT, pong_fs_umcs);
    SHADER(SH_HUD_VS, GPU3D_STAGE_VERTEX, hud_vs_umcs);
    SHADER(SH_FXAA, GPU3D_STAGE_FRAGMENT, pong_post_umcs);

    uint32_t w = 640, h = 400, pitch = 0, *fb = NULL;
    uint64_t fb_size = 0;
    void *vb = NULL, *cb = NULL, *fsq = NULL;
    if (make_buffer((uint64_t)MAX_VERTS * VTX_STRIDE, GPU3D_BO_VERTEX | GPU3D_BO_DIRTY_TRACKED, &bos[BO_VERTS], &vb) ||
        make_buffer(SCENE_CB, GPU3D_BO_CONSTANT, &bos[BO_CONSTS], &cb) ||
        make_buffer(6u * HUD_STRIDE, GPU3D_BO_VERTEX | GPU3D_BO_DIRTY_TRACKED, &bos[BO_FSQ], &fsq) ||
        make_image(w, h, GPU3D_FMT_B8G8R8A8_UNORM, GPU3D_BO_SAMPLED | GPU3D_BO_RENDER_TARGET | GPU3D_BO_CPU_MAP, &bos[BO_COLOR]) ||
        make_image(w, h, GPU3D_FMT_D32_FLOAT, GPU3D_BO_DEPTH_STENCIL, &bos[BO_DEPTH]) ||
        make_image(w, h, GPU3D_FMT_B8G8R8A8_UNORM, GPU3D_BO_SAMPLED | GPU3D_BO_RENDER_TARGET, &bos[BO_SCENE]))
        return fail("cannot create buffers", 0);
    vbuf = vb;
    static const float full[24] = { -1,1,0,0,  1,1,1,0,  1,-1,1,1,  -1,1,0,0,  1,-1,1,1,  -1,-1,0,1 };
    memcpy(fsq, full, sizeof(full));
    gfx2d_gpu3d_bo_dirty(&gfx, bos[BO_FSQ], 0, 0, sizeof(full), 1);
    make_sphere();
    build_stream(w, h);
    mb = wm_ipc_connect(3000);
    if (!mb) return fail("start the window manager first", 0);
    wm_request_t req;
    wm_response_t resp;
    memset(&req, 0, sizeof(req));
    req.cmd = WM_CMD_CREATE;
    req.w = w; req.h = h;
    req.flags = WM_FLAG_KEY_RELEASES;
    req.pid = (uint32_t)getpid();
    strcpy(req.title, "Ping Pong");
    if (wm_ipc_call(mb, &req, &resp, 3000) != 0 || !resp.success) return fail("no window", 0);
    win_id = resp.win_id;
    win_w = (int)w; win_h = (int)h;
    if (map_window(resp.shm_name, resp.shm_size) != 0) return fail("cannot map the window", 0);
    int shared = 0;
    gfx2d_gpu3d_bo_share_t share;
    if (!gfx2d_gpu3d_bo_export(&gfx, bos[BO_COLOR], &share) &&
        !wm_set_surface(mb, win_id, share.share_id, w, h, GPU3D_FMT_B8G8R8A8_UNORM)) shared = 1;
    else if (gfx2d_gpu3d_bo_map(&gfx, bos[BO_COLOR], (void **)&fb, &fb_size, &pitch))
        return fail("cannot map the render target", 0);
    uint64_t fence = 0;

    wm_key_ring_t *keys = NULL;
    wm_mouse_ring_t *mice = NULL;
    int fd = shm_open(resp.key_shm_name, O_RDWR, 0, 0);
    if (fd >= 0) {
        void *p = mmap(NULL, (size_t)resp.key_shm_size, PROT_R | PROT_W, MAP_SHARED, fd);
        if (p != MAP_FAILED) keys = p;
    }
    fd = shm_open(resp.mouse_shm_name, O_RDWR, 0, 0);
    if (fd >= 0) {
        void *p = mmap(NULL, (size_t)resp.mouse_shm_size, PROT_R | PROT_W, MAP_SHARED, fd);
        if (p != MAP_FAILED) mice = p;
    }

    restart();
    int left = 0, right = 0, paused = 0, quit = 0, hidden = 0;
    uint64_t last = time_ms(), poll_at = 0, fps_at = last;
    uint32_t frames = 0;
    int sent = 0;
    while (!quit) {
        uint64_t now = time_ms();
        /* uncapped: render as fast as the GPU allows */
        float dt = (float)(now - last) * 0.001f;
        if (dt > 0.05f) dt = 0.05f;
        last = now;

        KeyboardEventData k;
        int up;
        while (keys && wm_key_ring_pop_ex(keys, &k, &up)) {
            static char typed[512];   /* releases carry no ascii */
            unsigned sc = (unsigned)k.scancode | (k.is_extended ? 256u : 0u);
            char a = k.ascii;
            if (!up) typed[sc] = a; else a = typed[sc];
            if (k.keycode == KEY_ARROW_LEFT || a == 'a' || a == 'A') left = !up;
            if (k.keycode == KEY_ARROW_RIGHT || a == 'd' || a == 'D') right = !up;
            if (up) continue;
            if (k.keycode == KEY_ESCAPE) quit = 1;
            if (a == 'r' || a == 'R') { restart(); paused = 0; }
            if (k.keycode == KEY_SPACE || a == ' ') {
                if (over) restart();
                else if (!live) serve();
                else { if (swing < -0.3f) swing = 0.2f; paused = 0; }
            }
            if (a == 'p' || a == 'P') {
                if (live) paused = !paused;
            }
        }
        wm_mouse_event_t e;
        while (mice && wm_mouse_ring_pop(mice, &e))
            {
            if (e.type == WM_MOUSE_DOWN && (e.changed & WM_MBTN_LEFT)) {
                if (over) restart();
                else if (!live) serve();
                else if (swing < -0.3f) swing = 0.2f;   /* cooldown: time it */
                paused = 0;
            }
            if (e.type == WM_MOUSE_MOVE && !paused) px0 = limit(((float)(int)e.x / win_w - 0.5f) * 2.2f);
        }

        if (now >= poll_at) {
            int focused = 1;
            if (!window_poll(&hidden, &focused)) break;
            if (!focused) { left = right = 0; if (live) paused = 1; }
            poll_at = now + 250;
        }
        if (hidden || win_w < 1 || win_h < 1) { yield(); continue; }
        if (!paused && !over) {
            px0 = limit(px0 + (float)(right - left) * 2.0f * dt);
            step(dt);
        }
        if (fence && gfx2d_gpu3d_fence_wait(&gfx, fence, 0)) return fail("render failed", 0);
        uint32_t nw = win_w < 64 ? 64u : (uint32_t)win_w, nh = win_h < 64 ? 64u : (uint32_t)win_h;
        if (nw > caps.max_texture_dim) nw = caps.max_texture_dim;
        if (nh > caps.max_texture_dim) nh = caps.max_texture_dim;
        if (nw != w || nh != h) {
            w = nw; h = nh;
            if (resize_targets(w, h, shared, &fb, &fb_size, &pitch)) return fail("cannot resize", 0);
            build_stream(w, h);
        }
        build_scene(paused);
        float camx = px0 * 0.3f + jit(shake), camy = 1.35f + jit(shake);
        draw_hud(camx, camy, (float)w / h, paused);
        frames++;
        if (now - fps_at >= 500) { fps = (uint32_t)(frames * 1000u / (now - fps_at)); frames = 0; fps_at = now; }
        /* camera (0, 1.5, -3.2) looking down 25 degrees */
        float *k4 = cb;
        memset(k4, 0, SCENE_CB);
        k4[0] = camx; k4[1] = camy; k4[2] = -3.4f; k4[5] = 1.0f;
        k4[8] = 0.956f; k4[9] = 0.292f; k4[10] = 2.7f * h / w; k4[11] = 2.7f;
        k4[12] = 0.5f; k4[13] = 60.0f;
        k4[28] = bx; k4[29] = by; k4[30] = bz; k4[31] = heat;
        k4[16] = bnc_x; k4[17] = bnc_z; k4[18] = bnc_t;
        stream[draw_count_slot] = nverts;
        gfx2d_gpu3d_bo_dirty(&gfx, bos[BO_VERTS], sent ? static_verts * VTX_STRIDE : 0, 0, nverts * VTX_STRIDE, 1);
        sent = 1;
        if (gfx2d_gpu3d_submit(&gfx, stream, stream_len, bos, BO_COUNT, shaders, SH_COUNT, &fence))
            return fail("submit failed", 0);
        int cw = win_w < (int)w ? win_w : (int)w, ch = win_h < (int)h ? win_h : (int)h;
        if (!shared) {
            if (gfx2d_gpu3d_fence_wait(&gfx, fence, 0)) return fail("render failed", 0);
            for (int y = 0; y < ch; y++)
                copy_fast(win_buf + (size_t)y * win_w, (const uint8_t *)fb + (size_t)y * pitch, (size_t)cw * 4u);
        }
        wm_damage(mb, win_id, 0, 0, (uint32_t)cw, (uint32_t)ch);
        yield();
    }
    window_close();
    gfx2d_close(&gfx);
    return 0;
}
