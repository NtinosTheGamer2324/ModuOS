/*
 * mvc3_sqrm.c — ModuOS Video Controller v3 — SQRM GENERIC module
 *
 * Registers $/dev/mvc/mvi0 as a DevFS node.
 *
 * Copyright © 2027 New Technologies Software — GPL v2.0
 */

#include <stdint.h>
#include <stddef.h>

#include "sqrm_sdk.h"
#include "moduos/fs/devfs.h"
#include "moduos/kernel/errno.h"
#include "mvc3.h"

#ifndef MVC3_O_DEBUG
#define MVC3_O_DEBUG 0
#endif

/* ── Module descriptor ─────────────────────────────────────────────── */

SQRM_DEFINE_MODULE(SQRM_TYPE_GENERIC, "mvc3");

/* ── Tunables ──────────────────────────────────────────────────────── */

#define MVC3_DEFAULT_RING_BYTES  (1024u * 1024u)
#define MVC3_MAX_RING_BYTES      (4u * 1024u * 1024u)
#define MVC3_MAX_SESSIONS        4u
#define MVC3_MAX_MAPPINGS        16u

/* Render-target limits.  Surfaces are kmalloc'd, so keep them bounded. */
#define MVC3_MAX_SURFACE_DIM     8192u
#define MVC3_MAX_SURFACE_BYTES   (64u * 1024u * 1024u)

/* mvc3_session_t.target encoding: 0 = screen, N = mappings[N - 1],
 * NONE = invalid SET_TARGET (draw ops are dropped). */
#define MVC3_TGT_SCREEN          0u
#define MVC3_TGT_NONE            0xFFFFFFFFu

#define MVC3_STR2(x) #x
#define MVC3_STR(x)  MVC3_STR2(x)
#define MVC3_DEFAULT_RING_BYTES_STR MVC3_STR(MVC3_DEFAULT_RING_BYTES)

/* ── Globals ───────────────────────────────────────────────────────── */

static const sqrm_kernel_api_t *g_api;

/* ── Logging ───────────────────────────────────────────────────────── */

static void log(const char *s) {
    #if MVC3_O_DEBUG
    g_api->com_write_string(0x3F8, "[mvc3] ");
    g_api->com_write_string(0x3F8, s);
    g_api->com_write_string(0x3F8, "\n");
    #endif
}

#define MVC3_COM2_PORT 0x2F8

static void log2(const char *s) {
    #if MVC3_O_DEBUG
    g_api->com_write_string(MVC3_COM2_PORT, "[mvc3] ");
    g_api->com_write_string(MVC3_COM2_PORT, s);
    g_api->com_write_string(MVC3_COM2_PORT, "\n");
    #endif
}

/* Minimal unsigned 64-bit -> hex string, zero-padded to 16 chars, "0x" prefixed. */
static void u64_to_hex(uint64_t v, char *out /* must hold 19 bytes: "0x" + 16 hex + NUL */) {
    static const char digits[] = "0123456789abcdef";
    out[0] = '0';
    out[1] = 'x';
    for (int i = 0; i < 16; i++) {
        out[2 + i] = digits[(v >> ((15 - i) * 4)) & 0xF];
    }
    out[18] = '\0';
}

/* Logs "name=0x..." to COM2, no trailing newline. */
static void log2_kv(const char *name, uint64_t value) {
    #if MVC3_O_DEBUG
    char hexbuf[19];
    u64_to_hex(value, hexbuf);
    g_api->com_write_string(MVC3_COM2_PORT, name);
    g_api->com_write_string(MVC3_COM2_PORT, "=");
    g_api->com_write_string(MVC3_COM2_PORT, hexbuf);
    #endif
}

/* ── Per-session off-screen buffer tracking ────────────────────────── */

/*
 * Plain ALLOC_BUF buffers leave pitch/width/height at 0 (geometry is owned by
 * userland).  ALLOC_SURFACE buffers record their geometry so the kernel can
 * use them as render targets and bounds-check them as blit sources.
 */
typedef struct {
    void    *kva;
    uint64_t size;
    uint64_t user_va;
    uint32_t width;
    uint32_t height;
    uint32_t pitch;
    uint32_t fmt;
    int      is_surface;
} mvc3_mapping_t;

/* ── Generic GPU3D tables (see "Generic GPU3D" below) ─────────────── */

#define MVC3_G3D_MAX_BOS           256u
#define MVC3_G3D_MAX_SHADERS       32u
#define MVC3_G3D_MAX_SHARES        64u
#define MVC3_G3D_MAX_STREAM_DWORDS 65536u
#define MVC3_G3D_MAX_SHADER_BYTES  (256u * 1024u)

enum { G3D_BO_FREE = 0, G3D_BO_LIVE = 1, G3D_BO_PARKED = 2 };

/* Cross-session shared BO registry entry. The canonical backend BO lives
 * here so it outlives whichever session exported it. */
typedef struct {
    uint32_t   used;
    uint32_t   refs;
    uint64_t   share_id;
    uint64_t   last_fence;  /* last submit that referenced any session copy */
    gpu3d_bo_t bo;
} mvc3_g3d_share_t;

typedef struct {
    uint32_t   state;       /* G3D_BO_*                                    */
    uint32_t   pad;
    uint64_t   last_fence;  /* last submit that referenced it              */
    uint64_t   user_va;     /* CPU mapping, 0 if never mapped              */
    uint32_t   dirty_any;   /* DIRTY_TRACKED: CPU writes not yet submitted */
    uint32_t   dirty[4];    /* x0,y0,x1,y1                                 */
    gpu3d_bo_t bo;
    mvc3_g3d_share_t *share;
} mvc3_g3d_bo_t;

typedef struct {
    uint32_t used;
    uint32_t stage;
    uint64_t cookie;        /* backend handle from shader_create           */
    uint64_t last_fence;
} mvc3_g3d_shader_t;

/* ── Per-session state ─────────────────────────────────────────────── */

typedef struct {
    int      active;

    uint8_t  resp_buf[256];
    uint32_t resp_len;
    uint32_t resp_off;

    mvc3_ring_slot_t *ring;
    uint64_t          ring_bytes;
    uint64_t          ring_slot_count;
    uint64_t          ring_head;
    uint64_t          ring_user_va;
    int               ring_is_mapped;

    /* Large enough for a 64x64 CURSOR_SET. */
    uint8_t  pkt_buf[sizeof(mvc3_cursor_set_t) + 64u * 64u * 4u];
    uint32_t pkt_len;

    mvc3_mapping_t mappings[MVC3_MAX_MAPPINGS];
    uint64_t       n_mappings;

    /* Current render target; applies to FILL_RECT / BLIT / BLIT_BUF. */
    uint32_t       target;

    /* Target TTY (1-based VT, 0 = none). tty_opt_out: explicitly released,
     * so do not auto-bind again. */
    int            bound_vt;
    int            tty_opt_out;

    mvc3_g3d_bo_t     g3d_bos[MVC3_G3D_MAX_BOS];
    mvc3_g3d_shader_t g3d_shaders[MVC3_G3D_MAX_SHADERS];
    uint32_t          g3d_present_stream[8];   /* outlive a timed-out wait */
    volatile int      g3d_present_status;
} mvc3_session_t;

static mvc3_session_t g_sessions[MVC3_MAX_SESSIONS];
static mvc3_g3d_share_t g_g3d_shares[MVC3_G3D_MAX_SHARES];
static uint64_t g_g3d_next_share_id = 1u;

/* ── Utility ───────────────────────────────────────────────────────── */

static void *memset_local(void *dst, int c, size_t n) {
    unsigned char *p = (unsigned char *)dst;
    while (n--) *p++ = (unsigned char)c;
    return dst;
}

static void *memcpy_local(void *dst, const void *src, size_t n) {
    unsigned char       *d = (unsigned char *)dst;
    const unsigned char *s = (const unsigned char *)src;
    while (n--) *d++ = *s++;
    return dst;
}

static void *memmove_local(void *dst, const void *src, size_t n) {
    unsigned char       *d     = (unsigned char *)dst;
    const unsigned char *s_ptr = (const unsigned char *)src;
    if (d == s_ptr || n == 0) return dst;
    if (d < s_ptr) {
        while (n--) *d++ = *s_ptr++;
    } else {
        d += n; s_ptr += n;
        while (n--) *--d = *--s_ptr;
    }
    return dst;
}

static mvc3_session_t *session_alloc(void) {
    for (uint32_t i = 0; i < MVC3_MAX_SESSIONS; i++) {
        if (!g_sessions[i].active) {
            memset_local(&g_sessions[i], 0, sizeof(g_sessions[i]));
            g_sessions[i].active = 1;
            return &g_sessions[i];
        }
    }
    return (void *)0;
}

static void g3d_session_release(mvc3_session_t *s);

/* ── Target TTY binding ────────────────────────────────────────────── */

static void session_tty_unbind(mvc3_session_t *s) {
    if (s->bound_vt > 0 && g_api->tty_graphics_release)
        g_api->tty_graphics_release(s->bound_vt);
    s->bound_vt = 0;
}

/* vt: 1-based, 0 = currently active VT. */
static int session_tty_bind(mvc3_session_t *s, int vt) {
    if (!g_api->tty_graphics_acquire || !g_api->tty_vt_active) return -ENOSYS;
    if (vt == 0) vt = g_api->tty_vt_active();
    if (vt < 1) return -EINVAL;
    s->tty_opt_out = 0;
    if (s->bound_vt == vt) return 0;
    g_api->tty_graphics_acquire(vt);      /* acquire first: no text flash */
    session_tty_unbind(s);
    s->bound_vt = vt;
    return 0;
}

/* Bind lazily, then report whether the bound VT is the visible one. Screen
 * operations are dropped when this returns 0. Without TTY hooks (or after an
 * explicit release) the session is unrestricted. */
static int session_screen_ready(mvc3_session_t *s) {
    if (!s->bound_vt && !s->tty_opt_out) (void)session_tty_bind(s, 0);
    if (!s->bound_vt || !g_api->tty_vt_active) return 1;
    return g_api->tty_vt_active() == s->bound_vt;
}

static void session_free(mvc3_session_t *s) {
    if (!s) return;
    session_tty_unbind(s);
    g3d_session_release(s);
    if (s->ring) {
        if (!s->ring_is_mapped)
            g_api->kfree(s->ring);
        s->ring           = (void *)0;
        s->ring_is_mapped = 0;
        s->ring_bytes = s->ring_slot_count = s->ring_head = 0;
        s->ring_user_va = 0;
    }
    for (uint64_t i = 0; i < s->n_mappings; i++) {
        if (s->mappings[i].kva && !s->mappings[i].user_va) {
            g_api->kfree(s->mappings[i].kva);
        }
        s->mappings[i].kva = (void *)0;
    }
    s->n_mappings = 0;
    s->active = 0;
}

static void session_push_resp(mvc3_session_t *s, const void *data, uint32_t len) {
    if (len > sizeof(s->resp_buf)) len = sizeof(s->resp_buf);
    memcpy_local(s->resp_buf, data, len);
    s->resp_len = len;
    s->resp_off = 0;
}

/* ── Software rasterizer ───────────────────────────────────────────── */

static uint32_t argb_to_native(const framebuffer_t *fb, uint32_t argb) {
    if (fb->bpp == 32) return argb;
    if (fb->bpp == 16) {
        uint8_t r = (argb >> 16) & 0xFF;
        uint8_t g = (argb >>  8) & 0xFF;
        uint8_t b = (argb >>  0) & 0xFF;
        return (uint32_t)(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
    }
    return argb;
}

static void sw_put_pixel(const framebuffer_t *fb, uint32_t x, uint32_t y,
                         uint32_t native_pixel) {
    uint8_t *row = (uint8_t *)fb->addr + (uint64_t)y * fb->pitch;
    if (fb->bpp == 32)      ((uint32_t *)row)[x] = native_pixel;
    else if (fb->bpp == 16) ((uint16_t *)row)[x] = (uint16_t)native_pixel;
}

/*
 * Rect fields arrive from userland as uint32, but x/y are really signed:
 * a primitive that leaves the top/left edge is enqueued with a negative
 * origin.  Interpreting them as unsigned and testing "x + w > width" wraps
 * and lets the rect through unclipped, so clip in 64-bit with signed origins.
 */
static int sw_clip_rect(const framebuffer_t *fb,
                        uint32_t *x, uint32_t *y,
                        uint32_t *w, uint32_t *h) {
    int64_t x0 = (int32_t)*x, y0 = (int32_t)*y;
    int64_t x1 = x0 + (int64_t)*w, y1 = y0 + (int64_t)*h;

    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > (int64_t)fb->width)  x1 = fb->width;
    if (y1 > (int64_t)fb->height) y1 = fb->height;
    if (x1 <= x0 || y1 <= y0) return 0;

    *x = (uint32_t)x0;  *y = (uint32_t)y0;
    *w = (uint32_t)(x1 - x0);  *h = (uint32_t)(y1 - y0);
    return 1;
}

static void sw_fill_rect(const framebuffer_t *fb,
                         uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                         uint32_t argb) {
    if (!fb || !fb->addr) return;
    if (!sw_clip_rect(fb, &x, &y, &w, &h)) return;
    uint32_t pixel = argb_to_native(fb, argb);
    if (fb->bpp == 32) {
        uint8_t  *base = (uint8_t *)fb->addr + (uint64_t)y * fb->pitch + (uint64_t)x * 4;
        uint32_t *fr   = (uint32_t *)base;
        for (uint32_t i = 0; i < w; i++) fr[i] = pixel;
        size_t rb = (size_t)w * 4u;
        for (uint32_t r = 1; r < h; r++)
            memcpy_local(base + (uint64_t)r * fb->pitch, base, rb);
    } else {
        for (uint32_t r = 0; r < h; r++)
            for (uint32_t c = 0; c < w; c++)
                sw_put_pixel(fb, x + c, y + r, pixel);
    }
}

static void sw_blit_rect(const framebuffer_t *fb,
                         uint32_t sx, uint32_t sy,
                         uint32_t dx, uint32_t dy,
                         uint32_t w, uint32_t h) {
    if (!fb || !fb->addr) return;
    if (sx >= fb->width || sy >= fb->height) return;
    if (dx >= fb->width || dy >= fb->height) return;
    /* w - sx style clamps avoid the uint32 wrap of "sx + w". */
    if (w > fb->width  - sx) w = fb->width  - sx;
    if (h > fb->height - sy) h = fb->height - sy;
    if (w > fb->width  - dx) w = fb->width  - dx;
    if (h > fb->height - dy) h = fb->height - dy;
    if (!w || !h) return;

    uint8_t *base      = (uint8_t *)fb->addr;
    uint32_t bpp_bytes = (fb->bpp + 7u) / 8u;
    size_t   row_bytes = (size_t)w * bpp_bytes;

    if (dy < sy || (dy == sy && dx < sx)) {
        for (uint32_t r = 0; r < h; r++) {
            uint8_t *sr = base + (uint64_t)(sy + r) * fb->pitch + (uint64_t)sx * bpp_bytes;
            uint8_t *dr = base + (uint64_t)(dy + r) * fb->pitch + (uint64_t)dx * bpp_bytes;
            memmove_local(dr, sr, row_bytes);
        }
    } else {
        for (int32_t r = (int32_t)h - 1; r >= 0; r--) {
            uint8_t *sr = base + (uint64_t)(sy + (uint32_t)r) * fb->pitch + (uint64_t)sx * bpp_bytes;
            uint8_t *dr = base + (uint64_t)(dy + (uint32_t)r) * fb->pitch + (uint64_t)dx * bpp_bytes;
            memmove_local(dr, sr, row_bytes);
        }
    }
}

