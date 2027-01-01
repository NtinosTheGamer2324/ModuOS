/*
 * MSI / MSI-X: vector allocation, capability programming and dispatch.
 */

#include "moduos/drivers/PCI/msi.h"
#include "moduos/arch/AMD64/apic/apic.h"
#include "moduos/arch/AMD64/interrupts/irq.h"
#include "moduos/kernel/sqrm_internal.h"
#include "moduos/kernel/process/process_new.h"
#include "moduos/kernel/memory/paging.h"
#include "moduos/kernel/spinlock.h"
#include "moduos/kernel/smp.h"
#include "moduos/kernel/COM/com.h"

#define MSI_ADDR_BASE           0xFEE00000u
#define MSI_ADDR_DEST_SHIFT     12

#define MSI_CTRL                0x02
#define MSI_CTRL_ENABLE         0x0001
#define MSI_CTRL_MME_MASK       0x0070
#define MSI_CTRL_64BIT          0x0080
#define MSI_CTRL_MASKABLE       0x0100
#define MSI_ADDR_LO             0x04
#define MSI_ADDR_HI             0x08
#define MSI_DATA_32             0x08
#define MSI_DATA_64             0x0C
#define MSI_MASK_32             0x0C
#define MSI_MASK_64             0x10

#define MSIX_CTRL               0x02
#define MSIX_CTRL_SIZE_MASK     0x07FF
#define MSIX_CTRL_FUNC_MASK     0x4000
#define MSIX_CTRL_ENABLE        0x8000
#define MSIX_TABLE              0x04
#define MSIX_TABLE_BIR_MASK     0x7u

/* Table entry layout in dwords; the table only tolerates dword/qword access. */
#define MSIX_ENTRY_DWORDS       4
#define MSIX_ENTRY_ADDR_LO      0
#define MSIX_ENTRY_ADDR_HI      1
#define MSIX_ENTRY_DATA         2
#define MSIX_ENTRY_CTRL         3
#define MSIX_ENTRY_MASKED       0x1u

#define MSIX_MAX_DEVICES        16

typedef struct {
    pci_device_t *dev;          /* NULL = vector free */
    msi_handler_t handler;
    void *ctx;
    volatile uint32_t running;  /* CPUs currently inside dispatch */
} msi_slot_t;

/* Records outlive disable so the table mapping is reused (no iounmap). */
typedef struct {
    pci_device_t *dev;
    volatile uint32_t *table;
    uint16_t table_size;
    uint16_t nvec;              /* 0 = MSI-X currently disabled */
    uint8_t cap;
    uint8_t slot[MSI_VECTOR_COUNT];
} msix_device_t;

static msi_slot_t g_msi_slots[MSI_VECTOR_COUNT];
static msix_device_t g_msix_devices[MSIX_MAX_DEVICES];
static spinlock_t g_msi_lock;

static uint16_t msi_cfg_read16(const pci_device_t *dev, uint16_t off) {
    return pcie_cfg_read16(0, dev->bus, dev->device, dev->function, off);
}

static uint32_t msi_cfg_read32(const pci_device_t *dev, uint16_t off) {
    return pcie_cfg_read32(0, dev->bus, dev->device, dev->function, off);
}

static void msi_cfg_write16(const pci_device_t *dev, uint16_t off, uint16_t val) {
    pcie_cfg_write16(0, dev->bus, dev->device, dev->function, off, val);
}

static void msi_cfg_write32(const pci_device_t *dev, uint16_t off, uint32_t val) {
    pcie_cfg_write32(0, dev->bus, dev->device, dev->function, off, val);
}

/* Physical destination, fixed delivery; no redirection hint. */
static uint32_t msi_message_address(uint32_t apic_id) {
    return MSI_ADDR_BASE | (apic_id << MSI_ADDR_DEST_SHIFT);
}

static int msi_cpu_apic_id(uint32_t cpu, uint32_t *apic_id) {
    if (cpu == 0) {
        *apic_id = apic_get_bsp_id();
        return 0;
    }
    if (smp_get_cpu_state(cpu) != CPU_STATE_RUNNING) return -1;
    cpu_local_t *pcpu = smp_get_cpu(cpu);
    if (!pcpu) return -1;
    *apic_id = (uint32_t)pcpu->apic_id;
    return 0;
}

