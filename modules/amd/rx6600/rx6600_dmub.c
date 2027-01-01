// SPDX-License-Identifier: BSD-2-Clause
/* Included by rx6600_sqrm.c, after rx6600_display.c.
 *
 * Starts the display microcontroller (DMUB). On DCN 3.0.2, amdgpu sends
 * "set pixel clock" and the other VBIOS commands to it through a ring buffer
 * in VRAM. PSP has already loaded its code (rx6600_gfxfw.c); this sets up the
 * data windows and the ring, releases it and checks that it takes a command.
 *
 * Sequence and layout follow Linux dmub_srv.c, dmub_dcn20.c, dmub_dcn30.c and
 * amdgpu_dm_dmub.c. SPDX-License-Identifier of those sources: MIT.
 * Level 9.
 */

// DMU segment 2 (dcn_3_0_2_offset.h).
#define RX6600_CC_DC_PIPE_DIS           0x00CAu
#define RX6600_DMUB_REGION5_OFFSET      0x0198u     // then OFFSET_HIGH
#define RX6600_DMUB_REGION5_TOP         0x01A2u
#define RX6600_DMUB_CW_BASE(n)          (0x01A5u + (n))
#define RX6600_DMUB_CW_TOP(n)           (0x01ADu + (n))
#define RX6600_DMUB_CW_OFFSET(n)        (0x01B5u + 2u * (n))    // then HIGH
#define RX6600_DMUB_SEC_CNTL            0x01CEu
#define RX6600_DMUB_INBOX1_BASE         0x01D4u
#define RX6600_DMUB_INBOX1_SIZE         0x01D5u
#define RX6600_DMUB_INBOX1_WPTR         0x01D6u
#define RX6600_DMUB_INBOX1_RPTR         0x01D7u
#define RX6600_DMUB_OUTBOX0_BASE        0x01D8u
#define RX6600_DMUB_OUTBOX0_SIZE        0x01D9u
#define RX6600_DMUB_OUTBOX1_BASE        0x01DCu
#define RX6600_DMUB_OUTBOX1_SIZE        0x01DDu
#define RX6600_DMUB_OUTBOX1_WPTR        0x01DEu
#define RX6600_DMUB_OUTBOX1_RPTR        0x01DFu
#define RX6600_DMUB_SCRATCH0            0x01E3u     // firmware boot status
#define RX6600_DMUB_SCRATCH7            0x01EAu     // GPINT response
#define RX6600_DMUB_SCRATCH14           0x01F1u     // boot options
#define RX6600_DMUB_SCRATCH15           0x01F2u     // PSP version
#define RX6600_DMUB_CNTL                0x01F6u
#define RX6600_DMUB_GPINT_DATAIN1       0x01F8u
#define RX6600_MMHUBBUB_SOFT_RESET      0x0341u

#define RX6600_DMUB_CNTL_ENABLE         (1u << 16)
#define RX6600_DMUB_CNTL_SOFT_RESET     (1u << 17)
#define RX6600_DMUB_CNTL_TRACEPORT      (1u << 19)
#define RX6600_DMUB_WINDOW_ENABLE       (1u << 31)

// Addresses as the microcontroller sees them.
#define RX6600_DMUB_CW0_ADDR            0x60000000u
#define RX6600_DMUB_CW3_ADDR            0x63000000u
#define RX6600_DMUB_CW4_ADDR            0x64000000u
#define RX6600_DMUB_CW5_ADDR            0x65000000u
#define RX6600_DMUB_CW6_ADDR            0x66000000u
#define RX6600_DMUB_REGION5_ADDR        0xA0000000u

#define RX6600_DMUB_RB_SIZE             0x2000u     // 128 commands of 64 bytes
#define RX6600_DMUB_CMD_DWORDS          16u
// RX6600_DMUB_VRAM_OFFSET: see rx6600_vram.c
// RX6600_DMUB_VRAM_SIZE: see rx6600_vram.c
#define RX6600_DMUB_REGION_MAX          (4u << 20)

