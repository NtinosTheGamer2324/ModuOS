#include "libc/libc.h"
#include "gfx2d.h"
#include "../sdk/umcs.h"
#include "../include/moduos/kernel/gpu3d.h"
#include "computedemo_shaders.h"

/*
 * gputest.sqr — MVC3 2D and shader-rendered 3D regression test.
 *
 * Covers rect clipping with negative and wrapping coordinates, hostile blit
 * extents, surface render targets, the software cursor and the gpu3d
 * queue/worker.  The 3D part has no userland submit path yet (MVC3 v3 is
 * pending), so it drives the kernel's built-in self-test through
 * MVC3_CMD_GPU3D_SELFTEST: real jobs on the real worker thread, run from a
 * normal process so the lazy-FPU handoff is exercised too.
 *
 * Surface tests are checked pixel-for-pixel against a reference model, so they
 * give a real PASS/FAIL.  Screen tests can only prove the kernel survives, so
 * each one logs before it is submitted; a fault is attributable from COM1.
 */

#define SURF_W      64u
#define SURF_H      64u
#define HOLD_SPINS  200000000u   /* keeps the final screen up; 0 to disable */

static int g_pass, g_fail, g_skip;

static void check(int ok, const char *name) {
    if (ok) { g_pass++; printf("[PASS] %s\n", name); }
    else    { g_fail++; printf("[FAIL] %s\n", name); }
}

static uint32_t argb(uint8_t r, uint8_t g, uint8_t b) {
    return 0xFF000000u | ((uint32_t)r << 16) | ((uint32_t)g << 8) | b;
}

typedef struct { uint32_t x, y, w, h, color; } rect_t;

/* Reference rasteriser: signed origin, 64-bit extent, per-pixel bounds. */
static void ref_fill(uint32_t *img, uint32_t iw, uint32_t ih, const rect_t *r) {
    int64_t x0 = (int32_t)r->x, y0 = (int32_t)r->y;
    int64_t x1 = x0 + (int64_t)r->w, y1 = y0 + (int64_t)r->h;
    for (int64_t y = y0 < 0 ? 0 : y0; y < y1 && y < (int64_t)ih; y++)
        for (int64_t x = x0 < 0 ? 0 : x0; x < x1 && x < (int64_t)iw; x++)
            img[y * iw + x] = r->color;
}

static int flush_all(gfx2d_t *g) {
    return gfx2d_flush(g, 0, 0, 1, 1);
}

/* ------------------------------------------------------------------ */
/*  Surface fill clipping (verifiable)                                 */
/* ------------------------------------------------------------------ */

static void test_surface_fill(gfx2d_t *g) {
    printf("-- surface fill clipping\n");

    uint64_t h; uint32_t pitch;
    if (gfx2d_alloc_surface(g, SURF_W, SURF_H, &h, &pitch) != 0) {
        printf("[SKIP] surface alloc unavailable\n");
        g_skip++;
        return;
    }
    void *addr; uint32_t size, p2, fmt;
    if (gfx2d_map_buf(g, h, &addr, &size, &p2, &fmt) != 0 || !addr) {
        printf("[SKIP] surface map unavailable\n");
        g_skip++;
        return;
    }
    volatile uint32_t *surf = (volatile uint32_t *)addr;

    static const rect_t rects[] = {
        {            0,             0, 16, 16, 0xFFFF0000u },  /* inside        */
        { (uint32_t)-8, (uint32_t)-8, 16, 16, 0xFF00FF00u },  /* top-left clip */
        {           60,            60, 16, 16, 0xFF0000FFu },  /* bottom-right  */
        { (uint32_t)-1, (uint32_t)-1,  2,  2, 0xFFFFFF00u },  /* 1px corner    */
        { (uint32_t)-50,            5, 10,  1, 0xFFFF00FFu },  /* fully off-left*/
        {           10,            10,  0,  5, 0xFF00FFFFu },  /* zero width    */
        {           32, (uint32_t)-3,   8,  6, 0xFF808080u },  /* top edge      */
        {            0,            40, 0xFFFFFFFFu, 1, 0xFFFF8000u }, /* huge w */
        {  0xFFFFFFF0u,            20, 0x20, 4, 0xFF123456u },/* x+w wraps >0  */
        {           20,  0xFFFFFFFEu,  8, 0x10, 0xFF654321u },/* y+h wraps >0  */
    };
    const unsigned n = sizeof(rects) / sizeof(rects[0]);

    static uint32_t expect[SURF_W * SURF_H];
    memset(expect, 0, sizeof(expect));

    gfx2d_set_target(g, h);
    for (unsigned i = 0; i < n; i++) {
        ref_fill(expect, SURF_W, SURF_H, &rects[i]);
        gfx2d_fill_rect(g, rects[i].x, rects[i].y, rects[i].w, rects[i].h,
                        rects[i].color);
    }
    gfx2d_set_target(g, GFX2D_TARGET_SCREEN);
    if (flush_all(g) != 0) { check(0, "surface fill submit"); return; }

    unsigned bad = 0, first = 0xFFFFFFFFu;
    for (unsigned i = 0; i < SURF_W * SURF_H; i++) {
        if (surf[i] != expect[i]) {
            if (!bad) first = i;
            bad++;
        }
    }
    if (bad)
        printf("       %u px differ, first at (%u,%u): got %08x want %08x\n",
               bad, first % SURF_W, first / SURF_W,
               (unsigned)surf[first], (unsigned)expect[first]);
    check(bad == 0, "surface fills match reference model");
}