/* Must not be called with g_msi_lock held: the handler may want it. */
static void msi_slot_sync(int slot) {
    if (irq_in_handler()) return;
    __asm__ volatile("mfence" ::: "memory");
    while (g_msi_slots[slot].running)
        __asm__ volatile("pause" ::: "memory");
}

static uint32_t msi_message_data(int slot) {
    return MSI_VECTOR_BASE + (uint32_t)slot;
}

static void msi_set_intx(pci_device_t *dev, int enabled) {
    uint16_t cmd = msi_cfg_read16(dev, PCI_COMMAND);
    if (enabled)
        cmd &= (uint16_t)~PCI_COMMAND_INTX_DISABLE;
    else
        cmd |= PCI_COMMAND_INTX_DISABLE;
    pci_set_command(dev, cmd);
}

/* g_msi_lock held. */
static int msi_slot_alloc(pci_device_t *dev) {
    for (int i = 0; i < MSI_VECTOR_COUNT; i++) {
        if (g_msi_slots[i].dev || g_msi_slots[i].running) continue;
        g_msi_slots[i].dev = dev;
        g_msi_slots[i].handler = 0;
        g_msi_slots[i].ctx = 0;
        return i;
    }
    return -1;
}

static void msi_slot_free(int slot) {
    g_msi_slots[slot].handler = 0;
    g_msi_slots[slot].dev = 0;
}

static void msi_slot_set_handler(int slot, msi_handler_t handler, void *ctx) {
    g_msi_slots[slot].ctx = ctx;
    __asm__ volatile("" ::: "memory");
    g_msi_slots[slot].handler = handler;
}

/* The single-MSI vector owned by dev, or -1. MSI-X vectors do not count. */
static int msi_find_slot(const pci_device_t *dev) {
    for (int i = 0; i < MSIX_MAX_DEVICES; i++) {
        if (g_msix_devices[i].dev == dev && g_msix_devices[i].nvec)
            return -1;
    }
    for (int i = 0; i < MSI_VECTOR_COUNT; i++) {
        if (g_msi_slots[i].dev == dev) return i;
    }
    return -1;
}

static msix_device_t *msix_find(const pci_device_t *dev) {
    for (int i = 0; i < MSIX_MAX_DEVICES; i++) {
        if (g_msix_devices[i].dev == dev) return &g_msix_devices[i];
    }
    return 0;
}

static int msi_device_busy(const pci_device_t *dev) {
    for (int i = 0; i < MSI_VECTOR_COUNT; i++) {
        if (g_msi_slots[i].dev == dev) return 1;
    }
    return 0;
}

// ============================================================================
// MSI
// ============================================================================

int pci_msi_enable(pci_device_t *dev, msi_handler_t handler, void *ctx) {
    if (!dev || !handler || !apic_is_enabled()) return -1;

    uint8_t cap = pci_find_capability(dev, PCI_CAP_ID_MSI);
    if (!cap) return -1;

    uint64_t fl;
    spinlock_lock_irqsave(&g_msi_lock, &fl);
    int slot = msi_device_busy(dev) ? -1 : msi_slot_alloc(dev);
    if (slot >= 0) msi_slot_set_handler(slot, handler, ctx);
    spinlock_unlock_irqrestore(&g_msi_lock, fl);
    if (slot < 0) return -1;

    uint16_t ctrl = msi_cfg_read16(dev, (uint16_t)(cap + MSI_CTRL));
    ctrl &= (uint16_t)~(MSI_CTRL_ENABLE | MSI_CTRL_MME_MASK);
    msi_cfg_write16(dev, (uint16_t)(cap + MSI_CTRL), ctrl);

    pci_enable_bus_mastering(dev);     /* a message is a DMA write */

    msi_cfg_write32(dev, (uint16_t)(cap + MSI_ADDR_LO), msi_message_address(apic_get_bsp_id()));
    int is64 = (ctrl & MSI_CTRL_64BIT) != 0;
    if (is64)
        msi_cfg_write32(dev, (uint16_t)(cap + MSI_ADDR_HI), 0);
    msi_cfg_write16(dev, (uint16_t)(cap + (is64 ? MSI_DATA_64 : MSI_DATA_32)),
                    (uint16_t)msi_message_data(slot));
    if (ctrl & MSI_CTRL_MASKABLE)
        msi_cfg_write32(dev, (uint16_t)(cap + (is64 ? MSI_MASK_64 : MSI_MASK_32)), 0);

    msi_set_intx(dev, 0);
    msi_cfg_write16(dev, (uint16_t)(cap + MSI_CTRL),
                    (uint16_t)(ctrl | MSI_CTRL_ENABLE));
    (void)msi_cfg_read16(dev, (uint16_t)(cap + MSI_CTRL));

    com_printf(COM1_PORT, "[MSI] %d:%d.%d vector 0x%x\n", (int)dev->bus,
               (int)dev->device, (int)dev->function, msi_message_data(slot));
    return 0;
}

