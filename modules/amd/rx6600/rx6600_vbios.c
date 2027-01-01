// SPDX-License-Identifier: BSD-2-Clause
/* Included by rx6600_sqrm.c. */

// Reads the VBIOS from the card's flash and logs what the SMU setup needs.
// Layouts follow Linux atomfirmware.h.

// This card's VBIOS image, loaded once and kept. NULL if it could not be read.
static uint8_t *rx6600_rom;
static size_t rx6600_rom_len;
#define RX6600_ROM_MAX          (255u * 512u)  // size byte times 512

#define RX6600_ATOM_SMC_DPM     2u    // indices into the master data table
#define RX6600_ATOM_FWINFO      4u
#define RX6600_ATOM_POWERPLAY   15u

static uint32_t rx6600_rom16(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8);
}

// Logs one data table; returns its offset, or 0 if missing or out of bounds.
static uint32_t rx6600_vbios_table(const uint8_t *rom, size_t len,
                                   uint32_t master, uint32_t index,
                                   const char *name) {
    size_t entry = (size_t)master + 4u + index * 2u;
    if (entry + 2u > len) {
        return 0;
    }
    uint32_t off = rx6600_rom16(rom + entry);
    if (!off || (size_t)off + 4u > len) {
        return 0;
    }
    uint32_t size = rx6600_rom16(rom + off);
    if (size < 4u || size > len - off) {
        return 0;
    }
    rx6600_log_string(name);
    rx6600_log_value("  offset: ", off);
    rx6600_log_value("  size: ", size);
    rx6600_log_value("  format rev: ", rom[off + 2]);
    rx6600_log_value("  content rev: ", rom[off + 3]);
    return off;
}

static int rx6600_vbios_parse(const uint8_t *rom, size_t len) {
    if (len < 0x4Au || rom[0] != 0x55 || rom[1] != 0xAA) {
        return rx6600_fail_probe("VBIOS: no ROM signature");
    }
    uint32_t hdr = rx6600_rom16(rom + 0x48);
    if ((size_t)hdr + 34u > len || rom[hdr + 4] != 'A' || rom[hdr + 5] != 'T' ||
        rom[hdr + 6] != 'O' || rom[hdr + 7] != 'M') {
        return rx6600_fail_probe("VBIOS: no ATOM header");
    }
    uint32_t master = rx6600_rom16(rom + hdr + 32);

    uint32_t fw = rx6600_vbios_table(rom, len, master, RX6600_ATOM_FWINFO,
                                     "[RX6600] firmwareinfo\n");
    // pplib_pptable_id exists from revision 3.3; nonzero changes where
    // Linux takes the power play table from.
    if (fw && rom[fw + 2] == 3 && rom[fw + 3] >= 3 &&
        rx6600_rom16(rom + fw) >= 64u) {
        rx6600_log_value("  pplib pptable id: ",
                         rx6600_le32(rom + fw + 60u));
    }
    uint32_t dpm = rx6600_vbios_table(rom, len, master, RX6600_ATOM_SMC_DPM,
                                      "[RX6600] smc_dpm_info\n");
    uint32_t pp = rx6600_vbios_table(rom, len, master, RX6600_ATOM_POWERPLAY,
                                     "[RX6600] powerplayinfo\n");
    if (!fw || !dpm || !pp) {
        return rx6600_fail_probe("VBIOS: required table missing");
    }
    return 0;
}

// Read the VBIOS from the card's own flash, as amdgpu_soc15_read_bios_from_rom
// does: set ROM_INDEX once, then every ROM_DATA read returns the next dword.
// SMUIO segment 0, from smuio_11_0_6_offset.h.
#define RX6600_ROM_INDEX        0x00E5u
#define RX6600_ROM_DATA         0x00E6u

