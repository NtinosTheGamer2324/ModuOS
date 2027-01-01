#pragma once
/*
 * gfx2d.h — ModuOS low-level graphics wrapper (MVC3 backend)
 *
 * Public API is identical to the old videoctl-based gfx2d.h so that
 * existing callers need zero changes.  The implementation now targets
 * $/dev/mvc/mvi0 and speaks the MVC3 wire protocol (mvc3.h).
 *
 * Handle widths
 * ─────────────
 * All buffer handles are now uint64_t end-to-end so they can carry a full
 * 64-bit user VA without truncation.  The ModuOS user heap can live above
 * 4 GiB; a 32-bit field would silently corrupt addresses in that range and
 * cause usercopy_from_user to read garbage, producing silent blit failures.
 *
 * Render targets
 * ──────────────
 * Drawing calls (fill_rect / blit_rect / blit_buf) render into the current
 * target, which is the screen until gfx2d_set_target() selects a surface made
 * with gfx2d_alloc_surface().  The switch is queued in-band with the draw
 * commands, so ordering is preserved.  gfx2d_flush() always presents the
 * screen, whatever the current target is.  Existing callers never select a
 * target and therefore keep drawing to the screen exactly as before.
 *
 * Copyright © 2027 New Technologies Software — GPL v2.0
 */

#include <stdint.h>
#include <stddef.h>
#include "gpu3d.h"

/* ── Info struct (returned by gfx2d_get_info) ──────────────────────── */

typedef struct {
    uint32_t width;
    uint32_t height;
    uint32_t pitch;
    uint32_t bpp;
    uint32_t fmt;
    uint32_t caps;
    char     driver[32];
} gfx2d_info_t;

/* ── Per-buffer tracking ────────────────────────────────────────────── */

/*
 * Each entry records one off-screen buffer allocated via gfx2d_alloc_buf.
 *
 * kva        — the 64-bit kernel virtual address returned by ALLOC_BUF.
 *              Passed back to MAP_BUF so the kernel can locate the allocation
 *              in its session mapping table.
 * user_va    — the userspace virtual address after MAP_BUF.  This is what
 *              BLIT_BUF slots carry: the kernel reads from this VA via
 *              usercopy during the write() syscall.  On kernels without
 *              devfs_mmap_region it falls back to a malloc'd pointer whose
 *              pages are equally readable by the kernel during write().
 * size_bytes — original allocation size; returned by gfx2d_map_buf so
 *              callers know how many bytes they may write.
 * pitch      — bytes per row as suggested by the kernel (or a default).
 * fmt        — format tag echoed back by MAP_BUF.
 * kva_mapped — 1 if user_va came from a kernel mmap (do NOT free it),
 *              0 if it came from a local malloc (free it in gfx2d_close).
 * is_surface — 1 for gfx2d_alloc_surface buffers (valid render targets);
 *              width/height are only meaningful for those.
 */
typedef struct {
    uint64_t kva;
    void    *user_va;
    uint32_t size_bytes;
    uint32_t pitch;
    uint32_t fmt;
    int      kva_mapped;  /* 1 = kernel-owned mapping, 0 = local malloc */
    int      is_surface;
    uint32_t width;
    uint32_t height;
} gfx2d_buf_t;

/* Handle value that selects the screen as render target. */
#define GFX2D_TARGET_SCREEN 0ULL

#define GFX2D_MAX_BUFS 64

/* ── Device handle ─────────────────────────────────────────────────── */

