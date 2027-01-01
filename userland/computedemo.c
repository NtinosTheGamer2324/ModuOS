/*
 * computedemo - compute shaders on the GPU, checked against the CPU.
 *
 *   computedemo [mandel|nbody|hist|all] [frames]
 *
 * Three UMCS compute kernels, written in MDSL (shaders/compute/*.comp.mdsl,
 * built into computedemo_shaders.h by shaders/compute/gen_header.py), run
 * through gfx2d_compute_* -> MVC3 -> VirtIOGPU -> VirGL compute:
 *
 *   mandel  escape-time Mandelbrot, 1 invocation per pixel, an animated zoom
 *           shown on screen. Millions of independent float loops.
 *   nbody   all-pairs gravity, 4096 bodies = 16.7 million interactions per
 *           step, 1 invocation per body.
 *   hist    256-bin histogram of 2M values using shared memory, atomics and a
 *           work-group barrier. Integer-exact: every bin is compared.
 *
 * Every result is verified on the CPU, and the CPU timings are measured on a
 * sample and scaled up (clearly labelled), because the full CPU run of the
 * first two takes minutes under emulation: that is the point. Histogram is a
 * correctness test, not a race: a CPU is fine at it.
 *
 * The GPU times include the copies to and from the host.
 */
#include "libc/libc.h"
#include "gfx2d.h"
#include "computedemo_shaders.h"

static int g_fail;
static void check(int ok, const char *what) {
    if (!ok) g_fail++;
    printf("  [%s] %s\n", ok ? "PASS" : "FAIL", what);
}

static uint32_t g_rng = 0x1234567u;
static uint32_t rnd(void) {
    g_rng ^= g_rng << 13; g_rng ^= g_rng >> 17; g_rng ^= g_rng << 5;
    return g_rng;
}
static float frand(float lo, float hi) {
    return lo + (hi - lo) * (float)(rnd() & 0xFFFFFFu) / 16777216.0f;
}
static double sqrt_d(double v) {
    double r;
    __asm__("sqrtsd %1, %0" : "=x"(r) : "x"(v));
    return r;
}
static float absf(float v) { return v < 0 ? -v : v; }

/* tiny helpers for building a uniform block: tightly packed 4-byte values */
static void put_i(uint32_t *u, int idx, int32_t v) { u[idx] = (uint32_t)v; }
static void put_f(uint32_t *u, int idx, float v) { union { float f; uint32_t u; } c; c.f = v; u[idx] = c.u; }

typedef struct {
    gfx2d_t *g;
    uint32_t shader;
    uint32_t cbuf;
    uint32_t *cmap;
} kernel_t;

static int kernel_init(gfx2d_t *g, kernel_t *k, const void *umcs, uint32_t bytes) {
    k->g = g;
    int rc = gfx2d_compute_shader_create(g, umcs, bytes, &k->shader);
    if (rc) { printf("  shader rejected: %d\n", rc); return rc; }
    void *p;
    rc = gfx2d_compute_constants_create(g, 4096, &k->cbuf, &p);
    k->cmap = (uint32_t *)p;
    return rc;
}

/* ------------------------------------------------------------------ */
/*  Mandelbrot                                                         */
/* ------------------------------------------------------------------ */

static uint32_t palette(int i, int max_iter) {
    if (i >= max_iter) return 0xFF000000u;
    float t = (float)i * 0.045f;
    /* three phase-shifted triangle waves: cheap and colourful */
    float r = absf(((t * 0.5f) - (float)(int)(t * 0.5f)) * 2.0f - 1.0f);
    float gg = absf((((t + 0.33f) * 0.5f) - (float)(int)((t + 0.33f) * 0.5f)) * 2.0f - 1.0f);
    float b = absf((((t + 0.66f) * 0.5f) - (float)(int)((t + 0.66f) * 0.5f)) * 2.0f - 1.0f);
    return 0xFF000000u | ((uint32_t)(r * 255.0f) << 16) | ((uint32_t)(gg * 255.0f) << 8) |
           (uint32_t)(b * 255.0f);
}

static int cpu_mandel(int px, int py, int w, int h, int max_iter,
                      float cx, float cy, float scale) {
    float x0 = cx + ((float)px - (float)w * 0.5f) * scale;
    float y0 = cy + ((float)py - (float)h * 0.5f) * scale;
    float x = 0, y = 0;
    int i = 0;
    while (i < max_iter && x * x + y * y <= 4.0f) {
        float t = x * x - y * y + x0;
        y = 2.0f * x * y + y0;
        x = t;
        i++;
    }
    return i;
}

