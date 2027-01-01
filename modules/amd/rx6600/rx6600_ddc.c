// SPDX-License-Identifier: BSD-2-Clause
/* Included by rx6600_sqrm.c, after rx6600_vbios.c and before rx6600_edid.c. */

// Reads the EDID from the monitor the firmware lit up.
//
// Which connectors exist and which DDC line each one uses comes from the VBIOS
// display object table. Which connector is in use, and whether it carries DP or
// TMDS, comes from the enabled DIG back end. DP goes through the AUX engine
// (I2C over AUX), HDMI/DVI through the DC_I2C engine.
//
// Sequences follow Linux DC: bios_parser2.c, gpio/hw_ddc.c, dce/dce_i2c_hw.c,
// dce/dce_aux.c and drm_edid.c. The only bytes written to the monitor are the
// EDID segment and offset pointers.

#define RX6600_DDC_LINES        5u          // DCN 3.0.2

// DMU segment 1.
#define RX6600_USEC_TIME_BASE   0x007Bu

// DMU segment 2.
#define RX6600_I2C_CONTROL      0x1E98u
#define RX6600_I2C_ARBITRATION  0x1E99u
#define RX6600_I2C_SW_STATUS    0x1E9Bu
#define RX6600_I2C_HW_STATUS    0x1E9Cu     // + line
#define RX6600_I2C_SPEED        0x1EA2u     // + line * 2
#define RX6600_I2C_SETUP        0x1EA3u     // + line * 2
#define RX6600_I2C_TRANSACTION0 0x1EAEu     // + transaction
#define RX6600_I2C_DATA         0x1EB2u
#define RX6600_AUX_BASE         0x1F50u     // + line * 0x1C
#define RX6600_AUX_STRIDE       0x1Cu
#define RX6600_AUX_CONTROL      0u
#define RX6600_AUX_SW_CONTROL   1u
#define RX6600_AUX_ARB          2u
#define RX6600_AUX_INT          3u
#define RX6600_AUX_SW_STATUS    4u
#define RX6600_AUX_SW_DATA      6u
#define RX6600_DIG_BE_CNTL      0x20B0u     // + dig * 0x100
#define RX6600_DIG_BE_EN_CNTL   0x20B1u
#define RX6600_DIG_STRIDE       0x100u
#define RX6600_DDC_MASK         0x28D0u     // + line * 4
#define RX6600_DDC_A            0x28D1u
#define RX6600_PHY_AUX_CNTL     0x28FFu
#define RX6600_AUX_CTRL_5       0x291Du

// AUX_SW_STATUS error bits: timeouts, HPD low, invalid reply.
#define RX6600_AUX_ERR_TIMEOUT  0x000000F0u
#define RX6600_AUX_ERR_HPD      0x00000200u
#define RX6600_AUX_ERR_REPLY    0x00D04000u

#define RX6600_AUX_I2C_WRITE    0x0u
#define RX6600_AUX_I2C_READ     0x1u
#define RX6600_AUX_I2C_MOT      0x4u        // middle of transaction

#define RX6600_DDC_EDID_ADDR    0x50u
#define RX6600_DDC_SEGMENT_ADDR 0x30u

struct rx6600_ddc_bus {
    volatile uint32_t *mmio;
    uint64_t size;
    uint32_t dmu1;      // segment 1
    uint32_t dmu;       // segment 2
    uint32_t line;      // DDC line, 0 based
    int aux;            // DP: I2C over AUX
};

static uint32_t rx6600_ddc_rd_abs(const struct rx6600_ddc_bus *bus,
                                  uint32_t index) {
    if ((uint64_t)index * 4 + 4 > bus->size) {
        return 0xFFFFFFFFu;
    }
    return rx6600_read_reg(bus->mmio, index);
}

static uint32_t rx6600_ddc_rd(const struct rx6600_ddc_bus *bus, uint32_t reg) {
    return rx6600_ddc_rd_abs(bus, bus->dmu + reg);
}