typedef struct {
    int fd;   /* file descriptor for $/dev/mvc/mvi0 */

    /* -------------------------------------------------------------------
     * Zero-copy ring path (MVC3_CMD_MAP_RING)
     *
     * The kernel allocates the ring and maps it into this process's VA.
     * Draw commands are written directly into ring slots — no syscall
     * until gfx2d_flush() sends a single MVC3_CMD_SUBMIT packet.
     * ------------------------------------------------------------------ */
    int      use_mapped_cmdbuf;   /* 1 if ring path is active            */
    void    *mapped_cmdbuf;       /* base of the kernel-owned ring        */
    uint32_t mapped_cmdbuf_size;  /* total ring size in bytes             */
    uint32_t mapped_cmdbuf_used;  /* bytes written this frame             */
    uint32_t mapped_cmd_count;    /* slots written this frame             */

    /* -------------------------------------------------------------------
     * Copy-batch fallback path
     *
     * MVC3_CMD_ENQUEUE packets are memcpy'd into a malloc'd buffer and
     * submitted in one write() call at flush time.
     * ------------------------------------------------------------------ */
    void    *cmdbuf;        /* malloc'd accumulation buffer (or NULL)    */
    uint32_t cmdbuf_size;   /* allocated size in bytes                   */
    uint32_t cmdbuf_used;   /* bytes written this frame                  */
    uint32_t cmd_count;     /* commands written this frame               */

    /* -------------------------------------------------------------------
     * Off-screen buffer table
     *
     * Populated by gfx2d_alloc_buf.  Stores kva + user_va so that
     * gfx2d_map_buf can return accurate size/pitch/fmt metadata and
     * gfx2d_close can free any locally-malloc'd fallback buffers.
     * ------------------------------------------------------------------ */
    gfx2d_buf_t bufs[GFX2D_MAX_BUFS];
    uint32_t    n_bufs;

    /* Render target selected by the last gfx2d_set_target(); mirrors the
     * kernel session state once the queued SET_TARGET has been submitted. */
    uint64_t    target;
} gfx2d_t;

/* ── Public API ────────────────────────────────────────────────────── */

/* Open $/dev/mvc/mvi0.  Tries the zero-copy ring path first;
 * falls back to copy-batch if MAP_RING fails. */
int  gfx2d_open(gfx2d_t *g);

/* Select the TTY this connection draws on. While bound, that VT is held in
 * graphics mode (its text output stops) and gfx2d output is shown only while
 * it is the active VT.
 *   vt > 0  bind that VT (1-based)
 *   vt == 0 bind the currently active VT
 *   vt < 0  release the binding and hand the VT back to its TTY
 * Without an explicit call, the active VT is bound automatically on the first
 * screen operation (draw, flush, present, cursor), so clients that only query
 * info or change resolution never take the TTY away. gfx2d_close() releases. */
int  gfx2d_set_tty(gfx2d_t *g, int vt);

/* Flush any pending work and close the device. */
int  gfx2d_close(gfx2d_t *g);

/* Query framebuffer geometry, format, and GPU capability flags. */
int  gfx2d_get_info(gfx2d_t *g, gfx2d_info_t *out);

/* Fill a solid rectangle with an ARGB8888 colour. */
int  gfx2d_fill_rect(gfx2d_t *g, uint32_t x, uint32_t y,
                     uint32_t w, uint32_t h, uint32_t argb);

/* Screen-to-screen pixel copy. */
int  gfx2d_blit_rect(gfx2d_t *g,
                     uint32_t src_x, uint32_t src_y,
                     uint32_t dst_x, uint32_t dst_y,
                     uint32_t w, uint32_t h);

/* Blit from an off-screen buffer (allocated with gfx2d_alloc_buf).
 * handle is the full 64-bit user VA returned by gfx2d_alloc_buf. */
int  gfx2d_blit_buf(gfx2d_t *g, uint64_t handle,
                    uint32_t src_x, uint32_t src_y,
                    uint32_t dst_x, uint32_t dst_y,
                    uint32_t w,     uint32_t h,
                    uint32_t src_pitch, uint32_t src_fmt);

/* Allocate an off-screen pixel buffer.
 *
 * Sends MVC3_CMD_ALLOC_BUF to get a kernel-allocated, page-aligned buffer,
 * then sends MVC3_CMD_MAP_BUF to map it into the calling process's VA.
 * Falls back to a local malloc if the kernel mmap is unavailable (old
 * kernels / copy-batch mode) — the kernel can still read those pages via
 * usercopy during write(), so BLIT_BUF works on both paths.
 *
 * out_handle receives the full 64-bit user VA of the mapped buffer.
 *            Pass it back unchanged to gfx2d_blit_buf / gfx2d_map_buf.
 * out_pitch  receives the kernel-suggested row stride in bytes.
 */
