// SPDX-License-Identifier: BSD-2-Clause
//
// rx6600_sqrm.c - AMD Navi 23 module entry point and shared state.
//
// This driver adopts the firmware scanout and avoids display modesetting.
// PSP firmware staging is limited to the reserved VRAM window.
// No PCI configuration writes, flash access, or display pipe writes are made.
// The DDC/AUX engines and pads are used to read the monitor's EDID.
//
// Register offsets, BAR assignment and table layout follow Linux amdgpu
// (amdgpu_discovery.c, amdgpu_device.c, discovery.h, amdgpu_psp.c,
// psp_v11_0.c).

#include <stdint.h>
#include <stddef.h>

#include "moduos/kernel/sqrm.h"
#include "moduos/fs/devfs.h"

SQRM_DEFINE_MODULE(SQRM_TYPE_GPU, "rx6600");

#define RX6600_LOG_PORT             0x3F8

#define RX6600_VENDOR_ID            0x1002
#define RX6600_DEVICE_ID            0x73FF  // shared with 6600 XT / 6600M

#define RX6600_BAR_VRAM             0
#define RX6600_BAR_DOORBELL         2
#define RX6600_BAR_MMIO             5

// MMIO dword indices, reachable without IP discovery.
#define RX6600_REG_CONFIG_MEMSIZE   0x0DE3u   // VRAM size in MiB
#define RX6600_REG_MP0_C2PMSG_33    0x16061u  // bit 31: IFWI init complete

// VRAM window: the only registers this module ever writes.
#define RX6600_REG_MM_INDEX         0x0u
#define RX6600_REG_MM_DATA          0x1u
#define RX6600_REG_MM_INDEX_HI      0x6u
#define RX6600_MM_INDEX_VRAM        0x80000000u

#define RX6600_TMR_OFFSET           (64u << 10)  // from the top of VRAM
#define RX6600_TMR_SIZE             (10u << 10)
#define RX6600_BINARY_SIGNATURE     0x28211407u
#define RX6600_TABLE_SIGNATURE      0x53445049u  // "IPDS"

// IP discovery hardware IDs and the versions stage 3 was written against.
#define RX6600_HWID_MP1              1u
#define RX6600_HWID_SMUIO            4u
#define RX6600_HWID_GC              11u
#define RX6600_HWID_MP0             255u
#define RX6600_HWID_DMU             271u
#define RX6600_HWID_NBIF            108u
#define RX6600_HWID_OSSSYS           40u
#define RX6600_HWID_MMHUB            34u
// nbio_2_3_offset.h, segment 2. Linux uses it for NBIO 2.1.1, 2.3.x and 3.3.x.
#define RX6600_NBIO_HDP_FLUSH       0x00F7u
#define RX6600_VER_GC_FAMILY        0x0A03u     // any GC 10.3.x
#define RX6600_VER_MP0              0x0B000Cu
#define RX6600_VER_DMU              0x030002u

// Offsets relative to the discovered base segment noted on each line.
#define RX6600_MP0_C2PMSG_35        0x0063u   // seg 0, bit 31: bootloader ready
#define RX6600_MP0_C2PMSG_36        0x0064u   // seg 0, firmware MC address >> 20
#define RX6600_MP0_C2PMSG_58        0x007Au   // seg 0, sOS version
#define RX6600_MP0_C2PMSG_81        0x0091u   // seg 0, nonzero: sOS running
#define RX6600_GC_FB_LOCATION_BASE  0x16FCu   // seg 0
#define RX6600_DCN_FB_LOCATION_BASE 0x0493u   // seg 2
#define RX6600_DCN_FB_OFFSET        0x0495u   // seg 2
#define RX6600_HUBP_VIEWPORT        0x05EAu   // seg 2, pipe 0
#define RX6600_HUBP_CNTL            0x05F3u
#define RX6600_HUBP_PITCH           0x0607u
#define RX6600_HUBP_ADDR            0x060Au
#define RX6600_HUBP_ADDR_HIGH       0x060Bu
#define RX6600_HUBP_INUSE           0x0625u
#define RX6600_HUBP_INUSE_HIGH      0x0626u
#define RX6600_HUBP_STRIDE          0xDCu
#define RX6600_NUM_PIPES            5u

