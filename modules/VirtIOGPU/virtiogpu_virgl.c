/* Included by virtiogpu_sqrm.c. */
/* ------------------------------------------------------------------ */
/* VirGL: capset discovery, context and 3D command transport           */
/* ------------------------------------------------------------------ */

typedef struct {
    uint32_t resource_id;
    uint32_t target, format, bind;
    uint32_t width, height, depth;
    uint32_t array_size, last_level, nr_samples;
    uint32_t flags;
} vg_res3d_desc_t;

static int vg_virgl_capsets(void)
{
    uint32_t n = g_num_capsets;
    if (n > 64u) n = 64u;
    if (!n) {
        vlog(" {WARN} Host offers VIRGL but reports no capsets\n");
        return 0;
    }

    for (uint32_t i = 0; i < n; i++) {
        vg_get_capset_info_t req;
        vg_resp_capset_info_t resp;
        uint32_t got = 0;

        vg_hdr_init(&req.hdr, VIRTIO_GPU_CMD_GET_CAPSET_INFO);
        req.capset_index = i;
        req.padding      = 0;
        vg_zero(&resp, sizeof(resp));

        int rc = vg_cmd(&req, sizeof(req), &resp, sizeof(resp), &got);
        if (rc != 0) return rc;
        if (resp.hdr.type != VIRTIO_GPU_RESP_OK_CAPSET_INFO ||
            got < sizeof(resp)) {
            vlog(" {WARN} GET_CAPSET_INFO "); vput_dec(i);
            vputs(" failed, resp type="); vput_hex(resp.hdr.type); vputs("\n");
            continue;
        }

        vlog(" {INFO} Capset "); vput_dec(i);
        vputs(": id="); vput_dec(resp.capset_id);
        vputs(" version="); vput_dec(resp.capset_max_version);
        vputs(" size="); vput_dec(resp.capset_max_size);
        vputs("\n");

        /* Prefer VIRGL2 when the host exposes both protocol capsets. */
        if (resp.capset_id == VIRTIO_GPU_CAPSET_VIRGL2 ||
            (resp.capset_id == VIRTIO_GPU_CAPSET_VIRGL &&
             g_virgl_capset_id != VIRTIO_GPU_CAPSET_VIRGL2)) {
            g_virgl_capset_id          = resp.capset_id;
            g_virgl_capset_max_version = resp.capset_max_version;
            g_virgl_capset_max_size    = resp.capset_max_size;
        }
    }
    return 0;
}

static void vg_virgl_capset_get(void)
{
    if (!g_virgl_capset_id || !g_virgl_capset_max_size) return;
    if (g_virgl_capset_max_size > VG_CAPSET_MAX) {
        vlog(" {INFO} Capset payload "); vput_dec(g_virgl_capset_max_size);
        vputs(" bytes exceeds buffer; not cached\n");
        return;
    }

    vg_get_capset_t req;
    vg_hdr_init(&req.hdr, VIRTIO_GPU_CMD_GET_CAPSET);
    req.capset_id      = g_virgl_capset_id;
    req.capset_version = g_virgl_capset_max_version;

    uint32_t resp_cap = (uint32_t)sizeof(vg_ctrl_hdr_t) +
                        g_virgl_capset_max_size;
    uint32_t got = 0;
    int rc = vg_cmd(&req, sizeof(req), g_virgl_capset, resp_cap, &got);
    if (rc != 0) {
        vlog(" {WARN} GET_CAPSET failed\n");
        return;
    }

    const vg_ctrl_hdr_t *h = (const vg_ctrl_hdr_t *)g_virgl_capset;
    if (h->type != VIRTIO_GPU_RESP_OK_CAPSET) {
        vlog(" {WARN} GET_CAPSET rejected, resp type=");
        vput_hex(h->type); vputs("\n");
        return;
    }
    g_virgl_capset_data_len = got - (uint32_t)sizeof(vg_ctrl_hdr_t);
    vlog(" {INFO} Capset payload "); vput_dec(g_virgl_capset_data_len);
    vputs(" bytes\n");
}

static int vg_virgl_ctx_create(uint32_t ctx_id, const char *name)
{
    vg_ctx_create_t c;
    vg_hdr_init(&c.hdr, VIRTIO_GPU_CMD_CTX_CREATE);
    c.hdr.ctx_id  = ctx_id;
    c.nlen        = 0;
    c.context_init = 0;         /* CONTEXT_INIT was not negotiated */
    vg_zero(c.debug_name, sizeof(c.debug_name));

    if (name) {
        uint32_t i = 0;
        while (name[i] && i < (uint32_t)sizeof(c.debug_name)) {
            c.debug_name[i] = name[i];
            i++;
        }
        c.nlen = i;
    }
    return vg_cmd_nodata(&c, sizeof(c));
}

