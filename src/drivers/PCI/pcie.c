/*
 * PCI Express support: ECAM (memory-mapped config space) discovered through the
 * ACPI MCFG table, the config accessors every PCI/PCIe access goes through
 * (ECAM first, legacy 0xCF8/0xCFC fallback), and the extended capability list.
 *
 * Device enumeration, BARs and driver matching live in pci.c.
 */

#include "moduos/drivers/PCI/pcie.h"
#include "moduos/drivers/PCI/pci.h"
#include "moduos/drivers/power/ACPI.h"
#include "moduos/kernel/memory/paging.h"
#include "moduos/kernel/io/io.h"
#include "moduos/kernel/macros.h"
#include "moduos/kernel/spinlock.h"
#include "moduos/kernel/COM/com.h"

// ============================================================================
// PCI Express ECAM (memory-mapped configuration space)
//
// ACPI MCFG describes one or more windows; each decodes 1 MiB per bus:
//   phys = base + (bus - start_bus) << 20 | device << 15 | function << 12 | offset
// Only segment group 0 is enumerated for now (pci_device_t addressing is
// bus/device/function without a segment), so windows for other segments are
// logged and ignored rather than aliased onto segment 0.
// ============================================================================

#define PCIE_MAX_ECAM_REGIONS 8

typedef struct {
    uint16_t segment;
    uint8_t  start_bus;
    uint8_t  end_bus;
    uint64_t phys;
    volatile uint8_t *virt;     // mapped (UC) base of start_bus
} pcie_ecam_region_t;

static pcie_ecam_region_t g_ecam[PCIE_MAX_ECAM_REGIONS];
static int g_ecam_count = 0;
static int g_ecam_probed = 0;

// 0xCF8/0xCFC is an index/data pair: the two accesses must not interleave.
static spinlock_t g_pci_legacy_lock;

// ---------------------------------------------------------------------------
// Legacy mechanism #1 (0xCF8/0xCFC) — offsets 0..255, segment 0 only
// ---------------------------------------------------------------------------

static inline uint32_t legacy_cfg_addr(uint8_t bus, uint8_t dev, uint8_t func, uint16_t off) {
    return 0x80000000u |
           ((uint32_t)bus << 16) |
           ((uint32_t)(dev & 0x1F) << 11) |
           ((uint32_t)(func & 0x07) << 8) |
           (uint32_t)(off & 0xFC);
}

static uint32_t legacy_read32(uint8_t bus, uint8_t dev, uint8_t func, uint16_t off) {
    uint64_t fl;
    spinlock_lock_irqsave(&g_pci_legacy_lock, &fl);
    outl(PCI_CONFIG_ADDRESS, legacy_cfg_addr(bus, dev, func, off));
    uint32_t v = inl(PCI_CONFIG_DATA);
    spinlock_unlock_irqrestore(&g_pci_legacy_lock, fl);
    return v;
}

static uint16_t legacy_read16(uint8_t bus, uint8_t dev, uint8_t func, uint16_t off) {
    uint64_t fl;
    spinlock_lock_irqsave(&g_pci_legacy_lock, &fl);
    outl(PCI_CONFIG_ADDRESS, legacy_cfg_addr(bus, dev, func, off));
    uint16_t v = inw((uint16_t)(PCI_CONFIG_DATA + (off & 2)));
    spinlock_unlock_irqrestore(&g_pci_legacy_lock, fl);
    return v;
}

static uint8_t legacy_read8(uint8_t bus, uint8_t dev, uint8_t func, uint16_t off) {
    uint64_t fl;
    spinlock_lock_irqsave(&g_pci_legacy_lock, &fl);
    outl(PCI_CONFIG_ADDRESS, legacy_cfg_addr(bus, dev, func, off));
    uint8_t v = inb((uint16_t)(PCI_CONFIG_DATA + (off & 3)));
    spinlock_unlock_irqrestore(&g_pci_legacy_lock, fl);
    return v;
}

