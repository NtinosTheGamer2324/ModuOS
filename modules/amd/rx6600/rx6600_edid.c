// SPDX-License-Identifier: BSD-2-Clause
/* Included by rx6600_sqrm.c, after rx6600_ddc.c and before rx6600_framebuffer.c. */

// EDID parsing and the enumerate_modes hook. rx6600_ddc.c reads the EDID from
// the monitor; nothing here touches the GPU. Layouts follow VESA E-EDID 1.4,
// CTA-861, HDMI 1.4 and DisplayID, cross-checked against Linux drm_edid.c.
//
// The kernel interface only lists width, height and bpp. The refresh rate and
// the full timing are kept as well, because set_mode will need them.

#define RX6600_EDID_MAX         1024u   // base block + 7 extensions
#define RX6600_EDID_MAX_MODES   128u

#define RX6600_EDID_FLAG_HSYNC_POS  (1u << 0)
#define RX6600_EDID_FLAG_VSYNC_POS  (1u << 1)

typedef struct {
    uint16_t width;
    uint16_t height;
    uint16_t refresh;       // Hz, rounded
    uint8_t  preferred;
    uint8_t  flags;         // RX6600_EDID_FLAG_*
    uint32_t pixel_khz;
    uint16_t hblank, vblank;
    uint16_t hsync_offset, hsync_width;
    uint16_t vsync_offset, vsync_width;
} rx6600_edid_mode_t;

static uint8_t rx6600_edid_data[RX6600_EDID_MAX];
static rx6600_edid_mode_t rx6600_edid_modes[RX6600_EDID_MAX_MODES];
static uint32_t rx6600_edid_mode_count;

// Largest size set_mode can show. No limit while set_mode is not available.
static uint32_t rx6600_mode_max_w = 0xFFFFu;
static uint32_t rx6600_mode_max_h = 0xFFFFu;

// Adds a mode. The first timing seen for a size and rate wins, so detailed
// timings from the monitor are parsed before anything taken from a table.
static void rx6600_edid_add(rx6600_edid_mode_t *mode) {
    uint32_t htotal = (uint32_t)mode->width + mode->hblank;
    uint32_t vtotal = (uint32_t)mode->height + mode->vblank;
    if (mode->width < 320u || mode->height < 200u ||
        mode->width > 16384u || mode->height > 16384u || !mode->pixel_khz) {
        return;
    }
    uint64_t total = (uint64_t)htotal * vtotal;
    mode->refresh = (uint16_t)(((uint64_t)mode->pixel_khz * 1000u +
                                total / 2u) / total);
    for (uint32_t i = 0; i < rx6600_edid_mode_count; i++) {
        const rx6600_edid_mode_t *m = &rx6600_edid_modes[i];
        if (m->width == mode->width && m->height == mode->height &&
            m->refresh == mode->refresh) {
            return;
        }
    }
    if (rx6600_edid_mode_count < RX6600_EDID_MAX_MODES) {
        rx6600_edid_modes[rx6600_edid_mode_count++] = *mode;
    }
}

static void rx6600_edid_add_std(const rx6600_std_timing_t *t) {
    if (t->flags & 4u) {
        return;                             // interlaced or pixel doubled
    }
    rx6600_edid_mode_t m = {0};
    m.width = t->hdisplay;
    m.height = t->vdisplay;
    m.pixel_khz = t->pixel_khz;
    m.hblank = (uint16_t)(t->htotal - t->hdisplay);
    m.vblank = (uint16_t)(t->vtotal - t->vdisplay);
    m.hsync_offset = (uint16_t)(t->hsync_start - t->hdisplay);
    m.hsync_width = (uint16_t)(t->hsync_end - t->hsync_start);
    m.vsync_offset = (uint16_t)(t->vsync_start - t->vdisplay);
    m.vsync_width = (uint16_t)(t->vsync_end - t->vsync_start);
    if (t->flags & 1u) m.flags |= RX6600_EDID_FLAG_HSYNC_POS;
    if (t->flags & 2u) m.flags |= RX6600_EDID_FLAG_VSYNC_POS;
    rx6600_edid_add(&m);
}