static void rx6600_ddc_wr(const struct rx6600_ddc_bus *bus, uint32_t reg,
                          uint32_t value) {
    if ((uint64_t)(bus->dmu + reg) * 4 + 4 <= bus->size) {
        bus->mmio[bus->dmu + reg] = value;
    }
}

static void rx6600_ddc_update(const struct rx6600_ddc_bus *bus, uint32_t reg,
                              uint32_t mask, uint32_t value) {
    rx6600_ddc_wr(bus, reg,
                  (rx6600_ddc_rd(bus, reg) & ~mask) | (value & mask));
}

// ---- Pad routing --------------------------------------------------------

struct rx6600_ddc_pad {
    uint32_t mask, phy_aux, aux_ctrl;
};

static void rx6600_ddc_pad_open(const struct rx6600_ddc_bus *bus,
                                struct rx6600_ddc_pad *saved) {
    uint32_t mask_reg = RX6600_DDC_MASK + bus->line * 4u;
    saved->mask = rx6600_ddc_rd(bus, mask_reg);
    saved->phy_aux = rx6600_ddc_rd(bus, RX6600_PHY_AUX_CNTL);
    saved->aux_ctrl = rx6600_ddc_rd(bus, RX6600_AUX_CTRL_5);

    // Hand clock (bit 0) and data (bit 8) to the hardware engines.
    uint32_t mask = saved->mask & ~((1u << 0) | (1u << 8));
    uint32_t i2c_mode = 1u << (12u + bus->line);
    if (bus->aux) {
        rx6600_ddc_wr(bus, mask_reg, mask | (1u << 16));       // AUX pad mode
        rx6600_ddc_update(bus, RX6600_AUX_CTRL_5, i2c_mode, 0);
    } else {
        mask |= (1u << 4) | (1u << 12);                        // pull-downs
        mask &= ~(1u << 16);
        rx6600_ddc_wr(bus, mask_reg, mask);
        rx6600_ddc_update(bus, RX6600_AUX_CTRL_5, i2c_mode, i2c_mode);
        uint32_t shift = 10u + bus->line * 2u;                 // AUX_PAD_RXSEL
        rx6600_ddc_update(bus, RX6600_PHY_AUX_CNTL, 3u << shift, 1u << shift);
    }
    rx6600_api->sleep_ms(3);
}

static void rx6600_ddc_pad_close(const struct rx6600_ddc_bus *bus,
                                 const struct rx6600_ddc_pad *saved) {
    rx6600_ddc_wr(bus, RX6600_AUX_CTRL_5, saved->aux_ctrl);
    rx6600_ddc_wr(bus, RX6600_PHY_AUX_CNTL, saved->phy_aux);
    rx6600_ddc_wr(bus, RX6600_DDC_MASK + bus->line * 4u, saved->mask);
}

// ---- DC_I2C engine (HDMI, DVI) -------------------------------------------

static void rx6600_i2c_release(const struct rx6600_ddc_bus *bus) {
    uint32_t status = rx6600_ddc_rd(bus, RX6600_I2C_SW_STATUS) & 3u;
    // Soft reset only while software owns the engine; always reset status.
    rx6600_ddc_update(bus, RX6600_I2C_CONTROL, (1u << 1) | (1u << 3),
                      (status == 1u ? (1u << 1) : 0u) | (1u << 3));
    rx6600_ddc_update(bus, RX6600_I2C_ARBITRATION, 1u << 21, 1u << 21);
    // Linux releases twice if the engine stays owned by software.
    if (((rx6600_ddc_rd(bus, RX6600_I2C_ARBITRATION) >> 2) & 3u) == 1u) {
        rx6600_ddc_update(bus, RX6600_I2C_ARBITRATION, 1u << 21, 1u << 21);
    }
}

