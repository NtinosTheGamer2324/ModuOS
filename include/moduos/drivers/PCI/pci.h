#ifndef PCI_H
#define PCI_H

#include <stdint.h>
#include "moduos/drivers/PCI/pcie.h"   /* PCIe constants, ECAM, pcie_cfg_* (re-exported to everything that includes pci.h) */

// PCI Configuration Space Registers
#define PCI_CONFIG_ADDRESS  0xCF8
#define PCI_CONFIG_DATA     0xCFC

// PCI Configuration Space Offsets
#define PCI_VENDOR_ID       0x00
#define PCI_DEVICE_ID       0x02
#define PCI_COMMAND         0x04
#define PCI_STATUS          0x06
#define PCI_REVISION_ID     0x08
#define PCI_PROG_IF         0x09
#define PCI_SUBCLASS        0x0A
#define PCI_CLASS           0x0B
#define PCI_CACHE_LINE_SIZE 0x0C
#define PCI_LATENCY_TIMER   0x0D
#define PCI_HEADER_TYPE     0x0E
#define PCI_BIST            0x0F
#define PCI_BAR0            0x10
#define PCI_BAR1            0x14
#define PCI_BAR2            0x18
#define PCI_BAR3            0x1C
#define PCI_BAR4            0x20
#define PCI_BAR5            0x24
#define PCI_CARDBUS_CIS     0x28
#define PCI_CAPABILITY_LIST 0x34
#define PCI_INTERRUPT_LINE  0x3C
#define PCI_INTERRUPT_PIN   0x3D

// Type 1 (PCI-to-PCI bridge) header
#define PCI_PRIMARY_BUS     0x18
#define PCI_SECONDARY_BUS   0x19
#define PCI_SUBORDINATE_BUS 0x1A

// PCI Status Register Bits
#define PCI_STATUS_INTX             0x08   // INTx asserted (read-only)
#define PCI_STATUS_CAP_LIST         0x10   // capability list present

// ---------------------------------------------------------------------------
// Capability IDs (legacy list, config offsets 0x40..0xFF)
// ---------------------------------------------------------------------------
#define PCI_CAP_ID_PM       0x01   // Power Management
#define PCI_CAP_ID_AGP      0x02
#define PCI_CAP_ID_VPD      0x03
#define PCI_CAP_ID_SLOTID   0x04
#define PCI_CAP_ID_MSI      0x05
#define PCI_CAP_ID_CHSWP    0x06
#define PCI_CAP_ID_PCIX     0x07
#define PCI_CAP_ID_HT       0x08
#define PCI_CAP_ID_VNDR     0x09   // Vendor specific (virtio lives here)
#define PCI_CAP_ID_DBG      0x0A
#define PCI_CAP_ID_CCRC     0x0B
#define PCI_CAP_ID_HOTPLUG  0x0C
#define PCI_CAP_ID_SSVID    0x0D
#define PCI_CAP_ID_AGP3     0x0E
#define PCI_CAP_ID_SECDEV   0x0F
#define PCI_CAP_ID_EXP      0x10   // PCI Express
#define PCI_CAP_ID_MSIX     0x11
#define PCI_CAP_ID_SATA     0x12
#define PCI_CAP_ID_AF       0x13


// PCI Command Register Bits
#define PCI_COMMAND_IO              0x01
#define PCI_COMMAND_MEMORY          0x02
#define PCI_COMMAND_MASTER          0x04
#define PCI_COMMAND_SPECIAL         0x08
#define PCI_COMMAND_INVALIDATE      0x10
#define PCI_COMMAND_VGA_PALETTE     0x20
#define PCI_COMMAND_PARITY          0x40
#define PCI_COMMAND_WAIT            0x80
#define PCI_COMMAND_SERR            0x100
#define PCI_COMMAND_FAST_BACK       0x200
#define PCI_COMMAND_INTX_DISABLE    0x400

// PCI Header Types
#define PCI_HEADER_TYPE_NORMAL      0x00
#define PCI_HEADER_TYPE_BRIDGE      0x01
#define PCI_HEADER_TYPE_CARDBUS     0x02

// PCI Class Codes (common ones)
#define PCI_CLASS_UNCLASSIFIED      0x00
#define PCI_CLASS_STORAGE           0x01
#define PCI_CLASS_NETWORK           0x02
#define PCI_CLASS_DISPLAY           0x03
#define PCI_CLASS_MULTIMEDIA        0x04
#define PCI_CLASS_MEMORY            0x05
#define PCI_CLASS_BRIDGE            0x06
#define PCI_CLASS_COMMUNICATION     0x07
#define PCI_CLASS_SYSTEM            0x08
#define PCI_CLASS_INPUT             0x09
#define PCI_CLASS_DOCKING           0x0A
#define PCI_CLASS_PROCESSOR         0x0B
#define PCI_CLASS_SERIAL_BUS        0x0C

// PCI BAR Types
#define PCI_BAR_IO                  0x01
#define PCI_BAR_MEMORY_32           0x00
#define PCI_BAR_MEMORY_64           0x04
#define PCI_BAR_PREFETCHABLE        0x08

// Maximum PCI devices to track
#define MAX_PCI_DEVICES             512

