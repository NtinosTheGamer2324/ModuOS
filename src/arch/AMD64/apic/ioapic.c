#include <stddef.h>
#include "moduos/arch/AMD64/apic/apic.h"
#include "moduos/arch/AMD64/apic/madt.h"
#include "moduos/kernel/COM/com.h"
#include "moduos/kernel/memory/paging.h"
#include "moduos/kernel/spinlock.h"

typedef struct {
    volatile uint32_t *regs;
    uint32_t gsi_base;
    uint32_t pin_count;
    uint8_t id;
} ioapic_unit_t;

static ioapic_unit_t g_ioapic_units[MADT_MAX_IOAPICS];
static uint32_t g_ioapic_unit_count;
static spinlock_t g_ioapic_lock;

/* Index/data pair: callers hold g_ioapic_lock so the two accesses stay
 * together. */
static uint32_t ioapic_read(const ioapic_unit_t *unit, uint32_t reg)
{
    unit->regs[0] = reg;
    return unit->regs[4];
}

static void ioapic_write(const ioapic_unit_t *unit, uint32_t reg, uint32_t val)
{
    unit->regs[0] = reg;
    unit->regs[4] = val;
}

static const ioapic_unit_t *ioapic_find_unit(uint32_t gsi)
{
    for (uint32_t i = 0; i < g_ioapic_unit_count; i++) {
        const ioapic_unit_t *unit = &g_ioapic_units[i];
        if (gsi >= unit->gsi_base && gsi < unit->gsi_base + unit->pin_count)
            return unit;
    }
    return NULL;
}

int ioapic_init(void)
{
    const madt_info_t *info = madt_get_info();
    if (!info)
        return 0;

    spinlock_init(&g_ioapic_lock);
    g_ioapic_unit_count = 0;

    for (uint32_t i = 0; i < info->ioapic_count; i++) {
        const madt_ioapic_info_t *io = &info->ioapics[i];

        volatile uint32_t *regs =
            (volatile uint32_t *)ioremap(io->phys_addr, APIC_REGION_SIZE);
        if (!regs) {
            com_printf(COM1_PORT, "[IOAPIC] ioremap failed for 0x%x\n",
                       io->phys_addr);
            continue;
        }

        ioapic_unit_t *unit = &g_ioapic_units[g_ioapic_unit_count];
        unit->regs = regs;
        unit->id = io->id;
        unit->gsi_base = io->gsi_base;

        uint32_t version = ioapic_read(unit, IOAPIC_REG_VERSION);
        unit->pin_count = ((version >> 16) & 0xFF) + 1;

        /* Firmware may leave entries live; nothing may fire until a driver
         * has registered a handler for it. */
        for (uint32_t pin = 0; pin < unit->pin_count; pin++) {
            ioapic_write(unit, IOAPIC_RED_TABLE_BASE + 2 * pin,
                         IOAPIC_RED_MASK | APIC_VECTOR_SPURIOUS);
            ioapic_write(unit, IOAPIC_RED_TABLE_BASE + 2 * pin + 1, 0);
        }

        com_printf(COM1_PORT,
                   "[IOAPIC] id=%d ver=0x%x pins=%u gsi_base=%u\n", unit->id,
                   version & 0xFF, unit->pin_count, unit->gsi_base);

        g_ioapic_unit_count++;
    }

    return (int)g_ioapic_unit_count;
}

int ioapic_owns_gsi(uint32_t gsi)
{
    return ioapic_find_unit(gsi) != NULL;
}

int ioapic_set_redirect(uint32_t gsi, uint8_t vector, uint32_t dest_apic_id,
                        uint32_t red_flags, int masked)
{
    const ioapic_unit_t *unit = ioapic_find_unit(gsi);
    if (!unit || dest_apic_id > 0xFF)
        return -1;

    uint32_t reg = IOAPIC_RED_TABLE_BASE + 2 * (gsi - unit->gsi_base);
    uint32_t low = vector |
                   (red_flags & (IOAPIC_RED_POLARITY_LOW | IOAPIC_RED_TRIG_LEVEL));

    uint64_t irq_flags;
    spinlock_lock_irqsave(&g_ioapic_lock, &irq_flags);

    /* Mask first so a live entry never sees a half-written destination. */
    ioapic_write(unit, reg, low | IOAPIC_RED_MASK);
    ioapic_write(unit, reg + 1, dest_apic_id << 24);
    ioapic_write(unit, reg, masked ? (low | IOAPIC_RED_MASK) : low);

    spinlock_unlock_irqrestore(&g_ioapic_lock, irq_flags);
    return 0;
}

int ioapic_set_mask(uint32_t gsi, int masked)
{
    const ioapic_unit_t *unit = ioapic_find_unit(gsi);
    if (!unit)
        return -1;

    uint32_t reg = IOAPIC_RED_TABLE_BASE + 2 * (gsi - unit->gsi_base);

    uint64_t irq_flags;
    spinlock_lock_irqsave(&g_ioapic_lock, &irq_flags);

    uint32_t low = ioapic_read(unit, reg);
    low = masked ? (low | IOAPIC_RED_MASK) : (low & ~IOAPIC_RED_MASK);
    ioapic_write(unit, reg, low);

    spinlock_unlock_irqrestore(&g_ioapic_lock, irq_flags);
    return 0;
}
