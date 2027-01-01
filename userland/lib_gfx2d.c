/*
 * lib_gfx2d.c — ModuOS graphics wrapper, MVC3 backend
 *
 * Talks to $/dev/mvc/mvi0 instead of the old $/dev/graphics/video0.
 * Wire protocol: mvc3.h
 *
 * Fast path  — kernel-allocated ring (MAP_RING), one SUBMIT write/frame
 * Slow path  — malloc'd copy buffer, one write() per flush
 *
 * Buffer allocation (gfx2d_alloc_buf):
 *   1. MVC3_CMD_ALLOC_BUF  — kernel kmalloc's a page-aligned buffer and
 *      returns its full 64-bit KVA in resp.handle.
 *   2. MVC3_CMD_MAP_BUF    — kernel walks the session mapping table, finds
 *      the buffer by KVA, and wires its pages into the calling process's
 *      page table via devfs_mmap_region().  Returns the user VA.
 *   3. The full 64-bit user VA is stored in the buffer table and returned
 *      as *out_handle (uint64_t).  It also goes into every BLIT_BUF ring
 *      slot; the kernel reads from it via usercopy during write().
 *   Fallback: if MAP_BUF returns user_addr == 0 (old kernel / no mmap),
 *      malloc a local buffer instead.  The kernel can read userspace pages
 *      during write(), so BLIT_BUF still works on the copy-batch path.
 *
 * Render targets (backbuffers)
 * ────────────────────────────
 *   gfx2d_alloc_surface  — MVC3_CMD_ALLOC_SURFACE + MAP_BUF + dev_mmap.
 *   gfx2d_set_target     — queues MVC3_OP_SET_TARGET through the same
 *                          ring / copy-batch path as the draw ops, so the
 *                          kernel switches targets at exactly the right point
 *                          in the command stream.
 *   gfx2d_present_surface— SET_TARGET(screen) + BLIT_BUF + SET_TARGET(prev)
 *                          + flush.
 *
 * Handle width
 * ────────────
 * All handles exposed in the public API are now uint64_t so that addresses
 * above 4 GiB are never silently truncated.  Internally the ring slot
 * blit_buf.handle field is already uint64_t (see mvc3.h).
 *
 * Copyright © 2027 ModuOS Project Contributors — GPL v2.0
 */

#include "libc/libc.h"
#include "gfx2d.h"
#include "mvc3.h"

#define MVI0_PATH "$/dev/mvc/mvi0"

#define GFX2D_RING_SIZE     (1024u * 1024u)
#define GFX2D_COPY_BUF_SIZE (256u * 1024u)

/* ── Internal I/O helpers ──────────────────────────────────────────── */

static int write_full(int fd, const void *buf, size_t sz) {
    ssize_t r = write(fd, buf, sz);
    if (r < 0) return (int)r;
    if ((size_t)r != sz) return -EIO;
    return 0;
}

static int read_full(int fd, void *buf, size_t sz) {
    ssize_t r = read(fd, buf, sz);
    if (r < 0) return (int)r;
    if ((size_t)r != sz) return -EIO;
    return 0;
}

/* ── Header builder ────────────────────────────────────────────────── */

static void hdr_init(mvc3_hdr_t *h, mvc3_cmd_t cmd, uint32_t total_bytes) {
    h->magic       = MVC3_MAGIC;
    h->abi_version = MVC3_ABI_VERSION;
    h->cmd         = (uint32_t)cmd;
    h->size_bytes  = total_bytes;
}

/* ── Zero-copy ring path setup ─────────────────────────────────────── */

static int try_map_ring(gfx2d_t *g) {
    mvc3_map_ring_req_t req;
    memset(&req, 0, sizeof(req));
    hdr_init(&req.hdr, MVC3_CMD_MAP_RING, sizeof(req));
    req.requested_size = GFX2D_RING_SIZE;

    if (write_full(g->fd, &req, sizeof(req)) != 0) return -1;

    mvc3_map_ring_resp_t resp;
    memset(&resp, 0, sizeof(resp));
    if (read_full(g->fd, &resp, sizeof(resp)) != 0) return -1;
    if (resp.hdr.magic != MVC3_MAGIC || resp.user_addr == 0) return -1;

    void *va = dev_mmap(g->fd, NULL, resp.actual_size, 3, 0, MVC3_OFF_RING);
    if (va == MAP_FAILED) return -1;

    g->mapped_cmdbuf      = va;
    g->mapped_cmdbuf_size = resp.actual_size;
    g->mapped_cmdbuf_used = 0;
    g->mapped_cmd_count   = 0;
    return 0;
}

/* ── Open / Close ──────────────────────────────────────────────────── */

int gfx2d_set_tty(gfx2d_t *g, int vt) {
    if (!g || g->fd < 0) return -EINVAL;

    mvc3_set_target_tty_req_t req;
    memset(&req, 0, sizeof(req));
    mvc3_cmd_t cmd = vt < 0 ? MVC3_CMD_RELEASE_TARGET_TTY : MVC3_CMD_SET_TARGET_TTY;
    hdr_init(&req.hdr, cmd, sizeof(req));
    req.vt = vt < 0 ? 0 : vt;

    int rc = write_full(g->fd, &req, sizeof(req));
    if (rc != 0) return rc;

    mvc3_set_target_tty_resp_t resp;
    memset(&resp, 0, sizeof(resp));
    rc = read_full(g->fd, &resp, sizeof(resp));
    if (rc != 0) return rc;
    if (resp.hdr.magic != MVC3_MAGIC || resp.hdr.cmd != (uint32_t)cmd) return -EIO;
    return resp.status;
}

