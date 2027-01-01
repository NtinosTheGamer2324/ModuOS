// SPDX-License-Identifier: BSD-2-Clause
/* Included by rx6600_sqrm.c. */
static int rx6600_blit_buffer(const framebuffer_t *fb, uint32_t dst_x,
                              uint32_t dst_y, const void *src_pixels,
                              uint32_t src_pitch, uint32_t width,
                              uint32_t height) {
    if (!fb || !src_pixels || fb->bpp != 32 ||
        (uint64_t)dst_x + width > fb->width ||
        (uint64_t)dst_y + height > fb->height ||
        (uint64_t)width * 4 > src_pitch ||
        (uint64_t)dst_x * 4 + (uint64_t)width * 4 > fb->pitch) {
        return -1;
    }
    // Zero-copy GPU blit (level 6) when it measured faster, else a CPU copy.
    // Either way the pixels are on screen when this returns 0: callers do not
    // all check the result, so the blit is never handed back to them.
    return rx6600_blit_to_fb(fb, dst_x, dst_y, src_pixels, src_pitch,
                             width, height);
}

// Write-combining lets the CPU send whole cache lines over PCIe. An uncached
// mapping sends every pixel as its own transaction, which is very slow.
static void *rx6600_map_fb(uint64_t phys, uint64_t bytes) {
    if (rx6600_api->sdk_version >= SQRM_SDK_VERSION_MAKE(2, 2) &&
        rx6600_api->ioremap_wc) {
        void *wc = rx6600_api->ioremap_wc(phys, bytes);
        if (wc) {
            rx6600_log_string("[RX6600] framebuffer mapped write-combining\n");
            return wc;
        }
    }
    rx6600_log_string("[RX6600] framebuffer mapped uncached (slow)\n");
    return rx6600_api->ioremap_guarded(phys, bytes);
}

// Returns all-ones, without touching the bus, for an index outside the BAR.
static uint32_t rx6600_log_reg(const volatile uint32_t *mmio, uint64_t size,
                               const char *label, uint32_t index) {
    uint32_t value = 0xFFFFFFFFu;
    if ((uint64_t)index * 4 + 4 <= size) {
        value = rx6600_read_reg(mmio, index);
    }
    rx6600_log_value(label, value);
    return value;
}

// The firmware framebuffer as the bootloader saw it. It cross-checks the
// address read back from the display hardware.
static void rx6600_log_boot_framebuffer(uint64_t vram_bar) {
    const uint8_t *info = rx6600_api->multiboot2_header;
    if (!info) {
        rx6600_log_string("[RX6600] no multiboot2 info\n");
        return;
    }

    uint32_t total = rx6600_le32(info);
    for (uint64_t off = 8; off + 8 <= total;) {
        uint32_t type = rx6600_le32(info + off);
        uint32_t size = rx6600_le32(info + off + 4);
        if (type == 0 || size < 8 || off + size > total) {
            break;
        }
        if (type == 8 && size >= 28) {
            uint64_t addr = rx6600_le32(info + off + 8) |
                            ((uint64_t)rx6600_le32(info + off + 12) << 32);
            rx6600_log_value("boot fb phys: ", addr);
            rx6600_log_value("boot fb pitch bytes: ", rx6600_le32(info + off + 16));
            rx6600_log_value("boot fb width: ", rx6600_le32(info + off + 20));
            rx6600_log_value("boot fb height: ", rx6600_le32(info + off + 24));
            if (vram_bar && addr >= vram_bar) {
                rx6600_log_value("boot fb offset from BAR0: ", addr - vram_bar);
            }
            return;
        }
        off += ((uint64_t)size + 7) & ~7ull;
    }
    rx6600_log_string("[RX6600] no framebuffer tag\n");
}