/*
 * sw_blit_buf — blit from a user-mapped off-screen buffer to the screen.
 *
 * user_va is the USER VA of the buffer as returned by gfx2d_alloc_buf.
 * The kernel can read userspace pages freely during a write() syscall,
 * so this works without any special mapping for the copy-batch path.
 * When the zero-copy path is active the buffer is also mapped by
 * devfs_mmap_region, so the same user VA is valid either way.
 */
static void sw_blit_buf(const framebuffer_t *fb,
                        uint64_t user_va,
                        uint32_t src_x, uint32_t src_y,
                        uint32_t dst_x, uint32_t dst_y,
                        uint32_t w, uint32_t h,
                        uint32_t src_pitch) {
    if (!fb || !fb->addr || user_va == 0) return;
    if (dst_x >= fb->width || dst_y >= fb->height) return;
    if (w > fb->width  - dst_x) w = fb->width  - dst_x;
    if (h > fb->height - dst_y) h = fb->height - dst_y;
    if (!w || !h) return;

    const uint8_t *src_base = (const uint8_t *)(uintptr_t)user_va;
    uint8_t       *dst_base = (uint8_t *)fb->addr;
    uint32_t bpp_bytes = (fb->bpp + 7u) / 8u;

    for (uint32_t r = 0; r < h; r++) {
        const uint32_t *src_row = (const uint32_t *)(
            src_base + (uint64_t)(src_y + r) * src_pitch + (uint64_t)src_x * 4u);
        uint8_t *dst_row = dst_base
            + (uint64_t)(dst_y + r) * fb->pitch
            + (uint64_t)dst_x * bpp_bytes;
        if (fb->bpp == 32) {
            memcpy_local(dst_row, src_row, (size_t)w * 4u);
        } else {
            for (uint32_t c = 0; c < w; c++) {
                uint32_t pix = argb_to_native(fb, src_row[c]);
                if (fb->bpp == 16) ((uint16_t *)dst_row)[c] = (uint16_t)pix;
            }
        }
    }
}

/* ── Render targets ────────────────────────────────────────────────── */

static int mapping_find_user_va(const mvc3_session_t *s, uint64_t user_va) {
    if (!user_va) return -1;
    for (uint64_t i = 0; i < s->n_mappings; i++) {
        if (s->mappings[i].kva && s->mappings[i].user_va == user_va)
            return (int)i;
    }
    return -1;
}

/*
 * Surfaces are plain system RAM, so they are described to the software
 * rasterizer as a framebuffer_t.  phys_addr stays 0: nothing here may hand a
 * surface to a GPU hook that expects scan-out memory.
 */
static void mapping_as_fb(const mvc3_mapping_t *m, framebuffer_t *out) {
    memset_local(out, 0, sizeof(*out));
    out->addr       = m->kva;
    out->size_bytes = m->size;
    out->width      = m->width;
    out->height     = m->height;
    out->pitch      = m->pitch;
    out->bpp        = 32;
    out->fmt        = FB_FMT_XRGB8888;
}

/*
 * The blit_buf fields come straight from userland.  For surfaces the kernel
 * knows the allocation size, so refuse any source extent that would read past
 * it.  Legacy ALLOC_BUF buffers are deliberately not checked here to keep
 * their existing behaviour.
 */
static int mapping_src_in_bounds(const mvc3_mapping_t *m,
                                 uint32_t src_x, uint32_t src_y,
                                 uint32_t w, uint32_t h, uint32_t pitch) {
    if (!w || !h || !pitch) return 0;
    uint64_t row_bytes = ((uint64_t)src_x + w) * 4u;
    if (row_bytes > m->size) return 0;
    uint64_t last_row = (uint64_t)src_y + h - 1u;
    return last_row <= (m->size - row_bytes) / pitch;
}

static void op_set_target(mvc3_session_t *s, uint64_t handle) {
    if (handle == MVC3_TARGET_SCREEN) {
        s->target = MVC3_TGT_SCREEN;
        return;
    }
    int idx = mapping_find_user_va(s, handle);
    if (idx < 0 || !s->mappings[idx].is_surface) {
        /* Drop instead of falling back to the screen: a stale handle must
         * not make a backbuffer pass draw over the visible framebuffer. */
        log("SET_TARGET: not a surface of this session, dropping draws");
        s->target = MVC3_TGT_NONE;
        return;
    }
    s->target = (uint32_t)idx + 1u;
}

/* ── Draw-slot dispatcher ──────────────────────────────────────────── */

static void dispatch_slot(mvc3_session_t *s, const mvc3_ring_slot_t *slot) {
    if (!slot) return;

    if (slot->op == MVC3_OP_SET_TARGET) {
        op_set_target(s, slot->u.set_target.handle);
        return;
    }
    if (s->target == MVC3_TGT_NONE) return;

    const int to_screen = (s->target == MVC3_TGT_SCREEN);
    framebuffer_t        surf_fb;
    const framebuffer_t *fb;

    if (to_screen) {
        fb = g_api->gfx_get_framebuffer ? g_api->gfx_get_framebuffer() : NULL;
    } else {
        mapping_as_fb(&s->mappings[s->target - 1u], &surf_fb);
        fb = &surf_fb;
    }
    if (!fb) return;
    if (to_screen && !session_screen_ready(s)) return;

    /* GPU hooks address the scan-out buffer only; surfaces never see them. */
    uint32_t caps = (to_screen && g_api->gfx_get_caps) ? g_api->gfx_get_caps() : 0u;
    int hw_2d = (caps & SQRM_GPU_CAP_2D_ACCEL) != 0;

    switch (slot->op) {
    case MVC3_OP_FILL_RECT: {
        /* The GPU hooks reject (or, worse, mis-address) out-of-range rects,
         * so hand them an already-clipped one. */
        uint32_t fx = slot->u.fill.x, fy = slot->u.fill.y;
        uint32_t fw = slot->u.fill.w, fh = slot->u.fill.h;
        if (!sw_clip_rect(fb, &fx, &fy, &fw, &fh)) break;
        if (hw_2d && g_api->gfx_fill_rect)
            g_api->gfx_fill_rect(fx, fy, fw, fh, slot->u.fill.argb);
        else
            sw_fill_rect(fb, fx, fy, fw, fh, slot->u.fill.argb);
        break;
    }

    case MVC3_OP_BLIT:
#if MVC3_O_DEBUG
        log2("BLIT received from userland");
        log2_kv("  src_x", slot->u.blit.src_x);
        g_api->com_write_string(MVC3_COM2_PORT, "\n");
        log2_kv("  src_y", slot->u.blit.src_y);
        g_api->com_write_string(MVC3_COM2_PORT, "\n");
        log2_kv("  dst_x", slot->u.blit.dst_x);
        g_api->com_write_string(MVC3_COM2_PORT, "\n");
        log2_kv("  dst_y", slot->u.blit.dst_y);
        g_api->com_write_string(MVC3_COM2_PORT, "\n");
        log2_kv("  w", slot->u.blit.w);
        g_api->com_write_string(MVC3_COM2_PORT, "\n");
        log2_kv("  h", slot->u.blit.h);
        g_api->com_write_string(MVC3_COM2_PORT, "\n");
#endif
        /* Drop out-of-range blits here, in 64-bit, so the result no longer
         * depends on how carefully the GPU hook validates its arguments. */
        if ((uint64_t)slot->u.blit.src_x + slot->u.blit.w > fb->width  ||
            (uint64_t)slot->u.blit.dst_x + slot->u.blit.w > fb->width  ||
            (uint64_t)slot->u.blit.src_y + slot->u.blit.h > fb->height ||
            (uint64_t)slot->u.blit.dst_y + slot->u.blit.h > fb->height)
            break;
        if (hw_2d && g_api->gfx_blit_rect)
            g_api->gfx_blit_rect(slot->u.blit.src_x, slot->u.blit.src_y, slot->u.blit.dst_x, slot->u.blit.dst_y, slot->u.blit.w, slot->u.blit.h);
        else
            sw_blit_rect(fb, slot->u.blit.src_x, slot->u.blit.src_y, slot->u.blit.dst_x, slot->u.blit.dst_y, slot->u.blit.w, slot->u.blit.h);
        break;

    case MVC3_OP_BLIT_BUF: {
        uint64_t handle = (uint64_t)slot->u.blit_buf.handle;
        if (handle == 0) break;

        /*
         * If the handle is a kernel-mapped buffer from this session, blit
         * directly from its KVA — the physical pages are already kernel-owned,
         * so no usercopy or intermediate allocation is needed.
         */
        int src_idx = mapping_find_user_va(s, handle);
        if (src_idx >= 0) {
            const mvc3_mapping_t *src = &s->mappings[src_idx];

            /* Source == target would be an overlapping memcpy; use BLIT. */
            if (!to_screen && (uint32_t)src_idx + 1u == s->target) break;

            if (src->is_surface &&
                !mapping_src_in_bounds(src,
                                       slot->u.blit_buf.src_x, slot->u.blit_buf.src_y,
                                       slot->u.blit_buf.w,     slot->u.blit_buf.h,
                                       slot->u.blit_buf.src_pitch))
                break;

            /* To the screen, let the GPU driver take the pixels straight
             * from this buffer (RX6600 reads them with DMA, no copy). */
            if (to_screen && (caps & SQRM_GPU_CAP_BLIT_BUF) &&
                g_api->gfx_blit_buffer) {
                const uint8_t *pixels = (const uint8_t *)src->kva +
                    (uint64_t)slot->u.blit_buf.src_y * slot->u.blit_buf.src_pitch +
                    (uint64_t)slot->u.blit_buf.src_x * 4u;
                if (g_api->gfx_blit_buffer(slot->u.blit_buf.dst_x,
                                           slot->u.blit_buf.dst_y,
                                           slot->u.blit_buf.w,
                                           slot->u.blit_buf.h,
                                           pixels,
                                           slot->u.blit_buf.src_pitch) == 0)
                    break;
            }

            sw_blit_buf(fb, (uint64_t)(uintptr_t)src->kva,
                        slot->u.blit_buf.src_x,  slot->u.blit_buf.src_y,
                        slot->u.blit_buf.dst_x,  slot->u.blit_buf.dst_y,
                        slot->u.blit_buf.w,      slot->u.blit_buf.h,
                        slot->u.blit_buf.src_pitch);
            break;
        }

        /*
         * Fallback: buffer came from a userland malloc (copy-batch path).
         * Usercopy row-by-row into a packed kernel tmp, then blit.
         */
        uint32_t bpp_bytes_src = 4;
        uint64_t row_bytes  = (uint64_t)slot->u.blit_buf.w * bpp_bytes_src;
        uint64_t copy_bytes = row_bytes * slot->u.blit_buf.h;

        if (copy_bytes == 0 || copy_bytes > (16u * 1024u * 1024u)) break;

        uint8_t *tmp = (uint8_t *)g_api->kmalloc(copy_bytes);
        if (!tmp) break;

        int ok = 1;
        for (uint32_t r = 0; r < slot->u.blit_buf.h; r++) {
            uint64_t src_uva = handle
                + (uint64_t)(slot->u.blit_buf.src_y + r) * slot->u.blit_buf.src_pitch
                + (uint64_t)slot->u.blit_buf.src_x * bpp_bytes_src;
            if (g_api->usercopy_from_user(tmp + (uint64_t)r * row_bytes,
                                          (const void *)(uintptr_t)src_uva,
                                          row_bytes) != (int *)0) {
                ok = 0;
                break;
            }
        }

        if (ok) {
            if ((caps & SQRM_GPU_CAP_BLIT_BUF) && g_api->gfx_blit_buffer)
                g_api->gfx_blit_buffer(slot->u.blit_buf.dst_x, slot->u.blit_buf.dst_y,
                                       slot->u.blit_buf.w, slot->u.blit_buf.h,
                                       tmp, (uint32_t)row_bytes);
            else
                sw_blit_buf(fb, (uint64_t)(uintptr_t)tmp,
                            0, 0,
                            slot->u.blit_buf.dst_x, slot->u.blit_buf.dst_y,
                            slot->u.blit_buf.w,     slot->u.blit_buf.h,
                            (uint32_t)row_bytes);
        }

        g_api->kfree(tmp);
        break;
    }
    default: break;
    }
}

/* ── Command handlers ──────────────────────────────────────────────── */

static void handle_get_info(mvc3_session_t *s) {
    mvc3_get_info_resp_t resp;
    memset_local(&resp, 0, sizeof(resp));
    resp.hdr.magic       = MVC3_MAGIC;
    resp.hdr.abi_version = MVC3_ABI_VERSION;
    resp.hdr.cmd         = MVC3_CMD_GET_INFO;
    resp.hdr.size_bytes  = sizeof(resp);

    const framebuffer_t *fb = g_api->gfx_get_framebuffer
                            ? g_api->gfx_get_framebuffer() : (void *)0;
    if (fb) {
        resp.width  = fb->width;
        resp.height = fb->height;
        resp.pitch  = fb->pitch;
        resp.bpp    = fb->bpp;
        resp.fmt    = (uint32_t)fb->fmt;
    }
    resp.caps = g_api->gfx_get_caps ? g_api->gfx_get_caps() : 0u;

    const char *drv = g_api->get_gpu_driver_name
                    ? g_api->get_gpu_driver_name() : "unknown";
    uint32_t di = 0;
    while (drv[di] && di + 1 < sizeof(resp.driver)) { resp.driver[di] = drv[di]; di++; }
    resp.driver[di] = 0;

    session_push_resp(s, &resp, sizeof(resp));
}

static void handle_get_available_resolutions(
    mvc3_session_t *s, const mvc3_get_available_resolutions_req_t *req) {
    mvc3_get_available_resolutions_resp_t resp;
    memset_local(&resp, 0, sizeof(resp));
    resp.hdr.magic       = MVC3_MAGIC;
    resp.hdr.abi_version = MVC3_ABI_VERSION;
    resp.hdr.cmd         = MVC3_CMD_GET_AVAILABLE_RESOLUTIONS;
    resp.hdr.size_bytes  = sizeof(resp);
    resp.start_index     = req->start_index;

    if (!g_api->gfx_enumerate_modes) {
        resp.status = -ENOSYS;
        session_push_resp(s, &resp, sizeof(resp));
        return;
    }

    gfx_mode_t *modes = (gfx_mode_t *)g_api->kmalloc(
        (size_t)MVC3_MAX_MODES * sizeof(gfx_mode_t));
    if (!modes) {
        resp.status = -ENOMEM;
        session_push_resp(s, &resp, sizeof(resp));
        return;
    }

    int count = g_api->gfx_enumerate_modes(modes, MVC3_MAX_MODES);
    if (count < 0) {
        resp.status = count;
        g_api->kfree(modes);
        session_push_resp(s, &resp, sizeof(resp));
        return;
    }

    uint32_t total = (uint32_t)count;
    resp.total_count = total;

    if (req->start_index >= total) {
        g_api->kfree(modes);
        session_push_resp(s, &resp, sizeof(resp));
        return;
    }

    uint32_t want = req->max_modes;
    if (want > MVC3_MODES_PER_RESP) want = MVC3_MODES_PER_RESP;
    if (want > total - req->start_index) want = total - req->start_index;

    for (uint32_t i = 0; i < want; i++) {
        const gfx_mode_t *m = &modes[req->start_index + i];
        resp.modes[i].width  = m->width;
        resp.modes[i].height = m->height;
        resp.modes[i].bpp    = m->bpp;
    }
    resp.count = want;

    g_api->kfree(modes);
    session_push_resp(s, &resp, sizeof(resp));
}