static int rx6600_i2c_acquire(const struct rx6600_ddc_bus *bus) {
    uint32_t arb = (rx6600_ddc_rd(bus, RX6600_I2C_ARBITRATION) >> 2) & 3u;
    if ((rx6600_ddc_rd(bus, RX6600_I2C_HW_STATUS + bus->line) & 3u) == 2u ||
        arb == 2u) {
        rx6600_log_string("[RX6600] ddc: i2c engine in use by firmware\n");
        return -1;
    }
    rx6600_ddc_update(bus, RX6600_I2C_CONTROL, 1u << 1, 0);    // soft reset off
    if (arb != 1u) {
        rx6600_ddc_update(bus, RX6600_I2C_ARBITRATION, 1u << 20, 1u << 20);
        if (((rx6600_ddc_rd(bus, RX6600_I2C_ARBITRATION) >> 2) & 3u) != 1u) {
            rx6600_log_string("[RX6600] ddc: cannot acquire i2c engine\n");
            return -1;
        }
    }

    // 100 kHz. The reference clock is reported in MHz; 100 MHz crystal if unset.
    uint32_t base = rx6600_ddc_rd_abs(bus, bus->dmu1 + RX6600_USEC_TIME_BASE);
    uint32_t ref_khz = (base & 0x7Fu) ? (base & 0x7Fu) * 1000u : 100000u;
    uint32_t xtal_div = (base >> 8) & 0x7Fu;
    if (!xtal_div) {
        xtal_div = 2;
    }
    uint32_t prescale = ref_khz / xtal_div / 100u;
    rx6600_ddc_update(bus, RX6600_I2C_SPEED + bus->line * 2u, 0xFFFF0303u,
                      (prescale << 16) | (2u << 8) | 2u);

    // Select the line, reset status.
    rx6600_ddc_update(bus, RX6600_I2C_CONTROL,
                      (1u << 0) | (1u << 2) | (1u << 3) |
                      (7u << 8) | (3u << 20),
                      (1u << 3) | (bus->line << 8));
    // Time limit 3, send-reset length, engine enable.
    rx6600_ddc_update(bus, RX6600_I2C_SETUP + bus->line * 2u,
                      0xFF000000u | (1u << 2) | (1u << 6),
                      (3u << 24) | (1u << 2) | (1u << 6));
    rx6600_ddc_update(bus, RX6600_I2C_ARBITRATION, 1u << 4, 0);
    return 0;
}

static void rx6600_i2c_transaction(const struct rx6600_ddc_bus *bus,
                                   uint32_t slot, int read, uint32_t count,
                                   int stop) {
    // RW, stop on NACK, start, stop, byte count (address not included).
    rx6600_ddc_update(bus, RX6600_I2C_TRANSACTION0 + slot,
                      0x03FF3101u,
                      (read ? 1u : 0u) | (1u << 8) | (1u << 12) |
                      (stop ? (1u << 13) : 0u) | (count << 16));
}