// ---- set_mode -------------------------------------------------------------
//
// The monitor stays on the timing the firmware set (its native size). Any
// source size up to that is scaled to the screen by pipe 0's DSCL, keeping the
// aspect ratio, so only HUBP0 and DSCL0 are reprogrammed, under the OTG update
// lock. Pixel clock and link are not touched. This is what amdgpu calls
// "aspect" scaling. Register use follows Linux dpp1_dscl_set_scaler_manual_scale,
// calculate_init_and_vp and hubp2_program_size.

// DMU segment 2.
#define RX6600_OTG0_H_BLANK         0x1B2Bu
#define RX6600_OTG0_V_BLANK         0x1B36u
#define RX6600_OTG0_CONTROL         0x1B41u
#define RX6600_OTG0_UPDATE_LOCK     0x1B8Bu
#define RX6600_OTG0_GLOBAL_CNTL2    0x1B92u
#define RX6600_DSCL0_SCL_MODE       0x0CFBu
#define RX6600_DSCL0_TAP_CONTROL    0x0CFCu
#define RX6600_DSCL0_CONTROL        0x0CFDu
#define RX6600_DSCL0_2TAP_CONTROL   0x0CFEu
#define RX6600_DSCL0_H_RATIO        0x0D00u
#define RX6600_DSCL0_H_INIT         0x0D01u
#define RX6600_DSCL0_H_RATIO_C      0x0D02u
#define RX6600_DSCL0_H_INIT_C       0x0D03u
#define RX6600_DSCL0_V_RATIO        0x0D04u
#define RX6600_DSCL0_V_INIT         0x0D05u
#define RX6600_DSCL0_V_RATIO_C      0x0D07u
#define RX6600_DSCL0_V_INIT_C       0x0D08u
#define RX6600_DSCL0_AUTOCAL        0x0D0Cu
#define RX6600_DSCL0_RECOUT_START   0x0D11u
#define RX6600_DSCL0_RECOUT_SIZE    0x0D12u

#define RX6600_DSCL_MODE_444_RGB    1u
#define RX6600_MODE_MIN_W           320u
#define RX6600_MODE_MIN_H           200u

struct rx6600_mode {
    volatile uint32_t *mmio;
    uint64_t size;
    uint32_t dmu;               // segment 2, 0 until usable
    uint32_t native_w, native_h;
    uint32_t boot_w, boot_h, boot_pitch, boot_pitch_reg;
    void *addr;                 // mapping big enough for every mode
    uint64_t phys, room;        // VRAM behind the CPU address, BAR left
    uint32_t hratio;            // current horizontal scale ratio, U3.19
};

static struct rx6600_mode rx6600_mode;

// rx6600_cursor.c
static void rx6600_cursor_init(uint64_t vram_bar, uint64_t bar_size);
static void rx6600_cursor_refresh(void);
static int rx6600_cursor_lock(void);
static void rx6600_cursor_unlock(void);

static uint32_t rx6600_mode_rd(uint32_t reg) {
    uint32_t index = rx6600_mode.dmu + reg;
    if ((uint64_t)index * 4 + 4 > rx6600_mode.size) {
        return 0xFFFFFFFFu;
    }
    return rx6600_read_reg(rx6600_mode.mmio, index);
}

static void rx6600_mode_wr(uint32_t reg, uint32_t value) {
    uint32_t index = rx6600_mode.dmu + reg;
    if ((uint64_t)index * 4 + 4 <= rx6600_mode.size) {
        rx6600_mode.mmio[index] = value;
    }
}

static void rx6600_mode_setup(volatile uint32_t *mmio, uint64_t size,
                              const struct rx6600_bases *b) {
    rx6600_mode.mmio = mmio;
    rx6600_mode.size = size;
    rx6600_mode.dmu = b->dmu;
}

// The active size of an OTG blank register: start in 0..14, end in 16..30.
static uint32_t rx6600_mode_active(uint32_t blank) {
    uint32_t start = blank & 0x7FFFu, end = (blank >> 16) & 0x7FFFu;
    return start > end ? start - end : 0u;
}

// Linear surfaces need a pitch that is a multiple of 256 bytes.
static uint32_t rx6600_mode_pitch(uint32_t width) {
    return (width * 4u + 255u) & ~255u;
}

