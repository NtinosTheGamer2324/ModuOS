/*
 * pcie_msix_test.sqrm - boot-time self test for PCIe config access, MSI-X and
 * MSI. Delivery is tested with devices no ModuOS driver owns:
 *
 *   -device pcie-root-port,id=rp0 -device virtio-rng-pci,bus=rp0   (MSI-X)
 *   -device edu                                                    (MSI)
 *
 * ECAM needs -machine q35. Missing hardware is reported as SKIP.
 */

#include <stdint.h>
#include <stddef.h>

#include "moduos/kernel/sqrm.h"

/* USB type: loads late and gets PCI, ioremap and DMA with no side effects. */
SQRM_DEFINE_MODULE(SQRM_TYPE_USB, "pcie_msix_test");

#define COM1_PORT               0x3F8

#define VIRTIO_VENDOR           0x1AF4
#define VIRTIO_RNG_MODERN       0x1044
#define VIRTIO_RNG_TRANSITIONAL 0x1005
#define EDU_VENDOR              0x1234
#define EDU_DEVICE              0x11E8

#define VIRTIO_CAP_COMMON       1
#define VIRTIO_CAP_NOTIFY       2

#define VIRTIO_STATUS_ACK       1
#define VIRTIO_STATUS_DRIVER    2
#define VIRTIO_STATUS_DRIVER_OK 4
#define VIRTIO_STATUS_FEAT_OK   8

/* virtio_pci_common_cfg offsets */
#define VC_DRIVER_FEATURE_SEL   0x08
#define VC_DRIVER_FEATURE       0x0C
#define VC_MSIX_CONFIG          0x10
#define VC_DEVICE_STATUS        0x14
#define VC_QUEUE_SELECT         0x16
#define VC_QUEUE_SIZE           0x18
#define VC_QUEUE_MSIX_VECTOR    0x1A
#define VC_QUEUE_ENABLE         0x1C
#define VC_QUEUE_NOTIFY_OFF     0x1E
#define VC_QUEUE_DESC           0x20
#define VC_QUEUE_AVAIL          0x28
#define VC_QUEUE_USED           0x30

#define VQ_SIZE                 8
#define VQ_AVAIL_OFF            256
#define VQ_USED_OFF             512
#define VQ_DATA_OFF             1024
#define VQ_DATA_LEN             64
#define VQ_DESC_F_WRITE         2

#define EDU_REG_ID              0x00
#define EDU_REG_IRQ_STATUS      0x24
#define EDU_REG_IRQ_RAISE       0x60
#define EDU_REG_IRQ_ACK         0x64

#define IRQ_TIMEOUT_MS          200

typedef struct {
    volatile uint32_t count;
} test_irq_t;

typedef struct {
    volatile uint32_t count;
    volatile uint8_t *regs;
} test_edu_t;

typedef struct {
    volatile uint8_t *common;
    volatile uint16_t *notify;
    volatile uint8_t *ring;
    uint64_t ring_phys;
    uint16_t avail_idx;
} test_rng_t;

static const sqrm_kernel_api_t *g_api;
static test_irq_t g_rng_irq;
static test_edu_t g_edu;
static uint32_t g_pass, g_fail, g_skip;

// ============================================================================
// Output
// ============================================================================

static void log_str(const char *s) {
    g_api->com_write_string(COM1_PORT, s);
}

static void log_hex(uint32_t v, int digits) {
    char buf[9];
    for (int i = 0; i < digits; i++)
        buf[i] = "0123456789abcdef"[(v >> ((digits - 1 - i) * 4)) & 0xF];
    buf[digits] = 0;
    log_str(buf);
}

static void log_bdf(const pci_device_t *dev) {
    log_hex(dev->bus, 2);
    log_str(":");
    log_hex(dev->device, 2);
    log_str(".");
    log_hex(dev->function, 1);
    log_str(" ");
    log_hex(dev->vendor_id, 4);
    log_str(":");
    log_hex(dev->device_id, 4);
}

