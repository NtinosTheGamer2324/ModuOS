/* Included by virtiogpu_sqrm.c. */

/* ------------------------------------------------------------------ */
/* Device initialisation (virtio 1.x spec, section 3.1.1)              */
/* ------------------------------------------------------------------ */

static void vg_set_status_bit(uint8_t bit)
{
    CC_W8(CC_DEVICE_STATUS, CC_R8(CC_DEVICE_STATUS) | bit);
}

static int vg_reset_device(void)
{
    vg_wait_t w;

    CC_W8(CC_DEVICE_STATUS, 0);
    vg_mb();

    /* Spec: the driver MUST wait for the device to read back 0. */
    vg_wait_begin(&w);
    while (CC_R8(CC_DEVICE_STATUS) != 0) {
        if (vg_wait_expired(&w, 1000)) {
            vlog(" {ERR} Device reset timed out\n");
            return -VG_ETIMEDOUT;
        }
    }
    return 0;
}

static uint64_t vg_read_device_features(void)
{
    CC_W32(CC_DEVICE_FEATURE_SELECT, 0);
    vg_mb();
    uint32_t lo = CC_R32(CC_DEVICE_FEATURE);

    CC_W32(CC_DEVICE_FEATURE_SELECT, 1);
    vg_mb();
    uint32_t hi = CC_R32(CC_DEVICE_FEATURE);

    return ((uint64_t)hi << 32) | lo;
}