int  gfx2d_alloc_buf(gfx2d_t *g, uint32_t size_bytes, uint32_t fmt,
                     uint64_t *out_handle, uint32_t *out_pitch);

/* Map an allocated buffer into userspace (lookup by handle).
 *
 * handle is the 64-bit user VA returned by gfx2d_alloc_buf.
 * Returns the user VA, size, pitch, and format stored in the buffer table.
 * The VA is already mapped — this call does NOT issue another MAP_BUF to
 * the kernel; it just exposes what gfx2d_alloc_buf recorded.
 */
int  gfx2d_map_buf(gfx2d_t *g, uint64_t handle,
                   void **out_addr, uint32_t *out_size,
                   uint32_t *out_pitch, uint32_t *out_fmt);

/* Allocate a backbuffer: a kernel-owned, zero-initialised ARGB8888 surface of
 * width x height pixels, mapped into this process.
 *
 * It can be drawn into by the CPU through the mapped pointer
 * (gfx2d_map_buf), rendered into with the GPU-less 2D calls after
 * gfx2d_set_target(), and used as the source of gfx2d_blit_buf /
 * gfx2d_present_surface.  out_pitch is always width * 4.
 *
 * Requires the kernel mapping path: unlike gfx2d_alloc_buf there is no
 * malloc fallback, because the kernel must be able to write into the surface.
 * Returns -ENOSYS when the mapping is unavailable.  Surfaces live until
 * gfx2d_close(); there is no free call yet. */
int  gfx2d_alloc_surface(gfx2d_t *g, uint32_t width, uint32_t height,
                         uint64_t *out_handle, uint32_t *out_pitch);

/* Select the render target for subsequent draw calls.
 * handle is GFX2D_TARGET_SCREEN or a handle from gfx2d_alloc_surface. */
int  gfx2d_set_target(gfx2d_t *g, uint64_t handle);

/* Currently selected render target (GFX2D_TARGET_SCREEN by default). */
uint64_t gfx2d_get_target(const gfx2d_t *g);

/* Copy a region of a surface to the same position on the screen and present
 * it.  Pass w == 0 or h == 0 for the whole surface.  The previously selected
 * render target is restored afterwards, so a draw loop can keep rendering
 * into the backbuffer without re-selecting it. */
int  gfx2d_present_surface(gfx2d_t *g, uint64_t handle,
                           uint32_t x, uint32_t y, uint32_t w, uint32_t h);

/* Submit all pending draw commands and present a screen region.
 * Pass (0,0,0,0) to present the entire screen.  Always presents the screen,
 * independent of the current render target. */
int  gfx2d_flush(gfx2d_t *g, uint32_t x, uint32_t y,
                 uint32_t w, uint32_t h);

/* Upload a hardware cursor bitmap (ARGB8888). */
int  gfx2d_cursor_set(gfx2d_t *g, uint32_t w, uint32_t h,
                      int32_t hot_x, int32_t hot_y,
                      const uint32_t *argb_pixels);

/* Move the hardware cursor to (x, y). */
int  gfx2d_cursor_move(gfx2d_t *g, int32_t x, int32_t y);

/* Show (visible=1) or hide (visible=0) the hardware cursor. */
int  gfx2d_cursor_show(gfx2d_t *g, int visible);

/* ── Diagnostics ───────────────────────────────────────────────────── */

/* Result of the kernel's gpu3d queue/worker self-test.  ran_mask / fail_mask
 * use the GPU3D_ST_* bits from gpu3d.h; status is 0 when the test ran and a
 * negative GPU3D_ERR_* (-38 = no 3D backend) when it could not. */
typedef struct {
    int32_t  status;
    uint32_t ran_mask;
    uint32_t fail_mask;
    uint32_t jobs_submitted;
    uint64_t last_fence;
    uint64_t errors_total;
} gfx2d_gpu3d_selftest_t;

/* Blocks until the self-test finishes (it waits on GPU fences).  Returns 0 if
 * the request round-tripped; check out->status for the test itself. */
