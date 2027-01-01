#include "sqrm_sdk.h"
#include "moduos/kernel/multiboot2.h"
#include <stddef.h>

#define DBG 0

// ====================== Memory Helpers ======================
static void *memset(void *dst, int c, size_t n) {
    unsigned char *p = (unsigned char *)dst;
    while (n--) *p++ = (unsigned char)c;
    return dst;
}

static void *memcpy(void *dst, const void *src, size_t n) {
    unsigned char *d = (unsigned char *)dst;
    const unsigned char *s = (const unsigned char *)src;
    while (n--) *d++ = *s++;
    return dst;
}

static void *memmove(void *dst, const void *src, size_t n) {
    unsigned char *d = (unsigned char *)dst;
    const unsigned char *s = (const unsigned char *)src;
    if (d == s || n == 0) return dst;
    if (d < s) {
        while (n--) *d++ = *s++;
    } else {
        d += n; s += n;
        while (n--) *--d = *--s;
    }
    return dst;
}

// ====================== Global State ======================
static sqrm_gpu_device_t g_gpu_dev;
static const void *g_mb2_root;

/* The kernel's blit_from_sg32 path hands us physical page lists. */
extern void *phys_to_virt_kernel(uint64_t phys);

#define MB2GPU_CURSOR_MAX 256u

/* Owned copy of the cursor image, allocated once at init. A fixed buffer
 * (rather than alloc-per-set) means flush can never read freed memory;
 * the worst case is a torn image while a new cursor is being copied in. */
static uint32_t *g_cursor_buffer = NULL;
static uint32_t  g_cursor_w = 0, g_cursor_h = 0;
static int32_t   g_cursor_hot_x = 0, g_cursor_hot_y = 0;
static int32_t   g_cursor_x = 0, g_cursor_y = 0;
static int       g_cursor_visible = 0;

// ====================== Helpers ======================
static struct multiboot_tag *find_tag(uint32_t type) {
    return multiboot2_find_tag((void *)g_mb2_root, type);
}

// ====================== Software 2D Acceleration ======================

/* Rect args come from userland as uint32; "x + w" wraps for hostile or
 * negative-as-unsigned values and defeats a plain "> width" test, so every
 * bounds check goes through 64-bit math. */
static inline int rect_fits(uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                            uint32_t max_w, uint32_t max_h)
{
    return (uint64_t)x + w <= max_w && (uint64_t)y + h <= max_h;
}

static int sw_fill_rect32_native(const framebuffer_t *fb, uint32_t x, uint32_t y,
                                 uint32_t w, uint32_t h, uint32_t color)
{
    if (!rect_fits(x, y, w, h, fb->width, fb->height)) return -1;

    uint32_t *line = (uint32_t*)((uint8_t*)fb->addr + (uint64_t)y * fb->pitch + (uint64_t)x * 4);

    for (uint32_t yy = 0; yy < h; ++yy) {
        for (uint32_t xx = 0; xx < w; ++xx) {
            line[xx] = color;
        }
        line = (uint32_t*)((uint8_t*)line + fb->pitch);
    }
    return 0;
}

static int sw_blit_rect32(const framebuffer_t *fb,
                          uint32_t src_x, uint32_t src_y,
                          uint32_t dst_x, uint32_t dst_y,
                          uint32_t w, uint32_t h)
{
    if (!rect_fits(src_x, src_y, w, h, fb->width, fb->height) ||
        !rect_fits(dst_x, dst_y, w, h, fb->width, fb->height))
        return -1;
    if (!w || !h) return 0;

    const uint8_t *src_line = (uint8_t*)fb->addr + (uint64_t)src_y * fb->pitch + (uint64_t)src_x * 4;
    uint8_t *dst_line       = (uint8_t*)fb->addr + (uint64_t)dst_y * fb->pitch + (uint64_t)dst_x * 4;

    if ((dst_y > src_y) || (dst_y == src_y && dst_x >= src_x)) {
        // Overlapping - copy backwards
        src_line += (uint64_t)(h-1) * fb->pitch;
        dst_line += (uint64_t)(h-1) * fb->pitch;
        for (uint32_t i = 0; i < h; ++i) {
            memmove(dst_line, src_line, w * 4);
            src_line -= fb->pitch;
            dst_line -= fb->pitch;
        }
    } else {
        for (uint32_t i = 0; i < h; ++i) {
            memcpy(dst_line, src_line, w * 4);
            src_line += fb->pitch;
            dst_line += fb->pitch;
        }
    }
    return 0;
}