// PCI Device Structure
typedef struct {
    uint8_t bus;
    uint8_t device;
    uint8_t function;
    
    uint16_t vendor_id;
    uint16_t device_id;
    
    uint8_t class_code;
    uint8_t subclass;
    uint8_t prog_if;
    uint8_t revision_id;
    
    uint8_t header_type;
    uint8_t interrupt_line;
    uint8_t interrupt_pin;
    
    uint32_t bar[6];
    uint32_t bar_size[6];
    uint8_t bar_type[6];  // 0=Memory, 1=I/O
    
    uint16_t command;
    uint16_t status;

    /* ------------------------------------------------------------------
     * PCIe additions. APPENDED: every field above is the frozen legacy
     * layout that already-built SQRM modules read directly, so new fields
     * only ever go below this line. Zero in the legacy (CF8/CFC) case.
     * ------------------------------------------------------------------ */
    uint16_t segment;          // PCI segment group (only segment 0 is enumerated today)
    uint8_t  cap_ptr;          // offset of first legacy capability (0 = none)
    uint8_t  pcie_cap;         // offset of the PCI Express capability (0 = not PCIe)
    uint8_t  pcie_type;        // PCIE_TYPE_* (valid iff pcie_cap != 0)
    uint8_t  pcie_cap_ver;     // PCI Express capability version
    uint8_t  link_speed;       // current link speed code (PCIE_LINK_SPEED_*, 0 = n/a)
    uint8_t  link_width;       // current link width (x1, x2, ... 0 = n/a)
    uint8_t  max_link_speed;
    uint8_t  max_link_width;
    uint8_t  secondary_bus;    // bridges (header type 1) only
    uint8_t  subordinate_bus;  // bridges (header type 1) only
    uint8_t  ext_cfg;          // 1 if the 4 KiB extended config space is reachable (ECAM)
    uint8_t  reserved0;
    uint8_t  bar_flags[6];     // PCI_BARF_* (information bar[] drops when it masks the type bits)
    uint64_t bar64[6];         // full 64-bit base of each BAR (upper half of a 64-bit BAR is in bar64[i], bar64[i+1] = 0)
    uint64_t bar_size64[6];    // full 64-bit size (also filled for BARs the firmware left unassigned)
} pci_device_t;

// pci_device_t.bar_flags bits
#define PCI_BARF_IS64           0x01   // 64-bit memory BAR (occupies this and the next slot)
#define PCI_BARF_PREFETCH       0x02
#define PCI_BARF_UNASSIGNED     0x04   // implemented, but the firmware left the base at 0

// PCI Driver Structure
typedef struct {
    const char *name;
    uint16_t vendor_id;
    uint16_t device_id;
    uint8_t class_code;
    uint8_t subclass;
    int (*probe)(pci_device_t *dev);
    void (*remove)(pci_device_t *dev);
} pci_driver_t;

// PCI Functions
void pci_init(void);
uint32_t pci_config_read_dword(uint8_t bus, uint8_t device, uint8_t func, uint8_t offset);
uint16_t pci_config_read_word(uint8_t bus, uint8_t device, uint8_t func, uint8_t offset);
uint8_t pci_config_read_byte(uint8_t bus, uint8_t device, uint8_t func, uint8_t offset);
void pci_config_write_dword(uint8_t bus, uint8_t device, uint8_t func, uint8_t offset, uint32_t value);
void pci_config_write_word(uint8_t bus, uint8_t device, uint8_t func, uint8_t offset, uint16_t value);
void pci_config_write_byte(uint8_t bus, uint8_t device, uint8_t func, uint8_t offset, uint8_t value);

// Capability lookup. Both return the config-space offset of the capability,
// or 0 if the device does not have it.
//   pci_find_capability      - legacy list (PCI_CAP_ID_*), works on plain PCI too
//   pci_find_ext_capability  - PCIe extended list (PCIE_EXT_CAP_ID_*); needs ECAM
//                              (bare-BDF form: pcie_find_ext_capability_bdf, pcie.h)
uint8_t  pci_find_capability(pci_device_t *dev, uint8_t cap_id);
uint16_t pci_find_ext_capability(pci_device_t *dev, uint16_t cap_id);
uint8_t  pci_find_capability_bdf(uint8_t bus, uint8_t dev, uint8_t func, uint8_t cap_id);

// 64-bit aware BAR helpers (bar[]/bar_size[] stay 32-bit for existing modules).
// pci_get_bar_phys() returns 0 for an I/O, unimplemented or unassigned BAR.
uint64_t pci_get_bar_phys(pci_device_t *dev, int bar_num);
uint64_t pci_get_bar_size64(pci_device_t *dev, int bar_num);
// ioremap()s a memory BAR (whole BAR, or `max_size` bytes if non-zero and smaller).
void* pci_map_bar64(pci_device_t *dev, int bar_num, uint64_t max_size);

// Compatibility aliases
#define pci_read_config pci_config_read_dword
#define pci_write_config pci_config_write_dword

// Device enumeration
int pci_scan_bus(void);
pci_device_t* pci_get_device(int index);
int pci_get_device_count(void);
pci_device_t* pci_find_device(uint16_t vendor_id, uint16_t device_id);
pci_device_t* pci_find_class(uint8_t class_code, uint8_t subclass);

// BAR operations
uint32_t pci_read_bar(pci_device_t *dev, int bar_num);
void pci_write_bar(pci_device_t *dev, int bar_num, uint32_t value);
int pci_get_bar_size(pci_device_t *dev, int bar_num);
void* pci_map_bar(pci_device_t *dev, int bar_num);

// Device control
void pci_enable_bus_mastering(pci_device_t *dev);
void pci_disable_bus_mastering(pci_device_t *dev);
void pci_enable_memory_space(pci_device_t *dev);
void pci_enable_io_space(pci_device_t *dev);
void pci_set_command(pci_device_t *dev, uint16_t command);

// Driver registration
int pci_register_driver(pci_driver_t *driver);
void pci_unregister_driver(pci_driver_t *driver);

// Utility functions
const char* pci_class_name(uint8_t class_code);
const char* pci_vendor_name(uint16_t vendor_id);
void pci_dump_device(pci_device_t *dev);

#endif // PCI_H