void pci_msi_disable(pci_device_t *dev) {
    if (!dev) return;

    uint8_t cap = pci_find_capability(dev, PCI_CAP_ID_MSI);
    if (!cap) return;

    uint64_t fl;
    spinlock_lock_irqsave(&g_msi_lock, &fl);
    int slot = msi_find_slot(dev);
    if (slot >= 0) {
        uint16_t ctrl = msi_cfg_read16(dev, (uint16_t)(cap + MSI_CTRL));
        msi_cfg_write16(dev, (uint16_t)(cap + MSI_CTRL),
                        (uint16_t)(ctrl & ~MSI_CTRL_ENABLE));
        (void)msi_cfg_read16(dev, (uint16_t)(cap + MSI_CTRL));
        msi_slot_free(slot);
        msi_set_intx(dev, 1);
    }
    spinlock_unlock_irqrestore(&g_msi_lock, fl);
    if (slot >= 0) msi_slot_sync(slot);
}

int pci_msi_set_cpu(pci_device_t *dev, uint32_t cpu) {
    uint32_t apic_id;
    if (!dev || msi_cpu_apic_id(cpu, &apic_id) != 0) return -1;

    uint8_t cap = pci_find_capability(dev, PCI_CAP_ID_MSI);
    if (!cap) return -1;

    uint64_t fl;
    int rc = -1;
    spinlock_lock_irqsave(&g_msi_lock, &fl);
    if (msi_find_slot(dev) >= 0) {
        /* Only the low address dword changes, so one write is atomic and MSI
         * can stay enabled. */
        msi_cfg_write32(dev, (uint16_t)(cap + MSI_ADDR_LO),
                        msi_message_address(apic_id));
        (void)msi_cfg_read32(dev, (uint16_t)(cap + MSI_ADDR_LO));
        rc = 0;
    }
    spinlock_unlock_irqrestore(&g_msi_lock, fl);
    return rc;
}

// ============================================================================
// MSI-X
// ============================================================================

int pci_msix_table_size(pci_device_t *dev) {
    if (!dev) return 0;
    uint8_t cap = pci_find_capability(dev, PCI_CAP_ID_MSIX);
    if (!cap) return 0;
    return (msi_cfg_read16(dev, (uint16_t)(cap + MSIX_CTRL)) & MSIX_CTRL_SIZE_MASK) + 1;
}

/*
 * Finds or creates the device record and maps the vector table. Runs without
 * g_msi_lock around the mapping: ioremap() must not be called under it.
 */
static msix_device_t *msix_prepare(pci_device_t *dev) {
    msix_device_t *m = msix_find(dev);
    if (m) return m;

    uint8_t cap = pci_find_capability(dev, PCI_CAP_ID_MSIX);
    if (!cap) return 0;

    uint32_t table = msi_cfg_read32(dev, (uint16_t)(cap + MSIX_TABLE));
    int bir = (int)(table & MSIX_TABLE_BIR_MASK);
    uint32_t offset = table & ~MSIX_TABLE_BIR_MASK;
    uint16_t size = (uint16_t)pci_msix_table_size(dev);
    uint64_t bytes = (uint64_t)size * MSIX_ENTRY_DWORDS * sizeof(uint32_t);

    uint64_t bar = pci_get_bar_phys(dev, bir);
    if (!bar || offset + bytes > pci_get_bar_size64(dev, bir)) return 0;

    /* ioremap() and the table accesses need decoding on. */
    pci_enable_memory_space(dev);
    void *virt = ioremap(bar + offset, bytes);
    if (!virt) return 0;

    uint64_t fl;
    spinlock_lock_irqsave(&g_msi_lock, &fl);
    for (int i = 0; i < MSIX_MAX_DEVICES; i++) {
        if (g_msix_devices[i].dev) continue;
        m = &g_msix_devices[i];
        m->table = (volatile uint32_t *)virt;
        m->table_size = size;
        m->nvec = 0;
        m->cap = cap;
        m->dev = dev;
        break;
    }
    spinlock_unlock_irqrestore(&g_msi_lock, fl);
    return m;
}