/* Copies n bytes starting at byte offset off of the sg image into dst.
 * Never crosses a page boundary inside a single memcpy because the pages
 * are not contiguous in the kernel direct map order. */
static int sg_read(const gfx_src_sg_t *src, uint64_t off, void *dst, size_t n)
{
    uint8_t *d = (uint8_t *)dst;

    while (n) {
        uint64_t page = off >> 12;
        size_t in_page = (size_t)(off & 0xFFF);
        size_t chunk = 4096 - in_page;

        if (page >= src->page_count) return -1;
        if (chunk > n) chunk = n;

        const uint8_t *pg = (const uint8_t *)phys_to_virt_kernel(src->phys_pages[page]);
        if (!pg) return -1;

        memcpy(d, pg + in_page, chunk);
        d += chunk;
        off += chunk;
        n -= chunk;
    }
    return 0;
}

static int sw_blit_from_sg32(const framebuffer_t *fb, const gfx_src_sg_t *src,
                             uint32_t src_x, uint32_t src_y,
                             uint32_t dst_x, uint32_t dst_y,
                             uint32_t w, uint32_t h)
{
    if (!fb || !fb->addr || fb->bpp != 32) return -1;
    if (!src || !src->phys_pages || src->page_count == 0) return -1;
    if (w == 0 || h == 0) return 0;
    if (!rect_fits(src_x, src_y, w, h, src->width, src->height) ||
        !rect_fits(dst_x, dst_y, w, h, fb->width, fb->height))
        return -1;

    uint32_t bpp = (src->fmt == GFX_SRC_FMT_XRGB8888) ? 4u :
                   (src->fmt == GFX_SRC_FMT_RGB565)   ? 2u : 0u;
    if (bpp == 0 || src->pitch_bytes < src->width * bpp) return -1;

    /* Reject up front rather than failing halfway through a partial blit. */
    uint64_t last_end = src->base_offset
                      + (uint64_t)(src_y + h - 1) * src->pitch_bytes
                      + (uint64_t)(src_x + w) * bpp;
    if (((last_end + 4095u) >> 12) > src->page_count) return -1;

    for (uint32_t yy = 0; yy < h; ++yy) {
        uint64_t off = src->base_offset
                     + (uint64_t)(src_y + yy) * src->pitch_bytes
                     + (uint64_t)src_x * bpp;
        uint32_t *dst_row = (uint32_t *)((uint8_t *)fb->addr
                          + (uint64_t)(dst_y + yy) * fb->pitch) + dst_x;

        if (bpp == 4) {
            if (sg_read(src, off, dst_row, (size_t)w * 4) != 0) return -1;
            continue;
        }

        uint16_t row[128];
        for (uint32_t done = 0; done < w; ) {
            uint32_t n = w - done < 128 ? w - done : 128;
            if (sg_read(src, off + (uint64_t)done * 2, row, (size_t)n * 2) != 0)
                return -1;
            for (uint32_t i = 0; i < n; ++i) {
                uint32_t r = ((row[i] >> 11) & 0x1F) * 255u / 31u;
                uint32_t g = ((row[i] >>  5) & 0x3F) * 255u / 63u;
                uint32_t b = ( row[i]        & 0x1F) * 255u / 31u;
                dst_row[done + i] = (r << 16) | (g << 8) | b;
            }
            done += n;
        }
    }
    return 0;
}

/* NEW: Software blit_buffer implementation */
static int sw_blit_buffer(const framebuffer_t *fb, uint32_t dst_x, uint32_t dst_y,
                          const void *src_pixels, uint32_t src_pitch,
                          uint32_t w, uint32_t h)
{
    if (!src_pixels || !rect_fits(dst_x, dst_y, w, h, fb->width, fb->height))
        return -1;

    const uint8_t *src_line = (const uint8_t *)src_pixels;
    uint8_t *dst_line       = (uint8_t *)fb->addr + (uint64_t)dst_y * fb->pitch + (uint64_t)dst_x * 4;

    for (uint32_t i = 0; i < h; ++i) {
        memcpy(dst_line, src_line, w * 4);
        src_line += src_pitch;
        dst_line += fb->pitch;
    }
    return 0;
}

