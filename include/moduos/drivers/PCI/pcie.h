#ifndef PCIE_H
#define PCIE_H

/*
 * PCI Express: constants, ECAM, and config-space accessors.
 * Independent of pci_device_t so pci.h can include it; anything that needs a
 * device struct (pci_find_ext_capability, BAR helpers) lives in pci.h.
 */

#include <stdint.h>

// Config space sizes
#define PCI_CFG_SPACE_SIZE      256
#define PCIE_CFG_SPACE_SIZE     4096
#define PCIE_EXT_CAP_START      0x100

// ---------------------------------------------------------------------------
// Extended capability IDs (PCIe only, config offsets 0x100..0xFFF)
// ---------------------------------------------------------------------------
#define PCIE_EXT_CAP_ID_AER     0x0001
#define PCIE_EXT_CAP_ID_VC      0x0002
#define PCIE_EXT_CAP_ID_DSN     0x0003   // Device Serial Number
#define PCIE_EXT_CAP_ID_PWR_BUD 0x0004
#define PCIE_EXT_CAP_ID_RCLD    0x0005
#define PCIE_EXT_CAP_ID_RCILC   0x0006
#define PCIE_EXT_CAP_ID_RCEC    0x0007
#define PCIE_EXT_CAP_ID_MFVC    0x0008
#define PCIE_EXT_CAP_ID_VC9     0x0009
#define PCIE_EXT_CAP_ID_RCRB    0x000A
#define PCIE_EXT_CAP_ID_VNDR    0x000B
#define PCIE_EXT_CAP_ID_ACS     0x000D
#define PCIE_EXT_CAP_ID_ARI     0x000E
#define PCIE_EXT_CAP_ID_ATS     0x000F
#define PCIE_EXT_CAP_ID_SRIOV   0x0010
#define PCIE_EXT_CAP_ID_MRIOV   0x0011
#define PCIE_EXT_CAP_ID_MCAST   0x0012
#define PCIE_EXT_CAP_ID_PRI     0x0013
#define PCIE_EXT_CAP_ID_REBAR   0x0015   // Resizable BAR
#define PCIE_EXT_CAP_ID_DPA     0x0016
#define PCIE_EXT_CAP_ID_TPH     0x0017
#define PCIE_EXT_CAP_ID_LTR     0x0018
#define PCIE_EXT_CAP_ID_SECPCI  0x0019
#define PCIE_EXT_CAP_ID_PASID   0x001B
#define PCIE_EXT_CAP_ID_L1SS    0x001E

// ---------------------------------------------------------------------------
// PCI Express capability structure (offsets relative to the capability)
// ---------------------------------------------------------------------------
#define PCIE_CAP_FLAGS      0x02   // [3:0] version, [7:4] device/port type
#define PCIE_CAP_DEVCAP     0x04
#define PCIE_CAP_DEVCTL     0x08
#define PCIE_CAP_DEVSTA     0x0A
#define PCIE_CAP_LNKCAP     0x0C   // [3:0] max speed, [9:4] max width
#define PCIE_CAP_LNKCTL     0x10
#define PCIE_CAP_LNKSTA     0x12   // [3:0] cur speed,  [9:4] cur width

// PCIe device/port types (PCIE_CAP_FLAGS[7:4])
#define PCIE_TYPE_ENDPOINT          0x0
#define PCIE_TYPE_LEGACY_ENDPOINT   0x1
#define PCIE_TYPE_ROOT_PORT         0x4
#define PCIE_TYPE_UPSTREAM          0x5   // switch upstream port
#define PCIE_TYPE_DOWNSTREAM        0x6   // switch downstream port
#define PCIE_TYPE_PCI_BRIDGE        0x7   // PCIe-to-PCI/PCI-X bridge
#define PCIE_TYPE_PCIE_BRIDGE       0x8   // PCI/PCI-X-to-PCIe bridge
#define PCIE_TYPE_RC_ENDPOINT       0x9   // root-complex integrated endpoint
#define PCIE_TYPE_RC_EVENT_COLL     0xA   // root-complex event collector

// Link speed codes (LNKCAP/LNKSTA [3:0])
#define PCIE_LINK_SPEED_2_5GT   1
#define PCIE_LINK_SPEED_5GT     2
#define PCIE_LINK_SPEED_8GT     3
#define PCIE_LINK_SPEED_16GT    4
#define PCIE_LINK_SPEED_32GT    5
#define PCIE_LINK_SPEED_64GT    6

// ---------------------------------------------------------------------------
// Configuration access
//
// pci_config_*() in pci.h keep their 8-bit-offset signature for ABI
// compatibility and always address segment 0. Internally every one of them is
// routed through the functions below: ECAM when ACPI MCFG describes the bus,
// otherwise the legacy 0xCF8/0xCFC mechanism (offsets < 256 only).
//
// Out-of-range accesses read as all-ones and writes are dropped, exactly like
// a non-existent device. Only segment 0 is enumerated today.
// ---------------------------------------------------------------------------
uint32_t pcie_cfg_read32(uint16_t seg, uint8_t bus, uint8_t dev, uint8_t func, uint16_t offset);
uint16_t pcie_cfg_read16(uint16_t seg, uint8_t bus, uint8_t dev, uint8_t func, uint16_t offset);
uint8_t  pcie_cfg_read8 (uint16_t seg, uint8_t bus, uint8_t dev, uint8_t func, uint16_t offset);
void pcie_cfg_write32(uint16_t seg, uint8_t bus, uint8_t dev, uint8_t func, uint16_t offset, uint32_t value);
void pcie_cfg_write16(uint16_t seg, uint8_t bus, uint8_t dev, uint8_t func, uint16_t offset, uint16_t value);
void pcie_cfg_write8 (uint16_t seg, uint8_t bus, uint8_t dev, uint8_t func, uint16_t offset, uint8_t value);

// Parse ACPI MCFG and map the ECAM windows. Idempotent; needs acpi_init() first.
// Called by pci_scan_bus(); safe to call earlier.
void pcie_ecam_init(void);

// Non-zero once at least one ECAM window from ACPI MCFG is mapped.
int pcie_ecam_available(void);

// 1 if the 4 KiB config space of bus/dev/func (segment 0) is reachable through ECAM.
int pcie_ext_cfg_reachable(uint8_t bus, uint8_t dev, uint8_t func);

// Walk the PCIe extended capability list (PCIE_EXT_CAP_ID_*) of a bare
// bus/device/function. Returns the capability offset (>= 0x100) or 0.
uint16_t pcie_find_ext_capability_bdf(uint8_t bus, uint8_t dev, uint8_t func, uint16_t cap_id);

// Human readable names for PCIe port type / link speed code.
const char* pcie_type_name(uint8_t pcie_type);
const char* pcie_speed_name(uint8_t speed_code);

#endif // PCIE_H