struct rx6600_dmub {
    volatile uint32_t *mmio;
    uint64_t size;
    uint32_t base;          // DMU segment 2
    uint64_t mc;            // GPU address of VRAM offset 0
    uint32_t used;          // bytes of the VRAM area handed out
    uint32_t mailbox;       // VRAM offset of inbox1 within the area
};

static uint32_t rx6600_dmub_rd(const struct rx6600_dmub *d, uint32_t reg) {
    return rx6600_display_read(d->mmio, d->size, d->base + reg);
}

static void rx6600_dmub_wr(const struct rx6600_dmub *d, uint32_t reg,
                           uint32_t value) {
    if ((uint64_t)(d->base + reg) * 4 + 4 <= d->size) {
        d->mmio[d->base + reg] = value;
    }
}

static void rx6600_dmub_update(const struct rx6600_dmub *d, uint32_t reg,
                               uint32_t mask, uint32_t value) {
    rx6600_dmub_wr(d, reg, (rx6600_dmub_rd(d, reg) & ~mask) | (value & mask));
}

// Takes a 64 KiB aligned piece of the area and fills it: src, then zeros.
// Returns its offset within the area.
static uint32_t rx6600_dmub_region(struct rx6600_dmub *d, const uint8_t *src,
                                   uint32_t src_len, uint32_t size) {
    uint32_t at = d->used;
    uint32_t copy = (src_len + 3u) & ~3u;
    rx6600_write_vram(d->mmio, RX6600_DMUB_VRAM_OFFSET + at, src, src_len);
    if (size > copy) {
        rx6600_write_vram(d->mmio, RX6600_DMUB_VRAM_OFFSET + at + copy, NULL,
                          size - copy);
    }
    d->used = at + ((size + 0xFFFFu) & ~0xFFFFu);
    return at;
}

// One cache window: VRAM area offset `at`, `bytes` long, seen at `addr`.
static void rx6600_dmub_window(const struct rx6600_dmub *d, uint32_t n,
                               uint32_t at, uint32_t addr, uint32_t bytes) {
    uint64_t gpu = d->mc + RX6600_DMUB_VRAM_OFFSET + at;
    rx6600_dmub_wr(d, RX6600_DMUB_CW_OFFSET(n), (uint32_t)gpu);
    rx6600_dmub_wr(d, RX6600_DMUB_CW_OFFSET(n) + 1u, (uint32_t)(gpu >> 32));
    rx6600_dmub_wr(d, RX6600_DMUB_CW_BASE(n), addr);
    rx6600_dmub_wr(d, RX6600_DMUB_CW_TOP(n),
                   ((addr + bytes) & 0x1FFFFFFFu) | RX6600_DMUB_WINDOW_ENABLE);
}

static void rx6600_dmub_reset(const struct rx6600_dmub *d) {
    if (!(rx6600_dmub_rd(d, RX6600_DMUB_CNTL) & RX6600_DMUB_CNTL_SOFT_RESET)) {
        // GPINT: status 1, command STOP_FW (2).
        rx6600_dmub_wr(d, RX6600_DMUB_GPINT_DATAIN1, (1u << 28) | (2u << 16));
        for (uint32_t ms = 0; ms < 100u &&
             rx6600_dmub_rd(d, RX6600_DMUB_SCRATCH7) != 0xDEADDEADu; ms++) {
            rx6600_api->sleep_ms(1);
        }
        rx6600_dmub_wr(d, RX6600_DMUB_GPINT_DATAIN1, 0);
    }
    rx6600_dmub_update(d, RX6600_DMUB_CNTL, RX6600_DMUB_CNTL_SOFT_RESET,
                       RX6600_DMUB_CNTL_SOFT_RESET);
    rx6600_dmub_update(d, RX6600_DMUB_CNTL, RX6600_DMUB_CNTL_ENABLE, 0);
    rx6600_dmub_update(d, RX6600_MMHUBBUB_SOFT_RESET, 1u << 8, 1u << 8);
    rx6600_dmub_wr(d, RX6600_DMUB_INBOX1_RPTR, 0);
    rx6600_dmub_wr(d, RX6600_DMUB_INBOX1_WPTR, 0);
    rx6600_dmub_wr(d, RX6600_DMUB_OUTBOX1_RPTR, 0);
    rx6600_dmub_wr(d, RX6600_DMUB_OUTBOX1_WPTR, 0);
    rx6600_dmub_wr(d, RX6600_DMUB_SCRATCH0, 0);
}