/* ------------------------------------------------------------------ */
/*  Screen robustness (survival)                                       */
/* ------------------------------------------------------------------ */

static void test_screen_fill(gfx2d_t *g, const gfx2d_info_t *fi) {
    printf("-- screen fill clipping (survival)\n");
    const uint32_t W = fi->width, H = fi->height;

    gfx2d_fill_rect(g, 0, 0, W, H, argb(0x10, 0x10, 0x30));

    /* One quadrant of a box per corner: each should show as a clipped
     * 40x40 square, i.e. a 20x20 block hugging the corner. */
    uint32_t cs = 40;
    gfx2d_fill_rect(g, (uint32_t)-20, (uint32_t)-20, cs, cs, argb(255, 64, 64));
    gfx2d_fill_rect(g, W - 20, (uint32_t)-20, cs, cs, argb(64, 255, 64));
    gfx2d_fill_rect(g, (uint32_t)-20, H - 20, cs, cs, argb(64, 64, 255));
    gfx2d_fill_rect(g, W - 20, H - 20, cs, cs, argb(255, 255, 64));

    /* Hostile extents: none of these may touch memory outside the fb. */
    gfx2d_fill_rect(g, (uint32_t)-1, (uint32_t)-1, 2, 2, argb(255, 255, 255));
    gfx2d_fill_rect(g, 0, (uint32_t)-1, W, 2, argb(255, 0, 255));
    gfx2d_fill_rect(g, (uint32_t)-1, 0, 2, H, argb(0, 255, 255));
    gfx2d_fill_rect(g, 0xFFFFFFF0u, 5, 0x40, 3, argb(255, 128, 0));
    gfx2d_fill_rect(g, 5, 0xFFFFFFF0u, 3, 0x40, argb(255, 128, 0));
    gfx2d_fill_rect(g, 100, 100, 0xFFFFFFFFu, 0xFFFFFFFFu, argb(40, 40, 60));
    gfx2d_fill_rect(g, W, H, 10, 10, argb(255, 0, 0));
    gfx2d_fill_rect(g, 0x7FFFFFFFu, 0x7FFFFFFFu, 0x7FFFFFFFu, 5, argb(255, 0, 0));
    gfx2d_fill_rect(g, 0x80000000u, 0x80000000u, 0x7FFFFFFFu, 0x7FFFFFFFu,
                    argb(255, 0, 0));

    printf("   submitting fill torture batch...\n");
    int rc = gfx2d_flush(g, 0, 0, 0, 0);
    check(rc == 0, "fill torture batch survived");
}

