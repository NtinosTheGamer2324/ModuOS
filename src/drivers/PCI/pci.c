#include "moduos/drivers/PCI/pci.h"
#include "moduos/drivers/PCI/pcie.h"
#include "moduos/kernel/memory/phys.h"
#include "moduos/kernel/memory/memory.h"
#include "moduos/kernel/memory/paging.h"
#include "moduos/kernel/memory/string.h"
#include "moduos/kernel/io/io.h"
#include "moduos/kernel/interrupts/irq.h"
#include "moduos/kernel/interrupts/idt.h"
#include "moduos/kernel/macros.h"
#include "moduos/kernel/COM/com.h"

// Device storage
static pci_device_t pci_devices[MAX_PCI_DEVICES];
static int pci_device_count = 0;

// Driver storage
#define MAX_PCI_DRIVERS 32
static pci_driver_t* pci_drivers[MAX_PCI_DRIVERS];
static int pci_driver_count = 0;

// ============================================================================
// Legacy-signature wrappers (segment 0, offsets < 256). Kept for ABI
// compatibility: SQRM modules reach pci_config_read_dword/write_dword via the
// kernel API table. Sub-dword accesses are now real narrow accesses instead of
// read-modify-write of the whole dword, so writing the COMMAND word no longer
// rewrites (and thereby clears) the write-1-to-clear bits in STATUS.
// ============================================================================

uint32_t pci_config_read_dword(uint8_t bus, uint8_t device, uint8_t func, uint8_t offset) {
    return pcie_cfg_read32(0, bus, device, func, offset);
}

uint16_t pci_config_read_word(uint8_t bus, uint8_t device, uint8_t func, uint8_t offset) {
    return pcie_cfg_read16(0, bus, device, func, offset);
}

uint8_t pci_config_read_byte(uint8_t bus, uint8_t device, uint8_t func, uint8_t offset) {
    return pcie_cfg_read8(0, bus, device, func, offset);
}

void pci_config_write_dword(uint8_t bus, uint8_t device, uint8_t func, uint8_t offset, uint32_t value) {
    pcie_cfg_write32(0, bus, device, func, offset, value);
}

void pci_config_write_word(uint8_t bus, uint8_t device, uint8_t func, uint8_t offset, uint16_t value) {
    pcie_cfg_write16(0, bus, device, func, offset, value);
}

void pci_config_write_byte(uint8_t bus, uint8_t device, uint8_t func, uint8_t offset, uint8_t value) {
    pcie_cfg_write8(0, bus, device, func, offset, value);
}

// ============================================================================
// Capability lists
// ============================================================================

uint8_t pci_find_capability_bdf(uint8_t bus, uint8_t dev, uint8_t func, uint8_t cap_id) {
    if (!(pcie_cfg_read16(0, bus, dev, func, PCI_STATUS) & PCI_STATUS_CAP_LIST)) return 0;

    uint8_t htype = pcie_cfg_read8(0, bus, dev, func, PCI_HEADER_TYPE) & 0x7F;
    uint8_t ptr_reg = (htype == PCI_HEADER_TYPE_CARDBUS) ? PCI_CARDBUS_CIS : PCI_CAPABILITY_LIST;
    uint8_t ptr = pcie_cfg_read8(0, bus, dev, func, ptr_reg) & 0xFC;

    // At most (256-0x40)/4 = 48 entries; the bound also stops a looping list.
    for (int ttl = 48; ptr >= 0x40 && ttl > 0; ttl--) {
        uint8_t id = pcie_cfg_read8(0, bus, dev, func, ptr);
        if (id == 0xFF) return 0;              // device went away / floating bus
        if (id == cap_id) return ptr;
        ptr = pcie_cfg_read8(0, bus, dev, func, (uint16_t)(ptr + 1)) & 0xFC;
    }
    return 0;
}

uint8_t pci_find_capability(pci_device_t *dev, uint8_t cap_id) {
    if (!dev) return 0;
    return pci_find_capability_bdf(dev->bus, dev->device, dev->function, cap_id);
}

