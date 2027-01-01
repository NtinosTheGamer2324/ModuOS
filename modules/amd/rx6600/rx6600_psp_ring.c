// SPDX-License-Identifier: BSD-2-Clause
/* Included by rx6600_sqrm.c. */

// PSP kernel-mode (GPCOM) ring, following Linux psp_v11_0.c and amdgpu_psp.c.
// Everything lives in VRAM and is accessed through MM_INDEX/MM_DATA, so no
// HDP flush is needed. Sequence: LOAD_TOC, LOAD_IP_FW (SMU), SETUP_TMR.

#define RX6600_MP0_C2PMSG_64        0x0080u
#define RX6600_MP0_C2PMSG_67        0x0083u   // ring write pointer, in dwords
#define RX6600_MP0_C2PMSG_69        0x0085u
#define RX6600_MP0_C2PMSG_70        0x0086u
#define RX6600_MP0_C2PMSG_71        0x0087u

// RX6600_PSP_RING_OFFSET: see rx6600_vram.c
#define RX6600_PSP_CMD_OFFSET       (RX6600_PSP_RING_OFFSET + 0x1000u)
#define RX6600_PSP_FENCE_OFFSET     (RX6600_PSP_RING_OFFSET + 0x2000u)
#define RX6600_PSP_RING_SIZE        0x1000u
#define RX6600_PSP_FRAME_DWORDS     16u

#define RX6600_PSP_RING_TYPE_KM     (2u << 16)
#define RX6600_PSP_DESTROY_RINGS    0x00030000u
#define RX6600_PSP_CMD_LOAD_TOC     0x20u
#define RX6600_PSP_CMD_SETUP_TMR    0x05u
#define RX6600_PSP_CMD_LOAD_IP_FW   0x06u
#define RX6600_PSP_FW_TYPE_SMU      18u

#define RX6600_SMC_FILE             "dimgrey_cavefish_smc.bin"
// PSP keeps the TMR for as long as the GPU is powered. 4 MiB aligned.
// RX6600_TMR_VRAM_OFFSET: see rx6600_vram.c
// RX6600_TMR_MAX: see rx6600_vram.c

static int rx6600_psp_wait_64(volatile uint32_t *mmio, uint32_t mp0,
                              uint32_t mask) {
    uint32_t value = 0;
    for (uint32_t ms = 0; ms < RX6600_PSP_TIMEOUT_MS; ms++) {
        value = rx6600_read_reg(mmio, mp0 + RX6600_MP0_C2PMSG_64);
        if (value != 0xFFFFFFFFu && (value & mask) == 0x80000000u) {
            return 0;
        }
        rx6600_api->sleep_ms(1);
    }
    rx6600_log_value("psp c2pmsg_64: ", value);
    return -1;
}