// Optional segment write, offset write, then one read with repeated starts.
static int rx6600_i2c_read(const struct rx6600_ddc_bus *bus, uint32_t segment,
                           uint32_t offset, uint8_t *out, uint32_t len) {
    if (rx6600_i2c_acquire(bus) != 0) {
        rx6600_i2c_release(bus);
        return -1;
    }

    uint8_t send[5];
    uint32_t n = 0, slot = 0;
    if (segment) {
        send[n++] = RX6600_DDC_SEGMENT_ADDR << 1;
        send[n++] = (uint8_t)segment;
        rx6600_i2c_transaction(bus, slot++, 0, 1, 0);
    }
    send[n++] = RX6600_DDC_EDID_ADDR << 1;
    send[n++] = (uint8_t)offset;
    rx6600_i2c_transaction(bus, slot++, 0, 1, 0);
    send[n++] = (RX6600_DDC_EDID_ADDR << 1) | 1u;
    rx6600_i2c_transaction(bus, slot++, 1, len, 1);

    // Fill the FIFO; the first write also sets the index to 0.
    for (uint32_t i = 0; i < n; i++) {
        rx6600_ddc_wr(bus, RX6600_I2C_DATA,
                      ((uint32_t)send[i] << 8) | (i == 0 ? 0x80000000u : 0u));
    }

    rx6600_ddc_update(bus, RX6600_I2C_CONTROL, 1u << 3, 1u << 3);
    rx6600_ddc_update(bus, RX6600_I2C_SETUP + bus->line * 2u,
                      0x00FFFF83u, 0);      // drive and delay fields
    rx6600_ddc_update(bus, RX6600_I2C_CONTROL,
                      (1u << 0) | (1u << 1) | (1u << 2) | (1u << 3) |
                      (3u << 20),
                      (slot - 1u) << 20);
    rx6600_ddc_update(bus, RX6600_I2C_CONTROL, 1u << 0, 1u << 0);   // GO

    // Done (bit 2), aborted (4), timeout (5) or stopped on NACK (8).
    uint32_t status = 0;
    for (uint32_t ms = 0; ms < 200u; ms++) {
        status = rx6600_ddc_rd(bus, RX6600_I2C_SW_STATUS);
        if ((status & 3u) != 1u && (status & 0x134u)) {
            break;
        }
        rx6600_api->sleep_ms(1);
    }

    int result = -1;
    if ((status & 0x134u) == 0x4u) {
        rx6600_ddc_wr(bus, RX6600_I2C_DATA, 0x80000001u | (n << 16));
        for (uint32_t i = 0; i < len; i++) {
            out[i] = (uint8_t)(rx6600_ddc_rd(bus, RX6600_I2C_DATA) >> 8);
        }
        result = 0;
    } else {
        rx6600_log_value("ddc: i2c failed, status: ", status);
    }
    rx6600_i2c_release(bus);
    return result;
}

// ---- AUX engine (DisplayPort) --------------------------------------------

static void rx6600_aux_release(const struct rx6600_ddc_bus *bus,
                               uint32_t base) {
    rx6600_ddc_update(bus, base + RX6600_AUX_ARB,
                      (1u << 16) | (1u << 17), 1u << 17);
}

static int rx6600_aux_acquire(const struct rx6600_ddc_bus *bus, uint32_t base) {
    if (((rx6600_ddc_rd(bus, base + RX6600_AUX_ARB) >> 2) & 3u) == 2u) {
        rx6600_log_string("[RX6600] ddc: aux engine in use by firmware\n");
        return -1;
    }
    uint32_t control = rx6600_ddc_rd(bus, base + RX6600_AUX_CONTROL);
    if (!(control & 1u)) {
        control |= 1u | (1u << 4);      // enable, reset
        rx6600_ddc_wr(bus, base + RX6600_AUX_CONTROL, control);
        for (uint32_t ms = 0; ms < 5u &&
             !(rx6600_ddc_rd(bus, base + RX6600_AUX_CONTROL) & (1u << 5));
             ms++) {
            rx6600_api->sleep_ms(1);
        }
        control &= ~(1u << 4);
        rx6600_ddc_wr(bus, base + RX6600_AUX_CONTROL, control);
        for (uint32_t ms = 0; ms < 5u &&
             (rx6600_ddc_rd(bus, base + RX6600_AUX_CONTROL) & (1u << 5));
             ms++) {
            rx6600_api->sleep_ms(1);
        }
    }
    rx6600_ddc_update(bus, base + RX6600_AUX_ARB, 1u << 16, 1u << 16);
    if (((rx6600_ddc_rd(bus, base + RX6600_AUX_ARB) >> 2) & 3u) != 1u) {
        rx6600_log_string("[RX6600] ddc: cannot acquire aux engine\n");
        rx6600_aux_release(bus, base);
        return -1;
    }
    return 0;
}

