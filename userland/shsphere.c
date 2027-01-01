/*
 * shsphere - a spinning, lit sphere drawn entirely by shaders.
 *
 * Uses only the generic MVC3 GPU3D calls (gfx2d_gpu3d_*). The vertex buffer
 * is just a flat (u,v) grid: the vertex shader wraps it into a sphere,
 * rotates and projects it, and the fragment shader lights it per pixel.
 * An FPS counter (FNT text in a texture) is drawn as a second quad on top.
 * Shader sources are in shaders/. Press Ctrl+C to exit.
 */
#include "libc/libc.h"
#include "gfx2d.h"
#include "gpu3d_popup.h"
#include "lib_fnt.h"
#include "shsphere_shaders.h"

#define FONT_PRIMARY  "/ModuOS/shared/assets/fonts/Terminus.fnt"
#define FONT_FALLBACK "/ModuOS/shared/assets/fonts/Unicode.fnt"

#define GPU_CAP_3D   (1u << 7)

/* 1: every FPS_EVERY_MS print where a frame's time goes (ms per frame).
 * submit = enqueue, render = fence_wait for the render job (uploads + draw),
 * present = blit + scanout job, other = everything else (yield, label). */
#ifndef SHSPHERE_PROFILE
#define SHSPHERE_PROFILE 0
#endif
static inline uint64_t tsc(void) {
    uint32_t lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}

#define SLICES       48u
#define STACKS       24u
#define VERTS        (SLICES * STACKS * 6u)
#define STRIDE       (2u * sizeof(float))

#define SPIN_PER_MS  0.0015f
#define SPIN_MS      4189u       /* one full turn: TWO_PI / SPIN_PER_MS */
#define FPS_EVERY_MS 500u
#define LABEL_MAX    "FPS: 000000"
#define LABEL_MARGIN 8u
#define TEXT_STRIDE  (4u * sizeof(float))
#define TILT         0.45f

/* indices into the submit's bo / shader lists */
enum { BO_COLOR, BO_DEPTH, BO_VERTS, BO_CONSTS, BO_LABEL, BO_LABEL_VERTS, BO_COUNT };
enum { SH_VERTEX, SH_FRAGMENT, SH_TEXT_VERTEX, SH_TEXT_FRAGMENT, SH_COUNT };

static gfx2d_t  gfx;
static uint32_t bos[BO_COUNT];
static uint32_t shaders[SH_COUNT];
static uint32_t stream[192];
static uint32_t stream_len;

static fnt_font_t *font;
static uint32_t   *label_px;
static uint32_t    label_w, label_h, label_pitch;

static uint32_t fbits(float f) {
    union { float f; uint32_t u; } x;
    x.f = f;
    return x.u;
}

static void emit(uint32_t w) { stream[stream_len++] = w; }

