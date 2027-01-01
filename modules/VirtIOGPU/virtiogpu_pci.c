/* Included by virtiogpu_sqrm.c. */

static virtio_pci_cap_t cap_common;
static virtio_pci_cap_t cap_notify;
static virtio_pci_cap_t cap_isr;
static virtio_pci_cap_t cap_device;
static uint32_t notify_off_multiplier;

static uint32_t cfg_read32(uint8_t off)
{
    return g_api->pci_cfg_read32(g_dev->bus, g_dev->device, g_dev->function, off);
}

/* ------------------------------------------------------------------ */
/* MMIO accessors (natural width, volatile, as virtio requires)        */
/* ------------------------------------------------------------------ */

#define MMIO8(base, off)  (*(volatile uint8_t  *)((volatile uint8_t *)(base) + (off)))
#define MMIO16(base, off) (*(volatile uint16_t *)((volatile uint8_t *)(base) + (off)))
#define MMIO32(base, off) (*(volatile uint32_t *)((volatile uint8_t *)(base) + (off)))

#define CC_R8(off)      MMIO8(g_common, (off))
#define CC_R16(off)     MMIO16(g_common, (off))
#define CC_R32(off)     MMIO32(g_common, (off))
#define CC_W8(off, v)   (MMIO8(g_common, (off))  = (uint8_t)(v))
#define CC_W16(off, v)  (MMIO16(g_common, (off)) = (uint16_t)(v))
#define CC_W32(off, v)  (MMIO32(g_common, (off)) = (uint32_t)(v))

/* ------------------------------------------------------------------ */
/* PCI capability discovery                                            */
/* ------------------------------------------------------------------ */

static int virtio_pci_find_capabilities(void)
{
    if (!g_dev || !g_api->pci_cfg_read32) {
        return -1;
    }

    /* Read PCI command and status registers */
    uint32_t cmd_status = cfg_read32(0x04);
    uint16_t status = (uint16_t)(cmd_status >> 16);

    if (!(status & PCI_STATUS_CAP_LIST)) {
        vlog(" {ERR} PCI device has no capabilities list\n");
        return -1;
    }

    /* Read capabilities pointer */
    uint8_t cap_ptr = cfg_read32(PCI_CAP_PTR) & 0xFC;

    int count = 0;

    while (cap_ptr != 0 && count++ < 48) {

        /* PCI capability pointers must be DWORD aligned and in range */
        if (cap_ptr < 0x40 || cap_ptr > 0xFC ||
            (cap_ptr & 0x03)) {
            vlog(" {ERR} Invalid PCI capability pointer\n");
            return -1;
        }

        uint32_t header = cfg_read32(cap_ptr);

        uint8_t cap_id   = (header >> 0)  & 0xFF;
        uint8_t next     = (header >> 8)  & 0xFF;
        uint8_t cap_len  = (header >> 16) & 0xFF;
        uint8_t cfg_type = (header >> 24) & 0xFF;

        if (cap_id == PCI_CAP_VENDOR_SPEC) {

            if (cap_len < 16 || cap_ptr + cap_len > 256) {
                vlog(" {ERR} Invalid Virtio PCI capability length\n");
                return -1;
            }

            /* +4: bar (low byte), id, padding */
            uint32_t reg = cfg_read32(cap_ptr + VIRTIO_CAP_BAR_OFF);
            uint8_t bar = reg & 0xFF;

            /* +8: offset, +12: length (both full 32-bit) */
            uint32_t offset = cfg_read32(cap_ptr + VIRTIO_CAP_OFFSET_OFF);
            uint32_t length = cfg_read32(cap_ptr + VIRTIO_CAP_LENGTH_OFF);

            virtio_pci_cap_t *target = NULL;

            switch (cfg_type) {
                case VIRTIO_PCI_CAP_COMMON: target = &cap_common; break;
                case VIRTIO_PCI_CAP_NOTIFY: target = &cap_notify; break;
                case VIRTIO_PCI_CAP_ISR:    target = &cap_isr;    break;
                case VIRTIO_PCI_CAP_DEVICE: target = &cap_device; break;
            }

            /*
             * A device may expose several capabilities of one type; any one
             * is valid. Take the first so that, for NOTIFY, the region and
             * its notify_off_multiplier always come from the SAME capability.
             */
            if (target && !target->found) {
                if (bar >= 6 || length == 0 ||
                    offset > UINT32_MAX - length) {
                    vlog(" {ERR} Invalid Virtio PCI BAR region\n");
                    return -1;
                }

                if (cfg_type == VIRTIO_PCI_CAP_NOTIFY) {
                    if (cap_len < 20) {
                        vlog(" {ERR} Invalid notification capability length\n");
                        return -1;
                    }
                    notify_off_multiplier =
                        cfg_read32(cap_ptr + VIRTIO_CAP_NOTIFY_MULT_OFF);
                }

                target->found  = 1;
                target->bar    = bar;
                target->offset = offset;
                target->length = length;
            }
        }

        cap_ptr = next;
    }

    if (cap_ptr != 0) {
        vlog(" {ERR} PCI capability list exceeded limit\n");
        return -1;
    }

    if (!cap_common.found || !cap_notify.found || !cap_isr.found) {
        vlog(" {ERR} Missing required Virtio capabilities\n");
        return -1;
    }

    if (cap_common.length < CC_MIN_LENGTH) {
        vlog(" {ERR} Common cfg region too small\n");
        return -1;
    }

    return 0;
}