uint16_t pci_find_ext_capability(pci_device_t *dev, uint16_t cap_id) {
    if (!dev || !dev->ext_cfg) return 0;
    return pcie_find_ext_capability_bdf(dev->bus, dev->device, dev->function, cap_id);
}

// ============================================================================
// Device Enumeration
// ============================================================================

static void pci_probe_bars(pci_device_t *dev) {
    uint8_t b = dev->bus, d = dev->device, f = dev->function;

    // Type 0 has six BARs, a PCI-to-PCI bridge two; 0x18+ in a bridge header
    // is bus numbers and window registers, which must never be sized as BARs.
    int nbars = 0;
    if (dev->header_type == PCI_HEADER_TYPE_NORMAL)      nbars = 6;
    else if (dev->header_type == PCI_HEADER_TYPE_BRIDGE) nbars = 2;

    // Sizing writes all-ones into the BAR; with decoding enabled the device
    // would briefly claim a bogus window, so switch I/O and memory decode off
    // for the duration and put the command register back afterwards.
    uint16_t cmd = pcie_cfg_read16(0, b, d, f, PCI_COMMAND);
    if (nbars && (cmd & (PCI_COMMAND_IO | PCI_COMMAND_MEMORY))) {
        pcie_cfg_write16(0, b, d, f, PCI_COMMAND, (uint16_t)(cmd & ~(PCI_COMMAND_IO | PCI_COMMAND_MEMORY)));
    }

    for (int i = 0; i < nbars; i++) {
        uint16_t off = (uint16_t)(PCI_BAR0 + i * 4);
        uint32_t orig = pcie_cfg_read32(0, b, d, f, off);
        int is_io = (orig & PCI_BAR_IO) != 0;
        int is64  = !is_io && ((orig & 0x06) == PCI_BAR_MEMORY_64);

        // Low dword readback.
        pcie_cfg_write32(0, b, d, f, off, 0xFFFFFFFFu);
        uint32_t lo = pcie_cfg_read32(0, b, d, f, off);
        pcie_cfg_write32(0, b, d, f, off, orig);

        uint64_t mask, base;
        if (is_io) {
            lo &= 0xFFFFFFFCu;
            // Many devices implement only 16 address bits; treat the rest as set.
            if ((lo & 0xFFFF0000u) == 0) lo |= 0xFFFF0000u;
            mask = lo;
            base = orig & 0xFFFFFFFCu;
        } else if (is64 && i + 1 < nbars) {
            uint16_t hoff = (uint16_t)(off + 4);
            uint32_t orig_hi = pcie_cfg_read32(0, b, d, f, hoff);
            pcie_cfg_write32(0, b, d, f, hoff, 0xFFFFFFFFu);
            uint32_t hi = pcie_cfg_read32(0, b, d, f, hoff);
            pcie_cfg_write32(0, b, d, f, hoff, orig_hi);
            mask = ((uint64_t)hi << 32) | (lo & 0xFFFFFFF0u);
            base = ((uint64_t)orig_hi << 32) | (orig & 0xFFFFFFF0u);
        } else {
            mask = lo & 0xFFFFFFF0u;
            base = orig & 0xFFFFFFF0u;
            is64 = 0;
        }

        // Decode size = lowest settable address bit (handles devices that
        // implement fewer than 64 address bits in a 64-bit BAR).
        uint64_t size = mask & (~mask + 1);

        // Legacy 32-bit view, byte-for-byte what existing modules expect:
        // masked base, type, size. Unassigned (all-zero) BARs stay zero here.
        // Filled before the size check so a hardwired BAR (non-zero base,
        // nothing settable) still shows its base, as it always did.
        if (orig != 0) {
            dev->bar[i]      = is_io ? (orig & 0xFFFFFFFCu) : (orig & 0xFFFFFFF0u);
            dev->bar_type[i] = is_io ? 1 : 0;
            dev->bar_size[i] = (size > 0xFFFFFFFFull) ? 0xFFFFFFFFu : (uint32_t)size;
        }

        if (size == 0) {
            // Nothing settable: not implemented (or hardwired). A 64-bit BAR
            // pair still consumes its upper slot.
            if (is64) i++;
            continue;
        }

        uint8_t flags = 0;
        if (is64) flags |= PCI_BARF_IS64;
        if (!is_io && (orig & PCI_BAR_PREFETCHABLE)) flags |= PCI_BARF_PREFETCH;
        if (base == 0) flags |= PCI_BARF_UNASSIGNED;

        dev->bar64[i]      = base;
        dev->bar_size64[i] = size;
        dev->bar_flags[i]  = flags;

        if (is64) i++;   // upper half belongs to this BAR
    }

    if (nbars && (cmd & (PCI_COMMAND_IO | PCI_COMMAND_MEMORY))) {
        pcie_cfg_write16(0, b, d, f, PCI_COMMAND, cmd);
    }
}