static void report(const char *tag, const char *what) {
    log_str("[PCITEST] ");
    log_str(tag);
    log_str(what);
    log_str("\n");
}

static int check(int ok, const char *what) {
    if (ok) g_pass++;
    else g_fail++;
    report(ok ? "PASS " : "FAIL ", what);
    return ok;
}

static void skip(const char *what) {
    g_skip++;
    report("SKIP ", what);
}

// ============================================================================
// Helpers
// ============================================================================

static uint8_t cfg8(const pci_device_t *d, uint16_t off) {
    return g_api->pcie_cfg_read8(0, d->bus, d->device, d->function, off);
}

static uint32_t cfg32(const pci_device_t *d, uint16_t off) {
    return g_api->pcie_cfg_read32(0, d->bus, d->device, d->function, off);
}

static void mmio_w8(volatile uint8_t *b, uint32_t o, uint8_t v) {
    *(volatile uint8_t *)(b + o) = v;
}
static void mmio_w16(volatile uint8_t *b, uint32_t o, uint16_t v) {
    *(volatile uint16_t *)(b + o) = v;
}
static void mmio_w32(volatile uint8_t *b, uint32_t o, uint32_t v) {
    *(volatile uint32_t *)(b + o) = v;
}
static void mmio_w64(volatile uint8_t *b, uint32_t o, uint64_t v) {
    mmio_w32(b, o, (uint32_t)v);
    mmio_w32(b, o + 4, (uint32_t)(v >> 32));
}
static uint8_t mmio_r8(volatile uint8_t *b, uint32_t o) {
    return *(volatile uint8_t *)(b + o);
}
static uint16_t mmio_r16(volatile uint8_t *b, uint32_t o) {
    return *(volatile uint16_t *)(b + o);
}
static uint32_t mmio_r32(volatile uint8_t *b, uint32_t o) {
    return *(volatile uint32_t *)(b + o);
}

/* 1 once *count reaches want, 0 on timeout. */
static int wait_count(volatile uint32_t *count, uint32_t want) {
    for (int ms = 0; ms < IRQ_TIMEOUT_MS; ms++) {
        if (*count >= want) return 1;
        g_api->sleep_ms(1);
    }
    return *count >= want;
}

static pci_device_t *find_device(uint16_t vendor, uint16_t device) {
    int n = g_api->pci_get_device_count();
    for (int i = 0; i < n; i++) {
        pci_device_t *d = g_api->pci_get_device(i);
        if (d && d->vendor_id == vendor && d->device_id == device) return d;
    }
    return NULL;
}

// ============================================================================
// PCIe
// ============================================================================

static void test_pcie(void) {
    int n = g_api->pci_get_device_count();
    int pcie = 0, ext = 0;
    int ids_ok = 1, caps_ok = 1, ext_ok = 1;

    for (int i = 0; i < n; i++) {
        pci_device_t *d = g_api->pci_get_device(i);
        if (!d) continue;

        uint32_t id = (uint32_t)d->vendor_id | ((uint32_t)d->device_id << 16);
        if (cfg32(d, PCI_VENDOR_ID) != id) ids_ok = 0;

        if (!d->pcie_cap) continue;
        pcie++;
        if (g_api->pci_find_capability(d, PCI_CAP_ID_EXP) != d->pcie_cap ||
            cfg8(d, d->pcie_cap) != PCI_CAP_ID_EXP)
            caps_ok = 0;

        log_str("[PCITEST]   PCIe ");
        log_bdf(d);
        log_str(" type=");
        log_hex(d->pcie_type, 1);
        log_str(" width=x");
        log_hex(d->link_width, 2);
        log_str("(hex) speed=");
        log_hex(d->link_speed, 1);
        log_str(d->ext_cfg ? " ext-cfg\n" : "\n");

        if (!d->ext_cfg) continue;
        ext++;
        /* Offset 0x100 reads all-ones when extended space is not decoded. */
        if (cfg32(d, PCIE_EXT_CAP_START) == 0xFFFFFFFFu) ext_ok = 0;
        uint32_t hdr = cfg32(d, PCIE_EXT_CAP_START);
        uint16_t first = (uint16_t)(hdr & 0xFFFF);
        if (first && g_api->pci_find_ext_capability(d, first) != PCIE_EXT_CAP_START)
            ext_ok = 0;
    }

    check(n > 0 && ids_ok, "config reads match the enumerated IDs");

    if (!g_api->pcie_ecam_available()) skip("ECAM (no usable MCFG; use q35)");
    else check(1, "ECAM available");

    if (!pcie) skip("PCIe capability (no PCIe device)");
    else check(caps_ok, "PCIe capability lookup");

    if (!ext) skip("extended config space (no reachable PCIe function)");
    else check(ext_ok, "extended config space and capability walk");
}

