// SPDX-License-Identifier: BSD-2-Clause
/* Included by rx6600_sqrm.c, after rx6600_vbios.c and rx6600_smu.c. */

// Builds the SMU power play table from this card's VBIOS dump and transfers
// it, like sienna_cichlid_setup_pptable and smu_write_pptable in Linux.
// No features are enabled here.

#define RX6600_SEND_PPTABLE          1      // 0: build and check only

#define RX6600_SMU_MSG_DRAM_HIGH     0x0Eu
#define RX6600_SMU_MSG_DRAM_LOW      0x0Fu
#define RX6600_SMU_MSG_TABLE_TO_SMU  0x13u
#define RX6600_SMU_TABLE_PPTABLE     0u

// RX6600_PPTABLE_VRAM_OFFSET: see rx6600_vram.c
#define RX6600_PPTABLE_SIZE          1668u  // sizeof(PPTable_t)
#define RX6600_PP_SMC_OFFSET         802u   // smc_pptable in powerplayinfo
#define RX6600_PP_BOARD_OFFSET       1344u  // I2cControllers in PPTable_t
#define RX6600_PP_BOARD_SIZE         292u   // through BoardReserved

// out must hold RX6600_PPTABLE_SIZE bytes. rom has passed rx6600_vbios_parse.
static int rx6600_pptable_build(const uint8_t *rom, size_t len, uint8_t *out) {
    uint32_t master = rx6600_rom16(rom + rx6600_rom16(rom + 0x48) + 32);
    uint32_t pp = rx6600_vbios_table(rom, len, master, RX6600_ATOM_POWERPLAY,
                                     "[RX6600] using powerplayinfo\n");
    uint32_t dpm = rx6600_vbios_table(rom, len, master, RX6600_ATOM_SMC_DPM,
                                      "[RX6600] using smc_dpm_info\n");
    // Only the exact layouts seen on the development card are accepted.
    if (!pp || !dpm ||
        rx6600_rom16(rom + pp) != RX6600_PP_SMC_OFFSET + RX6600_PPTABLE_SIZE ||
        rom[pp + 2] != 18 || rom[pp + 3] != 0 ||
        rx6600_rom16(rom + pp + 5) != RX6600_PP_SMC_OFFSET ||
        rx6600_rom16(rom + dpm) != 4u + RX6600_PP_BOARD_SIZE ||
        rom[dpm + 2] != 4 || rom[dpm + 3] != 9) {
        return rx6600_fail_probe("unexpected power play table layout");
    }
    for (uint32_t i = 0; i < RX6600_PPTABLE_SIZE; i++) {
        out[i] = rom[pp + RX6600_PP_SMC_OFFSET + i];
    }
    for (uint32_t i = 0; i < RX6600_PP_BOARD_SIZE; i++) {
        out[RX6600_PP_BOARD_OFFSET + i] = rom[dpm + 4u + i];
    }
    rx6600_log_value("pptable version: ", rx6600_le32(out));
    rx6600_pm.features_low = rx6600_le32(out + 4);
    rx6600_log_value("pptable features to run low: ", rx6600_pm.features_low);
    return 0;
}

static int rx6600_pptable_load(volatile uint32_t *mmio,
                               const struct rx6600_bases *b, int smu_ok) {
    const uint8_t *rom = rx6600_rom;
    uint8_t *table = rx6600_api->kmalloc(RX6600_PPTABLE_SIZE);
    int result = -1;
    size_t len = rx6600_rom_len;

    if (!table) {
        rx6600_fail_probe("out of memory");
    } else if (!rom) {
        rx6600_log_string("[RX6600] no VBIOS, skipping pptable\n");
    } else if (rx6600_pptable_build(rom, len, table) == 0) {
        if (!smu_ok || !RX6600_SEND_PPTABLE) {
            rx6600_log_string("[RX6600] pptable built, not sent\n");
        } else {
            uint32_t fb = rx6600_read_reg(mmio,
                              b->gc + RX6600_GC_FB_LOCATION_BASE);
            uint64_t mc = ((uint64_t)(fb & RX6600_FB_BASE_MASK) << 24) +
                          RX6600_PPTABLE_VRAM_OFFSET;
            rx6600_write_vram(mmio, RX6600_PPTABLE_VRAM_OFFSET, table,
                              RX6600_PPTABLE_SIZE);
            if (rx6600_smu_send(mmio, b->mp1, RX6600_SMU_MSG_DRAM_HIGH,
                                (uint32_t)(mc >> 32), NULL) == 0 &&
                rx6600_smu_send(mmio, b->mp1, RX6600_SMU_MSG_DRAM_LOW,
                                (uint32_t)mc, NULL) == 0 &&
                rx6600_smu_send(mmio, b->mp1, RX6600_SMU_MSG_TABLE_TO_SMU,
                                RX6600_SMU_TABLE_PPTABLE, NULL) == 0) {
                rx6600_log_string("[RX6600] PPTABLE ACCEPTED\n");
                rx6600_pm.pptable_ok = 1;
                result = 0;
            } else {
                rx6600_log_string("[RX6600] PPTABLE TRANSFER FAILED\n");
            }
        }
    }
    if (table) {
        rx6600_api->kfree(table);
    }
    return result;
}