static int vg_virgl_ctx_destroy(uint32_t ctx_id)
{
    vg_ctrl_hdr_t h;
    vg_hdr_init(&h, VIRTIO_GPU_CMD_CTX_DESTROY);
    h.ctx_id = ctx_id;
    return vg_cmd_nodata(&h, sizeof(h));
}

static int vg_virgl_ctx_resource(uint32_t type, uint32_t ctx_id,
                                 uint32_t resource_id)
{
    vg_ctx_resource_t c;
    vg_hdr_init(&c.hdr, type);
    c.hdr.ctx_id  = ctx_id;
    c.resource_id = resource_id;
    c.padding     = 0;
    return vg_cmd_nodata(&c, sizeof(c));
}

static int vg_virgl_resource_create_3d(const vg_res3d_desc_t *d)
{
    if (!d) return -EINVAL;

    vg_resource_create_3d_t c;
    vg_hdr_init(&c.hdr, VIRTIO_GPU_CMD_RESOURCE_CREATE_3D);
    c.resource_id = d->resource_id;
    c.target      = d->target;
    c.format      = d->format;
    c.bind        = d->bind;
    c.width       = d->width;
    c.height      = d->height;
    c.depth       = d->depth;
    c.array_size  = d->array_size;
    c.last_level  = d->last_level;
    c.nr_samples  = d->nr_samples;
    c.flags       = d->flags;
    c.padding     = 0;
    return vg_cmd_nodata(&c, sizeof(c));
}

static int vg_virgl_transfer_3d(uint32_t type, uint32_t ctx_id,
                                uint32_t resource_id, const vg_box_t *box,
                                uint64_t offset, uint32_t level,
                                uint32_t stride, uint32_t layer_stride)
{
    if (!box) return -EINVAL;

    vg_transfer_host_3d_t t;
    vg_hdr_init(&t.hdr, type);
    t.hdr.ctx_id     = ctx_id;
    t.box.x          = box->x;
    t.box.y          = box->y;
    t.box.z          = box->z;
    t.box.w          = box->w;
    t.box.h          = box->h;
    t.box.d          = box->d;
    t.offset         = offset;
    t.resource_id    = resource_id;
    t.level          = level;
    t.stride         = stride;
    t.layer_stride   = layer_stride;
    return vg_cmd_nodata(&t, sizeof(t));
}

static uint32_t g_virgl_fence_seq;

static uint32_t vg_virgl_fence_id(void)
{
    uint32_t id = __sync_add_and_fetch(&g_virgl_fence_seq, 1u);
    if (!id)
        id = __sync_add_and_fetch(&g_virgl_fence_seq, 1u);
    return id;
}

static int vg_virgl_submit_3d_ex(uint32_t ctx_id, uint64_t stream_pa,
                                 uint32_t stream_len, int fence)
{
    if (!stream_pa || !stream_len || (stream_len & 3u)) return -EINVAL;

    vg_cmd_submit_t s;
    vg_hdr_init(&s.hdr, VIRTIO_GPU_CMD_SUBMIT_3D);
    s.hdr.ctx_id = ctx_id;
    if (fence) {
        s.hdr.flags    = VIRTIO_GPU_FLAG_FENCE;
        s.hdr.fence_id = vg_virgl_fence_id();
    }
    s.size       = stream_len;
    s.padding    = 0;
    return vg_cmd_nodata_ext(&s, sizeof(s), stream_pa, stream_len);
}

static int vg_virgl_submit_3d(uint32_t ctx_id, uint64_t stream_pa,
                              uint32_t stream_len)
{
    return vg_virgl_submit_3d_ex(ctx_id, stream_pa, stream_len, 0);
}

/* The controlq command completes only after the host GPU fence signals. */
static int vg_virgl_submit_3d_fenced(uint32_t ctx_id, uint64_t stream_pa,
                                     uint32_t stream_len)
{
    return vg_virgl_submit_3d_ex(ctx_id, stream_pa, stream_len, 1);
}

/*
 * Exercise every 3D command path once with a tiny render-target texture and
 * a NOP stream. A failure is reported but leaves the 2D display usable; the
 * backing is only freed if the host dropped its reference to it.
 */