int gfx2d_open(gfx2d_t *g) {
    if (!g) return -EINVAL;
    memset(g, 0, sizeof(*g));

    int fd = open(MVI0_PATH, O_RDWR, 0);
    if (fd < 0) return -ENOENT;
    g->fd = fd;

    if (try_map_ring(g) == 0) {
        g->use_mapped_cmdbuf = 1;
        printf("[GFX2D/MVC3] zero-copy ring: %u bytes\n", g->mapped_cmdbuf_size);
        return 0;
    }

    g->cmdbuf_size = GFX2D_COPY_BUF_SIZE;
    g->cmdbuf      = malloc(g->cmdbuf_size);
    if (g->cmdbuf) {
        g->cmdbuf_used = 0;
        g->cmd_count   = 0;
        printf("[GFX2D/MVC3] copy-batch buffer: %u bytes\n", g->cmdbuf_size);
    } else {
        g->cmdbuf_size = 0;
        printf("[GFX2D/MVC3] Warning: copy-batch alloc failed, direct writes\n");
    }

    return 0;
}

/* ── Buffer table cleanup ──────────────────────────────────────────── */

static void free_bufs(gfx2d_t *g) {
    for (uint32_t i = 0; i < g->n_bufs; i++) {
        /*
         * kva_mapped == 1  →  user_va is a kernel-owned mmap.  It will be
         *                     unmapped automatically when the fd is closed.
         *                     Do NOT free() it.
         * kva_mapped == 0  →  user_va is a local malloc fallback.  Free it.
         */
        if (!g->bufs[i].kva_mapped && g->bufs[i].user_va) {
            free(g->bufs[i].user_va);
        }
        g->bufs[i].user_va = NULL;
    }
    g->n_bufs = 0;
}

int gfx2d_close(gfx2d_t *g) {
    if (!g) return -EINVAL;
    free_bufs(g);
    /* mapped_cmdbuf is kernel-owned — do NOT free() it */
    if (g->cmdbuf) { free(g->cmdbuf); g->cmdbuf = NULL; }
    if (g->fd >= 0) { close(g->fd); g->fd = -1; }
    return 0;
}

/* ── GET_INFO ──────────────────────────────────────────────────────── */

int gfx2d_get_info(gfx2d_t *g, gfx2d_info_t *out) {
    if (!g || !out) return -EINVAL;

    mvc3_get_info_req_t req;
    memset(&req, 0, sizeof(req));
    hdr_init(&req.hdr, MVC3_CMD_GET_INFO, sizeof(req));

    int rc = write_full(g->fd, &req, sizeof(req));
    if (rc != 0) return rc;

    mvc3_get_info_resp_t resp;
    memset(&resp, 0, sizeof(resp));
    rc = read_full(g->fd, &resp, sizeof(resp));
    if (rc != 0) return rc;
    if (resp.hdr.magic != MVC3_MAGIC) return -EIO;

    out->width  = resp.width;
    out->height = resp.height;
    out->pitch  = resp.pitch;
    out->bpp    = resp.bpp;
    out->fmt    = resp.fmt;
    out->caps   = resp.caps;
    memcpy(out->driver, resp.driver, sizeof(out->driver));
    out->driver[sizeof(out->driver) - 1] = 0;
    return 0;
}

int gfx2d_gpu3d_selftest(gfx2d_t *g, gfx2d_gpu3d_selftest_t *out) {
    if (!g || !out) return -EINVAL;

    mvc3_gpu3d_selftest_req_t req;
    memset(&req, 0, sizeof(req));
    hdr_init(&req.hdr, MVC3_CMD_GPU3D_SELFTEST, sizeof(req));

    int rc = write_full(g->fd, &req, sizeof(req));
    if (rc != 0) return rc;

    mvc3_gpu3d_selftest_resp_t resp;
    memset(&resp, 0, sizeof(resp));
    rc = read_full(g->fd, &resp, sizeof(resp));
    if (rc != 0) return rc;
    if (resp.hdr.magic != MVC3_MAGIC || resp.hdr.cmd != MVC3_CMD_GPU3D_SELFTEST)
        return -EIO;

    out->status         = resp.status;
    out->ran_mask       = resp.ran_mask;
    out->fail_mask      = resp.fail_mask;
    out->jobs_submitted = resp.jobs_submitted;
    out->last_fence     = resp.last_fence;
    out->errors_total   = resp.errors_total;
    return 0;
}

int gfx2d_gpu3d_shader_validate(gfx2d_t *g, uint32_t stage,
                                const void *umcs, uint32_t module_bytes) {
    if (!g || !umcs || !module_bytes ||
        module_bytes > 4096u - sizeof(mvc3_gpu3d_shader_validate_req_t))
        return -EINVAL;
    uint32_t packet_bytes = (uint32_t)sizeof(mvc3_gpu3d_shader_validate_req_t) +
                            module_bytes;
    uint8_t *packet = (uint8_t *)malloc(packet_bytes);
    if (!packet) return -ENOMEM;

    mvc3_gpu3d_shader_validate_req_t *req =
        (mvc3_gpu3d_shader_validate_req_t *)packet;
    memset(packet, 0, packet_bytes);
    hdr_init(&req->hdr, MVC3_CMD_GPU3D_SHADER_VALIDATE, packet_bytes);
    req->stage = stage;
    req->module_bytes = module_bytes;
    memcpy(packet + sizeof(*req), umcs, module_bytes);
    int rc = write_full(g->fd, packet, packet_bytes);
    free(packet);
    if (rc != 0) return rc;

    mvc3_gpu3d_shader_validate_resp_t resp;
    memset(&resp, 0, sizeof(resp));
    rc = read_full(g->fd, &resp, sizeof(resp));
    if (rc != 0) return rc;
    if (resp.hdr.magic != MVC3_MAGIC ||
        resp.hdr.cmd != MVC3_CMD_GPU3D_SHADER_VALIDATE)
        return -EIO;
    return resp.status;
}