static void legacy_write32(uint8_t bus, uint8_t dev, uint8_t func, uint16_t off, uint32_t val) {
    uint64_t fl;
    spinlock_lock_irqsave(&g_pci_legacy_lock, &fl);
    outl(PCI_CONFIG_ADDRESS, legacy_cfg_addr(bus, dev, func, off));
    outl(PCI_CONFIG_DATA, val);
    spinlock_unlock_irqrestore(&g_pci_legacy_lock, fl);
}

static void legacy_write16(uint8_t bus, uint8_t dev, uint8_t func, uint16_t off, uint16_t val) {
    uint64_t fl;
    spinlock_lock_irqsave(&g_pci_legacy_lock, &fl);
    outl(PCI_CONFIG_ADDRESS, legacy_cfg_addr(bus, dev, func, off));
    outw((uint16_t)(PCI_CONFIG_DATA + (off & 2)), val);
    spinlock_unlock_irqrestore(&g_pci_legacy_lock, fl);
}

static void legacy_write8(uint8_t bus, uint8_t dev, uint8_t func, uint16_t off, uint8_t val) {
    uint64_t fl;
    spinlock_lock_irqsave(&g_pci_legacy_lock, &fl);
    outl(PCI_CONFIG_ADDRESS, legacy_cfg_addr(bus, dev, func, off));
    outb((uint16_t)(PCI_CONFIG_DATA + (off & 3)), val);
    spinlock_unlock_irqrestore(&g_pci_legacy_lock, fl);
}

// ---------------------------------------------------------------------------
// ECAM lookup
// ---------------------------------------------------------------------------

// Returns the mapped address of config register `off`, or NULL if no ECAM
// window covers (seg, bus). Caller has validated dev/func/off ranges.
static volatile uint8_t *ecam_ptr(uint16_t seg, uint8_t bus, uint8_t dev, uint8_t func, uint16_t off) {
    for (int i = 0; i < g_ecam_count; i++) {
        const pcie_ecam_region_t *r = &g_ecam[i];
        if (r->segment != seg || bus < r->start_bus || bus > r->end_bus) continue;
        uint64_t rel = ((uint64_t)(bus - r->start_bus) << 20) |
                       ((uint64_t)dev << 15) |
                       ((uint64_t)func << 12) |
                       (uint64_t)off;
        return r->virt + rel;
    }
    return NULL;
}

static inline int cfg_args_ok(uint8_t dev, uint8_t func, uint16_t off) {
    return dev < 32 && func < 8 && off < PCIE_CFG_SPACE_SIZE;
}

int pcie_ecam_available(void) {
    return g_ecam_count > 0;
}

// ---------------------------------------------------------------------------
// Public config space accessors (ECAM first, legacy fallback)
// ---------------------------------------------------------------------------

uint32_t pcie_cfg_read32(uint16_t seg, uint8_t bus, uint8_t dev, uint8_t func, uint16_t off) {
    if (!cfg_args_ok(dev, func, off)) return 0xFFFFFFFFu;
    off &= (uint16_t)~3u;
    volatile uint8_t *p = ecam_ptr(seg, bus, dev, func, off);
    if (p) return *(volatile uint32_t *)p;
    if (seg == 0 && off < PCI_CFG_SPACE_SIZE) return legacy_read32(bus, dev, func, off);
    return 0xFFFFFFFFu;
}

uint16_t pcie_cfg_read16(uint16_t seg, uint8_t bus, uint8_t dev, uint8_t func, uint16_t off) {
    if (!cfg_args_ok(dev, func, off)) return 0xFFFFu;
    off &= (uint16_t)~1u;
    volatile uint8_t *p = ecam_ptr(seg, bus, dev, func, off);
    if (p) return *(volatile uint16_t *)p;
    if (seg == 0 && off < PCI_CFG_SPACE_SIZE) return legacy_read16(bus, dev, func, off);
    return 0xFFFFu;
}

uint8_t pcie_cfg_read8(uint16_t seg, uint8_t bus, uint8_t dev, uint8_t func, uint16_t off) {
    if (!cfg_args_ok(dev, func, off)) return 0xFFu;
    volatile uint8_t *p = ecam_ptr(seg, bus, dev, func, off);
    if (p) return *p;
    if (seg == 0 && off < PCI_CFG_SPACE_SIZE) return legacy_read8(bus, dev, func, off);
    return 0xFFu;
}