int  gfx2d_gpu3d_selftest(gfx2d_t *g, gfx2d_gpu3d_selftest_t *out);
int  gfx2d_gpu3d_shader_validate(gfx2d_t *g, uint32_t stage,
                                 const void *umcs, uint32_t module_bytes);
int  gfx2d_gpu3d_render_demo(gfx2d_t *g, float angle_radians);
/* ── Generic GPU3D ─────────────────────────────────────────────────────
 * Thin wrappers over the MVC3 GPU3D commands (mvc3.h). They know nothing
 * about what you draw: you create buffer objects and UMCS shaders, build a
 * GPU3D command stream (gpu3d.h, GPU3D_OP_*) yourself, submit it, wait on
 * the returned fence and, if you want it on screen, present an image BO.
 * All calls return 0 or a negative error (GPU3D_ERR_*, -EIO on transport
 * failure). Not thread-safe per gfx2d_t: serialise calls yourself. */

typedef struct {
    uint32_t abi_version, flags;            /* flags: GPU3D_CAPF_*      */
    uint32_t max_texture_dim, max_render_targets, max_vertex_attrs;
    uint32_t max_stream_dwords, max_bos, max_shaders;
    uint64_t max_bo_bytes, vram_bytes;
} gfx2d_gpu3d_caps_t;

int  gfx2d_gpu3d_get_caps(gfx2d_t *g, gfx2d_gpu3d_caps_t *out);

/* Linear buffer: width == height == 0, size_bytes > 0.
 * Image: width/height > 0, format = GPU3D_FMT_*. */
typedef struct {
    uint64_t size_bytes;
    uint32_t usage;                         /* GPU3D_BO_*               */
    uint32_t placement;                     /* gpu3d_placement_t        */
    uint32_t format;
    uint32_t width, height;
} gfx2d_gpu3d_bo_desc_t;

int  gfx2d_gpu3d_bo_create(gfx2d_t *g, const gfx2d_gpu3d_bo_desc_t *d,
                           uint32_t *out_handle, uint32_t *out_pitch);
/* Needs GPU3D_BO_CPU_MAP. Returns the CPU address of the object's memory. */
int  gfx2d_gpu3d_bo_map(gfx2d_t *g, uint32_t handle, void **out_addr,
                        uint64_t *out_size, uint32_t *out_pitch);
int  gfx2d_gpu3d_bo_destroy(gfx2d_t *g, uint32_t handle);
/* For GPU3D_BO_DIRTY_TRACKED objects: report a region you wrote through the
 * CPU mapping so the GPU only re-uploads that. Images: texels [x0,x1)x[y0,y1).
 * Linear buffers: bytes [x0,x1) (y0/y1 ignored). Call before submitting. */
int  gfx2d_gpu3d_bo_dirty(gfx2d_t *g, uint32_t handle,
                          uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1);

/* Cross-session sharing: export a LIVE sampled image BO, then import it in
 * another session to sample the same backend object without a readback.
 * Imported handles cannot be CPU-mapped or dirty-tracked. */
typedef struct {
    uint64_t share_id;
    uint64_t size_bytes;
    uint32_t usage;
    uint32_t placement;
    uint32_t format;
    uint32_t width, height;
    uint32_t pitch_bytes;
} gfx2d_gpu3d_bo_share_t;

int  gfx2d_gpu3d_bo_export(gfx2d_t *g, uint32_t handle,
                           gfx2d_gpu3d_bo_share_t *out);
int  gfx2d_gpu3d_bo_import(gfx2d_t *g, uint64_t share_id,
                           uint32_t *out_handle, gfx2d_gpu3d_bo_share_t *out);

int  gfx2d_gpu3d_shader_create(gfx2d_t *g, uint32_t stage, const void *umcs,
                               uint32_t bytes, uint32_t *out_handle);
int  gfx2d_gpu3d_shader_destroy(gfx2d_t *g, uint32_t handle);

/* Stream operands that name a bo / shader are indices into bo_handles /
 * shader_handles. Returns a fence in *out_fence. */
int  gfx2d_gpu3d_submit(gfx2d_t *g, const uint32_t *stream, uint32_t dwords,
                        const uint32_t *bo_handles, uint32_t nbo,
                        const uint32_t *shader_handles, uint32_t nshaders,
                        uint64_t *out_fence);