// Size from the firmware's metadata if plausible, else the Linux default.
static uint32_t rx6600_dmub_meta_size(uint32_t value, uint32_t fallback) {
    return value && value <= RX6600_DMUB_REGION_MAX ? value : fallback;
}

// file is dimgrey_cavefish_dmcub.bin. Lays out the windows and starts the core.
static int rx6600_dmub_boot(struct rx6600_dmub *d, const uint8_t *file,
                            size_t len, const uint8_t *rom, uint32_t rom_len) {
    if (len < 40u) {
        return -1;
    }
    uint32_t off = rx6600_le32(file + 24);
    uint32_t inst = rx6600_le32(file + 32);
    uint32_t bss = rx6600_le32(file + 36);
    if (off > len || inst <= 0x200u || inst > len - off ||
        bss > len - off - inst) {
        rx6600_log_string("[RX6600] dmub: bad firmware header\n");
        return -1;
    }
    // The instruction region has a 256 byte PSP header and footer.
    uint32_t inst_size = inst - 0x200u;

    // 64 bytes of metadata, 0x24 before the end of bss (or instructions).
    const uint8_t *blob = bss ? file + off + inst : file + off + 0x100u;
    uint32_t blob_len = bss ? bss : inst_size;
    uint32_t state_size = 64u << 10, trace_size = 64u << 10;
    if (blob_len >= 64u + 0x24u) {
        const uint8_t *meta = blob + blob_len - 0x24u - 64u;
        if (rx6600_le32(meta) == 0x444D5542u) {
            state_size = rx6600_dmub_meta_size(rx6600_le32(meta + 4),
                                               state_size);
            trace_size = rx6600_dmub_meta_size(rx6600_le32(meta + 8),
                                               trace_size);
            rx6600_log_value("dmub: firmware version: ",
                             rx6600_le32(meta + 12));
        }
    }

    if (rom_len > RX6600_ROM_MAX || bss > RX6600_DMUB_REGION_MAX) {
        return -1;
    }

    rx6600_dmub_reset(d);

    d->used = 0;
    uint32_t data_at = rx6600_dmub_region(d, file + off + inst, bss, bss);
    uint32_t bios_at = rx6600_dmub_region(d, rom, rom_len, rom_len);
    d->mailbox = rx6600_dmub_region(d, NULL, 0, 2u * RX6600_DMUB_RB_SIZE);
    uint32_t trace_at = rx6600_dmub_region(d, NULL, 0, trace_size);
    uint32_t state_at = rx6600_dmub_region(d, NULL, 0, state_size);

    uint32_t inst_window = (inst_size + 63u) & ~63u;
    uint32_t data_size = (bss + 63u) & ~63u;
    if (data_size) {
        rx6600_dmub_window(d, 2, data_at, RX6600_DMUB_CW0_ADDR + inst_window,
                           data_size);
    }
    rx6600_dmub_window(d, 3, bios_at, RX6600_DMUB_CW3_ADDR,
                       (rom_len + 63u) & ~63u);
    rx6600_dmub_window(d, 4, d->mailbox, RX6600_DMUB_CW4_ADDR,
                       2u * RX6600_DMUB_RB_SIZE);
    rx6600_dmub_window(d, 5, trace_at, RX6600_DMUB_CW5_ADDR, trace_size);

    uint64_t trace_gpu = d->mc + RX6600_DMUB_VRAM_OFFSET + trace_at;
    rx6600_dmub_wr(d, RX6600_DMUB_REGION5_OFFSET, (uint32_t)trace_gpu);
    rx6600_dmub_wr(d, RX6600_DMUB_REGION5_OFFSET + 1u,
                   (uint32_t)(trace_gpu >> 32));
    rx6600_dmub_wr(d, RX6600_DMUB_REGION5_TOP,
                   (trace_size - 1u) | RX6600_DMUB_WINDOW_ENABLE);

    rx6600_dmub_window(d, 6, state_at, RX6600_DMUB_CW6_ADDR, state_size);

    rx6600_dmub_wr(d, RX6600_DMUB_OUTBOX0_BASE,
                   RX6600_DMUB_REGION5_ADDR + 16u);
    rx6600_dmub_wr(d, RX6600_DMUB_OUTBOX0_SIZE, trace_size - 16u);
    rx6600_dmub_wr(d, RX6600_DMUB_INBOX1_BASE, RX6600_DMUB_CW4_ADDR);
    rx6600_dmub_wr(d, RX6600_DMUB_INBOX1_SIZE, RX6600_DMUB_RB_SIZE);
    rx6600_dmub_wr(d, RX6600_DMUB_OUTBOX1_BASE,
                   RX6600_DMUB_CW4_ADDR + RX6600_DMUB_RB_SIZE);
    rx6600_dmub_wr(d, RX6600_DMUB_OUTBOX1_SIZE, RX6600_DMUB_RB_SIZE);

    // Release.
    rx6600_dmub_wr(d, RX6600_DMUB_SCRATCH14, 0);
    rx6600_dmub_update(d, RX6600_MMHUBBUB_SOFT_RESET, 1u << 8, 0);
    rx6600_dmub_wr(d, RX6600_DMUB_SCRATCH15, 0);
    rx6600_dmub_update(d, RX6600_DMUB_CNTL,
                       RX6600_DMUB_CNTL_ENABLE | RX6600_DMUB_CNTL_TRACEPORT,
                       RX6600_DMUB_CNTL_ENABLE | RX6600_DMUB_CNTL_TRACEPORT);
    rx6600_dmub_update(d, RX6600_DMUB_CNTL, RX6600_DMUB_CNTL_SOFT_RESET, 0);

    // Bit 0: DAL firmware, bit 1: mailbox ready.
    uint32_t status = 0;
    for (uint32_t ms = 0; ms < 500u; ms++) {
        status = rx6600_dmub_rd(d, RX6600_DMUB_SCRATCH0);
        if (status != 0xFFFFFFFFu && (status & 3u) == 3u) {
            break;
        }
        rx6600_api->sleep_ms(1);
    }
    rx6600_log_value("dmub: boot status: ", status);
    rx6600_log_value("dmub: cntl: ", rx6600_dmub_rd(d, RX6600_DMUB_CNTL));
    rx6600_log_value("dmub: sec cntl: ",
                     rx6600_dmub_rd(d, RX6600_DMUB_SEC_CNTL));
    return status != 0xFFFFFFFFu && (status & 3u) == 3u ? 0 : -1;
}