// Submits one command and waits for its fence. args starts at byte 28 of
// struct psp_gfx_cmd_resp. tmr_size may be NULL.
static int rx6600_ring_submit(volatile uint32_t *mmio, uint32_t mp0,
                              uint64_t mc, uint32_t seq, uint32_t cmd_id,
                              const uint32_t *args, uint32_t num_args,
                              uint32_t *tmr_size) {
    uint64_t cmd_mc = mc + RX6600_PSP_CMD_OFFSET;
    uint64_t fence_mc = mc + RX6600_PSP_FENCE_OFFSET;

    rx6600_write_vram(mmio, RX6600_PSP_CMD_OFFSET, NULL, 0x1000u);
    rx6600_write_vram(mmio, RX6600_PSP_CMD_OFFSET + 8u,
                      (const uint8_t *)&cmd_id, 4);
    rx6600_write_vram(mmio, RX6600_PSP_CMD_OFFSET + 28u,
                      (const uint8_t *)args, num_args * 4u);

    uint32_t frame[RX6600_PSP_FRAME_DWORDS] = {0};
    frame[0] = (uint32_t)cmd_mc;
    frame[1] = (uint32_t)(cmd_mc >> 32);
    frame[3] = (uint32_t)fence_mc;
    frame[4] = (uint32_t)(fence_mc >> 32);
    frame[5] = seq;

    uint32_t wptr = rx6600_read_reg(mmio, mp0 + RX6600_MP0_C2PMSG_67);
    if (wptr >= RX6600_PSP_RING_SIZE / 4u ||
        wptr % RX6600_PSP_FRAME_DWORDS) {
        rx6600_log_value("psp ring wptr: ", wptr);
        return rx6600_fail_probe("bad PSP ring write pointer");
    }
    rx6600_write_vram(mmio, RX6600_PSP_RING_OFFSET + wptr * 4u,
                      (const uint8_t *)frame, sizeof(frame));
    mmio[mp0 + RX6600_MP0_C2PMSG_67] =
        (wptr + RX6600_PSP_FRAME_DWORDS) % (RX6600_PSP_RING_SIZE / 4u);

    uint32_t fence = 0;
    for (uint32_t ms = 0; ms < RX6600_PSP_TIMEOUT_MS && fence != seq; ms++) {
        rx6600_api->sleep_ms(1);
        rx6600_read_vram(mmio, RX6600_PSP_FENCE_OFFSET, &fence, 4);
    }

    uint32_t status = 0;
    rx6600_read_vram(mmio, RX6600_PSP_CMD_OFFSET + 864u, &status, 4);
    if (tmr_size) {
        rx6600_read_vram(mmio, RX6600_PSP_CMD_OFFSET + 880u, tmr_size, 4);
    }
    rx6600_log_value("psp command id: ", cmd_id);
    rx6600_log_value("psp fence: ", fence);
    rx6600_log_value("psp status: ", status);
    return (fence == seq && status == 0) ? 0 : -1;
}

#define RX6600_LOAD_SMU 1

static int rx6600_psp_load_smu(volatile uint32_t *mmio, uint32_t mp0,
                               uint64_t mc, uint32_t seq) {
    const uint8_t *file;
    size_t len;
    if (rx6600_fw_get(RX6600_SMC_FILE, &file, &len) != 0 ||
        len < 32u || rx6600_le32(file) != len) {
        return rx6600_fail_probe("cannot get " RX6600_SMC_FILE);
    }
    // common_firmware_header: ucode size at 20, ucode offset at 24.
    uint32_t size = rx6600_le32(file + 20);
    uint32_t offset = rx6600_le32(file + 24);
    if (!size || size > RX6600_STAGE_SIZE || offset > len ||
        size > len - offset) {
        return rx6600_fail_probe("invalid SMU firmware header");
    }
    struct rx6600_component c = {file + offset, size};
    uint64_t fw_mc = mc + RX6600_STAGE_OFFSET;
    uint32_t args[4] = {(uint32_t)fw_mc, (uint32_t)(fw_mc >> 32),
                        size, RX6600_PSP_FW_TYPE_SMU};
    rx6600_log_value("smu ucode version: ", rx6600_le32(file + 16));
    if (rx6600_stage_component(mmio, "staged smu: ", &c) != 0) {
        return -1;
    }
    return rx6600_ring_submit(mmio, mp0, mc, seq, RX6600_PSP_CMD_LOAD_IP_FW,
                              args, 4, NULL);
}

#include "rx6600_gfxfw.c"