static void handle_set_resolution(mvc3_session_t *s,
                                  const mvc3_set_resolution_req_t *req) {
    mvc3_set_resolution_resp_t resp;
    memset_local(&resp, 0, sizeof(resp));
    resp.hdr.magic       = MVC3_MAGIC;
    resp.hdr.abi_version = MVC3_ABI_VERSION;
    resp.hdr.cmd         = MVC3_CMD_SET_RESOLUTION;
    resp.hdr.size_bytes  = sizeof(resp);

    if (!req->width || !req->height || !req->bpp) {
        resp.status = -EINVAL;
    } else if (!g_api->gfx_set_mode) {
        resp.status = -ENOSYS;
    } else {
        /* Hold the TTY off only for the duration of the mode switch. If the
         * session already has a target VT (or opted out) leave that alone;
         * otherwise the VT goes back to its TTY afterwards, so a client that
         * only changes resolution never blanks the text console. */
        int temp_bound = 0;
        if (!s->bound_vt && !s->tty_opt_out && session_tty_bind(s, 0) == 0)
            temp_bound = 1;
        resp.status = g_api->gfx_set_mode(req->width, req->height, req->bpp);
        if (temp_bound) session_tty_unbind(s);
    }

    const framebuffer_t *fb = g_api->gfx_get_framebuffer
                            ? g_api->gfx_get_framebuffer() : (void *)0;
    if (fb) {
        resp.width  = fb->width;
        resp.height = fb->height;
        resp.bpp    = fb->bpp;
    }

    session_push_resp(s, &resp, sizeof(resp));
}

static void handle_target_tty(mvc3_session_t *s, uint32_t cmd, int32_t vt, int release) {
    mvc3_set_target_tty_resp_t resp;
    memset_local(&resp, 0, sizeof(resp));
    resp.hdr.magic       = MVC3_MAGIC;
    resp.hdr.abi_version = MVC3_ABI_VERSION;
    resp.hdr.cmd         = cmd;
    resp.hdr.size_bytes  = sizeof(resp);

    if (release) {
        session_tty_unbind(s);
        s->tty_opt_out = 1;
        resp.status = 0;
    } else {
        resp.status = (vt < 0) ? -EINVAL : session_tty_bind(s, vt);
    }
    resp.vt = s->bound_vt;
    session_push_resp(s, &resp, sizeof(resp));
}

static void handle_map_ring(mvc3_session_t *s, const mvc3_map_ring_req_t *req) {
    mvc3_map_ring_resp_t resp;
    memset_local(&resp, 0, sizeof(resp));
    resp.hdr.magic       = MVC3_MAGIC;
    resp.hdr.abi_version = MVC3_ABI_VERSION;
    resp.hdr.cmd         = MVC3_CMD_MAP_RING;
    resp.hdr.size_bytes  = sizeof(resp);
    resp.slot_size       = sizeof(mvc3_ring_slot_t);

    if (s->ring) {
        if (!s->ring_is_mapped)
            g_api->kfree(s->ring);
        s->ring           = (void *)0;
        s->ring_is_mapped = 0;
        s->ring_bytes = s->ring_slot_count = s->ring_head = 0;
        s->ring_user_va = 0;
    }

    uint64_t want = req->requested_size;
    if (want < sizeof(mvc3_ring_slot_t)) want = MVC3_DEFAULT_RING_BYTES;
    if (want > MVC3_MAX_RING_BYTES)      want = MVC3_MAX_RING_BYTES;

    uint64_t slot_sz = sizeof(mvc3_ring_slot_t);
    want = ((want + slot_sz - 1u) / slot_sz) * slot_sz;
    want = (want + 0xFFFu) & ~0xFFFu;
    
    s->ring = (mvc3_ring_slot_t *)g_api->kmalloc(want);
    if (!s->ring) {
        log("MAP_RING: kmalloc failed");
        session_push_resp(s, &resp, sizeof(resp));
        return;
    }
    memset_local(s->ring, 0, want);
    s->ring_bytes      = want;
    s->ring_slot_count = want / slot_sz;
    s->ring_head       = 0;
    s->ring_user_va    = 0;

    if (g_api->devfs_mmap_region) {
        void *uva = g_api->devfs_mmap_region(
            (uint64_t)(uintptr_t)s->ring, want, 3, 0 /*virt*/);
        if (uva != (void *)-1) {
            s->ring_user_va   = (uint64_t)(uintptr_t)uva;
            s->ring_is_mapped = 1;
            resp.user_addr    = s->ring_user_va;
            resp.actual_size  = want;
            log("MAP_RING: zero-copy ring mapped into userland");
        } else {
            resp.user_addr   = 0;
            resp.actual_size = want;
            log("MAP_RING: mmap failed, copy-batch fallback");
        }
    } else {
        resp.user_addr   = 0;
        resp.actual_size = want;
        log("MAP_RING: devfs_mmap_region unavailable, copy-batch fallback");
    }

    session_push_resp(s, &resp, sizeof(resp));
}

static void handle_submit(mvc3_session_t *s, const mvc3_submit_t *sub) {
    if (!s->ring) return;
    uint64_t count = sub->count;
    if (count > s->ring_slot_count) count = s->ring_slot_count;
    /*
     * Userland resets its write offset to 0 after every flush, so slots
     * are always written starting at ring[0] each frame.  ring_head must
     * not advance across frames; reading from [0..count-1] is correct.
     */
    for (uint64_t i = 0; i < count; i++) {
        dispatch_slot(s, &s->ring[i]);
    }
}

static void handle_enqueue(mvc3_session_t *s, const mvc3_enqueue_t *pkt) {
    dispatch_slot(s, &pkt->slot);
}

static void handle_flush(mvc3_session_t *s, const mvc3_flush_t *pkt) {
    if (!session_screen_ready(s)) return;
    /* Presenting is independent of acceleration; gfx_flush is a no-op
     * error on GPUs that have no flush hook. */
    if (g_api->gfx_flush)
        g_api->gfx_flush(pkt->x, pkt->y, pkt->w, pkt->h);
}

static void handle_alloc_buf(mvc3_session_t *s, const mvc3_alloc_buf_req_t *req) {
    mvc3_alloc_buf_resp_t resp;
    memset_local(&resp, 0, sizeof(resp));
    resp.hdr.magic       = MVC3_MAGIC;
    resp.hdr.abi_version = MVC3_ABI_VERSION;
    resp.hdr.cmd         = MVC3_CMD_ALLOC_BUF;
    resp.hdr.size_bytes  = sizeof(resp);

    if (s->n_mappings >= MVC3_MAX_MAPPINGS) {
        log("ALLOC_BUF: mapping table full");
        session_push_resp(s, &resp, sizeof(resp));
        return;
    }

    uint64_t sz = ((uint64_t)req->size_bytes + 0xFFFu) & ~(uint64_t)0xFFF;
    void *buf = g_api->kmalloc(sz);
    if (!buf) {
        session_push_resp(s, &resp, sizeof(resp));
        return;
    }
    memset_local(buf, 0, sz);

    uint32_t idx = s->n_mappings++;
    s->mappings[idx].kva     = buf;
    s->mappings[idx].size    = sz;
    s->mappings[idx].user_va = 0;

    const framebuffer_t *fb = g_api->gfx_get_framebuffer
                            ? g_api->gfx_get_framebuffer() : (void *)0;

    /*
     * Return the full 64-bit kernel VA as the handle.
     * Truncating to 32 bits would corrupt any KVA above 4 GiB (e.g.
     * 0xFFFF800001xxxxxx) and break the mvi0_mmap mapping-table lookup.
     */
    resp.handle = (uint64_t)(uintptr_t)buf;
    resp.pitch  = fb ? fb->pitch : 0;
    session_push_resp(s, &resp, sizeof(resp));
}

static void handle_map_buf(mvc3_session_t *s, const mvc3_map_buf_req_t *req) {
    mvc3_map_buf_resp_t resp;
    memset_local(&resp, 0, sizeof(resp));
    resp.hdr.magic       = MVC3_MAGIC;
    resp.hdr.abi_version = MVC3_ABI_VERSION;
    resp.hdr.cmd         = MVC3_CMD_MAP_BUF;
    resp.hdr.size_bytes  = sizeof(resp);

    /* req->handle is the full 64-bit KVA returned by ALLOC_BUF */
    void    *kva = (void *)(uintptr_t)req->handle;
    uint64_t sz  = 0;
    uint64_t mi  = s->n_mappings;

    for (uint64_t i = 0; i < s->n_mappings; i++) {
        if (s->mappings[i].kva == kva) { sz = s->mappings[i].size; mi = i; break; }
    }

    if (sz == 0 || !g_api->devfs_mmap_region) {
        session_push_resp(s, &resp, sizeof(resp));
        return;
    }

    if (s->mappings[mi].user_va != 0) {
        resp.user_addr  = s->mappings[mi].user_va;
        resp.size_bytes = (uint32_t)sz;
    } else {
        void *uva = g_api->devfs_mmap_region(
            (uint64_t)(uintptr_t)kva, sz, 3, 0 /*virt*/);
        if (uva != (void *)-1)
            s->mappings[mi].user_va = (uint64_t)(uintptr_t)uva;
        resp.user_addr  = s->mappings[mi].user_va;
        resp.size_bytes = (uint32_t)sz;
    }

    if (s->mappings[mi].is_surface) {
        resp.pitch = s->mappings[mi].pitch;
        resp.fmt   = s->mappings[mi].fmt;
    } else {
        const framebuffer_t *fb = g_api->gfx_get_framebuffer
                                ? g_api->gfx_get_framebuffer() : (void *)0;
        if (fb) { resp.pitch = fb->pitch; resp.fmt = (uint32_t)fb->fmt; }
    }

    session_push_resp(s, &resp, sizeof(resp));
}

static void handle_alloc_surface(mvc3_session_t *s,
                                 const mvc3_alloc_surface_req_t *req) {
    mvc3_alloc_surface_resp_t resp;
    memset_local(&resp, 0, sizeof(resp));
    resp.hdr.magic       = MVC3_MAGIC;
    resp.hdr.abi_version = MVC3_ABI_VERSION;
    resp.hdr.cmd         = MVC3_CMD_ALLOC_SURFACE;
    resp.hdr.size_bytes  = sizeof(resp);

    if (s->n_mappings >= MVC3_MAX_MAPPINGS) {
        log("ALLOC_SURFACE: mapping table full");
        goto done;
    }
    if (req->fmt != MVC3_SURFACE_FMT_ARGB8888 ||
        req->width == 0 || req->height == 0 ||
        req->width > MVC3_MAX_SURFACE_DIM || req->height > MVC3_MAX_SURFACE_DIM) {
        log("ALLOC_SURFACE: unsupported format or size");
        goto done;
    }

    uint64_t pitch = (uint64_t)req->width * 4u;
    uint64_t bytes = pitch * req->height;
    if (bytes > MVC3_MAX_SURFACE_BYTES) {
        log("ALLOC_SURFACE: exceeds MVC3_MAX_SURFACE_BYTES");
        goto done;
    }

    uint64_t sz  = (bytes + 0xFFFu) & ~(uint64_t)0xFFF;
    void    *buf = g_api->kmalloc(sz);
    if (!buf) goto done;
    memset_local(buf, 0, sz);

    uint32_t idx = s->n_mappings++;
    s->mappings[idx].kva        = buf;
    s->mappings[idx].size       = sz;
    s->mappings[idx].user_va    = 0;
    s->mappings[idx].width      = req->width;
    s->mappings[idx].height     = req->height;
    s->mappings[idx].pitch      = (uint32_t)pitch;
    s->mappings[idx].fmt        = req->fmt;
    s->mappings[idx].is_surface = 1;

    resp.handle     = (uint64_t)(uintptr_t)buf;
    resp.pitch      = (uint32_t)pitch;
    resp.size_bytes = (uint32_t)sz;

done:
    session_push_resp(s, &resp, sizeof(resp));
}

static void handle_gpu3d_selftest(mvc3_session_t *s) {
    mvc3_gpu3d_selftest_resp_t resp;
    memset_local(&resp, 0, sizeof(resp));
    resp.hdr.magic       = MVC3_MAGIC;
    resp.hdr.abi_version = MVC3_ABI_VERSION;
    resp.hdr.cmd         = MVC3_CMD_GPU3D_SELFTEST;
    resp.hdr.size_bytes  = sizeof(resp);

    gpu3d_selftest_result_t r;
    memset_local(&r, 0, sizeof(r));
    /* -38: no self-test hook (kernel too old) */
    int rc = g_api->gpu3d_selftest ? g_api->gpu3d_selftest(&r) : GPU3D_ERR_NOSYS;

    resp.status         = rc;
    resp.ran_mask       = r.ran_mask;
    resp.fail_mask      = r.fail_mask;
    resp.jobs_submitted = r.jobs_submitted;
    resp.last_fence     = r.last_fence;
    resp.errors_total   = r.errors_total;
    session_push_resp(s, &resp, sizeof(resp));
}

static const sqrm_gpu3d_ops_t *g3d_ops(void);
static int g3d_caps(const sqrm_gpu3d_ops_t *ops, gpu3d_caps_t *c);

/* Compute only exists on a backend that proved it at boot (GPU3D_CAPF_COMPUTE).
 * Everywhere else the stage, the storage usage bit and both new ops are
 * rejected here, so those backends never see them. */
static int g3d_compute_ok(const sqrm_gpu3d_ops_t *ops) {
    gpu3d_caps_t c;
    return ops && g3d_caps(ops, &c) == GPU3D_OK && (c.flags & GPU3D_CAPF_COMPUTE) != 0;
}

static void handle_gpu3d_shader_validate(mvc3_session_t *s,
                                         const uint8_t *pkt, uint32_t bytes) {
    const mvc3_gpu3d_shader_validate_req_t *req =
        (const mvc3_gpu3d_shader_validate_req_t *)pkt;
    mvc3_gpu3d_shader_validate_resp_t resp;
    uint32_t payload_bytes = bytes - (uint32_t)sizeof(*req);

    memset_local(&resp, 0, sizeof(resp));
    resp.hdr.magic = MVC3_MAGIC;
    resp.hdr.abi_version = MVC3_ABI_VERSION;
    resp.hdr.cmd = MVC3_CMD_GPU3D_SHADER_VALIDATE;
    resp.hdr.size_bytes = sizeof(resp);
    if (req->module_bytes != payload_bytes || !payload_bytes ||
        payload_bytes > sizeof(s->pkt_buf) - sizeof(*req) ||
        (req->stage != GPU3D_STAGE_VERTEX && req->stage != GPU3D_STAGE_FRAGMENT &&
         req->stage != GPU3D_STAGE_COMPUTE)) {
        resp.status = GPU3D_ERR_INVAL;
    } else if (req->stage == GPU3D_STAGE_COMPUTE && !g3d_compute_ok(g3d_ops())) {
        resp.status = GPU3D_ERR_NOSYS;
    } else if (!g_api->gpu3d_shader_validate) {
        resp.status = GPU3D_ERR_NOSYS;
    } else {
        resp.status = g_api->gpu3d_shader_validate(req->stage,
            pkt + sizeof(*req), payload_bytes);
    }
    session_push_resp(s, &resp, sizeof(resp));
}