int gfx2d_gpu3d_render_demo(gfx2d_t *g, float angle_radians) {
    if (!g) return -EINVAL;
    mvc3_gpu3d_render_demo_req_t req;
    memset(&req, 0, sizeof(req));
    union { float f; uint32_t u; } angle = { .f = angle_radians };
    req.angle_bits = angle.u;
    hdr_init(&req.hdr, MVC3_CMD_GPU3D_RENDER_DEMO, sizeof(req));
    int rc = write_full(g->fd, &req, sizeof(req));
    if (rc != 0) return rc;

    mvc3_gpu3d_render_demo_resp_t resp;
    memset(&resp, 0, sizeof(resp));
    rc = read_full(g->fd, &resp, sizeof(resp));
    if (rc != 0) return rc;
    if (resp.hdr.magic != MVC3_MAGIC ||
        resp.hdr.cmd != MVC3_CMD_GPU3D_RENDER_DEMO)
        return -EIO;
    return resp.status;
}

/* One request/response round trip. resp must start with mvc3_hdr_t. */
static int g3d_call(gfx2d_t *g, const void *req, size_t req_len, uint32_t cmd,
                    void *resp, size_t resp_len) {
    int rc = write_full(g->fd, req, req_len);
    if (rc != 0) return rc;
    memset(resp, 0, resp_len);
    rc = read_full(g->fd, resp, resp_len);
    if (rc != 0) return rc;
    const mvc3_hdr_t *h = (const mvc3_hdr_t *)resp;
    if (h->magic != MVC3_MAGIC || h->cmd != cmd) return -EIO;
    return 0;
}

int gfx2d_gpu3d_get_caps(gfx2d_t *g, gfx2d_gpu3d_caps_t *out) {
    if (!g || !out) return -EINVAL;
    mvc3_gpu3d_get_caps_req_t req;
    mvc3_gpu3d_get_caps_resp_t r;
    memset(&req, 0, sizeof(req));
    hdr_init(&req.hdr, MVC3_CMD_GPU3D_GET_CAPS, sizeof(req));
    int rc = g3d_call(g, &req, sizeof(req), MVC3_CMD_GPU3D_GET_CAPS, &r, sizeof(r));
    if (rc) return rc;
    if (r.status) return r.status;
    out->abi_version = r.abi_version;   out->flags = r.flags;
    out->max_texture_dim = r.max_texture_dim;
    out->max_render_targets = r.max_render_targets;
    out->max_vertex_attrs = r.max_vertex_attrs;
    out->max_stream_dwords = r.max_stream_dwords;
    out->max_bos = r.max_bos;           out->max_shaders = r.max_shaders;
    out->max_bo_bytes = r.max_bo_bytes; out->vram_bytes = r.vram_bytes;
    return 0;
}

int gfx2d_gpu3d_bo_create(gfx2d_t *g, const gfx2d_gpu3d_bo_desc_t *d,
                          uint32_t *out_handle, uint32_t *out_pitch) {
    if (!g || !d || !out_handle) return -EINVAL;
    mvc3_gpu3d_bo_create_req_t req;
    mvc3_gpu3d_bo_create_resp_t r;
    memset(&req, 0, sizeof(req));
    hdr_init(&req.hdr, MVC3_CMD_GPU3D_BO_CREATE, sizeof(req));
    req.size_bytes = d->size_bytes; req.usage = d->usage;
    req.placement = d->placement;   req.format = d->format;
    req.width = d->width;           req.height = d->height;
    req.mip_levels = 1;
    int rc = g3d_call(g, &req, sizeof(req), MVC3_CMD_GPU3D_BO_CREATE, &r, sizeof(r));
    if (rc) return rc;
    if (r.status) return r.status;
    *out_handle = r.handle;
    if (out_pitch) *out_pitch = r.pitch_bytes;
    return 0;
}

int gfx2d_gpu3d_bo_map(gfx2d_t *g, uint32_t handle, void **out_addr,
                       uint64_t *out_size, uint32_t *out_pitch) {
    if (!g || !out_addr) return -EINVAL;
    mvc3_gpu3d_handle_req_t req;
    mvc3_gpu3d_bo_map_resp_t r;
    memset(&req, 0, sizeof(req));
    hdr_init(&req.hdr, MVC3_CMD_GPU3D_BO_MAP, sizeof(req));
    req.handle = handle;
    int rc = g3d_call(g, &req, sizeof(req), MVC3_CMD_GPU3D_BO_MAP, &r, sizeof(r));
    if (rc) return rc;
    if (r.status) return r.status;
    *out_addr = (void *)(uintptr_t)r.user_addr;
    if (out_size) *out_size = r.size_bytes;
    if (out_pitch) *out_pitch = r.pitch_bytes;
    return 0;
}

static int g3d_status_cmd(gfx2d_t *g, uint32_t cmd, uint32_t handle) {
    mvc3_gpu3d_handle_req_t req;
    mvc3_gpu3d_status_resp_t r;
    memset(&req, 0, sizeof(req));
    hdr_init(&req.hdr, (mvc3_cmd_t)cmd, sizeof(req));
    req.handle = handle;
    int rc = g3d_call(g, &req, sizeof(req), cmd, &r, sizeof(r));
    return rc ? rc : r.status;
}

int gfx2d_gpu3d_bo_destroy(gfx2d_t *g, uint32_t handle) {
    if (!g || !handle) return -EINVAL;
    return g3d_status_cmd(g, MVC3_CMD_GPU3D_BO_DESTROY, handle);
}