static void pci_probe_caps(pci_device_t *dev) {
    uint8_t b = dev->bus, d = dev->device, f = dev->function;

    if (dev->status & PCI_STATUS_CAP_LIST) {
        uint8_t ptr_reg = (dev->header_type == PCI_HEADER_TYPE_CARDBUS) ? PCI_CARDBUS_CIS : PCI_CAPABILITY_LIST;
        dev->cap_ptr  = pcie_cfg_read8(0, b, d, f, ptr_reg) & 0xFC;
        dev->pcie_cap = pci_find_capability(dev, PCI_CAP_ID_EXP);
    }

    if (dev->header_type == PCI_HEADER_TYPE_BRIDGE) {
        dev->secondary_bus   = pcie_cfg_read8(0, b, d, f, PCI_SECONDARY_BUS);
        dev->subordinate_bus = pcie_cfg_read8(0, b, d, f, PCI_SUBORDINATE_BUS);
    }

    if (!dev->pcie_cap) return;

    // 4 KiB config space: needs an ECAM window over this bus, a PCIe device
    // (conventional PCI devices only decode 256 bytes), and a sane readback.
    if (pcie_ext_cfg_reachable(b, d, f)) {
        dev->ext_cfg = 1;
    }

    uint16_t flags = pcie_cfg_read16(0, b, d, f, (uint16_t)(dev->pcie_cap + PCIE_CAP_FLAGS));
    dev->pcie_cap_ver = (uint8_t)(flags & 0xF);
    dev->pcie_type    = (uint8_t)((flags >> 4) & 0xF);

    // Root-complex integrated endpoints and event collectors have no link.
    if (dev->pcie_type != PCIE_TYPE_RC_ENDPOINT && dev->pcie_type != PCIE_TYPE_RC_EVENT_COLL) {
        uint32_t lcap = pcie_cfg_read32(0, b, d, f, (uint16_t)(dev->pcie_cap + PCIE_CAP_LNKCAP));
        uint16_t lsta = pcie_cfg_read16(0, b, d, f, (uint16_t)(dev->pcie_cap + PCIE_CAP_LNKSTA));
        dev->max_link_speed = (uint8_t)(lcap & 0xF);
        dev->max_link_width = (uint8_t)((lcap >> 4) & 0x3F);
        dev->link_speed     = (uint8_t)(lsta & 0xF);
        dev->link_width     = (uint8_t)((lsta >> 4) & 0x3F);
    }
}

// Reads identity registers of an existing function and appends it to the table.
static pci_device_t *pci_add_function(uint8_t bus, uint8_t device, uint8_t function, uint16_t vendor_id) {
    if (pci_device_count >= MAX_PCI_DEVICES) {
        COM_LOG_WARN(COM1_PORT, "PCI: Too many devices, skipping some");
        return NULL;
    }

    pci_device_t *dev = &pci_devices[pci_device_count++];
    memset(dev, 0, sizeof(*dev));   // the table is reused across rescans

    dev->bus = bus;
    dev->device = device;
    dev->function = function;
    dev->segment = 0;
    dev->vendor_id = vendor_id;
    dev->device_id = pcie_cfg_read16(0, bus, device, function, PCI_DEVICE_ID);
    dev->class_code = pcie_cfg_read8(0, bus, device, function, PCI_CLASS);
    dev->subclass = pcie_cfg_read8(0, bus, device, function, PCI_SUBCLASS);
    dev->prog_if = pcie_cfg_read8(0, bus, device, function, PCI_PROG_IF);
    dev->revision_id = pcie_cfg_read8(0, bus, device, function, PCI_REVISION_ID);
    dev->header_type = pcie_cfg_read8(0, bus, device, function, PCI_HEADER_TYPE) & 0x7F;
    dev->interrupt_line = pcie_cfg_read8(0, bus, device, function, PCI_INTERRUPT_LINE);
    dev->interrupt_pin = pcie_cfg_read8(0, bus, device, function, PCI_INTERRUPT_PIN);
    dev->command = pcie_cfg_read16(0, bus, device, function, PCI_COMMAND);
    dev->status = pcie_cfg_read16(0, bus, device, function, PCI_STATUS);

    pci_probe_caps(dev);
    pci_probe_bars(dev);

    // BAR probing restores the command register; keep the cached copy current.
    dev->command = pcie_cfg_read16(0, bus, device, function, PCI_COMMAND);
    return dev;
}