// ============================================================================
// MSI-X (virtio-rng)
// ============================================================================

static void rng_irq(void *ctx) {
    ((test_irq_t *)ctx)->count++;
}

static volatile uint8_t *rng_map_cap(pci_device_t *d, uint8_t cap) {
    uint8_t bar = cfg8(d, (uint16_t)(cap + 4));
    uint32_t off = cfg32(d, (uint16_t)(cap + 8));
    uint32_t len = cfg32(d, (uint16_t)(cap + 12));
    if (bar >= 6 || !len) return NULL;

    uint64_t phys = g_api->pci_get_bar_phys(d, bar);
    if (!phys || (uint64_t)off + len > g_api->pci_get_bar_size64(d, bar))
        return NULL;
    return (volatile uint8_t *)g_api->ioremap(phys + off, len);
}

static int rng_find_regs(pci_device_t *d, test_rng_t *r, uint32_t *mult) {
    volatile uint8_t *notify_base = NULL;

    /* virtio has several vendor capabilities, so walk the whole list. */
    uint8_t cap = g_api->pci_find_capability(d, PCI_CAP_ID_VNDR);
    for (int ttl = 48; cap >= 0x40 && ttl > 0; ttl--) {
        if (cfg8(d, cap) == PCI_CAP_ID_VNDR) {
            uint8_t type = cfg8(d, (uint16_t)(cap + 3));
            if (type == VIRTIO_CAP_COMMON && !r->common) {
                r->common = rng_map_cap(d, cap);
            } else if (type == VIRTIO_CAP_NOTIFY && !notify_base) {
                notify_base = rng_map_cap(d, cap);
                *mult = cfg32(d, (uint16_t)(cap + 16));
            }
        }
        cap = cfg8(d, (uint16_t)(cap + 1)) & 0xFC;
    }

    r->notify = (volatile uint16_t *)notify_base;
    return r->common && notify_base;
}