int gfx2d_gpu3d_bo_dirty(gfx2d_t *g, uint32_t handle,
                         uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1) {
    if (!g || !handle) return -EINVAL;
    mvc3_gpu3d_bo_dirty_req_t req;
    mvc3_gpu3d_status_resp_t r;
    memset(&req, 0, sizeof(req));
    hdr_init(&req.hdr, MVC3_CMD_GPU3D_BO_DIRTY, sizeof(req));
    req.handle = handle; req.x0 = x0; req.y0 = y0; req.x1 = x1; req.y1 = y1;
    int rc = g3d_call(g, &req, sizeof(req), MVC3_CMD_GPU3D_BO_DIRTY, &r, sizeof(r));
    return rc ? rc : r.status;
}

int gfx2d_gpu3d_bo_export(gfx2d_t *g, uint32_t handle,
                          gfx2d_gpu3d_bo_share_t *out) {
    if (!g || !handle || !out) return -EINVAL;
    mvc3_gpu3d_bo_export_req_t req;
    mvc3_gpu3d_bo_export_resp_t r;
    memset(&req, 0, sizeof(req));
    hdr_init(&req.hdr, MVC3_CMD_GPU3D_BO_EXPORT, sizeof(req));
    req.handle = handle;
    int rc = g3d_call(g, &req, sizeof(req), MVC3_CMD_GPU3D_BO_EXPORT, &r, sizeof(r));
    if (rc) return rc;
    if (r.status) return r.status;
    out->share_id = r.share_id;
    out->size_bytes = r.size_bytes;
    out->usage = r.usage;
    out->placement = r.placement;
    out->format = r.format;
    out->width = r.width;
    out->height = r.height;
    out->pitch_bytes = r.pitch_bytes;
    return 0;
}

int gfx2d_gpu3d_bo_import(gfx2d_t *g, uint64_t share_id,
                          uint32_t *out_handle, gfx2d_gpu3d_bo_share_t *out) {
    if (!g || !share_id || !out_handle) return -EINVAL;
    mvc3_gpu3d_bo_import_req_t req;
    mvc3_gpu3d_bo_import_resp_t r;
    memset(&req, 0, sizeof(req));
    hdr_init(&req.hdr, MVC3_CMD_GPU3D_BO_IMPORT, sizeof(req));
    req.share_id = share_id;
    int rc = g3d_call(g, &req, sizeof(req), MVC3_CMD_GPU3D_BO_IMPORT, &r, sizeof(r));
    if (rc) return rc;
    if (r.status) return r.status;
    *out_handle = r.handle;
    if (out) {
        out->share_id = share_id;
        out->size_bytes = r.size_bytes;
        out->usage = r.usage;
        out->placement = r.placement;
        out->format = r.format;
        out->width = r.width;
        out->height = r.height;
        out->pitch_bytes = r.pitch_bytes;
    }
    return 0;
}

int gfx2d_gpu3d_shader_create(gfx2d_t *g, uint32_t stage, const void *umcs,
                              uint32_t bytes, uint32_t *out_handle) {
    if (!g || !umcs || !bytes || !out_handle) return -EINVAL;
    mvc3_gpu3d_shader_create_req_t req;
    mvc3_gpu3d_shader_create_resp_t r;
    memset(&req, 0, sizeof(req));
    hdr_init(&req.hdr, MVC3_CMD_GPU3D_SHADER_CREATE, sizeof(req));
    req.stage = stage; req.module_bytes = bytes;
    req.module = (uint64_t)(uintptr_t)umcs;
    int rc = g3d_call(g, &req, sizeof(req), MVC3_CMD_GPU3D_SHADER_CREATE, &r, sizeof(r));
    if (rc) return rc;
    if (r.status) return r.status;
    *out_handle = r.handle;
    return 0;
}

int gfx2d_gpu3d_shader_destroy(gfx2d_t *g, uint32_t handle) {
    if (!g || !handle) return -EINVAL;
    return g3d_status_cmd(g, MVC3_CMD_GPU3D_SHADER_DESTROY, handle);
}

int gfx2d_gpu3d_submit(gfx2d_t *g, const uint32_t *stream, uint32_t dwords,
                       const uint32_t *bo_handles, uint32_t nbo,
                       const uint32_t *shader_handles, uint32_t nshaders,
                       uint64_t *out_fence) {
    if (!g || !stream || !dwords || !out_fence) return -EINVAL;
    mvc3_gpu3d_submit_req_t req;
    mvc3_gpu3d_submit_resp_t r;
    memset(&req, 0, sizeof(req));
    hdr_init(&req.hdr, MVC3_CMD_GPU3D_SUBMIT, sizeof(req));
    req.stream = (uint64_t)(uintptr_t)stream;
    req.bo_list = (uint64_t)(uintptr_t)bo_handles;
    req.shader_list = (uint64_t)(uintptr_t)shader_handles;
    req.stream_dwords = dwords; req.bo_count = nbo; req.shader_count = nshaders;
    int rc = g3d_call(g, &req, sizeof(req), MVC3_CMD_GPU3D_SUBMIT, &r, sizeof(r));
    if (rc) return rc;
    if (r.status) return r.status;
    *out_fence = r.fence;
    return 0;
}

static int g3d_fence_cmd(gfx2d_t *g, uint64_t fence, uint64_t timeout_ms, uint32_t flags) {
    mvc3_gpu3d_fence_wait_req_t req;
    mvc3_gpu3d_status_resp_t r;
    memset(&req, 0, sizeof(req));
    hdr_init(&req.hdr, MVC3_CMD_GPU3D_FENCE_WAIT, sizeof(req));
    req.fence = fence; req.timeout_ms = timeout_ms; req.flags = flags;
    int rc = g3d_call(g, &req, sizeof(req), MVC3_CMD_GPU3D_FENCE_WAIT, &r, sizeof(r));
    return rc ? rc : r.status;
}