static void pci_check_device(uint8_t bus, uint8_t device) {
    uint16_t vendor_id = pcie_cfg_read16(0, bus, device, 0, PCI_VENDOR_ID);
    if (vendor_id == 0xFFFF) {
        return; // No device
    }

    uint8_t header_type = pcie_cfg_read8(0, bus, device, 0, PCI_HEADER_TYPE);

    if (!pci_add_function(bus, device, 0, vendor_id)) return;

    // Multifunction device
    if (header_type & 0x80) {
        for (uint8_t function = 1; function < 8; function++) {
            vendor_id = pcie_cfg_read16(0, bus, device, function, PCI_VENDOR_ID);
            if (vendor_id == 0xFFFF) {
                continue;
            }
            if (!pci_add_function(bus, device, function, vendor_id)) return;
        }
    }
}

int pci_scan_bus(void) {
    pci_device_count = 0;

    pcie_ecam_init();   // idempotent; maps MCFG windows if ACPI has them

    COM_LOG_INFO(COM1_PORT, "Scanning PCI bus...");
    
    for (uint16_t bus = 0; bus < 256; bus++) {
        for (uint8_t device = 0; device < 32; device++) {
            pci_check_device(bus, device);
        }
    }
    
    com_write_string(COM1_PORT, "[PCI] Found ");
    char buf[16];
    int i = 0;
    int count = pci_device_count;
    if (count == 0) {
        buf[i++] = '0';
    } else {
        char temp[16];
        int j = 0;
        while (count > 0) {
            temp[j++] = '0' + (count % 10);
            count /= 10;
        }
        while (j > 0) {
            buf[i++] = temp[--j];
        }
    }
    buf[i] = '\0';
    com_write_string(COM1_PORT, buf);
    com_write_string(COM1_PORT, " devices\n");
    
    return pci_device_count;
}

pci_device_t* pci_get_device(int index) {
    if (index < 0 || index >= pci_device_count) {
        return NULL;
    }
    return &pci_devices[index];
}

int pci_get_device_count(void) {
    return pci_device_count;
}

pci_device_t* pci_find_device(uint16_t vendor_id, uint16_t device_id) {
    for (int i = 0; i < pci_device_count; i++) {
        if (pci_devices[i].vendor_id == vendor_id && pci_devices[i].device_id == device_id) {
            return &pci_devices[i];
        }
    }
    return NULL;
}

pci_device_t* pci_find_class(uint8_t class_code, uint8_t subclass) {
    for (int i = 0; i < pci_device_count; i++) {
        if (pci_devices[i].class_code == class_code && 
            (subclass == 0xFF || pci_devices[i].subclass == subclass)) {
            return &pci_devices[i];
        }
    }
    return NULL;
}

// ============================================================================
// BAR Operations
// ============================================================================

uint32_t pci_read_bar(pci_device_t *dev, int bar_num) {
    if (bar_num < 0 || bar_num >= 6) {
        return 0;
    }
    return dev->bar[bar_num];
}

void pci_write_bar(pci_device_t *dev, int bar_num, uint32_t value) {
    if (bar_num < 0 || bar_num >= 6) {
        return;
    }
    
    uint8_t offset = PCI_BAR0 + (bar_num * 4);
    pci_config_write_dword(dev->bus, dev->device, dev->function, offset, value);
    dev->bar[bar_num] = value;
}