void pcie_cfg_write32(uint16_t seg, uint8_t bus, uint8_t dev, uint8_t func, uint16_t off, uint32_t val) {
    if (!cfg_args_ok(dev, func, off)) return;
    off &= (uint16_t)~3u;
    volatile uint8_t *p = ecam_ptr(seg, bus, dev, func, off);
    if (p) { *(volatile uint32_t *)p = val; return; }
    if (seg == 0 && off < PCI_CFG_SPACE_SIZE) legacy_write32(bus, dev, func, off, val);
}

void pcie_cfg_write16(uint16_t seg, uint8_t bus, uint8_t dev, uint8_t func, uint16_t off, uint16_t val) {
    if (!cfg_args_ok(dev, func, off)) return;
    off &= (uint16_t)~1u;
    volatile uint8_t *p = ecam_ptr(seg, bus, dev, func, off);
    if (p) { *(volatile uint16_t *)p = val; return; }
    if (seg == 0 && off < PCI_CFG_SPACE_SIZE) legacy_write16(bus, dev, func, off, val);
}

void pcie_cfg_write8(uint16_t seg, uint8_t bus, uint8_t dev, uint8_t func, uint16_t off, uint8_t val) {
    if (!cfg_args_ok(dev, func, off)) return;
    volatile uint8_t *p = ecam_ptr(seg, bus, dev, func, off);
    if (p) { *p = val; return; }
    if (seg == 0 && off < PCI_CFG_SPACE_SIZE) legacy_write8(bus, dev, func, off, val);
}

// ============================================================================
// ECAM discovery (ACPI MCFG)
// ============================================================================

void pcie_ecam_init(void) {
    if (g_ecam_probed) return;
    g_ecam_probed = 1;
    g_ecam_count = 0;

    if (!acpi_is_available()) {
        COM_LOG_INFO(COM1_PORT, "PCIe: ACPI unavailable, using legacy config access");
        return;
    }

    acpi_mcfg_t *m = acpi_get_mcfg();
    if (!m) {
        COM_LOG_INFO(COM1_PORT, "PCIe: no MCFG, using legacy config access");
        return;
    }

    uint32_t n = (m->header.length - (uint32_t)sizeof(acpi_mcfg_t)) / (uint32_t)sizeof(acpi_mcfg_entry_t);

    for (uint32_t i = 0; i < n; i++) {
        uint64_t base  = m->entries[i].base_address;
        uint16_t seg   = m->entries[i].segment_group;
        uint8_t  sbus  = m->entries[i].start_bus;
        uint8_t  ebus  = m->entries[i].end_bus;

        com_printf(COM1_PORT, "[PCIe] MCFG window: seg=%d buses=%d-%d base=0x%08x%08x\n",
                   (int)seg, (int)sbus, (int)ebus,
                   (uint32_t)(base >> 32), (uint32_t)(base & 0xFFFFFFFFu));

        if (ebus < sbus || base == 0) {
            COM_LOG_WARN(COM1_PORT, "PCIe: invalid MCFG window, skipping");
            continue;
        }
        if (seg != 0) {
            COM_LOG_WARN(COM1_PORT, "PCIe: non-zero segment group not supported yet, skipping window");
            continue;
        }
        if (g_ecam_count >= PCIE_MAX_ECAM_REGIONS) {
            COM_LOG_WARN(COM1_PORT, "PCIe: too many MCFG windows, skipping");
            break;
        }

        uint64_t size = ((uint64_t)(ebus - sbus) + 1) << 20;
        void *virt = ioremap(base, size);
        if (!virt) {
            COM_LOG_ERROR(COM1_PORT, "PCIe: failed to map ECAM window");
            continue;
        }

        pcie_ecam_region_t *r = &g_ecam[g_ecam_count];
        r->segment   = seg;
        r->start_bus = sbus;
        r->end_bus   = ebus;
        r->phys      = base;
        r->virt      = (volatile uint8_t *)virt;

        // Some firmware publishes an MCFG whose window the chipset never
        // enabled. If this window claims to cover bus 0, device 0:0.0 (the host
        // bridge) must read back the same through ECAM as through 0xCF8; if
        // ECAM reads all-ones while the legacy path sees a device, the window
        // is dead and we must not use it.
        if (sbus == 0) {
            uint32_t via_ecam   = *(volatile uint32_t *)r->virt;
            uint32_t via_legacy = legacy_read32(0, 0, 0, 0);
            if (via_legacy != 0xFFFFFFFFu && via_ecam != via_legacy) {
                COM_LOG_WARN(COM1_PORT, "PCIe: ECAM window does not match legacy config reads, ignoring it");
                continue;   // g_ecam_count not incremented; slot is reused
            }
        }

        g_ecam_count++;
    }

    if (g_ecam_count > 0) {
        com_printf(COM1_PORT, "[PCIe] ECAM active: %d window(s), extended config space enabled\n", g_ecam_count);
    } else {
        COM_LOG_WARN(COM1_PORT, "PCIe: no usable ECAM window, using legacy config access");
    }
}