int gfx2d_gpu3d_fence_wait(gfx2d_t *g, uint64_t fence, uint64_t timeout_ms) {
    if (!g) return -EINVAL;
    return g3d_fence_cmd(g, fence, timeout_ms, 0);
}

int gfx2d_gpu3d_fence_poll(gfx2d_t *g, uint64_t fence) {
    if (!g) return -EINVAL;
    int rc = g3d_fence_cmd(g, fence, 0, MVC3_FENCE_POLL);
    if (rc == 0) return 1;
    if (rc == -110) return 0;
    return rc;
}

int gfx2d_gpu3d_present(gfx2d_t *g, uint32_t handle, uint32_t sx, uint32_t sy,
                        uint32_t w, uint32_t h, uint32_t dx, uint32_t dy) {
    if (!g || !handle) return -EINVAL;
    mvc3_gpu3d_present_req_t req;
    mvc3_gpu3d_status_resp_t r;
    memset(&req, 0, sizeof(req));
    hdr_init(&req.hdr, MVC3_CMD_GPU3D_PRESENT, sizeof(req));
    req.handle = handle; req.src_x = sx; req.src_y = sy; req.w = w; req.h = h;
    req.dst_x = dx; req.dst_y = dy;
    int rc = g3d_call(g, &req, sizeof(req), MVC3_CMD_GPU3D_PRESENT, &r, sizeof(r));
    return rc ? rc : r.status;
}

/* ── Internal: enqueue one draw slot ──────────────────────────────── */

static int enqueue_slot(gfx2d_t *g, const mvc3_ring_slot_t *slot) {

    /* Zero-copy ring */
    if (g->use_mapped_cmdbuf && g->mapped_cmdbuf) {
        uint32_t slot_sz = sizeof(mvc3_ring_slot_t);

        if (g->mapped_cmdbuf_used + slot_sz <= g->mapped_cmdbuf_size) {
            memcpy((uint8_t *)g->mapped_cmdbuf + g->mapped_cmdbuf_used,
                   slot, slot_sz);
            g->mapped_cmdbuf_used += slot_sz;
            g->mapped_cmd_count++;
            return 0;
        }

        /* Ring full — flush and retry */
        mvc3_submit_t sub;
        memset(&sub, 0, sizeof(sub));
        hdr_init(&sub.hdr, MVC3_CMD_SUBMIT, sizeof(sub));
        sub.count = g->mapped_cmd_count;
        write_full(g->fd, &sub, sizeof(sub));
        g->mapped_cmdbuf_used = 0;
        g->mapped_cmd_count   = 0;

        memcpy(g->mapped_cmdbuf, slot, slot_sz);
        g->mapped_cmdbuf_used = slot_sz;
        g->mapped_cmd_count   = 1;
        return 0;
    }

    /* Copy-batch */
    mvc3_enqueue_t pkt;
    memset(&pkt, 0, sizeof(pkt));
    hdr_init(&pkt.hdr, MVC3_CMD_ENQUEUE, sizeof(pkt));
    memcpy(&pkt.slot, slot, sizeof(mvc3_ring_slot_t));

    if (g->cmdbuf && g->cmdbuf_used + sizeof(pkt) <= g->cmdbuf_size) {
        memcpy((uint8_t *)g->cmdbuf + g->cmdbuf_used, &pkt, sizeof(pkt));
        g->cmdbuf_used += (uint32_t)sizeof(pkt);
        g->cmd_count++;
        return 0;
    }

    /* Direct write (last resort) */
    return write_full(g->fd, &pkt, sizeof(pkt));
}

/* ── Drawing API ───────────────────────────────────────────────────── */

int gfx2d_fill_rect(gfx2d_t *g, uint32_t x, uint32_t y,
                    uint32_t w, uint32_t h, uint32_t argb) {
    if (!g) return -EINVAL;
    mvc3_ring_slot_t slot;
    memset(&slot, 0, sizeof(slot));
    slot.op          = MVC3_OP_FILL_RECT;
    slot.u.fill.x    = x;
    slot.u.fill.y    = y;
    slot.u.fill.w    = w;
    slot.u.fill.h    = h;
    slot.u.fill.argb = argb;
    return enqueue_slot(g, &slot);
}

int gfx2d_blit_rect(gfx2d_t *g, uint32_t src_x, uint32_t src_y,
                    uint32_t dst_x, uint32_t dst_y, uint32_t w, uint32_t h) {
    if (!g) return -EINVAL;
    mvc3_ring_slot_t slot;
    memset(&slot, 0, sizeof(slot));
    slot.op           = MVC3_OP_BLIT;
    slot.u.blit.src_x = src_x;
    slot.u.blit.src_y = src_y;
    slot.u.blit.dst_x = dst_x;
    slot.u.blit.dst_y = dst_y;
    slot.u.blit.w     = w;
    slot.u.blit.h     = h;
    return enqueue_slot(g, &slot);
}

int gfx2d_blit_buf(gfx2d_t *g, uint64_t handle,
                   uint32_t src_x, uint32_t src_y,
                   uint32_t dst_x, uint32_t dst_y,
                   uint32_t w, uint32_t h,
                   uint32_t src_pitch, uint32_t src_fmt) {
    if (!g) return -EINVAL;
    mvc3_ring_slot_t slot;
    memset(&slot, 0, sizeof(slot));
    slot.op                   = MVC3_OP_BLIT_BUF;
    slot.u.blit_buf.handle    = handle;   /* full 64-bit user VA */
    slot.u.blit_buf.src_x     = src_x;
    slot.u.blit_buf.src_y     = src_y;
    slot.u.blit_buf.dst_x     = dst_x;
    slot.u.blit_buf.dst_y     = dst_y;
    slot.u.blit_buf.w         = w;
    slot.u.blit_buf.h         = h;
    slot.u.blit_buf.src_pitch = src_pitch;
    slot.u.blit_buf.src_fmt   = src_fmt;
    return enqueue_slot(g, &slot);
}