static int rx6600_psp_run(volatile uint32_t *mmio,
                          const struct rx6600_bases *b,
                          const struct rx6600_component *toc) {
    uint32_t mp0 = b->mp0;
    uint32_t fb = rx6600_read_reg(mmio, b->gc + RX6600_GC_FB_LOCATION_BASE);
    uint64_t mc = (uint64_t)(fb & RX6600_FB_BASE_MASK) << 24;
    uint64_t toc_mc = mc + RX6600_STAGE_OFFSET;
    uint64_t ring_mc = mc + RX6600_PSP_RING_OFFSET;

    if (rx6600_stage_component(mmio, "staged toc: ", toc) != 0) {
        return -1;
    }
    rx6600_write_vram(mmio, RX6600_PSP_RING_OFFSET, NULL, 0x3000u);

    if (rx6600_psp_wait_64(mmio, mp0, 0x80000000u) != 0) {
        return rx6600_fail_probe("sOS not ready for ring creation");
    }
    mmio[mp0 + RX6600_MP0_C2PMSG_69] = (uint32_t)ring_mc;
    mmio[mp0 + RX6600_MP0_C2PMSG_70] = (uint32_t)(ring_mc >> 32);
    mmio[mp0 + RX6600_MP0_C2PMSG_71] = RX6600_PSP_RING_SIZE;
    mmio[mp0 + RX6600_MP0_C2PMSG_64] = RX6600_PSP_RING_TYPE_KM;
    rx6600_api->sleep_ms(20);
    if (rx6600_psp_wait_64(mmio, mp0, 0x8000FFFFu) != 0) {
        return rx6600_fail_probe("PSP ring creation failed");
    }
    rx6600_log_string("[RX6600] psp ring created\n");

    int result = -1;
    uint32_t tmr_size = 0;
    uint32_t toc_args[3] = {(uint32_t)toc_mc, (uint32_t)(toc_mc >> 32),
                            toc->size};
    if (rx6600_ring_submit(mmio, mp0, mc, 1, RX6600_PSP_CMD_LOAD_TOC,
                           toc_args, 3, &tmr_size) == 0) {
        rx6600_log_value("psp tmr size: ", tmr_size);
        if (!tmr_size || tmr_size > RX6600_TMR_MAX || (tmr_size & 0xFFFu)) {
            rx6600_fail_probe("implausible TMR size");
        } else if (!RX6600_LOAD_SMU ||
                   rx6600_psp_load_smu(mmio, mp0, mc, 2) == 0) {
            // Flag bit 1: both GPU (MC) and VRAM physical address are given.
            uint64_t tmr_mc = mc + RX6600_TMR_VRAM_OFFSET;
            uint32_t tmr_args[6] = {
                (uint32_t)tmr_mc, (uint32_t)(tmr_mc >> 32), tmr_size, 2u,
                (uint32_t)RX6600_TMR_VRAM_OFFSET,
                (uint32_t)(RX6600_TMR_VRAM_OFFSET >> 32)
            };
            result = rx6600_ring_submit(mmio, mp0, mc, RX6600_LOAD_SMU ? 3 : 2,
                                        RX6600_PSP_CMD_SETUP_TMR,
                                        tmr_args, 6, NULL);
            if (result == 0 && RX6600_LOAD_GFX_FW) {
                result = rx6600_psp_load_gfx(mmio, mp0, mc, 4);
            }
        }
    }

    mmio[mp0 + RX6600_MP0_C2PMSG_64] = RX6600_PSP_DESTROY_RINGS;
    rx6600_api->sleep_ms(20);
    if (rx6600_psp_wait_64(mmio, mp0, 0x80000000u) != 0) {
        rx6600_log_string("[RX6600] psp ring destroy not acknowledged\n");
    }
    rx6600_log_string(result == 0 ? "[RX6600] STAGE 2 PASSED\n"
                                  : "[RX6600] STAGE 2 FAILED\n");
    return result;
}

static int rx6600_psp_toc_stage(volatile uint32_t *mmio,
                                const struct rx6600_bases *b) {
    const uint8_t *file;
    int result = -1;
    size_t len;
    struct rx6600_psp_fw fw;
    struct rx6600_component toc;
    // parse_sos validates the header; the TOC descriptor is at byte 44.
    if (rx6600_fw_get(RX6600_SOS_FILE, &file, &len) == 0 &&
        rx6600_parse_sos(file, len, &fw) == 0 &&
        rx6600_component(fw.sys.data, rx6600_le32(file + 20),
                         file + 44, &toc) == 0) {
        result = rx6600_psp_run(mmio, b, &toc);
    }
    return result;
}