int pci_get_bar_size(pci_device_t *dev, int bar_num) {
    if (bar_num < 0 || bar_num >= 6) {
        return 0;
    }
    return dev->bar_size[bar_num];
}

void* pci_map_bar(pci_device_t *dev, int bar_num) {
    if (bar_num < 0 || bar_num >= 6) {
        return NULL;
    }
    
    if (dev->bar_type[bar_num] == 1) {
        // I/O BAR, return as-is (no mapping needed)
        return (void*)(uintptr_t)dev->bar[bar_num];
    }
    
    // Memory BAR - would need virtual memory mapping
    // For now, return physical address (identity mapped in your kernel)
    return (void*)(uintptr_t)dev->bar[bar_num];
}

uint64_t pci_get_bar_phys(pci_device_t *dev, int bar_num) {
    if (!dev || bar_num < 0 || bar_num >= 6) return 0;
    if (dev->bar_type[bar_num] == 1) return 0;          // I/O BAR
    return dev->bar64[bar_num];                         // 0 if unimplemented/unassigned
}

uint64_t pci_get_bar_size64(pci_device_t *dev, int bar_num) {
    if (!dev || bar_num < 0 || bar_num >= 6) return 0;
    return dev->bar_size64[bar_num];
}

void* pci_map_bar64(pci_device_t *dev, int bar_num, uint64_t max_size) {
    uint64_t phys = pci_get_bar_phys(dev, bar_num);
    uint64_t size = pci_get_bar_size64(dev, bar_num);
    if (!phys || !size) return NULL;
    if (max_size && max_size < size) size = max_size;
    return ioremap(phys, size);
}

// ============================================================================
// Device Control
// ============================================================================

void pci_enable_bus_mastering(pci_device_t *dev) {
    uint16_t command = pci_config_read_word(dev->bus, dev->device, dev->function, PCI_COMMAND);
    command |= PCI_COMMAND_MASTER;
    pci_config_write_word(dev->bus, dev->device, dev->function, PCI_COMMAND, command);
    dev->command = command;
}

void pci_disable_bus_mastering(pci_device_t *dev) {
    uint16_t command = pci_config_read_word(dev->bus, dev->device, dev->function, PCI_COMMAND);
    command &= ~PCI_COMMAND_MASTER;
    pci_config_write_word(dev->bus, dev->device, dev->function, PCI_COMMAND, command);
    dev->command = command;
}

void pci_enable_memory_space(pci_device_t *dev) {
    uint16_t command = pci_config_read_word(dev->bus, dev->device, dev->function, PCI_COMMAND);
    command |= PCI_COMMAND_MEMORY;
    pci_config_write_word(dev->bus, dev->device, dev->function, PCI_COMMAND, command);
    dev->command = command;
}

void pci_enable_io_space(pci_device_t *dev) {
    uint16_t command = pci_config_read_word(dev->bus, dev->device, dev->function, PCI_COMMAND);
    command |= PCI_COMMAND_IO;
    pci_config_write_word(dev->bus, dev->device, dev->function, PCI_COMMAND, command);
    dev->command = command;
}

void pci_set_command(pci_device_t *dev, uint16_t command) {
    pci_config_write_word(dev->bus, dev->device, dev->function, PCI_COMMAND, command);
    dev->command = command;
}

// ============================================================================
// Driver Registration
// ============================================================================

static void pci_match_driver(pci_device_t *dev) {
    for (int i = 0; i < pci_driver_count; i++) {
        pci_driver_t *drv = pci_drivers[i];
        
        int match = 0;
        
        // Check vendor/device ID match
        if (drv->vendor_id != 0xFFFF && drv->device_id != 0xFFFF) {
            if (dev->vendor_id == drv->vendor_id && dev->device_id == drv->device_id) {
                match = 1;
            }
        }
        
        // Check class match
        if (drv->class_code != 0xFF) {
            if (dev->class_code == drv->class_code && 
                (drv->subclass == 0xFF || dev->subclass == drv->subclass)) {
                match = 1;
            }
        }
        
        if (match && drv->probe) {
            com_write_string(COM1_PORT, "[PCI] Probing driver: ");
            com_write_string(COM1_PORT, drv->name);
            com_write_string(COM1_PORT, "\n");
            
            if (drv->probe(dev) == 0) {
                COM_LOG_OK(COM1_PORT, "Driver loaded successfully");
            }
        }
    }
}