// VESA DMT lookup by size and rate, preferring the requested blanking type.
static int rx6600_edid_add_dmt(uint32_t w, uint32_t h, uint32_t hz,
                               int reduced) {
    const rx6600_std_timing_t *other = NULL;
    for (uint32_t i = 0; i < sizeof(rx6600_dmt) / sizeof(rx6600_dmt[0]); i++) {
        const rx6600_std_timing_t *t = &rx6600_dmt[i];
        uint32_t total = (uint32_t)t->htotal * t->vtotal;
        if (t->hdisplay != w || t->vdisplay != h || (t->flags & 4u) ||
            (t->pixel_khz * 1000u + total / 2u) / total != hz) {
            continue;
        }
        int is_reduced = t->htotal - t->hdisplay == 160 &&
                         t->hsync_end - t->hdisplay == 80 &&
                         t->hsync_end - t->hsync_start == 32 &&
                         t->vsync_start - t->vdisplay == 3;
        if (is_reduced == reduced) {
            rx6600_edid_add_std(t);
            return 1;
        }
        other = t;
    }
    if (other) {
        rx6600_edid_add_std(other);
        return 1;
    }
    return 0;
}

// One 18-byte detailed timing descriptor. Interlaced modes are skipped.
static void rx6600_edid_detailed(const uint8_t *d, int preferred) {
    uint32_t clock10k = (uint32_t)d[0] | ((uint32_t)d[1] << 8);
    if (clock10k == 0 || (d[17] & 0x80u)) {
        return;
    }
    rx6600_edid_mode_t m = {0};
    m.width = (uint16_t)(d[2] | ((d[4] & 0xF0u) << 4));
    m.height = (uint16_t)(d[5] | ((d[7] & 0xF0u) << 4));
    m.hblank = (uint16_t)(d[3] | ((d[4] & 0x0Fu) << 8));
    m.vblank = (uint16_t)(d[6] | ((d[7] & 0x0Fu) << 8));
    m.hsync_offset = (uint16_t)(d[8] | ((d[11] & 0xC0u) << 2));
    m.hsync_width = (uint16_t)(d[9] | ((d[11] & 0x30u) << 4));
    m.vsync_offset = (uint16_t)((d[10] >> 4) | ((d[11] & 0x0Cu) << 2));
    m.vsync_width = (uint16_t)((d[10] & 0x0Fu) | ((d[11] & 0x03u) << 4));
    m.pixel_khz = clock10k * 10u;
    m.preferred = preferred ? 1 : 0;
    // Polarity bits exist for digital separate sync only: bit 1 is hsync,
    // bit 2 is vsync.
    if ((d[17] & 0x18u) == 0x18u) {
        if (d[17] & 0x02u) m.flags |= RX6600_EDID_FLAG_HSYNC_POS;
        if (d[17] & 0x04u) m.flags |= RX6600_EDID_FLAG_VSYNC_POS;
    }
    rx6600_edid_add(&m);
}

static void rx6600_edid_vic(uint32_t vic) {
    if (vic >= 1u && vic <= 127u) {
        rx6600_edid_add_std(&rx6600_vic_1[vic - 1u]);
    } else if (vic >= 193u && vic <= 219u) {
        rx6600_edid_add_std(&rx6600_vic_193[vic - 193u]);
    }
}

// HDMI vendor block: the 4K modes that have their own code numbers.
// db points at the block header, len is the payload length.
static void rx6600_edid_hdmi_vsdb(const uint8_t *db, uint32_t len) {
    if (len < 8u || db[1] != 0x03 || db[2] != 0x0C || db[3] != 0x00 ||
        !(db[8] & 0x20u)) {
        return;
    }
    uint32_t off = 0;
    if (db[8] & 0x80u) {
        off += (db[8] & 0x40u) ? 4u : 2u;   // latency fields
    }
    if (len < 8u + off + 2u) {
        return;
    }
    off += 2u;                              // 3D flags, then the VIC count
    uint32_t count = db[8u + off] >> 5;
    for (uint32_t i = 0; i < count && len >= 9u + off + i; i++) {
        uint32_t vic = db[9u + off + i];
        if (vic >= 1u && vic <= 4u) {
            rx6600_edid_add_std(&rx6600_hdmi_vic[vic - 1u]);
        }
    }
}