static void handle_gpu3d_render_demo(mvc3_session_t *s,
                                    const mvc3_gpu3d_render_demo_req_t *req) {
    enum { DEMO_W = 128u, DEMO_H = 128u, DISPLAY_W = 256u, DISPLAY_H = 256u };
    mvc3_gpu3d_render_demo_resp_t resp;
    const framebuffer_t *fb = g_api->gfx_get_framebuffer
                            ? g_api->gfx_get_framebuffer() : (void *)0;
    uint32_t *pixels = (uint32_t *)g_api->kmalloc(DEMO_W * DEMO_H * 4u);
    uint32_t *scaled = (uint32_t *)g_api->kmalloc(DISPLAY_W * DISPLAY_H * 4u);
    int rc = (pixels && scaled) ? GPU3D_ERR_NOSYS : GPU3D_ERR_NOMEM;

    memset_local(&resp, 0, sizeof(resp));
    resp.hdr.magic = MVC3_MAGIC;
    resp.hdr.abi_version = MVC3_ABI_VERSION;
    resp.hdr.cmd = MVC3_CMD_GPU3D_RENDER_DEMO;
    resp.hdr.size_bytes = sizeof(resp);

    if (!session_screen_ready(s)) {
        rc = GPU3D_OK;                       /* target VT hidden: drop frame */
    } else if (pixels && scaled && fb && fb->addr && g_api->gpu3d_render_demo) {
        rc = g_api->gpu3d_render_demo(pixels, DEMO_W, DEMO_H,
                                      DEMO_W * 4u, req->angle_bits);
        if (rc == GPU3D_OK) {
            for (uint32_t y = 0; y < DEMO_H; y++) {
                for (uint32_t x = 0; x < DEMO_W; x++) {
                    uint32_t px = pixels[y * DEMO_W + x];
                    uint32_t dx = x * 2u, dy = y * 2u;
                    scaled[dy * DISPLAY_W + dx] = px;
                    scaled[dy * DISPLAY_W + dx + 1u] = px;
                    scaled[(dy + 1u) * DISPLAY_W + dx] = px;
                    scaled[(dy + 1u) * DISPLAY_W + dx + 1u] = px;
                }
            }
            uint32_t x = fb->width > DISPLAY_W ? (fb->width - DISPLAY_W) / 2u : 0u;
            uint32_t y = fb->height > DISPLAY_H ? (fb->height - DISPLAY_H) / 2u : 0u;
            uint32_t w = fb->width < DISPLAY_W ? fb->width : DISPLAY_W;
            uint32_t h = fb->height < DISPLAY_H ? fb->height : DISPLAY_H;
            uint32_t caps = g_api->gfx_get_caps ? g_api->gfx_get_caps() : 0u;

            if (g_api->gfx_fill_rect)
                g_api->gfx_fill_rect(0, 0, fb->width, fb->height, 0xFF080B14u);
            else
                sw_fill_rect(fb, 0, 0, fb->width, fb->height, 0xFF080B14u);

            if ((caps & SQRM_GPU_CAP_BLIT_BUF) && g_api->gfx_blit_buffer) {
                rc = g_api->gfx_blit_buffer(x, y, w, h, scaled, DISPLAY_W * 4u);
            } else {
                sw_blit_buf(fb, (uint64_t)(uintptr_t)scaled, 0, 0,
                            x, y, w, h, DISPLAY_W * 4u);
            }
            if (rc != 0) {
                sw_blit_buf(fb, (uint64_t)(uintptr_t)scaled, 0, 0,
                            x, y, w, h, DISPLAY_W * 4u);
                rc = GPU3D_OK;
            }
            if (rc == 0) {
                if (g_api->gfx_flush)
                    g_api->gfx_flush(0, 0, fb->width, fb->height);
                rc = GPU3D_OK;
            }
        }
    }
    if (pixels) g_api->kfree(pixels);
    if (scaled) g_api->kfree(scaled);
    resp.status = rc;
    session_push_resp(s, &resp, sizeof(resp));
}

/* ══════════════════════════════════════════════════════════════════════
 * Generic GPU3D
 *
 * MVC3 owns per-session handle tables for buffer objects and shaders and
 * validates every command stream before it is queued on gpu_sched. It knows
 * nothing about what the stream draws: windows, cubes, UI or compute-free
 * games all go through the same path. See mvc3.h for the wire format and
 * gpu3d.h for the stream format.
 *
 * Lifetime rules:
 *   - A submit records its fence on every BO / shader it references. Destroy
 *     waits for that fence first, so a backend never sees a freed object.
 *   - The job context (stream copy + resolved pointers) is freed by the
 *     retire callback on the worker thread; the session tables are never
 *     touched from the worker.
 *   - A CPU-mapped BO cannot be unmapped from userland (no unmap API), so
 *     destroying one parks it for reuse by an identical BO_CREATE instead of
 *     freeing memory a process may still have mapped.
 * ══════════════════════════════════════════════════════════════════════ */

#define MVC3_G3D_FENCE_TIMEOUT_MS  10000u
#define MVC3_G3D_PRESENT_CPU_COPY  1   /* PRESENT status: scanned out from CPU memory */
#define MVC3_G3D_ERR_BUSY          (-16)
#define MVC3_G3D_ERR_TIMEDOUT      (-110)
#define MVC3_G3D_MAX_DIM           16384u
#define MVC3_G3D_MAX_COORD         65536u
#define MVC3_G3D_MAX_STRIDE        4096u

static void gpu3d_status_resp(mvc3_session_t *s, uint32_t cmd, int rc) {
    mvc3_gpu3d_status_resp_t resp;
    memset_local(&resp, 0, sizeof(resp));
    resp.hdr.magic = MVC3_MAGIC;
    resp.hdr.abi_version = MVC3_ABI_VERSION;
    resp.hdr.cmd = cmd;
    resp.hdr.size_bytes = sizeof(resp);
    resp.status = rc;
    session_push_resp(s, &resp, sizeof(resp));
}

static const sqrm_gpu3d_ops_t *g3d_ops(void) {
    uint32_t caps = g_api->gfx_get_caps ? g_api->gfx_get_caps() : 0u;
    if (!(caps & SQRM_GPU_CAP_3D_PIPELINE) || !g_api->gpu3d_get_ops ||
        !g_api->gpu3d_submit || !g_api->gpu3d_fence_wait)
        return (const sqrm_gpu3d_ops_t *)0;
    return g_api->gpu3d_get_ops();
}

static int g3d_caps(const sqrm_gpu3d_ops_t *ops, gpu3d_caps_t *c) {
    memset_local(c, 0, sizeof(*c));
    if (!ops || !ops->caps_query) return GPU3D_ERR_NOSYS;
    return ops->caps_query(c);
}

static void g3d_init_resp_hdr(mvc3_hdr_t *h, uint32_t cmd, uint32_t size) {
    h->magic = MVC3_MAGIC;
    h->abi_version = MVC3_ABI_VERSION;
    h->cmd = cmd;
    h->size_bytes = size;
}

/* Wait for the last job that touched an object. 0 or a negative error. */
static int g3d_wait_fence(uint64_t fence) {
    if (!fence) return GPU3D_OK;
    if (g_api->gpu3d_fence_signaled && g_api->gpu3d_fence_signaled(fence) == 1)
        return GPU3D_OK;
    return g_api->gpu3d_fence_wait(fence, MVC3_G3D_FENCE_TIMEOUT_MS);
}

static uint32_t g3d_fmt_bytes(uint32_t f) {
    switch (f) {
    case GPU3D_FMT_B8G8R8A8_UNORM: case GPU3D_FMT_B8G8R8X8_UNORM:
    case GPU3D_FMT_R8G8B8A8_UNORM: case GPU3D_FMT_R32_FLOAT:
    case GPU3D_FMT_R32_UINT:       return 4;
    case GPU3D_FMT_R8_UNORM:       return 1;
    case GPU3D_FMT_R16_UINT:       return 2;
    case GPU3D_FMT_R32G32_FLOAT:   return 8;
    case GPU3D_FMT_R32G32B32_FLOAT:return 12;
    case GPU3D_FMT_R32G32B32A32_FLOAT: return 16;
    default: return 0;
    }
}
static int g3d_fmt_is_color32(uint32_t f) {
    return f == GPU3D_FMT_B8G8R8A8_UNORM || f == GPU3D_FMT_B8G8R8X8_UNORM ||
           f == GPU3D_FMT_R8G8B8A8_UNORM;
}
static int g3d_fmt_is_depth(uint32_t f) {
    return f == GPU3D_FMT_D32_FLOAT || f == GPU3D_FMT_D24_UNORM_S8_UINT;
}
static int g3d_is_image(const gpu3d_bo_t *b) {
    return b->desc.width && b->desc.height;
}

static int g3d_bo_slot(mvc3_session_t *s, uint32_t handle) {
    if (!handle || handle > MVC3_G3D_MAX_BOS) return -1;
    return s->g3d_bos[handle - 1u].state == G3D_BO_LIVE ? (int)(handle - 1u) : -1;
}

/* ── GET_CAPS ──────────────────────────────────────────────────────── */

static void handle_gpu3d_get_caps(mvc3_session_t *s) {
    mvc3_gpu3d_get_caps_resp_t resp;
    gpu3d_caps_t c;
    const sqrm_gpu3d_ops_t *ops = g3d_ops();

    memset_local(&resp, 0, sizeof(resp));
    g3d_init_resp_hdr(&resp.hdr, MVC3_CMD_GPU3D_GET_CAPS, sizeof(resp));
    resp.status = ops ? g3d_caps(ops, &c) : GPU3D_ERR_NOSYS;
    if (resp.status == GPU3D_OK) {
        resp.abi_version        = c.abi_version;
        resp.flags              = c.flags;
        resp.max_texture_dim    = c.max_texture_dim;
        resp.max_render_targets = c.max_render_targets;
        resp.max_vertex_attrs   = c.max_vertex_attrs;
        resp.max_stream_dwords  = c.max_stream_dwords < MVC3_G3D_MAX_STREAM_DWORDS
                                ? c.max_stream_dwords : MVC3_G3D_MAX_STREAM_DWORDS;
        resp.max_bos            = MVC3_G3D_MAX_BOS;
        resp.max_shaders        = MVC3_G3D_MAX_SHADERS;
        resp.max_bo_bytes       = c.max_bo_bytes;
        resp.vram_bytes         = c.vram_bytes;
    }
    session_push_resp(s, &resp, sizeof(resp));
}

/* ── Buffer objects ────────────────────────────────────────────────── */

static void g3d_dirty_all(mvc3_g3d_bo_t *e);

static int g3d_desc_ok(const mvc3_gpu3d_bo_create_req_t *r, const gpu3d_caps_t *c) {
    int image = r->width || r->height;
    if (r->usage & ~(uint32_t)((c->flags & GPU3D_CAPF_COMPUTE) ? GPU3D_BO_USAGE_MASK
                                                                : GPU3D_BO_USAGE_MASK_V1))
        return 0;
    if (image && (r->usage & GPU3D_BO_STORAGE)) return 0;   /* linear buffers only */
    if (r->placement >= 3u) return 0;
    if (r->mip_levels > 1u) return 0;               /* no mip chains yet */
    if (image) {
        if (!r->width || !r->height || r->format == GPU3D_FMT_INVALID ||
            r->format >= GPU3D_FMT_COUNT)
            return 0;
        if (r->width > c->max_texture_dim || r->height > c->max_texture_dim ||
            r->width > MVC3_G3D_MAX_DIM || r->height > MVC3_G3D_MAX_DIM)
            return 0;
        if (r->usage & (GPU3D_BO_VERTEX | GPU3D_BO_INDEX | GPU3D_BO_CONSTANT)) return 0;
        if ((uint64_t)r->width * r->height * 4u > c->max_bo_bytes) return 0;
    } else {
        if (!r->size_bytes || r->size_bytes > c->max_bo_bytes) return 0;
        if (r->usage & (GPU3D_BO_SAMPLED | GPU3D_BO_RENDER_TARGET |
                        GPU3D_BO_DEPTH_STENCIL | GPU3D_BO_SCANOUT))
            return 0;
    }
    return 1;
}

static void handle_gpu3d_bo_create(mvc3_session_t *s,
                                   const mvc3_gpu3d_bo_create_req_t *req) {
    mvc3_gpu3d_bo_create_resp_t resp;
    const sqrm_gpu3d_ops_t *ops = g3d_ops();
    gpu3d_caps_t caps;
    gpu3d_bo_desc_t d;
    int rc = GPU3D_ERR_NOSYS;
    int slot = -1;

    memset_local(&resp, 0, sizeof(resp));
    g3d_init_resp_hdr(&resp.hdr, MVC3_CMD_GPU3D_BO_CREATE, sizeof(resp));

    if (ops && ops->bo_create && ops->bo_destroy) {
        rc = g3d_caps(ops, &caps);
        if (rc == GPU3D_OK && !g3d_desc_ok(req, &caps)) rc = GPU3D_ERR_INVAL;
    }
    if (rc != GPU3D_OK) goto done;

    memset_local(&d, 0, sizeof(d));
    d.size_bytes = (req->width || req->height) ? 0 : req->size_bytes;
    d.usage = req->usage; d.placement = req->placement; d.format = req->format;
    d.width = req->width; d.height = req->height;
    d.mip_levels = req->mip_levels ? req->mip_levels : 1u;

    /* Reuse a parked CPU-mapped BO with an identical description. */
    for (uint32_t i = 0; i < MVC3_G3D_MAX_BOS; i++) {
        mvc3_g3d_bo_t *e = &s->g3d_bos[i];
        if (e->state == G3D_BO_PARKED && !e->share && e->bo.kva &&
            e->bo.desc.size_bytes == d.size_bytes && e->bo.desc.usage == d.usage &&
            e->bo.desc.placement == d.placement && e->bo.desc.format == d.format &&
            e->bo.desc.width == d.width && e->bo.desc.height == d.height) {
            if (g3d_wait_fence(e->last_fence) != GPU3D_OK) continue;
            memset_local(e->bo.kva, 0, (size_t)e->bo.size_bytes);
            e->state = G3D_BO_LIVE;
            g3d_dirty_all(e);
            slot = (int)i;
            break;
        }
    }
    if (slot < 0) {
        for (uint32_t i = 0; i < MVC3_G3D_MAX_BOS; i++)
            if (s->g3d_bos[i].state == G3D_BO_FREE) { slot = (int)i; break; }
        if (slot < 0) { rc = GPU3D_ERR_NOMEM; goto done; }
        mvc3_g3d_bo_t *e = &s->g3d_bos[slot];
        memset_local(e, 0, sizeof(*e));
        rc = ops->bo_create(&d, &e->bo);
        if (rc != GPU3D_OK) goto done;
        e->state = G3D_BO_LIVE;
        g3d_dirty_all(e);
    }
    {
        mvc3_g3d_bo_t *e = &s->g3d_bos[slot];
        resp.handle      = (uint32_t)slot + 1u;
        resp.size_bytes  = e->bo.size_bytes;
        resp.pitch_bytes = e->bo.pitch_bytes;
    }
done:
    resp.status = rc;
    session_push_resp(s, &resp, sizeof(resp));
}