static void test_screen_blit(gfx2d_t *g, const gfx2d_info_t *fi) {
    printf("-- screen blit bounds (survival)\n");
    const uint32_t W = fi->width, H = fi->height;

    /* A valid, visible blit first so there is something to move. */
    gfx2d_fill_rect(g, 200, 200, 60, 60, argb(255, 200, 0));
    gfx2d_fill_rect(g, 215, 215, 30, 30, argb(0, 0, 0));
    gfx2d_blit_rect(g, 200, 200, 300, 200, 60, 60);

    /* Everything below is out of range and must be rejected or clamped. */
    gfx2d_blit_rect(g, 200, 200, 0xFFFFFFFFu, 0xFFFFFFFFu, 2, 2);
    gfx2d_blit_rect(g, 200, 200, 0xFFFFFFFEu, 10, 4, 4);
    gfx2d_blit_rect(g, 200, 200, 10, 0xFFFFFFFEu, 4, 4);
    gfx2d_blit_rect(g, 0xFFFFFFFFu, 0, 10, 10, 2, 2);
    gfx2d_blit_rect(g, 0, 0, 10, 10, 0xFFFFFFFFu, 0xFFFFFFFFu);
    gfx2d_blit_rect(g, W - 1, H - 1, 0, 0, 0x100, 0x100);
    gfx2d_blit_rect(g, 0, 0, W - 1, H - 1, 0x100, 0x100);
    gfx2d_blit_rect(g, 0, 0, 0, 0, 0, 0);

    printf("   submitting blit torture batch...\n");
    int rc = gfx2d_flush(g, 0, 0, 0, 0);
    check(rc == 0, "blit torture batch survived");
}

/* ------------------------------------------------------------------ */
/*  Surface presentation                                               */
/* ------------------------------------------------------------------ */

static void test_present_surface(gfx2d_t *g, const gfx2d_info_t *fi) {
    printf("-- surface present\n");
    const uint32_t W = fi->width, H = fi->height;

    uint64_t h; uint32_t pitch;
    if (gfx2d_alloc_surface(g, 128, 128, &h, &pitch) != 0) {
        printf("[SKIP] surface alloc unavailable\n");
        g_skip++;
        return;
    }
    void *addr; uint32_t size, p2, fmt;
    if (gfx2d_map_buf(g, h, &addr, &size, &p2, &fmt) != 0 || !addr) {
        g_skip++;
        return;
    }
    uint32_t *px = (uint32_t *)addr;
    for (uint32_t y = 0; y < 128; y++)
        for (uint32_t x = 0; x < 128; x++)
            px[y * (pitch / 4) + x] = argb((uint8_t)(x * 2), (uint8_t)(y * 2), 128);

    int rc = gfx2d_present_surface(g, h, 0, 0, 0, 0);
    check(rc == 0, "present whole surface");

    /* Region extending past the surface and the screen edge. */
    rc = gfx2d_present_surface(g, h, W - 10, H - 10, 128, 128);
    printf("   edge-overrun present rc=%d (any value is fine, must not fault)\n", rc);
    rc = gfx2d_present_surface(g, h, 0xFFFFFFF0u, 0xFFFFFFF0u, 64, 64);
    printf("   wrapped-origin present rc=%d (must not fault)\n", rc);
    check(1, "surface present edge cases survived");
}

/* ------------------------------------------------------------------ */
/*  gpu3d queue / worker                                               */
/* ------------------------------------------------------------------ */

static const char *const g_3d_names[] = {
    "caps / ops table",
    "buffer object lifecycle",
    "CLEAR on worker (float math, pixels)",
    "fence wait / signaled",
    "retire runs before fence signals",
    "burst of 3x queue depth, in-order",
    "never-issued fence rejected",
    "failing job retires and signals",
    "worker healthy after error",
    "UMCS vertex and fragment shaders render triangle",
};
#define N_3D_CHECKS ((unsigned)(sizeof(g_3d_names) / sizeof(g_3d_names[0])))

/* Deterministic float workload: any change in MXCSR or the XMM state of this
 * process between two runs shows up as a different result. */
static float fp_work(void) {
    volatile float a = 1.0f, b = 0.5f;
    for (int i = 0; i < 20000; i++) {
        a = a * 1.000001f + 0.25f;
        b = b * 0.999999f + a * 0.000001f;
    }
    return a + b;
}