// CTA-861 extension. detailed selects the timing descriptors (first pass) or
// the data blocks that refer to tables (second pass).
static void rx6600_edid_cta_block(const uint8_t *blk, int detailed) {
    uint32_t dtd = blk[2];
    if (dtd < 4u || dtd > 127u) {
        return;
    }
    if (detailed) {
        for (uint32_t pos = dtd; pos + 18u <= 127u; pos += 18u) {
            rx6600_edid_detailed(blk + pos, 0);
        }
        return;
    }
    if (blk[1] < 3u) {
        return;                             // no data blocks before rev 3
    }
    for (uint32_t pos = 4u; pos < dtd;) {
        uint32_t tag = blk[pos] >> 5;
        uint32_t len = blk[pos] & 0x1Fu;
        if (pos + 1u + len > dtd) {
            break;
        }
        if (tag == 2u) {                    // video data block
            for (uint32_t j = 0; j < len; j++) {
                uint32_t svd = blk[pos + 1u + j];
                // 129..192 are codes 1..64 with the "native" flag set.
                rx6600_edid_vic(svd >= 129u && svd <= 192u ? svd & 0x7Fu : svd);
            }
        } else if (tag == 3u) {
            rx6600_edid_hdmi_vsdb(blk + pos, len);
        }
        pos += len + 1u;
    }
}

// DisplayID extension: type I and type VII detailed timings. High refresh
// monitors often list their fastest modes only here.
static void rx6600_edid_displayid(const uint8_t *blk) {
    uint32_t bytes = blk[2];
    if (bytes > 121u) {
        return;
    }
    uint8_t sum = 0;
    for (uint32_t i = 1; i < bytes + 6u; i++) {
        sum = (uint8_t)(sum + blk[i]);
    }
    if (sum != 0) {
        return;
    }
    uint32_t end = 5u + bytes;
    for (uint32_t pos = 5u; pos + 3u <= end;) {
        uint32_t tag = blk[pos], rev = blk[pos + 1] & 7u, len = blk[pos + 2];
        if ((tag == 0 && len == 0) || pos + 3u + len > end) {
            break;
        }
        if ((tag == 0x03u || tag == 0x22u) && len % 20u == 0) {
            for (uint32_t t = 0; t < len; t += 20u) {
                const uint8_t *d = blk + pos + 3u + t;
                if (d[3] & 0x10u) {
                    continue;               // interlaced
                }
                rx6600_edid_mode_t m = {0};
                uint32_t clock = ((uint32_t)d[0] | ((uint32_t)d[1] << 8) |
                                  ((uint32_t)d[2] << 16)) + 1u;
                // Type I counts in 10 kHz, type VII in kHz.
                m.pixel_khz = tag == 0x22u ? clock : clock * 10u;
                m.width = (uint16_t)(rx6600_le16(d + 4) + 1u);
                m.hblank = (uint16_t)(rx6600_le16(d + 6) + 1u);
                m.hsync_offset = (uint16_t)((rx6600_le16(d + 8) & 0x7FFFu) + 1u);
                m.hsync_width = (uint16_t)(rx6600_le16(d + 10) + 1u);
                m.height = (uint16_t)(rx6600_le16(d + 12) + 1u);
                m.vblank = (uint16_t)(rx6600_le16(d + 14) + 1u);
                m.vsync_offset = (uint16_t)((rx6600_le16(d + 16) & 0x7FFFu) + 1u);
                m.vsync_width = (uint16_t)(rx6600_le16(d + 18) + 1u);
                if (d[9] & 0x80u) m.flags |= RX6600_EDID_FLAG_HSYNC_POS;
                if (d[17] & 0x80u) m.flags |= RX6600_EDID_FLAG_VSYNC_POS;
                m.preferred = (d[3] & 0x80u) && !(tag == 0x22u && rev >= 2u);
                rx6600_edid_add(&m);
            }
        }
        pos += 3u + len;
    }
}