static int make_image(uint32_t size, uint32_t format, uint32_t usage, uint32_t *bo) {
    gfx2d_gpu3d_bo_desc_t d;
    memset(&d, 0, sizeof(d));
    d.usage = usage;
    d.placement = GPU3D_PLACE_SYSTEM;
    d.format = format;
    d.width = size;
    d.height = size;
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

/* Two triangles per grid cell, each vertex is (u, v) in [0,1]. */
static void build_grid(float *out) {
    static const uint32_t corner[6][2] = {
        {0, 0}, {1, 0}, {1, 1}, {0, 0}, {1, 1}, {0, 1}
    };
    for (uint32_t y = 0; y < STACKS; y++)
        for (uint32_t x = 0; x < SLICES; x++)
            for (uint32_t k = 0; k < 6; k++) {
                *out++ = (float)(x + corner[k][0]) / (float)SLICES;
                *out++ = (float)(y + corner[k][1]) / (float)STACKS;
            }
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

/* Redraws the label texture: white text on an opaque black box. */
static void draw_label(const char *text) {
    for (uint32_t y = 0; y < label_h; y++) {
        uint32_t *row = (uint32_t *)((uint8_t *)label_px + (size_t)y * label_pitch);
        for (uint32_t x = 0; x < label_w; x++) row[x] = 0xFF000000u;
    }
    uint32_t pen = 0;
    for (; *text; text++) {
        fnt_glyph_t *gl = fnt_get_glyph(font, (uint32_t)(unsigned char)*text);
        if (!gl) continue;
        for (uint32_t y = 0; y < gl->bitmap_height && y < label_h; y++) {
            uint32_t *row = (uint32_t *)((uint8_t *)label_px + (size_t)y * label_pitch);
            for (uint32_t x = 0; x < gl->bitmap_width && pen + x < label_w; x++)
                if (fnt_get_pixel(gl, (int)x, (int)y)) row[pen + x] = 0xFFFFFFFFu;
        }
        pen += gl->width;
    }
}

/* The label's quad: (x, y, u, v), top-left corner of the render target. */
static void build_label_quad(float *out, uint32_t size) {
    static const float corner[6][2] = {
        {0, 0}, {1, 0}, {1, 1}, {0, 0}, {1, 1}, {0, 1}
    };
    for (uint32_t k = 0; k < 6; k++) {
        float px = (float)LABEL_MARGIN + corner[k][0] * (float)label_w;
        float py = (float)LABEL_MARGIN + corner[k][1] * (float)label_h;
        *out++ = px / (float)size * 2.0f - 1.0f;
        *out++ = 1.0f - py / (float)size * 2.0f;
        *out++ = corner[k][0];
        *out++ = corner[k][1];
    }
}

/* The frame's commands never change; only the constant and label data do. */
static void build_stream(uint32_t size) {
    stream_len = 0;

    emit(GPU3D_CMD_HDR(GPU3D_OP_SET_RENDER_TARGETS, 7));
    emit(1);
    emit(BO_COLOR); emit(GPU3D_NO_BO); emit(GPU3D_NO_BO); emit(GPU3D_NO_BO);
    emit(BO_DEPTH);

    emit(GPU3D_CMD_HDR(GPU3D_OP_SET_VIEWPORT, 7));
    emit(fbits(0.0f)); emit(fbits(0.0f));
    emit(fbits((float)size)); emit(fbits((float)size));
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
    emit(fbits(0.02f)); emit(fbits(0.02f)); emit(fbits(0.05f)); emit(fbits(1.0f));
    emit(fbits(1.0f)); emit(0);

    emit(GPU3D_CMD_HDR(GPU3D_OP_SET_VERTEX_LAYOUT, 6));
    emit(1);
    emit(0); emit(0); emit(GPU3D_FMT_R32G32_FLOAT); emit(0);

    emit(GPU3D_CMD_HDR(GPU3D_OP_SET_VERTEX_BUFFER, 5));
    emit(0); emit(BO_VERTS); emit(0); emit(STRIDE);

    emit(GPU3D_CMD_HDR(GPU3D_OP_SET_CONSTANT_BUFFER, 6));
    emit(GPU3D_STAGE_VERTEX); emit(0); emit(BO_CONSTS); emit(0);
    emit(2u * sizeof(float));

    emit(GPU3D_CMD_HDR(GPU3D_OP_BIND_SHADER, 3));
    emit(GPU3D_STAGE_VERTEX); emit(SH_VERTEX);
    emit(GPU3D_CMD_HDR(GPU3D_OP_BIND_SHADER, 3));
    emit(GPU3D_STAGE_FRAGMENT); emit(SH_FRAGMENT);

    emit(GPU3D_CMD_HDR(GPU3D_OP_DRAW, 4));
    emit(GPU3D_TOPO_TRIANGLE_LIST); emit(VERTS); emit(0);

    /* FPS label on top: no depth test, its own layout and shaders */
    emit(GPU3D_CMD_HDR(GPU3D_OP_SET_DEPTH_STENCIL, 5));
    emit(0); emit(0); emit(GPU3D_CMP_ALWAYS); emit(0);

    emit(GPU3D_CMD_HDR(GPU3D_OP_SET_SAMPLER, 6));
    emit(0);
    emit(GPU3D_FILTER_NEAREST); emit(GPU3D_FILTER_NEAREST);
    emit(GPU3D_WRAP_CLAMP); emit(GPU3D_WRAP_CLAMP);

    emit(GPU3D_CMD_HDR(GPU3D_OP_SET_TEXTURE, 4));
    emit(GPU3D_STAGE_FRAGMENT); emit(0); emit(BO_LABEL);

    emit(GPU3D_CMD_HDR(GPU3D_OP_SET_VERTEX_LAYOUT, 10));
    emit(2);
    emit(0); emit(0); emit(GPU3D_FMT_R32G32_FLOAT); emit(0);
    emit(0); emit(2u * sizeof(float)); emit(GPU3D_FMT_R32G32_FLOAT); emit(1);

    emit(GPU3D_CMD_HDR(GPU3D_OP_SET_VERTEX_BUFFER, 5));
    emit(0); emit(BO_LABEL_VERTS); emit(0); emit(TEXT_STRIDE);

    emit(GPU3D_CMD_HDR(GPU3D_OP_BIND_SHADER, 3));
    emit(GPU3D_STAGE_VERTEX); emit(SH_TEXT_VERTEX);
    emit(GPU3D_CMD_HDR(GPU3D_OP_BIND_SHADER, 3));
    emit(GPU3D_STAGE_FRAGMENT); emit(SH_TEXT_FRAGMENT);

    emit(GPU3D_CMD_HDR(GPU3D_OP_DRAW, 4));
    emit(GPU3D_TOPO_TRIANGLE_LIST); emit(6); emit(0);
}

static int fail(const char *what, int rc) {
    printf("shsphere: %s (%d)\n", what, rc);
    gfx2d_close(&gfx);      /* also releases every BO and shader */
    return 1;
}

int md_main(long argc, char **argv) {
    (void)argc; (void)argv;

    gfx2d_info_t info;
    gfx2d_gpu3d_caps_t caps;

    if (gfx2d_open(&gfx) != 0) {
        printf("shsphere: cannot open the display device\n");
        return 1;
    }
    int rc = gfx2d_get_info(&gfx, &info);
    if (rc) return fail("cannot query the display", rc);
    if (!(info.caps & GPU_CAP_3D)) return (gpu3d_popup_report(&gfx, "Shader Sphere", "display has no 3D pipeline", 0), fail("display has no 3D pipeline", 0));
    rc = gfx2d_gpu3d_get_caps(&gfx, &caps);
    if (rc) return (gpu3d_popup_report(&gfx, "Shader Sphere", "no 3D backend", 0), fail("no 3D backend", rc));
    if (!(caps.flags & GPU3D_CAPF_PROGRAMMABLE) || !(caps.flags & GPU3D_CAPF_DEPTH))
        return (gpu3d_popup_report(&gfx, "Shader Sphere", "backend lacks shaders or depth", 0), fail("backend lacks shaders or depth", 0));

    /* a square that fits the screen */
    uint32_t size = (info.width < info.height ? info.width : info.height) * 3u / 4u;
    if (size > caps.max_texture_dim) size = caps.max_texture_dim;

    rc = gfx2d_gpu3d_shader_create(&gfx, GPU3D_STAGE_VERTEX, sphere_vs_umcs,
                                   sizeof(sphere_vs_umcs), &shaders[SH_VERTEX]);
    if (rc) return (gpu3d_popup_report(&gfx, "Shader Sphere", "vertex shader rejected", 0), fail("vertex shader rejected", rc));
    rc = gfx2d_gpu3d_shader_create(&gfx, GPU3D_STAGE_FRAGMENT, sphere_fs_umcs,
                                   sizeof(sphere_fs_umcs), &shaders[SH_FRAGMENT]);
    if (rc) return (gpu3d_popup_report(&gfx, "Shader Sphere", "fragment shader rejected", 0), fail("fragment shader rejected", rc));

    rc = gfx2d_gpu3d_shader_create(&gfx, GPU3D_STAGE_VERTEX, overlay_vs_umcs,
                                   sizeof(overlay_vs_umcs), &shaders[SH_TEXT_VERTEX]);
    if (rc) return (gpu3d_popup_report(&gfx, "Shader Sphere", "label vertex shader rejected", 0), fail("label vertex shader rejected", rc));
    rc = gfx2d_gpu3d_shader_create(&gfx, GPU3D_STAGE_FRAGMENT, overlay_fs_umcs,
                                   sizeof(overlay_fs_umcs), &shaders[SH_TEXT_FRAGMENT]);
    if (rc) return (gpu3d_popup_report(&gfx, "Shader Sphere", "label fragment shader rejected", 0), fail("label fragment shader rejected", rc));

    font = load_font(FONT_PRIMARY);
    if (!font) font = load_font(FONT_FALLBACK);
    if (!font) return fail("cannot load a font", 0);
    label_w = (uint32_t)fnt_string_width(font, LABEL_MAX);
    label_h = font->header.glyph_height;

    void *tex = NULL, *tvb = NULL;
    gfx2d_gpu3d_bo_desc_t td;
    memset(&td, 0, sizeof(td));
    td.usage = GPU3D_BO_SAMPLED | GPU3D_BO_CPU_MAP | GPU3D_BO_DIRTY_TRACKED;
    td.placement = GPU3D_PLACE_SYSTEM;
    td.format = GPU3D_FMT_B8G8R8A8_UNORM;
    td.width = label_w;
    td.height = label_h;
    rc = gfx2d_gpu3d_bo_create(&gfx, &td, &bos[BO_LABEL], NULL);
    if (rc) return fail("label texture", rc);
    rc = gfx2d_gpu3d_bo_map(&gfx, bos[BO_LABEL], &tex, NULL, &label_pitch);
    if (rc || !tex) return fail("label texture map", rc);
    label_px = (uint32_t *)tex;
    rc = make_buffer(6u * TEXT_STRIDE, GPU3D_BO_VERTEX | GPU3D_BO_DIRTY_TRACKED,
                     &bos[BO_LABEL_VERTS], &tvb);
    if (rc) return fail("label vertex buffer", rc);

    void *vb = NULL, *cb = NULL;
    rc = make_buffer((uint64_t)VERTS * STRIDE, GPU3D_BO_VERTEX | GPU3D_BO_DIRTY_TRACKED,
                     &bos[BO_VERTS], &vb);
    if (rc) return fail("vertex buffer", rc);
    rc = make_buffer(4u * sizeof(float), GPU3D_BO_CONSTANT, &bos[BO_CONSTS], &cb);
    if (rc) return fail("constant buffer", rc);
    rc = make_image(size, GPU3D_FMT_D32_FLOAT, GPU3D_BO_DEPTH_STENCIL, &bos[BO_DEPTH]);
    if (rc) return fail("depth buffer", rc);
    rc = make_image(size, GPU3D_FMT_B8G8R8A8_UNORM,
                    GPU3D_BO_RENDER_TARGET | GPU3D_BO_SCANOUT, &bos[BO_COLOR]);
    if (rc) return fail("render target", rc);

    /* The vertex data and the label quad never change; the label texture only
     * changes when the FPS text does. Tell the GPU exactly what was written,
     * so it is not re-uploaded (a synchronous host round trip each) per frame.
     * The constant buffer is rewritten every frame and stays untracked. */
    build_grid((float *)vb);
    gfx2d_gpu3d_bo_dirty(&gfx, bos[BO_VERTS], 0, 0, (uint32_t)((uint64_t)VERTS * STRIDE), 1);
    build_label_quad((float *)tvb, size);
    gfx2d_gpu3d_bo_dirty(&gfx, bos[BO_LABEL_VERTS], 0, 0, 6u * TEXT_STRIDE, 1);
    draw_label("FPS: --");
    gfx2d_gpu3d_bo_dirty(&gfx, bos[BO_LABEL], 0, 0, label_w, label_h);
    build_stream(size);

    gfx2d_fill_rect(&gfx, 0, 0, info.width, info.height, 0xFF000000u);
    gfx2d_flush(&gfx, 0, 0, 0, 0);

    /* If the GPU cannot scan the target out itself, recreate it CPU-mapped so
     * the kernel's copy path sees the rendered pixels (same as mdw_gpu3d). */
    if (gfx2d_gpu3d_present(&gfx, bos[BO_COLOR], 0, 0, 1, 1, 0, 0) != 0) {
        gfx2d_gpu3d_bo_destroy(&gfx, bos[BO_COLOR]);
        rc = make_image(size, GPU3D_FMT_B8G8R8A8_UNORM,
                        GPU3D_BO_RENDER_TARGET | GPU3D_BO_SCANOUT | GPU3D_BO_CPU_MAP,
                        &bos[BO_COLOR]);
        if (rc) return fail("render target", rc);
    }

    uint32_t dx = (info.width - size) / 2u;
    uint32_t dy = (info.height - size) / 2u;
    float *consts = (float *)cb;
    uint64_t began = time_ms();
    uint64_t fps_since = began;
    uint32_t frames = 0;
    uint64_t t_sub = 0, t_ren = 0, t_pre = 0, t_all = 0;

    printf("shsphere: press Ctrl+C to exit\n");
    for (;;) {
        uint64_t fence = 0;
        uint64_t p0 = tsc();

        /* rotation follows the clock, so the spin speed ignores the FPS */
        consts[0] = (float)(uint32_t)((time_ms() - began) % SPIN_MS) * SPIN_PER_MS;
        consts[1] = TILT;

        rc = gfx2d_gpu3d_submit(&gfx, stream, stream_len, bos, BO_COUNT,
                                shaders, SH_COUNT, &fence);
        if (rc) return fail("submit failed", rc);
        uint64_t p1 = tsc();
        rc = gfx2d_gpu3d_fence_wait(&gfx, fence, 0);
        if (rc) return fail("render failed", rc);
        uint64_t p2 = tsc();
        rc = gfx2d_gpu3d_present(&gfx, bos[BO_COLOR], 0, 0, size, size, dx, dy);
        if (rc < 0) return fail("present failed", rc);
        uint64_t p3 = tsc();
        t_sub += p1 - p0; t_ren += p2 - p1; t_pre += p3 - p2;

        /* the fence has signalled, so the label texture is free to rewrite */
        frames++;
        uint64_t now = time_ms();
        if (now - fps_since >= FPS_EVERY_MS) {
            char text[32];
            snprintf(text, sizeof(text), "FPS: %u",
                     (uint32_t)((uint64_t)frames * 1000u / (now - fps_since)));
            draw_label(text);
            gfx2d_gpu3d_bo_dirty(&gfx, bos[BO_LABEL], 0, 0, label_w, label_h);
#if SHSPHERE_PROFILE
            {
                /* cycles per ms from this very window, so no TSC calibration */
                uint64_t t_now = tsc();
                uint64_t cyc = t_now - t_all;
                uint64_t ms = now - fps_since;
                if (t_all && cyc && ms && frames) {
                    uint64_t per_ms = cyc / ms;           /* cycles per ms */
                    uint64_t f100 = per_ms * frames / 100u; /* cycles per 0.01 ms*frames */
                    uint32_t a = (uint32_t)(t_sub / f100), b = (uint32_t)(t_ren / f100),
                             c = (uint32_t)(t_pre / f100);
                    uint32_t tot = (uint32_t)(ms * 100u / frames);
                    uint32_t o = tot > a + b + c ? tot - a - b - c : 0;
                    printf("shsphere: frame %u.%02u ms | submit %u.%02u render %u.%02u present %u.%02u other %u.%02u\n",
                           tot / 100, tot % 100, a / 100, a % 100, b / 100, b % 100,
                           c / 100, c % 100, o / 100, o % 100);
                }
                t_all = t_now;
                t_sub = t_ren = t_pre = 0;
            }
#endif
            frames = 0;
            fps_since = now;
        }

        yield();
    }
}