// One AUX transaction. Returns the data bytes received (0 for a write), or a
// negative value: -1 give up, -2 retry.
static int rx6600_aux_once(const struct rx6600_ddc_bus *bus, uint32_t command,
                           uint32_t address, uint8_t *data, uint32_t len,
                           uint32_t *reply) {
    uint32_t base = RX6600_AUX_BASE + bus->line * RX6600_AUX_STRIDE;
    int write = !(command & RX6600_AUX_I2C_READ);
    if (rx6600_aux_acquire(bus, base) != 0) {
        return -1;
    }

    rx6600_ddc_update(bus, base + RX6600_AUX_INT, 1u << 1, 1u << 1);  // ack
    for (uint32_t ms = 0; ms < 5u &&
         (rx6600_ddc_rd(bus, base + RX6600_AUX_SW_STATUS) & 1u); ms++) {
        rx6600_api->sleep_ms(1);
    }

    // Header: command and 20 bit address, then length - 1, then data.
    uint8_t msg[4u + 16u];
    uint32_t n = 0;
    msg[n++] = (uint8_t)((command << 4) | (address >> 16));
    msg[n++] = (uint8_t)(address >> 8);
    msg[n++] = (uint8_t)address;
    msg[n++] = (uint8_t)(len - 1u);
    for (uint32_t i = 0; write && i < len; i++) {
        msg[n++] = data[i];
    }
    rx6600_ddc_update(bus, base + RX6600_AUX_SW_CONTROL, 0x001F00F0u, n << 16);
    for (uint32_t i = 0; i < n; i++) {
        // Autoincrement disable (bit 31) on the first byte loads index 0.
        rx6600_ddc_wr(bus, base + RX6600_AUX_SW_DATA,
                      ((uint32_t)msg[i] << 8) | (i == 0 ? 0x80000000u : 0u));
    }
    rx6600_ddc_update(bus, base + RX6600_AUX_SW_CONTROL, 1u, 1u);   // GO

    uint32_t status = 0;
    for (uint32_t ms = 0; ms < 10u; ms++) {
        status = rx6600_ddc_rd(bus, base + RX6600_AUX_SW_STATUS);
        if (status & 1u) {
            break;
        }
        rx6600_api->sleep_ms(1);
    }

    int result = -2;
    uint32_t count = (status >> 24) & 0x1Fu;
    if (status & RX6600_AUX_ERR_HPD) {
        rx6600_log_string("[RX6600] ddc: aux says nothing is plugged in\n");
        result = -1;
    } else if (!(status & 1u) ||
               (status & (RX6600_AUX_ERR_TIMEOUT | RX6600_AUX_ERR_REPLY)) ||
               count == 0) {
        result = -2;
    } else {
        // Index 0, autoincrement off to load it, then switch to reading.
        rx6600_ddc_wr(bus, base + RX6600_AUX_SW_DATA, 0x80000001u);
        *reply = ((rx6600_ddc_rd(bus, base + RX6600_AUX_SW_DATA) >> 8) &
                  0xFFu) >> 4;
        count--;                                    // the reply byte
        if (*reply != 0) {
            result = 0;
        } else if (!write && count <= len) {
            for (uint32_t i = 0; i < count; i++) {
                data[i] = (uint8_t)(rx6600_ddc_rd(bus,
                                    base + RX6600_AUX_SW_DATA) >> 8);
            }
            result = (int)count;
        } else if (write) {
            result = 0;
        }
    }
    rx6600_aux_release(bus, base);
    return result;
}