/* timeout_ms == 0 waits forever. */
int  gfx2d_gpu3d_fence_wait(gfx2d_t *g, uint64_t fence, uint64_t timeout_ms);
/* 1 = signalled, 0 = pending, negative = error. */
int  gfx2d_gpu3d_fence_poll(gfx2d_t *g, uint64_t fence);

/* ── Compute ───────────────────────────────────────────────────────────
 * Only on a GPU that advertises GPU3D_CAPF_COMPUTE (check with
 * gfx2d_compute_supported()). The calls below are conveniences over the
 * generic ones above; a compute shader is UMCS 2.1 (see sdk/UMCS_ABI.md),
 * normally produced by tools/umcs/mdslc.py from `shader compute;` source.
 *
 *   gfx2d_compute_buffer_create   storage buffer + CPU mapping in one call
 *   gfx2d_compute_shader_create   GPU3D_STAGE_COMPUTE shader
 *   gfx2d_compute_dispatch        bind buffers, launch, return a fence
 *   gfx2d_compute_run             the same, then wait for the result
 *
 * After the fence signals, every buffer bound as writable holds the GPU's
 * result in its CPU mapping. */
#define GFX2D_COMPUTE_SLOTS 4

typedef struct {
    uint32_t buffer;     /* handle from gfx2d_compute_buffer_create; 0 = unbound */
    uint32_t offset;     /* bytes, multiple of GPU3D_STORAGE_ALIGN (256)         */
    uint32_t size;       /* bytes, multiple of 4                                 */
    uint32_t writable;   /* the shader writes it: read it back after the job     */
} gfx2d_compute_binding_t;

typedef struct {
    uint32_t shader;                              /* from gfx2d_compute_shader_create */
    uint32_t groups_x, groups_y, groups_z;        /* work groups, each >= 1           */
    gfx2d_compute_binding_t storage[GFX2D_COMPUTE_SLOTS];
    uint32_t constants;  /* constant-buffer BO bound as slot 0 (GPU3D_BO_CONSTANT), 0 = none */
    uint32_t constants_size;                      /* bytes used, multiple of 4        */
} gfx2d_compute_dispatch_t;

int  gfx2d_compute_supported(gfx2d_t *g);         /* 1 yes, 0 no, negative error */
/* Storage buffer, CPU-mapped. size is rounded up by the driver (see out_size).
 * flags: 0, or GFX2D_COMPUTE_DIRTY_TRACKED so the GPU only re-uploads what you
 * report with gfx2d_gpu3d_bo_dirty() (a big win for buffers the GPU writes and
 * the CPU only reads; without it the whole buffer is re-sent every job). */
#define GFX2D_COMPUTE_DIRTY_TRACKED GPU3D_BO_DIRTY_TRACKED
int  gfx2d_compute_buffer_create(gfx2d_t *g, uint64_t bytes, uint32_t flags,
                                 uint32_t *out_handle, void **out_ptr,
                                 uint64_t *out_size);
/* Uniform data for slot 0: GPU3D_BO_CONSTANT | GPU3D_BO_CPU_MAP, mapped. */
int  gfx2d_compute_constants_create(gfx2d_t *g, uint64_t bytes, uint32_t *out_handle,
                                    void **out_ptr);
int  gfx2d_compute_shader_create(gfx2d_t *g, const void *umcs, uint32_t bytes,
                                 uint32_t *out_handle);
int  gfx2d_compute_dispatch(gfx2d_t *g, const gfx2d_compute_dispatch_t *d,
                            uint64_t *out_fence);
/* timeout_ms == 0 waits forever. */
int  gfx2d_compute_run(gfx2d_t *g, const gfx2d_compute_dispatch_t *d,
                       uint64_t timeout_ms);

/* Scan-out: copy rect (sx,sy,w,h) of an image BO to the screen at (dx,dy)
 * and flush it. Waits for the BO's last submit first. */
int  gfx2d_gpu3d_present(gfx2d_t *g, uint32_t handle, uint32_t sx, uint32_t sy,
                         uint32_t w, uint32_t h, uint32_t dx, uint32_t dy);