// Queues one command and waits until the firmware has taken it.
static int rx6600_dmub_send(struct rx6600_dmub *d,
                            const uint32_t cmd[RX6600_DMUB_CMD_DWORDS]) {
    uint32_t wptr = rx6600_dmub_rd(d, RX6600_DMUB_INBOX1_WPTR);
    if (wptr >= RX6600_DMUB_RB_SIZE || wptr % 64u) {
        return -1;
    }
    uint64_t at = RX6600_DMUB_VRAM_OFFSET + d->mailbox + wptr;
    rx6600_write_vram(d->mmio, at, (const uint8_t *)cmd, 64u);
    uint32_t back[RX6600_DMUB_CMD_DWORDS];
    rx6600_read_vram(d->mmio, at, back, 64u);      // flush before the doorbell

    uint32_t next = (wptr + 64u) % RX6600_DMUB_RB_SIZE;
    rx6600_dmub_wr(d, RX6600_DMUB_INBOX1_WPTR, next);
    for (uint32_t ms = 0; ms < 200u; ms++) {
        if (rx6600_dmub_rd(d, RX6600_DMUB_INBOX1_RPTR) == next) {
            return 0;
        }
        rx6600_api->sleep_ms(1);
    }
    return -1;
}

// DMUB_CMD__VBIOS / SET_PIXEL_CLOCK with set_pixel_clock_parameter_v1_7, as
// set_pixel_clock_v7 builds it for HDMI and DVI at 8 bits per colour.
static void rx6600_dmub_pixel_clock_cmd(uint32_t cmd[RX6600_DMUB_CMD_DWORDS],
                                        uint32_t pixel_khz, uint32_t phy,
                                        uint32_t dig_mode, uint32_t otg) {
    for (uint32_t i = 0; i < RX6600_DMUB_CMD_DWORDS; i++) {
        cmd[i] = 0;
    }
    uint32_t encoder = phy < 2u ? 0x1Eu : phy < 4u ? 0x20u : 0x21u;
    cmd[0] = 128u | (2u << 8) | (12u << 24);    // type, sub type, payload bytes
    cmd[1] = pixel_khz * 10u;                   // in 100 Hz units
    cmd[2] = (20u + phy) | (encoder << 8) | (dig_mode << 16);  // PLL, encoder
    cmd[3] = otg;                               // crtc_id
}