static int rng_setup_queue(test_rng_t *r, uint32_t notify_mult) {
    volatile uint8_t *c = r->common;

    mmio_w8(c, VC_DEVICE_STATUS, 0);
    for (int ms = 0; mmio_r8(c, VC_DEVICE_STATUS) != 0; ms++) {
        if (ms >= IRQ_TIMEOUT_MS) return 0;
        g_api->sleep_ms(1);
    }
    mmio_w8(c, VC_DEVICE_STATUS, VIRTIO_STATUS_ACK);
    mmio_w8(c, VC_DEVICE_STATUS, VIRTIO_STATUS_ACK | VIRTIO_STATUS_DRIVER);

    /* Accept only VIRTIO_F_VERSION_1 (bit 32). */
    mmio_w32(c, VC_DRIVER_FEATURE_SEL, 0);
    mmio_w32(c, VC_DRIVER_FEATURE, 0);
    mmio_w32(c, VC_DRIVER_FEATURE_SEL, 1);
    mmio_w32(c, VC_DRIVER_FEATURE, 1);
    mmio_w8(c, VC_DEVICE_STATUS, VIRTIO_STATUS_ACK | VIRTIO_STATUS_DRIVER |
                                 VIRTIO_STATUS_FEAT_OK);
    if (!(mmio_r8(c, VC_DEVICE_STATUS) & VIRTIO_STATUS_FEAT_OK)) return 0;

    mmio_w16(c, VC_MSIX_CONFIG, 0xFFFF);
    mmio_w16(c, VC_QUEUE_SELECT, 0);
    if (mmio_r16(c, VC_QUEUE_SIZE) < VQ_SIZE) return 0;
    mmio_w16(c, VC_QUEUE_SIZE, VQ_SIZE);
    mmio_w16(c, VC_QUEUE_MSIX_VECTOR, 0);
    if (mmio_r16(c, VC_QUEUE_MSIX_VECTOR) != 0) return 0;
    mmio_w64(c, VC_QUEUE_DESC, r->ring_phys);
    mmio_w64(c, VC_QUEUE_AVAIL, r->ring_phys + VQ_AVAIL_OFF);
    mmio_w64(c, VC_QUEUE_USED, r->ring_phys + VQ_USED_OFF);

    r->notify = (volatile uint16_t *)((volatile uint8_t *)r->notify +
                (uint32_t)mmio_r16(c, VC_QUEUE_NOTIFY_OFF) * notify_mult);

    mmio_w16(c, VC_QUEUE_ENABLE, 1);
    mmio_w8(c, VC_DEVICE_STATUS, VIRTIO_STATUS_ACK | VIRTIO_STATUS_DRIVER |
                                 VIRTIO_STATUS_FEAT_OK | VIRTIO_STATUS_DRIVER_OK);
    return 1;
}

/* Queues one device-writable buffer and notifies the device. */
static void rng_kick(test_rng_t *r) {
    volatile uint16_t *avail = (volatile uint16_t *)(r->ring + VQ_AVAIL_OFF);

    mmio_w64(r->ring, 0, r->ring_phys + VQ_DATA_OFF);
    mmio_w32(r->ring, 8, VQ_DATA_LEN);
    mmio_w16(r->ring, 12, VQ_DESC_F_WRITE);
    mmio_w16(r->ring, 14, 0);

    avail[2 + (r->avail_idx % VQ_SIZE)] = 0;
    __asm__ volatile("mfence" ::: "memory");
    avail[1] = ++r->avail_idx;
    __asm__ volatile("mfence" ::: "memory");
    *r->notify = 0;
}

static int rng_wait_used(test_rng_t *r) {
    for (int ms = 0; ms < IRQ_TIMEOUT_MS; ms++) {
        if (mmio_r16(r->ring, VQ_USED_OFF + 2) == r->avail_idx) return 1;
        g_api->sleep_ms(1);
    }
    return 0;
}

static void rng_run(pci_device_t *d, test_rng_t *r) {
    if (!check(g_api->pci_msix_set_handler(d, 0, rng_irq, &g_rng_irq) == 0,
               "MSI-X handler installed"))
        return;

    rng_kick(r);
    if (!check(wait_count(&g_rng_irq.count, 1), "MSI-X interrupt delivered"))
        return;

    check(g_api->pci_msix_set_masked(d, 0, 1) == 0, "MSI-X entry masked");
    rng_kick(r);
    int used = rng_wait_used(r);
    g_api->sleep_ms(10);
    check(used && g_rng_irq.count == 1, "masked entry holds the interrupt back");

    g_api->pci_msix_set_masked(d, 0, 0);
    check(wait_count(&g_rng_irq.count, 2), "pending interrupt fires on unmask");
}

