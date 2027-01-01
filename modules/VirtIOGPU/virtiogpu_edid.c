/* Included by virtiogpu_sqrm.c. */

/* ------------------------------------------------------------------ */
/* EDID negotiation, parsing and mode list                             */
/* ------------------------------------------------------------------ */

#define VG_MAX_MODES      64u
#define VG_MODE_MIN_W     320u
#define VG_MODE_MIN_H     200u
#define VG_MODE_MAX_DIM   8192u
#define VG_EDID_MIN_BYTES 128u
#define VG_EDID_MAX_BYTES 1024u

static gfx_mode_t     g_modes[VG_MAX_MODES];
static uint32_t       g_mode_count;
static vg_resp_edid_t g_edid_resp __attribute__((aligned(4)));

static void vg_mode_add(uint32_t w, uint32_t h)
{
    if (w < VG_MODE_MIN_W || h < VG_MODE_MIN_H ||
        w > VG_MODE_MAX_DIM || h > VG_MODE_MAX_DIM)
        return;

    for (uint32_t i = 0; i < g_mode_count; i++) {
        if (g_modes[i].width == w && g_modes[i].height == h)
            return;
    }
    if (g_mode_count >= VG_MAX_MODES) return;

    g_modes[g_mode_count].width  = w;
    g_modes[g_mode_count].height = h;
    g_modes[g_mode_count].bpp    = 32;
    g_mode_count++;
}

static void vg_parse_dtd(const uint8_t *d)
{
    uint32_t pixel_clock = (uint32_t)d[0] | ((uint32_t)d[1] << 8);
    if (pixel_clock == 0) return;           /* display descriptor */
    if (d[17] & 0x80u) return;              /* interlaced timing */

    uint32_t w = (((uint32_t)d[4] & 0xF0u) << 4) | d[2];
    uint32_t h = (((uint32_t)d[7] & 0xF0u) << 4) | d[5];
    vg_mode_add(w, h);
}

static void vg_parse_standard(const uint8_t *edid)
{
    for (uint32_t i = 0; i < 8; i++) {
        const uint8_t *s = edid + 38u + i * 2u;
        if (s[0] == 0x01 && s[1] == 0x01) continue;
        if (s[0] == 0x00) continue;

        uint32_t w = ((uint32_t)s[0] + 31u) * 8u;
        uint32_t h;
        switch ((s[1] >> 6) & 3u) {
        case 0:  h = w * 10u / 16u; break;  /* 16:10 */
        case 1:  h = w * 3u / 4u;   break;  /* 4:3 */
        case 2:  h = w * 4u / 5u;   break;  /* 5:4 */
        default: h = w * 9u / 16u;  break;  /* 16:9 */
        }
        vg_mode_add(w, h);
    }
}

static void vg_parse_established(const uint8_t *edid)
{
    uint8_t b0 = edid[35], b1 = edid[36], b2 = edid[37];

    if (b0 & 0x80u) vg_mode_add(720, 400);
    if (b0 & 0x40u) vg_mode_add(720, 400);
    if (b0 & 0x20u) vg_mode_add(640, 480);
    if (b0 & 0x10u) vg_mode_add(640, 480);
    if (b0 & 0x08u) vg_mode_add(640, 480);
    if (b0 & 0x04u) vg_mode_add(640, 480);
    if (b0 & 0x02u) vg_mode_add(800, 600);
    if (b0 & 0x01u) vg_mode_add(800, 600);
    if (b1 & 0x80u) vg_mode_add(800, 600);
    if (b1 & 0x40u) vg_mode_add(800, 600);
    if (b1 & 0x20u) vg_mode_add(832, 624);
    /* bit 4 is 1024x768@87 interlaced; not supported for 32bpp scanout */
    if (b1 & 0x08u) vg_mode_add(1024, 768);
    if (b1 & 0x04u) vg_mode_add(1024, 768);
    if (b1 & 0x02u) vg_mode_add(1024, 768);
    if (b1 & 0x01u) vg_mode_add(1280, 1024);
    if (b2 & 0x80u) vg_mode_add(1152, 870);
}