// True if pipe 0 and OTG 0 look the way set_mode expects them.
static int rx6600_mode_check(const framebuffer_t *fb, uint64_t bar_left) {
    if (!rx6600_mode.dmu || !(rx6600_mode_rd(RX6600_OTG0_CONTROL) & 1u)) {
        return 0;
    }
    uint32_t w = rx6600_mode_active(rx6600_mode_rd(RX6600_OTG0_H_BLANK));
    uint32_t h = rx6600_mode_active(rx6600_mode_rd(RX6600_OTG0_V_BLANK));
    if (w < fb->width || h < fb->height || w > 4096u || h > 2160u ||
        rx6600_mode_rd(RX6600_DSCL0_RECOUT_SIZE) != ((h << 16) | w) ||
        rx6600_mode_rd(RX6600_HUBP_VIEWPORT) !=
            ((fb->height << 16) | fb->width) ||
        (rx6600_mode_rd(RX6600_DSCL0_SCL_MODE) & 7u) !=
            RX6600_DSCL_MODE_444_RGB ||
        (uint64_t)rx6600_mode_pitch(w) * h > bar_left) {
        return 0;
    }
    rx6600_mode.native_w = w;
    rx6600_mode.native_h = h;
    rx6600_mode.boot_w = fb->width;
    rx6600_mode.boot_h = fb->height;
    rx6600_mode.boot_pitch = fb->pitch;
    rx6600_mode.boot_pitch_reg = rx6600_mode_rd(RX6600_HUBP_PITCH);
    rx6600_mode_max_w = w;
    rx6600_mode_max_h = h;
    rx6600_mode.phys = fb->phys_addr;
    rx6600_mode.room = bar_left;
    rx6600_mode.hratio = 1u << 19;
    return 1;
}

struct rx6600_scale {
    uint32_t x, y, w, h;        // where the picture lands on the screen
    uint32_t hratio, vratio;    // source / destination, U3.19
    uint32_t htaps, vtaps;
};

// Largest centred rectangle with the source's aspect ratio. Source sizes never
// exceed the native size, so this only ever upscales (ratio <= 1).
static void rx6600_scale_calc(uint32_t src_w, uint32_t src_h,
                              struct rx6600_scale *s) {
    uint32_t nw = rx6600_mode.native_w, nh = rx6600_mode.native_h;
    s->w = nw;
    s->h = nh;
    if ((uint64_t)src_w * nh > (uint64_t)src_h * nw) {
        s->h = (uint32_t)((uint64_t)src_h * nw / src_w) & ~1u;
    } else {
        s->w = (uint32_t)((uint64_t)src_w * nh / src_h) & ~1u;
    }
    s->x = (nw - s->w) / 2u;
    s->y = (nh - s->h) / 2u;
    s->hratio = (uint32_t)(((uint64_t)src_w << 19) / s->w);
    s->vratio = (uint32_t)(((uint64_t)src_h << 19) / s->h);
    // As Linux: one tap when nothing is scaled, else two (bilinear).
    s->htaps = src_w == s->w ? 1u : 2u;
    s->vtaps = src_h == s->h ? 1u : 2u;
}

// init = (ratio + taps + 1) / 2, as U4.19 split into the INT and FRAC fields.
static uint32_t rx6600_scale_init(uint32_t ratio, uint32_t taps) {
    uint32_t init = (ratio + ((taps + 1u) << 19)) / 2u;
    return ((init >> 19) << 24) | ((init & 0x7FFFFu) << 5);
}