/* ------------------------------------------------------------------ */
/* BAR mapping                                                         */
/* ------------------------------------------------------------------ */

/*
 * Read a BAR's full physical base straight from config space.
 * The kernel's pci_device_t.bar[] is only 32 bits wide and drops the high
 * dword of 64-bit BARs, and QEMU's modern virtio regions live in a 64-bit
 * prefetchable BAR4, so dev->bar[] cannot be trusted here.
 */
static int vg_bar_phys(uint8_t bar, uint64_t *out)
{
    uint8_t  off = (uint8_t)(0x10 + bar * 4);
    uint32_t lo  = cfg_read32(off);

    if (lo & 0x1) return -1;                       /* I/O BAR: not modern virtio */

    uint64_t base = (uint64_t)(lo & 0xFFFFFFF0u);

    if (((lo >> 1) & 0x3) == 0x2) {                /* 64-bit memory BAR */
        if (bar >= 5) return -1;
        uint32_t hi = cfg_read32((uint8_t)(off + 4));
        base |= (uint64_t)hi << 32;
    }

    if (base == 0) return -1;                      /* firmware never assigned it */
    *out = base;
    return 0;
}

/*
 * Map each BAR at most once (ioremap is a bump allocator with no unmap),
 * covering the furthest byte any capability needs inside it.
 */
static int vg_map_regions(void)
{
    uint32_t need[6] = {0, 0, 0, 0, 0, 0};
    const virtio_pci_cap_t *caps[4] = { &cap_common, &cap_notify, &cap_isr, &cap_device };

    for (int i = 0; i < 4; i++) {
        const virtio_pci_cap_t *c = caps[i];
        if (!c->found) continue;
        uint32_t end = c->offset + c->length;      /* overflow checked at discovery */
        if (end > need[c->bar]) need[c->bar] = end;
    }

    for (uint8_t b = 0; b < 6; b++) {
        if (!need[b]) continue;

        uint64_t phys;
        if (vg_bar_phys(b, &phys) != 0) {
            vlog(" {ERR} BAR "); vput_dec(b); vputs(" unusable (I/O, unassigned or 64-bit tail)\n");
            return -1;
        }

        if (g_dev->bar_size[b] != 0 && need[b] > g_dev->bar_size[b]) {
            vlog(" {ERR} Capability extends past end of BAR "); vput_dec(b); vputs("\n");
            return -1;
        }

        uint32_t len = align_up_u32(need[b], 4096);
        void *va = NULL;
        if (g_api->ioremap_guarded) va = g_api->ioremap_guarded(phys, len);
        if (!va && g_api->ioremap)  va = g_api->ioremap(phys, len);
        if (!va) {
            vlog(" {ERR} ioremap failed for BAR "); vput_dec(b); vputs("\n");
            return -1;
        }

        g_bars[b].base       = (volatile uint8_t *)va;
        g_bars[b].phys       = phys;
        g_bars[b].mapped_len = len;

        vlog(" {INFO} BAR "); vput_dec(b);
        vputs(" phys="); vput_hex(phys);
        vputs(" len="); vput_hex(len);
        vputs("\n");
    }

    g_common = g_bars[cap_common.bar].base + cap_common.offset;
    g_notify = g_bars[cap_notify.bar].base + cap_notify.offset;
    g_isr    = g_bars[cap_isr.bar].base    + cap_isr.offset;
    g_devcfg = NULL;
    if (cap_device.found && cap_device.length >= VGCFG_MIN_LENGTH)
        g_devcfg = g_bars[cap_device.bar].base + cap_device.offset;

    return 0;
}