// On failure everything that needs the VBIOS is skipped.
static void rx6600_rom_load(volatile uint32_t *mmio, uint64_t size,
                             const struct rx6600_bases *b) {
    uint64_t index = (uint64_t)b->smuio + RX6600_ROM_INDEX;
    uint64_t data = (uint64_t)b->smuio + RX6600_ROM_DATA;
    if (!b->smuio || (data + 1u) * 4u > size) {
        rx6600_log_string("[RX6600] rom: no SMUIO segment\n");
        return;
    }

    mmio[index] = 0;
    uint32_t first = rx6600_read_reg(mmio, (uint32_t)data);
    rx6600_log_value("rom: first dword: ", first);
    uint32_t len = ((first >> 16) & 0xFFu) * 512u;
    if ((first & 0xFFFFu) != 0xAA55u || !len) {
        rx6600_log_string("[RX6600] rom: no signature\n");
        return;
    }
    rx6600_log_value("rom: image bytes: ", len);

    uint8_t *rom = rx6600_api->kmalloc(len);
    if (!rom) {
        rx6600_log_string("[RX6600] rom: out of memory\n");
        return;
    }
    mmio[index] = 0;
    for (uint32_t i = 0; i < len; i += 4u) {
        uint32_t word = rx6600_read_reg(mmio, (uint32_t)data);
        rom[i] = (uint8_t)word;
        rom[i + 1] = (uint8_t)(word >> 8);
        rom[i + 2] = (uint8_t)(word >> 16);
        rom[i + 3] = (uint8_t)(word >> 24);
    }
    if (rx6600_vbios_parse(rom, len) != 0) {
        rx6600_api->kfree(rom);
        return;
    }
    rx6600_rom = rom;
    rx6600_rom_len = len;
    rx6600_log_string("[RX6600] rom: loaded from card\n");
}


// ---- VRAM the firmware keeps ---------------------------------------------------
// Follows Linux amdgpu_ttm.c (amdgpu_ttm_init_fw_resv_region and
// amdgpu_ttm_init_mem_train_resv_region) and amdgpu_atomfirmware.c
// (amdgpu_atomfirmware_get_fw_reserved_fb_size). SPDX of those: MIT.
//
// From Sienna Cichlid on, the size of the region at the top of VRAM (discovery
// table, profiling data and so on) is fw_reserved_size_in_kb in firmwareinfo.
// Versions 3.4 and 3.5 both have it at byte 84 and firmware_capability at byte
// 16 (atomfirmware.h, atom_firmware_info_v3_4 and v3_5). If the VBIOS gives
// none, Linux reserves only the 64 KiB discovery table.
#define RX6600_FWINFO_CAPABILITY        16u
#define RX6600_FWINFO_FW_RESERVED_KB    84u
#define RX6600_FWINFO_MIN_SIZE          88u
#define RX6600_FWCAP_BIST_TRAINING      0x00000400u  // 2-stage BIST training
#define RX6600_MEM_TRAIN_SIZE           0x1000u      // GDDR6 training data

static void rx6600_vram_apply_vbios(void) {
    const uint8_t *rom = rx6600_rom;
    size_t len = rx6600_rom_len;
    uint64_t total = rx6600_vram.total;
    uint64_t reserve = 0;
    uint32_t caps = 0;

    if (!rom || len < 0x4Au) {
        rx6600_log_string("[RX6600] vram: no VBIOS, keeping the 16 MiB top margin\n");
        return;
    }
    uint32_t hdr = rx6600_rom16(rom + 0x48);
    if ((size_t)hdr + 34u <= len) {
        size_t entry = (size_t)rx6600_rom16(rom + hdr + 32) + 4u +
                       RX6600_ATOM_FWINFO * 2u;
        uint32_t off = entry + 2u <= len ? rx6600_rom16(rom + entry) : 0;
        if (off && (size_t)off + RX6600_FWINFO_MIN_SIZE <= len &&
            rx6600_rom16(rom + off) >= RX6600_FWINFO_MIN_SIZE &&
            rom[off + 2] == 3 && (rom[off + 3] == 4 || rom[off + 3] == 5)) {
            reserve = (uint64_t)rx6600_le32(rom + off +
                                            RX6600_FWINFO_FW_RESERVED_KB) << 10;
            caps = rx6600_le32(rom + off + RX6600_FWINFO_CAPABILITY);
        }
    }
    rx6600_log_value("vram: vbios fw reserved bytes: ", reserve);
    rx6600_log_value("vram: vbios firmware capability: ", caps);

    // Nothing, or nonsense: Linux's fallback, the discovery table alone.
    if (reserve < RX6600_TMR_OFFSET || reserve > total / 2u) {
        reserve = RX6600_TMR_OFFSET;
    }
    uint64_t fw_start = total - reserve;
    rx6600_vram_reserve_fixed(fw_start, reserve, "firmware reserved");

    if (caps & RX6600_FWCAP_BIST_TRAINING) {
        // ALIGN(vram - reserve - 1 MiB, 1 MiB). The other training area, at
        // vram - 0x8000, is inside the firmware range above.
        uint64_t train = (total - reserve - RX6600_VRAM_MIB(1) + 0xFFFFFull) &
                         ~0xFFFFFull;
        rx6600_vram_reserve_fixed(train, RX6600_MEM_TRAIN_SIZE,
                                  "memory training");
        rx6600_train.c2p_offset = train;     // sent to the PSP, rx6600_psp.c
    }
    rx6600_vram_set_heap_end(fw_start);
}