/* ── Flush / present ───────────────────────────────────────────────── */

int gfx2d_flush(gfx2d_t *g, uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    if (!g) return -EINVAL;

    if (g->use_mapped_cmdbuf && g->mapped_cmdbuf) {
        if (g->mapped_cmd_count > 0) {
            mvc3_submit_t sub;
            memset(&sub, 0, sizeof(sub));
            hdr_init(&sub.hdr, MVC3_CMD_SUBMIT, sizeof(sub));
            sub.count = g->mapped_cmd_count;
            int rc = write_full(g->fd, &sub, sizeof(sub));
            if (rc != 0) return rc;
            g->mapped_cmdbuf_used = 0;
            g->mapped_cmd_count   = 0;
        }
    } else if (g->cmdbuf && g->cmdbuf_used > 0) {
        ssize_t written = write(g->fd, g->cmdbuf, g->cmdbuf_used);
        if (written != (ssize_t)g->cmdbuf_used) return -EIO;
        g->cmdbuf_used = 0;
        g->cmd_count   = 0;
    }

    mvc3_flush_t flush;
    memset(&flush, 0, sizeof(flush));
    hdr_init(&flush.hdr, MVC3_CMD_FLUSH, sizeof(flush));
    flush.x = x;
    flush.y = y;
    flush.w = w;
    flush.h = h;
    return write_full(g->fd, &flush, sizeof(flush));
}

/* ── Buffer management ─────────────────────────────────────────────── */

/*
 * Ask the kernel to map the buffer identified by `kva` and mmap it into this
 * process.  On success fills b->user_va / b->kva_mapped and returns 0.
 */
static int map_kernel_buf(gfx2d_t *g, gfx2d_buf_t *b, uint64_t kva,
                          uint32_t map_bytes) {
    mvc3_map_buf_req_t mreq;
    memset(&mreq, 0, sizeof(mreq));
    hdr_init(&mreq.hdr, MVC3_CMD_MAP_BUF, sizeof(mreq));
    mreq.handle = kva;

    mvc3_map_buf_resp_t mresp;
    memset(&mresp, 0, sizeof(mresp));

    if (write_full(g->fd, &mreq, sizeof(mreq)) != 0 ||
        read_full(g->fd, &mresp, sizeof(mresp)) != 0 ||
        mresp.hdr.magic != MVC3_MAGIC || mresp.user_addr == 0)
        return -1;

    void *va = dev_mmap(g->fd, NULL, map_bytes, 3, 0,
                        MVC3_OFF_BUF_BASE + kva);
    if (va == MAP_FAILED) return -1;

    b->user_va    = va;
    b->kva_mapped = 1;
    return 0;
}

static gfx2d_buf_t *find_buf(gfx2d_t *g, uint64_t handle) {
    void *va = (void *)(uintptr_t)handle;
    if (!va) return NULL;
    for (uint32_t i = 0; i < g->n_bufs; i++) {
        if (g->bufs[i].user_va == va) return &g->bufs[i];
    }
    return NULL;
}

int gfx2d_alloc_buf(gfx2d_t *g, uint32_t size_bytes, uint32_t fmt,
                    uint64_t *out_handle, uint32_t *out_pitch)
{
    if (!g || !out_handle || !out_pitch) return -EINVAL;
    if (g->n_bufs >= GFX2D_MAX_BUFS)    return -ENOMEM;

    /* Send ALLOC_BUF so the kernel knows about this buffer
     * and can accept BLIT_BUF commands referencing it. */
    mvc3_alloc_buf_req_t req;
    memset(&req, 0, sizeof(req));
    hdr_init(&req.hdr, MVC3_CMD_ALLOC_BUF, sizeof(req));
    req.size_bytes = size_bytes;
    req.fmt        = fmt;

    if (write_full(g->fd, &req, sizeof(req)) != 0) return -EIO;

    mvc3_alloc_buf_resp_t resp;
    memset(&resp, 0, sizeof(resp));
    if (read_full(g->fd, &resp, sizeof(resp)) != 0) return -EIO;
    if (resp.handle == 0) return -ENOMEM;

    gfx2d_buf_t *b = &g->bufs[g->n_bufs];
    b->kva        = resp.handle;
    b->size_bytes = size_bytes;
    b->fmt        = fmt;
    b->pitch      = resp.pitch ? resp.pitch : size_bytes / 4u;

    /* Attempt zero-copy: map the kernel buffer into this process via dev_mmap. */
    b->is_surface = 0;
    b->width      = 0;
    b->height     = 0;

    if (map_kernel_buf(g, b, resp.handle, size_bytes) != 0) {
        b->user_va    = malloc(size_bytes);
        b->kva_mapped = 0;
        if (!b->user_va) return -ENOMEM;
        memset(b->user_va, 0, size_bytes);
    }

    g->n_bufs++;

    *out_handle = (uint64_t)(uintptr_t)b->user_va;
    *out_pitch  = b->pitch;
    return 0;
}