// PSP firmware package, header version 1.3.
#define RX6600_SOS_FILE             "dimgrey_cavefish_sos.bin"
#define RX6600_SOS_HEADER_SIZE      0x74u
#define RX6600_FB_BASE_MASK         0x00FFFFFFu

// Below the CPU-visible BAR, clear of the scanout at offset 0 and of the
// firmware reservations at the top of VRAM. PSP needs 1 MiB alignment.
#define RX6600_STAGE_OFFSET         (64ull << 20)
#define RX6600_STAGE_SIZE           (1u << 20)

#define RX6600_PSP_BL_SYSDRV        0x00010000u
#define RX6600_PSP_BL_SOSDRV        0x00020000u
#define RX6600_PSP_BL_KDB           0x00080000u
#define RX6600_PSP_BL_SPL           0x10000000u
#define RX6600_PSP_BL_READY         0x80000000u
#define RX6600_PSP_BL_READY_MASK    0x8000FFFFu
#define RX6600_PSP_TIMEOUT_MS       2000u

struct rx6600_component {
    const uint8_t *data;
    uint32_t size;
};

struct rx6600_psp_fw {
    struct rx6600_component kdb, spl, sys, sos;
};

struct rx6600_bases {
    uint32_t gc;    // GC seg 0
    uint32_t gc1;   // GC seg 1
    uint32_t gc_version;
    uint32_t nbio2; // NBIO seg 2, 0 if the version is not handled
    uint32_t nbio2_version;
    uint32_t osssys; // OSSSYS (IH) seg 0
    uint32_t osssys_version;
    uint32_t mmhub; // MMHUB seg 0
    uint32_t mmhub_version;
    uint32_t mp0;   // MP0 seg 0
    uint32_t dmu0;  // DMU seg 0
    uint32_t dmu1;  // DMU seg 1
    uint32_t dmu;   // DMU seg 2
    uint32_t mp1;   // MP1 seg 0
    uint32_t mp1_version;
    uint32_t smuio; // SMUIO seg 0
};

#define RX6600_IFWI_DONE            0x80000000u
#define RX6600_PMCSR_OFFSET         4
#define RX6600_PMCSR_STATE_MASK     0x3u

static const sqrm_kernel_api_t *rx6600_api;
static sqrm_gpu_device_t rx6600_gpu;

static void rx6600_log_string(const char *s) {
    rx6600_api->com_write_string(RX6600_LOG_PORT, s);
}

static void rx6600_log_value(const char *label, uint64_t value) {
    static const char digits[] = "0123456789ABCDEF";
    char text[19];
    int pos = 18;

    text[pos] = '\0';
    do {
        text[--pos] = digits[value & 0xF];
        value >>= 4;
    } while (value);
    text[--pos] = 'x';
    text[--pos] = '0';

    rx6600_log_string("[RX6600] ");
    rx6600_log_string(label);
    rx6600_log_string(&text[pos]);
    rx6600_log_string("\n");
}

static int rx6600_fail_probe(const char *reason) {
    rx6600_log_string("[RX6600] abort: ");
    rx6600_log_string(reason);
    rx6600_log_string("\n");
    return -1;
}

#include "rx6600_mmio.c"
#include "rx6600_vram.c"
#include "amd_gart.c"
#include "rx6600_firmware.c"
#include "rx6600_discovery.c"
#include "rx6600_psp.c"
#include "rx6600_psp_ring.c"
#include "rx6600_vbios.c"
#include "rx6600_smu.c"
#include "rx6600_features.c"
#include "rx6600_pptable.c"
#include "rx6600_sdma.c"
#include "rx6600_ih.c"
#include "rx6600_edid_tables.c"
#include "rx6600_ddc.c"
#include "rx6600_edid.c"
#include "rx6600_framebuffer.c"
#include "rx6600_cursor.c"
#include "rx6600_display.c"
#include "rx6600_dmub.c"
#include "rx6600_dpm.c"
#include "rx6600_probe.c"