// An I2C transfer of up to 16 bytes over AUX, with the retries DP requires.
static int rx6600_aux_i2c(const struct rx6600_ddc_bus *bus, uint32_t command,
                          uint32_t address, uint8_t *data, uint32_t len) {
    uint32_t timeouts = 0;
    for (uint32_t tries = 0; tries < 32u; tries++) {
        uint32_t reply = 0;
        int got = rx6600_aux_once(bus, command, address, data, len, &reply);
        if (got == -1) {
            return -1;
        }
        if (got == -2) {
            if (++timeouts >= 3u) {
                break;
            }
        } else if (reply == 0) {
            // A write is complete; a read must return everything asked for.
            if (!(command & RX6600_AUX_I2C_READ) || got == (int)len) {
                return 0;
            }
        } else if (reply != 0x2u && reply != 0x8u) {    // not AUX/I2C defer
            rx6600_log_value("ddc: aux nack, reply: ", reply);
            return -1;
        }
        rx6600_api->sleep_ms(1);
    }
    rx6600_log_string("[RX6600] ddc: aux transfer failed\n");
    return -1;
}

static int rx6600_aux_read(const struct rx6600_ddc_bus *bus, uint32_t segment,
                           uint32_t offset, uint8_t *out, uint32_t len) {
    uint8_t byte = (uint8_t)segment;
    if (segment &&
        rx6600_aux_i2c(bus, RX6600_AUX_I2C_WRITE | RX6600_AUX_I2C_MOT,
                       RX6600_DDC_SEGMENT_ADDR, &byte, 1) != 0) {
        return -1;
    }
    byte = (uint8_t)offset;
    if (rx6600_aux_i2c(bus, RX6600_AUX_I2C_WRITE | RX6600_AUX_I2C_MOT,
                       RX6600_DDC_EDID_ADDR, &byte, 1) != 0) {
        return -1;
    }
    for (uint32_t done = 0; done < len; done += 16u) {
        uint32_t chunk = len - done < 16u ? len - done : 16u;
        uint32_t mot = done + chunk < len ? RX6600_AUX_I2C_MOT : 0u;
        if (rx6600_aux_i2c(bus, RX6600_AUX_I2C_READ | mot,
                           RX6600_DDC_EDID_ADDR, out + done, chunk) != 0) {
            return -1;
        }
    }
    return 0;
}

// ---- EDID blocks ----------------------------------------------------------

static int rx6600_edid_block_ok(const uint8_t *block) {
    uint8_t sum = 0;
    for (uint32_t i = 0; i < 128u; i++) {
        sum = (uint8_t)(sum + block[i]);
    }
    return sum == 0;
}

static int rx6600_edid_header_ok(const uint8_t *block) {
    static const uint8_t magic[8] = {0, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0};
    for (uint32_t i = 0; i < 8u; i++) {
        if (block[i] != magic[i]) {
            return 0;
        }
    }
    return 1;
}

static int rx6600_ddc_read_block(const struct rx6600_ddc_bus *bus,
                                 uint32_t number, uint8_t *out) {
    for (uint32_t attempt = 0; attempt < 4u; attempt++) {
        struct rx6600_ddc_pad pad;
        rx6600_ddc_pad_open(bus, &pad);
        int result = bus->aux
            ? rx6600_aux_read(bus, number >> 1, (number & 1u) * 128u, out, 128u)
            : rx6600_i2c_read(bus, number >> 1, (number & 1u) * 128u, out, 128u);
        rx6600_ddc_pad_close(bus, &pad);

        if (result == 0 && rx6600_edid_block_ok(out) &&
            (number != 0 || rx6600_edid_header_ok(out))) {
            return 0;
        }
        rx6600_log_value("ddc: bad or missing EDID block: ", number);
        rx6600_api->sleep_ms(10);
    }
    return -1;
}