static int vg_negotiate_features(void)
{
    g_dev_features = vg_read_device_features();

    vlog(" {INFO} Device features: "); vput_hex(g_dev_features); vputs("\n");

    if (!((g_dev_features >> 32) & VIRTIO_F_VERSION_1_HI)) {
        vlog(" {ERR} Device does not offer VIRTIO_F_VERSION_1 (legacy-only)\n");
        return -ENODEV;
    }

    if (g_dev_features & VIRTIO_GPU_F_VIRGL)
        vlog(" {INFO} Host offers VIRGL (3D)\n");
    if (g_dev_features & VIRTIO_GPU_F_EDID)
        vlog(" {INFO} Host offers EDID\n");

    /*
     * Accept ONLY what this driver implements: VERSION_1, plus VIRGL and
     * EDID when offered. CONTEXT_INIT stays off; in particular, a non-zero
     * context_init is rejected by hosts that did not negotiate CONTEXT_INIT.
     */
    uint32_t drv_lo = 0;
    if (g_dev_features & VIRTIO_GPU_F_VIRGL)
        drv_lo |= VIRTIO_GPU_F_VIRGL;
    if (g_dev_features & VIRTIO_GPU_F_EDID)
        drv_lo |= VIRTIO_GPU_F_EDID;
    g_has_virgl = (drv_lo & VIRTIO_GPU_F_VIRGL) != 0;
    g_has_edid  = (drv_lo & VIRTIO_GPU_F_EDID) != 0;

    CC_W32(CC_DRIVER_FEATURE_SELECT, 0);
    CC_W32(CC_DRIVER_FEATURE, drv_lo);
    CC_W32(CC_DRIVER_FEATURE_SELECT, 1);
    CC_W32(CC_DRIVER_FEATURE, VIRTIO_F_VERSION_1_HI);
    vg_mb();

    vg_set_status_bit(VIRTIO_STATUS_FEATURES_OK);
    vg_mb();

    /* The device clears FEATURES_OK if it dislikes our selection. */
    if (!(CC_R8(CC_DEVICE_STATUS) & VIRTIO_STATUS_FEATURES_OK)) {
        vlog(" {ERR} Device rejected feature selection\n");
        g_has_virgl = 0;
        g_has_edid  = 0;
        return -ENODEV;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* Virtqueues                                                          */
/* ------------------------------------------------------------------ */

static int vq_setup(vq_t *q, uint16_t index, uint16_t want)
{
    vg_zero(q, sizeof(*q));
    q->index = index;

    CC_W16(CC_QUEUE_SELECT, index);
    vg_mb();

    uint16_t max = CC_R16(CC_QUEUE_SIZE);
    if (max == 0) {
        vlog(" {ERR} Queue "); vput_dec(index); vputs(" not available\n");
        return -ENODEV;
    }
    if (CC_R16(CC_QUEUE_ENABLE)) {
        vlog(" {ERR} Queue "); vput_dec(index); vputs(" already enabled\n");
        return -EBUSY;
    }

    uint16_t size = (max < want) ? max : want;
    if (size & (size - 1)) {                       /* must be a power of two */
        vlog(" {ERR} Queue size not a power of two\n");
        return -EINVAL;
    }

    /* Layout: [desc 16*N][avail 6+2N][pad to 4][used 6+8N] */
    uint32_t desc_off  = 0;
    uint32_t avail_off = desc_off + 16u * size;
    uint32_t used_off  = align_up_u32(avail_off + 6u + 2u * size, 4);
    uint32_t total     = used_off + 6u + 8u * size;

    if (g_api->dma_alloc(&q->mem, total, 4096) != 0 || !q->mem.virt) {
        vlog(" {ERR} dma_alloc for virtqueue failed\n");
        return -ENOMEM;
    }
    vg_zero(q->mem.virt, q->mem.size);

    uint8_t *base = (uint8_t *)q->mem.virt;
    q->size      = size;
    q->desc      = (volatile vq_desc_t *)(base + desc_off);
    q->avail     = (volatile uint16_t *)(base + avail_off);
    q->used      = (volatile uint16_t *)(base + used_off);
    q->used_ring = (volatile vq_used_elem_t *)(base + used_off + 4);

    /* We poll for completions; never let the device raise INTx at us. */
    q->avail[0] = VIRTQ_AVAIL_F_NO_INTERRUPT;

    uint64_t desc_pa  = q->mem.phys + desc_off;
    uint64_t avail_pa = q->mem.phys + avail_off;
    uint64_t used_pa  = q->mem.phys + used_off;

    CC_W16(CC_QUEUE_SIZE, size);
    CC_W16(CC_QUEUE_MSIX_VECTOR, VIRTIO_MSI_NO_VECTOR);
    CC_W32(CC_QUEUE_DESC_LO,   (uint32_t)desc_pa);
    CC_W32(CC_QUEUE_DESC_HI,   (uint32_t)(desc_pa >> 32));
    CC_W32(CC_QUEUE_DRIVER_LO, (uint32_t)avail_pa);
    CC_W32(CC_QUEUE_DRIVER_HI, (uint32_t)(avail_pa >> 32));
    CC_W32(CC_QUEUE_DEVICE_LO, (uint32_t)used_pa);
    CC_W32(CC_QUEUE_DEVICE_HI, (uint32_t)(used_pa >> 32));

    /* Where to ring the doorbell: notify_base + queue_notify_off * multiplier */
    uint16_t noff = CC_R16(CC_QUEUE_NOTIFY_OFF);
    uint64_t nrel = (uint64_t)noff * notify_off_multiplier;
    if (nrel + 2 > cap_notify.length) {
        vlog(" {ERR} Queue notify address outside notify region\n");
        return -EINVAL;
    }
    q->notify_addr = g_notify + nrel;

    vg_mb();
    CC_W16(CC_QUEUE_ENABLE, 1);
    vg_mb();

    q->ready = 1;

    vlog(" {INFO} Queue "); vput_dec(index);
    vputs(": size="); vput_dec(size);
    vputs(" (device max "); vput_dec(max);
    vputs(") notify_off="); vput_dec(noff);
    vputs("\n");
    return 0;
}

/* ------------------------------------------------------------------ */
/* Command submission on controlq (synchronous / polled)               */
/* ------------------------------------------------------------------ */

/*
 * flush() runs from console output, which can happen inside an interrupt
 * handler. Interrupts therefore stay off while the lock is held, otherwise
 * an IRQ that prints on the same CPU would spin on its own lock forever.
 * The spin is bounded so that panic() cannot hang behind a stuck holder.
 */
#define VG_LOCK_SPINS 50000000u

static inline uint64_t vg_irq_save(void)
{
    uint64_t flags;
    __asm__ volatile("pushfq; popq %0; cli" : "=r"(flags) :: "memory");
    return flags;
}

static inline void vg_irq_restore(uint64_t flags)
{
    if (flags & (1u << 9))                 /* IF was set */
        __asm__ volatile("sti" ::: "memory");
}

static int vg_ctrl_lock(uint64_t *flags)
{
    *flags = vg_irq_save();
    for (uint32_t i = 0; i < VG_LOCK_SPINS; i++) {
        if (!__sync_lock_test_and_set(&g_ctrl_lock, 1))
            return 0;
        vg_cpu_relax();
    }
    vg_irq_restore(*flags);
    return -EBUSY;
}

static void vg_ctrl_unlock(uint64_t flags)
{
    __sync_lock_release(&g_ctrl_lock);
    vg_irq_restore(flags);
}

/* ------------------------------------------------------------------ */
/* controlq profiling: serial only, never touches the display          */
/*                                                                     */
/* Every VG_PROF_EVERY commands, one line is written to COM1 with the   */
/* count, average and worst wait per command kind, and the share of     */
/* wall time spent waiting on the host. Build with -DVG_PROF=0 or put   */
/* #define VG_PROF 0 at the top of virtiogpu_sqrm.c to remove it.       */
/* ------------------------------------------------------------------ */
#ifndef VG_PROF
#define VG_PROF 0
#endif

#if VG_PROF
#define VG_PROF_EVERY  512u
#define VG_PROF_KINDS  6u

typedef struct { uint32_t n; uint64_t sum, max; } vg_prof_t;

static vg_prof_t g_vgp[VG_PROF_KINDS];
static vg_prof_t g_vgp_snap[VG_PROF_KINDS];
static uint64_t  g_vgp_tsc0, g_vgp_ms0, g_vgp_wait;
static uint64_t  g_vgp_snap_tsc, g_vgp_snap_ms, g_vgp_snap_wait;
static uint32_t  g_vgp_cmds;

static inline uint64_t vg_rdtsc(void)
{
    uint32_t lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}

static uint32_t vg_prof_kind(const void *req)
{
    const vg_ctrl_hdr_t *h = (const vg_ctrl_hdr_t *)req;
    switch (h->type) {
    case VIRTIO_GPU_CMD_RESOURCE_FLUSH:         return 0;
    case VIRTIO_GPU_CMD_TRANSFER_TO_HOST_3D:    return 1;
    case VIRTIO_GPU_CMD_TRANSFER_FROM_HOST_3D:  return 2;
    case VIRTIO_GPU_CMD_SUBMIT_3D:
        return (h->flags & VIRTIO_GPU_FLAG_FENCE) ? 4u : 3u;
    default:                                    return 5;
    }
}

/* Called with the controlq lock held. Returns 1 when a report is ready. */
static int vg_prof_note(uint32_t kind, uint64_t cycles)
{
    uint64_t tsc_now = vg_rdtsc();
    if (!g_vgp_cmds) {
        g_vgp_tsc0 = tsc_now - cycles;
        g_vgp_ms0  = g_api->ticks_to_ms(g_api->get_system_ticks());
    }
    g_vgp[kind].n++;
    g_vgp[kind].sum += cycles;
    if (cycles > g_vgp[kind].max) g_vgp[kind].max = cycles;
    g_vgp_wait += cycles;

    if (++g_vgp_cmds < VG_PROF_EVERY) return 0;

    for (uint32_t i = 0; i < VG_PROF_KINDS; i++) {
        g_vgp_snap[i] = g_vgp[i];
        g_vgp[i].n = 0; g_vgp[i].sum = 0; g_vgp[i].max = 0;
    }
    g_vgp_snap_tsc  = tsc_now - g_vgp_tsc0;
    g_vgp_snap_ms   = g_api->ticks_to_ms(g_api->get_system_ticks()) - g_vgp_ms0;
    g_vgp_snap_wait = g_vgp_wait;
    g_vgp_wait = 0;
    g_vgp_cmds = 0;
    return 1;
}

/* Serial output only (vlog -> COM1), so it cannot re-enter the controlq. */
static void vg_prof_print(void)
{
    static const char *const name[VG_PROF_KINDS] = {
        "flush", "to_host", "from_host", "submit", "submit_fenced", "other"
    };
    uint64_t ms = g_vgp_snap_ms;
    if (!ms || !g_vgp_snap_tsc) return;
    uint64_t per_ms = g_vgp_snap_tsc / ms;          /* TSC cycles per ms */
    if (!per_ms) return;

    vlog(" {PROF} controlq ");
    vput_dec((uint32_t)ms); vputs("ms, waiting ");
    vput_dec((uint32_t)(g_vgp_snap_wait * 100u / g_vgp_snap_tsc));
    vputs("% of wall time\n");

    for (uint32_t i = 0; i < VG_PROF_KINDS; i++) {
        const vg_prof_t *k = &g_vgp_snap[i];
        if (!k->n) continue;
        vlog(" {PROF}   "); vputs(name[i]);
        vputs(": n="); vput_dec(k->n);
        vputs(" avg="); vput_dec((uint32_t)(k->sum / k->n * 1000u / per_ms));
        vputs("us max="); vput_dec((uint32_t)(k->max * 1000u / per_ms));
        vputs("us\n");
    }
}
#endif /* VG_PROF */

/*
 * Submit one request and wait for the response.
 *
 * Commands are a 2-descriptor chain [0] request -> [1] response, or a
 * 3-descriptor chain [0] request -> [1] extra device-readable payload ->
 * [2] response. SUBMIT_3D needs the extra descriptor because its VirGL
 * stream lives in guest memory outside the fixed request header. Only one
 * command is in flight at a time, so descriptors 0..2 are reused and the
 * avail ring head is always 0.
 *
 * Returns 0 on transport success (inspect the response header for the GPU
 * status), or a negative errno. After a timeout the device may still write
 * into our buffers, so the queue is wedged and every later call fails fast.
 */
static int vg_cmd_ext(const void *req, uint32_t req_len,
                      uint64_t extra_pa, uint32_t extra_len,
                      void *resp, uint32_t resp_cap, uint32_t *out_resp_len)
{
    vq_t *q = &g_ctrlq;
    int rc = 0;

    if (!q->ready || !g_cmd_buf.virt) return -ENODEV;
    if (!req || !resp || req_len == 0 || req_len > VG_REQ_MAX ||
        resp_cap < sizeof(vg_ctrl_hdr_t) || resp_cap > VG_RESP_MAX)
        return -EINVAL;
    if (extra_len != 0 && extra_pa == 0)
        return -EINVAL;

    uint64_t irqf;
    if (vg_ctrl_lock(&irqf) != 0) return -EBUSY;

    if (g_ctrl_wedged) {
        vg_ctrl_unlock(irqf);
        return -EIO;
    }

    uint8_t *req_va  = (uint8_t *)g_cmd_buf.virt;
    uint8_t *resp_va = req_va + VG_REQ_MAX;
    uint64_t req_pa  = g_cmd_buf.phys;
    uint64_t resp_pa = g_cmd_buf.phys + VG_REQ_MAX;

    vg_copy(req_va, req, req_len);
    vg_zero(resp_va, resp_cap);

    q->desc[0].addr  = req_pa;
    q->desc[0].len   = req_len;
    q->desc[0].flags = VIRTQ_DESC_F_NEXT;
    q->desc[0].next  = 1;

    if (extra_len != 0) {
        q->desc[1].addr  = extra_pa;
        q->desc[1].len   = extra_len;
        q->desc[1].flags = VIRTQ_DESC_F_NEXT;
        q->desc[1].next  = 2;

        q->desc[2].addr  = resp_pa;
        q->desc[2].len   = resp_cap;
        q->desc[2].flags = VIRTQ_DESC_F_WRITE;
        q->desc[2].next  = 0;
    } else {
        q->desc[1].addr  = resp_pa;
        q->desc[1].len   = resp_cap;
        q->desc[1].flags = VIRTQ_DESC_F_WRITE;
        q->desc[1].next  = 0;
    }

    /* Publish: ring entry first, then idx, then doorbell. */
    q->avail[2 + (q->avail_shadow & (q->size - 1))] = 0;   /* head = desc 0 */
    vg_mb();
    q->avail_shadow++;
    q->avail[1] = q->avail_shadow;
    vg_mb();

    *(volatile uint16_t *)q->notify_addr = q->index;
    vg_mb();

    vg_wait_t w;
#if VG_PROF
    int prof_report = 0;
    uint64_t prof_t0 = vg_rdtsc();
#endif
    vg_wait_begin(&w);
    /* Wait while the device has produced nothing new (used idx == ours). */
    while (q->used[1] == q->last_used) {
        if (vg_wait_expired(&w, 2000)) {
            g_ctrl_wedged = 1;
            vg_ctrl_unlock(irqf);
            vlog(" {ERR} controlq command timed out\n");
            return -VG_ETIMEDOUT;
        }
    }
    vg_mb();
#if VG_PROF
    prof_report = vg_prof_note(vg_prof_kind(req), vg_rdtsc() - prof_t0);
#endif

    uint32_t written = q->used_ring[q->last_used & (q->size - 1)].len;
    q->last_used++;

    /* Reading ISR acks any latched INTx condition (read-to-clear). */
    (void)MMIO8(g_isr, 0);

    if (written < sizeof(vg_ctrl_hdr_t) || written > resp_cap) {
        /* Device wrote a nonsense length; do not trust the buffer. */
        rc = -EIO;
    } else {
        vg_copy(resp, resp_va, written);
        if (out_resp_len) *out_resp_len = written;
    }

    vg_ctrl_unlock(irqf);
#if VG_PROF
    if (prof_report) vg_prof_print();
#endif
    return rc;
}

static int vg_cmd(const void *req, uint32_t req_len,
                  void *resp, uint32_t resp_cap, uint32_t *out_resp_len)
{
    return vg_cmd_ext(req, req_len, 0, 0, resp, resp_cap, out_resp_len);
}

/*
 * Convenience for the many commands that return only a header
 * (RESP_OK_NODATA / an error code). Returns 0 on RESP_OK_NODATA,
 * -EIO on a GPU-level error, or a transport errno.
 */
static int vg_cmd_nodata_ext(const void *req, uint32_t req_len,
                             uint64_t extra_pa, uint32_t extra_len)
{
    vg_ctrl_hdr_t resp;
    uint32_t got = 0;
    int rc = vg_cmd_ext(req, req_len, extra_pa, extra_len,
                        &resp, sizeof(resp), &got);
    if (rc != 0) return rc;
    if (resp.type != VIRTIO_GPU_RESP_OK_NODATA) {
        vlog(" {ERR} GPU command failed, resp type="); vput_hex(resp.type); vputs("\n");
        return -EIO;
    }
    return 0;
}

static int vg_cmd_nodata(const void *req, uint32_t req_len)
{
    return vg_cmd_nodata_ext(req, req_len, 0, 0);
}

/* ------------------------------------------------------------------ */
/* First real GPU command: GET_DISPLAY_INFO                            */
/* ------------------------------------------------------------------ */

static int vg_get_display_info(void)
{
    vg_ctrl_hdr_t req;
    vg_resp_display_info_t resp;
    uint32_t got = 0;

    vg_zero(&req, sizeof(req));
    req.type = VIRTIO_GPU_CMD_GET_DISPLAY_INFO;

    int rc = vg_cmd(&req, sizeof(req), &resp, sizeof(resp), &got);
    if (rc != 0) return rc;

    if (resp.hdr.type != VIRTIO_GPU_RESP_OK_DISPLAY_INFO) {
        vlog(" {ERR} GET_DISPLAY_INFO failed, resp type=");
        vput_hex(resp.hdr.type); vputs("\n");
        return -EIO;
    }

    uint32_t n = g_num_scanouts ? g_num_scanouts : VIRTIO_GPU_MAX_SCANOUTS;
    if (n > VIRTIO_GPU_MAX_SCANOUTS) n = VIRTIO_GPU_MAX_SCANOUTS;

    int have = 0;
    for (uint32_t i = 0; i < n; i++) {
        const vg_display_one_t *m = &resp.pmodes[i];
        vlog(" {INFO} Scanout "); vput_dec(i);
        if (!m->enabled) { vputs(": disabled\n"); continue; }
        vputs(": "); vput_dec(m->r.width); vputs("x"); vput_dec(m->r.height);
        vputs(" @ ("); vput_dec(m->r.x); vputs(","); vput_dec(m->r.y); vputs(")\n");

        if (!have && m->r.width && m->r.height) {
            g_scanout_id = i;
            g_scanout_w  = m->r.width;
            g_scanout_h  = m->r.height;
            have = 1;
        }
    }

    if (!have) {
        vlog(" {WARN} Host reports no enabled scanout\n");
        return -ENODEV;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* Shared request helpers and resources                                */
/* ------------------------------------------------------------------ */

static void vg_hdr_init(vg_ctrl_hdr_t *hdr, uint32_t type)
{
    vg_zero(hdr, sizeof(*hdr));
    hdr->type = type;
}

static void vg_rect_set(vg_rect_t *r, uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{
    r->x = x; r->y = y; r->width = w; r->height = h;
}

static int vg_resource_attach(uint32_t resource_id, uint64_t addr, uint32_t length)
{
    vg_attach_backing_t a;
    vg_hdr_init(&a.hdr, VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING);
    a.resource_id = resource_id;
    a.nr_entries  = 1;
    a.addr        = addr;
    a.length      = length;
    a.padding     = 0;
    return vg_cmd_nodata(&a, sizeof(a));
}

static int vg_resource_detach(uint32_t resource_id)
{
    vg_resource_detach_t d;
    vg_hdr_init(&d.hdr, VIRTIO_GPU_CMD_RESOURCE_DETACH_BACKING);
    d.resource_id = resource_id;
    d.padding     = 0;
    return vg_cmd_nodata(&d, sizeof(d));
}

static int vg_resource_unref(uint32_t resource_id)
{
    vg_resource_unref_t u;
    vg_hdr_init(&u.hdr, VIRTIO_GPU_CMD_RESOURCE_UNREF);
    u.resource_id = resource_id;
    u.padding     = 0;
    return vg_cmd_nodata(&u, sizeof(u));
}

static int vg_device_init(void)
{
    int rc;

    if ((rc = vg_reset_device()) != 0) return rc;

    vg_set_status_bit(VIRTIO_STATUS_ACKNOWLEDGE);
    vg_set_status_bit(VIRTIO_STATUS_DRIVER);

    if ((rc = vg_negotiate_features()) != 0) return rc;

    /* Device-specific config */
    if (g_devcfg) {
        g_num_scanouts = MMIO32(g_devcfg, VGCFG_NUM_SCANOUTS);
        g_num_capsets  = MMIO32(g_devcfg, VGCFG_NUM_CAPSETS);
        vlog(" {INFO} num_scanouts="); vput_dec(g_num_scanouts);
        vputs(" num_capsets="); vput_dec(g_num_capsets); vputs("\n");
    } else {
        vlog(" {WARN} No device config region; assuming 1 scanout\n");
        g_num_scanouts = 1;
    }

    if (CC_R16(CC_NUM_QUEUES) < 2) {
        vlog(" {ERR} Device exposes fewer than 2 queues\n");
        return -ENODEV;
    }

    /* Keep config-change interrupts off too (polled driver). */
    CC_W16(CC_CONFIG_MSIX_VECTOR, VIRTIO_MSI_NO_VECTOR);

    if (g_api->dma_alloc(&g_cmd_buf, VG_REQ_MAX + VG_RESP_MAX, 4096) != 0 ||
        !g_cmd_buf.virt) {
        vlog(" {ERR} dma_alloc for command buffer failed\n");
        vg_zero(&g_cmd_buf, sizeof(g_cmd_buf));
        return -ENOMEM;
    }
    vg_zero(g_cmd_buf.virt, g_cmd_buf.size);

    if ((rc = vq_setup(&g_ctrlq,   VG_QUEUE_CONTROL, VG_QUEUE_WANT)) != 0) return rc;
    if ((rc = vq_setup(&g_cursorq, VG_QUEUE_CURSOR,  VG_QUEUE_WANT)) != 0) return rc;

    /* All queues configured: the device may now start processing. */
    vg_set_status_bit(VIRTIO_STATUS_DRIVER_OK);
    vg_mb();

    uint8_t st = CC_R8(CC_DEVICE_STATUS);
    if (st & (VIRTIO_STATUS_NEEDS_RESET | VIRTIO_STATUS_FAILED)) {
        vlog(" {ERR} Device refused DRIVER_OK, status=");
        vput_hex(st); vputs("\n");
        return -EIO;
    }
    vlog(" {INFO} Device is live, status="); vput_hex(st); vputs("\n");
    return 0;
}