static void handle_gpu3d_bo_map(mvc3_session_t *s,
                                const mvc3_gpu3d_handle_req_t *req) {
    mvc3_gpu3d_bo_map_resp_t resp;
    int slot = g3d_bo_slot(s, req->handle);
    int rc = GPU3D_ERR_INVAL;

    memset_local(&resp, 0, sizeof(resp));
    g3d_init_resp_hdr(&resp.hdr, MVC3_CMD_GPU3D_BO_MAP, sizeof(resp));
    if (slot >= 0) {
        mvc3_g3d_bo_t *e = &s->g3d_bos[slot];
        if (!(e->bo.desc.usage & GPU3D_BO_CPU_MAP) || !e->bo.kva ||
            !g_api->devfs_mmap_region) {
            rc = GPU3D_ERR_NOSYS;
        } else {
            if (!e->user_va) {
                void *uva = g_api->devfs_mmap_region(
                    (uint64_t)(uintptr_t)e->bo.kva, (size_t)e->bo.size_bytes, 3, 0);
                if (uva != (void *)-1) e->user_va = (uint64_t)(uintptr_t)uva;
            }
            if (e->user_va) {
                resp.user_addr   = e->user_va;
                resp.size_bytes  = e->bo.size_bytes;
                resp.pitch_bytes = e->bo.pitch_bytes;
                rc = GPU3D_OK;
            } else {
                rc = GPU3D_ERR_NOMEM;
            }
        }
    }
    resp.status = rc;
    session_push_resp(s, &resp, sizeof(resp));
}

static mvc3_g3d_share_t *g3d_share_find(uint64_t share_id) {
    if (!share_id) return (mvc3_g3d_share_t *)0;
    for (uint32_t i = 0; i < MVC3_G3D_MAX_SHARES; i++) {
        mvc3_g3d_share_t *sh = &g_g3d_shares[i];
        if (sh->used && sh->share_id == share_id) return sh;
    }
    return (mvc3_g3d_share_t *)0;
}

static int g3d_share_unref(mvc3_g3d_share_t *sh, const sqrm_gpu3d_ops_t *ops) {
    if (!sh || !sh->used) return GPU3D_OK;
    if (sh->refs > 1u) {
        sh->refs--;
        return GPU3D_OK;
    }
    /* The backend BO is shared by every session copy; wait for the latest
     * submit from any of them before tearing it down. */
    if (g3d_wait_fence(sh->last_fence) != GPU3D_OK)
        return MVC3_G3D_ERR_BUSY;
    if (ops && ops->bo_destroy) ops->bo_destroy(&sh->bo);
    memset_local(sh, 0, sizeof(*sh));
    return GPU3D_OK;
}

static void handle_gpu3d_bo_export(mvc3_session_t *s,
                                   const mvc3_gpu3d_bo_export_req_t *req) {
    mvc3_gpu3d_bo_export_resp_t resp;
    int rc = GPU3D_ERR_INVAL;
    int slot = g3d_bo_slot(s, req->handle);

    memset_local(&resp, 0, sizeof(resp));
    g3d_init_resp_hdr(&resp.hdr, MVC3_CMD_GPU3D_BO_EXPORT, sizeof(resp));
    if (slot >= 0) {
        mvc3_g3d_bo_t *e = &s->g3d_bos[slot];
        if (g3d_is_image(&e->bo) &&
            (e->bo.desc.usage & GPU3D_BO_SAMPLED) && e->bo.kva) {
            mvc3_g3d_share_t *sh = e->share;
            if (!sh) {
                for (uint32_t i = 0; i < MVC3_G3D_MAX_SHARES; i++) {
                    if (!g_g3d_shares[i].used) {
                        sh = &g_g3d_shares[i];
                        break;
                    }
                }
                if (!sh) {
                    rc = GPU3D_ERR_NOMEM;
                } else {
                    uint64_t id = g_g3d_next_share_id++;
                    if (!id) id = g_g3d_next_share_id++;
                    memset_local(sh, 0, sizeof(*sh));
                    sh->used = 1;
                    sh->refs = 1;
                    sh->share_id = id;
                    sh->last_fence = e->last_fence;
                    memcpy_local(&sh->bo, &e->bo, sizeof(sh->bo));
                    e->share = sh;
                }
            }
            if (sh) {
                resp.share_id    = sh->share_id;
                resp.size_bytes  = e->bo.size_bytes;
                resp.usage       = e->bo.desc.usage;
                resp.placement   = e->bo.desc.placement;
                resp.format      = e->bo.desc.format;
                resp.width       = e->bo.desc.width;
                resp.height      = e->bo.desc.height;
                resp.pitch_bytes = e->bo.pitch_bytes;
                resp.mip_levels  = e->bo.desc.mip_levels;
                rc = GPU3D_OK;
            }
        }
    }
    resp.status = rc;
    session_push_resp(s, &resp, sizeof(resp));
}

static void handle_gpu3d_bo_import(mvc3_session_t *s,
                                   const mvc3_gpu3d_bo_import_req_t *req) {
    mvc3_gpu3d_bo_import_resp_t resp;
    int rc = GPU3D_ERR_INVAL;
    mvc3_g3d_share_t *sh = g3d_share_find(req->share_id);

    memset_local(&resp, 0, sizeof(resp));
    g3d_init_resp_hdr(&resp.hdr, MVC3_CMD_GPU3D_BO_IMPORT, sizeof(resp));
    if (sh && g3d_is_image(&sh->bo) &&
        (sh->bo.desc.usage & GPU3D_BO_SAMPLED) && sh->bo.kva) {
        int slot = -1;
        for (uint32_t i = 0; i < MVC3_G3D_MAX_BOS; i++)
            if (s->g3d_bos[i].state == G3D_BO_FREE) { slot = (int)i; break; }
        if (slot < 0) {
            rc = GPU3D_ERR_NOMEM;
        } else {
            mvc3_g3d_bo_t *e = &s->g3d_bos[slot];
            memset_local(e, 0, sizeof(*e));
            memcpy_local(&e->bo, &sh->bo, sizeof(e->bo));
            /* Importer may sample but cannot map or mark dirty. */
            e->bo.desc.usage &= ~(uint32_t)(GPU3D_BO_CPU_MAP |
                                            GPU3D_BO_DIRTY_TRACKED);
            e->state = G3D_BO_LIVE;
            e->last_fence = sh->last_fence;
            e->share = sh;
            sh->refs++;
            resp.handle      = (uint32_t)slot + 1u;
            resp.size_bytes  = e->bo.size_bytes;
            resp.pitch_bytes = e->bo.pitch_bytes;
            resp.usage       = e->bo.desc.usage;
            resp.format      = e->bo.desc.format;
            resp.width       = e->bo.desc.width;
            resp.height      = e->bo.desc.height;
            resp.placement   = e->bo.desc.placement;
            rc = GPU3D_OK;
        }
    }
    resp.status = rc;
    session_push_resp(s, &resp, sizeof(resp));
}

static int g3d_bo_release(mvc3_g3d_bo_t *e, const sqrm_gpu3d_ops_t *ops) {
    if (e->user_va) { e->state = G3D_BO_PARKED; return GPU3D_OK; }
    if (e->share) {
        int rc = g3d_share_unref(e->share, ops);
        if (rc != GPU3D_OK) return rc;
    } else if (ops && ops->bo_destroy) {
        ops->bo_destroy(&e->bo);
    }
    memset_local(e, 0, sizeof(*e));
    return GPU3D_OK;
}

static void handle_gpu3d_bo_destroy(mvc3_session_t *s,
                                    const mvc3_gpu3d_handle_req_t *req) {
    const sqrm_gpu3d_ops_t *ops = g3d_ops();
    int slot = g3d_bo_slot(s, req->handle);
    int rc = GPU3D_ERR_INVAL;
    if (slot >= 0) {
        mvc3_g3d_bo_t *e = &s->g3d_bos[slot];
        rc = g3d_wait_fence(e->last_fence);
        if (rc == GPU3D_OK) {
            rc = g3d_bo_release(e, ops);
            if (rc != GPU3D_OK) rc = MVC3_G3D_ERR_BUSY;
        } else if (rc != GPU3D_ERR_INVAL) {
            rc = MVC3_G3D_ERR_BUSY;
        }
    }
    gpu3d_status_resp(s, MVC3_CMD_GPU3D_BO_DESTROY, rc);
}

/* Marks the whole object dirty (new or reused BO). */
static void g3d_dirty_all(mvc3_g3d_bo_t *e) {
    e->dirty_any = 1;
    e->dirty[0] = 0; e->dirty[1] = 0;
    if (g3d_is_image(&e->bo)) { e->dirty[2] = e->bo.desc.width; e->dirty[3] = e->bo.desc.height; }
    else                      { e->dirty[2] = (uint32_t)e->bo.size_bytes; e->dirty[3] = 1; }
}

static void handle_gpu3d_bo_dirty(mvc3_session_t *s,
                                  const mvc3_gpu3d_bo_dirty_req_t *req) {
    int slot = g3d_bo_slot(s, req->handle);
    int rc = GPU3D_ERR_INVAL;
    if (slot >= 0) {
        mvc3_g3d_bo_t *e = &s->g3d_bos[slot];
        uint32_t x0 = req->x0, y0 = req->y0, x1 = req->x1, y1 = req->y1;
        uint32_t w, h;
        if (g3d_is_image(&e->bo)) { w = e->bo.desc.width; h = e->bo.desc.height; }
        else { w = (uint32_t)e->bo.size_bytes; h = 1; y0 = 0; y1 = 1; }
        if ((e->bo.desc.usage & GPU3D_BO_DIRTY_TRACKED) &&
            x0 < x1 && y0 < y1 && x1 <= w && y1 <= h) {
            if (!e->dirty_any) {
                e->dirty[0] = x0; e->dirty[1] = y0; e->dirty[2] = x1; e->dirty[3] = y1;
                e->dirty_any = 1;
            } else {
                if (x0 < e->dirty[0]) e->dirty[0] = x0;
                if (y0 < e->dirty[1]) e->dirty[1] = y0;
                if (x1 > e->dirty[2]) e->dirty[2] = x1;
                if (y1 > e->dirty[3]) e->dirty[3] = y1;
            }
            rc = GPU3D_OK;
        }
    }
    gpu3d_status_resp(s, MVC3_CMD_GPU3D_BO_DIRTY, rc);
}

/* ── Shaders ───────────────────────────────────────────────────────── */

static void handle_gpu3d_shader_create(mvc3_session_t *s,
                                       const mvc3_gpu3d_shader_create_req_t *req) {
    mvc3_gpu3d_shader_create_resp_t resp;
    const sqrm_gpu3d_ops_t *ops = g3d_ops();
    uint8_t *tmp = (uint8_t *)0;
    int rc = GPU3D_ERR_NOSYS;

    memset_local(&resp, 0, sizeof(resp));
    g3d_init_resp_hdr(&resp.hdr, MVC3_CMD_GPU3D_SHADER_CREATE, sizeof(resp));

    if (ops && ops->shader_create && ops->shader_destroy) {
        if ((req->stage != GPU3D_STAGE_VERTEX && req->stage != GPU3D_STAGE_FRAGMENT &&
             !(req->stage == GPU3D_STAGE_COMPUTE && g3d_compute_ok(ops))) ||
            !req->module_bytes || req->module_bytes > MVC3_G3D_MAX_SHADER_BYTES ||
            !req->module) {
            rc = GPU3D_ERR_INVAL;
        } else {
            int slot = -1;
            for (uint32_t i = 0; i < MVC3_G3D_MAX_SHADERS; i++)
                if (!s->g3d_shaders[i].used) { slot = (int)i; break; }
            tmp = (uint8_t *)g_api->kmalloc(req->module_bytes);
            if (slot < 0 || !tmp) {
                rc = GPU3D_ERR_NOMEM;
            } else if (g_api->usercopy_from_user(tmp,
                           (const void *)(uintptr_t)req->module,
                           req->module_bytes) != 0) {
                rc = GPU3D_ERR_INVAL;
            } else {
                uint64_t cookie = 0;
                rc = ops->shader_create(req->stage, tmp, req->module_bytes, &cookie);
                if (rc == GPU3D_OK) {
                    mvc3_g3d_shader_t *e = &s->g3d_shaders[slot];
                    memset_local(e, 0, sizeof(*e));
                    e->used = 1; e->stage = req->stage; e->cookie = cookie;
                    resp.handle = (uint32_t)slot + 1u;
                }
            }
        }
    }
    if (tmp) g_api->kfree(tmp);
    resp.status = rc;
    session_push_resp(s, &resp, sizeof(resp));
}

static void handle_gpu3d_shader_destroy(mvc3_session_t *s,
                                        const mvc3_gpu3d_handle_req_t *req) {
    const sqrm_gpu3d_ops_t *ops = g3d_ops();
    int rc = GPU3D_ERR_INVAL;
    if (ops && ops->shader_destroy && req->handle &&
        req->handle <= MVC3_G3D_MAX_SHADERS &&
        s->g3d_shaders[req->handle - 1u].used) {
        mvc3_g3d_shader_t *e = &s->g3d_shaders[req->handle - 1u];
        rc = g3d_wait_fence(e->last_fence);
        if (rc == GPU3D_OK) {
            ops->shader_destroy(e->cookie);
            memset_local(e, 0, sizeof(*e));
        } else if (rc != GPU3D_ERR_INVAL) {
            rc = MVC3_G3D_ERR_BUSY;
        }
    }
    gpu3d_status_resp(s, MVC3_CMD_GPU3D_SHADER_DESTROY, rc);
}

/* ── Stream validation ─────────────────────────────────────────────── */

/* Everything the backend would otherwise have to trust: opcode, exact length,
 * enum ranges, bo / shader indices, bo kind and usage, and offsets inside the
 * bound object. Index *values* read from an index buffer are not scanned; the
 * backends clamp vertex fetches to the bound buffer themselves. */
typedef struct {
    uint32_t bo, offset, stride;
} g3d_vb_t;

static int g3d_st_bo(gpu3d_bo_t *const *bos, uint32_t nbo, uint32_t idx,
                     gpu3d_bo_t **out) {
    if (idx == GPU3D_NO_BO) { *out = (gpu3d_bo_t *)0; return 1; }
    if (idx >= nbo) return 0;
    *out = bos[idx];
    return 1;
}