int gfx2d_map_buf(gfx2d_t *g, uint64_t handle,
                  void **out_addr, uint32_t *out_size,
                  uint32_t *out_pitch, uint32_t *out_fmt)
{
    if (!g || !out_addr) return -EINVAL;

    void *va = (void *)(uintptr_t)handle;

    /*
     * Look up by user VA (64-bit) in the buffer table so we can return
     * accurate size/pitch/fmt.  gfx2d_alloc_buf is the only code that
     * adds entries, so anything not in the table is an invalid handle.
     */
    for (uint32_t i = 0; i < g->n_bufs; i++) {
        if (g->bufs[i].user_va == va) {
            *out_addr = va;
            if (out_size)  *out_size  = g->bufs[i].size_bytes;
            if (out_pitch) *out_pitch = g->bufs[i].pitch;
            if (out_fmt)   *out_fmt   = g->bufs[i].fmt;
            return 0;
        }
    }

    /* Handle not found */
    *out_addr = NULL;
    if (out_size)  *out_size  = 0;
    if (out_pitch) *out_pitch = 0;
    if (out_fmt)   *out_fmt   = 0;
    return -EINVAL;
}

/* ── Render targets ────────────────────────────────────────────────── */

int gfx2d_alloc_surface(gfx2d_t *g, uint32_t width, uint32_t height,
                        uint64_t *out_handle, uint32_t *out_pitch)
{
    if (!g || !out_handle || !out_pitch || !width || !height) return -EINVAL;
    if (g->n_bufs >= GFX2D_MAX_BUFS) return -ENOMEM;

    mvc3_alloc_surface_req_t req;
    memset(&req, 0, sizeof(req));
    hdr_init(&req.hdr, MVC3_CMD_ALLOC_SURFACE, sizeof(req));
    req.width  = width;
    req.height = height;
    req.fmt    = MVC3_SURFACE_FMT_ARGB8888;

    if (write_full(g->fd, &req, sizeof(req)) != 0) return -EIO;

    mvc3_alloc_surface_resp_t resp;
    memset(&resp, 0, sizeof(resp));
    if (read_full(g->fd, &resp, sizeof(resp)) != 0) return -EIO;
    if (resp.hdr.magic != MVC3_MAGIC || resp.handle == 0) return -ENOMEM;

    gfx2d_buf_t *b = &g->bufs[g->n_bufs];
    memset(b, 0, sizeof(*b));
    b->kva        = resp.handle;
    b->size_bytes = resp.size_bytes;
    b->pitch      = resp.pitch;
    b->fmt        = MVC3_SURFACE_FMT_ARGB8888;
    b->is_surface = 1;
    b->width      = width;
    b->height     = height;

    /* No malloc fallback: only kernel-owned memory can be a render target. */
    if (map_kernel_buf(g, b, resp.handle, resp.pitch * height) != 0)
        return -ENOSYS;

    g->n_bufs++;
    *out_handle = (uint64_t)(uintptr_t)b->user_va;
    *out_pitch  = b->pitch;
    return 0;
}

int gfx2d_set_target(gfx2d_t *g, uint64_t handle) {
    if (!g) return -EINVAL;

    if (handle != GFX2D_TARGET_SCREEN) {
        gfx2d_buf_t *b = find_buf(g, handle);
        if (!b || !b->is_surface) return -EINVAL;
    }

    mvc3_ring_slot_t slot;
    memset(&slot, 0, sizeof(slot));
    slot.op                 = MVC3_OP_SET_TARGET;
    slot.u.set_target.handle = handle;

    int rc = enqueue_slot(g, &slot);
    if (rc == 0) g->target = handle;
    return rc;
}

uint64_t gfx2d_get_target(const gfx2d_t *g) {
    return g ? g->target : GFX2D_TARGET_SCREEN;
}