static void vg_parse_cta_block(const uint8_t *blk)
{
    if (blk[0] != 0x02) return;

    uint8_t sum = 0;
    for (uint32_t i = 0; i < 128u; i++)
        sum = (uint8_t)(sum + blk[i]);
    if (sum != 0) return;

    uint32_t off = blk[2];
    if (off < 4u || off > 127u) return;
    for (; off + 18u <= 128u; off += 18u)
        vg_parse_dtd(blk + off);
}

static int vg_get_edid(void)
{
    vg_get_edid_t req;
    uint32_t got = 0;

    vg_hdr_init(&req.hdr, VIRTIO_GPU_CMD_GET_EDID);
    req.scanout = g_scanout_id;
    req.padding = 0;
    vg_zero(&g_edid_resp, sizeof(g_edid_resp));

    int rc = vg_cmd(&req, sizeof(req), &g_edid_resp,
                    sizeof(g_edid_resp), &got);
    if (rc != 0) return rc;

    if (g_edid_resp.hdr.type != VIRTIO_GPU_RESP_OK_EDID) {
        vlog(" {WARN} GET_EDID failed, resp type=");
        vput_hex(g_edid_resp.hdr.type); vputs("\n");
        return -EIO;
    }

    const uint32_t payload = sizeof(vg_ctrl_hdr_t) + 8u;
    if (got < payload ||
        g_edid_resp.size < VG_EDID_MIN_BYTES ||
        g_edid_resp.size > VG_EDID_MAX_BYTES ||
        g_edid_resp.size > got - payload) {
        vlog(" {WARN} GET_EDID returned an invalid size\n");
        return -EIO;
    }
    return (int)g_edid_resp.size;
}

static int vg_parse_edid(const uint8_t *edid, uint32_t size)
{
    static const uint8_t header[8] = {
        0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00
    };

    if (size < VG_EDID_MIN_BYTES) return -EINVAL;
    for (uint32_t i = 0; i < 8u; i++) {
        if (edid[i] != header[i]) return -EINVAL;
    }

    uint8_t sum = 0;
    for (uint32_t i = 0; i < 128u; i++)
        sum = (uint8_t)(sum + edid[i]);
    if (sum != 0) return -EINVAL;

    g_mode_count = 0;

    for (uint32_t i = 0; i < 4u; i++)
        vg_parse_dtd(edid + 54u + i * 18u);
    vg_parse_standard(edid);
    vg_parse_established(edid);

    uint32_t ext = edid[126];
    if (ext && size >= 256u) {
        uint32_t blocks = size / 128u;
        if (blocks > ext + 1u) blocks = ext + 1u;
        for (uint32_t i = 1; i < blocks; i++)
            vg_parse_cta_block(edid + i * 128u);
    }

    return g_mode_count ? 0 : -ENOENT;
}

static void vg_edid_init(void)
{
    g_mode_count = 0;

    if (g_has_edid) {
        int size = vg_get_edid();
        if (size > 0 &&
            vg_parse_edid(g_edid_resp.edid, (uint32_t)size) == 0) {
            vlog(" {INFO} EDID modes: "); vput_dec(g_mode_count);
            vputs("; preferred ");
            vput_dec(g_modes[0].width); vputs("x");
            vput_dec(g_modes[0].height); vputs("\n");
            return;
        }
        vlog(" {WARN} EDID unavailable or unusable; using fallback\n");
    } else {
        vlog(" {INFO} No EDID feature; using fallback mode\n");
    }

    g_mode_count = 0;
    vg_mode_add(VG_FB_WIDTH, VG_FB_HEIGHT);
}

static int vg_mode_is_supported(uint32_t width, uint32_t height, uint32_t bpp)
{
    if (bpp != 32u) return 0;
    for (uint32_t i = 0; i < g_mode_count; i++) {
        if (g_modes[i].width == width && g_modes[i].height == height)
            return 1;
    }
    return 0;
}

static int vg_enumerate_modes(gfx_mode_t *out, uint32_t max_modes)
{
    if (!out || !max_modes) return -EINVAL;

    uint32_t n = g_mode_count;
    if (n > max_modes) n = max_modes;
    for (uint32_t i = 0; i < n; i++)
        vg_copy(&out[i], &g_modes[i], sizeof(gfx_mode_t));
    return (int)n;
}