// ====================== Proper Flush with Software Cursor ======================

static void sw_flush(const framebuffer_t *fb, uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{
    (void)x; (void)y; (void)w; (void)h; 

    if (!g_cursor_visible || !g_cursor_buffer) return;

    int32_t cx = g_cursor_x - g_cursor_hot_x;
    int32_t cy = g_cursor_y - g_cursor_hot_y;

    int32_t start_x = cx < 0 ? 0 : cx;
    int32_t start_y = cy < 0 ? 0 : cy;
    int32_t end_x = (cx + (int32_t)g_cursor_w) > (int32_t)fb->width ? fb->width : cx + g_cursor_w;
    int32_t end_y = (cy + (int32_t)g_cursor_h) > (int32_t)fb->height ? fb->height : cy + g_cursor_h;

    if (start_x >= (int32_t)fb->width || start_y >= (int32_t)fb->height) return;

    for (int32_t yy = start_y; yy < end_y; ++yy) {
        uint32_t *dst = (uint32_t*)((uint8_t*)fb->addr + yy * fb->pitch + start_x * 4);
        const uint32_t *src = g_cursor_buffer + (yy - cy) * g_cursor_w + (start_x - cx);

        for (int32_t xx = start_x; xx < end_x; ++xx) {
            uint32_t pixel = *src++;
            if (pixel & 0xFF000000) {           
                *dst = pixel;                   
            }
            dst++;
        }
    }
}

// ====================== Software Triangle Rasterizer ======================

static int sw_draw_triangle(const framebuffer_t *fb,
                            int32_t x0, int32_t y0, uint32_t c0,
                            int32_t x1, int32_t y1, uint32_t c1,
                            int32_t x2, int32_t y2, uint32_t c2)
{
    int32_t area2 = (x1 - x0) * (y2 - y0) - (x2 - x0) * (y1 - y0);
    if (area2 == 0) return 0;

    /* Normalise to a positive area once, up front, by swapping v1/v2.
     * Flipping signs inside the pixel loop would also flip area2 itself
     * after the first pixel and break the interpolation divisor. */
    if (area2 < 0) {
        int32_t tx = x1; x1 = x2; x2 = tx;
        int32_t ty = y1; y1 = y2; y2 = ty;
        uint32_t tc = c1; c1 = c2; c2 = tc;
        area2 = -area2;
    }

    int32_t minx = x0 < x1 ? (x0 < x2 ? x0 : x2) : (x1 < x2 ? x1 : x2);
    int32_t miny = y0 < y1 ? (y0 < y2 ? y0 : y2) : (y1 < y2 ? y1 : y2);
    int32_t maxx = x0 > x1 ? (x0 > x2 ? x0 : x2) : (x1 > x2 ? x1 : x2);
    int32_t maxy = y0 > y1 ? (y0 > y2 ? y0 : y2) : (y1 > y2 ? y1 : y2);

    minx = minx < 0 ? 0 : minx;
    miny = miny < 0 ? 0 : miny;
    maxx = maxx > (int32_t)fb->width  - 1 ? (int32_t)fb->width  - 1 : maxx;
    maxy = maxy > (int32_t)fb->height - 1 ? (int32_t)fb->height - 1 : maxy;

    for (int32_t y = miny; y <= maxy; ++y) {
        for (int32_t x = minx; x <= maxx; ++x) {
            /* e0 is the edge v0->v1, so it is the weight of the vertex
             * opposite it (v2); e1 -> v0, e2 -> v1. */
            int32_t e0 = (x1 - x0) * (y - y0) - (x - x0) * (y1 - y0);
            int32_t e1 = (x2 - x1) * (y - y1) - (x - x1) * (y2 - y1);
            int32_t e2 = (x0 - x2) * (y - y2) - (x - x2) * (y0 - y2);

            if (e0 < 0 || e1 < 0 || e2 < 0) continue;

            /* 64-bit: weight (up to area2) times 255 overflows 32 bits on
             * large triangles. */
            uint64_t wa = (uint64_t)e1, wb = (uint64_t)e2, wc = (uint64_t)e0;
            uint32_t r = (uint32_t)((wa * ((c0 >> 16) & 0xFF) +
                                     wb * ((c1 >> 16) & 0xFF) +
                                     wc * ((c2 >> 16) & 0xFF)) / (uint64_t)area2);
            uint32_t g = (uint32_t)((wa * ((c0 >>  8) & 0xFF) +
                                     wb * ((c1 >>  8) & 0xFF) +
                                     wc * ((c2 >>  8) & 0xFF)) / (uint64_t)area2);
            uint32_t b = (uint32_t)((wa * (c0 & 0xFF) +
                                     wb * (c1 & 0xFF) +
                                     wc * (c2 & 0xFF)) / (uint64_t)area2);

            *((uint32_t *)((uint8_t *)fb->addr + (uint64_t)y * fb->pitch + (uint64_t)x * 4)) =
                0xFF000000 | (r << 16) | (g << 8) | b;
        }
    }
    return 0;
}

// ====================== Cursor ======================

static int sw_cursor_set_argb32(uint32_t w, uint32_t h, int32_t hot_x, int32_t hot_y,
                                const uint32_t *pixels_argb)
{
    if (!g_cursor_buffer || !pixels_argb) return -1;
    if (w > MB2GPU_CURSOR_MAX || h > MB2GPU_CURSOR_MAX) return -1;

    /* Copy: the caller's buffer is not ours to keep. */
    memcpy(g_cursor_buffer, pixels_argb, (size_t)w * h * 4);
    g_cursor_w = w;
    g_cursor_h = h;
    g_cursor_hot_x = hot_x;
    g_cursor_hot_y = hot_y;
    return 0;
}

static int sw_cursor_move(int32_t x, int32_t y) {
    g_cursor_x = x;
    g_cursor_y = y;
    return 0;
}

static int sw_cursor_show(int visible) {
    g_cursor_visible = visible;
    return 0;
}

// ====================== gpu3d reference backend ======================
//
// Software reference path: buffer objects, a triangle rasteriser and a scalar
// UMCS interpreter for vertex and fragment stages. Everything runs in float on
// the gpu_sched worker, which is what its lazy-FPU and CPU-pinning setup is
// for. Lines, points, compute and PRESENT still return GPU3D_ERR_NOSYS.

#define MB2GPU_3D_MAX_BO_BYTES  (16ull * 1024 * 1024)
#define MB2GPU_3D_MAX_STREAM    4096u

static const sqrm_kernel_api_t *g_api;

#include "mb2gpu_umcs.h"
#include "mb2gpu_raster.h"

/* Cleared at init if the interpreter selftest fails, which withdraws the
 * PROGRAMMABLE capability instead of failing the whole module. */
static int g_umcs_ok;

typedef struct {
    void     *raw;          /* kmalloc'd, unaligned */
    uint64_t *pages;
    uint32_t  page_count;
} mb2gpu_bo_priv_t;

static int mb2gpu_3d_caps_query(gpu3d_caps_t *out)
{
    if (!out) return GPU3D_ERR_INVAL;
    memset(out, 0, sizeof(*out));
    out->abi_version        = GPU3D_ABI_VERSION;
    out->flags              = GPU3D_CAPF_DEPTH | (g_umcs_ok ? GPU3D_CAPF_PROGRAMMABLE : 0u);
    out->max_texture_dim    = 2048;
    out->max_render_targets = 1;
    out->max_vertex_attrs   = GPU3D_MAX_VERTEX_ATTRS;
    out->max_stream_dwords  = MB2GPU_3D_MAX_STREAM;
    out->max_bo_bytes       = MB2GPU_3D_MAX_BO_BYTES;
    return GPU3D_OK;
}

static uint32_t mb2gpu_3d_format_bytes(uint32_t fmt)
{
    switch (fmt) {
    case GPU3D_FMT_B8G8R8A8_UNORM:
    case GPU3D_FMT_B8G8R8X8_UNORM:
    case GPU3D_FMT_R8G8B8A8_UNORM:
    case GPU3D_FMT_D32_FLOAT:
        return 4;
    default:
        return 0;
    }
}

static int mb2gpu_3d_bo_create(const gpu3d_bo_desc_t *desc, gpu3d_bo_t *out)
{
    if (!desc || !out || !g_api || !g_api->virt_to_phys) return GPU3D_ERR_INVAL;

    uint64_t size;
    uint32_t pitch = 0;

    if (desc->width == 0 && desc->height == 0) {
        size = desc->size_bytes;
    } else {
        uint32_t bpp = mb2gpu_3d_format_bytes(desc->format);
        if (!desc->width || !desc->height || !bpp ||
            desc->width > 2048u || desc->height > 2048u)
            return GPU3D_ERR_INVAL;
        pitch = desc->width * bpp;
        size  = (uint64_t)pitch * desc->height;
    }
    if (size == 0 || size > MB2GPU_3D_MAX_BO_BYTES) return GPU3D_ERR_INVAL;

    size = (size + 4095u) & ~4095ull;
    uint32_t page_count = (uint32_t)(size >> 12);

    mb2gpu_bo_priv_t *priv = g_api->kmalloc(sizeof(*priv));
    if (!priv) return GPU3D_ERR_NOMEM;
    priv->raw = g_api->kmalloc((size_t)size + 4095u);
    priv->pages = g_api->kmalloc(sizeof(uint64_t) * page_count);
    priv->page_count = page_count;
    if (!priv->raw || !priv->pages) {
        if (priv->raw)   g_api->kfree(priv->raw);
        if (priv->pages) g_api->kfree(priv->pages);
        g_api->kfree(priv);
        return GPU3D_ERR_NOMEM;
    }

    uint8_t *kva = (uint8_t *)(((uint64_t)(uintptr_t)priv->raw + 4095u) & ~4095ull);
    memset(kva, 0, (size_t)size);

    for (uint32_t i = 0; i < page_count; i++) {
        priv->pages[i] = g_api->virt_to_phys((uint64_t)(uintptr_t)kva + ((uint64_t)i << 12));
        if (!priv->pages[i]) {
            g_api->kfree(priv->raw);
            g_api->kfree(priv->pages);
            g_api->kfree(priv);
            return GPU3D_ERR_IO;
        }
    }

    out->priv        = (uint64_t)(uintptr_t)priv;
    out->size_bytes  = size;
    out->pages       = priv->pages;
    out->page_count  = page_count;
    out->pitch_bytes = pitch;
    out->kva         = kva;
    out->desc        = *desc;
    return GPU3D_OK;
}

static void mb2gpu_3d_bo_destroy(gpu3d_bo_t *bo)
{
    if (!bo || !bo->priv || !g_api) return;
    mb2gpu_bo_priv_t *priv = (mb2gpu_bo_priv_t *)(uintptr_t)bo->priv;
    g_api->kfree(priv->raw);
    g_api->kfree(priv->pages);
    g_api->kfree(priv);
    bo->priv = 0;
    bo->pages = NULL;
    bo->kva = NULL;
}

static int mb2gpu_3d_shader_create(uint32_t stage, const uint8_t *umcs, size_t size,
                                   uint64_t *out_priv)
{
    if (!out_priv || !g_api) return GPU3D_ERR_INVAL;
    if (!g_umcs_ok) return GPU3D_ERR_NOSYS;
    if (stage != GPU3D_STAGE_VERTEX && stage != GPU3D_STAGE_FRAGMENT) return GPU3D_ERR_NOSYS;

    mb2gpu_umcs_prog_t *prog = mb2gpu_umcs_prog_create(g_api, stage, umcs, size);
    if (!prog) return GPU3D_ERR_INVAL;
    *out_priv = (uint64_t)(uintptr_t)prog;
    return GPU3D_OK;
}

static void mb2gpu_3d_shader_destroy(uint64_t priv)
{
    if (priv && g_api) g_api->kfree((void *)(uintptr_t)priv);
}

static int mb2gpu_3d_execute(const gpu3d_job_t *job)
{
    return mb2gpu_3d_execute_stream(g_api, job);
}

// ====================== Module Entry ======================

SQRM_DEFINE_MODULE(SQRM_TYPE_GPU, "mb2gpu");

int sqrm_module_init(const sqrm_kernel_api_t *api)
{
    g_api = api;

    /* A native driver (e.g. virtiogpu) may already own the display. Taking
     * over would draw into a framebuffer that is no longer scanned out. */
    const char *cur = api->get_gpu_driver_name ? api->get_gpu_driver_name() : 0;
    if (cur && cur[0]) return -1;

    if (DBG == 0) {
        api->com_write_string(0x3F8, "THIS MODULE SHALL BE USED ONLY FOR TESTING FEATURES THAT NEED TO BE TESTED WITHOUT SOME OTHER. \n");
        return -1;
    }

    g_umcs_ok = mb2gpu_umcs_selftest(api) == 0;
    g_mb2_root = api->multiboot2_header;
    if (!g_mb2_root) return -1;

    struct multiboot_tag_framebuffer *fb_tag =
        (struct multiboot_tag_framebuffer *)find_tag(MULTIBOOT_TAG_TYPE_FRAMEBUFFER);

    if (!fb_tag || fb_tag->framebuffer_type != MULTIBOOT_FRAMEBUFFER_TYPE_RGB ||
        fb_tag->framebuffer_bpp != 32)
        return -1;

    uint64_t phys = fb_tag->framebuffer_addr;
    uint32_t size = fb_tag->framebuffer_pitch * fb_tag->framebuffer_height;

    void *virt = api->ioremap_guarded(phys, size);
    if (!virt) virt = api->ioremap(phys, size);
    if (!virt) return -1;

    // Setup framebuffer
    g_gpu_dev.fb.addr           = virt;
    g_gpu_dev.fb.phys_addr      = phys;
    g_gpu_dev.fb.size_bytes     = size;
    g_gpu_dev.fb.width          = fb_tag->framebuffer_width;
    g_gpu_dev.fb.height         = fb_tag->framebuffer_height;
    g_gpu_dev.fb.pitch          = fb_tag->framebuffer_pitch;
    g_gpu_dev.fb.bpp            = 32;
    g_gpu_dev.fb.fmt            = FB_FMT_XRGB8888;

    g_gpu_dev.fb.red_pos        = fb_tag->framebuffer_red_field_position;
    g_gpu_dev.fb.red_mask_size  = fb_tag->framebuffer_red_mask_size;
    g_gpu_dev.fb.green_pos      = fb_tag->framebuffer_green_field_position;
    g_gpu_dev.fb.green_mask_size= fb_tag->framebuffer_green_mask_size;
    g_gpu_dev.fb.blue_pos       = fb_tag->framebuffer_blue_field_position;
    g_gpu_dev.fb.blue_mask_size = fb_tag->framebuffer_blue_mask_size;

    // Hook software functions
    g_gpu_dev.flush                  = sw_flush;

    g_gpu_dev.fill_rect32_native     = sw_fill_rect32_native;
    g_gpu_dev.blit_rect32            = sw_blit_rect32;
    g_gpu_dev.blit_from_sg32         = sw_blit_from_sg32;
    
    /* ASSIGN NEW BLIT_BUFFER FUNCTION */
    g_gpu_dev.blit_buffer            = sw_blit_buffer;

    g_cursor_buffer = api->kmalloc((size_t)MB2GPU_CURSOR_MAX * MB2GPU_CURSOR_MAX * 4);
    if (g_cursor_buffer) {
        g_gpu_dev.cursor_set_argb32  = sw_cursor_set_argb32;
        g_gpu_dev.cursor_move        = sw_cursor_move;
        g_gpu_dev.cursor_show        = sw_cursor_show;
    }

    g_gpu_dev.draw_triangle          = sw_draw_triangle;

    g_gpu_dev.gpu3d.abi_version    = GPU3D_ABI_VERSION;
    g_gpu_dev.gpu3d.size           = sizeof(sqrm_gpu3d_ops_t);
    g_gpu_dev.gpu3d.caps_query     = mb2gpu_3d_caps_query;
    g_gpu_dev.gpu3d.bo_create      = mb2gpu_3d_bo_create;
    g_gpu_dev.gpu3d.bo_destroy     = mb2gpu_3d_bo_destroy;
    g_gpu_dev.gpu3d.shader_create  = mb2gpu_3d_shader_create;
    g_gpu_dev.gpu3d.shader_destroy = mb2gpu_3d_shader_destroy;
    g_gpu_dev.gpu3d.execute        = mb2gpu_3d_execute;

    g_gpu_dev.caps = SQRM_GPU_CAP_2D_ACCEL | SQRM_GPU_CAP_3D_TRIANGLES |
                     SQRM_GPU_CAP_BLIT_BUF | SQRM_GPU_CAP_3D_PIPELINE |
                     (g_cursor_buffer ? SQRM_GPU_CAP_HW_CURSOR : 0u);

    return api->gfx_register_framebuffer(&g_gpu_dev);
}