static void demo_mandel(gfx2d_t *g, const gfx2d_info_t *info, int frames) {
    printf("== Mandelbrot\n");
    int W = (int)(info->width > 1024 ? 1024 : info->width);
    int H = (int)(info->height > 768 ? 768 : info->height);
    const int MAXI = 600;
    const float CX = -0.743643887037151f, CY = 0.131825904205330f;  /* seahorse valley */

    kernel_t k;
    if (kernel_init(g, &k, cs_mandelbrot_umcs, sizeof(cs_mandelbrot_umcs))) { g_fail++; return; }

    uint32_t ibuf; void *ip; uint64_t isz;
    if (gfx2d_compute_buffer_create(g, (uint64_t)W * H * 4, GFX2D_COMPUTE_DIRTY_TRACKED,
                                    &ibuf, &ip, &isz)) {
        printf("  buffer alloc failed\n"); g_fail++; return;
    }
    int32_t *iters = (int32_t *)ip;

    uint64_t surf = 0; uint32_t spitch = 0; void *saddr = NULL;
    uint32_t ssz = 0, sp2 = 0, sf = 0;
    int have_surface = gfx2d_alloc_surface(g, (uint32_t)W, (uint32_t)H, &surf, &spitch) == 0 &&
                       gfx2d_map_buf(g, surf, &saddr, &ssz, &sp2, &sf) == 0;

    gfx2d_compute_dispatch_t d;
    memset(&d, 0, sizeof(d));
    d.shader = k.shader;
    d.groups_x = (uint32_t)(W + 7) / 8;
    d.groups_y = (uint32_t)(H + 7) / 8;
    d.groups_z = 1;
    d.storage[0].buffer = ibuf;
    d.storage[0].size = (uint32_t)((uint64_t)W * H * 4);
    d.storage[0].writable = 1;
    d.constants = k.cbuf;
    d.constants_size = 6 * 4;

    float scale = 3.0f / (float)W;
    uint64_t gpu_total = 0, color_total = 0;
    float first_scale = scale;
    for (int f = 0; f < frames; f++) {
        put_i(k.cmap, 0, W); put_i(k.cmap, 1, H); put_i(k.cmap, 2, MAXI);
        put_f(k.cmap, 3, CX); put_f(k.cmap, 4, CY); put_f(k.cmap, 5, scale);
        uint64_t t0 = time_ms();
        int rc = gfx2d_compute_run(g, &d, 30000);
        uint64_t t1 = time_ms();
        if (rc) { printf("  dispatch failed: %d\n", rc); g_fail++; return; }
        gpu_total += t1 - t0;

        if (have_surface) {
            uint32_t *px = (uint32_t *)saddr;
            uint32_t stride = sp2 / 4;
            for (int y = 0; y < H; y++)
                for (int x = 0; x < W; x++)
                    px[(uint32_t)y * stride + (uint32_t)x] = palette(iters[y * W + x], MAXI);
            gfx2d_present_surface(g, surf, 0, 0, 0, 0);
            color_total += time_ms() - t1;
        }
        if (f == 0) {
            /* verify frame 0 against the CPU on a sample, and time that sample */
            const int STEP = 16;
            int n = 0, exact = 0, near = 0;
            uint64_t c0 = time_ms();
            for (int y = 0; y < H; y += STEP)
                for (int x = 0; x < W; x += STEP) {
                    int want = cpu_mandel(x, y, W, H, MAXI, CX, CY, scale);
                    int got = iters[y * W + x];
                    n++;
                    if (got == want) exact++;
                    else if (got - want <= 3 && want - got <= 3) near++;
                }
            uint64_t cpu_ms = time_ms() - c0;
            uint64_t est = cpu_ms * (uint64_t)STEP * STEP;
            printf("  frame 0: GPU %llu ms for %dx%d (%d px, up to %d iterations each)\n",
                   (unsigned long long)(t1 - t0), W, H, W * H, MAXI);
            printf("  CPU: %llu ms for %d sample pixels -> ~%llu ms for the frame (scaled)\n",
                   (unsigned long long)cpu_ms, n, (unsigned long long)est);
            if (t1 - t0) printf("  speed-up ~%llux\n", (unsigned long long)(est / (t1 - t0)));
            printf("  samples: %d exact, %d within 3 iterations (float rounding), %d off\n",
                   exact, near, n - exact - near);
            /* pixels on the set boundary are chaotic: rounding alone (e.g. the
             * GPU fusing multiply-add) moves their count by hundreds */
            check((exact + near) * 100 >= n * 99 && exact * 10 >= n * 9,
                  "GPU Mandelbrot matches the CPU (>=90% exact, >=99% within 3)");
        }
        scale *= 0.93f;
    }
    printf("  %d frames, zoom %dx: %llu ms GPU per frame%s\n", frames,
           (int)(first_scale / (scale / 0.93f)),
           (unsigned long long)(gpu_total / (uint64_t)(frames ? frames : 1)),
           have_surface ? "" : " (no surface: not shown)");
    if (have_surface)
        printf("  (colouring on the CPU: %llu ms per frame)\n",
               (unsigned long long)(color_total / (uint64_t)(frames ? frames : 1)));
}