int pci_register_driver(pci_driver_t *driver) {
    if (pci_driver_count >= MAX_PCI_DRIVERS) {
        COM_LOG_ERROR(COM1_PORT, "Too many PCI drivers");
        return -1;
    }
    
    pci_drivers[pci_driver_count++] = driver;
    
    // Try to match with existing devices
    for (int i = 0; i < pci_device_count; i++) {
        pci_match_driver(&pci_devices[i]);
    }
    
    return 0;
}

void pci_unregister_driver(pci_driver_t *driver) {
    for (int i = 0; i < pci_driver_count; i++) {
        if (pci_drivers[i] == driver) {
            // Remove driver
            for (int j = i; j < pci_driver_count - 1; j++) {
                pci_drivers[j] = pci_drivers[j + 1];
            }
            pci_driver_count--;
            break;
        }
    }
}

// ============================================================================
// Utility Functions
// ============================================================================

const char* pci_class_name(uint8_t class_code) {
    switch (class_code) {
        case PCI_CLASS_UNCLASSIFIED: return "Unclassified";
        case PCI_CLASS_STORAGE: return "Storage";
        case PCI_CLASS_NETWORK: return "Network";
        case PCI_CLASS_DISPLAY: return "Display";
        case PCI_CLASS_MULTIMEDIA: return "Multimedia";
        case PCI_CLASS_MEMORY: return "Memory";
        case PCI_CLASS_BRIDGE: return "Bridge";
        case PCI_CLASS_COMMUNICATION: return "Communication";
        case PCI_CLASS_SYSTEM: return "System";
        case PCI_CLASS_INPUT: return "Input";
        case PCI_CLASS_DOCKING: return "Docking";
        case PCI_CLASS_PROCESSOR: return "Processor";
        case PCI_CLASS_SERIAL_BUS: return "Serial Bus";
        default: return "Unknown";
    }
}

const char* pci_vendor_name(uint16_t vendor_id) {
    switch (vendor_id) {
        case 0x8086: return "Intel";
        case 0x1022: return "AMD";
        case 0x10DE: return "NVIDIA";
        case 0x1002: return "ATI/AMD";
        case 0x15AD: return "VMware";
        case 0x1234: return "QEMU";
        case 0x80EE: return "VirtualBox";
        case 0x1AF4: return "VirtIO";
        default: return "Unknown";
    }
}

static void com_print_hex16(uint16_t v) {
    const char *hex = "0123456789abcdef";
    char b[5];
    b[0] = hex[(v >> 12) & 0xF];
    b[1] = hex[(v >> 8) & 0xF];
    b[2] = hex[(v >> 4) & 0xF];
    b[3] = hex[v & 0xF];
    b[4] = 0;
    com_write_string(COM1_PORT, b);
}

static void com_print_hex32(uint32_t v) {
    const char *hex = "0123456789abcdef";
    char b[9];
    for (int i = 0; i < 8; i++) {
        b[i] = hex[(v >> ((7 - i) * 4)) & 0xF];
    }
    b[8] = 0;
    com_write_string(COM1_PORT, b);
}