static void rx6600_scale_write(const struct rx6600_scale *s) {
    uint32_t taps = (s->vtaps - 1u) | ((s->htaps - 1u) << 4) |
                    ((s->vtaps - 1u) << 8) | ((s->htaps - 1u) << 12);
    // Hardcoded 2-tap coefficients, so no coefficient RAM has to be loaded.
    uint32_t hardcode = (s->htaps == 2u ? 1u : 0u) |
                        (s->vtaps == 2u ? 1u << 16 : 0u);
    uint32_t hinit = rx6600_scale_init(s->hratio, s->htaps);
    uint32_t vinit = rx6600_scale_init(s->vratio, s->vtaps);

    rx6600_mode_wr(RX6600_DSCL0_AUTOCAL, 0);
    rx6600_mode_wr(RX6600_DSCL0_CONTROL, 0);
    rx6600_mode_wr(RX6600_DSCL0_RECOUT_START, (s->y << 16) | s->x);
    rx6600_mode_wr(RX6600_DSCL0_RECOUT_SIZE, (s->h << 16) | s->w);
    rx6600_mode_wr(RX6600_DSCL0_H_RATIO, s->hratio << 5);
    rx6600_mode_wr(RX6600_DSCL0_V_RATIO, s->vratio << 5);
    rx6600_mode_wr(RX6600_DSCL0_H_RATIO_C, s->hratio << 5);
    rx6600_mode_wr(RX6600_DSCL0_V_RATIO_C, s->vratio << 5);
    rx6600_mode_wr(RX6600_DSCL0_H_INIT, hinit);
    rx6600_mode_wr(RX6600_DSCL0_V_INIT, vinit);
    rx6600_mode_wr(RX6600_DSCL0_H_INIT_C, hinit);
    rx6600_mode_wr(RX6600_DSCL0_V_INIT_C, vinit);
    rx6600_mode_wr(RX6600_DSCL0_TAP_CONTROL, taps);
    rx6600_mode_wr(RX6600_DSCL0_2TAP_CONTROL, hardcode);
}

static int rx6600_mode_program(uint32_t width, uint32_t height,
                               uint32_t pitch_reg,
                               const struct rx6600_scale *scale) {
    rx6600_mode_wr(RX6600_OTG0_GLOBAL_CNTL2,
        rx6600_mode_rd(RX6600_OTG0_GLOBAL_CNTL2) & ~(7u << 25));   // OTG 0
    rx6600_mode_wr(RX6600_OTG0_UPDATE_LOCK, 1u);
    int locked = 0;
    for (uint32_t i = 0; i < 1000u && !locked; i++) {
        locked = (rx6600_mode_rd(RX6600_OTG0_UPDATE_LOCK) >> 8) & 1u;
    }
    if (locked) {
        rx6600_mode_wr(RX6600_HUBP_VIEWPORT, (height << 16) | width);
        rx6600_mode_wr(RX6600_HUBP_PITCH, pitch_reg);
        rx6600_scale_write(scale);
        // Writing the low address last queues the flip.
        uint32_t high = rx6600_mode_rd(RX6600_HUBP_ADDR_HIGH);
        uint32_t low = rx6600_mode_rd(RX6600_HUBP_ADDR);
        rx6600_mode_wr(RX6600_HUBP_ADDR_HIGH, high);
        rx6600_mode_wr(RX6600_HUBP_ADDR, low);
    }
    rx6600_mode_wr(RX6600_OTG0_UPDATE_LOCK, 0u);
    return locked ? 0 : -1;
}