/* ------------------------------------------------------------------ */
/*  N-body                                                             */
/* ------------------------------------------------------------------ */

static void demo_nbody(gfx2d_t *g, int steps) {
    printf("== N-body (all pairs)\n");
    enum { N = 4096, SAMPLE = 16 };
    const float EPS2 = 0.05f;

    kernel_t k;
    if (kernel_init(g, &k, cs_nbody_umcs, sizeof(cs_nbody_umcs))) { g_fail++; return; }

    uint32_t pbuf, abuf; void *pp, *ap;
    if (gfx2d_compute_buffer_create(g, N * 16, 0, &pbuf, &pp, NULL) ||
        gfx2d_compute_buffer_create(g, N * 16, GFX2D_COMPUTE_DIRTY_TRACKED, &abuf, &ap, NULL)) {
        printf("  buffer alloc failed\n"); g_fail++; return;
    }
    float *pos = (float *)pp, *acc = (float *)ap;
    for (int i = 0; i < N; i++) {
        pos[i * 4] = frand(-10, 10); pos[i * 4 + 1] = frand(-10, 10);
        pos[i * 4 + 2] = frand(-10, 10); pos[i * 4 + 3] = frand(0.5f, 2.0f);
    }
    put_i(k.cmap, 0, N); put_f(k.cmap, 1, EPS2);

    gfx2d_compute_dispatch_t d;
    memset(&d, 0, sizeof(d));
    d.shader = k.shader;
    d.groups_x = N / 64; d.groups_y = 1; d.groups_z = 1;
    d.storage[0].buffer = pbuf; d.storage[0].size = N * 16;
    d.storage[1].buffer = abuf; d.storage[1].size = N * 16; d.storage[1].writable = 1;
    d.constants = k.cbuf; d.constants_size = 8;

    uint64_t t0 = time_ms();
    for (int s = 0; s < steps; s++) {
        int rc = gfx2d_compute_run(g, &d, 60000);
        if (rc) { printf("  dispatch failed: %d\n", rc); g_fail++; return; }
    }
    uint64_t gpu = (time_ms() - t0) / (uint64_t)steps;
    double inter = (double)N * N;
    printf("  GPU: %llu ms per step, %d bodies = %d million interactions\n",
           (unsigned long long)gpu, N, (int)(inter / 1e6));

    uint64_t c0 = time_ms();
    float worst = 0;
    for (int s = 0; s < SAMPLE; s++) {
        int i = (s * 257 + 11) % N;
        double ax = 0, ay = 0, az = 0;
        for (int j = 0; j < N; j++) {
            double dx = pos[j * 4] - pos[i * 4], dy = pos[j * 4 + 1] - pos[i * 4 + 1];
            double dz = pos[j * 4 + 2] - pos[i * 4 + 2];
            double r2 = dx * dx + dy * dy + dz * dz + EPS2;
            double inv = 1.0 / sqrt_d(r2);
            double sc = pos[j * 4 + 3] * inv * inv * inv;
            ax += dx * sc; ay += dy * sc; az += dz * sc;
        }
        double want[3] = { ax, ay, az };
        for (int c = 0; c < 3; c++) {
            float e = absf((float)(acc[i * 4 + c] - want[c])) /
                      (absf((float)want[c]) + 1e-3f);
            if (e > worst) worst = e;
        }
    }
    uint64_t cpu = time_ms() - c0;
    uint64_t est = cpu * (N / SAMPLE);
    printf("  CPU: %llu ms for %d bodies -> ~%llu ms for the step (scaled)\n",
           (unsigned long long)cpu, SAMPLE, (unsigned long long)est);
    if (gpu) printf("  speed-up ~%llux\n", (unsigned long long)(est / gpu));
    printf("  worst relative error on the sample: %d parts per million\n",
           (int)(worst * 1e6f));
    check(worst < 2e-3f, "GPU accelerations match the CPU (float32 vs double, < 2e-3)");
}

