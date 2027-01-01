// SPDX-License-Identifier: BSD-2-Clause
/* Included by rx6600_psp_ring.c, before rx6600_psp_run. */

// Loads SDMA, CP and RLC firmware through the PSP ring, then starts RLC
// autoload, as psp_load_non_psp_fw does in Linux for this chip.

#define RX6600_LOAD_GFX_FW           1
#define RX6600_PSP_CMD_AUTOLOAD_RLC  0x21u

// One piece of a firmware file. off_at and size_at are header byte offsets
// of the fields that give the piece's position and length.
struct rx6600_gfxfw_part {
    uint32_t type, off_at, size_at;
};

static int rx6600_psp_load_part(volatile uint32_t *mmio, uint32_t mp0,
                                uint64_t mc, uint32_t *seq, uint32_t type,
                                const uint8_t *data, uint32_t size) {
    struct rx6600_component c = {data, size};
    uint64_t fw_mc = mc + RX6600_STAGE_OFFSET;
    uint32_t args[4] = {(uint32_t)fw_mc, (uint32_t)(fw_mc >> 32), size, type};
    rx6600_log_value("loading fw type: ", type);
    if (rx6600_stage_component(mmio, "staged fw: ", &c) != 0) {
        return -1;
    }
    return rx6600_ring_submit(mmio, mp0, mc, (*seq)++,
                              RX6600_PSP_CMD_LOAD_IP_FW, args, 4, NULL);
}

// Gets a file and checks its common header. Returns the length, or 0.
static size_t rx6600_gfxfw_read(const char *name, const uint8_t **file) {
    size_t len;
    if (rx6600_fw_get(name, file, &len) != 0 ||
        len < 44u || rx6600_le32(*file) != len) {
        rx6600_log_string("[RX6600] cannot get ");
        rx6600_log_string(name);
        rx6600_log_string("\n");
        return 0;
    }
    rx6600_log_string("[RX6600] ");
    rx6600_log_string(name);
    rx6600_log_string("\n");
    return len;
}

static int rx6600_gfxfw_send(volatile uint32_t *mmio, uint32_t mp0,
                             uint64_t mc, uint32_t *seq, uint32_t type,
                             const uint8_t *file, size_t len,
                             uint32_t off, uint32_t size) {
    if (!size || size > RX6600_STAGE_SIZE || off > len || size > len - off) {
        return rx6600_fail_probe("firmware piece out of bounds");
    }
    return rx6600_psp_load_part(mmio, mp0, mc, seq, type, file + off, size);
}

#define RX6600_DMUB_FILE             "dimgrey_cavefish_dmcub.bin"
#define RX6600_PSP_FW_TYPE_DMUB      51u

static uint32_t rx6600_sdma_level(void);    // rx6600_sdma.c
static int rx6600_dmub_fw_loaded;           // read by rx6600_dmub.c

// Common header, then inst_const_bytes (offset 32) and bss_data_bytes (36).
// PSP gets the whole instruction region, as in amdgpu_ucode.c.
static void rx6600_psp_load_dmub(volatile uint32_t *mmio, uint32_t mp0,
                                 uint64_t mc, uint32_t seq) {
    const uint8_t *file;
    size_t len = rx6600_gfxfw_read(RX6600_DMUB_FILE, &file);
    if (len >= 40u &&
        rx6600_gfxfw_send(mmio, mp0, mc, &seq, RX6600_PSP_FW_TYPE_DMUB,
                          file, len, rx6600_le32(file + 24),
                          rx6600_le32(file + 32)) == 0) {
        rx6600_dmub_fw_loaded = 1;
    }
    rx6600_log_string(rx6600_dmub_fw_loaded
        ? "[RX6600] DMUB firmware accepted by PSP\n"
        : "[RX6600] DMUB firmware NOT loaded\n");
}

static int rx6600_psp_load_gfx(volatile uint32_t *mmio, uint32_t mp0,
                               uint64_t mc, uint32_t seq) {
    // PSP types: SDMA0 9, CE 3, PFP 2, ME 1, MEC 4.
    static const struct { const char *name; uint32_t type; } whole[] = {
        {"dimgrey_cavefish_sdma.bin", 9u},
        {"dimgrey_cavefish_ce.bin", 3u},
        {"dimgrey_cavefish_pfp.bin", 2u},
        {"dimgrey_cavefish_me.bin", 1u},
    };
    // RLC header 2.x: restore lists (CNTL, GPM, SRM), IRAM, DRAM, then RLC_G
    // from the common header. Order matters: RLC_G is last.
    static const struct rx6600_gfxfw_part rlc[] = {
        {22u, 120u, 116u}, {20u, 136u, 132u}, {21u, 152u, 148u},
        {26u, 160u, 156u}, {48u, 168u, 164u}, {8u, 24u, 20u},
    };

    const uint8_t *file;
    int result = -1;
    size_t len;

    for (uint32_t i = 0; i < sizeof(whole) / sizeof(whole[0]); i++) {
        len = rx6600_gfxfw_read(whole[i].name, &file);
        if (!len ||
            rx6600_gfxfw_send(mmio, mp0, mc, &seq, whole[i].type, file, len,
                              rx6600_le32(file + 24),
                              rx6600_le32(file + 20)) != 0) {
            goto out;
        }
    }

    // MEC1 and MEC2 each have a file. Both go without the jump table.
    static const char *const mec[] = {
        "dimgrey_cavefish_mec.bin", "dimgrey_cavefish_mec2.bin",
    };
    for (uint32_t i = 0; i < 2; i++) {
        len = rx6600_gfxfw_read(mec[i], &file);
        if (!len) {
            goto out;
        }
        uint32_t jt_bytes = rx6600_le32(file + 40) * 4u;
        uint32_t mec_size = rx6600_le32(file + 20);
        if (jt_bytes >= mec_size ||
            rx6600_gfxfw_send(mmio, mp0, mc, &seq, 4u, file, len,
                              rx6600_le32(file + 24),
                              mec_size - jt_bytes) != 0) {
            goto out;
        }
    }

    len = rx6600_gfxfw_read("dimgrey_cavefish_rlc.bin", &file);
    if (len < 172u || rx6600_le16(file + 8) != 2u ||
        rx6600_le16(file + 10) < 2u) {
        rx6600_fail_probe("unexpected RLC firmware header");
        goto out;
    }
    for (uint32_t i = 0; i < sizeof(rlc) / sizeof(rlc[0]); i++) {
        if (rx6600_gfxfw_send(mmio, mp0, mc, &seq, rlc[i].type, file, len,
                              rx6600_le32(file + rlc[i].off_at),
                              rx6600_le32(file + rlc[i].size_at)) != 0) {
            goto out;
        }
    }

    result = rx6600_ring_submit(mmio, mp0, mc, seq,
                                RX6600_PSP_CMD_AUTOLOAD_RLC, NULL, 0, NULL);
    // Level 9. A failure here leaves the earlier stages as they were.
    if (result == 0 && rx6600_sdma_level() >= 9u) {
        rx6600_psp_load_dmub(mmio, mp0, mc, seq + 1u);
    }
out:
    rx6600_log_string(result == 0 ? "[RX6600] GFX FIRMWARE LOADED\n"
                                  : "[RX6600] GFX FIRMWARE FAILED\n");
    return result;
}