static void test_gpu3d(gfx2d_t *g, const gfx2d_info_t *fi) {
    printf("-- gpu3d queue / worker\n");
    if (!(fi->caps & (1u << 7))) {
        printf("[SKIP] driver does not advertise the 3D pipeline\n");
        g_skip++;
        return;
    }

    const float ref = fp_work();
    int fp_ok = 1;

    for (int run = 0; run < 3; run++) {
        gfx2d_gpu3d_selftest_t r;
        memset(&r, 0, sizeof(r));
        printf("   self-test run %d...\n", run + 1);
        int rc = gfx2d_gpu3d_selftest(g, &r);
        if (rc != 0 || r.status != 0) {
            printf("   request rc=%d status=%d\n", rc, (int)r.status);
            check(0, "gpu3d self-test could run");
            return;
        }
        if (run == 0)
            printf("   %u jobs, last fence %u, worker errors so far %u\n",
                   r.jobs_submitted, (unsigned)r.last_fence,
                   (unsigned)r.errors_total);

        for (unsigned i = 0; i < N_3D_CHECKS; i++) {
            unsigned bit = 1u << i;
            if (run == 0) {
                if (!(r.ran_mask & bit))
                    printf("[SKIP] %s (not reached)\n", g_3d_names[i]), g_skip++;
                else
                    check(!(r.fail_mask & bit), g_3d_names[i]);
            } else if (r.fail_mask & bit) {
                /* Repeat runs only report regressions. */
                check(0, g_3d_names[i]);
            }
        }
        if (fp_work() != ref) fp_ok = 0;
    }
    check(fp_ok, "caller's float state intact across worker runs");
}

static void test_gpu3d_shaders(gfx2d_t *g, const gfx2d_info_t *fi) {
    printf("-- UMCS shader validation through MVC3\n");
    if (!(fi->caps & (1u << 7))) {
        printf("[SKIP] driver does not advertise the 3D pipeline\n");
        g_skip++;
        return;
    }

    struct __attribute__((packed)) {
        UMCS_ModuleHeader header;
        uint64_t code[1];
    } module;
    module.header.magic = UMCS_MAGIC;
    module.header.version_major = UMCS_VERSION_MAJOR;
    module.header.version_minor = UMCS_VERSION_MINOR;
    module.header.instr_count = 1;
    module.header.capability_bits = 0;
    module.header.reserved = 0;
    module.code[0] = umcs_encode_r(UMCS_OP_EXIT, 0, 0, 0, 0, 0, 0);

    int vs = gfx2d_gpu3d_shader_validate(g, GPU3D_STAGE_VERTEX,
                                         &module, sizeof(module));
    if (vs == GPU3D_ERR_NOSYS) {
        printf("[SKIP] active backend has no UMCS shader support\n");
        g_skip++;
        return;
    }
    check(vs == 0, "MVC3 backend accepts UMCS vertex shader");
    int fs = gfx2d_gpu3d_shader_validate(g, GPU3D_STAGE_FRAGMENT,
                                         &module, sizeof(module));
    check(fs == 0, "MVC3 backend accepts UMCS fragment shader");

    UMCS_ModuleHeader invalid = module.header;
    invalid.magic = 0;
    int bad = gfx2d_gpu3d_shader_validate(g, GPU3D_STAGE_FRAGMENT,
                                         &invalid, sizeof(invalid));
    check(bad != 0, "MVC3 backend rejects malformed UMCS module");
}

static void test_gpu3d_render_demo(gfx2d_t *g, const gfx2d_info_t *fi) {
    printf("-- visible shader-rendered 3D cube\n");
    if (!(fi->caps & (1u << 7))) {
        printf("[SKIP] driver does not advertise the 3D pipeline\n");
        g_skip++;
        return;
    }
    gfx2d_cursor_show(g, 0);
    int rc = gfx2d_gpu3d_render_demo(g, 0.0f);
    if (rc == 0) {
        check(1, "MVC3 rendered and presented the shader cube");
    } else if (rc == GPU3D_ERR_NOSYS) {
        printf("[SKIP] active backend has no programmable 3D support\n");
        g_skip++;
    } else {
        printf("       render request rc=%d\n", rc);
        check(0, "MVC3 rendered and presented the shader cube");
    }
}