static volatile uint32_t *msix_entry(const msix_device_t *m, int entry) {
    return m->table + entry * MSIX_ENTRY_DWORDS;
}

static void msix_write_mask(const msix_device_t *m, int entry, int masked) {
    volatile uint32_t *e = msix_entry(m, entry);
    uint32_t ctrl = e[MSIX_ENTRY_CTRL];
    e[MSIX_ENTRY_CTRL] = masked ? (ctrl | MSIX_ENTRY_MASKED)
                                : (ctrl & ~MSIX_ENTRY_MASKED);
    (void)e[MSIX_ENTRY_CTRL];
}

int pci_msix_enable(pci_device_t *dev, int nvec) {
    if (!dev || nvec <= 0 || nvec > MSI_VECTOR_COUNT || !apic_is_enabled())
        return -1;

    msix_device_t *m = msix_prepare(dev);
    if (!m || nvec > m->table_size) return -1;

    pci_enable_memory_space(dev);

    uint64_t fl;
    spinlock_lock_irqsave(&g_msi_lock, &fl);
    if (msi_device_busy(dev)) goto fail;

    for (int i = 0; i < nvec; i++) {
        int slot = msi_slot_alloc(dev);
        if (slot < 0) {
            while (i--) msi_slot_free(m->slot[i]);
            goto fail;
        }
        m->slot[i] = (uint8_t)slot;
    }
    m->nvec = (uint16_t)nvec;

    pci_enable_bus_mastering(dev);

    /* Function mask holds everything off while the table is rewritten. Some
     * devices only allow table access once MSI-X is enabled. */
    uint16_t ctrl = msi_cfg_read16(dev, (uint16_t)(m->cap + MSIX_CTRL));
    ctrl |= MSIX_CTRL_ENABLE | MSIX_CTRL_FUNC_MASK;
    msi_cfg_write16(dev, (uint16_t)(m->cap + MSIX_CTRL), ctrl);

    for (int i = 0; i < m->table_size; i++) {
        msix_write_mask(m, i, 1);
        if (i >= nvec) continue;
        volatile uint32_t *e = msix_entry(m, i);
        e[MSIX_ENTRY_ADDR_LO] = msi_message_address(apic_get_bsp_id());
        e[MSIX_ENTRY_ADDR_HI] = 0;
        e[MSIX_ENTRY_DATA] = msi_message_data(m->slot[i]);
    }
    (void)msix_entry(m, 0)[MSIX_ENTRY_CTRL];

    msi_set_intx(dev, 0);
    msi_cfg_write16(dev, (uint16_t)(m->cap + MSIX_CTRL),
                    (uint16_t)(ctrl & ~MSIX_CTRL_FUNC_MASK));
    (void)msi_cfg_read16(dev, (uint16_t)(m->cap + MSIX_CTRL));

    spinlock_unlock_irqrestore(&g_msi_lock, fl);
    com_printf(COM1_PORT, "[MSI-X] %d:%d.%d %d of %d entries\n", (int)dev->bus,
               (int)dev->device, (int)dev->function, nvec, (int)m->table_size);
    return 0;

fail:
    spinlock_unlock_irqrestore(&g_msi_lock, fl);
    return -1;
}