/* ------------------------------------------------------------------ */
/*  Histogram                                                          */
/* ------------------------------------------------------------------ */

static void demo_hist(gfx2d_t *g) {
    printf("== Histogram (shared memory + atomics + barrier)\n");
    enum { COUNT = 2 * 1024 * 1024, GROUPS = 128 };

    kernel_t k;
    if (kernel_init(g, &k, cs_histogram_umcs, sizeof(cs_histogram_umcs))) { g_fail++; return; }

    uint32_t dbuf, hbuf; void *dp, *hp;
    if (gfx2d_compute_buffer_create(g, (uint64_t)COUNT * 4, 0, &dbuf, &dp, NULL) ||
        gfx2d_compute_buffer_create(g, 256 * 4, 0, &hbuf, &hp, NULL)) {
        printf("  buffer alloc failed\n"); g_fail++; return;
    }
    uint32_t *data = (uint32_t *)dp;
    volatile int32_t *hist = (volatile int32_t *)hp;
    static int32_t want[256];
    for (int i = 0; i < COUNT; i++) {
        /* skewed, so bins differ a lot */
        uint32_t v = rnd();
        data[i] = (v & 1) ? (v >> 8) : (v >> 8) & 0x3F;
        want[data[i] & 255]++;
    }
    for (int i = 0; i < 256; i++) hist[i] = 0;
    put_i(k.cmap, 0, COUNT);

    gfx2d_compute_dispatch_t d;
    memset(&d, 0, sizeof(d));
    d.shader = k.shader;
    d.groups_x = GROUPS; d.groups_y = 1; d.groups_z = 1;
    d.storage[0].buffer = dbuf; d.storage[0].size = COUNT * 4;
    d.storage[1].buffer = hbuf; d.storage[1].size = 256 * 4; d.storage[1].writable = 1;
    d.constants = k.cbuf; d.constants_size = 4;

    uint64_t t0 = time_ms();
    int rc = gfx2d_compute_run(g, &d, 60000);
    uint64_t gpu = time_ms() - t0;
    if (rc) { printf("  dispatch failed: %d\n", rc); g_fail++; return; }

    int bad = 0; int64_t total = 0;
    for (int i = 0; i < 256; i++) { if (hist[i] != want[i]) bad++; total += hist[i]; }
    printf("  GPU: %llu ms for %d values (%d groups x 64 invocations)\n",
           (unsigned long long)gpu, COUNT, GROUPS);
    printf("  bins differing from the CPU: %d, total counted %lld of %d\n",
           bad, (long long)total, COUNT);
    check(bad == 0 && total == COUNT, "all 256 bins exact");
}

/* ------------------------------------------------------------------ */

static int streq(const char *a, const char *b) { return strcmp(a, b) == 0; }

int md_main(long argc, char **argv) {
    const char *what = argc > 1 ? argv[1] : "all";
    int frames = argc > 2 ? atoi(argv[2]) : 40;
    if (frames < 1) frames = 1;

    gfx2d_t g;
    if (gfx2d_open(&g) != 0) { printf("computedemo: cannot open the GPU device\n"); return 1; }
    gfx2d_info_t info;
    if (gfx2d_get_info(&g, &info) != 0) { printf("computedemo: no display info\n"); return 1; }
    printf("computedemo on %s (%ux%u)\n", info.driver, info.width, info.height);

    int sup = gfx2d_compute_supported(&g);
    if (sup != 1) {
        printf("This GPU backend has no compute (%s).\n"
               "Needs the VirtIOGPU driver on a host whose virglrenderer has compute\n"
               "(OpenGL 4.3 / ES 3.1); the driver tests this at boot.\n",
               sup < 0 ? "capability query failed" : "GPU3D_CAPF_COMPUTE not set");
        gfx2d_close(&g);
        return 2;
    }

    int all = streq(what, "all");
    if (all || streq(what, "hist"))   demo_hist(&g);
    if (all || streq(what, "nbody"))  demo_nbody(&g, 5);
    if (all || streq(what, "mandel")) demo_mandel(&g, &info, frames);

    printf("\n%s\n", g_fail ? "SOME CHECKS FAILED" : "all checks passed");
    gfx2d_close(&g);
    return g_fail ? 1 : 0;
}