// Returns the bytes read, a multiple of 128, or 0.
static size_t rx6600_ddc_read_all(const struct rx6600_ddc_bus *bus,
                                  uint8_t *out, size_t capacity) {
    if (capacity < 128u || rx6600_ddc_read_block(bus, 0, out) != 0) {
        return 0;
    }
    uint32_t extensions = out[126];
    uint32_t blocks = 1;
    while (blocks <= extensions && (size_t)(blocks + 1u) * 128u <= capacity) {
        uint8_t *block = out + blocks * 128u;
        if (rx6600_ddc_read_block(bus, blocks, block) != 0) {
            break;
        }
        // HDMI 2.1 EDID extension override: the real count is in block 1.
        if (blocks == 1u && extensions == 1u && block[0] == 0x02 &&
            block[1] >= 3u && (block[4] >> 5) == 7u &&
            (block[4] & 0x1Fu) >= 2u && block[5] == 0x78u && block[6] > 1u) {
            extensions = block[6];
        }
        blocks++;
    }
    return (size_t)blocks * 128u;
}

// ---- Connectors (VBIOS) ----------------------------------------------------

struct rx6600_connector {
    uint8_t type;           // ATOM connector object id
    uint8_t transmitter;    // UNIPHY A = 0, same index as its DIG back end
    uint8_t line;           // DDC line, 0 based
};

#define RX6600_MAX_CONNECTORS       8u
#define RX6600_ATOM_GPIO_PIN_LUT    12u
#define RX6600_ATOM_DISPLAYOBJECT   22u

static uint32_t rx6600_atom_table(const uint8_t *rom, size_t len,
                                  uint32_t index) {
    if (len < 0x4Au || rom[0] != 0x55 || rom[1] != 0xAA) {
        return 0;
    }
    uint32_t hdr = rx6600_rom16(rom + 0x48);
    if ((size_t)hdr + 34u > len || rom[hdr + 4] != 'A' || rom[hdr + 5] != 'T' ||
        rom[hdr + 6] != 'O' || rom[hdr + 7] != 'M') {
        return 0;
    }
    size_t entry = (size_t)rx6600_rom16(rom + hdr + 32) + 4u + index * 2u;
    if (entry + 2u > len) {
        return 0;
    }
    uint32_t off = rx6600_rom16(rom + entry);
    if (!off || (size_t)off + 4u > len ||
        rx6600_rom16(rom + off) > len - off) {
        return 0;
    }
    return off;
}

// The DDC line of an i2c record id, through the GPIO pin table.
static int rx6600_atom_ddc_line(const uint8_t *rom, uint32_t lut, uint8_t id,
                                uint32_t dmu, uint8_t *line) {
    uint32_t size = rx6600_rom16(rom + lut);
    if (size < 12u || rom[lut + 3] != 1u) {
        return -1;
    }
    for (uint32_t pos = 4u; pos + 8u <= size; pos += 8u) {
        const uint8_t *pin = rom + lut + pos;
        if (pin[6] != id) {
            continue;
        }
        uint32_t delta = rx6600_le32(pin) - (dmu + RX6600_DDC_A);
        if (delta % 4u || delta / 4u >= RX6600_DDC_LINES) {
            return -1;
        }
        *line = (uint8_t)(delta / 4u);
        return 0;
    }
    return -1;
}

