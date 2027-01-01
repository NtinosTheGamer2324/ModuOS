#include "moduos/arch/AMD64/interrupts/irq.h"
#include "moduos/kernel/sqrm_internal.h"
#include "moduos/kernel/process/process_new.h"
#include "moduos/arch/AMD64/apic/apic.h"
#include "moduos/arch/AMD64/interrupts/idt.h"
#include "moduos/arch/AMD64/interrupts/pic.h"
#include "moduos/kernel/COM/com.h"
#include "moduos/kernel/interrupts/irq_lock.h"

extern void (*irq_stubs[IRQ_MAX_LINES])(void); // from isr.asm
extern void (*msi_stubs[MSI_VECTOR_COUNT])(void);
extern void apic_timer_stub(void);
extern void apic_resched_stub(void);
extern void apic_error_stub(void);
extern void apic_spurious_stub(void);

static irq_handler_t irq_handlers[IRQ_MAX_LINES];
static irq_shared_handler_t
    irq_shared_handlers[IRQ_MAX_LINES][IRQ_MAX_SHARED_HANDLERS];
static uint8_t irq_shared_handler_count[IRQ_MAX_LINES];
static uint32_t irq_line_flags[IRQ_MAX_LINES];

/*
 * Indexed by LAPIC ID, not through GS: the PIT ticks before GS base is set up.
 * The ID reads as 0 until the LAPIC is mapped, which is the BSP's slot.
 */
static volatile int irq_depth[256];

void irq_enter(void)
{
    irq_depth[lapic_get_id() & 0xFF]++;
}

void irq_exit(void)
{
    irq_depth[lapic_get_id() & 0xFF]--;
}

int irq_in_handler(void)
{
    uint64_t flags = irq_save();
    int depth = irq_depth[lapic_get_id() & 0xFF];
    irq_restore(flags);
    return depth != 0;
}

int irq_install_handler_flags(int irq, irq_handler_t handler, uint32_t flags)
{
    if (irq < 0 || irq >= IRQ_MAX_LINES || !handler)
        return -1;

    irq_handler_t previous = irq_handlers[irq];
    if (previous && previous != handler) {
        com_printf(COM1_PORT, "[IRQ] warning: irq %d handler replaced\n", irq);
    }

    /* Handler goes in before the line can be unmasked anywhere. */
    uint32_t route_flags = irq_shared_handler_count[irq] ?
                           irq_line_flags[irq] : flags;
    irq_line_flags[irq] = route_flags;
    irq_handlers[irq] = handler;

    int rc = pic_register_irq(irq);
    if (rc != 0)
        rc = apic_register_irq(irq, route_flags);

    if (rc != 0) {
        irq_handlers[irq] = previous;
        com_printf(COM1_PORT, "[IRQ] install failed for irq %d\n", irq);
        return -1;
    }

    /* The raw pointer is logged to catch truncated or unrelocated module
     * handler addresses. */
    com_printf(COM1_PORT, "[IRQ] install irq=%d handler=0x%x%x via %s\n", irq,
               (uint32_t)((uint64_t)(uintptr_t)handler >> 32),
               (uint32_t)(uintptr_t)handler,
               apic_is_enabled() ? "apic" : "pic");
    return 0;
}

int irq_install_handler(int irq, irq_handler_t handler)
{
    return irq_install_handler_flags(irq, handler, 0);
}