void pci_dump_device(pci_device_t *dev) {
    com_write_string(COM1_PORT, "[PCI] Device: ");

    // Bus:Device.Function
    char buf[32];
    int pos = 0;

    // Bus
    if (dev->bus < 10) buf[pos++] = '0';
    buf[pos++] = '0' + (dev->bus / 10);
    buf[pos++] = '0' + (dev->bus % 10);
    buf[pos++] = ':';

    // Device
    if (dev->device < 10) buf[pos++] = '0';
    buf[pos++] = '0' + (dev->device / 10);
    buf[pos++] = '0' + (dev->device % 10);
    buf[pos++] = '.';

    // Function
    buf[pos++] = '0' + dev->function;
    buf[pos++] = ' ';
    buf[pos] = '\0';

    com_write_string(COM1_PORT, buf);

    // Vendor/device IDs
    com_print_hex16(dev->vendor_id);
    com_write_string(COM1_PORT, ":");
    com_print_hex16(dev->device_id);
    com_write_string(COM1_PORT, " ");

    // Human names
    com_write_string(COM1_PORT, pci_vendor_name(dev->vendor_id));
    com_write_string(COM1_PORT, " [");
    com_write_string(COM1_PORT, pci_class_name(dev->class_code));
    com_write_string(COM1_PORT, "]");

    // Class/subclass/progif
    com_write_string(COM1_PORT, " class=");
    com_print_hex16(((uint16_t)dev->class_code << 8) | dev->subclass);
    com_write_string(COM1_PORT, " if=");
    com_print_hex16(dev->prog_if);
    com_write_string(COM1_PORT, "\n");

    // PCI Express: port type, link and extended config availability
    if (dev->pcie_cap) {
        com_write_string(COM1_PORT, "[PCI]   PCIe ");
        com_write_string(COM1_PORT, pcie_type_name(dev->pcie_type));
        com_printf(COM1_PORT, " cap@0x%x v%d", (uint32_t)dev->pcie_cap, (int)dev->pcie_cap_ver);
        if (dev->max_link_width) {
            com_printf(COM1_PORT, " link x%d ", (int)dev->link_width);
            com_write_string(COM1_PORT, pcie_speed_name(dev->link_speed));
            com_printf(COM1_PORT, " (max x%d ", (int)dev->max_link_width);
            com_write_string(COM1_PORT, pcie_speed_name(dev->max_link_speed));
            com_write_string(COM1_PORT, ")");
        }
        com_write_string(COM1_PORT, dev->ext_cfg ? " ext-cfg" : " no-ext-cfg");
        com_write_string(COM1_PORT, "\n");
    }
    uint8_t msi = pci_find_capability(dev, PCI_CAP_ID_MSI);
    uint8_t msix = pci_find_capability(dev, PCI_CAP_ID_MSIX);
    if (msi)
        com_printf(COM1_PORT, "[PCI]   MSI cap@0x%x\n", (uint32_t)msi);
    if (msix)
        com_printf(COM1_PORT, "[PCI]   MSI-X cap@0x%x\n", (uint32_t)msix);
    if (dev->header_type == PCI_HEADER_TYPE_BRIDGE) {
        com_printf(COM1_PORT, "[PCI]   Bridge secondary bus=%d subordinate=%d\n",
                   (int)dev->secondary_bus, (int)dev->subordinate_bus);
    }

    // For display devices, dump BARs (raw)
    if (dev->class_code == PCI_CLASS_DISPLAY) {
        for (int i = 0; i < 6; i++) {
            com_write_string(COM1_PORT, "[PCI]   BAR");
            char n[2] = { (char)('0' + i), 0 };
            com_write_string(COM1_PORT, n);
            com_write_string(COM1_PORT, "=");
            com_print_hex32(dev->bar[i]);
            com_write_string(COM1_PORT, " size=");
            com_print_hex32(dev->bar_size[i]);
            com_write_string(COM1_PORT, " type=");
            com_write_string(COM1_PORT, dev->bar_type[i] ? "IO" : "MMIO");
            com_write_string(COM1_PORT, "\n");
        }
    }
}

// ============================================================================
// Initialization
// ============================================================================

void pci_init(void) {
    
    pci_device_count = 0;
    pci_driver_count = 0;
    
    int count = pci_scan_bus();

    if (pcie_ecam_available()) {
        COM_LOG_OK(COM1_PORT, "PCI config access: PCIe ECAM (4 KiB per function)");
    } else {
        COM_LOG_INFO(COM1_PORT, "PCI config access: legacy 0xCF8/0xCFC (256 bytes per function)");
    }

    if (count == 0) {
        COM_LOG_WARN(COM1_PORT, "No PCI devices found (this is impossible on modern hardware.)");
        return;
    }
    
    // Dump all devices
    for (int i = 0; i < pci_device_count; i++) {
        pci_dump_device(&pci_devices[i]);
    }
}