// Accepts any size up to the native one, listed by the monitor or not. There
// is no shortcut for the current size: the firmware's own mode is unscaled, so
// asking for it again is how it gets scaled to the full screen.
static int rx6600_set_mode(uint32_t width, uint32_t height, uint32_t bpp) {
    if (bpp != 32 || !rx6600_api->gfx_update_framebuffer ||
        width < RX6600_MODE_MIN_W || height < RX6600_MODE_MIN_H ||
        width > rx6600_mode.native_w || height > rx6600_mode.native_h) {
        rx6600_log_string("[RX6600] set_mode: unsupported mode\n");
        return -1;
    }

    struct rx6600_scale scale;
    rx6600_scale_calc(width, height, &scale);
    if (!scale.w || !scale.h) {
        return -1;
    }

    uint32_t pitch = rx6600_mode_pitch(width);
    volatile uint32_t *pixels = rx6600_mode.addr;
    for (uint64_t i = 0; i < (uint64_t)pitch / 4u * height; i++) {
        pixels[i] = 0;
    }

    // Linux writes pitch - 1 in pixels, bits 0..13.
    uint32_t pitch_reg = (rx6600_mode.boot_pitch_reg & ~0x3FFFu) |
                         (pitch / 4u - 1u);
    // The cursor takes the same OTG update lock, so keep it out until the new
    // mode and scale ratio are both in place.
    if (rx6600_cursor_lock() != 0) {
        rx6600_log_string("[RX6600] set_mode: cursor busy\n");
        return -1;
    }
    int programmed = rx6600_mode_program(width, height, pitch_reg, &scale);
    if (programmed == 0) {
        rx6600_mode.hratio = scale.hratio;
    }
    rx6600_cursor_unlock();
    if (programmed != 0) {
        rx6600_log_string("[RX6600] set_mode: update lock not granted\n");
        return -1;
    }

    rx6600_gpu.fb.addr = rx6600_mode.addr;
    rx6600_gpu.fb.width = width;
    rx6600_gpu.fb.height = height;
    rx6600_gpu.fb.pitch = pitch;
    rx6600_gpu.fb.size_bytes = (uint64_t)pitch * height;
    int rc = rx6600_api->gfx_update_framebuffer(&rx6600_gpu.fb);
    rx6600_cursor_refresh();

    rx6600_api->sleep_ms(50);
    rx6600_log_value("set_mode: viewport: ",
                     rx6600_mode_rd(RX6600_HUBP_VIEWPORT));
    rx6600_log_value("set_mode: pitch: ", rx6600_mode_rd(RX6600_HUBP_PITCH));
    rx6600_log_value("set_mode: recout start: ",
                     rx6600_mode_rd(RX6600_DSCL0_RECOUT_START));
    rx6600_log_value("set_mode: recout size: ",
                     rx6600_mode_rd(RX6600_DSCL0_RECOUT_SIZE));
    // Bits 28..30 report underflow.
    rx6600_log_value("set_mode: hubp cntl: ",
                     rx6600_mode_rd(RX6600_HUBP_CNTL));
    return rc == 0 ? 0 : -1;
}

// The current mode, the monitor's modes that fit the screen, and the native and
// boot sizes in case the EDID could not be read.
static int rx6600_mode_list(gfx_mode_t *out, uint32_t max_modes) {
    int rc = rx6600_enumerate_modes(out, max_modes);
    if (rc < 0) {
        return rc;
    }
    uint32_t n = (uint32_t)rc;
    const uint32_t extra[2][2] = {
        {rx6600_mode.native_w, rx6600_mode.native_h},
        {rx6600_mode.boot_w, rx6600_mode.boot_h},
    };
    for (uint32_t i = 0; i < 2u && n < max_modes; i++) {
        if (!rx6600_mode_listed(out, n, extra[i][0], extra[i][1])) {
            out[n].width = extra[i][0];
            out[n].height = extra[i][1];
            out[n].bpp = 32;
            n++;
        }
    }
    return (int)n;
}

