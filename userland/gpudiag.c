/* gpudiag - GPU information and quick health checks.
 *   gpudiag --info         what the GPU and driver report
 *   gpudiag --diagnostic   quick checks, then where to go next */
#include "libc/libc.h"
#include "gfx2d.h"
#include "computedemo_shaders.h"

static int g_bad;
static void check(int ok, const char *what) {
    printf("  [%s] %s\n", ok ? " OK " : "FAIL", what);
    if (!ok) g_bad++;
}
static const char *yes(int v) { return v ? "yes" : "no"; }

static void show_info(gfx2d_t *g) {
    gfx2d_info_t i;
    if (gfx2d_get_info(g, &i) == 0) {
        printf("Display\n  driver      %s\n  resolution  %ux%u, %u bpp\n"
               "  pitch       %u bytes\n  format      %u\n  caps        0x%x\n",
               i.driver, i.width, i.height, i.bpp, i.pitch, i.fmt, i.caps);
    } else {
        printf("Display: query failed\n");
    }
    gfx2d_gpu3d_caps_t c;
    if (gfx2d_gpu3d_get_caps(g, &c) != 0) {
        printf("3D: not available on this backend\n");
        return;
    }
    printf("3D\n  ABI version       %u\n  flags             0x%x\n",
           c.abi_version, c.flags);
    printf("  shaders           %s\n  compute           %s\n",
           yes(c.flags & GPU3D_CAPF_PROGRAMMABLE), yes(c.flags & GPU3D_CAPF_COMPUTE));
    printf("  depth buffer      %s\n  dedicated VRAM    %s (%llu MB)\n",
           yes(c.flags & GPU3D_CAPF_DEPTH), yes(c.flags & GPU3D_CAPF_VRAM),
           (unsigned long long)(c.vram_bytes >> 20));
    printf("Limits\n  texture size      %u\n  render targets    %u\n"
           "  vertex attributes %u\n  stream dwords     %u\n",
           c.max_texture_dim, c.max_render_targets, c.max_vertex_attrs,
           c.max_stream_dwords);
    printf("  buffers per job   %u\n  shaders per job   %u\n  largest buffer    %llu MB\n",
           c.max_bos, c.max_shaders, (unsigned long long)(c.max_bo_bytes >> 20));
}

/* work-group sums: needs loops, branches, shared memory and a barrier */
static int compute_works(gfx2d_t *g) {
    uint32_t sh, in_h, out_h;
    void *ip, *op;
    if (gfx2d_compute_shader_create(g, cs_scan_umcs, sizeof(cs_scan_umcs), &sh) ||
        gfx2d_compute_buffer_create(g, 256 * 4, 0, &in_h, &ip, NULL) ||
        gfx2d_compute_buffer_create(g, 4 * 4, 0, &out_h, &op, NULL))
        return 0;
    int32_t *in = (int32_t *)ip, want[4] = { 0, 0, 0, 0 };
    volatile int32_t *out = (volatile int32_t *)op;
    for (int i = 0; i < 256; i++) { in[i] = i * 3 - 100; want[i / 64] += in[i]; }
    for (int i = 0; i < 4; i++) out[i] = -1;
    gfx2d_compute_dispatch_t d;
    memset(&d, 0, sizeof(d));
    d.shader = sh; d.groups_x = 4; d.groups_y = d.groups_z = 1;
    d.storage[0].buffer = in_h;  d.storage[0].size = 256 * 4;
    d.storage[1].buffer = out_h; d.storage[1].size = 4 * 4; d.storage[1].writable = 1;
    if (gfx2d_compute_run(g, &d, 5000)) return 0;
    return out[0] == want[0] && out[1] == want[1] &&
           out[2] == want[2] && out[3] == want[3];
}

static void diagnose(gfx2d_t *g) {
    printf("Quick checks\n");
    gfx2d_info_t i;
    check(gfx2d_get_info(g, &i) == 0 && i.width && i.height, "display info");
    uint64_t surf;
    uint32_t pitch, size, p2, fmt;
    void *map;
    check(gfx2d_alloc_surface(g, 64, 64, &surf, &pitch) == 0 &&
          gfx2d_map_buf(g, surf, &map, &size, &p2, &fmt) == 0, "surface allocate and map");
    gfx2d_gpu3d_caps_t c;
    check(gfx2d_gpu3d_get_caps(g, &c) == 0, "3D capability query");
    if (gfx2d_compute_supported(g) == 1)
        check(compute_works(g), "compute: loops and barrier give correct sums");
    else
        printf("  [SKIP] compute not advertised\n");
    if (g_bad)
        printf("\n%d check(s) failed. Run gputest to find out what is wrong.\n", g_bad);
    else
        printf("\nQuick checks passed. If something still looks wrong, run gputest.\n");
}

int md_main(long argc, char **argv) {
    int info = argc == 2 && strcmp(argv[1], "--info") == 0;
    int diag = argc == 2 && strcmp(argv[1], "--diagnostic") == 0;
    if (!info && !diag) {
        printf("usage: gpudiag --info | --diagnostic\n");
        return 2;
    }
    gfx2d_t g;
    if (gfx2d_open(&g) != 0) {
        printf("gpudiag: cannot open the GPU device. Run gputest for details.\n");
        return 1;
    }
    if (info) show_info(&g);
    else diagnose(&g);
    gfx2d_close(&g);
    return g_bad ? 1 : 0;
}