// ============================================================================
// Extended capabilities / reachability
// ============================================================================

int pcie_ext_cfg_reachable(uint8_t bus, uint8_t dev, uint8_t func) {
    if (dev >= 32 || func >= 8) return 0;
    if (!ecam_ptr(0, bus, dev, func, PCIE_EXT_CAP_START)) return 0;
    return pcie_cfg_read32(0, bus, dev, func, PCIE_EXT_CAP_START) != 0xFFFFFFFFu;
}

uint16_t pcie_find_ext_capability_bdf(uint8_t bus, uint8_t dev, uint8_t func, uint16_t cap_id) {
    // The extended list lives above offset 0xFF: ECAM only.
    if (dev >= 32 || func >= 8) return 0;
    if (!ecam_ptr(0, bus, dev, func, PCIE_EXT_CAP_START)) return 0;

    uint16_t off = PCIE_EXT_CAP_START;
    // (4096-256)/8 = 480 is the most headers that can fit.
    for (int ttl = 480; ttl > 0; ttl--) {
        uint32_t hdr = pcie_cfg_read32(0, bus, dev, func, off);
        if (hdr == 0 || hdr == 0xFFFFFFFFu) return 0;     // empty list / no device
        if ((hdr & 0xFFFF) == cap_id) return off;
        off = (uint16_t)((hdr >> 20) & 0xFFC);
        if (off < PCIE_EXT_CAP_START) return 0;
    }
    return 0;
}

// ============================================================================
// Names
// ============================================================================

const char* pcie_type_name(uint8_t t) {
    switch (t) {
        case PCIE_TYPE_ENDPOINT:        return "Endpoint";
        case PCIE_TYPE_LEGACY_ENDPOINT: return "Legacy Endpoint";
        case PCIE_TYPE_ROOT_PORT:       return "Root Port";
        case PCIE_TYPE_UPSTREAM:        return "Switch Upstream Port";
        case PCIE_TYPE_DOWNSTREAM:      return "Switch Downstream Port";
        case PCIE_TYPE_PCI_BRIDGE:      return "PCIe-to-PCI Bridge";
        case PCIE_TYPE_PCIE_BRIDGE:     return "PCI-to-PCIe Bridge";
        case PCIE_TYPE_RC_ENDPOINT:     return "RC Integrated Endpoint";
        case PCIE_TYPE_RC_EVENT_COLL:   return "RC Event Collector";
        default:                        return "Unknown";
    }
}

const char* pcie_speed_name(uint8_t code) {
    switch (code) {
        case PCIE_LINK_SPEED_2_5GT: return "2.5GT/s";
        case PCIE_LINK_SPEED_5GT:   return "5GT/s";
        case PCIE_LINK_SPEED_8GT:   return "8GT/s";
        case PCIE_LINK_SPEED_16GT:  return "16GT/s";
        case PCIE_LINK_SPEED_32GT:  return "32GT/s";
        case PCIE_LINK_SPEED_64GT:  return "64GT/s";
        default:                    return "?";
    }
}
