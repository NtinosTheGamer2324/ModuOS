/* Included by virtiogpu_sqrm.c. */

/* ------------------------------------------------------------------ */
/* 2D pipeline: resource -> backing -> scanout                         */
/* ------------------------------------------------------------------ */

static int vg_display_lock(uint64_t *flags)
{
    *flags = vg_irq_save();
    for (uint32_t i = 0; i < VG_LOCK_SPINS; i++) {
        if (!__sync_lock_test_and_set(&g_display_lock, 1))
            return 0;
        vg_cpu_relax();
    }
    vg_irq_restore(*flags);
    return -EBUSY;
}

static void vg_display_unlock(uint64_t flags)
{
    __sync_lock_release(&g_display_lock);
    vg_irq_restore(flags);
}

static int vg_resource_flush_rect(uint32_t resource_id,
                                  uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{
    vg_resource_flush_t f;
    vg_hdr_init(&f.hdr, VIRTIO_GPU_CMD_RESOURCE_FLUSH);
    vg_rect_set(&f.r, x, y, w, h);
    f.resource_id = resource_id;
    f.padding     = 0;
    return vg_cmd_nodata(&f, sizeof(f));
}

/* Copy a rectangle from guest backing into the host resource, then present. */
static int vg_present_resource(uint32_t resource_id, uint32_t pitch,
                               uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{
    vg_transfer_2d_t t;
    vg_hdr_init(&t.hdr, VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D);
    vg_rect_set(&t.r, x, y, w, h);
    t.offset      = (uint64_t)y * pitch + (uint64_t)x * 4u;
    t.resource_id = resource_id;
    t.padding     = 0;
    int rc = vg_cmd_nodata(&t, sizeof(t));
    if (rc != 0) return rc;
    return vg_resource_flush_rect(resource_id, x, y, w, h);
}

static int vg_fb_ctx_attach(uint32_t id)
{
    if (!g_virgl_ctx_id) return 0;
    return vg_virgl_ctx_resource(VIRTIO_GPU_CMD_CTX_ATTACH_RESOURCE,
                                 g_virgl_ctx_id, id);
}

static void vg_fb_ctx_detach(uint32_t id)
{
    if (!g_virgl_ctx_id || !id) return;
    (void)vg_virgl_ctx_resource(VIRTIO_GPU_CMD_CTX_DETACH_RESOURCE,
                                g_virgl_ctx_id, id);
}

static uint32_t vg_alloc_resource_id(void)
{
    uint32_t id = g_next_resource_id;
    if (id < VG_FIRST_DYNAMIC_ID) id = VG_FIRST_DYNAMIC_ID;
    g_next_resource_id = id + 1u;
    if (g_next_resource_id < VG_FIRST_DYNAMIC_ID)
        g_next_resource_id = VG_FIRST_DYNAMIC_ID;
    return id;
}

static void vg_fb_set(framebuffer_t *fb, const dma_buffer_t *mem,
                      uint32_t w, uint32_t h, uint32_t pitch)
{
    fb->addr            = mem->virt;
    fb->phys_addr       = mem->phys;
    fb->size_bytes      = mem->size;
    fb->width           = w;
    fb->height          = h;
    fb->pitch           = pitch;
    fb->bpp             = 32;
    fb->fmt             = FB_FMT_XRGB8888;
    fb->red_pos         = 16; fb->red_mask_size   = 8;
    fb->green_pos       = 8;  fb->green_mask_size = 8;
    fb->blue_pos        = 0;  fb->blue_mask_size  = 8;
}

static void vg_release_backing(uint32_t id, dma_buffer_t *mem);

static int vg_backing_create(uint32_t id, uint32_t w, uint32_t h,
                             dma_buffer_t *mem, int *ctx_attached)
{
    uint64_t bytes = (uint64_t)w * 4u * h;

    if (ctx_attached) *ctx_attached = 0;
    vg_zero(mem, sizeof(*mem));
    if (!bytes || bytes > 0xFFFFFFFFull) return -EINVAL;
    if (g_api->dma_alloc(mem, (size_t)bytes, 4096) != 0 || !mem->virt) {
        vlog(" {ERR} dma_alloc for framebuffer failed\n");
        vg_zero(mem, sizeof(*mem));
        return -ENOMEM;
    }
    vg_zero(mem->virt, mem->size);

    vg_resource_create_2d_t c;
    vg_hdr_init(&c.hdr, VIRTIO_GPU_CMD_RESOURCE_CREATE_2D);
    c.resource_id = id;
    c.format      = VIRTIO_GPU_FORMAT_B8G8R8X8_UNORM;
    c.width       = w;
    c.height      = h;
    int rc = vg_cmd_nodata(&c, sizeof(c));
    if (rc != 0) {
        g_api->dma_free(mem);
        vg_zero(mem, sizeof(*mem));
        return rc;
    }

    rc = vg_resource_attach(id, mem->phys, (uint32_t)mem->size);
    if (rc != 0) {
        (void)vg_resource_unref(id);
        g_api->dma_free(mem);
        vg_zero(mem, sizeof(*mem));
        return rc;
    }

    if (g_virgl_ctx_id) {
        rc = vg_fb_ctx_attach(id);
        if (rc != 0) {
            vg_release_backing(id, mem);
            return rc;
        }
        if (ctx_attached) *ctx_attached = 1;
    }
    return 0;
}

/* The backing is freed only if the host confirms the detach; otherwise the
 * device may still read it, so leaving it allocated is the safe failure. */
static void vg_release_backing(uint32_t id, dma_buffer_t *mem)
{
    if (id) {
        if (vg_resource_detach(id) != 0) {
            vlog(" {WARN} Framebuffer detach failed; backing leaked\n");
            return;
        }
        (void)vg_resource_unref(id);
    }
    if (mem->virt) g_api->dma_free(mem);
    vg_zero(mem, sizeof(*mem));
}

static int vg_setup_scanout(void)
{
    if (!g_mode_count) {
        vlog(" {ERR} No display mode available\n");
        return -ENODEV;
    }

    uint32_t w = g_modes[0].width;
    uint32_t h = g_modes[0].height;
    uint32_t pitch = w * 4u;

    uint64_t irqf;
    if (vg_display_lock(&irqf) != 0) return -EBUSY;

    int attached = 0;
    int rc = vg_backing_create(VG_FB_RESOURCE_ID, w, h, &g_fb_mem, &attached);
    if (rc != 0) {
        vg_display_unlock(irqf);
        return rc;
    }

    vg_set_scanout_t s;
    vg_hdr_init(&s.hdr, VIRTIO_GPU_CMD_SET_SCANOUT);
    vg_rect_set(&s.r, 0, 0, w, h);
    s.scanout_id  = g_scanout_id;
    s.resource_id = VG_FB_RESOURCE_ID;
    rc = vg_cmd_nodata(&s, sizeof(s));
    if (rc != 0) {
        if (attached) vg_fb_ctx_detach(VG_FB_RESOURCE_ID);
        vg_release_backing(VG_FB_RESOURCE_ID, &g_fb_mem);
        vg_display_unlock(irqf);
        return rc;
    }

    g_fb_resource_id = VG_FB_RESOURCE_ID;
    g_fb_ctx_attached = attached ? 1u : 0u;
    vg_fb_set(&g_gpu.fb, &g_fb_mem, w, h, pitch);

    /* The backing is zeroed: this proves the whole path and blanks the screen. */
    rc = vg_present_resource(g_fb_resource_id, pitch, 0, 0, w, h);
    vg_display_unlock(irqf);
    return rc;
}

/* ------------------------------------------------------------------ */
/* Kernel graphics hooks                                               */
/* ------------------------------------------------------------------ */

static void vg_flush(const framebuffer_t *fb, uint32_t x, uint32_t y,
                     uint32_t w, uint32_t h)
{
    (void)fb;
    uint64_t irqf;
    if (vg_display_lock(&irqf) != 0) return;

    /* Userland supplies these via MVC3, so clamp without overflowing. */
    if (x < g_gpu.fb.width && y < g_gpu.fb.height && w && h) {
        if (w > g_gpu.fb.width - x)  w = g_gpu.fb.width - x;
        if (h > g_gpu.fb.height - y) h = g_gpu.fb.height - y;
        (void)vg_present_resource(g_fb_resource_id, g_gpu.fb.pitch,
                                  x, y, w, h);
    }

    vg_display_unlock(irqf);
}

/* Mandatory hook: a CPU copy into the backing; the caller flushes. */
static int vg_blit_buffer(const framebuffer_t *fb, uint32_t dst_x, uint32_t dst_y,
                          const void *src_pixels, uint32_t src_pitch,
                          uint32_t w, uint32_t h)
{
    if (!fb || !fb->addr || !src_pixels ||
        (uint64_t)dst_x + w > fb->width || (uint64_t)dst_y + h > fb->height)
        return -EINVAL;

    const uint8_t *src = (const uint8_t *)src_pixels;
    uint8_t *dst = (uint8_t *)fb->addr + (uint64_t)dst_y * fb->pitch + (uint64_t)dst_x * 4;
    for (uint32_t row = 0; row < h; row++) {
        vg_copy32(dst, src, w);
        src += src_pitch;
        dst += fb->pitch;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* 2D acceleration hooks                                               */
/*                                                                     */
/* The scanout is a guest-memory backing that vg_flush() transfers to  */
/* the host, so fills and copies are done in that backing. That keeps  */
/* it the single source of truth: software draws, blit_buffer and      */
/* these hooks all see each other's pixels, and the caller flushes.    */
/* ------------------------------------------------------------------ */

/* Clip to the framebuffer; 0 if nothing is left. Rejects non-32bpp. */
static int vg_clip(const framebuffer_t *fb, uint32_t *x, uint32_t *y,
                   uint32_t *w, uint32_t *h)
{
    if (!fb || !fb->addr || fb->bpp != 32) return 0;
    if (*x >= fb->width || *y >= fb->height) return 0;
    if (*w > fb->width  - *x) *w = fb->width  - *x;
    if (*h > fb->height - *y) *h = fb->height - *y;
    return *w != 0 && *h != 0;
}

static int vg_fill_rect(const framebuffer_t *fb, uint32_t x, uint32_t y,
                        uint32_t w, uint32_t h, uint32_t native_pixel)
{
    if (!vg_clip(fb, &x, &y, &w, &h)) return -EINVAL;

    uint8_t *row = (uint8_t *)fb->addr + (uint64_t)y * fb->pitch + (uint64_t)x * 4u;
    vg_fill32(row, native_pixel, w);
    for (uint32_t r = 1; r < h; r++)
        vg_copy32(row + (uint64_t)r * fb->pitch, row, w);
    return 0;
}

static int vg_blit_rect(const framebuffer_t *fb,
                        uint32_t sx, uint32_t sy, uint32_t dx, uint32_t dy,
                        uint32_t w, uint32_t h)
{
    if (!fb || !fb->addr || fb->bpp != 32) return -EINVAL;
    if (sx >= fb->width || sy >= fb->height ||
        dx >= fb->width || dy >= fb->height) return -EINVAL;
    if (w > fb->width  - sx) w = fb->width  - sx;
    if (h > fb->height - sy) h = fb->height - sy;
    if (w > fb->width  - dx) w = fb->width  - dx;
    if (h > fb->height - dy) h = fb->height - dy;
    if (!w || !h) return -EINVAL;

    uint8_t *base = (uint8_t *)fb->addr;
    /* Overlap-safe: copy rows in the direction that never reads a row it
     * already overwrote, and let vg_move32 handle overlap within one row. */
    if (dy < sy || (dy == sy && dx < sx)) {
        for (uint32_t r = 0; r < h; r++)
            vg_move32(base + (uint64_t)(dy + r) * fb->pitch + (uint64_t)dx * 4u,
                      base + (uint64_t)(sy + r) * fb->pitch + (uint64_t)sx * 4u, w);
    } else {
        for (uint32_t r = h; r-- > 0; )
            vg_move32(base + (uint64_t)(dy + r) * fb->pitch + (uint64_t)dx * 4u,
                      base + (uint64_t)(sy + r) * fb->pitch + (uint64_t)sx * 4u, w);
    }
    return 0;
}

/*
 * Switch the scanout to a fresh resource/backing pair. The old resource is
 * released only after the kernel has been told about the new framebuffer;
 * g_display_lock covers the resource swap and all flush paths, not the
 * kernel callback (which may repaint through the new framebuffer).
 */
static int vg_program_mode(uint32_t w, uint32_t h)
{
    uint32_t pitch = w * 4u;
    uint64_t irqf;
    if (vg_display_lock(&irqf) != 0) return -EBUSY;

    uint32_t new_id = vg_alloc_resource_id();
    dma_buffer_t new_mem;
    int new_attached = 0;
    int rc = vg_backing_create(new_id, w, h, &new_mem, &new_attached);
    if (rc != 0) {
        vg_display_unlock(irqf);
        return rc;
    }

    /* Fill the new backing on the host before making it visible. */
    rc = vg_present_resource(new_id, pitch, 0, 0, w, h);
    if (rc != 0) {
        if (new_attached) vg_fb_ctx_detach(new_id);
        vg_release_backing(new_id, &new_mem);
        vg_display_unlock(irqf);
        return rc;
    }

    vg_set_scanout_t s;
    vg_hdr_init(&s.hdr, VIRTIO_GPU_CMD_SET_SCANOUT);
    vg_rect_set(&s.r, 0, 0, w, h);
    s.scanout_id  = g_scanout_id;
    s.resource_id = new_id;
    rc = vg_cmd_nodata(&s, sizeof(s));
    if (rc != 0) {
        if (new_attached) vg_fb_ctx_detach(new_id);
        vg_release_backing(new_id, &new_mem);
        vg_display_unlock(irqf);
        return rc;
    }

    uint32_t old_id = g_fb_resource_id;
    dma_buffer_t old_mem;
    vg_copy(&old_mem, &g_fb_mem, sizeof(old_mem));
    if (g_fb_ctx_attached) vg_fb_ctx_detach(old_id);
    g_fb_resource_id = new_id;
    g_fb_ctx_attached = new_attached ? 1u : 0u;
    vg_copy(&g_fb_mem, &new_mem, sizeof(g_fb_mem));
    vg_fb_set(&g_gpu.fb, &g_fb_mem, w, h, pitch);
    vg_display_unlock(irqf);

    if (g_api->gfx_update_framebuffer(&g_gpu.fb) != 0) {
        vlog(" {WARN} Kernel framebuffer update failed; old backing kept\n");
        return -EIO;
    }

    vg_release_backing(old_id, &old_mem);
    vg_flush(&g_gpu.fb, 0, 0, g_gpu.fb.width, g_gpu.fb.height);
    return 0;
}

static int vg_set_mode(uint32_t width, uint32_t height, uint32_t bpp)
{
    if (bpp != 32u) return -EINVAL;
    if (!vg_mode_is_supported(width, height, bpp)) return -EINVAL;
    if (g_gpu.fb.width == width && g_gpu.fb.height == height &&
        g_gpu.fb.bpp == bpp)
        return 0;
    return vg_program_mode(width, height);
}

/* ------------------------------------------------------------------ */
/* Hardware cursor                                                     */
/* ------------------------------------------------------------------ */

static int vg_cursor_lock(uint64_t *flags)
{
    *flags = vg_irq_save();
    for (uint32_t i = 0; i < VG_LOCK_SPINS; i++) {
        if (!__sync_lock_test_and_set(&g_cursor_lock, 1))
            return 0;
        vg_cpu_relax();
    }
    vg_irq_restore(*flags);
    return -EBUSY;
}

static void vg_cursor_unlock(uint64_t flags)
{
    __sync_lock_release(&g_cursor_lock);
    vg_irq_restore(flags);
}

/*
 * Post the current cursor state. Caller holds g_cursor_lock.
 * Does not wait for this command, only for the previous one, so that the
 * single request buffer is free again.
 */
static int vg_cursor_send(uint32_t type)
{
    vq_t *q = &g_cursorq;
    if (!q->ready || g_cursor_wedged) return -EIO;

    vg_wait_t w;
    vg_wait_begin(&w);
    while (q->used[1] != q->avail_shadow) {
        if (vg_wait_expired(&w, 100)) {
            g_cursor_wedged = 1;
            vlog(" {ERR} cursorq command timed out\n");
            return -VG_ETIMEDOUT;
        }
    }

    vg_cursor_cmd_t c;
    vg_hdr_init(&c.hdr, type);
    c.scanout_id  = g_scanout_id;
    /* Position is the image's top-left; negative values wrap as on Linux. */
    c.x           = (uint32_t)g_cursor_x - (uint32_t)g_cursor_hot_x;
    c.y           = (uint32_t)g_cursor_y - (uint32_t)g_cursor_hot_y;
    c.pos_padding = 0;
    /* Resource 0 hides the cursor, for MOVE as well as UPDATE. */
    c.resource_id = (g_cursor_visible && g_cursor_loaded) ? VG_CURSOR_RESOURCE_ID : 0;
    c.hot_x       = (uint32_t)g_cursor_hot_x;
    c.hot_y       = (uint32_t)g_cursor_hot_y;
    c.padding     = 0;
    vg_copy(g_cursor_cmd.virt, &c, sizeof(c));

    q->desc[0].addr  = g_cursor_cmd.phys;
    q->desc[0].len   = sizeof(c);
    q->desc[0].flags = 0;
    q->desc[0].next  = 0;

    q->avail[2 + (q->avail_shadow & (q->size - 1))] = 0;
    vg_mb();
    q->avail_shadow++;
    q->avail[1] = q->avail_shadow;
    vg_mb();
    *(volatile uint16_t *)q->notify_addr = q->index;
    return 0;
}

static int vg_cursor_set_argb32(uint32_t w, uint32_t h, int32_t hot_x, int32_t hot_y,
                                const uint32_t *pixels_argb)
{
    if (!pixels_argb || !w || !h || w > VG_CURSOR_DIM || h > VG_CURSOR_DIM ||
        hot_x < 0 || hot_y < 0 || (uint32_t)hot_x >= w || (uint32_t)hot_y >= h)
        return -EINVAL;

    uint64_t irqf;
    if (vg_cursor_lock(&irqf) != 0) return -EBUSY;

    vg_zero(g_cursor_mem.virt, VG_CURSOR_BYTES);
    for (uint32_t row = 0; row < h; row++)
        vg_copy((uint32_t *)g_cursor_mem.virt + row * VG_CURSOR_DIM,
                pixels_argb + row * w, (size_t)w * 4);

    vg_transfer_2d_t t;
    vg_hdr_init(&t.hdr, VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D);
    vg_rect_set(&t.r, 0, 0, VG_CURSOR_DIM, VG_CURSOR_DIM);
    t.offset      = 0;
    t.resource_id = VG_CURSOR_RESOURCE_ID;
    t.padding     = 0;
    int rc = vg_cmd_nodata(&t, sizeof(t));
    if (rc == 0) {
        g_cursor_hot_x  = hot_x;
        g_cursor_hot_y  = hot_y;
        g_cursor_loaded = 1;
        rc = vg_cursor_send(VIRTIO_GPU_CMD_UPDATE_CURSOR);
    }

    vg_cursor_unlock(irqf);
    return rc;
}

static int vg_cursor_move(int32_t x, int32_t y)
{
    uint64_t irqf;
    if (vg_cursor_lock(&irqf) != 0) return -EBUSY;
    g_cursor_x = x;
    g_cursor_y = y;
    int rc = vg_cursor_send(VIRTIO_GPU_CMD_MOVE_CURSOR);
    vg_cursor_unlock(irqf);
    return rc;
}

static int vg_cursor_show(int visible)
{
    uint64_t irqf;
    if (vg_cursor_lock(&irqf) != 0) return -EBUSY;
    g_cursor_visible = visible != 0;
    int rc = vg_cursor_send(VIRTIO_GPU_CMD_UPDATE_CURSOR);
    vg_cursor_unlock(irqf);
    return rc;
}

/* Create the cursor resource. On failure the display runs without a cursor. */
static int vg_cursor_init(void)
{
    if (g_api->dma_alloc(&g_cursor_mem, VG_CURSOR_BYTES, 4096) != 0 || !g_cursor_mem.virt ||
        g_api->dma_alloc(&g_cursor_cmd, 4096, 4096) != 0 || !g_cursor_cmd.virt)
        return -ENOMEM;
    vg_zero(g_cursor_mem.virt, g_cursor_mem.size);

    vg_resource_create_2d_t c;
    vg_hdr_init(&c.hdr, VIRTIO_GPU_CMD_RESOURCE_CREATE_2D);
    c.resource_id = VG_CURSOR_RESOURCE_ID;
    c.format      = VIRTIO_GPU_FORMAT_B8G8R8A8_UNORM;
    c.width       = VG_CURSOR_DIM;
    c.height      = VG_CURSOR_DIM;
    int rc = vg_cmd_nodata(&c, sizeof(c));
    if (rc != 0) return rc;

    return vg_resource_attach(VG_CURSOR_RESOURCE_ID, g_cursor_mem.phys,
                              VG_CURSOR_BYTES);
}

static int vg_register_display(void)
{
    g_gpu.flush           = vg_flush;
    g_gpu.blit_buffer     = vg_blit_buffer;
    g_gpu.fill_rect32_native = vg_fill_rect;
    g_gpu.blit_rect32     = vg_blit_rect;
    g_gpu.set_mode        = vg_set_mode;
    g_gpu.enumerate_modes = vg_enumerate_modes;
    g_gpu.caps            = SQRM_GPU_CAP_BLIT_BUF | SQRM_GPU_CAP_2D_ACCEL;

    if (vg_cursor_init() == 0) {
        g_gpu.cursor_set_argb32 = vg_cursor_set_argb32;
        g_gpu.cursor_move       = vg_cursor_move;
        g_gpu.cursor_show       = vg_cursor_show;
        g_gpu.caps             |= SQRM_GPU_CAP_HW_CURSOR;
    } else {
        vlog(" {WARN} Hardware cursor unavailable\n");
    }

    vg3d_attach(&g_gpu);

    if (g_api->gfx_register_framebuffer(&g_gpu) != 0) {
        vlog(" {ERR} Kernel rejected the framebuffer\n");
        return -EIO;
    }

    /* The console holds its own copy of the previous framebuffer; this call
     * rebinds it to ours. Without it text keeps going to the old one. */
    if (g_api->gfx_update_framebuffer(&g_gpu.fb) != 0)
        vlog(" {WARN} Console rebind failed\n");
    vg_flush(&g_gpu.fb, 0, 0, g_gpu.fb.width, g_gpu.fb.height);
    return 0;
}