// Two-byte standard timing: size and rate only, the timing comes from DMT.
static void rx6600_edid_standard(const uint8_t *edid, uint8_t b0, uint8_t b1) {
    if (b0 == 0x00 || (b0 == 0x01 && b1 == 0x01) || (b0 == 0x20 && b1 == 0x20)) {
        return;                              // unused slot
    }
    uint32_t w = (uint32_t)b0 * 8u + 248u;
    uint32_t hz = (b1 & 0x3Fu) + 60u;
    uint32_t h;
    switch (b1 >> 6) {
    case 0:  h = (edid[18] == 1 && edid[19] < 3) ? w : w * 10u / 16u; break;
    case 1:  h = w * 3u / 4u; break;
    case 2:  h = w * 4u / 5u; break;
    default: h = w * 9u / 16u; break;
    }
    // 1366x768 cannot be encoded; monitors use a near value.
    if (hz == 60u && ((w == 1360u && h == 765u) || (w == 1368u && h == 769u))) {
        w = 1366u;
        h = 768u;
    }
    // Sizes outside DMT would need the GTF or CVT formulas; they are skipped.
    if (!rx6600_edid_add_dmt(w, h, hz, 0)) {
        rx6600_log_value("edid: standard timing without DMT entry, width: ", w);
    }
}

static void rx6600_edid_log_dec(char *text, uint32_t *pos, uint32_t value) {
    char tmp[10];
    uint32_t n = 0;
    do {
        tmp[n++] = (char)('0' + value % 10u);
        value /= 10u;
    } while (value);
    while (n) {
        text[(*pos)++] = tmp[--n];
    }
}

static void rx6600_edid_log_mode(const rx6600_edid_mode_t *m) {
    char text[48];
    uint32_t pos = 0;
    rx6600_edid_log_dec(text, &pos, m->width);
    text[pos++] = 'x';
    rx6600_edid_log_dec(text, &pos, m->height);
    if (m->refresh) {
        text[pos++] = '@';
        rx6600_edid_log_dec(text, &pos, m->refresh);
    }
    if (m->preferred) {
        const char *tag = " preferred";
        while (*tag) text[pos++] = *tag++;
    }
    text[pos++] = '\n';
    text[pos] = '\0';
    rx6600_log_string("[RX6600]   edid mode: ");
    rx6600_log_string(text);
}