// Adopt the bootloader's current scanout without changing display registers.
static int rx6600_register_boot_framebuffer(uint64_t vram_bar,
                                             uint64_t vram_size) {
    const uint8_t *info = rx6600_api->multiboot2_header;
    if (!info || !rx6600_api->gfx_register_framebuffer) {
        return rx6600_fail_probe("framebuffer API or boot info unavailable");
    }

    uint32_t total = rx6600_le32(info);
    if (total < 16) {
        return rx6600_fail_probe("invalid multiboot2 info size");
    }

    for (uint64_t off = 8; off + 8 <= total;) {
        uint32_t type = rx6600_le32(info + off);
        uint32_t tag_size = rx6600_le32(info + off + 4);
        if (type == 0 || tag_size < 8 || off + tag_size > total) {
            break;
        }
        if (type == 8) {
            if (tag_size < 38) {
                return rx6600_fail_probe("short framebuffer tag");
            }
            uint64_t phys = rx6600_le32(info + off + 8) |
                            ((uint64_t)rx6600_le32(info + off + 12) << 32);
            uint32_t pitch = rx6600_le32(info + off + 16);
            uint32_t width = rx6600_le32(info + off + 20);
            uint32_t height = rx6600_le32(info + off + 24);
            uint8_t bpp = info[off + 28];
            uint8_t fb_type = info[off + 29];
            uint64_t bytes = (uint64_t)pitch * height;

            if (fb_type != 1 || bpp != 32 || !width || !height ||
                width > UINT32_MAX / 4u || pitch < width * 4u ||
                !pitch || bytes / pitch != height ||
                phys < vram_bar || phys - vram_bar > vram_size ||
                bytes > vram_size - (phys - vram_bar)) {
                return rx6600_fail_probe("unsupported or out-of-range boot framebuffer");
            }

            void *addr = rx6600_map_fb(phys, bytes);
            if (!addr) {
                return rx6600_fail_probe("boot framebuffer mapping failed");
            }

            rx6600_gpu.fb.addr = addr;
            rx6600_gpu.fb.phys_addr = phys;
            rx6600_gpu.fb.size_bytes = bytes;
            rx6600_gpu.fb.width = width;
            rx6600_gpu.fb.height = height;
            rx6600_gpu.fb.pitch = pitch;
            rx6600_gpu.fb.bpp = bpp;
            rx6600_gpu.fb.fmt = FB_FMT_XRGB8888;
            rx6600_gpu.fb.red_pos = info[off + 32];
            rx6600_gpu.fb.red_mask_size = info[off + 33];
            rx6600_gpu.fb.green_pos = info[off + 34];
            rx6600_gpu.fb.green_mask_size = info[off + 35];
            rx6600_gpu.fb.blue_pos = info[off + 36];
            rx6600_gpu.fb.blue_mask_size = info[off + 37];
            rx6600_gpu.enumerate_modes = rx6600_enumerate_modes;
            rx6600_gpu.flush = rx6600_flush;
            rx6600_gpu.blit_buffer = rx6600_blit_buffer;
            rx6600_gpu.fill_rect32_native = rx6600_fill_rect32_native;
            rx6600_gpu.caps = SQRM_GPU_CAP_BLIT_BUF;
            // Safe to advertise early: the fill hook falls back to the CPU.
            if (rx6600_sdma.probe_ok) {
                rx6600_gpu.caps |= SQRM_GPU_CAP_2D_ACCEL;
            }

            rx6600_gpu.blit_rect32 = rx6600_blit_rect32;

            // The buffer for every mode is mapped here, during module init:
            // the kernel only allows ioremap on the boot CPU, and set_mode
            // can run on any of them.
            if (rx6600_mode_check(&rx6600_gpu.fb,
                                  vram_size - (phys - vram_bar)) &&
                (rx6600_mode.addr = rx6600_map_fb(phys,
                     (uint64_t)rx6600_mode_pitch(rx6600_mode.native_w) *
                     rx6600_mode.native_h)) != NULL) {
                rx6600_gpu.fb.addr = rx6600_mode.addr;
                rx6600_gpu.set_mode = rx6600_set_mode;
                rx6600_gpu.enumerate_modes = rx6600_mode_list;
                rx6600_log_string("[RX6600] set_mode available\n");
                rx6600_cursor_init(vram_bar, vram_size);
            } else {
                rx6600_log_string("[RX6600] set_mode not available\n");
            }

            if (rx6600_api->gfx_register_framebuffer(&rx6600_gpu) != 0) {
                return rx6600_fail_probe("graphics core rejected boot framebuffer");
            }
            rx6600_log_string("[RX6600] stage 6 boot framebuffer adopted\n");
            return 0;
        }
        off += ((uint64_t)tag_size + 7) & ~7ull;
    }
    return rx6600_fail_probe("no boot framebuffer tag");
}