static void vg_virgl_probe(uint32_t ctx_id)
{
    dma_buffer_t mem;
    vg_zero(&mem, sizeof(mem));
    if (g_api->dma_alloc(&mem, VG_VIRGL_PROBE_BUF, 4096) != 0 ||
        !mem.virt || mem.size < VG_VIRGL_PROBE_BUF) {
        if (mem.virt) g_api->dma_free(&mem);
        vlog(" {WARN} VirGL probe: dma_alloc failed\n");
        return;
    }
    vg_zero(mem.virt, mem.size);

    uint32_t nop = VIRGL_CMD0(VIRGL_CCMD_NOP, 0, 0);
    vg_copy((uint8_t *)mem.virt + VG_VIRGL_STREAM_OFF, &nop, sizeof(nop));
    vg_mb();

    vg_res3d_desc_t d;
    vg_zero(&d, sizeof(d));
    d.resource_id = VG_VIRGL_PROBE_RES_ID;
    d.target      = VIRGL_TARGET_TEXTURE_2D;
    d.format      = VIRTIO_GPU_FORMAT_B8G8R8A8_UNORM;
    d.bind        = VIRGL_BIND_RENDER_TARGET | VIRGL_BIND_SAMPLER_VIEW;
    d.width       = VG_VIRGL_PROBE_DIM;
    d.height      = VG_VIRGL_PROBE_DIM;
    d.depth       = 1;
    d.array_size  = 1;
    d.last_level  = 0;
    d.nr_samples  = 0;
    d.flags       = 0;

    int created = 0, backing = 0, ctx_attached = 0;
    int rc = vg_virgl_resource_create_3d(&d);
    if (rc == 0) {
        created = 1;
        rc = vg_resource_attach(VG_VIRGL_PROBE_RES_ID, mem.phys,
                                VG_VIRGL_PROBE_BYTES);
        if (rc == 0) {
            backing = 1;
            rc = vg_virgl_ctx_resource(VIRTIO_GPU_CMD_CTX_ATTACH_RESOURCE,
                                       ctx_id, VG_VIRGL_PROBE_RES_ID);
            if (rc == 0) {
                ctx_attached = 1;
                vg_box_t box;
                box.x = 0; box.y = 0; box.z = 0;
                box.w = VG_VIRGL_PROBE_DIM;
                box.h = VG_VIRGL_PROBE_DIM;
                box.d = 1;
                uint32_t stride = VG_VIRGL_PROBE_DIM * 4u;
                rc = vg_virgl_transfer_3d(VIRTIO_GPU_CMD_TRANSFER_TO_HOST_3D,
                                          ctx_id, VG_VIRGL_PROBE_RES_ID,
                                          &box, 0, 0, stride, 0);
                if (rc == 0)
                    rc = vg_virgl_transfer_3d(VIRTIO_GPU_CMD_TRANSFER_FROM_HOST_3D,
                                              ctx_id, VG_VIRGL_PROBE_RES_ID,
                                              &box, 0, 0, stride, 0);
                if (rc == 0)
                    rc = vg_virgl_submit_3d(ctx_id,
                                            mem.phys + VG_VIRGL_STREAM_OFF,
                                            (uint32_t)sizeof(nop));
            }
        }
    }

    if (rc == 0) {
        vlog(" {INFO} VirGL 3D command path verified\n");
    } else {
        vlog(" {WARN} VirGL probe failed, rc=");
        if (rc < 0) { vputs("-"); vput_dec((uint32_t)(-rc)); }
        else vput_dec((uint32_t)rc);
        vputs("\n");
    }

    int can_free = !backing;
    if (ctx_attached)
        (void)vg_virgl_ctx_resource(VIRTIO_GPU_CMD_CTX_DETACH_RESOURCE,
                                    ctx_id, VG_VIRGL_PROBE_RES_ID);
    if (backing && vg_resource_detach(VG_VIRGL_PROBE_RES_ID) == 0)
        can_free = 1;
    if (created)
        (void)vg_resource_unref(VG_VIRGL_PROBE_RES_ID);
    if (can_free) {
        g_api->dma_free(&mem);
    } else {
        vlog(" {WARN} VirGL probe backing left allocated\n");
    }
}

static void vg_virgl_init(void)
{
    if (!g_has_virgl) return;

    if (vg_virgl_capsets() != 0) {
        vlog(" {WARN} VirGL capset query failed; 2D only\n");
        return;
    }
    if (!g_virgl_capset_id) {
        vlog(" {WARN} Host offers VIRGL but no VirGL capset\n");
        return;
    }

    vg_virgl_capset_get();

    if (vg_virgl_ctx_create(VG_VIRGL_CTX_ID, "moduos") != 0) {
        vlog(" {WARN} VirGL context create failed; 2D only\n");
        return;
    }
    g_virgl_ctx_id = VG_VIRGL_CTX_ID;

    vlog(" {INFO} VirGL context "); vput_dec(g_virgl_ctx_id);
    vputs(" ready, capset "); vput_dec(g_virgl_capset_id);
    vputs(" version "); vput_dec(g_virgl_capset_max_version);
    vputs(" data "); vput_dec(g_virgl_capset_data_len);
    vputs(" bytes\n");

    vg_virgl_probe(g_virgl_ctx_id);
}