static int g3d_validate_stream(const uint32_t *st, uint32_t n,
                               gpu3d_bo_t *const *bos, uint32_t nbo,
                               const uint32_t *sh_stage, uint32_t nsh,
                               int compute) {
    uint32_t i = 0;
    int have_rt = 0;
    int cs_bound = 0;
    uint32_t rt_w = 0, rt_h = 0, depth_w = 0, depth_h = 0;
    g3d_vb_t vb[GPU3D_MAX_VERTEX_SLOTS];
    uint32_t attr_n = 0;
    gpu3d_vertex_attr_t attr[GPU3D_MAX_VERTEX_ATTRS];
    gpu3d_bo_t *ib = (gpu3d_bo_t *)0;
    uint32_t ib_off = 0, ib_bits = 0;

    memset_local(vb, 0, sizeof(vb));
    for (uint32_t k = 0; k < GPU3D_MAX_VERTEX_SLOTS; k++) vb[k].bo = GPU3D_NO_BO;
    memset_local(attr, 0, sizeof(attr));

    while (i < n) {
        uint32_t hdr = st[i], op = GPU3D_CMD_OP(hdr), len = GPU3D_CMD_LEN(hdr);
        const uint32_t *p = &st[i + 1];
        gpu3d_bo_t *b = (gpu3d_bo_t *)0, *b2 = (gpu3d_bo_t *)0;

        if (len == 0 || len > n - i) return 0;

        switch (op) {
        case GPU3D_OP_NOP:
            break;

        case GPU3D_OP_SET_RENDER_TARGETS: {
            gpu3d_bo_t *first = (gpu3d_bo_t *)0;
            if (len != 7 || p[0] > GPU3D_MAX_RENDER_TARGETS) return 0;
            for (uint32_t k = 0; k < p[0]; k++) {
                if (!g3d_st_bo(bos, nbo, p[1 + k], &b) || !b) return 0;
                if (!g3d_is_image(b) || !(b->desc.usage & GPU3D_BO_RENDER_TARGET) ||
                    !g3d_fmt_is_color32(b->desc.format) || !b->kva)
                    return 0;
                if (!first) first = b;
                else if (b->desc.width != first->desc.width ||
                         b->desc.height != first->desc.height) return 0;
            }
            have_rt = first != (gpu3d_bo_t *)0;
            rt_w = first ? first->desc.width : 0;
            rt_h = first ? first->desc.height : 0;
            depth_w = depth_h = 0;
            if (!g3d_st_bo(bos, nbo, p[5], &b)) return 0;
            if (b) {
                if (!g3d_is_image(b) || !(b->desc.usage & GPU3D_BO_DEPTH_STENCIL) ||
                    !g3d_fmt_is_depth(b->desc.format) || !b->kva)
                    return 0;
                depth_w = b->desc.width; depth_h = b->desc.height;
                if (have_rt && (depth_w < rt_w || depth_h < rt_h)) return 0;
            }
            break;
        }
        case GPU3D_OP_SET_VIEWPORT:
            if (len != 7) return 0;
            break;
        case GPU3D_OP_SET_SCISSOR:
            if (len != 5) return 0;
            for (uint32_t k = 0; k < 4; k++) if (p[k] > MVC3_G3D_MAX_COORD) return 0;
            break;
        case GPU3D_OP_SET_BLEND:
            if (len != 9 || p[0] > 1 ||
                p[1] >= GPU3D_BLEND_FACTOR_COUNT || p[2] >= GPU3D_BLEND_FACTOR_COUNT ||
                p[3] >= GPU3D_BLEND_OP_COUNT ||
                p[4] >= GPU3D_BLEND_FACTOR_COUNT || p[5] >= GPU3D_BLEND_FACTOR_COUNT ||
                p[6] >= GPU3D_BLEND_OP_COUNT || p[7] > 0xFu)
                return 0;
            break;
        case GPU3D_OP_SET_DEPTH_STENCIL:
            if (len != 5 || p[0] > 1 || p[1] > 1 || p[2] >= GPU3D_CMP_COUNT || p[3] != 0)
                return 0;
            break;
        case GPU3D_OP_SET_RASTER:
            if (len != 5 || p[0] >= GPU3D_CULL_COUNT || p[1] > 1 || p[2] > 1)
                return 0;
            break;
        case GPU3D_OP_SET_SAMPLER:
            if (len != 6 || p[0] >= GPU3D_MAX_TEXTURE_SLOTS ||
                p[1] >= GPU3D_FILTER_COUNT || p[2] >= GPU3D_FILTER_COUNT ||
                p[3] >= GPU3D_WRAP_COUNT || p[4] >= GPU3D_WRAP_COUNT)
                return 0;
            break;
        case GPU3D_OP_SET_VERTEX_LAYOUT:
            if (len < 2 || p[0] > GPU3D_MAX_VERTEX_ATTRS || len != 2u + 4u * p[0])
                return 0;
            for (uint32_t k = 0; k < p[0]; k++) {
                const uint32_t *a = &p[1 + 4u * k];
                if (a[0] >= GPU3D_MAX_VERTEX_SLOTS || a[1] > 0xFFFFu ||
                    !g3d_fmt_bytes(a[2]) || a[3] >= GPU3D_MAX_VERTEX_ATTRS)
                    return 0;
                attr[k].slot = a[0]; attr[k].offset = a[1];
                attr[k].format = a[2]; attr[k].location = a[3];
            }
            attr_n = p[0];
            break;
        case GPU3D_OP_SET_VERTEX_BUFFER:
            if (len != 5 || p[0] >= GPU3D_MAX_VERTEX_SLOTS ||
                !g3d_st_bo(bos, nbo, p[1], &b) || p[3] > MVC3_G3D_MAX_STRIDE)
                return 0;
            if (b && (g3d_is_image(b) || !(b->desc.usage & GPU3D_BO_VERTEX) ||
                      p[2] > b->size_bytes))
                return 0;
            vb[p[0]].bo = b ? p[1] : GPU3D_NO_BO;
            vb[p[0]].offset = p[2]; vb[p[0]].stride = p[3];
            break;
        case GPU3D_OP_SET_INDEX_BUFFER:
            if (len != 4 || (p[2] != 16 && p[2] != 32) ||
                !g3d_st_bo(bos, nbo, p[0], &b))
                return 0;
            if (b && (g3d_is_image(b) || !(b->desc.usage & GPU3D_BO_INDEX) ||
                      p[1] > b->size_bytes))
                return 0;
            ib = b; ib_off = p[1]; ib_bits = p[2];
            break;
        case GPU3D_OP_SET_CONSTANT_BUFFER:
            if (len != 6 || (p[0] != GPU3D_STAGE_VERTEX && p[0] != GPU3D_STAGE_FRAGMENT &&
                             !(compute && p[0] == GPU3D_STAGE_COMPUTE)) ||
                p[1] >= GPU3D_MAX_CONST_SLOTS || !g3d_st_bo(bos, nbo, p[2], &b))
                return 0;
            if (b && (g3d_is_image(b) || !(b->desc.usage & GPU3D_BO_CONSTANT) ||
                      (uint64_t)p[3] + p[4] > b->size_bytes || !b->kva))
                return 0;
            break;
        case GPU3D_OP_SET_TEXTURE:
            if (len != 4 || (p[0] != GPU3D_STAGE_VERTEX && p[0] != GPU3D_STAGE_FRAGMENT) ||
                p[1] >= GPU3D_MAX_TEXTURE_SLOTS || !g3d_st_bo(bos, nbo, p[2], &b))
                return 0;
            if (b && (!g3d_is_image(b) || !(b->desc.usage & GPU3D_BO_SAMPLED) || !b->kva))
                return 0;
            break;
        case GPU3D_OP_BIND_SHADER:
            if (len != 3 || (p[0] != GPU3D_STAGE_VERTEX && p[0] != GPU3D_STAGE_FRAGMENT &&
                             !(compute && p[0] == GPU3D_STAGE_COMPUTE)))
                return 0;
            if (p[1] != GPU3D_NO_BO && (p[1] >= nsh || sh_stage[p[1]] != p[0]))
                return 0;
            if (p[0] == GPU3D_STAGE_COMPUTE) cs_bound = p[1] != GPU3D_NO_BO;
            break;
        case GPU3D_OP_SET_STORAGE_BUFFER:
            /* slot, bo, offset, size, flags */
            if (!compute || len != 6 || p[0] >= GPU3D_MAX_STORAGE_SLOTS ||
                (p[4] & ~GPU3D_STORAGE_WRITE) || !g3d_st_bo(bos, nbo, p[1], &b))
                return 0;
            if (b && (g3d_is_image(b) || !(b->desc.usage & GPU3D_BO_STORAGE) ||
                      !p[3] || (p[3] & 3u) || (p[2] % GPU3D_STORAGE_ALIGN) ||
                      (uint64_t)p[2] + p[3] > b->size_bytes))
                return 0;
            break;
        case GPU3D_OP_DISPATCH:
            if (!compute || len != 4 || !cs_bound ||
                !p[0] || !p[1] || !p[2] || p[0] > GPU3D_COMPUTE_MAX_GROUPS ||
                p[1] > GPU3D_COMPUTE_MAX_GROUPS || p[2] > GPU3D_COMPUTE_MAX_GROUPS)
                return 0;
            break;
        case GPU3D_OP_CLEAR:
            if (len != 8 || (p[0] & ~(GPU3D_CLEAR_COLOR | GPU3D_CLEAR_DEPTH)) ||
                !have_rt || ((p[0] & GPU3D_CLEAR_DEPTH) && !depth_w))
                return 0;
            break;
        case GPU3D_OP_DRAW:
        case GPU3D_OP_DRAW_INDEXED: {
            int indexed = op == GPU3D_OP_DRAW_INDEXED;
            if (len != (indexed ? 5u : 4u) || !have_rt ||
                (p[0] != GPU3D_TOPO_TRIANGLE_LIST && p[0] != GPU3D_TOPO_TRIANGLE_STRIP) ||
                p[1] > (1u << 24) || p[2] > (1u << 24))
                return 0;
            if (indexed) {
                if (!ib || (uint64_t)ib_off + ((uint64_t)p[2] + p[1]) * (ib_bits / 8u)
                           > ib->size_bytes)
                    return 0;
            } else {
                for (uint32_t k = 0; k < attr_n; k++) {
                    const g3d_vb_t *v = &vb[attr[k].slot];
                    gpu3d_bo_t *vbo;
                    uint64_t end;
                    if (v->bo == GPU3D_NO_BO || !p[1]) continue;
                    vbo = bos[v->bo];
                    end = (uint64_t)v->offset +
                          ((uint64_t)p[2] + p[1] - 1u) * v->stride +
                          attr[k].offset + g3d_fmt_bytes(attr[k].format);
                    if (end > vbo->size_bytes) return 0;
                }
            }
            break;
        }
        case GPU3D_OP_COPY_IMAGE:
            if (len != 9 || !g3d_st_bo(bos, nbo, p[0], &b) || !b ||
                !g3d_st_bo(bos, nbo, p[1], &b2) || !b2)
                return 0;
            if (!g3d_is_image(b) || !g3d_is_image(b2) || !b->kva || !b2->kva ||
                !g3d_fmt_is_color32(b->desc.format) || !g3d_fmt_is_color32(b2->desc.format) ||
                !(b->desc.usage & (GPU3D_BO_RENDER_TARGET | GPU3D_BO_SAMPLED)) ||
                (uint64_t)p[2] + p[6] > b->desc.width ||
                (uint64_t)p[3] + p[7] > b->desc.height ||
                (uint64_t)p[4] + p[6] > b2->desc.width ||
                (uint64_t)p[5] + p[7] > b2->desc.height)
                return 0;
            break;
        case GPU3D_OP_PRESENT: {
            if ((len != 6 && len != 8) ||
                !g3d_st_bo(bos, nbo, p[0], &b) || !b || !g3d_is_image(b) ||
                !(b->desc.usage & (GPU3D_BO_SCANOUT | GPU3D_BO_RENDER_TARGET)) ||
                !p[3] || !p[4] ||
                (uint64_t)p[1] + p[3] > b->desc.width ||
                (uint64_t)p[2] + p[4] > b->desc.height)
                return 0;
            if (len == 8) {
                const framebuffer_t *fb = g_api->gfx_get_framebuffer
                                        ? g_api->gfx_get_framebuffer()
                                        : (const framebuffer_t *)0;
                if (!fb || !fb->width || !fb->height ||
                    (uint64_t)p[5] + p[3] > fb->width ||
                    (uint64_t)p[6] + p[4] > fb->height)
                    return 0;
            }
            break;
        }
        default:
            return 0;
        }
        i += len;
    }
    return 1;
}

/* ── SUBMIT ────────────────────────────────────────────────────────── */

typedef struct {
    uint32_t  dwords;
    uint32_t  bo_count, shader_count, pad;
    gpu3d_bo_t **bos;
    uint64_t   *shaders;
    uint32_t   *stream;
    gpu3d_dirty_t *dirty;
} mvc3_g3d_job_t;

/* Worker thread, after execute() and before the fence signals. */
static void g3d_retire(void *cookie, uint64_t fence, int status) {
    (void)fence; (void)status;
    g_api->kfree(cookie);
}

static void handle_gpu3d_submit(mvc3_session_t *s,
                                const mvc3_gpu3d_submit_req_t *req) {
    mvc3_gpu3d_submit_resp_t resp;
    const sqrm_gpu3d_ops_t *ops = g3d_ops();
    gpu3d_caps_t caps;
    mvc3_g3d_job_t *job = (mvc3_g3d_job_t *)0;
    uint32_t bo_h[MVC3_G3D_MAX_BOS], sh_h[MVC3_G3D_MAX_SHADERS];
    uint32_t sh_stage[MVC3_G3D_MAX_SHADERS];
    uint64_t fence = 0;
    int rc = GPU3D_ERR_NOSYS;

    memset_local(&resp, 0, sizeof(resp));
    g3d_init_resp_hdr(&resp.hdr, MVC3_CMD_GPU3D_SUBMIT, sizeof(resp));
    if (!ops || !ops->execute) goto done;

    rc = g3d_caps(ops, &caps);
    if (rc != GPU3D_OK) goto done;
    rc = GPU3D_ERR_INVAL;
    {
        uint32_t max_dw = caps.max_stream_dwords < MVC3_G3D_MAX_STREAM_DWORDS
                        ? caps.max_stream_dwords : MVC3_G3D_MAX_STREAM_DWORDS;
        if (req->flags || !req->stream_dwords || req->stream_dwords > max_dw ||
            req->bo_count > MVC3_G3D_MAX_BOS || req->shader_count > MVC3_G3D_MAX_SHADERS ||
            !req->stream || (req->bo_count && !req->bo_list) ||
            (req->shader_count && !req->shader_list))
            goto done;
    }

    {
        size_t bytes = sizeof(mvc3_g3d_job_t) +
                       (size_t)req->bo_count * sizeof(gpu3d_bo_t *) +
                       (size_t)req->shader_count * sizeof(uint64_t) +
                       (size_t)req->stream_dwords * 4u +
                       (size_t)req->bo_count * sizeof(gpu3d_dirty_t);
        uint8_t *mem = (uint8_t *)g_api->kmalloc(bytes);
        if (!mem) { rc = GPU3D_ERR_NOMEM; goto done; }
        job = (mvc3_g3d_job_t *)mem;
        job->dwords = req->stream_dwords;
        job->bo_count = req->bo_count;
        job->shader_count = req->shader_count;
        job->bos = (gpu3d_bo_t **)(mem + sizeof(*job));
        job->shaders = (uint64_t *)(job->bos + req->bo_count);
        job->stream = (uint32_t *)(job->shaders + req->shader_count);
        job->dirty = (gpu3d_dirty_t *)(job->stream + req->stream_dwords);
    }

    if (g_api->usercopy_from_user(job->stream, (const void *)(uintptr_t)req->stream,
                                  (size_t)req->stream_dwords * 4u) != 0)
        goto fail;
    if (req->bo_count &&
        g_api->usercopy_from_user(bo_h, (const void *)(uintptr_t)req->bo_list,
                                  (size_t)req->bo_count * 4u) != 0)
        goto fail;
    if (req->shader_count &&
        g_api->usercopy_from_user(sh_h, (const void *)(uintptr_t)req->shader_list,
                                  (size_t)req->shader_count * 4u) != 0)
        goto fail;

    for (uint32_t k = 0; k < req->bo_count; k++) {
        int slot = g3d_bo_slot(s, bo_h[k]);
        if (slot < 0) goto fail;
        job->bos[k] = &s->g3d_bos[slot].bo;
        memset_local(&job->dirty[k], 0, sizeof(job->dirty[k]));
        if (s->g3d_bos[slot].bo.desc.usage & GPU3D_BO_DIRTY_TRACKED) {
            const mvc3_g3d_bo_t *e = &s->g3d_bos[slot];
            job->dirty[k].flags = GPU3D_DIRTY_VALID | (e->dirty_any ? GPU3D_DIRTY_ANY : 0u);
            job->dirty[k].x0 = e->dirty[0]; job->dirty[k].y0 = e->dirty[1];
            job->dirty[k].x1 = e->dirty[2]; job->dirty[k].y1 = e->dirty[3];
        }
    }
    for (uint32_t k = 0; k < req->shader_count; k++) {
        if (!sh_h[k] || sh_h[k] > MVC3_G3D_MAX_SHADERS ||
            !s->g3d_shaders[sh_h[k] - 1u].used)
            goto fail;
        job->shaders[k] = s->g3d_shaders[sh_h[k] - 1u].cookie;
        sh_stage[k] = s->g3d_shaders[sh_h[k] - 1u].stage;
    }

    if (!g3d_validate_stream(job->stream, job->dwords, job->bos, job->bo_count,
                             sh_stage, job->shader_count,
                             (caps.flags & GPU3D_CAPF_COMPUTE) != 0))
        goto fail;

    {
        gpu3d_job_t gj;
        memset_local(&gj, 0, sizeof(gj));
        gj.ctx_id       = (uint32_t)(s - g_sessions) + 1u;
        gj.stream       = job->stream;
        gj.dword_count  = job->dwords;
        gj.bos          = job->bos;
        gj.bo_count     = job->bo_count;
        gj.shaders      = job->shaders;
        gj.shader_count = job->shader_count;
        gj.dirty        = job->dirty;
        rc = g_api->gpu3d_submit(&gj, g3d_retire, job, &fence);
        if (rc != GPU3D_OK) goto fail;
    }

    /* Queued: the retire callback owns job now. Record the fence so destroy
     * knows what to wait for. */
    for (uint32_t k = 0; k < req->bo_count; k++) {
        int slot = g3d_bo_slot(s, bo_h[k]);
        if (slot >= 0) {
            mvc3_g3d_bo_t *e = &s->g3d_bos[slot];
            e->last_fence = fence;
            e->dirty_any = 0;   /* the job carries it now */
            if (e->share && fence > e->share->last_fence)
                e->share->last_fence = fence;
        }
    }
    for (uint32_t k = 0; k < req->shader_count; k++)
        s->g3d_shaders[sh_h[k] - 1u].last_fence = fence;
    resp.fence = fence;
    goto done;

fail:
    if (rc == GPU3D_ERR_NOSYS || rc == GPU3D_OK) rc = GPU3D_ERR_INVAL;
    g_api->kfree(job);
done:
    resp.status = rc;
    session_push_resp(s, &resp, sizeof(resp));
}