static uint32_t rx6600_atom_connectors(const uint8_t *rom, size_t len,
                                       uint32_t dmu,
                                       struct rx6600_connector *out) {
    uint32_t lut = rx6600_atom_table(rom, len, RX6600_ATOM_GPIO_PIN_LUT);
    uint32_t obj = rx6600_atom_table(rom, len, RX6600_ATOM_DISPLAYOBJECT);
    // Revisions 1.4 and 1.5 share the fields used here.
    if (!lut || !obj || rx6600_rom16(rom + obj) < 8u ||
        (rom[obj + 3] != 4u && rom[obj + 3] != 5u)) {
        rx6600_log_string("[RX6600] ddc: unsupported display object table\n");
        return 0;
    }

    uint32_t found = 0;
    uint32_t paths = rom[obj + 6];
    for (uint32_t i = 0; i < paths && found < RX6600_MAX_CONNECTORS; i++) {
        size_t path = (size_t)obj + 8u + i * 16u;
        if (path + 16u > len) {
            break;
        }
        uint32_t object = rx6600_rom16(rom + path);
        uint32_t encoder = rx6600_rom16(rom + path + 4);
        uint32_t id = encoder & 0xFFu, instance = (encoder >> 8) & 0xFu;
        if (((object >> 12) & 7u) != 3u || instance < 1u || instance > 2u ||
            (id != 0x1Eu && id != 0x20u && id != 0x21u)) {
            continue;       // not a connector on an internal UNIPHY
        }
        struct rx6600_connector c;
        c.type = (uint8_t)object;
        c.transmitter = (uint8_t)((id == 0x1Eu ? 0u : id == 0x20u ? 2u : 4u) +
                                  instance - 1u);

        size_t rec = (size_t)obj + rx6600_rom16(rom + path + 2);
        for (uint32_t r = 0; r < 64u && rec + 2u <= len; r++) {
            uint32_t type = rom[rec], size = rom[rec + 1];
            if (type == 0xFFu || size < 2u || rec + size > len) {
                break;
            }
            if (type == 1u && size >= 4u &&        // i2c record
                rx6600_atom_ddc_line(rom, lut, rom[rec + 2], dmu,
                                     &c.line) == 0) {
                out[found++] = c;
                break;
            }
            rec += size;
        }
    }
    return found;
}

// The output the EDID came from; rx6600_modeset.c needs both.
static uint32_t rx6600_active_phy;
static uint32_t rx6600_active_dig_mode;     // 0 until an output is found

// Finds the connector the firmware is driving and reads its EDID.
static size_t rx6600_ddc_read_edid(volatile uint32_t *mmio, uint64_t size,
                                   const struct rx6600_bases *b,
                                   uint8_t *out, size_t capacity) {
    if (!b->dmu1 || !b->dmu || !rx6600_api->fs_read_firmware_file) {
        return 0;
    }

    struct rx6600_connector connectors[RX6600_MAX_CONNECTORS];
    uint32_t count = 0;
    if (rx6600_rom) {
        count = rx6600_atom_connectors(rx6600_rom, rx6600_rom_len, b->dmu,
                                       connectors);
    }
    if (!count) {
        rx6600_log_string("[RX6600] ddc: no connector table\n");
        return 0;
    }

    struct rx6600_ddc_bus bus = {mmio, size, b->dmu1, b->dmu, 0, 0};
    for (uint32_t i = 0; i < count; i++) {
        const struct rx6600_connector *c = &connectors[i];
        uint32_t dig = c->transmitter * RX6600_DIG_STRIDE;
        uint32_t enable = rx6600_ddc_rd(&bus, RX6600_DIG_BE_EN_CNTL + dig);
        uint32_t mode = (rx6600_ddc_rd(&bus, RX6600_DIG_BE_CNTL + dig) >> 16) &
                        7u;
        rx6600_log_value("connector type: ", c->type);
        rx6600_log_value("  phy: ", c->transmitter);
        rx6600_log_value("  ddc line: ", c->line);
        rx6600_log_value("  dig enable: ", enable);
        rx6600_log_value("  dig mode: ", mode);

        // DIG_MODE: 0 DP, 2 DVI, 3 HDMI, 5 DP MST. A DP connector with a
        // passive HDMI adapter reports 2 or 3 and is read over I2C.
        if (enable == 0xFFFFFFFFu || !(enable & 1u) ||
            (mode != 0u && mode != 2u && mode != 3u && mode != 5u)) {
            continue;
        }
        bus.line = c->line;
        bus.aux = mode == 0u || mode == 5u;
        size_t got = rx6600_ddc_read_all(&bus, out, capacity);
        if (got) {
            rx6600_log_value("ddc: EDID bytes read: ", got);
            rx6600_active_phy = c->transmitter;
            rx6600_active_dig_mode = mode;
            return got;
        }
    }
    rx6600_log_string("[RX6600] ddc: no EDID from any active connector\n");
    return 0;
}