int gfx2d_present_surface(gfx2d_t *g, uint64_t handle,
                          uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{
    if (!g) return -EINVAL;
    gfx2d_buf_t *b = find_buf(g, handle);
    if (!b || !b->is_surface) return -EINVAL;

    if (w == 0 || h == 0) {
        x = 0; y = 0;
        w = b->width;
        h = b->height;
    }

    const uint64_t prev = g->target;

    int rc = gfx2d_set_target(g, GFX2D_TARGET_SCREEN);
    if (rc == 0)
        rc = gfx2d_blit_buf(g, handle, x, y, x, y, w, h, b->pitch, b->fmt);

    /* Restore even when the blit failed so the caller's target is unchanged. */
    if (prev != GFX2D_TARGET_SCREEN) {
        int rc2 = gfx2d_set_target(g, prev);
        if (rc == 0) rc = rc2;
    }
    if (rc != 0) return rc;

    return gfx2d_flush(g, x, y, w, h);
}

/* ── Cursor ────────────────────────────────────────────────────────── */

int gfx2d_cursor_set(gfx2d_t *g, uint32_t w, uint32_t h,
                     int32_t hot_x, int32_t hot_y,
                     const uint32_t *argb_pixels) {
    if (!g || !argb_pixels) return -EINVAL;

    uint32_t pixel_bytes = w * h * 4u;
    uint32_t total = (uint32_t)sizeof(mvc3_cursor_set_t) + pixel_bytes;
    if (total > sizeof(mvc3_cursor_set_t) + 128u * 128u * 4u) return -EINVAL;

    uint8_t *buf = (uint8_t *)malloc(total);
    if (!buf) return -ENOMEM;

    mvc3_cursor_set_t *cs = (mvc3_cursor_set_t *)buf;
    memset(cs, 0, sizeof(*cs));
    hdr_init(&cs->hdr, MVC3_CMD_CURSOR_SET, total);
    cs->w     = w;
    cs->h     = h;
    cs->hot_x = hot_x;
    cs->hot_y = hot_y;
    memcpy(buf + sizeof(mvc3_cursor_set_t), argb_pixels, pixel_bytes);

    int rc = write_full(g->fd, buf, total);
    free(buf);
    return rc;
}

int gfx2d_cursor_move(gfx2d_t *g, int32_t x, int32_t y) {
    if (!g) return -EINVAL;
    mvc3_cursor_move_t pkt;
    memset(&pkt, 0, sizeof(pkt));
    hdr_init(&pkt.hdr, MVC3_CMD_CURSOR_MOVE, sizeof(pkt));
    pkt.x = x;
    pkt.y = y;
    return write_full(g->fd, &pkt, sizeof(pkt));
}

int gfx2d_cursor_show(gfx2d_t *g, int visible) {
    if (!g) return -EINVAL;
    mvc3_cursor_show_t pkt;
    memset(&pkt, 0, sizeof(pkt));
    hdr_init(&pkt.hdr, MVC3_CMD_CURSOR_SHOW, sizeof(pkt));
    pkt.visible = visible ? 1u : 0u;
    return write_full(g->fd, &pkt, sizeof(pkt));
}

/* ── Compute ─────────────────────────────────────────────────────────── */

int gfx2d_compute_supported(gfx2d_t *g) {
    gfx2d_gpu3d_caps_t c;
    int rc = gfx2d_gpu3d_get_caps(g, &c);
    if (rc) return rc;
    return (c.flags & GPU3D_CAPF_COMPUTE) ? 1 : 0;
}

static int compute_buffer(gfx2d_t *g, uint64_t bytes, uint32_t usage,
                          uint32_t *out_handle, void **out_ptr, uint64_t *out_size) {
    if (!g || !bytes || !out_handle || !out_ptr) return -EINVAL;
    gfx2d_gpu3d_bo_desc_t d;
    memset(&d, 0, sizeof(d));
    d.size_bytes = bytes;
    d.usage = usage | GPU3D_BO_CPU_MAP;
    uint32_t h = 0;
    int rc = gfx2d_gpu3d_bo_create(g, &d, &h, NULL);
    if (rc) return rc;
    void *p = NULL;
    uint64_t sz = 0;
    rc = gfx2d_gpu3d_bo_map(g, h, &p, &sz, NULL);
    if (rc) {
        gfx2d_gpu3d_bo_destroy(g, h);
        return rc;
    }
    *out_handle = h;
    *out_ptr = p;
    if (out_size) *out_size = sz;
    return 0;
}

int gfx2d_compute_buffer_create(gfx2d_t *g, uint64_t bytes, uint32_t flags,
                                uint32_t *out_handle, void **out_ptr,
                                uint64_t *out_size) {
    return compute_buffer(g, bytes, GPU3D_BO_STORAGE | (flags & GPU3D_BO_DIRTY_TRACKED),
                          out_handle, out_ptr, out_size);
}

int gfx2d_compute_constants_create(gfx2d_t *g, uint64_t bytes, uint32_t *out_handle,
                                   void **out_ptr) {
    return compute_buffer(g, bytes, GPU3D_BO_CONSTANT, out_handle, out_ptr, NULL);
}

int gfx2d_compute_shader_create(gfx2d_t *g, const void *umcs, uint32_t bytes,
                                uint32_t *out_handle) {
    return gfx2d_gpu3d_shader_create(g, GPU3D_STAGE_COMPUTE, umcs, bytes, out_handle);
}

int gfx2d_compute_dispatch(gfx2d_t *g, const gfx2d_compute_dispatch_t *d,
                           uint64_t *out_fence) {
    if (!g || !d || !d->shader || !out_fence || !d->groups_x || !d->groups_y || !d->groups_z)
        return -EINVAL;

    uint32_t bos[GFX2D_COMPUTE_SLOTS + 1];
    uint32_t nbo = 0;
    uint32_t stream[GFX2D_COMPUTE_SLOTS * 6 + 6 + 3 + 4];
    uint32_t n = 0;

    for (uint32_t i = 0; i < GFX2D_COMPUTE_SLOTS; i++) {
        const gfx2d_compute_binding_t *b = &d->storage[i];
        if (!b->buffer) continue;
        bos[nbo] = b->buffer;
        stream[n++] = GPU3D_CMD_HDR(GPU3D_OP_SET_STORAGE_BUFFER, 6);
        stream[n++] = i;
        stream[n++] = nbo++;
        stream[n++] = b->offset;
        stream[n++] = b->size;
        stream[n++] = b->writable ? GPU3D_STORAGE_WRITE : 0u;
    }
    if (d->constants) {
        bos[nbo] = d->constants;
        stream[n++] = GPU3D_CMD_HDR(GPU3D_OP_SET_CONSTANT_BUFFER, 6);
        stream[n++] = GPU3D_STAGE_COMPUTE;
        stream[n++] = 0;
        stream[n++] = nbo++;
        stream[n++] = 0;
        stream[n++] = d->constants_size;
    }
    stream[n++] = GPU3D_CMD_HDR(GPU3D_OP_BIND_SHADER, 3);
    stream[n++] = GPU3D_STAGE_COMPUTE;
    stream[n++] = 0;
    stream[n++] = GPU3D_CMD_HDR(GPU3D_OP_DISPATCH, 4);
    stream[n++] = d->groups_x;
    stream[n++] = d->groups_y;
    stream[n++] = d->groups_z;
    return gfx2d_gpu3d_submit(g, stream, n, bos, nbo, &d->shader, 1, out_fence);
}

int gfx2d_compute_run(gfx2d_t *g, const gfx2d_compute_dispatch_t *d,
                      uint64_t timeout_ms) {
    uint64_t fence = 0;
    int rc = gfx2d_compute_dispatch(g, d, &fence);
    if (rc) return rc;
    return gfx2d_gpu3d_fence_wait(g, fence, timeout_ms);
}