/* ── FENCE_WAIT ────────────────────────────────────────────────────── */

static void handle_gpu3d_fence_wait(mvc3_session_t *s,
                                    const mvc3_gpu3d_fence_wait_req_t *req) {
    int rc = GPU3D_ERR_NOSYS;
    if (g3d_ops()) {
        if (req->flags & MVC3_FENCE_POLL)
            rc = g_api->gpu3d_fence_signaled(req->fence) == 1
               ? GPU3D_OK : MVC3_G3D_ERR_TIMEDOUT;
        else
            rc = g_api->gpu3d_fence_wait(req->fence, req->timeout_ms);
    }
    gpu3d_status_resp(s, MVC3_CMD_GPU3D_FENCE_WAIT, rc);
}

/* ── PRESENT (scan-out of an image BO) ─────────────────────────────── */

/* Scan-out of an image BO. Preferred path: the backend's own GPU3D_OP_PRESENT
 * (the GPU puts the surface on screen, no readback). Only when the backend
 * lacks it or reports failure is the BO's CPU memory copied to the
 * framebuffer; that copy is only current for a backend that renders into CPU
 * memory or for a BO created with GPU3D_BO_CPU_MAP. */
/* execute()'s status only reaches the retire callback, never the fence. */
static void g3d_present_retire(void *cookie, uint64_t fence, int status) {
    (void)fence;
    *(volatile int *)cookie = status;
}

static int g3d_present_backend(mvc3_session_t *s, mvc3_g3d_bo_t *e,
                               const mvc3_gpu3d_present_req_t *req) {
    const sqrm_gpu3d_ops_t *ops = g3d_ops();
    gpu3d_bo_t *bos[1];
    uint32_t *stream = s->g3d_present_stream;
    gpu3d_job_t gj;
    uint64_t fence = 0;
    volatile int *exec_status = &s->g3d_present_status;
    *exec_status = GPU3D_ERR_IO;
    int rc;

    if (!ops || !ops->execute) return GPU3D_ERR_NOSYS;
    bos[0] = &e->bo;
    stream[0] = GPU3D_CMD_HDR(GPU3D_OP_PRESENT, 8);
    stream[1] = 0; stream[2] = req->src_x; stream[3] = req->src_y;
    stream[4] = req->w; stream[5] = req->h;
    stream[6] = req->dst_x; stream[7] = req->dst_y;
    memset_local(&gj, 0, sizeof(gj));
    gj.ctx_id = (uint32_t)(s - g_sessions) + 1u;
    gj.stream = stream; gj.dword_count = 8;
    gj.bos = bos; gj.bo_count = 1;
    rc = g_api->gpu3d_submit(&gj, g3d_present_retire, (void *)exec_status, &fence);
    if (rc != GPU3D_OK) return rc;
    e->last_fence = fence;
    /* Both live in the session, so a timed-out wait cannot leave dangling pointers. */
    rc = g_api->gpu3d_fence_wait(fence, MVC3_G3D_FENCE_TIMEOUT_MS);
    if (rc != GPU3D_OK) return rc;
    return *exec_status;
}

static void handle_gpu3d_present(mvc3_session_t *s,
                                 const mvc3_gpu3d_present_req_t *req) {
    const framebuffer_t *fb = g_api->gfx_get_framebuffer
                            ? g_api->gfx_get_framebuffer() : (void *)0;
    int slot = g3d_bo_slot(s, req->handle);
    int rc = GPU3D_ERR_INVAL;

    if (slot >= 0 && fb && fb->addr && req->w && req->h &&
        !session_screen_ready(s)) {
        rc = GPU3D_OK;                       /* target VT hidden: drop frame */
    } else if (slot >= 0 && fb && fb->addr && req->w && req->h) {
        mvc3_g3d_bo_t *e = &s->g3d_bos[slot];
        const gpu3d_bo_t *bo = &e->bo;
        uint64_t sx = req->src_x, sy = req->src_y, w = req->w, h = req->h;
        if (g3d_is_image(bo) &&
            (bo->desc.format == GPU3D_FMT_B8G8R8A8_UNORM ||
             bo->desc.format == GPU3D_FMT_B8G8R8X8_UNORM) &&
            sx + w <= bo->desc.width && sy + h <= bo->desc.height &&
            (uint64_t)req->dst_x + w <= fb->width &&
            (uint64_t)req->dst_y + h <= fb->height) {
            rc = g3d_wait_fence(e->last_fence);   /* never scan out half-rendered */
            if (rc == GPU3D_OK && g3d_present_backend(s, e, req) == GPU3D_OK)
                goto out;
            if (rc == GPU3D_OK && bo->kva &&
                (bo->desc.usage & GPU3D_BO_CPU_MAP)) {
                const uint8_t *src = (const uint8_t *)bo->kva +
                                     sy * bo->pitch_bytes + sx * 4u;
                uint32_t caps = g_api->gfx_get_caps ? g_api->gfx_get_caps() : 0u;
                int brc = -1;
                if ((caps & SQRM_GPU_CAP_BLIT_BUF) && g_api->gfx_blit_buffer)
                    brc = g_api->gfx_blit_buffer(req->dst_x, req->dst_y,
                                                 (uint32_t)w, (uint32_t)h,
                                                 src, bo->pitch_bytes);
                if (brc != 0)
                    sw_blit_buf(fb, (uint64_t)(uintptr_t)src, 0, 0,
                                req->dst_x, req->dst_y, (uint32_t)w, (uint32_t)h,
                                bo->pitch_bytes);
                if (g_api->gfx_flush)
                    g_api->gfx_flush(req->dst_x, req->dst_y, (uint32_t)w, (uint32_t)h);
                rc = MVC3_G3D_PRESENT_CPU_COPY;
            } else if (rc == GPU3D_OK) {
                rc = GPU3D_ERR_NOSYS;
            }
        }
    }
out:
    gpu3d_status_resp(s, MVC3_CMD_GPU3D_PRESENT, rc);
}

/* Teardown waits: after one timeout the queue is stuck, so only poll from then
 * on. Otherwise every object costs another 10 s and exit seems to hang. */
static int g3d_release_wait(uint64_t fence, int *stuck) {
    if (*stuck && fence && g_api->gpu3d_fence_signaled &&
        g_api->gpu3d_fence_signaled(fence) != 1)
        return GPU3D_ERR_IO;
    int rc = g3d_wait_fence(fence);
    if (rc != GPU3D_OK) *stuck = 1;
    return rc;
}

/* Session teardown: let in-flight jobs retire, then free what can be freed. */
static void g3d_session_release(mvc3_session_t *s) {
    const sqrm_gpu3d_ops_t *ops = g3d_ops();
    int stuck = 0;
    for (uint32_t i = 0; i < MVC3_G3D_MAX_BOS; i++) {
        mvc3_g3d_bo_t *e = &s->g3d_bos[i];
        if (e->state == G3D_BO_FREE) continue;
        if (g3d_release_wait(e->last_fence, &stuck) != GPU3D_OK) continue;
        if (e->share) {
            if (g3d_share_unref(e->share, ops) == GPU3D_OK)
                memset_local(e, 0, sizeof(*e));
            continue;
        }
        /* A CPU-mapped BO may still be mapped in the process: leave it
         * allocated rather than free memory userland can touch. */
        if (!e->user_va && ops && ops->bo_destroy) ops->bo_destroy(&e->bo);
    }
    for (uint32_t i = 0; i < MVC3_G3D_MAX_SHADERS; i++) {
        mvc3_g3d_shader_t *e = &s->g3d_shaders[i];
        if (!e->used) continue;
        if (g3d_release_wait(e->last_fence, &stuck) == GPU3D_OK && ops && ops->shader_destroy)
            ops->shader_destroy(e->cookie);
    }
}

static void handle_cursor_set(mvc3_session_t *s, const mvc3_cursor_set_t *pkt, uint32_t bytes) {
    if (!session_screen_ready(s)) return;
    if (!pkt->w || !pkt->h || pkt->w > 64u || pkt->h > 64u ||
        bytes - sizeof(*pkt) < (size_t)pkt->w * pkt->h * 4u) return;
    if (g_api->gfx_cursor_set)
        g_api->gfx_cursor_set(pkt->w, pkt->h, pkt->hot_x, pkt->hot_y,
                              (const uint32_t *)(pkt + 1));
}
static void handle_cursor_move(mvc3_session_t *s, const mvc3_cursor_move_t *pkt) {
    if (!session_screen_ready(s)) return;
    if (g_api->gfx_cursor_move) g_api->gfx_cursor_move(pkt->x, pkt->y);
}
static void handle_cursor_show(mvc3_session_t *s, const mvc3_cursor_show_t *pkt) {
    if (pkt->visible && !session_screen_ready(s)) return;   /* hiding is always allowed */
    if (g_api->gfx_cursor_show) g_api->gfx_cursor_show((int)pkt->visible);
}

/* ── Packet processor ──────────────────────────────────────────────── */