static void test_msix(void) {
    pci_device_t *d = find_device(VIRTIO_VENDOR, VIRTIO_RNG_MODERN);
    if (!d) d = find_device(VIRTIO_VENDOR, VIRTIO_RNG_TRANSITIONAL);
    if (!d) {
        skip("MSI-X (no virtio-rng device)");
        return;
    }

    log_str("[PCITEST]   MSI-X target ");
    log_bdf(d);
    log_str(d->pcie_cap ? " (PCIe)\n" : " (conventional PCI)\n");

    if (!check(g_api->pci_msix_table_size(d) >= 1, "MSI-X capability present"))
        return;

    test_rng_t r = { 0 };
    uint32_t mult = 0;
    g_api->pci_enable_memory_space(d);
    g_api->pci_enable_bus_mastering(d);
    if (!check(rng_find_regs(d, &r, &mult), "virtio registers mapped")) return;

    dma_buffer_t dma;
    if (!check(g_api->dma_alloc(&dma, 4096, 4096) == 0, "DMA page allocated"))
        return;
    r.ring = (volatile uint8_t *)dma.virt;
    r.ring_phys = dma.phys;
    for (int i = 0; i < 4096; i++) r.ring[i] = 0;

    if (check(g_api->pci_msix_enable(d, 1) == 0, "MSI-X enabled")) {
        check(g_api->pci_msix_enable(d, 1) != 0, "second enable refused");

        if (check(rng_setup_queue(&r, mult), "virtqueue set up with vector 0"))
            rng_run(d, &r);

        /* Device first, so nothing can signal while MSI-X is torn down. */
        mmio_w8(r.common, VC_DEVICE_STATUS, 0);
        (void)mmio_r8(r.common, VC_DEVICE_STATUS);
        g_api->pci_msix_disable(d);
    }
    g_api->dma_free(&dma);
}

// ============================================================================
// MSI (QEMU edu)
// ============================================================================

static void edu_irq(void *ctx) {
    test_edu_t *e = (test_edu_t *)ctx;
    mmio_w32(e->regs, EDU_REG_IRQ_ACK, mmio_r32(e->regs, EDU_REG_IRQ_STATUS));
    e->count++;
}

static void test_msi(void) {
    pci_device_t *d = find_device(EDU_VENDOR, EDU_DEVICE);
    if (!d) {
        skip("MSI (no edu device)");
        return;
    }

    g_api->pci_enable_memory_space(d);
    uint64_t phys = g_api->pci_get_bar_phys(d, 0);
    if (phys) g_edu.regs = (volatile uint8_t *)g_api->ioremap(phys, 4096);
    if (!check(g_edu.regs && (mmio_r32(g_edu.regs, EDU_REG_ID) & 0xFF) == 0xED,
               "edu registers mapped"))
        return;

    if (!check(g_api->pci_msi_enable(d, edu_irq, &g_edu) == 0, "MSI enabled"))
        return;

    mmio_w32(g_edu.regs, EDU_REG_IRQ_RAISE, 1);
    check(wait_count(&g_edu.count, 1), "MSI interrupt delivered");
    mmio_w32(g_edu.regs, EDU_REG_IRQ_RAISE, 1);
    check(wait_count(&g_edu.count, 2), "MSI delivers again after ack");

    /* Nothing is raised after this: edu would assert the unhandled INTx. */
    g_api->pci_msi_disable(d);
}

// ============================================================================
// Entry
// ============================================================================

int sqrm_module_init(const sqrm_kernel_api_t *api) {
    g_api = api;

    if (api->sdk_version < SQRM_SDK_VERSION_MAKE(1, 2)) {
        report("SKIP ", "kernel SDK older than 1.2");
        return 0;
    }

    report("", "PCIe / MSI-X / MSI self test");
    test_pcie();
    test_msix();
    test_msi();

    log_str("[PCITEST] done: pass=0x");
    log_hex(g_pass, 2);
    log_str(" fail=0x");
    log_hex(g_fail, 2);
    log_str(" skip=0x");
    log_hex(g_skip, 2);
    log_str(g_fail ? "  ** FAILURES **\n" : "  OK\n");

    /* Stay resident even on failure: the handlers live in this image. */
    return 0;
}