// data holds len / 128 blocks whose checksums rx6600_ddc.c already verified.
static void rx6600_edid_parse(const uint8_t *edid, size_t len) {
    char id[4] = {
        (char)(((edid[8] >> 2) & 0x1Fu) + 'A' - 1),
        (char)((((edid[8] & 0x03u) << 3) | (edid[9] >> 5)) + 'A' - 1),
        (char)((edid[9] & 0x1Fu) + 'A' - 1), 0
    };
    rx6600_log_string("[RX6600] EDID manufacturer: ");
    rx6600_log_string(id);
    rx6600_log_string("\n");
    rx6600_log_value("EDID version: ", ((uint32_t)edid[18] << 8) | edid[19]);
    uint32_t blocks = (uint32_t)(len / 128u);

    // Pass 1: timings the monitor spells out. The first one is preferred.
    for (uint32_t i = 0; i < 4u; i++) {
        const uint8_t *d = edid + 54u + i * 18u;
        if (d[0] || d[1]) {
            rx6600_edid_detailed(d, i == 0);
        } else if (d[3] == 0xFC) {
            char name[14];
            uint32_t n = 0;
            for (; n < 13u && d[5 + n] != 0x0A && d[5 + n]; n++) {
                name[n] = (char)d[5 + n];
            }
            name[n] = '\0';
            rx6600_log_string("[RX6600] EDID monitor name: ");
            rx6600_log_string(name);
            rx6600_log_string("\n");
        }
    }
    for (uint32_t b = 1; b < blocks; b++) {
        const uint8_t *blk = edid + (size_t)b * 128u;
        if (blk[0] == 0x02) {
            rx6600_edid_cta_block(blk, 1);
        } else if (blk[0] == 0x70) {
            rx6600_edid_displayid(blk);
        }
    }

    // Pass 2: CTA and HDMI video codes.
    for (uint32_t b = 1; b < blocks; b++) {
        const uint8_t *blk = edid + (size_t)b * 128u;
        if (blk[0] == 0x02) {
            rx6600_edid_cta_block(blk, 0);
        }
    }

    // Pass 3: established and standard timings.
    for (uint32_t i = 0; i < 17u; i++) {
        uint32_t bits = (uint32_t)edid[35] | ((uint32_t)edid[36] << 8) |
                        (((uint32_t)edid[37] & 0x80u) << 9);
        if (bits & (1u << i)) {
            rx6600_edid_add_std(&rx6600_est[i]);
        }
    }
    for (uint32_t i = 0; i < 8u; i++) {
        rx6600_edid_standard(edid, edid[38 + i * 2u], edid[39 + i * 2u]);
    }
    for (uint32_t i = 0; i < 4u; i++) {
        const uint8_t *d = edid + 54u + i * 18u;
        if (d[0] || d[1]) {
            continue;
        }
        if (d[3] == 0xFA) {                  // six more standard timings
            for (uint32_t j = 0; j < 6u; j++) {
                rx6600_edid_standard(edid, d[5 + j * 2u], d[6 + j * 2u]);
            }
        } else if (d[3] == 0xF7) {           // established timings III
            for (uint32_t bit = 0; bit < sizeof(rx6600_est3) /
                                         sizeof(rx6600_est3[0]); bit++) {
                if (d[6u + bit / 8u] & (0x80u >> (bit % 8u))) {
                    rx6600_edid_add_dmt(rx6600_est3[bit].w, rx6600_est3[bit].h,
                                        rx6600_est3[bit].hz,
                                        rx6600_est3[bit].reduced);
                }
            }
        }
    }
}

static void rx6600_edid_load(volatile uint32_t *mmio, uint64_t size,
                             const struct rx6600_bases *b) {
    rx6600_edid_mode_count = 0;
    size_t len = rx6600_ddc_read_edid(mmio, size, b, rx6600_edid_data,
                                      RX6600_EDID_MAX);
    if (!len) {
        rx6600_log_string("[RX6600] mode list is the current mode only\n");
        return;
    }
    rx6600_edid_parse(rx6600_edid_data, len);
    rx6600_log_value("edid modes found: ", rx6600_edid_mode_count);
    for (uint32_t i = 0; i < rx6600_edid_mode_count; i++) {
        rx6600_edid_log_mode(&rx6600_edid_modes[i]);
    }
}

static int rx6600_mode_listed(const gfx_mode_t *out, uint32_t n,
                              uint32_t w, uint32_t h) {
    for (uint32_t i = 0; i < n; i++) {
        if (out[i].width == w && out[i].height == h) {
            return 1;
        }
    }
    return 0;
}

// The mode the firmware set comes first, then the monitor's modes from the
// largest to the smallest. Every mode is 32 bpp: that is all the driver draws.
static int rx6600_enumerate_modes(gfx_mode_t *out, uint32_t max_modes) {
    uint32_t n = 0;
    if (!out || max_modes == 0) {
        return -1;
    }
    out[n].width = rx6600_gpu.fb.width;
    out[n].height = rx6600_gpu.fb.height;
    out[n].bpp = 32;
    n++;

    while (n < max_modes) {
        int best = -1;
        uint32_t best_area = 0;
        for (uint32_t i = 0; i < rx6600_edid_mode_count; i++) {
            const rx6600_edid_mode_t *m = &rx6600_edid_modes[i];
            uint32_t area = (uint32_t)m->width * m->height;
            if (area > best_area && m->width <= rx6600_mode_max_w &&
                m->height <= rx6600_mode_max_h &&
                !rx6600_mode_listed(out, n, m->width, m->height)) {
                best = (int)i;
                best_area = area;
            }
        }
        if (best < 0) {
            break;
        }
        out[n].width = rx6600_edid_modes[best].width;
        out[n].height = rx6600_edid_modes[best].height;
        out[n].bpp = 32;
        n++;
    }
    return (int)n;
}