/* ------------------------------------------------------------------ */
/*  Cursor                                                             */
/* ------------------------------------------------------------------ */

static void test_cursor(gfx2d_t *g, const gfx2d_info_t *fi) {
    printf("-- cursor\n");
    const int32_t W = (int32_t)fi->width, H = (int32_t)fi->height;

    static uint32_t img[16 * 16];
    for (int y = 0; y < 16; y++)
        for (int x = 0; x < 16; x++)
            img[y * 16 + x] = (x == 0 || y == 0 || x == 15 || y == 15)
                            ? 0xFFFFFFFFu
                            : (x == y ? 0xFFFF0000u : 0x80000000u);

    if (gfx2d_cursor_set(g, 16, 16, 0, 0, img) != 0) {
        printf("[SKIP] cursor not supported by this driver\n");
        g_skip++;
        return;
    }
    check(gfx2d_cursor_show(g, 1) == 0, "cursor show");

    static const int32_t pos[][2] = {
        { 300, 300 }, { 0, 0 }, { -8, -8 }, { -100, 40 }, { 40, -100 }
    };
    int ok = 1;
    for (unsigned i = 0; i < 5; i++) {
        ok &= (gfx2d_cursor_move(g, pos[i][0], pos[i][1]) == 0);
        flush_all(g);
    }
    int32_t far[][2] = { { W - 8, H - 8 }, { W, H }, { W + 100, H + 100 },
                         { 0x7FFFFFF0, 0x7FFFFFF0 }, { (int32_t)0x80000010, 5 } };
    for (unsigned i = 0; i < 5; i++) {
        ok &= (gfx2d_cursor_move(g, far[i][0], far[i][1]) == 0);
        flush_all(g);
    }
    check(ok, "cursor moves incl. off-screen and extreme coordinates");

    gfx2d_cursor_move(g, W / 2, H / 2);
    flush_all(g);
}

/* ------------------------------------------------------------------ */
/*  Compute (GPU3D_CAPF_COMPUTE)                                       */
/* ------------------------------------------------------------------ */

typedef struct { uint32_t shader, cbuf; uint32_t *cmap; } cs_t;

static int cs_load(gfx2d_t *g, cs_t *k, const void *umcs, uint32_t bytes) {
    void *p;
    if (gfx2d_compute_shader_create(g, umcs, bytes, &k->shader) != 0) return -1;
    if (gfx2d_compute_constants_create(g, 4096, &k->cbuf, &p) != 0) return -1;
    k->cmap = (uint32_t *)p;
    return 0;
}