static uint32_t process_packet(mvc3_session_t *s) {
    if (s->pkt_len < sizeof(mvc3_hdr_t)) return 0;
    const mvc3_hdr_t *hdr = (const mvc3_hdr_t *)s->pkt_buf;
    if (hdr->magic != MVC3_MAGIC)             return 1;
    if (hdr->size_bytes < sizeof(mvc3_hdr_t)) return 1;
    if (s->pkt_len < hdr->size_bytes)         return 0;

    uint32_t consumed = hdr->size_bytes;
    switch ((mvc3_cmd_t)hdr->cmd) {
    case MVC3_CMD_GET_INFO:   handle_get_info(s); break;
    case MVC3_CMD_GET_AVAILABLE_RESOLUTIONS:
        if (consumed >= sizeof(mvc3_get_available_resolutions_req_t))
            handle_get_available_resolutions(s,
                (const mvc3_get_available_resolutions_req_t *)s->pkt_buf);
        break;
    case MVC3_CMD_SET_RESOLUTION:
        if (consumed >= sizeof(mvc3_set_resolution_req_t))
            handle_set_resolution(s,
                (const mvc3_set_resolution_req_t *)s->pkt_buf);
        break;
    case MVC3_CMD_SET_TARGET_TTY:
        if (consumed >= sizeof(mvc3_set_target_tty_req_t))
            handle_target_tty(s, MVC3_CMD_SET_TARGET_TTY,
                ((const mvc3_set_target_tty_req_t *)s->pkt_buf)->vt, 0);
        break;
    case MVC3_CMD_RELEASE_TARGET_TTY:
        handle_target_tty(s, MVC3_CMD_RELEASE_TARGET_TTY, 0, 1);
        break;
    case MVC3_CMD_MAP_RING:
        if (consumed >= sizeof(mvc3_map_ring_req_t))
            handle_map_ring(s, (const mvc3_map_ring_req_t *)s->pkt_buf);
        break;
    case MVC3_CMD_SUBMIT:
        if (consumed >= sizeof(mvc3_submit_t))
            handle_submit(s, (const mvc3_submit_t *)s->pkt_buf);
        break;
    case MVC3_CMD_ENQUEUE:
        if (consumed >= sizeof(mvc3_enqueue_t))
            handle_enqueue(s, (const mvc3_enqueue_t *)s->pkt_buf);
        break;
    case MVC3_CMD_FLUSH:
        if (consumed >= sizeof(mvc3_flush_t))
            handle_flush(s, (const mvc3_flush_t *)s->pkt_buf);
        break;
    case MVC3_CMD_ALLOC_BUF:
        if (consumed >= sizeof(mvc3_alloc_buf_req_t))
            handle_alloc_buf(s, (const mvc3_alloc_buf_req_t *)s->pkt_buf);
        break;
    case MVC3_CMD_ALLOC_SURFACE:
        if (consumed >= sizeof(mvc3_alloc_surface_req_t))
            handle_alloc_surface(s, (const mvc3_alloc_surface_req_t *)s->pkt_buf);
        break;
    case MVC3_CMD_MAP_BUF:
        if (consumed >= sizeof(mvc3_map_buf_req_t))
            handle_map_buf(s, (const mvc3_map_buf_req_t *)s->pkt_buf);
        break;
    case MVC3_CMD_GPU3D_SELFTEST:
        handle_gpu3d_selftest(s);
        break;
    case MVC3_CMD_GPU3D_SHADER_VALIDATE:
        if (consumed >= sizeof(mvc3_gpu3d_shader_validate_req_t))
            handle_gpu3d_shader_validate(s, s->pkt_buf, consumed);
        break;
    case MVC3_CMD_GPU3D_GET_CAPS:
        handle_gpu3d_get_caps(s);
        break;
    case MVC3_CMD_GPU3D_BO_CREATE:
        if (consumed >= sizeof(mvc3_gpu3d_bo_create_req_t))
            handle_gpu3d_bo_create(s, (const mvc3_gpu3d_bo_create_req_t *)s->pkt_buf);
        break;
    case MVC3_CMD_GPU3D_BO_MAP:
        if (consumed >= sizeof(mvc3_gpu3d_handle_req_t))
            handle_gpu3d_bo_map(s, (const mvc3_gpu3d_handle_req_t *)s->pkt_buf);
        break;
    case MVC3_CMD_GPU3D_BO_DESTROY:
        if (consumed >= sizeof(mvc3_gpu3d_handle_req_t))
            handle_gpu3d_bo_destroy(s, (const mvc3_gpu3d_handle_req_t *)s->pkt_buf);
        break;
    case MVC3_CMD_GPU3D_SHADER_CREATE:
        if (consumed >= sizeof(mvc3_gpu3d_shader_create_req_t))
            handle_gpu3d_shader_create(s, (const mvc3_gpu3d_shader_create_req_t *)s->pkt_buf);
        break;
    case MVC3_CMD_GPU3D_SHADER_DESTROY:
        if (consumed >= sizeof(mvc3_gpu3d_handle_req_t))
            handle_gpu3d_shader_destroy(s, (const mvc3_gpu3d_handle_req_t *)s->pkt_buf);
        break;
    case MVC3_CMD_GPU3D_SUBMIT:
        if (consumed >= sizeof(mvc3_gpu3d_submit_req_t))
            handle_gpu3d_submit(s, (const mvc3_gpu3d_submit_req_t *)s->pkt_buf);
        break;
    case MVC3_CMD_GPU3D_FENCE_WAIT:
        if (consumed >= sizeof(mvc3_gpu3d_fence_wait_req_t))
            handle_gpu3d_fence_wait(s, (const mvc3_gpu3d_fence_wait_req_t *)s->pkt_buf);
        break;
    case MVC3_CMD_GPU3D_BO_DIRTY:
        if (consumed >= sizeof(mvc3_gpu3d_bo_dirty_req_t))
            handle_gpu3d_bo_dirty(s, (const mvc3_gpu3d_bo_dirty_req_t *)s->pkt_buf);
        break;
    case MVC3_CMD_GPU3D_BO_EXPORT:
        if (consumed >= sizeof(mvc3_gpu3d_bo_export_req_t))
            handle_gpu3d_bo_export(s, (const mvc3_gpu3d_bo_export_req_t *)s->pkt_buf);
        break;
    case MVC3_CMD_GPU3D_BO_IMPORT:
        if (consumed >= sizeof(mvc3_gpu3d_bo_import_req_t))
            handle_gpu3d_bo_import(s, (const mvc3_gpu3d_bo_import_req_t *)s->pkt_buf);
        break;
    case MVC3_CMD_GPU3D_PRESENT:
        if (consumed >= sizeof(mvc3_gpu3d_present_req_t))
            handle_gpu3d_present(s, (const mvc3_gpu3d_present_req_t *)s->pkt_buf);
        break;
    case MVC3_CMD_GPU3D_RENDER_DEMO:
        if (consumed >= sizeof(mvc3_gpu3d_render_demo_req_t))
            handle_gpu3d_render_demo(s,
                (const mvc3_gpu3d_render_demo_req_t *)s->pkt_buf);
        break;
    case MVC3_CMD_CURSOR_SET:
        if (consumed >= sizeof(mvc3_cursor_set_t))
            handle_cursor_set(s, (const mvc3_cursor_set_t *)s->pkt_buf, consumed);
        break;
    case MVC3_CMD_CURSOR_MOVE:
        if (consumed >= sizeof(mvc3_cursor_move_t))
            handle_cursor_move(s, (const mvc3_cursor_move_t *)s->pkt_buf);
        break;
    case MVC3_CMD_CURSOR_SHOW:
        if (consumed >= sizeof(mvc3_cursor_show_t))
            handle_cursor_show(s, (const mvc3_cursor_show_t *)s->pkt_buf);
        break;
    default: break;
    }
    return consumed;
}

/* ── DevFS callbacks ───────────────────────────────────────────────── */

static void *mvi0_open(void *ctx, int flags) {
    (void)ctx; (void)flags;
    mvc3_session_t *s = session_alloc();
    if (!s) { log("mvi0: open failed — no free sessions"); return (void *)0; }
    log("mvi0: opened");
    return (void *)s;
}

static int mvi0_close(void *ctx) {
    mvc3_session_t *s = (mvc3_session_t *)ctx;
    if (s) session_free(s);
    log("mvi0: closed");
    return 0;
}

static ssize_t mvi0_read(void *ctx, void *buf, size_t count) {
    mvc3_session_t *s = (mvc3_session_t *)ctx;
    if (!s || s->resp_len == 0) return 0;
    uint32_t avail = s->resp_len - s->resp_off;
    if ((uint32_t)count < avail) avail = (uint32_t)count;
    memcpy_local(buf, s->resp_buf + s->resp_off, avail);
    s->resp_off += avail;
    if (s->resp_off >= s->resp_len) { s->resp_len = 0; s->resp_off = 0; }
    return (ssize_t)avail;
}

static ssize_t mvi0_write(void *ctx, const void *buf, size_t count) {
    mvc3_session_t *s = (mvc3_session_t *)ctx;
    if (!s || !buf || count == 0) return 0;

    const uint8_t *src  = (const uint8_t *)buf;
    size_t         left = count;

    while (left > 0) {
        uint32_t space = sizeof(s->pkt_buf) - s->pkt_len;
        if (space == 0) { s->pkt_len = 0; space = sizeof(s->pkt_buf); }
        uint32_t copy = (uint32_t)(left < space ? left : space);
        memcpy_local(s->pkt_buf + s->pkt_len, src, copy);
        s->pkt_len += copy; src += copy; left -= copy;

        while (s->pkt_len >= sizeof(mvc3_hdr_t)) {
            uint32_t consumed = process_packet(s);
            if (consumed == 0) break;
            uint32_t remaining = s->pkt_len - consumed;
            if (remaining > 0)
                memmove_local(s->pkt_buf, s->pkt_buf + consumed, remaining);
            s->pkt_len = remaining;
        }
    }
    return (ssize_t)count;
}

/*
 * mvi0_mmap — DevFS mmap hook
 *
 * MVC3_OFF_RING                 → map the command ring
 * MVC3_OFF_FB                   → map the live framebuffer (MMIO)
 * MVC3_OFF_BUF_BASE + kva       → map an off-screen buffer by its KVA
 */
static void *mvi0_mmap(void *ctx, void *hint, size_t length,
                       int prot, int flags, uint64_t offset) {
    (void)hint; (void)flags;
    mvc3_session_t *s = (mvc3_session_t *)ctx;
    if (!s || !g_api->devfs_mmap_region) return (void *)-1;

    if (offset == MVC3_OFF_FB) {
        const framebuffer_t *fb = g_api->gfx_get_framebuffer
                                ? g_api->gfx_get_framebuffer() : (void *)0;
        if (!fb || !fb->phys_addr || !fb->size_bytes ||
            length == 0 || length > fb->size_bytes) return (void *)-1;
        return g_api->devfs_mmap_region(fb->phys_addr, length, prot, 1);
    }

    if (offset == MVC3_OFF_RING) {
        if (!s->ring || s->ring_bytes == 0 || length == 0 ||
            length > s->ring_bytes) return (void *)-1;
        if (s->ring_user_va) return (void *)(uintptr_t)s->ring_user_va;
        void *uva = g_api->devfs_mmap_region(
            (uint64_t)(uintptr_t)s->ring, length, prot, 0);
        if (uva != (void *)-1) s->ring_user_va = (uint64_t)(uintptr_t)uva;
        return uva;
    }

    if (offset >= MVC3_OFF_BUF_BASE) {
        /*
         * Recover the 64-bit KVA: offset = MVC3_OFF_BUF_BASE + kva
         * This works because MVC3_OFF_BUF_BASE (128 GiB) is safely above
         * any 32-bit address and well below kernel heap VAs (~0xFFFF8...).
         */
        void *kva = (void *)(uintptr_t)(offset - MVC3_OFF_BUF_BASE);
        for (uint64_t i = 0; i < s->n_mappings; i++) {
            if (s->mappings[i].kva == kva) {
                if (length == 0 || length > s->mappings[i].size)
                    return (void *)-1;
                if (s->mappings[i].user_va)
                    return (void *)(uintptr_t)s->mappings[i].user_va;
                void *uva = g_api->devfs_mmap_region(
                    (uint64_t)(uintptr_t)kva, length, prot, 0);
                if (uva != (void *)-1)
                    s->mappings[i].user_va = (uint64_t)(uintptr_t)uva;
                return uva;
            }
        }
        return (void *)-1;
    }

    return (void *)-1;
}

/* ── DevFS ops ─────────────────────────────────────────────────────── */

static devfs_device_ops_t g_ops_mvi0 = {
    .name        = "mvi0",
    .open        = mvi0_open,
    .read        = mvi0_read,
    .write       = mvi0_write,
    .close       = mvi0_close,
    .mmap        = mvi0_mmap,
    .can_replace = (void *)0,
};

/* ── Self-test ─────────────────────────────────────────────────────── */

#define MVC3_SELFTEST_W 64u
#define MVC3_SELFTEST_H 64u

static void mvc3_selftest_blit(void) {
    const framebuffer_t *fb = g_api->gfx_get_framebuffer
                            ? g_api->gfx_get_framebuffer() : (void *)0;
    if (!fb || !fb->addr) {
        log("selftest: no framebuffer, skipping");
        return;
    }

    uint32_t caps = g_api->gfx_get_caps ? g_api->gfx_get_caps() : 0u;

    /* ── Red buffer ── */
    uint64_t  src_pitch_red = (uint64_t)MVC3_SELFTEST_W * 4u;
    uint64_t  src_size_red  = src_pitch_red * MVC3_SELFTEST_H;
    uint32_t *src_buf_red   = (uint32_t *)g_api->kmalloc(src_size_red);
    if (!src_buf_red) {
        log("selftest: kmalloc failed for red buffer, skipping");
        return;
    }
    for (uint64_t i = 0; i < (src_size_red / 4u); i++)
        src_buf_red[i] = 0xFFFF0000;

    log2_kv("selftest caps", (uint64_t)caps);
    g_api->com_write_string(MVC3_COM2_PORT, "\n");
    log2_kv("selftest SQRM_GPU_CAP_BLIT_BUF set",
            (uint64_t)!!(caps & SQRM_GPU_CAP_BLIT_BUF));
    g_api->com_write_string(MVC3_COM2_PORT, "\n");
    log2_kv("selftest g_api->gfx_blit_buffer",
            (uint64_t)(uintptr_t)g_api->gfx_blit_buffer);
    g_api->com_write_string(MVC3_COM2_PORT, "\n");
    log2_kv("selftest fb->addr", (uint64_t)(uintptr_t)fb->addr);
    g_api->com_write_string(MVC3_COM2_PORT, "\n");
    log2_kv("selftest fb->width",  (uint64_t)fb->width);
    g_api->com_write_string(MVC3_COM2_PORT, "\n");
    log2_kv("selftest fb->height", (uint64_t)fb->height);
    g_api->com_write_string(MVC3_COM2_PORT, "\n");
    log2_kv("selftest src_buf_red", (uint64_t)(uintptr_t)src_buf_red);
    g_api->com_write_string(MVC3_COM2_PORT, "\n");

    if ((caps & SQRM_GPU_CAP_BLIT_BUF) && g_api->gfx_blit_buffer) {
        log2("selftest red: taking HW path");
        g_api->gfx_blit_buffer(0, 0, MVC3_SELFTEST_W, MVC3_SELFTEST_H,
                               src_buf_red, (uint32_t)src_pitch_red);
        log2("selftest red: HW path done");
    } else {
        log2("selftest red: taking SW path");
        log2_kv("  reason: cap_set",
                (uint64_t)!!(caps & SQRM_GPU_CAP_BLIT_BUF));
        g_api->com_write_string(MVC3_COM2_PORT, "\n");
        log2_kv("  reason: fn_ptr",
                (uint64_t)(uintptr_t)g_api->gfx_blit_buffer);
        g_api->com_write_string(MVC3_COM2_PORT, "\n");
        sw_blit_buf(fb, (uint64_t)(uintptr_t)src_buf_red,
                    0, 0, 0, 0,
                    MVC3_SELFTEST_W, MVC3_SELFTEST_H,
                    (uint32_t)src_pitch_red);
        log2("selftest red: SW path done");
    }

    g_api->kfree(src_buf_red);
    log("selftest: blitted red square at (0,0)");

    /* ── Green buffer ── */
    uint64_t  src_pitch = (uint64_t)MVC3_SELFTEST_W * 4u;
    uint64_t  src_size  = src_pitch * MVC3_SELFTEST_H;
    uint32_t *src_buf   = (uint32_t *)g_api->kmalloc(src_size);
    if (!src_buf) {
        log("selftest: kmalloc failed for green buffer, skipping");
        return;
    }
    for (uint64_t i = 0; i < (src_size / 4u); i++)
        src_buf[i] = 0xFF00FF00;

    log2_kv("selftest green src_buf", (uint64_t)(uintptr_t)src_buf);
    g_api->com_write_string(MVC3_COM2_PORT, "\n");

    if ((caps & SQRM_GPU_CAP_BLIT_BUF) && g_api->gfx_blit_buffer) {
        log2("selftest green: taking HW path");
        g_api->gfx_blit_buffer(100, 100, MVC3_SELFTEST_W, MVC3_SELFTEST_H,
                               src_buf, (uint32_t)src_pitch);
        log2("selftest green: HW path done");
    } else {
        log2("selftest green: taking SW path");
        sw_blit_buf(fb, (uint64_t)(uintptr_t)src_buf,
                    0, 0, 100, 100,
                    MVC3_SELFTEST_W, MVC3_SELFTEST_H,
                    (uint32_t)src_pitch);
        log2("selftest green: SW path done");
    }

    /* ── Flush ── */
    if (g_api->gfx_flush)
        g_api->gfx_flush(0, 0, fb->width, fb->height);

    g_api->kfree(src_buf);
    log("selftest: blitted green square at (100,100)");
    log("selftest: blit self-test complete");
}

/* ── Module init ───────────────────────────────────────────────────── */

int sqrm_module_init(const sqrm_kernel_api_t *api) {
    if (!api || !api->devfs_register_path) return -1;
    g_api = api;
    memset_local(g_sessions, 0, sizeof(g_sessions));
    memset_local(g_g3d_shares, 0, sizeof(g_g3d_shares));
    g_g3d_next_share_id = 1u;

    devfs_owner_t owner = { DEVFS_OWNER_KERNEL, "mvc3" };
    api->devfs_register_path("mvc/mvi0", &g_ops_mvi0, (void *)0);

    log2_kv("sizeof ring_slot", sizeof(mvc3_ring_slot_t));
    log2_kv("sizeof enqueue",   sizeof(mvc3_enqueue_t));

    log("$/dev/mvc/mvi0 registered");
    log("ring  : " MVC3_DEFAULT_RING_BYTES_STR " byte default (zero-copy when mmap available)");
    log("fb    : mappable via MVC3_OFF_FB offset");
    log("bufs  : mappable via MVC3_OFF_BUF_BASE + kva offset");

    mvc3_selftest_blit();

    return 0;
}