static void rx6600_dmub_start(volatile uint32_t *mmio, uint64_t size,
                              const struct rx6600_bases *b) {
    if (!rx6600_dmub_fw_loaded) {
        rx6600_log_string("[RX6600] dmub: skipped, no firmware\n");
        return;
    }
    uint32_t fb = rx6600_read_reg(mmio, b->gc + RX6600_GC_FB_LOCATION_BASE);
    struct rx6600_dmub d = {mmio, size, b->dmu,
                            (uint64_t)(fb & RX6600_FB_BASE_MASK) << 24, 0, 0};
    if (!(rx6600_dmub_rd(&d, RX6600_CC_DC_PIPE_DIS) & (1u << 16))) {
        rx6600_log_string("[RX6600] dmub: disabled on this chip\n");
        return;
    }
    if (((uint64_t)rx6600_read_reg(mmio, RX6600_REG_CONFIG_MEMSIZE) << 20) <
        RX6600_DMUB_VRAM_OFFSET + RX6600_DMUB_VRAM_SIZE) {
        return;
    }

    const uint8_t *file;
    uint8_t *rom = rx6600_rom;
    size_t len, rom_len = rx6600_rom_len;
    if (rx6600_fw_get(RX6600_DMUB_FILE, &file, &len) != 0 || !rom) {
        rx6600_log_string("[RX6600] dmub: missing firmware or VBIOS\n");
    } else if (rx6600_dmub_boot(&d, file, len, rom, (uint32_t)rom_len) != 0) {
        rx6600_log_string("[RX6600] DMUB FAILED to boot\n");
    } else {
        uint32_t cmd[RX6600_DMUB_CMD_DWORDS] = {0};     // DMUB_CMD__NULL
        if (rx6600_dmub_send(&d, cmd) == 0) {
            rx6600_log_string("[RX6600] DMUB RUNNING, command ring works\n");
        } else {
            rx6600_log_value("dmub: rptr: ",
                             rx6600_dmub_rd(&d, RX6600_DMUB_INBOX1_RPTR));
            rx6600_log_string("[RX6600] DMUB did not take the command\n");
        }
        // The pixel clock command for the preferred mode. Not sent: Linux only
        // sends it with the output switched off, which is not written yet.
        for (uint32_t i = 0; i < rx6600_edid_mode_count; i++) {
            if (rx6600_edid_modes[i].preferred) {
                rx6600_dmub_pixel_clock_cmd(cmd, rx6600_edid_modes[i].pixel_khz,
                    rx6600_active_phy, rx6600_active_dig_mode, 0);
                rx6600_log_value("pixel clock cmd 0: ", cmd[0]);
                rx6600_log_value("pixel clock cmd 1: ", cmd[1]);
                rx6600_log_value("pixel clock cmd 2: ", cmd[2]);
                break;
            }
        }
    }
}