int irq_register_shared_handler(int irq, irq_shared_handler_t handler,
                                uint32_t flags)
{
    if (irq < 0 || irq >= IRQ_MAX_LINES || !handler)
        return -1;

    uint64_t interrupt_flags = irq_save();
    uint8_t count = irq_shared_handler_count[irq];
    for (uint8_t index = 0; index < count; index++) {
        if (irq_shared_handlers[irq][index] == handler) {
            irq_restore(interrupt_flags);
            return 0;
        }
    }
    if (count >= IRQ_MAX_SHARED_HANDLERS) {
        irq_restore(interrupt_flags);
        return -1;
    }

    irq_shared_handlers[irq][count] = handler;
    irq_shared_handler_count[irq] = count + 1;
    irq_line_flags[irq] = flags;

    int rc = pic_register_irq(irq);
    if (rc != 0)
        rc = apic_register_irq(irq, flags);
    if (rc != 0) {
        irq_shared_handlers[irq][count] = 0;
        irq_shared_handler_count[irq] = count;
        irq_restore(interrupt_flags);
        com_printf(COM1_PORT, "[IRQ] shared install failed for irq %d\n",
                   irq);
        return -1;
    }

    if (pic_is_enabled())
        pic_unmask_irq((uint8_t)irq);

    irq_restore(interrupt_flags);
    com_printf(COM1_PORT, "[IRQ] shared handler installed irq=%d\n", irq);
    return 0;
}

void irq_uninstall_handler(int irq)
{
    if (irq < 0 || irq >= IRQ_MAX_LINES)
        return;

    irq_handlers[irq] = 0;
    if (irq_shared_handler_count[irq] == 0) {
        irq_line_flags[irq] = 0;
        apic_unregister_irq(irq);
    }
}

int irq_mask_line(int irq)
{
    if (pic_is_enabled()) {
        if (irq < 0 || irq > 15)
            return -1;
        pic_mask_irq((uint8_t)irq);
        return 0;
    }
    return apic_mask_irq(irq);
}

int irq_unmask_line(int irq)
{
    if (pic_is_enabled()) {
        if (irq < 0 || irq > 15)
            return -1;
        pic_unmask_irq((uint8_t)irq);
        return 0;
    }
    return apic_unmask_irq(irq);
}

void irq_compat_eoi(uint8_t irq)
{
    (void)irq;
}

void irq_dispatch(uint8_t irq)
{
    irq_enter();

    int claimed = 0;
    if (irq < IRQ_MAX_LINES) {
        uint8_t count = irq_shared_handler_count[irq];
        for (uint8_t index = 0; index < count; index++) {
            irq_shared_handler_t handler = irq_shared_handlers[irq][index];
            if (handler && handler() == 0) {
                claimed = 1;
                break;
            }
        }
    }
    if (!claimed && irq < IRQ_MAX_LINES && irq_handlers[irq])
        irq_handlers[irq]();

    /* Wake module sleepers now: waiting for the tick costs up to 10 ms per I/O. */
    if (scheduler_is_enabled())
        sqrm_irq_completion_drain();

    irq_exit();

    if (apic_is_enabled())
        apic_eoi();
    else
        pic_send_eoi(irq);
}

int irq_enable_apic_backend(void)
{
    /* Nothing may be delivered while lines move from the PIC to the I/O APIC,
     * otherwise an interrupt could be acknowledged on the wrong controller. */
    uint64_t flags = irq_save();

    if (apic_init_system() != 0) {
        irq_restore(flags);
        return -1;
    }

    for (int irq = 0; irq < IRQ_MAX_LINES; irq++) {
        if (!irq_handlers[irq] && !irq_shared_handler_count[irq])
            continue;
        if (apic_register_irq(irq, irq_line_flags[irq]) != 0) {
            com_printf(COM1_PORT, "[IRQ] irq %d could not be re-routed\n", irq);
        }
    }

    irq_restore(flags);
    return 0;
}

void irq_init(void)
{
    for (int i = 0; i < IRQ_MAX_LINES; i++) {
        idt_set_entry(IRQ_VECTOR_BASE + i, irq_stubs[i], 0x8E);
    }

    for (int i = 0; i < MSI_VECTOR_COUNT; i++) {
        idt_set_entry(MSI_VECTOR_BASE + i, msi_stubs[i], 0x8E);
    }

    idt_set_entry(APIC_VECTOR_TIMER, apic_timer_stub, 0x8E);
    idt_set_entry(APIC_VECTOR_IPI_RESCHEDULE, apic_resched_stub, 0x8E);
    idt_set_entry(APIC_VECTOR_ERROR, apic_error_stub, 0x8E);
    idt_set_entry(APIC_VECTOR_SPURIOUS, apic_spurious_stub, 0x8E);
}