int pci_msix_set_handler(pci_device_t *dev, int entry, msi_handler_t handler,
                         void *ctx) {
    if (!dev || !handler) return -1;

    uint64_t fl;
    int rc = -1;
    spinlock_lock_irqsave(&g_msi_lock, &fl);
    msix_device_t *m = msix_find(dev);
    if (m && entry >= 0 && entry < m->nvec &&
        !g_msi_slots[m->slot[entry]].handler) {
        msix_write_mask(m, entry, 1);
        msi_slot_set_handler(m->slot[entry], handler, ctx);
        msix_write_mask(m, entry, 0);
        rc = 0;
    }
    spinlock_unlock_irqrestore(&g_msi_lock, fl);
    return rc;
}

int pci_msix_set_masked(pci_device_t *dev, int entry, int masked) {
    if (!dev) return -1;

    uint64_t fl;
    int rc = -1;
    spinlock_lock_irqsave(&g_msi_lock, &fl);
    msix_device_t *m = msix_find(dev);
    if (m && entry >= 0 && entry < m->nvec &&
        (masked || g_msi_slots[m->slot[entry]].handler)) {
        msix_write_mask(m, entry, masked);
        rc = 0;
    }
    spinlock_unlock_irqrestore(&g_msi_lock, fl);
    return rc;
}

int pci_msix_set_cpu(pci_device_t *dev, int entry, uint32_t cpu) {
    uint32_t apic_id;
    if (!dev || msi_cpu_apic_id(cpu, &apic_id) != 0) return -1;

    uint64_t fl;
    int rc = -1;
    spinlock_lock_irqsave(&g_msi_lock, &fl);
    msix_device_t *m = msix_find(dev);
    if (m && entry >= 0 && entry < m->nvec) {
        volatile uint32_t *e = msix_entry(m, entry);
        int was_masked = (e[MSIX_ENTRY_CTRL] & MSIX_ENTRY_MASKED) != 0;
        msix_write_mask(m, entry, 1);
        e[MSIX_ENTRY_ADDR_LO] = msi_message_address(apic_id);
        msix_write_mask(m, entry, was_masked);
        rc = 0;
    }
    spinlock_unlock_irqrestore(&g_msi_lock, fl);
    return rc;
}

void pci_msix_disable(pci_device_t *dev) {
    if (!dev) return;

    int count = 0;
    uint8_t slots[MSI_VECTOR_COUNT];
    uint64_t fl;
    spinlock_lock_irqsave(&g_msi_lock, &fl);
    msix_device_t *m = msix_find(dev);
    if (m && m->nvec) {
        uint16_t ctrl = msi_cfg_read16(dev, (uint16_t)(m->cap + MSIX_CTRL));
        for (int i = 0; i < m->nvec; i++)
            msix_write_mask(m, i, 1);
        msi_cfg_write16(dev, (uint16_t)(m->cap + MSIX_CTRL),
                        (uint16_t)(ctrl & ~(MSIX_CTRL_ENABLE | MSIX_CTRL_FUNC_MASK)));
        (void)msi_cfg_read16(dev, (uint16_t)(m->cap + MSIX_CTRL));
        for (int i = 0; i < m->nvec; i++) {
            slots[count++] = m->slot[i];
            msi_slot_free(m->slot[i]);
        }
        m->nvec = 0;
        msi_set_intx(dev, 1);
    }
    spinlock_unlock_irqrestore(&g_msi_lock, fl);
    for (int i = 0; i < count; i++)
        msi_slot_sync(slots[i]);
}

// ============================================================================
// Dispatch
// ============================================================================

void msi_dispatch(uint32_t index) {
    irq_enter();

    if (index < MSI_VECTOR_COUNT) {
        msi_slot_t *slot = &g_msi_slots[index];
        /* The locked increment orders against the free in pci_msi*_disable(). */
        __atomic_add_fetch(&slot->running, 1, __ATOMIC_SEQ_CST);
        msi_handler_t handler = slot->handler;
        if (handler) handler(slot->ctx);
        __atomic_sub_fetch(&slot->running, 1, __ATOMIC_SEQ_CST);
    }

    /* Wake module sleepers now: waiting for the tick costs up to 10 ms per I/O. */
    if (scheduler_is_enabled())
        sqrm_irq_completion_drain();

    irq_exit();

    /* Messages only arrive through the LAPIC, even for a freed vector. */
    apic_eoi();
}