static void test_compute(gfx2d_t *g) {
    printf("-- compute\n");
    int sup = gfx2d_compute_supported(g);

    /* A storage buffer must be refused wherever compute is not advertised. */
    {
        gfx2d_gpu3d_bo_desc_t d;
        memset(&d, 0, sizeof(d));
        d.size_bytes = 4096;
        d.usage = GPU3D_BO_STORAGE | GPU3D_BO_CPU_MAP;
        uint32_t h = 0;
        int rc = gfx2d_gpu3d_bo_create(g, &d, &h, NULL);
        if (sup == 1) { check(rc == 0, "storage buffer accepted with compute"); if (!rc) gfx2d_gpu3d_bo_destroy(g, h); }
        else if (sup == 0) check(rc != 0, "storage buffer refused without compute");
        else { printf("[SKIP] no GPU3D caps\n"); g_skip++; return; }
    }
    if (sup != 1) {
        uint32_t sh;
        check(gfx2d_compute_shader_create(g, cs_scan_umcs, sizeof(cs_scan_umcs), &sh) != 0,
              "compute shader refused without compute");
        printf("[SKIP] compute not advertised by this backend\n");
        g_skip++;
        return;
    }

    /* 1. shared memory + barrier + branches: per-group sum of 64 ints */
    {
        cs_t k;
        uint32_t in_h, out_h; void *in_p, *out_p;
        int ok = cs_load(g, &k, cs_scan_umcs, sizeof(cs_scan_umcs)) == 0 &&
                 gfx2d_compute_buffer_create(g, 256 * 4, 0, &in_h, &in_p, NULL) == 0 &&
                 gfx2d_compute_buffer_create(g, 4 * 4, 0, &out_h, &out_p, NULL) == 0;
        check(ok, "compute: create scan kernel and buffers");
        if (ok) {
            int32_t *in = (int32_t *)in_p; volatile int32_t *out = (volatile int32_t *)out_p;
            int32_t want[4] = { 0, 0, 0, 0 };
            for (int i = 0; i < 256; i++) { in[i] = (i * 37 + 5) % 211 - 100; want[i / 64] += in[i]; }
            for (int i = 0; i < 4; i++) out[i] = -1;
            gfx2d_compute_dispatch_t d;
            memset(&d, 0, sizeof(d));
            d.shader = k.shader; d.groups_x = 4; d.groups_y = 1; d.groups_z = 1;
            d.storage[0].buffer = in_h;  d.storage[0].size = 256 * 4;
            d.storage[1].buffer = out_h; d.storage[1].size = 4 * 4; d.storage[1].writable = 1;
            check(gfx2d_compute_run(g, &d, 20000) == 0, "compute: scan dispatch completes");
            check(out[0] == want[0] && out[1] == want[1] && out[2] == want[2] && out[3] == want[3],
                  "compute: work-group sums exact (shared memory + barrier)");
        }
    }

    /* 2. atomics in shared and global memory */
    {
        cs_t k;
        uint32_t d_h, h_h; void *d_p, *h_p;
        enum { CNT = 5000 };
        int ok = cs_load(g, &k, cs_histogram_umcs, sizeof(cs_histogram_umcs)) == 0 &&
                 gfx2d_compute_buffer_create(g, CNT * 4, 0, &d_h, &d_p, NULL) == 0 &&
                 gfx2d_compute_buffer_create(g, 256 * 4, 0, &h_h, &h_p, NULL) == 0;
        check(ok, "compute: create histogram kernel and buffers");
        if (ok) {
            uint32_t *data = (uint32_t *)d_p; volatile int32_t *hist = (volatile int32_t *)h_p;
            static int32_t want[256];
            uint32_t s = 12345;
            for (int i = 0; i < CNT; i++) { s = s * 1664525u + 1013904223u; data[i] = s >> 7; want[data[i] & 255]++; }
            for (int i = 0; i < 256; i++) hist[i] = 0;
            k.cmap[0] = CNT;
            gfx2d_compute_dispatch_t d;
            memset(&d, 0, sizeof(d));
            d.shader = k.shader; d.groups_x = 3; d.groups_y = 1; d.groups_z = 1;
            d.storage[0].buffer = d_h; d.storage[0].size = CNT * 4;
            d.storage[1].buffer = h_h; d.storage[1].size = 256 * 4; d.storage[1].writable = 1;
            d.constants = k.cbuf; d.constants_size = 4;
            check(gfx2d_compute_run(g, &d, 20000) == 0, "compute: histogram dispatch completes");
            int bad = 0;
            for (int i = 0; i < 256; i++) if (hist[i] != want[i]) bad++;
            check(bad == 0, "compute: histogram exact (atomics, uneven trip counts)");
        }
    }

    /* 3. 2D groups, uniforms, float loops, no barrier */
    {
        cs_t k;
        uint32_t o_h; void *o_p;
        enum { W = 40, H = 24 };
        int ok = cs_load(g, &k, cs_mandelbrot_umcs, sizeof(cs_mandelbrot_umcs)) == 0 &&
                 gfx2d_compute_buffer_create(g, W * H * 4, 0, &o_h, &o_p, NULL) == 0;
        check(ok, "compute: create mandelbrot kernel and buffer");
        if (ok) {
            volatile int32_t *o = (volatile int32_t *)o_p;
            for (int i = 0; i < W * H; i++) o[i] = -1;
            union { float f; uint32_t u; } a, b, c;
            a.f = -0.6f; b.f = 0.0f; c.f = 0.08f;
            k.cmap[0] = W; k.cmap[1] = H; k.cmap[2] = 60;
            k.cmap[3] = a.u; k.cmap[4] = b.u; k.cmap[5] = c.u;
            gfx2d_compute_dispatch_t d;
            memset(&d, 0, sizeof(d));
            d.shader = k.shader; d.groups_x = (W + 7) / 8; d.groups_y = (H + 7) / 8; d.groups_z = 1;
            d.storage[0].buffer = o_h; d.storage[0].size = W * H * 4; d.storage[0].writable = 1;
            d.constants = k.cbuf; d.constants_size = 24;
            check(gfx2d_compute_run(g, &d, 20000) == 0, "compute: mandelbrot dispatch completes");
            int inside = 0, outside = 0, unwritten = 0;
            for (int i = 0; i < W * H; i++) {
                if (o[i] < 0) unwritten++;
                else if (o[i] >= 60) inside++;
                else if (o[i] < 5) outside++;
            }
            check(unwritten == 0 && inside > 20 && outside > 20,
                  "compute: every pixel written, set and background both present");
        }
    }

    /* 4. the validator refuses nonsense before it reaches the GPU */
    {
        cs_t k;
        uint32_t b_h; void *b_p;
        if (cs_load(g, &k, cs_scan_umcs, sizeof(cs_scan_umcs)) == 0 &&
            gfx2d_compute_buffer_create(g, 4096, 0, &b_h, &b_p, NULL) == 0) {
            uint64_t fence;
            uint32_t bos[1] = { b_h };
            const uint32_t big[] = {
                GPU3D_CMD_HDR(GPU3D_OP_BIND_SHADER, 3), GPU3D_STAGE_COMPUTE, 0,
                GPU3D_CMD_HDR(GPU3D_OP_DISPATCH, 4), GPU3D_COMPUTE_MAX_GROUPS + 1u, 1, 1 };
            check(gfx2d_gpu3d_submit(g, big, 7, bos, 1, &k.shader, 1, &fence) != 0,
                  "compute: dispatch above the group limit is refused");
            const uint32_t unaligned[] = {
                GPU3D_CMD_HDR(GPU3D_OP_SET_STORAGE_BUFFER, 6), 0, 0, 4, 64, 0 };
            check(gfx2d_gpu3d_submit(g, unaligned, 6, bos, 1, &k.shader, 1, &fence) != 0,
                  "compute: storage offset not a multiple of 256 is refused");
            const uint32_t nobind[] = {
                GPU3D_CMD_HDR(GPU3D_OP_DISPATCH, 4), 1, 1, 1 };
            check(gfx2d_gpu3d_submit(g, nobind, 4, bos, 1, &k.shader, 1, &fence) != 0,
                  "compute: dispatch with no compute shader bound is refused");
        }
    }
}

/* ------------------------------------------------------------------ */

int md_main(long argc, char **argv) {
    (void)argc; (void)argv;
    printf("gputest — MVC3 2D/3D regression test\n");

    gfx2d_t g;
    if (gfx2d_open(&g) != 0) {
        printf("gputest: gfx2d_open failed\n");
        return 1;
    }
    gfx2d_info_t info;
    if (gfx2d_get_info(&g, &info) != 0) {
        printf("gputest: gfx2d_get_info failed\n");
        gfx2d_close(&g);
        return 1;
    }
    printf("driver=%s %ux%u pitch=%u bpp=%u caps=0x%x\n", info.driver,
           info.width, info.height, info.pitch, info.bpp, info.caps);
    printf("(3D pipeline bit 7: %s)\n",
           (info.caps & (1u << 7)) ? "advertised" : "not advertised");

    test_surface_fill(&g);
    test_screen_fill(&g, &info);
    test_screen_blit(&g, &info);
    test_present_surface(&g, &info);
    test_gpu3d(&g, &info);
    test_gpu3d_shaders(&g, &info);
    test_cursor(&g, &info);
    test_gpu3d_render_demo(&g, &info);
    test_compute(&g);

    printf("\nresult: %d passed, %d failed, %d skipped\n", g_pass, g_fail, g_skip);
    printf(g_fail ? "gputest: FAILED\n" : "gputest: OK\n");

    for (volatile uint32_t i = 0; i < HOLD_SPINS; i++);
    gfx2d_close(&g);
    return g_fail ? 1 : 0;
}
